#include "error/VulkanError.h"

#include "Nodes/FrameSyncNode.h"
#include "EnvironmentFlags.h"
#include "Core/NodeRegistration.h"
#include "Core/RenderGraph.h"
#include "Core/FailScenario.h"
#include "Core/PhaseTiming.h"
#include "Core/GPUQueryManager.h"
#include "FrameTrace.h"
#include "VulkanDevice.h"
#include "Core/NodeLogging.h"
#include "Message.h"
#include <stdexcept>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace Vixen::RenderGraph {

// ====== FrameSyncNodeType ======


// ====== FrameSyncNode ======

FrameSyncNode::FrameSyncNode(
    const std::string& instanceName,
    NodeType* nodeType
)
    : TypedNode<FrameSyncNodeConfig>(instanceName, nodeType)
{
}

void FrameSyncNode::TypedSetupImpl(TypedSetupContext& ctx) {
    // Graph-scope initialization only (no input access)
    NODE_LOG_DEBUG("FrameSyncNode: Setup (graph-scope initialization)");

    if (GetMessageBus() && !frameEndSubscribed_) {
        const EventBus::EventSubscriptionID subscription = SubscribeToMessage(
            EventBus::FrameEndEvent::TYPE,
            [this](const EventBus::BaseEventMessage&) {
                HandleFrameEnd();
                return true;
            });
        frameEndSubscribed_ = subscription != 0;
    }
}

void FrameSyncNode::TypedCompileImpl(TypedCompileContext& ctx) {
    // Access device input (compile-time dependency)
    VulkanDevice* devicePtr = ctx.In(FrameSyncNodeConfig::VULKAN_DEVICE);

    if (devicePtr == nullptr) {
        std::string errorMsg = "FrameSyncNode: VulkanDevice input is null";
        NODE_LOG_ERROR(errorMsg);
        throw std::runtime_error(errorMsg);
    }

    // Set base class device member for cleanup tracking
    SetDevice(devicePtr);
    // Phase 0.4 / FR-3: FrameSyncNode owns only per-FLIGHT sync (CPU-GPU fences +
    // imageAvailable semaphores). Per-IMAGE renderComplete semaphores and present
    // fences are owned by SwapChainNode (sized to the exact swapchain image count).
    constexpr uint32_t flightCount = FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;

    NODE_LOG_INFO("Creating per-flight synchronization primitives: MAX_FRAMES_IN_FLIGHT="
                  + std::to_string(flightCount));

    // Create per-flight fences (CPU-GPU sync)
    frameSyncData.resize(flightCount);
    versions_.resize(flightCount);

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;  // Start signaled so first frame doesn't wait

    for (uint32_t i = 0; i < flightCount; i++) {
        VK_CHECK_THROW(vkCreateFence(device->device, &fenceInfo, nullptr, &frameSyncData[i].inFlightFence), "Failed to create in-flight fence for frame " + std::to_string(i));
        NODE_LOG_INFO("Flight " + std::to_string(i) + ": fence=0x"
                      + std::to_string(reinterpret_cast<uint64_t>(frameSyncData[i].inFlightFence)));
    }

    // Phase 0.6: CORRECT per Vulkan validation guide
    // https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html
    //
    // CRITICAL: renderComplete MUST be per-IMAGE, not per-FLIGHT!
    //
    // Reason: vkQueuePresentKHR holds the renderComplete semaphore until the presentation
    // engine finishes displaying the image. This can take longer than GPU rendering.
    // Fences only track GPU work completion, NOT presentation completion.
    //
    // - imageAvailable: per-FLIGHT (tracks frame pacing)
    // - renderComplete: per-IMAGE (tracks presentation engine usage per swapchain image)

    imageAvailableSemaphores.resize(flightCount);  // Per-FLIGHT for acquisition

    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    // Create per-FLIGHT acquisition semaphores
    for (uint32_t i = 0; i < flightCount; i++) {
        VK_CHECK_THROW(vkCreateSemaphore(device->device, &semaphoreInfo, nullptr, &imageAvailableSemaphores[i]), "Failed to create imageAvailable semaphore for flight " + std::to_string(i));
    }

    isCreated = true;
    currentFrameIndex = 0;

    // P5a M1: create the per-loop timeline semaphore ONCE (persistent across recompile so the
    // monotonic counter is never reset by resize/recompile). Guard on VK_NULL_HANDLE so a second
    // CompileImpl (e.g. swapchain resize) is a no-op for this object.
    if (timelineSemaphore_ == VK_NULL_HANDLE) {
        VkSemaphoreTypeCreateInfo typeInfo{};
        typeInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        typeInfo.initialValue = 0;

        VkSemaphoreCreateInfo semInfo{};
        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        semInfo.pNext = &typeInfo;

        VK_CHECK_THROW(vkCreateSemaphore(device->device, &semInfo, nullptr, &timelineSemaphore_), "FrameSyncNode: failed to create per-loop timeline semaphore");
        NODE_LOG_INFO("Created per-loop timeline semaphore (auto-sync P5a M1)");
    }

    // Set initial outputs (flight 0)
    ctx.Out(FrameSyncNodeConfig::CURRENT_FRAME_INDEX, currentFrameIndex);
    ctx.Out(FrameSyncNodeConfig::IN_FLIGHT_FENCE, frameSyncData[currentFrameIndex].inFlightFence);

    // Output the per-FLIGHT imageAvailable array
    ctx.Out(FrameSyncNodeConfig::IMAGE_AVAILABLE_SEMAPHORES_ARRAY, imageAvailableSemaphores);

    // P5a M1: publish safe compile-time defaults for the new timeline slots.
    // frameBase_ is NOT reset here — it must survive recompile to keep the counter monotonic.
    ctx.Out(FrameSyncNodeConfig::TIMELINE_SEMAPHORE, timelineSemaphore_);
    ctx.Out(FrameSyncNodeConfig::TIMELINE_FRAME_BASE, frameBase_);

    NODE_LOG_INFO("Per-flight synchronization primitives created successfully");
    NODE_LOG_INFO("Created " + std::to_string(imageAvailableSemaphores.size()) + " imageAvailable semaphores (per-flight)");
}

