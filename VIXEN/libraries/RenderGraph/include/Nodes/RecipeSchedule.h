#pragma once
#include "LockCensus.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <list>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

namespace Vixen::RenderGraph::RecipeJit {
using Shape = std::vector<uint32_t>; // certified postfix operators only
using Key = std::set<Shape>;
struct Demand {
    Key key;
    double pixels;
};
inline bool Profitable(uint64_t pixels, uint32_t frames, double savedNs, double compileNs) {
    return double(pixels)*frames*savedNs > compileNs;
}

// Only the frame thread uses the public interface. Workers never touch the live
// table. Slots pin shared handles until FrameSync waits on the corresponding fence.
template<class Module>
class Cache {
    using Handle = std::shared_ptr<Module>;
    using Builder = std::function<Handle(const Key&)>;
    struct Job {
        double priority;
        bool started = false;
        bool done = false;
        Handle result;
    };
    const size_t budget;
    Builder build;
    std::map<Key,Handle> live;
    std::vector<std::weak_ptr<Module>> retired;
    std::set<Key> failed;
    Vixen::LockCensus::AtomicGate gate;
    std::condition_variable_any wake;
    std::map<Key,std::shared_ptr<Job>> queue;
    unsigned active = 0;
    bool stopping = false;
    std::vector<std::thread> pool;

    void work() {
        while (true) {
            auto next = [&]() -> std::pair<Key,std::shared_ptr<Job>> {
                Vixen::LockCensus::AtomicGateGuard guard(gate);
                for (;;) {
                    auto best = queue.end();
                    for (auto it=queue.begin();it!=queue.end();++it)
                        if (!it->second->started &&
                            (best==queue.end() || it->second->priority>best->second->priority))
                            best=it;
                    if (stopping) return {};
                    if (best==queue.end()) {
                        wake.wait(gate);
                        continue;
                    }
                    auto [key,job]=*best;
                    job->started=true;
                    ++active;
                    return {key,job};
                }
            };
            auto [key,job]=next();
            if (!job) return;
            Handle result;
            try { result=build(key); }
            catch (...) { /* failure is consumed on publish; keep interpreting */ }
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            --active;
            job->result=std::move(result);
            job->done=true;
            job.reset();
            wake.notify_all();
        }
    }
    void stop() {
        {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            stopping=true;
        }
        wake.notify_all();
        for (auto& t:pool) t.join();
    }
    size_t reserved() {
        size_t detached=active;
        for (auto& [_,j]:queue)
            if (j->started && !j->done) --detached;
        return live.size()+queue.size()+retired.size()+detached;
    }
public:
    Cache(size_t limit, Builder builder, unsigned workers=1):budget(limit),build(std::move(builder)) {
        if (!workers || !budget) throw std::invalid_argument("empty compile pool");
        try {
            for (unsigned i=0;i<workers;++i) pool.emplace_back([this]{work();});
        } catch (...) { stop(); throw; }
    }
    ~Cache() { stop(); }

    void submit(std::vector<Demand> jobs) {
        std::sort(jobs.begin(),jobs.end(),[](const auto& x,const auto& y){return x.pixels>y.pixels;});
        std::erase_if(retired,[](auto& m){return m.expired();});
        Vixen::LockCensus::AtomicGateGuard guard(gate);
        // Sorted input makes the first mention the peak for this batch.
        // An old camera priority must fall when only a lease remains.
        std::set<Key> updated;
        for (auto& [key,pixels]:jobs) {
            if(!updated.insert(key).second) continue;
            if (live.contains(key) || failed.contains(key)) continue;
            if (auto it=queue.find(key); it!=queue.end()) {
                it->second->priority=pixels;
                continue;
            }
            if (reserved()<budget)
                queue.emplace(std::move(key),std::make_shared<Job>(Job{pixels,false,false,{}}));
        }
        wake.notify_all();
    }
    void request(const Key& key) { submit({{key,1}}); }
    void retain(const std::set<Key>& keys) {
        std::erase_if(live,[&](const auto& row) {
            if (keys.contains(row.first)) return false;
            retired.push_back(row.second);
            return true;
        });
        std::erase_if(failed,[&](const Key& key){return !keys.contains(key);});
        Vixen::LockCensus::AtomicGateGuard guard(gate);
        std::erase_if(queue,[&](const auto& row){return !keys.contains(row.first);});
    }
    bool idle() {
        Vixen::LockCensus::AtomicGateGuard guard(gate);
        return active==0 && queue.empty();
    }
    void publish() {
        Vixen::LockCensus::AtomicGateGuard guard(gate);
        std::erase_if(queue,[&](const auto& row) {
            auto& job=*row.second;
            if (!job.done) return false;
            if (job.result) live.emplace(row.first,std::move(job.result));
            else failed.insert(row.first);
            return true;
        });
    }
    // Tests and synchronous tool runs only.
    void drain(bool install=true) {
        {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            wake.wait(gate,[&] {
                return !active && std::ranges::all_of(queue,[](const auto& e){return e.second->done;});
            });
        }
        if (install) publish();
    }
    Handle get(const Key& key) const {
        auto it=live.find(key);
        return it==live.end()?nullptr:it->second;
    }
    size_t size() const { return live.size(); }
};
}
