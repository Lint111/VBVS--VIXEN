#include "error/VulkanError.h"

#include "FrameTrace.h"
#include "Nodes/Common/PresentationSynchronization.h"
// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
// auto-sync FrameGraph P5b M2: generic single-compute-pass submit node.
//
// One node = one compute dispatch = one vkQueueSubmit2 = its OWN SubmitGroup. Lifts
// ComputeDispatchNode's per-image command-buffer allocation (CompileImpl) and
// recording + M1 deduped-signal / per-edge-wait submit (ExecuteImpl), but generic
// over the producer vs consumer role (PARAM_IS_CONSUMER):
//
//   - PRODUCER: compute + timeline SIGNAL only. No WSI wait, no fence, no swapchain
//     transition, NO binary handoff to the consumer — the producer→consumer order is
//     SOLELY the baked timeline edge.
//   - CONSUMER: waits binary imageAvailable (acquire) + per-edge timeline WAITS, writes
//     the swapchain image, signals binary renderComplete (Present), owns the fence, and
//     transitions the image GENERAL→PRESENT_SRC.

#include "Nodes/ComputeStageNode.h"
#include "Nodes/Common/CountedLaunch.h"
#include "Core/NodeRegistration.h"
#include "Core/RenderGraph.h"
#include "Data/Nodes/ComputeStageNodeConfig.h"
#include "VulkanDevice.h"
#include "ShaderDataBundle.h"
#include "IRenderTarget.h"
#include "Core/NodeLogging.h"
#include "SpirvReflector.h"
#include <algorithm>
#include <cstdio>
#include <set>
#include <stdexcept>