void FrameSyncNode::TypedExecuteImpl(TypedExecuteContext& ctx) {
    if (frameCompletionSubmitFailure_ != VK_SUCCESS) {
        NODE_LOG_ERROR("FrameSyncNode: frame completion timeline previously failed: " +
                       std::to_string(frameCompletionSubmitFailure_));
        GetOwningGraph()->ReportGpuFault("FrameSyncNode::frameCompletion (latched)", frameCompletionSubmitFailure_, true);
        return;
    }

    // Some graphs have no application prologue. Guard the same slot
    // here as well, before publishing its index to dependent nodes.
    if (!AcquireNext()) return;
    currentFrameIndex = GetCurrentFrameIndex();
    const uint64_t stride = GetOwningGraph()->GetFrameSyncSchedule().timelineValuesPerFrame;
    frameBase_ = NextFrameBase(frameBase_, stride);

    // Keep the binary fence wait for existing consumers that use it as a mid-frame
    // synchronization point (for example, optional debug readback).
    VkFence currentFence = frameSyncData[currentFrameIndex].inFlightFence;
    // Poll first as well: vkGetFenceStatus also reports device loss, and the bounded wait runs only
    // while the fence is genuinely unsignalled.
    const VkResult waitResult = [&] {
        VkResult status = vkGetFenceStatus(device->device, currentFence);
        if (status == VK_NOT_READY) {
            PhaseTiming::ScopedWait fenceTimer("frame-sync-fence");
            status = vkWaitForFences(device->device, 1, &currentFence, VK_TRUE, GpuWaitBoundNs());
        }
        return VIXEN_FAULT_FILTER(GetOwningGraph(), FenceWait, status);
    }();

    // AR#1 Phase 3 (Increment 1): this fence wait runs every frame and is the universal, earliest
    // backstop for device loss — when the GPU device is lost, the submitted work never completes and
    // the wait returns VK_ERROR_DEVICE_LOST immediately. Latch it on the graph so RenderFrame() reports
    // a distinct status (and, in Increment 2, triggers a rebuild on a fresh device). Bail out before
    // publishing this frame's now-invalid fence/semaphore handles downstream.
    if (ClassifyGpuResult(waitResult, true) != GpuFaultKind::None) {
        NODE_LOG_ERROR("GPU fault (VkResult " + std::to_string(waitResult) +
                       ") while waiting on in-flight fence (flight "
                       + std::to_string(currentFrameIndex) + ")");
        GetOwningGraph()->ReportGpuFault("FrameSyncNode::vkWaitForFences", waitResult, true);
        return;
    }

    frameSyncData[currentFrameIndex].recording = true;
    // Note: Fence will be reset by GeometryRenderNode before submission

    // Update outputs with current frame's fence
    ctx.Out(FrameSyncNodeConfig::CURRENT_FRAME_INDEX, currentFrameIndex);
    ctx.Out(FrameSyncNodeConfig::IN_FLIGHT_FENCE, currentFence);

    // Re-output the per-FLIGHT imageAvailable array for Execute-phase connections
    ctx.Out(FrameSyncNodeConfig::IMAGE_AVAILABLE_SEMAPHORES_ARRAY, imageAvailableSemaphores);

    // Publish timeline outputs for scheduled resource hazards and frame completion tracking.
    ctx.Out(FrameSyncNodeConfig::TIMELINE_SEMAPHORE, timelineSemaphore_);
    ctx.Out(FrameSyncNodeConfig::TIMELINE_FRAME_BASE, frameBase_);
}

