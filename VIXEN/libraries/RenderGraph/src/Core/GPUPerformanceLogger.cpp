#include "Core/GPUPerformanceLogger.h"
#include <cstdio>
#include <iostream>
#include <mutex>

namespace Vixen::RenderGraph {

GPUPerformanceLogger::GPUPerformanceLogger(const std::string& name, std::shared_ptr<GPUQueryManager> queryManager,
                                           size_t rollingWindowSize)
    : Logger(name + "_GPUPerf", true)
    , queryManager_(queryManager)
    , rollingWindowSize_(rollingWindowSize)
    , passName_(name)
{
    if (queryManager_) {
        // Allocate a query slot from the shared manager
        querySlot_ = queryManager_->AllocateQuerySlot(name + "_GPUPerf");

        if (querySlot_ == GPUQueryManager::INVALID_SLOT) {
            VIXEN_LOG_ERROR(this, "No free GPU query slot for '" + name + "' (" + std::to_string(queryManager_->GetAllocatedSlotCount()) +
                             " of " + std::to_string(queryManager_->GetMaxSlotCount()) +
                             " in use): this pass's GPU timing is disabled and its perf column has no data; "
                             "raise maxQueryConsumers in DeviceNode.cpp");
        } else {
            frameDispatchInfo_.resize(queryManager_->GetFrameCount());

            if (queryManager_->IsTimestampSupported()) {
                VIXEN_LOG_INFO(this, "GPU timestamp queries enabled (period: " +
                                std::to_string(queryManager_->GetTimestampPeriod()) + " ns/tick, " +
                                std::to_string(queryManager_->GetFrameCount()) + " frames-in-flight, slot " +
                                std::to_string(querySlot_) + ")");
            } else {
                VIXEN_LOG_WARNING(this, "GPU timestamp queries NOT supported on this device");
            }
        }
    } else {
        VIXEN_LOG_WARNING(this, "No GPUQueryManager provided - GPU timing disabled");
    }
}

GPUPerformanceLogger::~GPUPerformanceLogger() {
    if (queryManager_ && querySlot_ != GPUQueryManager::INVALID_SLOT) {
        queryManager_->FreeQuerySlot(querySlot_);
        querySlot_ = GPUQueryManager::INVALID_SLOT;
    }
}

// ============================================================================
// COMMAND BUFFER RECORDING
// ============================================================================

void GPUPerformanceLogger::BeginFrame(VkCommandBuffer cmdBuffer, uint32_t frameIndex) {
    if (queryManager_ && querySlot_ != GPUQueryManager::INVALID_SLOT) {
        queryManager_->BeginFrame(cmdBuffer, frameIndex, querySlot_);
    }
}

void GPUPerformanceLogger::RecordDispatchStart(VkCommandBuffer cmdBuffer, uint32_t frameIndex) {
    if (queryManager_ && querySlot_ != GPUQueryManager::INVALID_SLOT && queryManager_->IsTimestampSupported()) {
        // Write start timestamp for this slot
        queryManager_->WriteTimestamp(cmdBuffer, frameIndex, querySlot_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    }
}

void GPUPerformanceLogger::RecordDispatchEnd(VkCommandBuffer cmdBuffer, uint32_t frameIndex,
                                              uint32_t dispatchWidth, uint32_t dispatchHeight) {
#if UNDERSET_NATIVE_BENCHMARK
    if (frameIndex < frameDispatchInfo_.size()) {
        frameDispatchInfo_[frameIndex].width = dispatchWidth;
        frameDispatchInfo_[frameIndex].height = dispatchHeight;
    }
#else
    (void)dispatchWidth;
    (void)dispatchHeight;
#endif

    if (queryManager_ && querySlot_ != GPUQueryManager::INVALID_SLOT && queryManager_->IsTimestampSupported()) {
        // Write end timestamp for this slot
        queryManager_->WriteTimestamp(cmdBuffer, frameIndex, querySlot_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
}

// ============================================================================
// RESULT COLLECTION
// ============================================================================

void GPUPerformanceLogger::CollectResults(uint32_t frameIndex) {
    if (!queryManager_ || querySlot_ == GPUQueryManager::INVALID_SLOT || !queryManager_->IsTimestampSupported()) {
        return;
    }

    // Try to read timestamps for this slot
    if (!queryManager_->TryReadTimestamps(frameIndex, querySlot_)) {
        return;  // No results ready yet (first few frames, or timestamps not written)
    }

#if UNDERSET_NATIVE_BENCHMARK
    // Get dispatch dimensions for this frame
    uint32_t width = 0, height = 0;
    if (frameIndex < frameDispatchInfo_.size()) {
        width = frameDispatchInfo_[frameIndex].width;
        height = frameDispatchInfo_[frameIndex].height;
    }
#endif

    // Calculate timing from query manager
    lastDispatchMs_ = queryManager_->GetElapsedMs(frameIndex, querySlot_);
    const bool report = reportedReads_ < kReportedReads;
    if (report) ++reportedReads_;
    if (!spansSeveralSubmissions_) RecordSubmission(*this, passName_, lastDispatchMs_, report);

#if UNDERSET_NATIVE_BENCHMARK
    // Task 0.1: raw absolute ticks for cross-pass whole-frame GPU span computation.
    lastStartTicks_ = queryManager_->GetRawStartTicks(frameIndex, querySlot_);
    lastEndTicks_ = queryManager_->GetRawEndTicks(frameIndex, querySlot_);
#endif

#if UNDERSET_NATIVE_BENCHMARK
    // Calculate Mrays/sec
    uint64_t elapsedNs = queryManager_->GetElapsedNs(frameIndex, querySlot_);
    if (elapsedNs > 0 && width > 0 && height > 0) {
        uint64_t totalRays = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
        double elapsedSec = static_cast<double>(elapsedNs) / 1'000'000'000.0;
        lastMraysPerSec_ = static_cast<float>(totalRays / 1'000'000.0 / elapsedSec);
    } else {
        lastMraysPerSec_ = 0.0f;
    }

    // Update rolling statistics
    UpdateRollingStats();

    // Logging
    ++frameCounter_;
    if (logFrequency_ > 0 && (frameCounter_ % logFrequency_) == 0) {
        std::string summary = GetPerformanceSummary();
        VIXEN_LOG_INFO(this, summary);

        if (printToTerminal_) {
            VIXEN_LOG_INFO(this, "[GPU Perf] " + summary);
        }
    }
#endif
}

// ============================================================================
// SUBMIT WATCHDOG GUARD
// ============================================================================

namespace {
std::mutex& WorstSubmissionMutex() {
    static std::mutex mutex;
    return mutex;
}
GPUPerformanceLogger::MeasuredSubmission& WorstSubmissionRecord() {
    static GPUPerformanceLogger::MeasuredSubmission worst;
    return worst;
}
}  // namespace

void GPUPerformanceLogger::RecordSubmission(Logger& reporter, const std::string& pass, double gpuMs,
                                            bool report) {
    if (!(gpuMs > 0.0)) return;
    // stdout, not the node logger: capture executables print only the application logger at INFO.
    if (report) {
        std::printf("[GPU_SUBMIT_TIME] pass=%s gpu_ms=%.3f\n", pass.c_str(), gpuMs);
        std::fflush(stdout);
    }
    {
        std::lock_guard lock(WorstSubmissionMutex());
        auto& worst = WorstSubmissionRecord();
        if (gpuMs > worst.gpuMs) worst = {gpuMs, pass};
    }
    if (gpuMs > kSubmitGuardMs) {
        std::printf("[GPU_SUBMIT_GUARD] pass=%s gpu_ms=%.3f guard_ms=%.0f EXCEEDED\n", pass.c_str(), gpuMs,
                    kSubmitGuardMs);
        std::fflush(stdout);
        reporter.Error("[GPU_SUBMIT_GUARD] pass=" + pass + " gpu_ms=" + std::to_string(gpuMs) +
                       " exceeds the submit guard " + std::to_string(kSubmitGuardMs) +
                       " ms (a quarter of the " + std::to_string(kNativeWatchdogMs) +
                       " ms native watchdog): bound this pass's per-invocation work or split it");
    }
}

GPUPerformanceLogger::MeasuredSubmission GPUPerformanceLogger::WorstSubmission() {
    std::lock_guard lock(WorstSubmissionMutex());
    return WorstSubmissionRecord();
}

// ============================================================================
// STATISTICS
// ============================================================================

void GPUPerformanceLogger::UpdateRollingStats() {
    dispatchMsHistory_.push_back(lastDispatchMs_);
    mraysHistory_.push_back(lastMraysPerSec_);

    while (dispatchMsHistory_.size() > rollingWindowSize_) {
        dispatchMsHistory_.pop_front();
    }
    while (mraysHistory_.size() > rollingWindowSize_) {
        mraysHistory_.pop_front();
    }
}

float GPUPerformanceLogger::GetAverageDispatchMs() const {
    if (dispatchMsHistory_.empty()) return 0.0f;
    float sum = std::accumulate(dispatchMsHistory_.begin(), dispatchMsHistory_.end(), 0.0f);
    return sum / static_cast<float>(dispatchMsHistory_.size());
}

float GPUPerformanceLogger::GetAverageMraysPerSec() const {
    if (mraysHistory_.empty()) return 0.0f;
    float sum = std::accumulate(mraysHistory_.begin(), mraysHistory_.end(), 0.0f);
    return sum / static_cast<float>(mraysHistory_.size());
}

float GPUPerformanceLogger::GetMinDispatchMs() const {
    if (dispatchMsHistory_.empty()) return 0.0f;
    return *std::min_element(dispatchMsHistory_.begin(), dispatchMsHistory_.end());
}

float GPUPerformanceLogger::GetMaxDispatchMs() const {
    if (dispatchMsHistory_.empty()) return 0.0f;
    return *std::max_element(dispatchMsHistory_.begin(), dispatchMsHistory_.end());
}

std::string GPUPerformanceLogger::GetPerformanceSummary() const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);

    oss << "Dispatch: " << GetAverageDispatchMs() << " ms avg "
        << "(min " << GetMinDispatchMs() << ", max " << GetMaxDispatchMs() << ") | "
        << "Mrays/s: " << GetAverageMraysPerSec() << " avg";

    if (!frameDispatchInfo_.empty()) {
        oss << " | Resolution: " << frameDispatchInfo_[0].width << "x" << frameDispatchInfo_[0].height;
    }

    // Add memory info if tracked
    if (totalTrackedMemory_ > 0) {
        oss << " | Memory: " << std::fixed << std::setprecision(2)
            << (static_cast<float>(totalTrackedMemory_) / (1024.0f * 1024.0f)) << " MB";
    }

    return oss.str();
}

// ============================================================================
// MEMORY TRACKING
// ============================================================================

void GPUPerformanceLogger::RegisterBufferAllocation(const std::string& name, VkDeviceSize sizeBytes) {
    // If buffer already registered, remove old size first
    auto it = bufferAllocations_.find(name);
    if (it != bufferAllocations_.end()) {
        totalTrackedMemory_ -= it->second;
    }

    bufferAllocations_[name] = sizeBytes;
    totalTrackedMemory_ += sizeBytes;

    // Log the allocation
    std::ostringstream oss;
    oss << "Buffer '" << name << "' allocated: "
        << std::fixed << std::setprecision(2)
        << (static_cast<float>(sizeBytes) / 1024.0f) << " KB";
    VIXEN_LOG_DEBUG(this, oss.str());
}

void GPUPerformanceLogger::UnregisterBufferAllocation(const std::string& name) {
    auto it = bufferAllocations_.find(name);
    if (it != bufferAllocations_.end()) {
        totalTrackedMemory_ -= it->second;
        bufferAllocations_.erase(it);
        VIXEN_LOG_DEBUG(this, "Buffer '" + name + "' deallocated");
    }
}

std::string GPUPerformanceLogger::GetMemorySummary() const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);

    oss << "=== GPU Memory Summary ===\n";
    oss << "Total tracked: " << (static_cast<float>(totalTrackedMemory_) / (1024.0f * 1024.0f)) << " MB\n";
    oss << "\nBuffer breakdown:\n";

    // Sort by size (largest first)
    std::vector<std::pair<std::string, VkDeviceSize>> sorted(
        bufferAllocations_.begin(), bufferAllocations_.end());
    std::sort(sorted.begin(), sorted.end(),
        [](const auto& a, const auto& b) { return a.second > b.second; });

    for (const auto& [name, size] : sorted) {
        float sizeMB = static_cast<float>(size) / (1024.0f * 1024.0f);
        float sizeKB = static_cast<float>(size) / 1024.0f;

        if (sizeMB >= 1.0f) {
            oss << "  " << name << ": " << sizeMB << " MB\n";
        } else {
            oss << "  " << name << ": " << sizeKB << " KB\n";
        }
    }

    return oss.str();
}

} // namespace Vixen::RenderGraph
