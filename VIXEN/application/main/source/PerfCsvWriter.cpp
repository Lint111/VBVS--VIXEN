#if UNDERSET_NATIVE_BENCHMARK
#include "PerfCsvWriter.h"
#include "Core/GPUPerformanceLogger.h"

#include "FrameTrace.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <cstdlib>  // std::getenv
#include <numeric>  // std::accumulate

PerfCsvWriter::PassSource::PassSource(std::string column, const Vixen::RenderGraph::GPUPerformanceLogger* logger)
    : columnName(std::move(column)) {
    if (logger) {
        queries = logger->QueryOwner();
        pass = logger->QueryPass();
        slot = logger->GetQuerySlot();
    }
}

PerfCsvWriter::PerfCsvWriter() {
    if (const char* env = std::getenv("VIXEN_PERF_CSV")) {
        path_ = env;
    }
}

void PerfCsvWriter::RecordFrame(uint64_t frame, uint64_t generation, double cpuFrameTimeMs,
                                const std::vector<PassSource>& passes,
                                uint64_t bootBytesUploaded, uint64_t steadyStateBytesUploaded,
                                WindowMetrics windowMetrics,
                                WholesaleMetrics wholesale,
                                const FrameCounters& counters,
                                const TickGapMs& tickGap) {
    if (!IsEnabled() && !Vixen::FrameTrace::Enabled()) return;
    Row row;
    row.frameIndex = frame;
    row.generation = generation;
    uint64_t first = UINT64_MAX, last = 0;
    float periodNs = 0;
    for (const auto& [name, queries, pass, slot] : passes) {
        if (std::find(passColumns_.begin(), passColumns_.end(), name) == passColumns_.end())
            passColumns_.push_back(name);
        if (!queries) continue;
        const auto sample = queries->ReadTrace(frame, generation, pass, slot);
        if (!sample) continue;
        row.measured.emplace(name, Row::Measurement{sample->slot, sample->elapsedNs / 1'000'000.0});
        first = std::min(first, sample->startTicks);
        last = std::max(last, sample->endTicks);
        periodNs = queries->GetTimestampPeriod();
        Vixen::FrameTrace::AddGpuRaw(name, sample->frame, sample->generation, sample->slot,
                                     sample->startTicks, sample->endTicks);
    }
    if (!IsEnabled()) return;
    if (row.measured.size() == passes.size() && last > first && periodNs > 0)
        row.wholeFrameGpuSpanMs = (last - first) * static_cast<double>(periodNs) / 1'000'000.0;
    recentFrameTimesMs_[rows_.size() % kFpsWindow] = cpuFrameTimeMs;
    row.cpuFrameTimeMs = cpuFrameTimeMs;
    row.bootBytesUploaded = bootBytesUploaded;
    row.steadyStateBytesUploaded = steadyStateBytesUploaded;
    row.windowMetrics = windowMetrics;
    row.wholesale = wholesale;
    row.counters = counters;
    row.tickGap = tickGap;
    row.untracedMs = cpuFrameTimeMs - tickGap.Traced();
    ++runSummary_.frames;
    runSummary_.windows += windowMetrics.windowCount;
    runSummary_.violations += windowMetrics.windowViolationCount;
    runSummary_.violationMs += windowMetrics.windowViolationMs;
    runSummary_.actualMs += windowMetrics.windowActualMs;
    runSummary_.unusedMs += windowMetrics.windowUnusedMs;
    runSummary_.gpuWaitMs += windowMetrics.gpuWaitMs;

    // Steady-state FPS: rolling average over the last kFpsWindow frames (or however many
    // have run so far, before the window fills) — mirrors VulkanApplicationBase::FrameTimer's
    // avg-FPS window so the two "frames per second" numbers in the ledger agree.
    const size_t sampleCount = std::min(rows_.size() + 1, kFpsWindow);
    const double sum = std::accumulate(recentFrameTimesMs_, recentFrameTimesMs_ + sampleCount, 0.0);
    const double avgMs = sampleCount > 0 ? sum / static_cast<double>(sampleCount) : 0.0;
    row.steadyStateFps = avgMs > 0.0 ? 1000.0 / avgMs : 0.0;

    rows_.push_back(std::move(row));
}

