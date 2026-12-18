// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
#pragma once

#include <algorithm>
#include "EnvironmentFlags.h"
#include <stdexcept>
#include "KernelDispatch/TaskDependencyGraph.h"
#include <vector>
#include "Core/FrameSyncSchedule.h"
#include "Core/FrameSyncScheduler.h"   // BuildScheduleFromTimelines
#include "Data/PassStep.h"

namespace Vixen::RenderGraph {

/// Bake intra-pass barriers for an ordered pass list by mapping each pass to its own
/// groupId and reusing the P2 scheduler core. Consumers replay schedule.groups[i].entryBarriers
/// before pass i; the timeline SyncEdges are intentionally ignored (single command buffer).
[[nodiscard]] inline FrameSyncSchedule BuildPassGroupSchedule(const std::vector<PassStep>& passes) {
    std::vector<ResourceTimeline> timelines;
    auto findOrAdd = [&](const Resource* res, bool isImage) -> ResourceTimeline& {
        for (auto& t : timelines) if (t.resource == res) return t;
        timelines.push_back(ResourceTimeline{res, isImage, {}});
        return timelines.back();
    };
    for (uint32_t i = 0; i < passes.size(); ++i) {
        for (const PassResourceAccess& a : StepAccesses(passes[i])) {
            if (a.resource == nullptr || a.kind == AccessKind::None) continue;
            findOrAdd(a.resource, a.isImage).accesses.push_back(ResourceAccessPoint{i, a.kind});
        }
    }
    return BuildScheduleFromTimelines(timelines, static_cast<uint32_t>(passes.size()));
}

// Compiled once per group. Each wave enters through one barrier dependency,
// then records all its independent commands with no intervening barriers.
struct PassWave {
    std::vector<uint32_t> passes;
    std::vector<VkMemoryBarrier2> barriers;
};

[[nodiscard]] inline std::vector<PassWave> BuildPassWaves(const std::vector<PassStep>& passes) {
    // Wave scheduling needs one class per resource; the default in-order path never did.
    for (uint32_t i = 0; i < passes.size(); ++i)
        for (const auto& a : StepAccesses(passes[i]))
            for (uint32_t j = 0; j < i; ++j)
                for (const auto& b : StepAccesses(passes[j]))
                    if (a.resource && a.resource == b.resource && a.isImage != b.isImage &&
                        a.kind != AccessKind::None && b.kind != AccessKind::None)
                        throw std::invalid_argument("Resource used as both buffer and image");
    const auto schedule = BuildPassGroupSchedule(passes);
    if (!schedule.valid)
        throw std::invalid_argument("Invalid pass resource timeline: " + DescribeScheduleFault(
            schedule.fault, [](uint32_t g) { return "pass " + std::to_string(g); },
            [](const Resource* r) { return "resource " + std::to_string(reinterpret_cast<std::uintptr_t>(r)); }));

    // Use the same DAG as graph tasks. A complete compute buffer access list is
    // the scheduling contract. Graphics, image layouts and untyped steps retain
    // their exact places and cannot be crossed in either direction.
    KernelDispatch::TaskDependencyGraph graph;
    const auto id = [](uint32_t i) { return KernelDispatch::TaskId{uint64_t{i} + 1, 0}; };
    uint32_t begin = 0;
    for (uint32_t i = 0; i < passes.size(); ++i) {
        graph.AddTask(id(i));
        if (begin) graph.AddEdge(id(begin - 1), id(i));
        const auto& accesses = StepAccesses(passes[i]);
        const bool known = std::holds_alternative<ComputePassStep>(passes[i]) &&
            !accesses.empty() && std::all_of(accesses.begin(), accesses.end(), [](const auto& a) {
                return a.resource && !a.isImage &&
                    (a.kind == AccessKind::ComputeStorageRead ||
                     a.kind == AccessKind::ComputeStorageWrite ||
                     a.kind == AccessKind::ComputeStorageReadWrite);
            });
        if (!known) {
            for (uint32_t j = begin; j < i; ++j) graph.AddEdge(id(j), id(i));
            begin = i + 1;
        }
    }
    for (const auto& edge : schedule.edges)
        graph.AddEdge(id(edge.fromGroup), id(edge.toGroup));

    std::vector<PassWave> waves;
    size_t recorded = 0;
    for (const auto& level : graph.GetParallelLevels()) {
        auto& wave = waves.emplace_back();
        for (const auto& task : level) {
            const auto i = static_cast<uint32_t>(task.owner - 1);
            const auto& barriers = schedule.groups[i].entryBarriers;
            wave.passes.push_back(i);
            for (const auto& barrier : barriers) {
                if (barrier.isImage) continue; // Layouts belong to the render target owner.
                VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                memory.srcStageMask = barrier.src.stage;
                memory.srcAccessMask = barrier.src.access;
                memory.dstStageMask = barrier.dst.stage;
                memory.dstAccessMask = barrier.dst.access;
                wave.barriers.push_back(memory);
            }
            ++recorded;
        }
    }
    if (recorded != passes.size()) throw std::logic_error("Cyclic compute pass schedule");
    return waves;
}

// How a PassGroupNode records its passes. Default (VIXEN_PASS_WAVES unset or 0): the original
// in-order record with the per-pass entry barriers. VIXEN_PASS_WAVES=1: independent compute
// passes grouped into waves.
struct PassRecordingPlan {
    bool useWaves = false;
    FrameSyncSchedule schedule;   // default path
    std::vector<PassWave> waves;  // wave path
};

[[nodiscard]] inline bool PassWavesEnabled() {
    return Vixen::Core::Env::EnabledOrDefault("VIXEN_PASS_WAVES", false);
}

[[nodiscard]] inline PassRecordingPlan BuildPassRecordingPlan(const std::vector<PassStep>& passes) {
    PassRecordingPlan plan;
    plan.useWaves = PassWavesEnabled();
    if (plan.useWaves) plan.waves = BuildPassWaves(passes);
    else plan.schedule = BuildPassGroupSchedule(passes);
    return plan;
}

} // namespace Vixen::RenderGraph
