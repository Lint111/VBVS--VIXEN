#include "VulkanGraphApplication.h"
#include "EnvironmentFlags.h"
#include "VulkanSwapChain.h"
#include "FrameCapture.h"
#include "Nodes/SwapChainNode.h"
#include "Nodes/DeviceNode.h"
#include "Nodes/RenderTargetNode.h"
#include "Nodes/StorageBufferNode.h"
#include "Nodes/BodyOctreeSceneNode.h"
#include "Nodes/CameraNode.h"
#include "Nodes/RaySizeCoefNode.h"
#include "Debug/RenderTargetReadback.h"
#include "Generated/RenderSystems.g.h"

#include <stb_image_write.h>

#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

void VulkanGraphApplication::PollPendingCaptures() {
    if (!pendingHudCapturePath_.empty()) {
        std::string captureErr;
        const std::string path = pendingHudCapturePath_;
        if (!CaptureHudFrameToPng(path, captureErr) &&
            !pendingHudCapture_ && pendingOffscreenCaptures_.empty() && mainLogger) {
            VIXEN_LOG_ERROR(mainLogger, "[VulkanGraphApplication] CaptureHudFrameToPng failed for " + path + ": " + captureErr);
        }
    }
    for (auto it = pendingOffscreenCaptures_.begin(); it != pendingOffscreenCaptures_.end();) {
        std::string captureErr;
        if (!it->request->Poll(captureErr)) {
            ++it;
            continue;
        }
        const std::string path = it->path;
        it = pendingOffscreenCaptures_.erase(it);
        if (!captureErr.empty() && mainLogger) {
            VIXEN_LOG_ERROR(mainLogger, "[VulkanGraphApplication] CaptureOffscreenFrameToPng failed for " + path + ": " + captureErr);
        }
    }
}

void VulkanGraphApplication::RunHdrMeterDebugReadback() {
    static uint64_t lastLoggedFrame = ~uint64_t(0);
    if (lastLoggedFrame == frameCounter_ || !renderGraph) return;
    // VIXEN_HDR_METER_DEBUG=<n> logs the first n frames (any non-number: 120).
    const char* framesEnv = VIXEN_DIAGNOSTIC_ENV("VIXEN_HDR_METER_DEBUG");
    const uint64_t loggedFrames = framesEnv && std::strtoull(framesEnv, nullptr, 10) > 1
        ? std::strtoull(framesEnv, nullptr, 10) : 120u;
    if (frameCounter_ >= loggedFrames) return;
    auto* meter = static_cast<StorageBufferNode*>(renderGraph->GetInstanceByName("exposure_meter_buffer"));
    auto* deviceNode = static_cast<DeviceNode*>(renderGraph->GetInstanceByName("main_device"));
    if (!meter || !deviceNode || !deviceNode->GetVulkanDevice()) return;
    auto* device = deviceNode->GetVulkanDevice();
    vkDeviceWaitIdle(device->device); // observation-only settle point; never used by the meter
    if (void* mapped = meter->MapForReadback(device)) {
        // ExposureHistogram.glsl ExposureMeterState: applied log2 exposure, state word,
        // metered scene EV100 and the clamped log2 target the adaptation approaches.
        float state[4];
        std::memcpy(state, mapped, sizeof(state));
        meter->UnmapReadback(device);
        std::cout << "[HDRMeter] frame=" << frameCounter_ << " log2Exposure=" << state[0]
                  << " meteredEV100=" << state[2] << " targetLog2Exposure=" << state[3]
                  << " exposure=" << std::exp2(state[0]) << "\n";
        lastLoggedFrame = frameCounter_;
    }
}

