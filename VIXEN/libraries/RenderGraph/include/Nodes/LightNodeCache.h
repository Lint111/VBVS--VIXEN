#pragma once
#include <vulkan/vulkan.h>
#include <algorithm>
#include <cstdint>

// The world-keyed light cache and the passes that fill it.
// codegen/LightNodes.cmake copies these four counts into the shaders.
namespace LightNodeCache {
constexpr uint32_t nodeCount=2097152, partCount=40960, movedMax=16, movedTicks=16;
constexpr uint32_t nodeBytes=32, spotBytes=8, walksPerCell=4;
constexpr VkDeviceSize sunOffset=VkDeviceSize(nodeCount+partCount+movedTicks*(movedMax+1))*nodeBytes;
constexpr VkDeviceSize fixedBytes=sunOffset+VkDeviceSize(nodeCount)*sizeof(uint32_t);
constexpr uint32_t Spots(uint32_t width,uint32_t height) { return ((width+3)/4)*((height+3)/4); }
constexpr uint32_t Walks(uint32_t width,uint32_t height) { return ((width+7)/8)*((height+7)/8)*walksPerCell; }
struct WalkBudget {
    uint32_t launches, spare;
};

// Primary and direct visibility remain mandatory even when they alone
// exceed the frame target. Only whole indirect walks use the remainder.
constexpr WalkBudget Budget(uint32_t width, uint32_t height, uint32_t direct,
                            bool reservoir, uint32_t cap, uint32_t bounceMax) {
    const uint64_t pixels = uint64_t(width) * height;
    const uint64_t perPixel = 1ull + std::max(direct, 1u) + reservoir;
    if (pixels > cap / perPixel) return {};
    const auto available = cap - uint32_t(pixels * perPixel);
    // Each surface can trace onward, to a direct source and to a lamp.
    const uint32_t cost = 3u * bounceMax; // schema range 1..4
    const auto launches = std::min(Walks(width, height), available / cost);
    return {launches, available - launches * cost};
}
constexpr VkDeviceSize Bytes(uint32_t width,uint32_t height) {
    return fixedBytes+VkDeviceSize(Spots(width,height))*spotBytes;
}
// The stage keeps its descriptor set and push constants. Z names a pass.
inline void Record(VkCommandBuffer cmd,uint32_t parts,uint32_t oldParts,uint32_t width,uint32_t height) {
    constexpr VkPipelineStageFlags stage=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkMemoryBarrier fence{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    fence.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
    fence.dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_SHADER_READ_BIT;
    auto pass=[&](uint32_t z,uint32_t items) {
        vkCmdPipelineBarrier(cmd,stage,stage,0,1,&fence,0,nullptr,0,nullptr);
        vkCmdDispatchBase(cmd,0,0,z,(items+63)/64,1,1);
    };
    pass(1,std::max(parts,oldParts));  // which parts moved
    pass(2,Walks(width,height));       // walks deposit into the nodes
    pass(3,Spots(width,height));       // one shared lookup per 4x4 pixels
    vkCmdPipelineBarrier(cmd,stage,stage,0,1,&fence,0,nullptr,0,nullptr);
}
}
