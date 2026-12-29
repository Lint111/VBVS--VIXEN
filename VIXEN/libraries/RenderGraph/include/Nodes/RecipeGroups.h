#pragma once
#include "RecipeSchedule.h"
#include <span>

namespace Vixen::RenderGraph::RecipeJit {
// Group on interned shape IDs, then materialize a structural key just
// once per distinct set. The wide path has no fixed catalogue limit.
template<class ChunkAt>
std::map<Key,std::vector<uint32_t>> groupTiles(
        const std::vector<Shape>& shapes,const std::map<Shape,uint32_t>& tags,
        std::span<const uint32_t> offsets,ChunkAt chunkAt) {
    std::map<Key,std::vector<uint32_t>> result;
    std::vector<uint32_t> ids;
    for(auto& shape:shapes) ids.push_back(tags.at(shape));
    if(tags.size()<=64) {
        std::map<uint64_t,std::vector<uint32_t>> bins;
        for(uint32_t tile=0;tile+1<offsets.size();++tile) {
            uint64_t mask=0;
            for(auto i=offsets[tile];i<offsets[tile+1];++i)
                mask|=uint64_t(1)<<ids[chunkAt(i)];
            if(mask) bins[mask].push_back(tile);
        }
        for(auto& [mask,tiles]:bins) {
            Key key;
            for(auto& [shape,id]:tags)
                if(mask&(uint64_t(1)<<id)) key.insert(shape);
            result.emplace(std::move(key),std::move(tiles));
        }
    } else {
        for(uint32_t tile=0;tile+1<offsets.size();++tile) {
            Key key;
            for(auto i=offsets[tile];i<offsets[tile+1];++i)
                key.insert(shapes.at(chunkAt(i)));
            if(!key.empty()) result[std::move(key)].push_back(tile);
        }
    }
    return result;
}
}