namespace Vixen::RenderGraph {

// Command buffers are frame-indexed (ring depth = frames-in-flight), NOT image-indexed:
// FrameSyncNode waits the per-flight completion timeline before reusing a slot (and retains its
// binary fence wait for existing mid-frame consumers), so the command-buffer ring matches the
// flight ring whose full-frame use it guards. Mirrors
// CameraNodeConfig::MAX_FRAMES_IN_FLIGHT / FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT (= 4).
static constexpr uint32_t COMMAND_BUFFER_RING_DEPTH = 4;

// ============================================================================
// NODETYPE FACTORY
// ============================================================================


// ============================================================================
// CONSTRUCTOR / SETUP
// ============================================================================

ComputeStageNode::ComputeStageNode(const std::string& instanceName, NodeType* nodeType)
    : TypedNode<ComputeStageNodeConfig>(instanceName, nodeType) {
    NODE_LOG_INFO("[ComputeStageNode] Constructor: " + instanceName);
}

void ComputeStageNode::TypedSetupImpl(TypedSetupContext& /*ctx*/) {
    NODE_LOG_DEBUG("[ComputeStageNode::SetupImpl] Graph-scope initialization");
}

// ============================================================================
// COMPILE — allocate one command buffer per swapchain image
// ============================================================================

void ComputeStageNode::TypedCompileImpl(TypedCompileContext& ctx) {
    VulkanDevice* devicePtr = ctx.In(ComputeStageNodeConfig::VULKAN_DEVICE_IN);
    if (!devicePtr) {
        throw std::runtime_error("[ComputeStageNode::CompileImpl] Vulkan device input is null");
    }
    SetDevice(devicePtr);

    if (externalInitialize_) {
        externalInitialize_(devicePtr);
    }

    commandPool_ = ctx.In(ComputeStageNodeConfig::COMMAND_POOL);
    if (commandPool_ == VK_NULL_HANDLE) {
        throw std::runtime_error("[ComputeStageNode::CompileImpl] Command pool is null/invalid");
    }

    // Command buffers are frame-indexed at the flight-ring depth, not by WSI image count. WSI
    // binaries are optional because an offscreen graph has neither acquire nor present handoffs.
    const uint32_t cmdBufferCount = COMMAND_BUFFER_RING_DEPTH;
    commandBuffers_.resize(cmdBufferCount);
    VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocInfo.commandPool = commandPool_;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = cmdBufferCount;

    std::vector<VkCommandBuffer> cmdBuffers(cmdBufferCount);
    VkResult result = vkAllocateCommandBuffers(GetDevice()->device, &allocInfo, cmdBuffers.data());
    VK_CHECK_THROW(result, "[ComputeStageNode::CompileImpl] vkAllocateCommandBuffers failed: " +
                                 std::to_string(result));
    for (uint32_t i = 0; i < cmdBufferCount; ++i) {
        commandBuffers_[i] = cmdBuffers[i];
        commandBuffers_.MarkDirty(i);
    }

    // Producer role: re-publish the FIRST written buffer handle so a downstream consumer
    // can bind it (descriptor) and so the connection topologically orders producer->
    // consumer. Sampled Lighting Inc3 M5: BUFFER_WRITE_ARRAY generalizes the old single-
    // buffer BUFFER_WRITE into an array; BUFFER_OUT stays a single-handle passthrough
    // (its only consumer, BuildFanInDemoGraph.cpp, wires each producer stage with
    // exactly ONE buffer in its write array) — element 0 is the whole array for every
    // existing/expected caller. The hazard edge itself is baked off the shared array
    // Resource*'s per-entry constituents (see Resource::hazardConstituents_), not this
    // passthrough — this only carries the handle value + ordering edge.
    std::vector<VkBuffer> writtenBuffers = ctx.In(ComputeStageNodeConfig::BUFFER_WRITE_ARRAY);
    VkBuffer writtenBuffer = writtenBuffers.empty() ? VK_NULL_HANDLE : writtenBuffers[0];
    ctx.Out(ComputeStageNodeConfig::BUFFER_OUT, writtenBuffer);
    ctx.Out(ComputeStageNodeConfig::VULKAN_DEVICE_OUT, GetDevice());

    NODE_LOG_INFO("[ComputeStageNode::CompileImpl] Allocated " + std::to_string(cmdBufferCount) +
                  " command buffers (frame-in-flight ring depth)");

    // Task 0.1 (Baked-Content Perf Audit, top action #9): GPU timing via the centralized
    // GPUQueryManager, same pattern as ComputeDispatchNode/UIRenderNode — lets direct_lighting/
    // spatial_reuse/probe_update each get their own PerfCsvWriter column. Only allocate once
    // (CompileImpl can re-run on recompile; a second AllocateQuerySlot call would leak a slot).
    if (!gpuPerfLogger_) {
        auto* queryMgrPtr = static_cast<GPUQueryManager*>(GetDevice()->GetQueryManager());
        if (queryMgrPtr) {
            auto queryManager = std::shared_ptr<GPUQueryManager>(GetDevice()->GetQueryManagerShared(), queryMgrPtr);
            gpuPerfLogger_ = std::make_shared<GPUPerformanceLogger>(GetInstanceName(), queryManager);
            gpuPerfLogger_->SetEnabled(true);
            gpuPerfLogger_->SetLogFrequency(120);  // ~2s at 60fps, matches ComputeDispatchNode
            gpuPerfLogger_->SetPrintToTerminal(false);
            // Standard stages report each queued tile submission through TiledDispatch::Collect.
            // An external recorder remains one opaque submission and uses the logger's normal
            // whole-dispatch path.
            gpuPerfLogger_->SetSpansSeveralSubmissions(!externalRecorder_);
            if (auto* nodeLogger = GetLogger()) {
                nodeLogger->AddChild(gpuPerfLogger_);
            }
            if (gpuPerfLogger_->IsTimingSupported()) {
                NODE_LOG_INFO("[ComputeStageNode] GPU performance timing enabled (slot " +
                             std::to_string(gpuPerfLogger_->GetQuerySlot()) + ")");
            } else {
                NODE_LOG_WARNING("[ComputeStageNode] GPU timing not supported on this device");
            }
        } else {
            NODE_LOG_WARNING("[ComputeStageNode] GPUQueryManager not available from VulkanDevice");
        }
    }

    const auto& sceneCost = GetOwningGraph()->GetSceneCostConfiguration();
    tiles_.Configure(GetDevice(), commandPool_, GetInstanceName(), TiledDispatch::Prior::Unknown,
                     &GetOwningGraph()->GetMainCacher(), sceneCost.sceneIdentity,
                     sceneCost.qualityProfile, nullptr);
}

// ============================================================================
// EXECUTE — record + vkQueueSubmit2 with timeline edge consumption
// ============================================================================

void ComputeStageNode::TypedExecuteImpl(TypedExecuteContext& ctx) {
    const bool isConsumer = GetParameterValue<bool>(ComputeStageNodeConfig::PARAM_IS_CONSUMER, false);

    const uint32_t imageIndex        = ctx.In(ComputeStageNodeConfig::IMAGE_INDEX);
    const uint32_t currentFrameIndex = ctx.In(ComputeStageNodeConfig::CURRENT_FRAME_INDEX);
    const std::vector<VkSemaphore>& imageAvailable = ctx.In(ComputeStageNodeConfig::IMAGE_AVAILABLE_SEMAPHORES_ARRAY);
    const std::vector<VkSemaphore>& renderComplete = ctx.In(ComputeStageNodeConfig::RENDER_COMPLETE_SEMAPHORES_ARRAY);
    VkFence inFlightFence = ctx.In(ComputeStageNodeConfig::IN_FLIGHT_FENCE);

    auto* target = ctx.In(ComputeStageNodeConfig::SWAPCHAIN_INFO);
    if (imageIndex == UINT32_MAX || currentFrameIndex >= commandBuffers_.size() ||
        (target && imageIndex >= target->GetImageCount())) {
        NODE_LOG_WARNING("[ComputeStageNode] Invalid image/frame index - skipping frame");
        return;
    }
    const auto handoffs = ResolveTargetSemaphoreHandoffs(
        target, imageAvailable, renderComplete, currentFrameIndex, imageIndex, isConsumer, isConsumer);

    // The designated consumer resets + owns this binary in-flight fence (producers submit with no
    // fence). Other graph submits can follow it, so FrameSyncNode's frame-end timeline marker is
    // the full-frame resource-reuse guard.
    if (isConsumer) {
        vkResetFences(GetDevice()->device, 1, &inFlightFence);
    }

    // Collect GPU performance results for this frame-in-flight (after fence wait) — same
    // placement as ComputeDispatchNode::ExecuteImpl.
    if (gpuPerfLogger_) {
        VIXEN_FRAME_TRACE_SCOPE("perf", GetInstanceName());
        gpuPerfLogger_->CollectResults(currentFrameIndex);
    }
    tiles_.Collect(currentFrameIndex, gpuPerfLogger_.get());

    // Re-record on input change (always re-record to refresh push constants each frame).
    VkPipeline currentPipeline = ctx.In(ComputeStageNodeConfig::COMPUTE_PIPELINE);
    VkPipelineLayout currentLayout = ctx.In(ComputeStageNodeConfig::PIPELINE_LAYOUT);
    std::vector<VkDescriptorSet> currentSets = ctx.In(ComputeStageNodeConfig::DESCRIPTOR_SETS);
    if (currentPipeline != lastPipeline_ || currentLayout != lastPipelineLayout_ ||
        currentSets != lastDescriptorSets_) {
        const auto bundle = ctx.In(ComputeStageNodeConfig::SHADER_DATA_BUNDLE);
        tiles_.SetPipeline(bundle && ShaderManagement::SpirvReflector::CanPreserveWorkgroupBuiltinsWhenTiled(
            bundle->GetSpirv(ShaderManagement::ShaderStage::Compute)),
            /*forgetEnvelope: another shader, not a re-bound set*/ currentPipeline != lastPipeline_);
        if (!tiles_.Tileable() && !externalRecorder_) {
            NODE_LOG_WARNING("[GPUYIELD_UNBOUNDED] missing shader bundle or NumWorkgroups dependency: " +
                             GetInstanceName());
            // stdout too: capture executables print only the application logger.
            std::printf("[GPUYIELD_UNBOUNDED] pass=%s\n", GetInstanceName().c_str());
            std::fflush(stdout);
        }
        commandBuffers_.MarkAllDirty();
        lastPipeline_ = currentPipeline;
        lastPipelineLayout_ = currentLayout;
        lastDescriptorSets_ = currentSets;
    }

    // Command buffer is frame-indexed (flight ring), guarded by FrameSyncNode's full-frame
    // completion timeline wait; RecordComputeCommands still selects image-derived values by imageIndex.
    VkCommandBuffer cmd = commandBuffers_.GetValue(currentFrameIndex);
    bool recorded;
    {
        VIXEN_FRAME_TRACE_SCOPE("record", GetInstanceName());
        recorded = RecordComputeCommands(ctx, cmd, imageIndex, currentFrameIndex, isConsumer);
    }
    if (!recorded) {
        return;  // fault already reported (R213); nothing recorded to submit this frame.
    }
    commandBuffers_.MarkReady(currentFrameIndex);

    // P5b: timeline primitives from FrameSyncNode (Optional — VK_NULL_HANDLE / 0 if not wired).
    VkSemaphore timelineSem = ctx.In(ComputeStageNodeConfig::TIMELINE_SEMAPHORE_IN);
    uint64_t frameBase = ctx.In(ComputeStageNodeConfig::TIMELINE_FRAME_BASE_IN);

    std::vector<VkCommandBufferSubmitInfo> commandInfos;
    commandInfos.reserve(tiles_.Commands().size());
    for (VkCommandBuffer tileCommand : tiles_.Commands()) {
        VkCommandBufferSubmitInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        info.commandBuffer = tileCommand;
        commandInfos.push_back(info);
    }

    std::vector<VkSemaphoreSubmitInfo> waits, signals;

    if (isConsumer) {
        if (handoffs.acquire != VK_NULL_HANDLE) {
            VkSemaphoreSubmitInfo acquireWait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            acquireWait.semaphore = handoffs.acquire;
            acquireWait.stageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            waits.push_back(acquireWait);
        }

        // Timeline WAITS: one per baked waitEdge. This is the genuine fan-in — the
        // consumer waits each producer's signalled completion value (NO binary handoff
        // between producers and consumer). A missing/incorrect wait → the consumer reads
        // ungenerated buffer data → visibly wrong output.
        if (timelineSem != VK_NULL_HANDLE) {
            const FrameSyncSchedule& sched = GetOwningGraph()->GetFrameSyncSchedule();
            if (const SubmitGroup* grp = FindGroupForNode(sched, this)) {
                for (uint32_t idx : grp->waitEdges) {
                    VkSemaphoreSubmitInfo twait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
                    twait.semaphore = timelineSem;
                    twait.value     = sched.edges[idx].timelineOffset + frameBase;
                    twait.stageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                    waits.push_back(twait);
                }
            }
        }

        // Binary signal (renderComplete, indexed by image) — Present waits on this.
        // Baked-Perf M6 Task 6.3 (audit pattern R7): scoped to COMPUTE_SHADER_BIT, matching
        // the acquire wait's and the consumer's own timeline wait stage masks above (this
        // node's only queue-side work is the compute dispatch), not ALL_COMMANDS_BIT.
        if (handoffs.present != VK_NULL_HANDLE) {
            VkSemaphoreSubmitInfo renderSig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            renderSig.semaphore = handoffs.present;
            renderSig.stageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            signals.push_back(renderSig);
        }
    } else {
        // Producer: timeline SIGNALS only. A group signals its OWN completion value once.
        // All of a producer's signalEdges carry the same timelineOffset (== producer
        // groupId, see FrameSyncScheduler.cpp), so distinct (offset+frameBase) values
        // dedupe to one — a value must be signalled at most once per submit, else
        // VUID-VkSubmitInfo2-semaphore-03882.
        if (timelineSem != VK_NULL_HANDLE) {
            const FrameSyncSchedule& sched = GetOwningGraph()->GetFrameSyncSchedule();
            if (const SubmitGroup* grp = FindGroupForNode(sched, this)) {
                std::set<uint64_t> distinctSignalValues;
                for (uint32_t idx : grp->signalEdges) {
                    distinctSignalValues.insert(sched.edges[idx].timelineOffset + frameBase);
                }
                for (uint64_t value : distinctSignalValues) {
                    VkSemaphoreSubmitInfo tsig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
                    tsig.semaphore = timelineSem;
                    tsig.value     = value;
                    tsig.stageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                    signals.push_back(tsig);
                }
            }
        }
    }

    // Producer submits with no fence; consumer owns the in-flight fence.
    VkFence submitFence = isConsumer ? inFlightFence : VK_NULL_HANDLE;

    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount   = static_cast<uint32_t>(waits.size());
    si.pWaitSemaphoreInfos      = waits.data();
    si.commandBufferInfoCount   = static_cast<uint32_t>(commandInfos.size());
    si.pCommandBufferInfos      = commandInfos.data();
    si.signalSemaphoreInfoCount = static_cast<uint32_t>(signals.size());
    si.pSignalSemaphoreInfos    = signals.data();

    // R715: the graph's single submission point (published on the lowered executor, issued by the
    // owner at once on the sequential one).
    auto record = SubmitRecord::FromSubmitInfo2(si, submitFence);
    tiles_.Describe(currentFrameIndex, record);
    // An opaque command (external recorder) has no tile costs: its own whole-pass interval is the
    // estimate, as before tiling.
    if (record.commandCostMeanNs.empty() && gpuPerfLogger_ && gpuPerfLogger_->GetLastDispatchMs() > 0.0f) {
        const uint64_t expectedNs = static_cast<uint64_t>(gpuPerfLogger_->GetLastDispatchMs() * 1'000'000.0f);
        record.commandCostMeanNs.push_back(expectedNs);
        record.commandCostUpperBoundsNs.push_back(expectedNs + expectedNs / 10 + 1);
    }
    if (const VkResult result = GetOwningGraph()->SubmitNodeWork(this, std::move(record));
        result != VK_SUCCESS) {
        NODE_LOG_ERROR("[ComputeStageNode::ExecuteImpl] vkQueueSubmit2 failed: " + std::to_string(result));
        GetOwningGraph()->ReportGpuFault("ComputeStageNode::ExecuteImpl vkQueueSubmit2", result);
        return;
    }

    ++submissionSerial_;

    // Only WSI consumers have a presentable binary semaphore. Offscreen producers still publish
    // the output slot, with a null handle, so downstream graph topology stays target-agnostic.
    const VkSemaphore renderCompleteSemaphore = handoffs.present;
    ctx.Out(ComputeStageNodeConfig::RENDER_COMPLETE_SEMAPHORE, renderCompleteSemaphore);
    ctx.Out(ComputeStageNodeConfig::VULKAN_DEVICE_OUT, GetDevice());
}

// ============================================================================
// RECORD
// ============================================================================

bool ComputeStageNode::RecordComputeCommands(Context& ctx, VkCommandBuffer cmd,
                                             uint32_t imageIndex, uint32_t frameIndex, bool isConsumer) {
    const auto& capacityConfig = GetOwningGraph()->GetCapacityTracker().GetConfig();
    const TiledDispatch::Capacity capacity{capacityConfig.gpuTimeBudgetNs, capacityConfig.gpuSubmissionBudgetNs};
    // Until a tile plan exists the plan is this one command (external recorder, disabled dispatch).
    tiles_.PlanOpaque(frameIndex, cmd, capacity);

    // R213: a per-frame record failure is reported as a GPU fault (what/where/why in the site string)
    // instead of thrown.
    const auto reportFault = [&](const std::string& site) {
        GetOwningGraph()->ReportGpuFault("ComputeStageNode::RecordComputeCommands " + site, VK_ERROR_UNKNOWN);
        return false;
    };

    // A standard stage resolves its dispatch and tile plan before the command buffer is begun:
    // growing the plan may reset this flight's command buffers.
    const bool standardDispatch = !externalRecorder_ &&
        GetParameterValue<bool>(ComputeStageNodeConfig::PARAM_DISPATCH_ENABLED, true);
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
    uint32_t dispatchX = 0, dispatchY = 0, dispatchZ = 1;
    Vixen::Vulkan::Resources::IRenderTarget* swapchainInfo = nullptr;
    Vixen::Vulkan::Resources::IRenderTarget* imageWriteTarget = nullptr;
    std::vector<Vixen::Vulkan::Resources::IRenderTarget*> imageWriteArrayTargets;
    CountedLaunch counted;
    if (standardDispatch) {
        pipeline = ctx.In(ComputeStageNodeConfig::COMPUTE_PIPELINE);
        layout = ctx.In(ComputeStageNodeConfig::PIPELINE_LAYOUT);
        std::vector<VkDescriptorSet> descriptorSets = ctx.In(ComputeStageNodeConfig::DESCRIPTOR_SETS);
        if (pipeline == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) {
            throw std::runtime_error("[ComputeStageNode::RecordComputeCommands] stage '" + GetInstanceName() +
                                     "' has no compute pipeline/layout wired and no external command recorder; "
                                     "wire it through SynthesizeComputeStage or call SetExternalCommandRecorder");
        }

        // Descriptor SET OBJECTS are frame-indexed by DescriptorSetNode (set ring at flight depth,
        // set[frameIndex]) whenever its CURRENT_FRAME_INDEX is wired, else set[imageIndex]. Bind the
        // SAME index it was written into: frameIndex when THIS node's CURRENT_FRAME_INDEX is wired
        // (main graph: both wired together), else imageIndex (demo graphs: neither wired). The producer/
        // consumer pair is always wired as a set, so the two choices agree.
        const uint32_t currentFrameIndex = ctx.In(ComputeStageNodeConfig::CURRENT_FRAME_INDEX);
        const bool frameIndexWired =
            NodeInstance::GetInput(ComputeStageNodeConfig::CURRENT_FRAME_INDEX_Slot::index, 0) != nullptr;
        const uint32_t setIndex = frameIndexWired ? currentFrameIndex : imageIndex;
        if (descriptorSets.empty() || setIndex >= descriptorSets.size()) {
            return reportFault("invalid descriptor sets for set index " + std::to_string(setIndex) +
                               " (have " + std::to_string(descriptorSets.size()) +
                               "; check the DESCRIPTOR_SETS input is wired and sized to the frame ring)");
        }
        // Frame-indexed SET OBJECT; the swapchain image VALUES this pass transitions/writes stay
        // imageIndex-selected.
        descriptorSet = descriptorSets[setIndex];

        // Dispatch dims: explicit params, falling back to the swapchain extent (consumer),
        // then to the IMAGE_WRITE target's extent (Sampled Lighting Inc3 M1: an image-producer
        // middle pass with no SWAPCHAIN_INFO, e.g. DirectLightingNode) — re-derived live every
        // Execute (not cached from graph-build time) so a VIXEN_RENDER_SCALE-driven resize of
        // the render target is picked up the same frame, mirroring ComputeDispatchNode's own
        // dispatchTarget->GetExtent() pattern for the identical reason.
        dispatchX = GetParameterValue<uint32_t>(ComputeStageNodeConfig::PARAM_DISPATCH_X, 0u);
        dispatchY = GetParameterValue<uint32_t>(ComputeStageNodeConfig::PARAM_DISPATCH_Y, 0u);
        dispatchZ = GetParameterValue<uint32_t>(ComputeStageNodeConfig::PARAM_DISPATCH_Z, 1u);
        if (dispatchGroups_) {
            const auto groups = dispatchGroups_();
            dispatchX = groups.width;
            dispatchY = groups.height;
        }

        swapchainInfo = ctx.In(ComputeStageNodeConfig::SWAPCHAIN_INFO);
        // Non-swapchain intermediate image this stage writes (e.g. a shading pass's own
        // render target). Fetched once, used both for dispatch-dim fallback (below) and the
        // entry barrier (further below).
        imageWriteTarget = ctx.In(ComputeStageNodeConfig::IMAGE_WRITE);
        // Sampled Lighting Inc4 M1: N simultaneous image-write targets (e.g. DDGI's
        // irradiance + Chebyshev-visibility atlases), additive alongside imageWriteTarget
        // above — a pass may use either, both, or neither depending on its own output shape.
        imageWriteArrayTargets = ctx.In(ComputeStageNodeConfig::IMAGE_WRITE_ARRAY);
        if ((dispatchX == 0 || dispatchY == 0) && swapchainInfo) {
            VkExtent2D extent = swapchainInfo->GetExtent();
            dispatchX = (extent.width + 7) / 8;
            dispatchY = (extent.height + 7) / 8;
        } else if ((dispatchX == 0 || dispatchY == 0) && imageWriteTarget) {
            VkExtent2D extent = imageWriteTarget->GetExtent();
            dispatchX = (extent.width + 7) / 8;
            dispatchY = (extent.height + 7) / 8;
        } else if ((dispatchX == 0 || dispatchY == 0) && !imageWriteArrayTargets.empty() && imageWriteArrayTargets[0]) {
            VkExtent2D extent = imageWriteArrayTargets[0]->GetExtent();
            dispatchX = (extent.width + 7) / 8;
            dispatchY = (extent.height + 7) / 8;
        }
        if (dispatchX == 0 || dispatchY == 0 || dispatchZ == 0) {
            return reportFault("dispatch dims unresolved (set dispatchX/Y/Z or connect SWAPCHAIN_INFO/IMAGE_WRITE)");
        }

        counted.parts = GetParameterValue<uint32_t>(ComputeStageNodeConfig::PARAM_WORK_PARTS, 0u);
        if (counted.parts > 0) {
            counted.partPushOffset = GetParameterValue<uint32_t>(ComputeStageNodeConfig::PARAM_WORK_PART_OFFSET, 0u);
            counted.waits = GetParameterValue<uint32_t>(ComputeStageNodeConfig::PARAM_WORK_WAITS, 0u);
            counted.counts = ctx.In(ComputeStageNodeConfig::WORK_COUNTS);
            if (counted.counts == VK_NULL_HANDLE) return reportFault("counted launch has no WORK_COUNTS buffer");
        }

        // R861: tile count and submission budget come from this pass's measured cost. A counted
        // launch is planned on the full grid but measured on what it ran, so a pass that suddenly
        // counts far more work is seen one frame later, as for any pass whose cost depends on content.
        std::string tileFailure;
        if (!tiles_.Plan(frameIndex, cmd, {dispatchX, dispatchY, dispatchZ}, capacity, tileFailure)) {
            tiles_.PlanOpaque(frameIndex, cmd, capacity);
            return reportFault(tileFailure);
        }
    }

    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VIXEN_FRAME_COUNT(CommandRecordings, 1);
    if (const VkResult beginResult = vkBeginCommandBuffer(cmd, &beginInfo); beginResult != VK_SUCCESS) {
        GetOwningGraph()->ReportGpuFault("ComputeStageNode::RecordComputeCommands vkBeginCommandBuffer",
                                         beginResult);
        return false;
    }

    const auto endRecording = [&](const char* site) {
        const VkResult endResult = vkEndCommandBuffer(cmd);
        if (endResult != VK_SUCCESS) {
            GetOwningGraph()->ReportGpuFault(std::string("ComputeStageNode::RecordComputeCommands ") + site,
                                             endResult);
            return false;
        }
        return true;
    };

    // Begin GPU timing frame (reset this slot's queries) — mirrors ComputeDispatchNode.
    // Baked-Perf M4 Task 4.3: this reset MUST run every frame regardless of
    // PARAM_DISPATCH_ENABLED below -- GPUQueryManager::AllAllocatedSlotsReset gates
    // vkGetQueryPoolResults on EVERY allocated slot having been reset at least once
    // per frame-in-flight (shared query pool, VUID-vkGetQueryPoolResults-None-09401);
    // an allocated slot that skips its reset here would permanently stall result
    // collection for every OTHER pass sharing the same GPUQueryManager, not just this
    // one (found live: an earlier version of this guard short-circuited the whole
    // ExecuteImpl before BeginFrame ever ran, zeroing whole_frame_gpu_span_ms/
    // spatial_reuse_ms/probe_update_ms too, not just this node's own column).
    if (gpuPerfLogger_) {
        gpuPerfLogger_->BeginFrame(cmd, frameIndex);
    }

    if (externalRecorder_) {
        std::string failure;
        auto* outputTarget = ctx.In(ComputeStageNodeConfig::IMAGE_WRITE);
        if (!outputTarget) {
            failure = "external recorder has no output image";
        } else {
            const uint32_t outputIndex = outputTarget->GetCurrentIndex();
            const VkImageLayout previousLayout = DecideRenderTargetPriorLayoutAndUpdate(
                *outputTarget, outputIndex, VK_IMAGE_LAYOUT_GENERAL);
            SwapchainBarriers::TransitionImageToGeneralBarrier2(
                GetDevice(), cmd, outputTarget->GetImage(outputIndex), previousLayout);
            if (gpuPerfLogger_) {
                gpuPerfLogger_->RecordDispatchStart(cmd, frameIndex);
            }
            failure = externalRecorder_(ctx, cmd, imageIndex, frameIndex);
            if (gpuPerfLogger_) {
                gpuPerfLogger_->RecordDispatchEnd(cmd, frameIndex,
                    outputTarget->GetExtent().width, outputTarget->GetExtent().height);
            }
            if (postDispatchRecorderForTest_) postDispatchRecorderForTest_(cmd);
        }
        const VkResult endResult = vkEndCommandBuffer(cmd);
        if (endResult != VK_SUCCESS) {
            GetOwningGraph()->ReportGpuFault(
                "ComputeStageNode::RecordComputeCommands external recorder vkEndCommandBuffer", endResult);
        } else if (!failure.empty()) {
            GetOwningGraph()->ReportGpuFault(
                "ComputeStageNode::RecordComputeCommands external recorder: " + failure, VK_ERROR_UNKNOWN);
        }
        return true;  // unchanged: the external-recorder path still submits after reporting its fault.
    }

    // Baked-Perf M4 Task 4.3 (audit C8 + inventory #1/#2): generic no-op dispatch
    // guard (see PARAM_DISPATCH_ENABLED's own doc comment) -- skips the descriptor
    // bind, push constants, image-layout barriers, and the vkCmdDispatch itself
    // (the actual GPU work + the CPU-side setup for it), but the command buffer is
    // still begun/ended/submitted and the query timestamps below are still written
    // (as a genuine, near-zero-duration pair around nothing) so this pass's own GPU-
    // timing column reads a real ~0ms rather than a stale/never-collected value, and
    // the shared query pool's per-frame reset invariant above stays satisfied.
    if (!standardDispatch) {
        if (gpuPerfLogger_) {
            gpuPerfLogger_->RecordDispatchStart(cmd, frameIndex);
            gpuPerfLogger_->RecordDispatchEnd(cmd, frameIndex, 0, 0);
        }
        return endRecording("dispatch-disabled vkEndCommandBuffer");
    }

    tiles_.OpenFirst(cmd);

    // Consumer: acquire-side transition of the swapchain image into GENERAL for the
    // storage write (WSI lifecycle — node-managed in Tier-1).
    if (isConsumer && swapchainInfo) {
        const VkImageLayout prior = DecideRenderTargetPriorLayoutAndUpdate(*swapchainInfo, imageIndex, VK_IMAGE_LAYOUT_GENERAL);
        SwapchainBarriers::TransitionImageToGeneralBarrier2(GetDevice(), cmd, swapchainInfo->GetImage(imageIndex), prior);
    }

    // Image-write (Sampled Lighting Inc3 M1): transitions imageWriteTarget's CURRENT
    // image (GetCurrentImage(), NOT GetImage(imageIndex) — an offscreen IRenderTarget
    // tracks its own currentIndex independent of the swapchain's imageIndex; see
    // IRenderTarget.h / RenderTargetData, and ComputeDispatchNode's own render-target
    // blit path uses the identical accessor for the identical reason) to GENERAL for the
    // storage write. No WSI involvement, no PRESENT_SRC — this role is independent of
    // isConsumer/PARAM_IS_CONSUMER entirely; a pass can be an IMAGE_WRITE producer
    // whether or not it is also the SWAPCHAIN_INFO consumer.
    if (imageWriteTarget) {
        VkImageLayout priorLayout = DecideRenderTargetPriorLayoutAndUpdate(
            *imageWriteTarget, imageWriteTarget->GetCurrentIndex(), VK_IMAGE_LAYOUT_GENERAL);
        SwapchainBarriers::TransitionImageToGeneralBarrier2(GetDevice(), cmd,
            imageWriteTarget->GetCurrentImage(), priorLayout);
    }

    // Sampled Lighting Inc4 M1: IMAGE_WRITE_ARRAY — identical per-target barrier logic to
    // the single-slot case above, looped. Each physical buffer owns its own history,
    // including when another recording node previously wrote the same target.
    for (Vixen::Vulkan::Resources::IRenderTarget* target : imageWriteArrayTargets) {
        if (!target) continue;
        VkImageLayout priorLayout = DecideRenderTargetPriorLayoutAndUpdate(
            *target, target->GetCurrentIndex(), VK_IMAGE_LAYOUT_GENERAL);
        SwapchainBarriers::TransitionImageToGeneralBarrier2(GetDevice(), cmd,
            target->GetCurrentImage(), priorLayout);
    }

    // Sampled Lighting Inc4 M5: IMAGE_READ_ARRAY needs no RecordComputeCommands handling —
    // the hazard is baked from the graph's slot connections (ResourceAccessTracker::AddNode
    // walks the compiled bundle, not this function), and a producer's IMAGE_WRITE_ARRAY
    // leaves its images in GENERAL with no exit transition, so a storage-image descriptor
    // read of the same image needs no further layout transition either. See the slot's own
    // doc comment on ComputeStageNodeConfig::IMAGE_READ_ARRAY.

    BindComputePipeline(cmd, pipeline, layout, descriptorSet);
    SetPushConstants(ctx, cmd, layout);

    if (gpuPerfLogger_) {
        gpuPerfLogger_->RecordDispatchStart(cmd, frameIndex);
    }
    // Every tile is the same pipeline, sets and push constants launched from its own base
    // workgroup; `cmd` leaves as the last tile's command buffer.
    std::string tileFailure;
    TiledDispatch::Launch launch;
    if (counted.parts > 0) {
        RecordLaunchCounts(cmd, layout, counted);
        launch = [&](VkCommandBuffer tile, TiledDispatch::Extent base, TiledDispatch::Extent size) {
            const CountedLaunchTile piece{base.x, base.y, size.x, size.y, size.z};
            RecordLaunchParts(tile, layout, counted, tiles_.Whole() ? nullptr : &piece);
        };
    }
    if (!tiles_.Dispatch(cmd, [&](VkCommandBuffer tile) {
            BindComputePipeline(tile, pipeline, layout, descriptorSet);
            SetPushConstants(ctx, tile, layout);
        }, tileFailure, launch)) {
        return reportFault(tileFailure);
    }
    if (continuationRecorder_) {
        // Split dispatch can return a fresh command buffer for the exit barriers.
        BindComputePipeline(cmd, pipeline, layout, descriptorSet);
        SetPushConstants(ctx, cmd, layout);
        continuationRecorder_(cmd);
    }
    if (gpuPerfLogger_) {
        gpuPerfLogger_->RecordDispatchEnd(cmd, frameIndex, dispatchX * 8, dispatchY * 8);
    }
    if (postDispatchRecorderForTest_) postDispatchRecorderForTest_(cmd);

    // Consumer is the last writer of the swapchain image → hand it to Present.
    if (isConsumer && swapchainInfo && swapchainInfo->UsesWsiSynchronization()) {
        SwapchainBarriers::TransitionImageToPresentBarrier2(GetDevice(), cmd, swapchainInfo->GetImage(imageIndex));
        swapchainInfo->SetImageLayout(imageIndex, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }

    // IMAGE_WRITE deliberately does NOT transition on exit — it stays GENERAL (the
    // compute storage-write's own end state, already recorded in the target buffer by
    // DecideRenderTargetPriorLayoutAndUpdate's own update above). The next consumer
    // (another IMAGE_WRITE producer re-entering this same handle, or a
    // presentation-only blit node reading it via TRANSFER_SRC) owns whatever comes
    // next — this pass's job ends at GENERAL.

    tiles_.CloseLast(cmd);
    return endRecording("vkEndCommandBuffer");
}

// ============================================================================
// HELPERS
// ============================================================================

void ComputeStageNode::BindComputePipeline(VkCommandBuffer cmd, VkPipeline pipeline,
                                           VkPipelineLayout layout, VkDescriptorSet descriptorSet) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &descriptorSet, 0, nullptr);
}

