#pragma once

#ifndef UNDERSET_NATIVE_BENCHMARK
#define UNDERSET_NATIVE_BENCHMARK 0
#endif

#if !UNDERSET_NATIVE_BENCHMARK

// The public type stays source-compatible for application code, while normal builds have no
// storage, environment access, CSV state, or out-of-line symbols for the recorder.
class PerfCsvWriter {
public:
    struct WholesaleMetrics {};
    struct PassSource {};
    struct FrameCounters {};

    constexpr PerfCsvWriter() noexcept = default;
    constexpr bool IsEnabled() const noexcept { return false; }
    template <typename... Args>
    constexpr void RecordFrame(Args&&...) noexcept {}
    constexpr void Flush() noexcept {}
    template <typename... Args>
    constexpr void RecordWindowSamples(Args&&...) noexcept {}
};

#else

// CSV and raw GPU intervals share one read of the just-retired pass queries.
#include <map>
#include <memory>
#include <optional>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace Vixen::RenderGraph { class GPUPerformanceLogger; class GPUQueryManager; }

class PerfCsvWriter {
public:
    struct WholesaleMetrics {
        uint32_t desiredMask = 0;
        uint32_t readyMask = 0;
        uint32_t generation = 0;
        uint64_t allocatedCapacityBytes = 0;
        uint64_t populatedShaderReadableBytes = 0;
        uint64_t reusablePopulatedBytes = 0;
        uint64_t wholeBufferUploadBytes = 0;
        uint64_t channelPoolPopulatedBytes = 0;
        uint64_t brickLookupPopulatedBytes = 0;
        uint64_t mipPoolPopulatedBytes = 0;
        uint64_t tierRefPopulatedBytes = 0;
        uint64_t occupancyGridPopulatedBytes = 0;
        uint64_t residentSignatureFnv64 = 0;
    };
    // One GPU-timed pass to record each frame, named for its CSV column
    // (e.g. {"esvo_traverse_shade_ms", node->GetGPUPerformanceLogger()}).
    struct PassSource {
        std::string columnName;
        std::shared_ptr<Vixen::RenderGraph::GPUQueryManager> queries;
        std::string pass;
        uint32_t slot = UINT32_MAX;
        PassSource(std::string column, const Vixen::RenderGraph::GPUPerformanceLogger* logger = nullptr);
    };

    struct WindowMetrics {
        double gpuWaitMs = 0.0;
        double paceWaitMs = 0.0;
        double gpuBoundShare = 0.0;
        uint64_t windowCount = 0;
        double windowPredictedMs = 0.0;
        double windowActualMs = 0.0;
        double windowErrorP95Ms = 0.0;
        double windowErrorP50Relative = 0.0;
        double windowErrorP95Relative = 0.0;
        double windowErrorP50Ms = 0.0;
        // Violation = predicted > actual per window (must be 0); unused = actual - predicted
        // where actual >= predicted; utilisation = sum(min(predicted, actual)) / sum(actual).
        uint64_t windowViolationCount = 0;
        double windowViolationMs = 0.0;
        double windowUnusedMs = 0.0;
        double windowUtilisation = 0.0;
    };

    // Per-frame event counts for the frame-pipeline ledger (design fb-framepipe1 section 5.1,
    // R851.7): how much CPU-to-GPU work one frame does, so lanes that remove it show a number.
    struct FrameCounters {
        uint64_t mappedBufferAccesses = 0;  ///< per-frame mapped buffer accesses (proxy for buffers written)
        uint64_t mappedBufferBytes = 0;     ///< bytes of the mapped buffers those accesses returned
        uint64_t descriptorUpdates = 0;     ///< vkUpdateDescriptorSets calls
        uint64_t commandRecordings = 0;     ///< command buffer recordings (vkBeginCommandBuffer)
        uint64_t queueSubmits = 0;          ///< vkQueueSubmit2 calls
        uint64_t gpuRetireWaits = 0;        ///< blocking GPU-retire waits on the frame thread
        uint64_t framePaceWaits = 0;        ///< pace sleeps (0 or 1)
        /// sn-recipecount1: FNV-1a of the exact frame inputs (camera, instance epoch, light rows, recipe-table
        /// generation), see Debug/FrameInputHash.h; equal values on consecutive rows are repeated frames.
        uint64_t frameInputHash = 0;
        /// Sub-pixel jitter (input pixels) applied this frame; 0,0 when jitter is off. Appended after the hash.
        float jitterXPx = 0.0f;
        float jitterYPx = 0.0f;
    };