bool VulkanGraphApplication::CaptureFrameToPng(const std::string& path) {
    FlushProceduralShaderSwap();  // a capture shows the settled (swapped) pipeline, deterministically
    // M4b: headless GPU-frame snapshot. Reuses Vixen::Profiler::FrameCapture (already ships the
    // barrier -> vkCmdCopyImageToBuffer -> map -> BGRA->RGBA swizzle -> stbi_write_png sequence,
    // proven in the BenchmarkRunner path) instead of re-deriving that readback here.
    if (!renderGraph) {
        if (mainLogger) VIXEN_LOG_ERROR(mainLogger, "[CaptureFrameToPng] RenderGraph not initialized");
        return false;
    }
    // "main_swapchain" is registered by BuildRenderGraph.cpp. SwapChainNode::CompileImpl already
    // calls SetDevice() on itself from its VULKAN_DEVICE_IN connection, so the node IS the device
    // handle we need too — no separate "main_device" lookup.
    auto* swapChainNode = static_cast<Vixen::RenderGraph::SwapChainNode*>(
        renderGraph->GetNodeByName("main_swapchain"));
    if (!swapChainNode) {
        if (mainLogger) VIXEN_LOG_ERROR(mainLogger, "[CaptureFrameToPng] 'main_swapchain' node not found");
        return false;
    }
    auto* device = swapChainNode->GetDevice();
    SwapChainPublicVariables* swapVars = swapChainNode->GetSwapchainPublic();
    if (!device || !swapVars) {
        if (mainLogger) VIXEN_LOG_ERROR(mainLogger, "[CaptureFrameToPng] swapchain has no device/public vars yet");
        return false;
    }

    if (!pendingFrameCapturePath_.empty() && pendingFrameCapturePath_ != path) {
        if (mainLogger) VIXEN_LOG_ERROR(mainLogger, "[CaptureFrameToPng] another capture is pending");
        return false;
    }
    if (!frameCapture_) frameCapture_ = std::make_unique<Vixen::Profiler::FrameCapture>();
    if (!frameCapture_->IsInitialized() && !frameCapture_->Initialize(
            device, device->device, *device->gpu, device->queue, device->graphicsQueueIndex,
            swapVars->Extent.width, swapVars->Extent.height)) {
        if (mainLogger) VIXEN_LOG_ERROR(mainLogger, "[CaptureFrameToPng] FrameCapture::Initialize failed");
        return false;
    }

    // FrameCapture writes to <outputPath>/debug_images/<testName>_frame<N>.png (its test-harness
    // convention) rather than an exact path — capture into the caller's directory under that
    // convention, then rename to the exact path requested.
    std::filesystem::path want(path);
    Vixen::Profiler::CaptureConfig cfg;
    cfg.outputPath = want.parent_path().empty() ? std::filesystem::path(".") : want.parent_path();
    cfg.testName = want.stem().string();
    cfg.frameNumber = 0;
    Vixen::Profiler::CaptureResult result;
    if (!pendingFrameCapturePath_.empty()) {
        if (!frameCapture_->Poll(result)) return false;
        pendingFrameCapturePath_.clear();
    } else {
        result = frameCapture_->Capture(swapVars, swapChainNode->GetCurrentImageIndex(), cfg);
        if (result.pending) {
            pendingFrameCapturePath_ = path;
            return false;
        }
    }
    if (!result.success) {
        if (mainLogger) VIXEN_LOG_ERROR(mainLogger, "[CaptureFrameToPng] capture failed: " + result.errorMessage);
        return false;
    }
    std::error_code ec;
    std::filesystem::rename(result.savedPath, want, ec);
    if (ec) {
        if (mainLogger) VIXEN_LOG_ERROR(mainLogger, "[CaptureFrameToPng] rename to '" + path + "' failed: " + ec.message());
        return false;
    }
    if (mainLogger) VIXEN_LOG_INFO(mainLogger, "[CaptureFrameToPng] wrote " + path + " (" +
                                      std::to_string(result.capturedWidth) + "x" +
                                      std::to_string(result.capturedHeight) + ")");
    return true;
}

bool VulkanGraphApplication::SwapchainImageIsValid() const {
    // Mirrors CaptureFrameToPng's node/vars lookup, but only checks that the currently-acquired
    // image index is in range. An aborted frame (swapchain recreation) leaves currentImageIndex at
    // UINT32_MAX; capturing then fails with "Image index out of range". The host polls this to pick
    // a good frame.
    if (!renderGraph) return false;
    auto* swapChainNode = static_cast<Vixen::RenderGraph::SwapChainNode*>(
        renderGraph->GetNodeByName("main_swapchain"));
    if (!swapChainNode) return false;
    SwapChainPublicVariables* swapVars = swapChainNode->GetSwapchainPublic();
    if (!swapVars) return false;
    return swapChainNode->GetCurrentImageIndex() < swapVars->colorBuffers.size();
}

