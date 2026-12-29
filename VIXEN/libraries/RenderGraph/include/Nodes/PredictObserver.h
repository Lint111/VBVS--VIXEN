#pragma once
#include "RecipeStreaming.h"

namespace Vixen::RenderGraph::RecipeJit {
struct Observer {
    using Clock=std::chrono::steady_clock;
    Latest<Snapshot,Prepared> planner{Planner{}};
    Pose last{},older{};
    Clock::time_point tick{};
    double compileMs=0;
    std::optional<Prepared> prepared;
    std::shared_ptr<const DistanceBricks::Atlas> catalogue;
    uint64_t revision=0;
    void observe(std::shared_ptr<const DistanceBricks::Layout> source,
                 const DistanceBricks::Atlas& atlas,
                 const std::vector<DistanceBricks::Slot>& stored,unsigned slot,
                 const std::map<uint32_t,double>& predictions) {
        auto start=Clock::now();
        const auto& layout=*source;
        auto current=pose(layout.key.view);
        bool initial=tick==Clock::time_point{};
        if(initial) last=older=current;
        double frameMs=initial?16.:std::chrono::duration<double,std::milli>(start-tick).count();
        tick=start;
        Motion motion(last,current,older);
        older=last;
        last=current;
        prepared=planner.take();
        bool late=!initial && !prepared;
        bool cancel=prepared && (prepared->revision!=layout.key.recipe ||
            prepared->instances!=layout.key.instances || prepared->slot!=slot ||
            prepared->hints!=predictions || prepared->count!=layout.selection.size() ||
            !prepared->motion.accept(current));
        size_t discarded=cancel ? prepared->pages.size() : 0;
        if(cancel) prepared.reset();
        auto next=unsigned((slot+1)%stored.size());
        if(!catalogue || revision!=layout.key.recipe) {
            catalogue=std::make_shared<const DistanceBricks::Atlas>(atlas);
            revision=layout.key.recipe;
        }
        // Signed edits are mandatory for every consumer. Feedback is the
        // retired slot's exact edit demand, never inferred for intact areas.
        Snapshot snapshot{revision,layout.key.instances,next,unsigned(stored.size()),
                          unsigned(stored[slot].pageKeys.size()),frameMs,compileMs,true,
                          motion,std::move(source),catalogue,predictions,{0,0},{0,0}};
        for(auto sign:layout.pages) snapshot.feedback[sign<0]=1;
        for(auto sign:stored[next].pageKeys) snapshot.present[sign<0]=1;
        planner.submit(std::move(snapshot));
        std::printf("[PREDICT] slot=%u accepted=%d late=%d cancel=%d discarded=%zu owners=%zu groups=%zu ready=%zu forwarded=%u ms=%.4f\n",
            slot,int(bool(prepared)),int(late),int(cancel),discarded,prepared?prepared->owners.size():0,
            prepared?prepared->groups:0,prepared?prepared->pages.size():0,prepared?prepared->forwarded:0,prepared?prepared->ms:0.);
    }
};
}