    // Where the frame period went outside the GPU passes (sn-tickgap1). All in ms, measured by the main loop on
    // the steady clock. The period (cpu_frame_time_ms) runs from one RecordFrame to the next, which sits inside
    // PostTick, so one period is: this frame's pre-tick + update + render (render holds pace_wait_ms) + the
    // head of PostTick, plus the previous frame's tail (RecordFrame to the end of its tick) and the gap between
    // the two ticks. RecordFrame derives untraced_ms = period - the sum of those; frame_timer_ms is part of
    // between_ticks_ms and is not summed again.
    struct TickGapMs {
        double preTick = 0.0;
        double update = 0.0;
        double render = 0.0;
        double postHead = 0.0;
        double postTailPrev = 0.0;
        double betweenTicks = 0.0;
        double frameTimer = 0.0;
        [[nodiscard]] double Traced() const { return preTick + update + render + postHead + postTailPrev + betweenTicks; }
    };

    // One idle window, exported to "<VIXEN_PERF_CSV>.windows.csv" so misses can be attributed.
    struct WindowSample {
        uint64_t frame = 0;
        const char* kind = "";
        uint64_t command = 0;
        bool cold = false;
        double rawPredictedMs = 0.0;
        double predictedMs = 0.0;
        double actualMs = 0.0;
        bool violation = false;
    };

    // Reads VIXEN_PERF_CSV; IsEnabled()==false when unset (the only env access this class does).
    PerfCsvWriter();

    [[nodiscard]] bool IsEnabled() const { return !path_.empty(); }

    // Missing passes retain the CPU row and invalidate the whole GPU span.
    void RecordFrame(uint64_t frame, uint64_t generation, double cpuFrameTimeMs,
                     const std::vector<PassSource>& passes,
                     uint64_t bootBytesUploaded, uint64_t steadyStateBytesUploaded,
                     WindowMetrics windowMetrics,
                     WholesaleMetrics wholesale,
                     const FrameCounters& counters,
                     const TickGapMs& tickGap);

    // Writes the accumulated rows to VIXEN_PERF_CSV. Safe to call once at shutdown; no-op if
    // disabled or already flushed (idempotent — DeInitialize() may run more than once-guarded,
    // but this class doesn't rely on that).
    void Flush();

    // Buffers this frame's window samples (call after RecordFrame; frame = the row just recorded).
    void RecordWindowSamples(const std::vector<WindowSample>& samples);

private:
    struct Row {
        uint64_t frameIndex = 0;
        double cpuFrameTimeMs = 0.0;
        double steadyStateFps = 0.0;
        uint64_t bootBytesUploaded = 0;
        uint64_t steadyStateBytesUploaded = 0;
        uint64_t generation = 0;
        std::optional<double> wholeFrameGpuSpanMs;
        WindowMetrics windowMetrics;
        WholesaleMetrics wholesale;
        FrameCounters counters;
        TickGapMs tickGap;
        double untracedMs = 0.0;  // period minus everything tickGap accounts for
        struct Measurement {
            uint32_t slot;
            double ms;
        };
        std::map<std::string, Measurement> measured;
    };

    std::string path_;
    std::vector<Row> rows_;
    std::vector<WindowSample> windowSamples_;
    // Whole-run window totals, every recorded frame from frame 0 (cold windows have no window and
    // are counted separately). Printed as one [WINDOWSUMMARY] line at Flush.
    struct RunWindowSummary {
        uint64_t frames = 0;
        uint64_t windows = 0;       ///< every wait recorded, cold ones included
        uint64_t coldWindows = 0;   ///< waits with no last-frame timing: no window, cannot violate
        uint64_t violations = 0;    ///< predicted > actual, over all frames
        double violationMs = 0.0;
        double actualMs = 0.0;
        double unusedMs = 0.0;
        double gpuWaitMs = 0.0;
    } runSummary_;
    bool flushed_ = false;
    std::vector<std::string> passColumns_;

    // Rolling window for steady-state FPS (matches VulkanApplicationBase's FrameTimer window).
    static constexpr size_t kFpsWindow = 120;
    double recentFrameTimesMs_[kFpsWindow] = {};
};

#endif  // UNDERSET_NATIVE_BENCHMARK
