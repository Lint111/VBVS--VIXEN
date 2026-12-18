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
        frame.slots[slot].startWritten = false;
        frame.slots[slot].endWritten = false;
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

    // Clear this slot's written-flags. The collected pool results (resultsRead) are NOT touched
    // here: they are the last retired frame's data, read once per frame by CollectFrameResults.
    auto& frame = frameData_[frameIndex];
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

bool GPUQueryManager::CollectFrameResults(uint32_t frameIndex) {
    // Frame path: never throws (R213); a bad index or missing pool simply collects nothing.
    if (frameIndex >= framesInFlight_ || !HasPoolSource()) {
        return false;
    }

    auto& frame = frameData_[frameIndex];
    frame.resultsRead = false;

    // Do not issue vkGetQueryPoolResults until every allocated slot's queries have been reset on the
    // GPU at least once. ReadResults reads the whole pool, so a single not-yet-reset allocated slot
    // would trip VUID-vkGetQueryPoolResults-None-09401. This is the startup window (each per-flight
    // slot's first encounter, before it has completed a reset->submit cycle); once past it, all slots
    // stay reset every frame and this is always true.
    if (!AllAllocatedSlotsReset(frameIndex)) {
        return false;
    }

    ++poolReadCount_;
    frame.resultsRead = poolReader_ ? poolReader_(frameIndex) : query_->ReadResults(frameIndex);

    // Snapshot every slot written last cycle NOW. The pool object's own readback validity is cleared
    // by any timed node's BeginFrame (ResetQueryRange), so reading through it after the retire point
    // returned 0 for every node but the first of the frame; the snapshot is immune to that.
    for (uint32_t s = 0; s < slots_.size(); ++s) {
        auto& slotData = frame.slots[s];
        slotData.startTicks = slotData.endTicks = slotData.elapsedNs = 0;
        if (!frame.resultsRead || !slots_[s].allocated || !slotData.startWritten || !slotData.endWritten) {
            continue;
        }
        if (slotReader_) {
            slotReader_(frameIndex, s, slotData.startTicks, slotData.endTicks, slotData.elapsedNs);
        } else if (query_) {
            slotData.startTicks = query_->GetRawTimestampTicks(frameIndex, slots_[s].startQueryIndex);
            slotData.endTicks = query_->GetRawTimestampTicks(frameIndex, slots_[s].endQueryIndex);
            slotData.elapsedNs = query_->GetElapsedNs(frameIndex, slots_[s].startQueryIndex,
                                                      slots_[s].endQueryIndex);
        }
    }
    return frame.resultsRead;
}

void GPUQueryManager::InvalidateFrameResults(uint32_t frameIndex) noexcept {
    if (frameIndex >= framesInFlight_) {
        return;
    }
    frameData_[frameIndex].resultsRead = false;
}

bool GPUQueryManager::TryReadTimestamps(uint32_t frameIndex, QuerySlotHandle slot) {
    if (frameIndex >= framesInFlight_) {
        return false;
    }

    if (!IsSlotAllocated(slot)) {
        return false;
    }

    if (!HasPoolSource()) {
        return false;
    }

    // Results are collected once per frame by CollectFrameResults (at the frame retire point); a
    // timed node only consumes them and never issues a pool read of its own.
    if (!frameData_[frameIndex].resultsRead) {
        return false;
    }

    // Check if both timestamps were written
    const auto& slotData = frameData_[frameIndex].slots[slot];
    return slotData.startWritten && slotData.endWritten;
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
    if (frameIndex >= framesInFlight_) {
        return 0;
    }

    if (!IsSlotAllocated(slot)) {
        return 0;
    }

    const auto& frame = frameData_[frameIndex];
    if (!frame.resultsRead) {
        return 0;  // Results not available yet
    }

    const auto& slotData = frame.slots[slot];
    if (!slotData.startWritten || !slotData.endWritten) {
        return 0;  // Timestamps not written
    }

    return slotData.elapsedNs;  // snapshot from the frame's one pool read
}

float GPUQueryManager::GetElapsedMs(uint32_t frameIndex, QuerySlotHandle slot) const {
    uint64_t ns = GetElapsedNs(frameIndex, slot);
    return static_cast<float>(ns) / 1'000'000.0f;
}

uint64_t GPUQueryManager::GetRawStartTicks(uint32_t frameIndex, QuerySlotHandle slot) const {
    if (frameIndex >= framesInFlight_ || !IsSlotAllocated(slot) || !frameData_[frameIndex].resultsRead) {
        return 0;
    }
    return frameData_[frameIndex].slots[slot].startTicks;
}

uint64_t GPUQueryManager::GetRawEndTicks(uint32_t frameIndex, QuerySlotHandle slot) const {
    if (frameIndex >= framesInFlight_ || !IsSlotAllocated(slot) || !frameData_[frameIndex].resultsRead) {
        return 0;
    }
    return frameData_[frameIndex].slots[slot].endTicks;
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
