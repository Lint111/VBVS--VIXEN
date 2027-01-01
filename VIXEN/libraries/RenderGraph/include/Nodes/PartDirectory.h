#pragma once
#include "Nodes/PublishedLight.h"
#include "Nodes/Delta.h"

namespace Vixen::RenderGraph::DistanceBricks {

// A request names a terminal in this exact ESVO. Propagate demand up
// before sorting so no child can displace its fallback on a tight budget.
inline std::vector<uint32_t> ResidentRows(const Layout& frame, size_t limit,
    std::span<const uint32_t> predicted, std::span<const float> scouts) {
    const auto& tree=*frame.world;
    if (tree.nodes.empty()) return {};
    std::vector<float> priority(tree.nodes.size());
    const auto& parents=frame.summaries->parents;
    auto request=[&](uint32_t node,float score) {
        for (auto i=node;i!=UINT32_MAX;i=parents[i]) {
            if (priority[i]>=score) break;
            priority[i]=score;
        }
    };
    const auto& view=frame.key.view;
    const float focal=std::max(std::abs(view.focalX),std::abs(view.focalY));
    auto projected=[&](uint32_t part,float score) {
        if (score<=0) return;
        auto node=tree.terminals[part];
        // Use the nearest face of the whole parent, including siblings.
        // A small leaf alone cannot justify substituting its ancestor.
        const glm::vec3 z(view.viewZx,view.viewZy,view.viewZz);
        while (focal>0 && parents[node]!=UINT32_MAX) {
            const auto parent=parents[node];
            const auto& row=frame.summaries->rows[parent];
            if (!(row[13]&1u)) break;
            const auto& b=tree.nodes[parent];
            const float nearZ=glm::dot(z,(b.low+b.high)*.5f)+view.viewZw-
                              glm::dot(glm::abs(z),(b.high-b.low)*.5f);
            if (nearZ<std::bit_cast<float>(row[3])*focal) break;
            node=parent;
        }
        request(node,score);
    };
    priority[0]=FLT_MAX;
    for (auto entry:frame.camera.entries) {
        auto part=entry.part&65535u;
        if (part>=frame.parts.size()) continue;
        const auto& p=frame.parts[part];
        const float pixels=glm::length(p.high-p.low)*focal/
                           std::max(entry.nearDepth,1.e-6f);
        projected(part,1.f+pixels);
    }
    for (float hit:scouts)
        if (hit>=1 && hit<=float(frame.parts.size())) request(tree.terminals[uint32_t(hit)-1],2.f);
    if (!predicted.empty()) {
        std::vector<float> weights(frame.selection.size());
        float rank=1.f;
        for (auto owner:predicted) {
            if (owner<weights.size()) weights[owner]=1.f+rank;
            rank-=1.f/float(predicted.size());
        }
        for (uint32_t i=0;i<frame.parts.size();++i)
            if (frame.parts[i].owner<weights.size()) projected(i,weights[frame.parts[i].owner]);
    }
    std::vector<uint32_t> rows;
    for (uint32_t i=0;i<priority.size();++i) if (priority[i]>0) rows.push_back(i);
    if (rows.size()>std::max<size_t>(1,limit)) {
        const auto end=rows.begin()+std::max<size_t>(1,limit);
        std::partial_sort(rows.begin(),end,rows.end(),[&](auto a,auto b) {
            return priority[a]!=priority[b] ? priority[a]>priority[b] : a<b;
        });
        rows.erase(end,rows.end());
        std::sort(rows.begin(),rows.end());
    }
    return rows;
}

// Addresses are words relative to the start of the recipe buffer. The footer
// is relative to its allocated end, so growth and ring reuse need no new binding.
struct Directory {
    static constexpr size_t footer = 46 + sizeof(SunCuts)/sizeof(float);
    const Layout& layout;
    size_t samples, pageStart, parts, bins, refs, tiles, ranks, fields, nodes, words;

