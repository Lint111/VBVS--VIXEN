#pragma once
#include "Nodes/PublishedLight.h"
#include "Nodes/Delta.h"

namespace Vixen::RenderGraph::DistanceBricks {

// Addresses are words relative to the start of the recipe buffer. The footer
// is relative to its allocated end, so growth and ring reuse need no new binding.
struct Directory {
    static constexpr size_t footer = 46 + sizeof(SunCuts)/sizeof(float);
    const Layout& layout;
    size_t samples, pageStart, parts, bins, refs, tiles, ranks, fields, nodes, words;

    Directory(const Layout& frame, size_t prefix) : layout(frame) {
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
        // Branches, summaries, parent links, then the part-to-terminal
        // lookup used by both projected tile lists. No extra descriptor.
        words = nodes + 25*frame.world->nodes.size() + frame.parts.size() + footer;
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
            write(nodes+24*world.size(),layout.summaries->parents);
            write(nodes+25*world.size(),layout.world->terminals);
        }
        if (writeTree || writeParts) write(nodes+8*world.size(),layout.summaries->rows);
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