void PerfCsvWriter::RecordWindowSamples(const std::vector<WindowSample>& samples) {
    if (!IsEnabled() || rows_.empty()) return;
    for (WindowSample sample : samples) {
        sample.frame = rows_.back().frameIndex;
        if (sample.cold) ++runSummary_.coldWindows;
        windowSamples_.push_back(sample);
    }
}

void PerfCsvWriter::Flush() {
    if (!IsEnabled() || flushed_) return;
    flushed_ = true;

    // used = actual - unused: a violating window has unused 0 and used = actual.
    const double used = runSummary_.actualMs - runSummary_.unusedMs;
    std::fprintf(stderr,
        "[WINDOWSUMMARY] frames=%llu windows=%llu cold=%llu violations=%llu violation_ms=%.6f "
        "actual_ms=%.6f used_ms=%.6f utilisation=%.6f gpu_wait_ms=%.6f\n",
        static_cast<unsigned long long>(runSummary_.frames),
        static_cast<unsigned long long>(runSummary_.windows),
        static_cast<unsigned long long>(runSummary_.coldWindows),
        static_cast<unsigned long long>(runSummary_.violations), runSummary_.violationMs,
        runSummary_.actualMs, used,
        runSummary_.actualMs > 0.0 ? used / runSummary_.actualMs : 0.0, runSummary_.gpuWaitMs);

    if (std::ofstream windows(path_ + ".windows.csv"); windows.is_open()) {
        windows << "frame,kind,command,cold,raw_predicted_ms,predicted_ms,actual_ms,violation\n";
        for (const auto& w : windowSamples_) {
            windows << w.frame << "," << w.kind << "," << w.command << "," << (w.cold ? 1 : 0) << ","
                    << w.rawPredictedMs << "," << w.predictedMs << "," << w.actualMs << ","
                    << (w.violation ? 1 : 0) << "\n";
        }
    }

    std::ofstream out(path_);
    if (!out.is_open()) return;  // best-effort: don't throw during shutdown

    // Pass columns keep first-seen order across graph recompiles.
    // E22-S2: keep the wholesale ledger schema stable across the slice ladder.  The
    // node-specific values are supplied by the admission node; reusable_populated_bytes
    // is the retained-payload reuse event metric, and zero is honest when absent, avoiding
    // changing the CSV shape between S1-S5.
    out << "scene_leg,frame,cpu_frame_time_ms,steady_state_fps,boot_bytes_uploaded,"
           "steady_state_bytes_uploaded,whole_frame_gpu_span_ms,wholesale_desired_mask,"
           "wholesale_ready_mask,wholesale_generation,allocated_capacity_bytes,"
           "populated_shader_readable_bytes,reusable_populated_bytes,boot_bytes_uploaded_ledger,"
           "steady_state_bytes_uploaded_ledger,whole_buffer_upload_bytes,"
           "channel_pool_populated_bytes,brick_lookup_populated_bytes,mip_pool_populated_bytes,"
           "tier_ref_populated_bytes,occupancy_grid_populated_bytes,resident_signature_fnv64,"
           "gpu_wait_ms,pace_wait_ms,gpu_bound_share,window_count,window_predicted_ms,"
           "window_actual_ms,window_error_p95_ms,window_error_p50_relative,"
           "window_error_p95_relative,window_error_p50_ms,window_violation_count,"
           "window_violation_ms,window_unused_ms,window_utilisation";
    for (const auto& name : passColumns_) out << "," << name << "_ms";
    // Frame-pipeline counters sit after the variable pass columns so positional readers of the
    // fixed columns above keep working.
    out << ",mapped_buffer_accesses,mapped_buffer_bytes,descriptor_updates,command_recordings,"
           "queue_submits,gpu_retire_waits,frame_pace_waits,"
           // Appended by sn-tickgap1; keep every column above at its old position.
           "tick_pre_ms,tick_update_ms,tick_render_ms,tick_post_head_ms,post_tail_prev_ms,"
           "between_ticks_ms,frame_timer_ms,untraced_ms,"
           // Appended by sn-recipecount1 after untraced_ms; every column above keeps its position.
           "frame_input_hash,jitter_x_px,jitter_y_px";
    for (const auto& name : passColumns_) out << "," << name << "_slot";
    out << ",generation,gpu_valid\n";

    for (const auto& row : rows_) {
        out << "S1," << row.frameIndex << "," << row.cpuFrameTimeMs << "," << row.steadyStateFps << ","
            << row.bootBytesUploaded << "," << row.steadyStateBytesUploaded << ",";
        if (row.wholeFrameGpuSpanMs) out << *row.wholeFrameGpuSpanMs;
        out << "," << row.wholesale.desiredMask << "," << row.wholesale.readyMask << ","
            << row.wholesale.generation << "," << row.wholesale.allocatedCapacityBytes << ","
            << row.wholesale.populatedShaderReadableBytes << "," << row.wholesale.reusablePopulatedBytes << ","
            << row.bootBytesUploaded << "," << row.steadyStateBytesUploaded << ","
            << row.wholesale.wholeBufferUploadBytes << ","
            << row.wholesale.channelPoolPopulatedBytes << "," << row.wholesale.brickLookupPopulatedBytes << ","
            << row.wholesale.mipPoolPopulatedBytes << "," << row.wholesale.tierRefPopulatedBytes << ","
            << row.wholesale.occupancyGridPopulatedBytes << "," << row.wholesale.residentSignatureFnv64
            << "," << row.windowMetrics.gpuWaitMs << "," << row.windowMetrics.paceWaitMs
            << "," << row.windowMetrics.gpuBoundShare << "," << row.windowMetrics.windowCount
            << "," << row.windowMetrics.windowPredictedMs << "," << row.windowMetrics.windowActualMs
            << "," << row.windowMetrics.windowErrorP95Ms
            << "," << row.windowMetrics.windowErrorP50Relative
            << "," << row.windowMetrics.windowErrorP95Relative
            << "," << row.windowMetrics.windowErrorP50Ms
            << "," << row.windowMetrics.windowViolationCount
            << "," << row.windowMetrics.windowViolationMs
            << "," << row.windowMetrics.windowUnusedMs
            << "," << row.windowMetrics.windowUtilisation;
        for (const auto& name : passColumns_) {
            out << ",";
            if (auto it = row.measured.find(name); it != row.measured.end()) out << it->second.ms;
        }
        out << "," << row.counters.mappedBufferAccesses << "," << row.counters.mappedBufferBytes
            << "," << row.counters.descriptorUpdates << "," << row.counters.commandRecordings
            << "," << row.counters.queueSubmits << "," << row.counters.gpuRetireWaits
            << "," << row.counters.framePaceWaits
            << "," << row.tickGap.preTick << "," << row.tickGap.update << "," << row.tickGap.render
            << "," << row.tickGap.postHead << "," << row.tickGap.postTailPrev
            << "," << row.tickGap.betweenTicks << "," << row.tickGap.frameTimer
            << "," << row.untracedMs
            << "," << row.counters.frameInputHash
            << "," << row.counters.jitterXPx << "," << row.counters.jitterYPx;
        for (const auto& name : passColumns_) {
            out << ",";
            if (auto it = row.measured.find(name); it != row.measured.end()) out << it->second.slot;
        }
        out << "," << row.generation << "," << row.wholeFrameGpuSpanMs.has_value() << "\n";
    }
}
#endif  // UNDERSET_NATIVE_BENCHMARK
