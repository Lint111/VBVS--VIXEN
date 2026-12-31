#pragma once

#include "Core/TypedNodeInstance.h"
#include "Core/SubmitChannel.h"
#include "Data/Nodes/FrameSyncNodeConfig.h"
#include "VulkanDevice.h"
#include <functional>
#include <vector>

namespace Vixen::RenderGraph {

/**
 * @brief FrameSyncNodeType - Defines frame-in-flight synchronization node
 */
class FrameSyncNode;

class FrameSyncNodeType : public TypedNodeType<FrameSyncNodeConfig, FrameSyncNode> {
public:
    FrameSyncNodeType(const std::string& typeName = "FrameSync")
        : TypedNodeType<FrameSyncNodeConfig, FrameSyncNode>(typeName) {}

};

/**
 * @brief FrameSyncNode - Manages frame-in-flight synchronization primitives
 *
 * Phase 0.2: Creates and manages MAX_FRAMES_IN_FLIGHT fences and semaphores
 * for CPU-GPU synchronization to prevent CPU from racing ahead of GPU.
 *
 * Inputs:
 *  - VULKAN_DEVICE (VulkanDevice*): Device to create sync primitives on
 *
 * Outputs:
 *  - CURRENT_FRAME_INDEX (uint32_t): Current frame-in-flight index (0 to MAX_FRAMES_IN_FLIGHT-1)
 *  - IN_FLIGHT_FENCE (VkFence): Fence for current frame (CPU-GPU sync)
 *  - IMAGE_AVAILABLE_SEMAPHORE (VkSemaphore): Semaphore for image acquisition (GPU-GPU)
 *  - RENDER_COMPLETE_SEMAPHORE (VkSemaphore): Semaphore for render completion (GPU-GPU)
 *
 * Usage pattern:
 *  1. Wait on the per-flight completion timeline (then IN_FLIGHT_FENCE) before reusing frame resources
 *  2. Reset fence
 *  3. Use IMAGE_AVAILABLE_SEMAPHORE for vkAcquireNextImageKHR
 *  4. Use RENDER_COMPLETE_SEMAPHORE for vkQueuePresentKHR
 *  5. Keep the queue owner’s last signal for the version after all submissions
 *  6. Advance CURRENT_FRAME_INDEX (wraps at MAX_FRAMES_IN_FLIGHT)
 */
/// @brief Advance a monotonic timeline base by the per-frame stride.
/// Pure arithmetic; testable without a device. Used in ExecuteImpl to advance frameBase_.
/// @param prev  The base value from the previous frame.
/// @param stride  Number of timeline values consumed per frame (schedule.timelineValuesPerFrame).
///               0 when no edges are baked yet (no-op; base unchanged).
/// @return The base for the current frame: prev + stride.
constexpr uint64_t NextFrameBase(uint64_t prev, uint64_t stride) {
    return prev + stride;
}

/// @brief Timeline value reserved for the frame-end completion marker.
/// @param frameBase  Base used by this frame's scheduled submit groups.
/// @param stride  Number of timeline values allocated to submit groups.
/// @return A value greater than every group offset, including for an empty schedule.
constexpr uint64_t FrameCompletionValue(uint64_t frameBase, uint64_t stride) {
    return frameBase + (stride == 0 ? 1 : stride);
}

class FrameSyncNode : public TypedNode<FrameSyncNodeConfig> {
public:

    FrameSyncNode(
        const std::string& instanceName,
        NodeType* nodeType
    );

    ~FrameSyncNode() override = default;

    /**
     * @brief Get the current frame's in-flight fence for external synchronization
     *
     * This allows external code (like BenchmarkRunner) to wait on the fence
     * before reading GPU data (shader counters, etc.).
     *
     * @return Current frame's VkFence or VK_NULL_HANDLE if not created
     */
    VkFence GetCurrentInFlightFence() const {
        if (currentFrameIndex < frameSyncData.size()) {
            return frameSyncData[currentFrameIndex].inFlightFence;
        }
        return VK_NULL_HANDLE;
    }

    /**
     * @brief Get the ring index THIS frame's ExecuteImpl calls will use.
     *
     * B2 ring-lag fix (batch-28): the earlier doc here ("advances only in
     * CleanupImpl") was FALSE — ExecuteImpl itself advances currentFrameIndex
     * at its own top, BEFORE publishing it via ctx.Out(CURRENT_FRAME_INDEX).
     * So a PreTick reader of the raw member was always one slot BEHIND what
     * this same frame's Execute pass (and everything wired from its
     * CURRENT_FRAME_INDEX output — descriptor sets, dispatch) actually uses.
     * Predict that same advance here so PreTick and Execute agree on which
     * ring slot belongs to this frame.
     */
    uint32_t GetCurrentFrameIndex() const {
        return (currentFrameIndex + 1) % FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;
    }

    // Acquire before *any* mapped writes, including those made before
    // Execute. Repeating the acquire without submitting is harmless.
    [[nodiscard]] bool AcquireNext();
    void DrainVersions();
    void OnRetired(uint64_t frame, std::function<void()> publish);

    using Reader = QueueUse;
    [[nodiscard]] Reader LastReader() const;

protected:
    // Template method pattern - override *Impl() methods
    void TypedSetupImpl(TypedSetupContext& ctx) override;
    void TypedCompileImpl(TypedCompileContext& ctx) override;
    void TypedExecuteImpl(TypedExecuteContext& ctx) override;
    void TypedCleanupImpl(TypedCleanupContext& ctx) override;
    void TypedDeviceReleaseImpl(TypedCleanupContext& ctx) override;

    void HandleFrameEnd();

private:
    // Per-flight synchronization data (for CPU-GPU sync)
    struct FrameSyncData {
        VkFence inFlightFence = VK_NULL_HANDLE;
        bool recording = false;
    };

    std::vector<FrameSyncData> frameSyncData;    // Size = MAX_FRAMES_IN_FLIGHT (per-flight CPU-GPU fences)
    struct Version {
        Reader reader;
        uint64_t frame = 0;
        uint64_t generation = 0;
        std::function<void()> publish;
    };
    std::vector<Version> versions_;
    bool Reclaim(bool drain);
    bool Check(VkResult result, const char* site);
    std::vector<VkSemaphore> imageAvailableSemaphores;  // Size = MAX_FRAMES_IN_FLIGHT (per-flight acquisition)
    // FR-3: renderComplete semaphores + present fences (per-IMAGE) now owned by SwapChainNode.
    uint32_t currentFrameIndex = 0;              // Current frame-in-flight index
    VkSemaphore timelineSemaphore_ = VK_NULL_HANDLE;  // Per-loop timeline semaphore (P5a M1); persistent across recompile
    uint64_t frameBase_ = 0;                     // Monotonic base offset per frame; never reset on recompile
    VkResult frameCompletionSubmitFailure_ = VK_SUCCESS;
    bool frameEndSubscribed_ = false;
    bool isCreated = false;
};

} // namespace Vixen::RenderGraph
