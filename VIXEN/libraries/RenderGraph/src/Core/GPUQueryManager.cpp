#include "Core/GPUQueryManager.h"
#include "GPUTimestampQuery.h"
#include <algorithm>
#include <stdexcept>
#include <cstdio>

namespace Vixen::RenderGraph {

GPUQueryManager::GPUQueryManager(VulkanDevice* device, uint32_t framesInFlight, uint32_t maxConsumers)
    : device_(device)
    , framesInFlight_(framesInFlight)
    , maxConsumers_(maxConsumers)
{
    if (!device) {
        throw std::invalid_argument("GPUQueryManager: device cannot be null");
    }

    if (framesInFlight == 0) {
        throw std::invalid_argument("GPUQueryManager: framesInFlight must be > 0");
    }

    if (maxConsumers == 0) {
        throw std::invalid_argument("GPUQueryManager: maxConsumers must be > 0");
    }

    // Initialize slot allocations
    slots_.resize(maxConsumers);
    for (uint32_t i = 0; i < maxConsumers; ++i) {
        slots_[i].allocated = false;
    }

    // Initialize per-frame data
    frameData_.resize(framesInFlight);
    for (auto& frame : frameData_) {
        frame.slots.resize(maxConsumers);
    }

    // Create underlying query pool (2 queries per slot: start + end)
    // NOTE: If device is invalid (e.g., mock device in tests), this will throw
    // and query_ will remain nullptr. GPUQueryManager will still be usable
    // for testing slot allocation logic, but timestamp operations will be no-ops.
    try {
        uint32_t totalQueries = maxConsumers * 2;
        query_ = std::make_unique<GPUTimestampQuery>(device, framesInFlight, totalQueries);
    } catch (const std::runtime_error& e) {
        // GPUTimestampQuery creation failed (likely mock device in tests or unsupported GPU)
        // Log the error so it's not silent, but allow manager to continue for test purposes
        // In production, this indicates timestamp queries are not available

        // Note: Using stderr since we don't have a logger instance in constructor
        std::fprintf(stderr, "[GPUQueryManager] WARNING: Failed to create GPU query pool: %s\n"
                            "GPU timestamp queries will not be available. All timing operations will be no-ops.\n",
                     e.what());

        query_.reset();  // Explicitly set to nullptr - timestamp operations will be no-ops
    }
}

GPUQueryManager::~GPUQueryManager() {
    ReleaseGPUResources();
}

GPUQueryManager::GPUQueryManager(GPUQueryManager&& other) noexcept
    : device_(other.device_)
    , framesInFlight_(other.framesInFlight_)
    , maxConsumers_(other.maxConsumers_)
    , slots_(std::move(other.slots_))
    , frameData_(std::move(other.frameData_))
    , traceFrame_(other.traceFrame_)
    , traceGeneration_(other.traceGeneration_)
    , retiredFlight_(other.retiredFlight_)
    , query_(std::move(other.query_))
{
    other.device_ = nullptr;
    other.framesInFlight_ = 0;
    other.maxConsumers_ = 0;
}

GPUQueryManager& GPUQueryManager::operator=(GPUQueryManager&& other) noexcept {
    if (this != &other) {
        ReleaseGPUResources();

        device_ = other.device_;
        framesInFlight_ = other.framesInFlight_;
        maxConsumers_ = other.maxConsumers_;
        slots_ = std::move(other.slots_);
        frameData_ = std::move(other.frameData_);
        traceFrame_ = other.traceFrame_;
        traceGeneration_ = other.traceGeneration_;
        retiredFlight_ = other.retiredFlight_;
        query_ = std::move(other.query_);

        other.device_ = nullptr;
        other.framesInFlight_ = 0;
        other.maxConsumers_ = 0;
    }
    return *this;
}

bool GPUQueryManager::IsTimestampSupported() const {
    return query_ && query_->IsTimestampSupported();
}

float GPUQueryManager::GetTimestampPeriod() const {
    return query_ ? query_->GetTimestampPeriod() : 0.0f;
}

// ========================================================================
// SLOT ALLOCATION
// ========================================================================

GPUQueryManager::QuerySlotHandle GPUQueryManager::AllocateQuerySlot(const std::string& consumerName) {
    // Find first free slot
    for (uint32_t i = 0; i < maxConsumers_; ++i) {
        if (!slots_[i].allocated) {
            slots_[i].allocated = true;
            slots_[i].consumerName = consumerName;
            slots_[i].startQueryIndex = i * 2;      // Even indices for start
            slots_[i].endQueryIndex = i * 2 + 1;    // Odd indices for end
            return static_cast<QuerySlotHandle>(i);
        }
    }

    // No free slots available
    return INVALID_SLOT;
}

void GPUQueryManager::FreeQuerySlot(QuerySlotHandle slot) {
    if (!IsSlotValid(slot)) {
        return;
    }

    slots_[slot].allocated = false;
    slots_[slot].consumerName.clear();

    // Clear per-frame tracking for this slot
    for (auto& frame : frameData_) {
        frame.slots[slot] = {};
    }
}

uint32_t GPUQueryManager::GetAllocatedSlotCount() const {
    return static_cast<uint32_t>(
        std::count_if(slots_.begin(), slots_.end(), [](const SlotAllocation& s) {
            return s.allocated;
        })
    );
}

std::string GPUQueryManager::GetSlotConsumerName(QuerySlotHandle slot) const {
    if (!IsSlotValid(slot) || !slots_[slot].allocated) {
        return "";
    }
    return slots_[slot].consumerName;
}

// ========================================================================
// COMMAND BUFFER RECORDING
// ========================================================================

void GPUQueryManager::BeginFrame(VkCommandBuffer cmdBuffer, uint32_t frameIndex, QuerySlotHandle slot) {
    if (frameIndex >= framesInFlight_) {
        throw std::out_of_range("GPUQueryManager::BeginFrame: frameIndex out of range");
    }

    if (!IsSlotAllocated(slot)) {
        throw std::invalid_argument("GPUQueryManager::BeginFrame: invalid or unallocated slot");
    }

    // Retire only this consumer's snapshot. Other passes may still need theirs.
    auto& frame = frameData_[frameIndex];
    frame.slots[slot].retired.reset();
    frame.slots[slot].recordingFrame = traceFrame_;
    frame.slots[slot].recordingGeneration = traceGeneration_;
    frame.slots[slot].startWritten = false;
    frame.slots[slot].endWritten = false;

    // Mark that this slot's queries are reset in a (to-be-submitted) command buffer. TryReadTimestamps
    // gates on this so the pool is never read before its first GPU reset (VUID-...-None-09401).
    frame.slots[slot].resetRecorded = true;

    if (!query_) {
        return;  // Queries not supported or released
    }

    // Reset only this slot's 2 physical queries — other consumers' already-written
    // timestamps earlier in this frame's command buffer must survive.
    query_->ResetQueryRange(cmdBuffer, frameIndex, slots_[slot].startQueryIndex, 2);

}

void GPUQueryManager::WriteTimestamp(VkCommandBuffer cmdBuffer, uint32_t frameIndex,
                                     QuerySlotHandle slot, VkPipelineStageFlagBits pipelineStage) {
    if (frameIndex >= framesInFlight_) {
        throw std::out_of_range("GPUQueryManager::WriteTimestamp: frameIndex out of range");
    }

    if (!IsSlotAllocated(slot)) {
        throw std::invalid_argument("GPUQueryManager::WriteTimestamp: invalid or unallocated slot");
    }

    auto& frame = frameData_[frameIndex];
    auto& slotData = frame.slots[slot];

    // Determine which timestamp to write (start or end). Bookkeeping (written-flags) is
    // tracked even without a live query_ (timestamps unsupported/released/mock device) so
    // slot state stays consistent and testable independent of GPU availability.
    uint32_t queryIndex;
    if (!slotData.startWritten) {
        // Write start timestamp
        queryIndex = slots_[slot].startQueryIndex;
        slotData.startWritten = true;
    } else if (!slotData.endWritten) {
        // Write end timestamp
        queryIndex = slots_[slot].endQueryIndex;
        slotData.endWritten = true;
    } else {
        // Both timestamps already written - this is likely a bug in consumer code
        throw std::logic_error("GPUQueryManager::WriteTimestamp: slot already has both timestamps written");
    }

    if (!query_) {
        return;  // Queries not supported or released
    }

    query_->WriteTimestamp(cmdBuffer, frameIndex, pipelineStage, queryIndex);
}

// ========================================================================
// RESULT RETRIEVAL
// ========================================================================

bool GPUQueryManager::ReadAllResults(uint32_t frameIndex) {
    if (frameIndex >= framesInFlight_) {
        throw std::out_of_range("GPUQueryManager::ReadAllResults: frameIndex out of range");
    }

    if (frameData_[frameIndex].resultsRead) {
        return true;  // Already collected for this frame cycle
    }
    return CollectFrameResults(frameIndex);
}

void GPUQueryManager::SetTraceFrame(uint64_t frame, uint64_t generation) {
    traceFrame_ = frame;
    traceGeneration_ = generation;
    retiredFlight_ = INVALID_SLOT;
}

std::optional<GPUQueryManager::TraceSample> GPUQueryManager::ReadTrace(
    uint64_t frame, uint64_t generation, std::string_view pass, QuerySlotHandle slot) const {
    if (frame != traceFrame_ || generation != traceGeneration_ ||
        !TryReadTimestamps(retiredFlight_, slot) || slots_[slot].consumerName != pass) {
        return std::nullopt;
    }
    const auto& sample = frameData_[retiredFlight_].slots[slot].retired;
    if (sample->frame != frame || sample->generation != generation) return std::nullopt;
    return sample;
}

void GPUQueryManager::Retire(uint32_t flight, Identity identity, const std::function<void()>& consume) {
    // Query readers check both identifiers. Scope them to the producer while
    // publishing, even if another generation is already recording.
    const auto current = Recording();
    SetTraceFrame(identity.frame, identity.generation);
    try {
        CollectFrameResults(flight);
        if (consume) consume();
    } catch (...) {
        SetTraceFrame(current.frame, current.generation);
        throw;
    }
    if (current.frame != identity.frame || current.generation != identity.generation)
        SetTraceFrame(current.frame, current.generation);
}

bool GPUQueryManager::CollectFrameResults(uint32_t frameIndex) {
    if (frameIndex >= framesInFlight_) return false;
    auto& frame = frameData_[frameIndex];
    retiredFlight_ = frameIndex;
    frame.resultsRead = false;
    if (HasPoolSource() && AllAllocatedSlotsReset(frameIndex)) {
        ++poolReadCount_;
        frame.resultsRead = poolReader_ ? poolReader_(frameIndex) : query_->ReadResults(frameIndex);
    }

    // Consume writes even on a failed read. A skipped dispatch must not inherit
    // an available pair from an older submission in this physical flight.
    for (uint32_t s = 0; s < slots_.size(); ++s) {
        auto& data = frame.slots[s];
        data.retired.reset();
        const bool complete = data.startWritten && data.endWritten;
        data.startWritten = data.endWritten = false;
        if (!complete || !frame.resultsRead || !slots_[s].allocated ||
            data.recordingFrame != traceFrame_ || data.recordingGeneration != traceGeneration_) continue;

        TraceSample sample{data.recordingFrame, data.recordingGeneration, frameIndex, s, 0, 0, 0};
        if (slotReader_) {
            slotReader_(frameIndex, s, sample.startTicks, sample.endTicks, sample.elapsedNs);
        } else if (query_) {
            const auto start = slots_[s].startQueryIndex;
            const auto end = slots_[s].endQueryIndex;
            if (!query_->AllAvailable(frameIndex, start, 2)) continue;
            sample.startTicks = query_->GetRawTimestampTicks(frameIndex, start);
            sample.endTicks = query_->GetRawTimestampTicks(frameIndex, end);
            sample.elapsedNs = query_->GetElapsedNs(frameIndex, start, end);
        }
        if (sample.endTicks > sample.startTicks && sample.elapsedNs > 0) data.retired = sample;
    }
    return frame.resultsRead;
}

void GPUQueryManager::InvalidateFrameResults(uint32_t frameIndex) noexcept {
    if (frameIndex >= framesInFlight_) {
        return;
    }
    frameData_[frameIndex].resultsRead = false;
}

bool GPUQueryManager::TryReadTimestamps(uint32_t frameIndex, QuerySlotHandle slot) const {
    if (frameIndex >= framesInFlight_ || !IsSlotAllocated(slot) || !HasPoolSource()) return false;
    const auto& frame = frameData_[frameIndex];
    const auto& sample = frame.slots[slot].retired;
    return frame.resultsRead && sample && sample->generation == traceGeneration_;
}

// True once EVERY allocated consumer slot for this frame-in-flight has had its queries reset in a
// submitted command buffer at least once. ReadResults reads the WHOLE pool [0, totalQueries), so it
// is only legal to call after all allocated slots have been reset — otherwise it reads a query that
// was never reset on the GPU (VUID-vkGetQueryPoolResults-None-09401). Unallocated slots' queries are
// never written and their availability is simply ignored downstream, so they don't need this gate;
// but an allocated-yet-never-reset slot (the startup window) does.
bool GPUQueryManager::AllAllocatedSlotsReset(uint32_t frameIndex) const {
    const auto& frame = frameData_[frameIndex];
    for (uint32_t s = 0; s < slots_.size(); ++s) {
        if (slots_[s].allocated && !frame.slots[s].resetRecorded) {
            return false;
        }
    }
    return true;
}

uint64_t GPUQueryManager::GetElapsedNs(uint32_t frameIndex, QuerySlotHandle slot) const {
    return TryReadTimestamps(frameIndex, slot) ? frameData_[frameIndex].slots[slot].retired->elapsedNs : 0;
}

float GPUQueryManager::GetElapsedMs(uint32_t frameIndex, QuerySlotHandle slot) const {
    uint64_t ns = GetElapsedNs(frameIndex, slot);
    return static_cast<float>(ns) / 1'000'000.0f;
}

uint64_t GPUQueryManager::GetRawStartTicks(uint32_t frameIndex, QuerySlotHandle slot) const {
    return TryReadTimestamps(frameIndex, slot) ? frameData_[frameIndex].slots[slot].retired->startTicks : 0;
}

uint64_t GPUQueryManager::GetRawEndTicks(uint32_t frameIndex, QuerySlotHandle slot) const {
    return TryReadTimestamps(frameIndex, slot) ? frameData_[frameIndex].slots[slot].retired->endTicks : 0;
}

void GPUQueryManager::ReleaseGPUResources() {
    query_.reset();
}

// ========================================================================
// PRIVATE HELPERS
// ========================================================================

bool GPUQueryManager::IsSlotValid(QuerySlotHandle slot) const {
    return slot < maxConsumers_;
}

bool GPUQueryManager::IsSlotAllocated(QuerySlotHandle slot) const {
    return IsSlotValid(slot) && slots_[slot].allocated;
}

} // namespace Vixen::RenderGraph