void ComputeStageNode::SetPushConstants(Context& ctx, VkCommandBuffer cmd, VkPipelineLayout layout) {
    // Preferred: gathered push-constant bytes (from a PushConstantGathererNode).
    std::vector<uint8_t> data = ctx.In(ComputeStageNodeConfig::PUSH_CONSTANT_DATA);
    std::vector<VkPushConstantRange> ranges = ctx.In(ComputeStageNodeConfig::PUSH_CONSTANT_RANGES);
    if (!data.empty() && !ranges.empty()) {
        for (const auto& range : ranges) {
            if (range.offset + range.size <= data.size()) {
                vkCmdPushConstants(cmd, layout, range.stageFlags, range.offset, range.size,
                                   data.data() + range.offset);
            }
        }
        return;
    }

    // Fallback: a host-provided {width,height} blob pushed through the shader's reflected
    // push-constant range (no PushConstantGathererNode needed for a simple extent PC).
    uint32_t pcWidth  = GetParameterValue<uint32_t>(ComputeStageNodeConfig::PARAM_PC_WIDTH, 0u);
    uint32_t pcHeight = GetParameterValue<uint32_t>(ComputeStageNodeConfig::PARAM_PC_HEIGHT, 0u);
    if (pcWidth == 0u && pcHeight == 0u) return;

    auto shaderBundle = ctx.In(ComputeStageNodeConfig::SHADER_DATA_BUNDLE);
    if (shaderBundle && shaderBundle->reflectionData &&
        !shaderBundle->reflectionData->pushConstants.empty()) {
        const auto& pc = shaderBundle->reflectionData->pushConstants[0];
        const uint32_t blob[2] = { pcWidth, pcHeight };
        const uint32_t pushSize = (pc.size < sizeof(blob)) ? pc.size : static_cast<uint32_t>(sizeof(blob));
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, pc.offset, pushSize, blob);
    }
}


