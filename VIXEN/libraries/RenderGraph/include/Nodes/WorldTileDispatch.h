#pragma once
#include <vulkan/vulkan.h>
#include <algorithm>

namespace WorldTileDispatch {
constexpr uint32_t tileCount=40960, pathCount=32768, cells=64;
constexpr uint32_t tileBytes=128;
constexpr uint32_t directoryBytes=(32+pathCount/64)*4+tileCount*tileBytes+pathCount*64;
constexpr uint32_t bytes=directoryBytes+tileCount*cells*32;
constexpr uint32_t waves=5, queries=waves*3+2;
// The stage keeps its current descriptor set and push constants. Z names
// a subpass, independent of either screen dimensions or the launch count.
inline void Record(VkCommandBuffer cmd,uint32_t current,uint32_t previous,VkQueryPool clock=VK_NULL_HANDLE) {
    constexpr VkPipelineStageFlags stage=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkMemoryBarrier fence{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    fence.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
    fence.dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_SHADER_READ_BIT;
    if (clock) vkCmdResetQueryPool(cmd,clock,0,queries);
    auto pass=[&](uint32_t z,uint32_t groups) {
        vkCmdPipelineBarrier(cmd,stage,stage,0,1,&fence,0,nullptr,0,nullptr);
        if (clock) vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,clock,z-1);
        vkCmdDispatchBase(cmd,0,0,z,groups,1,1);
    };
    for (uint32_t depth=0;depth<waves;++depth) {
        pass(3*depth+1,pathCount/64); // trace into the shared Part list
        pass(3*depth+2,pathCount/64); // bin
        pass(3*depth+3,(current+63)/64); // once per occupied tile
    }
    pass(16,pathCount/64); // terminal receiver
    pass(17,std::max(previous,current)); // one group per tile, one lane per cell
    vkCmdPipelineBarrier(cmd,stage,stage,0,1,&fence,0,nullptr,0,nullptr);
}
}
