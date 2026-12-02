#pragma once

#include <cstddef>

#ifndef UNDERSET_NATIVE_BENCHMARK
#define UNDERSET_NATIVE_BENCHMARK 0
#endif

#if UNDERSET_NATIVE_BENCHMARK

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace Vixen::PrepareCompileProbe {

enum class PipelineKind : std::size_t { Compute, Graphics, RayTracing };

struct NodeCounters {
    std::uint64_t pipelineRequests[3]{};
    std::uint64_t pipelineHits[3]{};
    std::uint64_t pipelineMisses[3]{};
    std::uint64_t pipelinesCreated[3]{};
    std::uint64_t spirvRequests{};
    std::uint64_t shaderModuleHits{};
    std::uint64_t shaderModuleMisses{};
    std::uint64_t spirvBytes{};
    std::uint64_t shaderCompileCacheHits{};
    std::uint64_t shaderCompileCacheMisses{};
};

inline thread_local NodeCounters* activeNodeCounters = nullptr;
inline thread_local const char* activeNodeName = nullptr;

inline bool Enabled() noexcept {
    static const bool enabled = [] {
        const char* value = std::getenv("VIXEN_PREP_NODE_STATS");
        return value && *value && *value != '0';
    }();
    return enabled;
}

inline const char* ActiveNodeName() noexcept {
    return activeNodeName ? activeNodeName : "<outside-node>";
}

inline void RecordPipelineRequest(PipelineKind kind, bool hit) noexcept {
    if (!activeNodeCounters) return;
    const auto index = static_cast<std::size_t>(kind);
    ++activeNodeCounters->pipelineRequests[index];
    if (hit) ++activeNodeCounters->pipelineHits[index];
    else ++activeNodeCounters->pipelineMisses[index];
}

inline void RecordPipelineCreated(PipelineKind kind) noexcept {
    if (activeNodeCounters) ++activeNodeCounters->pipelinesCreated[static_cast<std::size_t>(kind)];
}

inline void RecordSpirvRequest(std::size_t bytes, bool moduleCacheHit) noexcept {
    if (!activeNodeCounters) return;
    ++activeNodeCounters->spirvRequests;
    activeNodeCounters->spirvBytes += bytes;
    if (moduleCacheHit) ++activeNodeCounters->shaderModuleHits;
    else ++activeNodeCounters->shaderModuleMisses;
}

inline void RecordShaderCompileCacheLookup(bool hit) noexcept {
    if (!activeNodeCounters) return;
    if (hit) ++activeNodeCounters->shaderCompileCacheHits;
    else ++activeNodeCounters->shaderCompileCacheMisses;
}

class ScopedNode {
public:
    explicit ScopedNode(const char* name, bool frameThread) noexcept
        : name_(name), frameThread_(frameThread), enabled_(Enabled()), start_(Clock::now()) {
        if (enabled_) {
            previousCounters_ = activeNodeCounters;
            previousName_ = activeNodeName;
            activeNodeCounters = &counters_;
            activeNodeName = name_;
        }
    }

    ~ScopedNode() {
        if (!enabled_) return;
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start_).count();
        std::fprintf(stderr,
            "[PREP_NODE] node=%s ms=%.3f thread=%s "
            "compute_requests=%llu compute_hits=%llu compute_misses=%llu compute_created=%llu "
            "graphics_requests=%llu graphics_hits=%llu graphics_misses=%llu graphics_created=%llu "
            "raytracing_requests=%llu raytracing_hits=%llu raytracing_misses=%llu raytracing_created=%llu "
            "spirv_requests=%llu spirv_bytes=%llu module_hits=%llu module_misses=%llu "
            "shader_cache_hits=%llu shader_cache_misses=%llu\n",
            name_, ms, frameThread_ ? "frame" : "worker",
            static_cast<unsigned long long>(counters_.pipelineRequests[0]),
            static_cast<unsigned long long>(counters_.pipelineHits[0]),
            static_cast<unsigned long long>(counters_.pipelineMisses[0]),
            static_cast<unsigned long long>(counters_.pipelinesCreated[0]),
            static_cast<unsigned long long>(counters_.pipelineRequests[1]),
            static_cast<unsigned long long>(counters_.pipelineHits[1]),
            static_cast<unsigned long long>(counters_.pipelineMisses[1]),
            static_cast<unsigned long long>(counters_.pipelinesCreated[1]),
            static_cast<unsigned long long>(counters_.pipelineRequests[2]),
            static_cast<unsigned long long>(counters_.pipelineHits[2]),
            static_cast<unsigned long long>(counters_.pipelineMisses[2]),
            static_cast<unsigned long long>(counters_.pipelinesCreated[2]),
            static_cast<unsigned long long>(counters_.spirvRequests),
            static_cast<unsigned long long>(counters_.spirvBytes),
            static_cast<unsigned long long>(counters_.shaderModuleHits),
            static_cast<unsigned long long>(counters_.shaderModuleMisses),
            static_cast<unsigned long long>(counters_.shaderCompileCacheHits),
            static_cast<unsigned long long>(counters_.shaderCompileCacheMisses));
        activeNodeCounters = previousCounters_;
        activeNodeName = previousName_;
    }

    ScopedNode(const ScopedNode&) = delete;
    ScopedNode& operator=(const ScopedNode&) = delete;

private:
    using Clock = std::chrono::steady_clock;
    NodeCounters counters_{};
    NodeCounters* previousCounters_ = nullptr;
    const char* previousName_ = nullptr;
    const char* name_;
    bool frameThread_;
    bool enabled_;
    Clock::time_point start_;
};

} // namespace Vixen::PrepareCompileProbe

#else

namespace Vixen::PrepareCompileProbe {
enum class PipelineKind : unsigned char { Compute, Graphics, RayTracing };
inline constexpr bool Enabled() noexcept { return false; }
inline constexpr const char* ActiveNodeName() noexcept { return "<outside-node>"; }
inline constexpr void RecordPipelineRequest(PipelineKind, bool) noexcept {}
inline constexpr void RecordPipelineCreated(PipelineKind) noexcept {}
inline constexpr void RecordSpirvRequest(std::size_t, bool) noexcept {}
inline constexpr void RecordShaderCompileCacheLookup(bool) noexcept {}
class ScopedNode {
public:
    explicit constexpr ScopedNode(const char*, bool) noexcept {}
};
} // namespace Vixen::PrepareCompileProbe

#endif