    size_t scoutAt, scoutCount;
    std::vector<uint32_t> resident;
    Directory(const Layout& frame, size_t prefix, size_t capacity=SIZE_MAX,
              size_t spare=0, std::span<const uint32_t> predicted={},
              std::span<const float> scouts={}) : layout(frame) {
        samples = std::bit_ceil(prefix);
        // Eight-word nodes and the hot bounds prefix of each 24-word
        // part occupy one aligned 32-byte sector, including after an edit.
        size_t end = samples + frame.sources->records.size();
        pageStart = end + ((0u-end-frame.pages.size()*Delta::Words)&7u);
        parts = pageStart + frame.pages.size()*Delta::Words;
        bins = parts + frame.parts.size()*(sizeof(Part)/sizeof(float));
        refs = (bins + frame.light->offsets.size()+1u) & ~size_t(1);
        tiles = refs + 2*frame.light->entries.size();
        ranks = (tiles + frame.camera.offsets.size()+1u) & ~size_t(1);
        fields = ranks + 2*frame.camera.entries.size();
        nodes = (fields + frame.selection.size()+7u) & ~size_t(7);
        // One link per branch carries parent, packed address and revisions.
        scoutAt = nodes + 12*frame.world->nodes.size() + frame.parts.size()+1;
        constexpr auto stride=sizeof(NodeSummary)/sizeof(float);
        const auto required=scoutAt+footer;
        const auto free=capacity-std::min(capacity,required);
        scoutCount=std::min({spare,frame.parts.size(),free/(stride+1)});
        resident=ResidentRows(frame,(free-scoutCount)/stride,predicted,scouts);
        words=required+scoutCount+stride*resident.size();
    }

    template<class Write>
    void publish(size_t capacity, float phase, bool writeParts, bool writeTree, Write write) const {
        if (capacity < words) throw std::length_error("part directory capacity");
        const auto bits = [](size_t n) { return std::bit_cast<float>(uint32_t(n)); };
        const auto& key = layout.key;
        const auto& view = key.view;
        const auto& sun = key.sun;
        const auto& projection = layout.projection;
        const auto& world = layout.world->nodes;
        const auto& source = *layout.sources;
        write(capacity-footer, std::array<float,2>{bits(source.solarPart != UINT32_MAX), bits(0x44524701u)});
        write(capacity-footer+2, std::span(layout.cuts.get(),1));
        write(capacity-41, std::array<float,2>{bits(source.root),bits(samples)});
        if (writeParts) {
            write(parts,layout.parts);
            write(bins,layout.light->offsets);
            write(refs,layout.light->entries);
        }
        write(tiles,layout.camera.offsets);
        write(ranks,layout.camera.entries);
        write(fields,layout.selection);
        if (writeTree) {
            write(nodes,world);
            write(nodes+12*world.size(),layout.world->terminals);
        }
        std::vector<uint32_t> links(4*world.size());
        const auto& summaries=*layout.summaries;
        for (size_t i=0;i<world.size();++i) {
            links[4*i]=summaries.parents[i];
            links[4*i+1]=UINT32_MAX;
            links[4*i+2]=summaries.rows[i][11];
            links[4*i+3]=summaries.rows[i][12];
        }
        write(scoutAt-1,std::array{uint32_t(scoutCount)});
        if (scoutCount) write(scoutAt,std::vector<float>(scoutCount));
        size_t cursor=scoutAt+scoutCount;
        for (auto i:resident) {
            links[4*i+1]=uint32_t(cursor);
            write(cursor,summaries.rows[i]);
            cursor+=summaries.rows[i].size();
        }
        write(nodes+8*world.size(),links);
        auto u = projection.x * projection.scale.x, v = projection.y * projection.scale.y;
        float plane = 0;
        if (!world.empty()) {
            const auto& root=world.front();
            plane=glm::dot((root.high+root.low)*.5f,projection.z) +
                  glm::dot((root.high-root.low)*.5f,glm::abs(projection.z)) + 1.f;
        }
        std::array<float,29> header{
            bits(nodes),bits(world.size()),plane,view.centerX*2.f,view.centerY*2.f,
            bits(key.recipe),bits(key.instances),phase,
            bits(samples),bits(parts),bits(bins),bits(refs),
            u.x,u.y,u.z,projection.bias.x,
            v.x,v.y,v.z,projection.bias.y,
            sun.x,sun.y,sun.z,bits(layout.parts.size()),
            bits(tiles),bits(ranks),bits(view.tilesX),view.tileSize,bits(fields)};
        write(capacity-header.size(),header);
    }
};
}