// ============================================================================
// CLEANUP
// ============================================================================

void ComputeStageNode::TypedCleanupImpl(TypedCleanupContext& /*ctx*/) {
    if (externalCleanup_) {
        externalCleanup_();
    }
    if (GetDevice() && GetDevice()->device != VK_NULL_HANDLE) {
        tiles_.Release(gpuPerfLogger_.get());

        if (!commandBuffers_.empty() && commandPool_ != VK_NULL_HANDLE) {
            std::vector<VkCommandBuffer> rawHandles;
            rawHandles.reserve(commandBuffers_.size());
            for (size_t i = 0; i < commandBuffers_.size(); ++i) {
                rawHandles.push_back(commandBuffers_.GetValue(i));
            }
            vkFreeCommandBuffers(GetDevice()->device, commandPool_,
                                 static_cast<uint32_t>(rawHandles.size()), rawHandles.data());
            commandBuffers_.clear();
        }
        commandPool_ = VK_NULL_HANDLE;
    }
    // The logger holds the old device's GPUQueryManager; a recovered device needs a fresh slot.
    if (gpuPerfLogger_) {
        if (auto* nodeLogger = GetLogger()) nodeLogger->RemoveChild(gpuPerfLogger_.get());
        gpuPerfLogger_.reset();
    }
    NODE_LOG_INFO("[ComputeStageNode::CleanupImpl] Cleanup complete");
}

} // namespace Vixen::RenderGraph

// Self-registration: registrar kept in this TU; RenderGraphNodes is whole-archived so it is not stripped.
VIXEN_REGISTER_NODE(Vixen::RenderGraph::ComputeStageNodeType);
