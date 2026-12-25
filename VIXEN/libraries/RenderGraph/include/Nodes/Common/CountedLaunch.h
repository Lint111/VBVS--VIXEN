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

/// Records the counting launch and the parts. The pipeline, the descriptor set and every push value
/// other than `_Part` are already bound.
inline void RecordCountedLaunch(VkCommandBuffer cmd, VkPipelineLayout layout, const CountedLaunch& launch) {
    const auto barrier = [cmd](VkPipelineStageFlags sourceStage, VkAccessFlags sourceAccess,
                               VkPipelineStageFlags destinationStage, VkAccessFlags destinationAccess) {
        const VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, sourceAccess, destinationAccess};
        vkCmdPipelineBarrier(cmd, sourceStage, destinationStage, 0, 1, &memory, 0, nullptr, 0, nullptr);
    };
    const auto selectPart = [&](uint32_t part) {
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, launch.partPushOffset, sizeof(part), &part);
    };
    constexpr VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    constexpr VkPipelineStageFlags indirect = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;

    // The previous frame's launches may still read the counts.
    barrier(compute | indirect, VK_ACCESS_SHADER_WRITE_BIT, compute, VK_ACCESS_SHADER_WRITE_BIT);
    selectPart(0u);
    vkCmdDispatch(cmd, 1, 1, 1);
    barrier(compute, VK_ACCESS_SHADER_WRITE_BIT, compute | indirect,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);

    for (uint32_t part = 0; part < launch.parts; ++part) {
        if ((launch.waits >> part) & 1u) {
            barrier(compute, VK_ACCESS_SHADER_WRITE_BIT, compute,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        }
        selectPart(part + 1u);
        vkCmdDispatchIndirect(cmd, launch.counts, VkDeviceSize(part) * sizeof(CountedLaunchRow));
    }
}

} // namespace Vixen::RenderGraph
