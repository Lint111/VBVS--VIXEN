#pragma once

#include "Core/RenderGraph.h"
#include "Nodes/AccumulationHistoryNode.h"
#include "Nodes/RenderTargetNode.h"
#include "Data/Nodes/DeviceNodeConfig.h"
#include "Data/Nodes/CommandPoolNodeConfig.h"

namespace Vixen::RenderGraph {

CONSTEXPR_NODE_CONFIG(ReconstructionDepthPorts, 0, 6, SlotArrayMode::Single) {
    OUTPUT_SLOT(VIEW_DEPTH, Vixen::Vulkan::Resources::IRenderTarget*, 0,
                SlotNullability::Required, SlotMutability::WriteOnly);
    OUTPUT_SLOT(NORMALIZED_DEPTH, Vixen::Vulkan::Resources::IRenderTarget*, 1,
                SlotNullability::Required, SlotMutability::WriteOnly);
    OUTPUT_SLOT(VIEW_DEPTH_VIEW, VkImageView, 2,
                SlotNullability::Required, SlotMutability::WriteOnly);
    OUTPUT_SLOT(NORMALIZED_DEPTH_VIEW, VkImageView, 3,
                SlotNullability::Required, SlotMutability::WriteOnly);
    OUTPUT_SLOT(VIEW_DEPTH_PREVIOUS, Vixen::Vulkan::Resources::IRenderTarget*, 4,
                SlotNullability::Required, SlotMutability::WriteOnly);
    OUTPUT_SLOT(VIEW_DEPTH_PREVIOUS_VIEW, VkImageView, 5,
                SlotNullability::Required, SlotMutability::WriteOnly);
    ReconstructionDepthPorts() {
        HandleDescriptor target{"IRenderTarget*"};
        HandleDescriptor view{"VkImageView"};
        INIT_OUTPUT_DESC(VIEW_DEPTH, "view_depth", ResourceLifetime::Persistent, target);
        INIT_OUTPUT_DESC(NORMALIZED_DEPTH, "normalized_depth", ResourceLifetime::Persistent, target);
        INIT_OUTPUT_DESC(VIEW_DEPTH_VIEW, "view_depth_view", ResourceLifetime::Persistent, view);
        INIT_OUTPUT_DESC(NORMALIZED_DEPTH_VIEW, "normalized_depth_view", ResourceLifetime::Persistent, view);
        INIT_OUTPUT_DESC(VIEW_DEPTH_PREVIOUS, "view_depth_previous", ResourceLifetime::Persistent, target);
        INIT_OUTPUT_DESC(VIEW_DEPTH_PREVIOUS_VIEW, "view_depth_previous_view", ResourceLifetime::Persistent, view);
    }
};

struct ReconstructionDepthParams {
    ConnectionBatch* batch = nullptr;
    NodeHandle device;
    NodeHandle commandPool;
    NodeHandle sourceTarget;
    NodeHandle marchWrites;
    uint32_t firstWriteSlot;
};

// The primary pass writes these guides alongside motion. Keep both slots
// of the view history for consumers of the preceding frame.
class ReconstructionDepthModule final : public SubGraphType<ReconstructionDepthModule> {
public:
    using PortConfig = ReconstructionDepthPorts;
    using Params = ReconstructionDepthParams;

    void Build(GraphScope& scope, const Params& params) {
        auto& batch = *params.batch;
        const auto view = scope.AddNode<AccumulationHistoryNodeType>("view_depth_history");
        const auto normalized = scope.AddNode<RenderTargetNodeType>("normalized_depth");
        scope.GetInstance<AccumulationHistoryNode>(view)->SetParameter(
            AccumulationHistoryNodeConfig::PARAM_FORMAT, static_cast<uint32_t>(VK_FORMAT_R32_SFLOAT));
        batch.Connect(params.device, DeviceNodeConfig::VULKAN_DEVICE_OUT,
                      view, AccumulationHistoryNodeConfig::VULKAN_DEVICE_IN)
             .Connect(params.commandPool, CommandPoolNodeConfig::COMMAND_POOL,
                      view, AccumulationHistoryNodeConfig::COMMAND_POOL)
             .Connect(params.sourceTarget, RenderTargetNodeConfig::WIDTH_OUT,
                      view, AccumulationHistoryNodeConfig::WIDTH)
             .Connect(params.sourceTarget, RenderTargetNodeConfig::HEIGHT_OUT,
                      view, AccumulationHistoryNodeConfig::HEIGHT);
        scope.GetInstance<RenderTargetNode>(normalized)->SetParameter(
            RenderTargetNodeConfig::PARAM_FORMAT, static_cast<uint32_t>(VK_FORMAT_R32_SFLOAT));
        batch.Connect(params.device, DeviceNodeConfig::VULKAN_DEVICE_OUT,
                      normalized, RenderTargetNodeConfig::VULKAN_DEVICE_IN)
             .Connect(params.sourceTarget, RenderTargetNodeConfig::RENDER_TARGET,
                      normalized, RenderTargetNodeConfig::EXTENT_SOURCE);
        batch.Connect(view, AccumulationHistoryNodeConfig::CURRENT_HISTORY_TARGET,
                      params.marchWrites, params.firstWriteSlot,
                      SlotRoleModifier(SlotRole::Dependency | SlotRole::Execute))
             .Connect(normalized, RenderTargetNodeConfig::RENDER_TARGET,
                      params.marchWrites, params.firstWriteSlot + 1,
                      SlotRoleModifier(SlotRole::Dependency | SlotRole::Execute));
        scope.BindOutput(ReconstructionDepthPorts::VIEW_DEPTH, view,
                         AccumulationHistoryNodeConfig::CURRENT_HISTORY_TARGET);
        scope.BindOutput(ReconstructionDepthPorts::NORMALIZED_DEPTH, normalized, RenderTargetNodeConfig::RENDER_TARGET);
        scope.BindOutput(ReconstructionDepthPorts::VIEW_DEPTH_VIEW, view,
                         AccumulationHistoryNodeConfig::CURRENT_HISTORY_IMAGE_VIEW);
        scope.BindOutput(ReconstructionDepthPorts::NORMALIZED_DEPTH_VIEW, normalized, RenderTargetNodeConfig::CURRENT_VIEW);
        scope.BindOutput(ReconstructionDepthPorts::VIEW_DEPTH_PREVIOUS, view,
                         AccumulationHistoryNodeConfig::HISTORY_TARGET);
        scope.BindOutput(ReconstructionDepthPorts::VIEW_DEPTH_PREVIOUS_VIEW, view,
                         AccumulationHistoryNodeConfig::HISTORY_IMAGE_VIEW);
    }
};

} // namespace Vixen::RenderGraph
