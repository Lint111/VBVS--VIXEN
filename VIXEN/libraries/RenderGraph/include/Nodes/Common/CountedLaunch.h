#pragma once

// A generated pass that launches only the invocations that have work (kernel transform T20; the
// manifest's `work` entry). Its shader has numbered parts: part 0 computes how many invocations each
// other part needs and writes one row per part into the counts buffer, parts 1..N run the body.

#include <vulkan/vulkan.h>

#include <cstdint>

namespace Vixen::RenderGraph {

/// One row of the counts buffer: what vkCmdDispatchIndirect reads, then the invocation count.
struct CountedLaunchRow {
    VkDispatchIndirectCommand groups;
    uint32_t invocations;
};
static_assert(sizeof(CountedLaunchRow) == 16, "the shader writes one uvec4 per part");

struct CountedLaunch {
    VkBuffer counts = VK_NULL_HANDLE;
    uint32_t parts = 0;
    uint32_t partPushOffset = 0;  // where the shader's `_Part` push value lives
    uint32_t waits = 0;           // bit N: part N+1 uses what an earlier part writes, or the other way round
};

/// A rectangle of the pass's full workgroup grid.
struct CountedLaunchTile {
    uint32_t baseX = 0, baseY = 0;
    uint32_t x = 0, y = 0, z = 1;
};

inline void CountedLaunchBarrier(VkCommandBuffer cmd, VkPipelineStageFlags sourceStage, VkAccessFlags sourceAccess,
                                 VkPipelineStageFlags destinationStage, VkAccessFlags destinationAccess) {
    const VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, sourceAccess, destinationAccess};
    vkCmdPipelineBarrier(cmd, sourceStage, destinationStage, 0, 1, &memory, 0, nullptr, 0, nullptr);
}

inline void SelectCountedPart(VkCommandBuffer cmd, VkPipelineLayout layout, const CountedLaunch& launch, uint32_t part) {
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, launch.partPushOffset, sizeof(part), &part);
}

/// Computes the counts. Record it once, before any part. The pipeline, the descriptor set and every
/// push value other than `_Part` are already bound, here and for the parts.
inline void RecordLaunchCounts(VkCommandBuffer cmd, VkPipelineLayout layout, const CountedLaunch& launch) {
    // Transfer: Dozen copies the launch sizes out of the buffer before it launches (dzn_CmdDispatchIndirect).
    constexpr VkPipelineStageFlags users = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                                           VK_PIPELINE_STAGE_TRANSFER_BIT;
    // The previous frame's launches may still read the counts.
    CountedLaunchBarrier(cmd, users, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_ACCESS_SHADER_WRITE_BIT);
    SelectCountedPart(cmd, layout, launch, 0u);
    vkCmdDispatch(cmd, 1, 1, 1);
    CountedLaunchBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, users,
                         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
}

/// Runs the parts in order: with the counted sizes, or over `tile` of the full grid when the pass has
/// to be cut into pieces. An invocation past its part's count returns at once, so both write the same.
/// The order between invocations is undefined either way; within one, the parts keep their order.
inline void RecordLaunchParts(VkCommandBuffer cmd, VkPipelineLayout layout, const CountedLaunch& launch,
                              const CountedLaunchTile* tile = nullptr) {
    for (uint32_t part = 0; part < launch.parts; ++part) {
        if ((launch.waits >> part) & 1u) {
            CountedLaunchBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        }
        SelectCountedPart(cmd, layout, launch, part + 1u);
        if (tile) vkCmdDispatchBase(cmd, tile->baseX, tile->baseY, 0, tile->x, tile->y, tile->z);
        else vkCmdDispatchIndirect(cmd, launch.counts, VkDeviceSize(part) * sizeof(CountedLaunchRow));
    }
}

} // namespace Vixen::RenderGraph
