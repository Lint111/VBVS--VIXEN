#include "VulkanGraphApplication.h"
#include "EnvironmentFlags.h"
#include "Nodes/DeviceNode.h"
#include "Nodes/FrameSyncNode.h"
#include "Nodes/StorageBufferNode.h"
#include "Nodes/PhotonCellParamsConfigNode.h"
#include "Nodes/PhotonCellTableNode.h"
#include "RunDataPaths.h"

#include <filesystem>
#include <fstream>

void VulkanGraphApplication::DeInitialize() {
    // Prevent double cleanup (called from both main and destructor)
    if (deinitialized) {
        return;
    }
    deinitialized = true;

    // A terminal render tick has no following frame to process asynchronous off-graph readbacks.
    // Flush the graph-owned submission queue while the device and render target are still alive,
    // then poll the completed capture handles before teardown can discard their staging buffers.
    if (renderGraph && (!pendingHudCapturePath_.empty() || pendingHudCapture_ ||
                        !pendingOffscreenCaptures_.empty())) {
        // Offscreen captures were begun on offscreenDeviceNode_ (CaptureOffscreenFrameToPng); a graph
        // whose device is not named main_device (the offscreen UI graph's ui_device) must still flush.
        auto* deviceInst = pendingOffscreenCaptures_.empty()
            ? nullptr
            : static_cast<DeviceNode*>(renderGraph->GetInstance(offscreenDeviceNode_));
        if (!deviceInst) deviceInst = static_cast<DeviceNode*>(renderGraph->GetInstanceByName("main_device"));
        if (deviceInst) {
            if (auto* device = deviceInst->GetVulkanDevice()) {
                const auto waited = renderGraph->FlushSubmittedWork(device);
                PollPendingCaptures();
                if (!waited.Ok() && mainLogger) {
                    VIXEN_LOG_ERROR(mainLogger, "[DeInitialize] pending capture queue did not retire: " +
                                      std::to_string(waited.result));
                }
            }
        }
    }

    // No future slot acquisition will publish the terminal measurements.
    if (renderGraph) {
        if (auto* sync = dynamic_cast<FrameSyncNode*>(renderGraph->GetInstanceByName("frame_sync")))
            sync->DrainVersions();
        PollRecipePreviewFences();
    }
    if (hitAccumEnabled_ && VIXEN_DIAGNOSTIC_ENV("VIXEN_HIT_ACCUM_PROBE_LOG")) {
        RunHitAccumDiagReadback();
    }
    if (auto* photonParams = static_cast<PhotonCellParamsConfigNode*>(
            renderGraph ? renderGraph->GetInstance(photonCellParamsBuffer_) : nullptr);
        photonParams && photonParams->ProbeLogEnabled()) {
        RunPhotonCellDiagReadback();
    }
    perfCsvWriter_.Flush();

    // Sprint 6.3: Publish shutdown event BEFORE any cleanup
    // CalibrationStore subscribes and saves automatically
    if (messageBus) {
        auto shutdownEvent = std::make_unique<Vixen::EventBus::ApplicationShuttingDownEvent>(0);
        messageBus->PublishImmediate(*shutdownEvent);  // Immediate - no queue processing
        VIXEN_LOG_INFO(mainLogger, "Published ApplicationShuttingDownEvent");
    }

    // Extract logs BEFORE destroying the render graph
    // With shared_ptr ownership:
    // 1. Nodes still alive → refcount = 2 (node + parent)
    // 2. Extract logs safely
    // 3. Destroy render graph → node destructors drop their refs (refcount 2→1)
    // 4. Loggers stay alive under main logger (refcount = 1)
    // 5. Clear children → refcount 1→0, automatic cleanup
    if (mainLogger && mainLogger->IsEnabled()) {
        try {
            std::string logs = mainLogger->ExtractLogs();
            // Write logs into the run-data dir (VIXEN_RUN_DATA_DIR, else the executable's build dir).
            const std::filesystem::path logPath = Vixen::App::AppLogPath(Vixen::App::RunDataDir());
            std::error_code logPathError;
            std::filesystem::create_directories(logPath.parent_path(), logPathError);
            std::ofstream logFile(logPath);
            if (logFile.is_open()) {
                logFile << logs;
                logFile.close();
                VIXEN_LOG_INFO(mainLogger, "Logs written to " + logPath.string());
            }
        } catch (...) {
            // Best-effort: don't throw during cleanup
        }
    }

    // Clear all child logger references (drops refcount 1→0, automatic cleanup)
    if (mainLogger) {
        mainLogger->ClearChildren();
    }

    // CRITICAL: Destroy render graph (triggers CleanupStack execution) BEFORE base class destroys device
    // NOTE: RenderGraph destructor handles cache saving automatically
    // This ensures all node-owned Vulkan resources (buffers, images, views, shaders) are destroyed
    // while the VkDevice is still valid.
    // The R877 generated render-system pipeline is app-owned (its descriptor pool, module and
    // one-off reflected set layout are not owned by the graph caches), so release those handles
    // before the graph destroys the device. Bucket-specific recipe pipelines were retired by R889.
    if (renderSystemPipelineReady_ && renderGraph) {
        if (auto* deviceInst = static_cast<DeviceNode*>(renderGraph->GetInstanceByName("main_device"))) {
            if (auto* device = deviceInst->GetVulkanDevice()) {
                vkDeviceWaitIdle(device->device);
                if (renderSystemPipeline_.descriptorPool != VK_NULL_HANDLE)
                    vkDestroyDescriptorPool(device->device, renderSystemPipeline_.descriptorPool, nullptr);
                if (renderSystemPipeline_.shaderModule != VK_NULL_HANDLE)
                    vkDestroyShaderModule(device->device, renderSystemPipeline_.shaderModule, nullptr);
                if (renderSystemPipeline_.descriptorSetLayout != VK_NULL_HANDLE)
                    vkDestroyDescriptorSetLayout(device->device, renderSystemPipeline_.descriptorSetLayout, nullptr);
            }
        }
        renderSystemPipeline_ = {};
        renderSystemPipelineReady_ = false;
    }
    // E11-T1: PolicyStencilTileBuffer readback — app-level (not a node's own
    // CleanupImpl) because the tile buffer and RayTraceBuffer's [PolicyStencil]
    // print (VoxelGridNode::CleanupImpl) are owned by different nodes with no
    // shared access; renderGraph->GetInstanceByName is still valid here, the
    // same pattern as other app-level diagnostic readbacks; this is the last point before
    // engine_.reset() destroys every node (including this one).
    if (std::getenv("VIXEN_POLICY_STENCIL_TILES") && renderGraph) {
        if (auto* deviceInst = static_cast<DeviceNode*>(renderGraph->GetInstanceByName("main_device"))) {
            if (auto* device = deviceInst->GetVulkanDevice()) {
                if (auto* tileNode = static_cast<StorageBufferNode*>(
                        renderGraph->GetInstanceByName("policy_stencil_tile_buffer"))) {
                    vkDeviceWaitIdle(device->device);
                    if (void* mapped = tileNode->MapForReadback(device)) {
                        auto* words = reinterpret_cast<uint32_t*>(mapped);
                        const size_t wordCount = static_cast<size_t>(tileNode->GetSizeBytes() / 4);
                        const uint32_t header = wordCount > 0 ? words[0] : 0u;
                        const uint32_t skipped = wordCount > 1 ? words[1] : 0u;
                        uint32_t nonZeroTiles = 0u;
                        for (size_t i = 2; i < wordCount; ++i) {
                            if (words[i] != 0u) ++nonZeroTiles;
                        }
                        std::cout << "[PolicyStencilTiles] imgWidth=" << (header >> 16u)
                                   << " imgHeight=" << (header & 0xFFFFu)
                                   << " skippedPixels=" << skipped
                                   << " nonZeroTiles=" << nonZeroTiles
                                   << " totalTileSlots=" << (wordCount > 2 ? wordCount - 2 : 0)
                                   << std::endl;
                        tileNode->UnmapReadback(device);
                    }
                }
            }
        }
    }

    if (mainLogger && mainLogger->IsEnabled()) {
        VIXEN_LOG_INFO(mainLogger, "[DeInitialize] Destroying render graph...");
    }
    // AR#7: one reset tears down the whole EngineContext in order — calibration -> graph
    // (node cleanup, while the base-class VkDevice below is still valid) -> bus -> registry.
    engine_.reset();
    nodeRegistry = nullptr;
    messageBus = nullptr;
    renderGraph = nullptr;
    if (mainLogger && mainLogger->IsEnabled()) {
        VIXEN_LOG_INFO(mainLogger, "[DeInitialize] EngineContext (graph + registry + bus + calibration) destroyed");
    }

    // Graph nodes handle their own cleanup (including window)

    // Call base class cleanup (destroys device and instance)
    if (mainLogger) {
        VIXEN_LOG_INFO(mainLogger, "[DeInitialize] Calling base class DeInitialize...");
    }
    VulkanApplicationBase::DeInitialize();
    if (mainLogger) {
        VIXEN_LOG_INFO(mainLogger, "[DeInitialize] Base class DeInitialize complete");
    }

    if (mainLogger) {
        VIXEN_LOG_INFO(mainLogger, "VulkanGraphApplication deinitialized");
    }
}