bool FrameSyncNode::Check(VkResult result, const char* site) {
    if (result == VK_SUCCESS) return true;
    frameCompletionSubmitFailure_ = result;
    GetOwningGraph()->ReportGpuFault(site, result, true);
    return false;
}

FrameSyncNode::Reader FrameSyncNode::LastReader() const {
    return currentFrameIndex < versions_.size() ? versions_[currentFrameIndex].reader : Reader{};
}

void FrameSyncNode::HandleFrameEnd() {
    if (!frameEndSubscribed_ || !isCreated || currentFrameIndex >= versions_.size() ||
        !frameSyncData[currentFrameIndex].recording) return;
    frameSyncData[currentFrameIndex].recording = false;

    // Sibling submissions rejoin the owner. Use the existing signal on
    // the final covering submission, even for a graph with no binary fence.
    const auto last = GetOwningGraph()->LastSubmittedUse(device->queue);
#if UNDERSET_NATIVE_BENCHMARK
    if (last.value && Vixen::FrameTrace::Enabled()) {
        uint64_t reached = 0;
        if (vkGetSemaphoreCounterValue(device->device, last.semaphore, &reached) == VK_SUCCESS) {
            const auto stamp = Vixen::FrameTrace::NowNs();
            Vixen::FrameTrace::Add("queue", reached >= last.value ? "empty" : "busy", stamp, stamp);
        }
    }
#endif
    auto& version = versions_[currentFrameIndex];
    version.reader = last;
    if (auto* queries = static_cast<GPUQueryManager*>(device->GetQueryManager())) {
        queries->InvalidateFrameResults(currentFrameIndex);
        const auto id = queries->Recording();
        version.frame = id.frame;
        version.generation = id.generation;
    }
    frameBase_ = FrameCompletionValue(frameBase_,
        GetOwningGraph()->GetFrameSyncSchedule().timelineValuesPerFrame);
}

void FrameSyncNode::OnRetired(uint64_t frame, std::function<void()> publish) {
    // A paused or aborted render can reach PostTick with no new reader.
    // Never replace the outstanding measurement for the previous frame.
    if (!LastReader().value || versions_[currentFrameIndex].frame != frame ||
        versions_[currentFrameIndex].publish) {
        publish();
        return;
    }
    versions_[currentFrameIndex].publish = std::move(publish);
}

bool FrameSyncNode::AcquireNext() { return Reclaim(false); }

void FrameSyncNode::DrainVersions() { (void)Reclaim(true); }

bool FrameSyncNode::Reclaim(bool drain) {
    if (frameCompletionSubmitFailure_ != VK_SUCCESS) return false;
    if (!isCreated || versions_.empty()) return true;
    const auto next = GetCurrentFrameIndex();
    VkSemaphore observed = VK_NULL_HANDLE;
    uint64_t reached = 0;
    // Visit in submission order. Only the slot that will be overwritten
    // can force a wait. Other samples stay attached to their own flight.
    for (uint32_t offset = 0; offset < versions_.size(); ++offset) {
        const uint32_t slot = (next + offset) % versions_.size();
        auto& version = versions_[slot];
        const auto use = version.reader;
        if (!use.value) continue;
        if (use.semaphore != observed) {
            observed = use.semaphore;
            if (!Check(vkGetSemaphoreCounterValue(device->device, observed, &reached),
                       "FrameSyncNode::vkGetSemaphoreCounterValue")) return false;
        }
        if (reached < use.value) {
            if (!drain && slot != next) break;
            PhaseTiming::ScopedWait timer("frame-sync-timeline");
            if (!Check(BoundedWaitSemaphore(device->device, observed, use.value).result,
                       "FrameSyncNode::vkWaitSemaphores")) return false;
            reached = use.value;
        }
#if UNDERSET_NATIVE_BENCHMARK
        if (slot == currentFrameIndex && Vixen::FrameTrace::Enabled()) {
            const auto stamp = Vixen::FrameTrace::NowNs();
            Vixen::FrameTrace::Add("queue", "previous-complete", stamp, stamp);
        }
#endif
        auto retired = std::move(version);
        version = {};
        if (auto* queries = static_cast<GPUQueryManager*>(device->GetQueryManager())) {
            VIXEN_FRAME_TRACE_SCOPE("perf", "gpu-timestamp-collect");
            queries->Retire(slot, {retired.frame, retired.generation}, retired.publish);
        } else if (retired.publish) {
            retired.publish();
        }
    }
    return true;
}

