// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
// auto-sync FrameGraph P5b M2: generic single-compute-pass submit node.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "Core/TypedNodeInstance.h"
#include "Core/NodeType.h"
#include "Core/NodeLogging.h"
#include "State/StatefulContainer.h"
#include "Core/GPUPerformanceLogger.h"
#include "Core/TiledDispatch.h"
#include "Data/Nodes/ComputeStageNodeConfig.h"
#include "Core/FrameSyncSchedule.h"
#include "Nodes/Common/SwapchainBarriers.h"

namespace Vixen::RenderGraph {

/**
 * @brief Node type for the generic compute-stage submit node.
 */
class ComputeStageNode;

class ComputeStageNodeType : public TypedNodeType<ComputeStageNodeConfig, ComputeStageNode> {
public:
    ComputeStageNodeType(const std::string& typeName = "ComputeStage")
        : TypedNodeType<ComputeStageNodeConfig, ComputeStageNode>(typeName) {}
    ~ComputeStageNodeType() override = default;

};

/**
 * @brief Generic single-compute-pass submit node (auto-sync P5b M2).
 *
 * Runs one compute dispatch into a per-image command buffer and submits it via
 * vkQueueSubmit2, consuming the baked graph timeline edges with the M1 pattern
 * (deduped signals via std::set; per-edge waits). Configurable producer vs
 * consumer role via PARAM_IS_CONSUMER. See ComputeStageNodeConfig.h for the full
 * role contract. Uses the base NodeInstance device member (SetDevice/GetDevice).
 */
class ComputeStageNode : public TypedNode<ComputeStageNodeConfig> {
public:
    using Base = TypedNode<ComputeStageNodeConfig>;
    // Returns an empty string on success, otherwise the failure text (R213: no per-frame throws).
    using ExternalRecorder = std::function<std::string(Context&, VkCommandBuffer,
                                                       uint32_t imageIndex, uint32_t frameIndex)>;

    ComputeStageNode(const std::string& instanceName, NodeType* nodeType);
    uint64_t GetSubmissionSerial() const { return submissionSerial_; }

    ~ComputeStageNode() override = default;

protected:
    void TypedSetupImpl(TypedSetupContext& ctx) override;
    void TypedCompileImpl(TypedCompileContext& ctx) override;
    void TypedExecuteImpl(TypedExecuteContext& ctx) override;
    void TypedCleanupImpl(TypedCleanupContext& ctx) override;

private:
    /// Returns false when recording failed and the fault was reported (R213); the caller skips the submit.
    bool RecordComputeCommands(Context& ctx, VkCommandBuffer cmdBuffer,
                               uint32_t imageIndex, uint32_t frameIndex, bool isConsumer);
    void BindComputePipeline(VkCommandBuffer cmdBuffer, VkPipeline pipeline,
                             VkPipelineLayout layout, VkDescriptorSet descriptorSet);
    void SetPushConstants(Context& ctx, VkCommandBuffer cmdBuffer, VkPipelineLayout layout);

    uint64_t submissionSerial_ = 0;
    VkCommandPool commandPool_ = VK_NULL_HANDLE;

    // Per-swapchain-image command buffers with dirty-state tracking.
    StatefulContainer<VkCommandBuffer> commandBuffers_;

    // R861: every stage is dispatched in tiles sized from its own measured cost, by the same
    // rule as the primary pass (TiledDispatch). An external recorder stays one opaque command.
    TiledDispatch tiles_;

    // Previous-frame inputs for dirty detection.
    VkPipeline lastPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout lastPipelineLayout_ = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> lastDescriptorSets_;

    // Task 0.1 (Baked-Content Perf Audit, top action #9): per-pass GPU timing, same
    // centralized-GPUQueryManager pattern ComputeDispatchNode/UIRenderNode already use — lets
    // direct_lighting/spatial_reuse/probe_update each get their own PerfCsvWriter column
    // instead of only the ESVO march pass being GPU-timed.
    std::shared_ptr<GPUPerformanceLogger> gpuPerfLogger_;

public:
    /// Get GPU performance logger for external metrics extraction (e.g. PerfCsvWriter).
    /// @return Pointer to GPUPerformanceLogger, or nullptr if not initialized.
    [[nodiscard]] GPUPerformanceLogger* GetGPUPerformanceLogger() const { return gpuPerfLogger_.get(); }
    // External SDKs such as FSR3 record several compute passes into this node's
    // command buffer while RenderGraph continues to own ordering, submission and timing.
    void SetExternalCommandRecorder(ExternalRecorder recorder,
                                    std::function<void(VulkanDevice*)> initialize = {},
                                    std::function<void()> cleanup = {}) {
        externalRecorder_ = std::move(recorder);
        externalInitialize_ = std::move(initialize);
        externalCleanup_ = std::move(cleanup);
        if (gpuPerfLogger_) gpuPerfLogger_->SetSpansSeveralSubmissions(!externalRecorder_);
    }
    // Capture diagnostics may snapshot a pass's output before a later pipelined
    // writer replaces it. Install before the first command-buffer recording.
    double MeanGroupNs() const { return tiles_.Cost().MeanUnitNs(); }
    void SetDispatchGroups(std::function<VkExtent2D()> groups) {
        dispatchGroups_ = std::move(groups);
    }
    void SetContinuationRecorder(std::function<void(VkCommandBuffer)> recorder) {
        continuationRecorder_ = std::move(recorder);
    }
    void SetPostDispatchRecorderForTest(std::function<void(VkCommandBuffer)> recorder) {
        postDispatchRecorderForTest_ = std::move(recorder);
    }
private:
    std::function<void(VkCommandBuffer)> continuationRecorder_;
    std::function<VkExtent2D()> dispatchGroups_;
    std::function<void(VkCommandBuffer)> postDispatchRecorderForTest_;
    ExternalRecorder externalRecorder_;
    std::function<void(VulkanDevice*)> externalInitialize_;
    std::function<void()> externalCleanup_;
};

} // namespace Vixen::RenderGraph
