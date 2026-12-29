#pragma once
#include "LockCensus.h"
#include "RecipeSchedule.h"
#include <glm/gtc/quaternion.hpp>
#include <cmath>
#include <cstdio>
#include <deque>
#include <utility>
#include <optional>
#include <span>

namespace Vixen::RenderGraph::RecipeJit {

// A single pending snapshot and a single completion. Superseding a
// snapshot revokes both queued work and publication by the running job.
template<class Input,class Output>
class Latest {
    using Cancelled=std::function<bool()>;
    std::function<Output(Input,Cancelled)> run;
    Vixen::LockCensus::AtomicGate gate;
    std::condition_variable_any wake;
    std::optional<Input> pending;
    std::optional<Output> ready;
    std::atomic<uint64_t> serial=0;
    bool stop=false;
    std::thread thread;

    void work() {
        for(;;) {
            uint64_t ticket;
            std::optional<Input> input;
            {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            wake.wait(gate,[&]{return stop || pending.has_value();});
            if(stop) return;
            ticket=serial.load();
            input.emplace(std::move(*pending));
            pending.reset();
            }
            auto cancelled=[this,ticket]{return serial.load()!=ticket;};
            std::optional<Output> result;
            try { result.emplace(run(std::move(*input),cancelled)); }
            catch(const std::exception& error) {
                std::fprintf(stderr,"[JIT_FAILURE] prefetch: %s\n",error.what());
            }
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            if(!cancelled()) ready=std::move(result);
        }
    }
public:
    template<class F> explicit Latest(F f):run(std::move(f)),thread([this]{work();}) {}
    ~Latest() {
        {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            stop=true;
            ++serial;
        }
        wake.notify_one();
        thread.join();
    }
    void submit(Input in) {
        {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            ++serial;
            ready.reset();
            pending.emplace(std::move(in));
        }
        wake.notify_one();
    }
    std::optional<Output> take() {
        Vixen::LockCensus::AtomicGateGuard guard(gate);
        return std::exchange(ready,std::nullopt);
    }
};

inline unsigned lead(double loadMs,double frameMs) {
    return unsigned(std::clamp(std::ceil(loadMs/std::max(1.,frameMs)),1.,8.));
}

struct Pose {
    glm::mat3 basis{1.f};
    glm::vec3 eye{};
    glm::vec2 slope{1.f};
    // Project a bounding sphere onto a rectangular cone. The uncertain
    // fringe has lower priority than a center inside the nominal view.
    float weight(glm::vec3 center,float radius,float uncertainty) const {
        auto p=glm::transpose(basis)*(center-eye);
        if(p.z+radius<=0.f) return 0;
        float z=std::max(0.f,p.z);
        auto gap=glm::abs(glm::vec2(p))-radius-slope*(z+radius);
        float outside=std::max(gap.x,gap.y);
        if(outside>uncertainty*z) return 0;
        float area=radius*radius/(1.e-6f+glm::dot(p,p));
        return (outside>0 ? .15f : 1.f)*(1.f+std::min(1.f,area*100.f));
    }
};

struct Motion {
    Pose now;
    glm::vec3 velocity;
    glm::quat rotation;
    float error;
    Motion(Pose before,Pose current,Pose older):now(current),velocity(now.eye-before.eye),
        rotation(glm::normalize(glm::quat_cast(now.basis*glm::transpose(before.basis)))) {
        auto last=before.eye-older.eye;
        auto turn=before.basis[2]-rotation*older.basis[2];
        error=std::min(.12f,.004f+.12f*glm::length(turn)+.01f*glm::length(velocity-last));
    }
    float margin(unsigned frames) const {return std::min(.32f,error*frames);}
    Pose project(unsigned frames) const {
        auto p=now;
        p.eye+=velocity*float(frames);
        auto step=glm::mat3_cast(rotation);
        for(unsigned i=0;i<frames;++i) p.basis=step*p.basis;
        return p;
    }
    bool accept(const Pose& actual) const {
        auto expected=project(1);
        return glm::dot(actual.basis[2],expected.basis[2])>.985f &&
               glm::dot(actual.basis[0],expected.basis[0])>.985f &&
               glm::length(actual.eye-expected.eye)<1.f+.25f*glm::length(velocity);
    }
};

inline constexpr unsigned PerChunk=513,PageWords=648,PageSlots=768,FillLimit=32;
// A game lease can demand structural compilation and coarse pages even
// before there is a placement. An absent recipe may still be registering.
inline void applyHints(const std::map<uint32_t,double>& hints,
        const std::map<uint32_t,uint32_t>& first,std::span<const uint32_t> selection,
        std::span<float> owners,std::span<float> pages,std::span<float> pipelines) {
    if(hints.empty()) return;
    for(auto [id,pixels]:hints) {
        auto it=first.find(id);
        if(it==first.end()) continue;
        auto next=std::next(it);
        auto end=next==first.end()?pipelines.size():next->second;
        auto score=float(std::min(32.,pixels));
        for(size_t i=it->second;i<end;++i) {
            pages[i]=std::max(pages[i],score);
            pipelines[i]=std::max(pipelines[i],score);
        }
    }
    for(uint32_t i=0;i<selection.size();++i)
        if(auto it=hints.find(selection[i]);it!=hints.end())
            owners[i]=std::max(owners[i],float(std::min(32.,it->second)));
}

// Double the old commissioning rate only while cold and inexpensive.
// At capacity allow a small replacement stream against cold pages only.
inline unsigned fillBudget(unsigned resident,unsigned touched,double loadMs,double frameMs) {
    if(resident>=PageSlots) return touched>=PageSlots ? 0u : 4u;
    return loadMs<=.05*frameMs ? FillLimit : FillLimit/2;
}
struct PageJob { uint32_t id; float score; bool speculative; };
// Reuse immutable page samples for the remaining slots in this rotation.
// Only the worker owns this history. Eviction never touches a GPU slot.
template<class Samples>
class RecentPages {
    using Batch=std::map<uint32_t,Samples>;
    uint64_t revision=0;
    std::deque<Batch> queue;
public:
    Batch get(uint64_t key,std::span<const uint8_t> present) {
        if(revision!=key) queue.clear();
        Batch result;
        for(auto& batch:queue)
            for(auto& [id,samples]:batch)
                if(!present[id]) result.emplace(id,samples);
        return result;
    }
    void push(uint64_t key,unsigned slots,Batch batch) {
        if(revision!=key) queue.clear();
        revision=key;
        queue.push_back(std::move(batch));
        while(queue.size()>=std::max(1u,slots)) queue.pop_front();
    }
};

// Feedback from the last retired slot is a sample of demand shared by
// all slots. Do not confuse feedback hits with next-slot residency.
class PageHistory {
    uint64_t revision=0;
    std::vector<float> heat;
public:
    std::vector<PageJob> rank(uint64_t generation,std::span<const uint32_t> flags,
            std::span<const uint8_t> present,std::span<const float> interest,bool predict,unsigned limit=FillLimit,unsigned stride=PerChunk) {
        if(revision!=generation || heat.size()!=flags.size()) {
            revision=generation;
            heat.assign(flags.size(),0);
        }
        std::vector<PageJob> jobs;
        for(uint32_t id=0;id<flags.size();++id) {
            bool used=flags[id]!=0;
            heat[id]=.92f*heat[id]+float(used);
            if(present[id]) continue;
            bool parent=id%stride==0;
            float weight=interest[id/stride];
            if(!used && (!predict || weight<=0 || (!parent && heat[id]<1))) continue;
            // Prefer recurrent over single observations, including when
            // the last sample missed a previously hot child. Cap hints.
            float score=predict ? heat[id]+std::min(weight,2.f)*.3f : 0.f;
            if(parent) score+=used ? 100.f : 20.f;
            jobs.push_back({id,score,!used});
        }
        std::partial_sort(jobs.begin(),jobs.begin()+std::min<size_t>(limit,jobs.size()),jobs.end(),
            [](auto a,auto b){return a.score>b.score || (a.score==b.score && a.id<b.id);});
        jobs.resize(std::min<size_t>(limit,jobs.size()));
        return jobs;
    }
};
}
