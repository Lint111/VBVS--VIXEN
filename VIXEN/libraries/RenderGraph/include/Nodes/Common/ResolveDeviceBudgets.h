#pragma once

#include "Generated/RenderSettings.g.h"
#include "Nodes/Common/GpuChunkCost.h"
#include <algorithm>
#include <bit>
#include <cstdint>

namespace Vixen::RenderGraph {

// The visibility wave runs 64 lanes per measured group. Use its cost as a
// proxy for ray throughput. Before calibration, use the adapter's resident
// hit-record capacity. Neither estimate is a hard deadline.
inline uint32_t ResolveRayTarget(const Settings::DeviceBudgetsRow& policy,
    uint32_t pin, uint64_t hitCapacity, uint64_t frameNs, double groupNs,
    double utilization, uint32_t previous) {
    if (pin) return pin;
    const double units = frameNs && groupNs > 0 ? double(frameNs) * 64 / groupNs : double(hitCapacity);
    const double target = units * policy.lighting_share / std::max(1.0, utilization);
    const auto next = uint32_t(std::clamp(target, 1.0, double(UINT32_MAX)));
    if (previous && std::abs(double(next)-previous) <= previous*GpuChunkCost::kHysteresis)
        return previous;
    return next;
}

inline uint64_t DirectoryCapacity(uint64_t available, uint64_t range,
    uint64_t atlas, uint64_t history, uint32_t slots, float headroom) {
    available-=std::min(available,atlas);
    available-=std::min(available,history);
    const auto share=available/std::max(1u,slots);
    const auto usable=share-uint64_t(double(share)*std::clamp(headroom,0.f,1.f));
    return std::bit_floor(std::min(usable,range))/sizeof(float);
}

struct UploadLimits {
    uint64_t staging, bytes;
    uint32_t uploads, commands;
};

inline UploadLimits ResolveUploads(const Settings::DeviceBudgetsRow& policy,
    uint64_t heap, uint64_t range, uint32_t allocations, uint64_t frameNs, uint64_t submissionNs) {
    const auto staging = std::max<uint64_t>(1, uint64_t(double(heap)*policy.staging_share));
    const auto commands = uint32_t(std::clamp<uint64_t>(
        frameNs/std::max<uint64_t>(1,submissionNs),1,std::max(1u,allocations)));
    // No more than one submission's share of the staging window per batch.
    const auto bytes = std::max<uint64_t>(1,std::min({range, staging/commands,
        uint64_t(double(staging)*policy.upload_share)}));
    const auto uploads = std::max(1u,uint32_t(allocations*policy.staging_share)/commands);
    return {staging,bytes,uploads,commands};
}
}