void FrameSyncNode::TypedCleanupImpl(TypedCleanupContext& ctx) {
    if (isCreated && device != nullptr && device->device != VK_NULL_HANDLE) {
        // Cleanup follows the graph drain. On device loss no query pool
        // may be touched and none of the old version handles may survive.
        versions_.clear();
        NODE_LOG_INFO("Destroying frame synchronization primitives");

        // Destroy per-flight fences
        for (auto& sync : frameSyncData) {
            if (sync.inFlightFence != VK_NULL_HANDLE) {
                vkDestroyFence(device->device, sync.inFlightFence, nullptr);
                sync.inFlightFence = VK_NULL_HANDLE;
            }
        }

        // Destroy per-flight imageAvailable semaphores
        for (auto& semaphore : imageAvailableSemaphores) {
            if (semaphore != VK_NULL_HANDLE) {
                vkDestroySemaphore(device->device, semaphore, nullptr);
                semaphore = VK_NULL_HANDLE;
            }
        }

        frameSyncData.clear();
        imageAvailableSemaphores.clear();
        currentFrameIndex = 0;
        isCreated = false;

        NODE_LOG_INFO("Frame synchronization primitives destroyed");
    }
}

void FrameSyncNode::TypedDeviceReleaseImpl(TypedCleanupContext& ctx) {
    // P5a M1: the per-loop timeline semaphore is PERSISTENT across recompile (resize/recompile must
    // NOT destroy it — that would reset the monotonic counter and collide with frames still in
    // flight). Torn down on shutdown AND device loss (a device-scoped object cannot outlive its
    // device; frameBase_ is CPU-side, so timeline monotonicity survives the recreate). KI-004 class.
    if (timelineSemaphore_ != VK_NULL_HANDLE &&
        device != nullptr && device->device != VK_NULL_HANDLE) {
        vkDestroySemaphore(device->device, timelineSemaphore_, nullptr);
        timelineSemaphore_ = VK_NULL_HANDLE;
        versions_.clear();
        frameCompletionSubmitFailure_ = VK_SUCCESS;
        NODE_LOG_INFO("Destroyed per-loop timeline semaphore (final teardown)");
    }
}

} // namespace Vixen::RenderGraph

// Self-registration (M3): registrar kept in this TU; RenderGraphNodes is whole-archived so it is not stripped.
VIXEN_REGISTER_NODE(Vixen::RenderGraph::FrameSyncNodeType);

#if defined(VIXEN_FAIL_SCENARIOS) && VIXEN_FAIL_SCENARIOS
namespace FS = Vixen::RenderGraph::FailScenario;
VIXEN_FAIL_SCENARIOS_DECLARE(Vixen::RenderGraph::FrameSyncNodeType,
    // Hard regression gate for KI-004 (resolved — two fixes): (1) NotifyDeviceLost() arms the
    // central frame abort so no downstream node executes on the condemned frame; (2) UIRenderNode
    // tears down its persistent per-image command buffers + RmlUi GPU objects on DeviceLost
    // (persistence is only valid across Recompile, where the device survives).
    VIXEN_SCENARIO(DeviceLostRecovery,
        FS::VkTransient{ .site = FS::FaultSite::FenceWait, .result = VK_ERROR_DEVICE_LOST },
        // The one-shot forced VK_ERROR_DEVICE_LOST drives the REAL detection path
        // (this node's fence wait → NotifyDeviceLost → frame aborts → RenderFrame returns
        // DEVICE_LOST → app Render() → RecoverFromDeviceLoss teardown-reverse/rebuild-forward).
        // On the healthy device the rebuild succeeds — the global criteria then prove
        // 30 frames of continuous post-recovery rendering, which is exactly the manual
        // VIXEN_SIMULATE_DEVICE_LOSS gate, automated.
        [](FS::ScenarioContext& c) {
            if (c.Graph()->IsDeviceLost())
                c.Fail("device-lost latch still set — recovery did not complete");
        })
);
#endif
