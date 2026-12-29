#pragma once
#include "RecipePrediction.h"
#include <array>
#include <chrono>
#include "RecipeGroups.h"
#include "Delta.h"
#include "DistanceBricks.h"

namespace Vixen::RenderGraph::RecipeJit {

inline Pose pose(const DistanceBricks::View& view) {
    auto c=DistanceBricks::Camera(view);
    glm::mat3 basis(c.x,c.y,c.z);
    return {basis,-(basis*c.translate),glm::abs(c.bias/c.scale)};
}

struct Snapshot {
    uint64_t revision,instances;
    unsigned slot,slots;
    unsigned touched;
    double frameMs,compileMs;
    bool predict;
    Motion motion;
    std::shared_ptr<const DistanceBricks::Layout> layout;
    std::shared_ptr<const DistanceBricks::Atlas> atlas;
    std::map<uint32_t,double> hints;
    std::vector<uint32_t> feedback;
    std::vector<uint8_t> present;
};

struct Prepared {
    uint64_t revision,instances;
    unsigned slot;
    Motion motion;
    std::map<uint32_t,double> hints;
    size_t count;
    std::vector<uint32_t> owners;
    std::vector<float> chunks;
    // Original child pages become references to the two signed payloads.
    std::map<uint32_t,const Delta::Page*> pages;
    FieldSet forecast;
    size_t groups=0;
    double pixels=0;

    double ms=0;
    unsigned forwarded=0;
};

class Planner {
    PageHistory history;
    using Samples=const Delta::Page*;
    RecentPages<Samples> recent;
    double loadMs=0;
public:
    Prepared operator()(Snapshot s,const std::function<bool()>& cancelled) {
        auto start=std::chrono::steady_clock::now();
        Prepared out{s.revision,s.instances,s.slot,s.motion,std::move(s.hints),
                     s.layout->selection.size(),{},std::vector<float>(s.atlas->blocks.size()),{}};
        std::vector<float> weights(out.count);
        std::vector<float> interest(out.chunks.size());
        // A channel write in the next retired slot becomes useful on
        // its next rotation. Pages can be sampled immediately on upload.
        unsigned nearLead=lead(loadMs,s.frameMs);
        unsigned rowLead=nearLead+s.slots;
        unsigned farLead=std::max(rowLead,nearLead+lead(s.compileMs,s.frameMs));
        auto row=s.motion.project(rowLead);
        auto distant=s.motion.project(farLead);
        auto page=s.motion.project(nearLead);
        if(s.predict) {
            unsigned checked=0;
            for(const auto& part:s.layout->parts) {
                if((checked++%256)==0 && cancelled()) return out;
                auto center=(part.high+part.low)*.5f;
                auto radius=glm::length(part.high-center);
                auto& w=weights[part.owner];
                w=std::max(w,row.weight(center,radius,s.motion.margin(rowLead)));
                if(!part.usesRecipe()) continue;
                auto& score=interest[part.chunk];
                score=std::max(score,page.weight(center,radius,s.motion.margin(nearLead)));
                auto& future=out.chunks[part.chunk];
                future=std::max(future,distant.weight(center,radius,s.motion.margin(farLead)));
            }
        }
        applyHints(out.hints,s.atlas->first,s.layout->selection,weights,interest,out.chunks);
        for(uint32_t i=0;i<weights.size();++i) {
            if(weights[i]>0) out.owners.push_back(i);
        }
        std::sort(out.owners.begin(),out.owners.end(),[&](auto a,auto b){
            return weights[a]>weights[b] || (weights[a]==weights[b] && a<b);
        });
        if(cancelled()) return out;
        // Group the actual visible lists on the worker. Count coverage to
        // prioritize specialization. Only exact whole-world masks may bind.
        const auto& parts=s.layout->parts;
        const auto& camera=s.layout->camera;
        std::map<Shape,uint32_t> tags;
        std::vector<Shape> shapes;
        for(auto slot:s.atlas->selectors) shapes.push_back({slot});
        shapes.push_back({UINT32_MAX});
        for(auto& k:shapes) tags.emplace(k,uint32_t(tags.size()));
        auto batches=groupTiles(shapes,tags,camera.offsets,[&](auto i) {
            auto code=camera.entries[i].part;
            auto& p=parts.at(parts.size()<=65536 ? code&65535u : code);
            return !p.usesRecipe() ? uint32_t(shapes.size()-1) : p.chunk;
        });
        out.groups=batches.size();
        for(const auto& [key,tiles]:batches)
            out.pixels+=double(tiles.size())*key.size();
        std::array<float,2> signedInterest{};
        for(auto& p:parts) {
            if(!p.usesRecipe()) {out.forecast.include(p.kind,0,false); continue;}
            if(out.chunks[p.chunk]>0)
                out.forecast.include(p.kind,s.atlas->selectors.at(p.chunk),p.cut!=0);
            if(p.cut) {
                auto& score=signedInterest[p.cut<0];
                score=std::max(score,interest[p.chunk]);
            }
        }
        // A positive lease on a registered, unplaced chunk can prebuild
        // a superset. No forecast ever removes a real field from a draw.
        for(auto [id,pixels]:out.hints) {
            auto it=s.atlas->first.find(id);
            if(it==s.atlas->first.end()) continue;
            auto next=std::next(it);
            auto end=next==s.atlas->first.end()?out.chunks.size():next->second;
            for(size_t i=it->second;i<end;++i)
                out.forecast.include(0,s.atlas->selectors.at(i),false);
        }
        if(cancelled()) return out;
        auto resident=unsigned(std::count(s.present.begin(),s.present.end(),1));
        unsigned budget=fillBudget(resident,s.touched,loadMs,s.frameMs);
        unsigned copyLimit=budget*(s.slots-1);
        auto prior=recent.get(s.revision,s.present);
        for(auto& [id,samples]:prior) {
            if(out.pages.size()>=copyLimit) break;
            bool used=s.feedback[id]!=0;
            if(!used && signedInterest[id]<=0) continue;
            s.present[id]=1;
            out.pages.emplace(id,samples);
        }
        out.forwarded=unsigned(out.pages.size());
        std::map<uint32_t,Samples> built;
        if(cancelled()) return out;
        auto jobs=history.rank(s.revision,s.feedback,s.present,signedInterest,s.predict || !out.hints.empty(),budget,1);
        for(auto job:jobs) {
            if(cancelled()) return out;
            auto samples=&Delta::Get(job.id==0);
            built.emplace(job.id,samples);
            out.pages.emplace(job.id,samples);
        }
        recent.push(s.revision,s.slots,std::move(built));
        out.ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
        loadMs=std::max(.9*loadMs,out.ms);
        return out;
    }
};
}
