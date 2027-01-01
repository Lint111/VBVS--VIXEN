#pragma once
#include <vulkan/vulkan.h>
#include <algorithm>
#include <bit>
#include <stdexcept>
#include <cstdint>

// The world-keyed light cache and the passes that fill it.
// codegen/LightNodes.cmake copies these four counts into the shaders.
namespace LightNodeCache {
constexpr uint32_t nodeCount=2097152, partCount=40960, movedMax=16, movedTicks=16;
constexpr uint32_t nodeBytes=32, spotBytes=8, walksPerCell=4;
constexpr VkDeviceSize sunOffset=VkDeviceSize(partCount+movedTicks*(movedMax+1))*nodeBytes;
constexpr VkDeviceSize fixedBytes=sunOffset+VkDeviceSize(nodeCount)*sizeof(uint32_t);
constexpr uint32_t Spots(uint32_t width,uint32_t height) { return ((width+3)/4)*((height+3)/4); }
constexpr uint32_t Walks(uint32_t width,uint32_t height) { return ((width+7)/8)*((height+7)/8)*walksPerCell; }
struct WalkBudget {
    uint32_t launches, spare;
    uint64_t mandatory, total;
};

// Scale the rotating sample set by the fraction of full quality funded.
// Visibility cannot be dropped, so the target is soft. Keep at least one
// complete walk for nonempty views and expose the resulting overrun.
constexpr WalkBudget Budget(uint32_t width, uint32_t height, uint32_t direct,
                            bool reservoir, uint32_t cap, uint32_t bounceMax) {
    const auto full = Walks(width, height);
    if (!full) return {};
    const uint64_t mandatory = uint64_t(width)*height*(1ull + std::max(direct,1u) + reservoir);
    const uint64_t cost = 3ull * bounceMax;
    const auto demand = mandatory + full*cost;
    const auto walks = std::max(1u, uint32_t(std::min<uint64_t>(full, uint64_t(cap)*full/demand)));
    const auto total = mandatory + walks*cost;
    return {walks, total < cap ? uint32_t(cap-total) : 0u, mandatory, total};
}
// Round the lookup tail to pairs of records. Only captures append an
// odd number of records, so the shader can recover both regions from
// the bound range and extent without an extra argument or descriptor.
constexpr VkDeviceSize SpotBytes(uint32_t width,uint32_t height) {
    return ((VkDeviceSize(Spots(width,height))+7)/8)*2*nodeBytes;
}
constexpr VkDeviceSize ObservationBytes(uint32_t width,uint32_t height) {
    return ((3ull*Walks(width,height)/4+1)|1ull)*nodeBytes;
}
constexpr VkDeviceSize Bytes(uint32_t width,uint32_t height,VkDeviceSize ceiling=UINT64_MAX) {
    const auto base=fixedBytes+SpotBytes(width,height);
    const auto fit=(ceiling-std::min(ceiling,base))/nodeBytes;
    if (fit<2) throw std::length_error("light cache binding cannot fit mandatory records");
    const auto demand=std::clamp<VkDeviceSize>(VkDeviceSize(width)*height,2,nodeCount);
    return base+std::min(std::bit_floor(fit),std::bit_ceil(demand))*nodeBytes;
}
// The stage keeps its descriptor set and push constants. Z names a pass.
inline void Record(VkCommandBuffer cmd,uint32_t parts,uint32_t oldParts,uint32_t width,uint32_t height,
                   uint32_t walks,bool keepHistory) {
    if (!walks) return;
    constexpr VkPipelineStageFlags stage=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkMemoryBarrier fence{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    fence.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
    fence.dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_SHADER_READ_BIT;
    auto pass=[&](uint32_t z,uint32_t items) {
        vkCmdPipelineBarrier(cmd,stage,stage,0,1,&fence,0,nullptr,0,nullptr);
        vkCmdDispatchBase(cmd,0,0,z,(items+63)/64,1,1);
    };
    if (!keepHistory) pass(4,nodeCount); // clear indirect flux before this frame's deposits
    pass(1,std::max(parts,oldParts));  // which parts moved
    pass(2,walks);       // walks deposit into the nodes
    pass(3,Spots(width,height));       // one shared lookup per 4x4 pixels
    vkCmdPipelineBarrier(cmd,stage,stage,0,1,&fence,0,nullptr,0,nullptr);
}
}