bool VulkanGraphApplication::CaptureHudFrameToPng(const std::string& path, std::string& err) {
    FlushProceduralShaderSwap();
    if (pendingHudCapture_) {
        if (pendingHudCapturePath_ != path) {
            err = "CaptureHudFrameToPng: another capture is pending";
            return false;
        }
        if (!pendingHudCapture_->Poll(err)) return false;
        pendingHudCapture_.reset();
        pendingHudCapturePath_.clear();
        return err.empty();
    }
    if (presentationTarget_ == PresentationTarget::Offscreen) {
        return CaptureOffscreenFrameToPng(path, err);
    }

    // Live lookups every call (mirrors EditorApplication::CaptureFrameToPng / GetWindowHandle's
    // rule) -- the target and device node persist across recompile, but re-resolving by name is
    // this codebase's established pattern for host-facing capture lookups.
    //
    // Reads "main_swapchain", NOT "compute_render_target": the compute dispatch blits its
    // offscreen compute_render_target INTO the swapchain, and UIRenderNode's composite pass then
    // LOADs and draws the HUD directly onto that SAME swapchain image (see BuildRenderGraph.cpp's
    // UI-composite-pass comment) -- compute_render_target is a physically separate VkImage that
    // never receives the HUD draw. Readback derives and restores the composite target's layout.
    if (!renderGraph) {
        err = "CaptureHudFrameToPng: no render graph";
        return false;
    }
    static constexpr const char* kCaptureTargetName = "main_swapchain";
    auto* targetInst = renderGraph->GetInstanceByName(kCaptureTargetName);
    if (!targetInst) {
        err = std::string("CaptureHudFrameToPng: instance '") + kCaptureTargetName + "' not found";
        return false;
    }
    Resource* targetOutput = targetInst->GetOutput(1, 0);  // SWAPCHAIN_PUBLIC (slot 1)
    if (!targetOutput) {
        err = "CaptureHudFrameToPng: capture target has no SWAPCHAIN_PUBLIC output yet (graph not compiled?)";
        return false;
    }
    auto* renderTarget = targetOutput->GetHandle<Vixen::Vulkan::Resources::IRenderTarget*>();
    if (!renderTarget) {
        err = "CaptureHudFrameToPng: SWAPCHAIN_PUBLIC output handle is null";
        return false;
    }

    auto* deviceInst = static_cast<DeviceNode*>(renderGraph->GetInstanceByName("main_device"));
    if (!deviceInst || !deviceInst->GetVulkanDevice()) {
        err = "CaptureHudFrameToPng: 'main_device' not found or has no VulkanDevice";
        return false;
    }
    auto* device = deviceInst->GetVulkanDevice();

    pendingHudCapture_ = Vixen::RenderGraph::Debug::BeginCaptureRenderTargetToPng(
        device, renderTarget, device->queue, device->graphicsQueueIndex, path, err);
    if (!pendingHudCapture_) return false;
    pendingHudCapturePath_ = path;
    err.clear();
    return true;
}

bool VulkanGraphApplication::CaptureOffscreenFrameToPng(const std::string& path, std::string& err) {
    FlushProceduralShaderSwap();
    for (const auto& pending : pendingOffscreenCaptures_) {
        if (pending.path == path) {
            err.clear();
            return true;
        }
    }
    if (presentationTarget_ != PresentationTarget::Offscreen) {
        err = "CaptureOffscreenFrameToPng: graph presentation target is not offscreen";
        return false;
    }
    if (!renderGraph) {
        err = "CaptureOffscreenFrameToPng: no render graph";
        return false;
    }
    auto* targetNode = renderGraph->GetInstance(offscreenTargetNode_);
    if (!targetNode) {
        err = "CaptureOffscreenFrameToPng: selected offscreen render target not found";
        return false;
    }
    Resource* targetOutput = targetNode->GetOutput(0, 0);
    if (!targetOutput) {
        err = "CaptureOffscreenFrameToPng: target output is unavailable (graph not compiled?)";
        return false;
    }
    auto* target = targetOutput->GetHandle<Vixen::Vulkan::Resources::IRenderTarget*>();
    if (!target) {
        err = "CaptureOffscreenFrameToPng: target output is null";
        return false;
    }
    auto* deviceNode = static_cast<DeviceNode*>(renderGraph->GetInstance(offscreenDeviceNode_));
    if (!deviceNode || !deviceNode->GetVulkanDevice()) {
        err = "CaptureOffscreenFrameToPng: selected offscreen device not found or has no VulkanDevice";
        return false;
    }
    auto* device = deviceNode->GetVulkanDevice();
    auto pending = Vixen::RenderGraph::Debug::BeginCaptureRenderTargetToPng(
        device, target, device->queue, device->graphicsQueueIndex, path, err);
    if (!pending) return false;
    pendingOffscreenCaptures_.push_back(PendingOffscreenCapture{std::move(pending), path});
    err.clear();
    return true;
}
