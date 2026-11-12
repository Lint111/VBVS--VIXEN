// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
// Sampled Lighting Inc3 M3: ReSTIR reservoir-sampling compute budget as drift-guarded data.

#include "Nodes/ReservoirConfigNode.h"
#include "Core/NodeRegistration.h"
#include "Settings/RenderSettings.h"
#include "Core/RenderGraph.h"
#include "Core/NodeLogging.h"
#include "Data/Nodes/FrameSyncNodeConfig.h"
#include "Generated/ReservoirConfig.g.h"
#include "VulkanDevice.h"
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace Vixen::RenderGraph {

using namespace Vixen::Vulkan::Resources;

// Ring size = frames-in-flight (the value CURRENT_FRAME_INDEX cycles through).
const uint32_t ReservoirConfigNode::kRingSize = FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;

// Baked-Perf M4 Task 4.3: single-source-of-truth accessor -- SAME two env vars +
// precedence (explicit shading_sampling_settings.enabled wins over the implicit
// VIXEN_RESTIR_GATE_DEMO default) MakeDefaultReservoirConfig's own reservoirEnabled
// resolution below uses, factored out so BuildRenderGraph.cpp's CPU-side
// dispatch-skip guard reads the identical value instead of re-implementing the
// env-var read (mirrors ProbeGridConfigNode's ResolveDdgiAmortizationFactor/
// ResolveProbeGridEnabled precedent exactly).
bool ResolveReservoirEnabled() {
    const auto& sampling = ActiveRenderSettings().shading_sampling_settings;
    // The restir gate demo scene (an environment diagnostic) implies reservoir on unless the record
    // sets the switch itself: an explicit setting wins.
    static const bool kGateDemo = std::getenv("VIXEN_RESTIR_GATE_DEMO") != nullptr;
    if (kGateDemo && !RenderSettingAssigned("shading_sampling_settings", "enabled")) return true;
    return sampling.enabled != 0u;
}

namespace {

// Default content: reservoirEnabled=0 (M3 ships scaffolding only — no
// reservoir/ReSTIR shading logic reads this yet, that's M4+). candidateCount/
// spatialRadius/spatialCount/temporalCap are pre-set to sane M4/M5 defaults
// so the struct is ready to flip on with no further authoring once the
// reservoir passes land. biasedModeEnabled stays 0 (unbiased-only this
// program, per the plan's Self-Review — the biased 35-65x mode is explicitly
// deferred). lightTreeCutThreshold mirrors LightTree.h's own
// LightTreeCutParams::powerThreshold default.
Vixen::Gpu::ReservoirConfig MakeDefaultReservoirConfig() {
    Vixen::Gpu::ReservoirConfig cfg{};
    const auto& sampling = ActiveRenderSettings().shading_sampling_settings;
    cfg.reservoirEnabled      = ResolveReservoirEnabled() ? 1u : 0u;
    cfg.candidateCount        = sampling.candidate_count;
    cfg.spatialRadius         = sampling.spatial_radius;
    cfg.spatialCount          = sampling.spatial_count;   // 0 collapses the spatial-reuse neighbour loop
    cfg.temporalCap           = sampling.temporal_cap;
    cfg.biasedModeEnabled     = sampling.biased_mode;
    cfg.lightTreeCutThreshold = sampling.light_tree_cut_threshold;
    cfg.frameParity           = 0u;      // overwritten every Execute by the caller (see below)
    return cfg;
}

}  // namespace

// ====== ReservoirConfigNodeType ======

std::unique_ptr<NodeInstance> ReservoirConfigNodeType::CreateInstance(const std::string& n) const {
    return std::make_unique<ReservoirConfigNode>(n, const_cast<ReservoirConfigNodeType*>(this));
}

// ====== ReservoirConfigNode ======

ReservoirConfigNode::ReservoirConfigNode(const std::string& n, NodeType* t)
    : TypedNode<ReservoirConfigNodeConfig>(n, t)
{
}

void ReservoirConfigNode::TypedSetupImpl(TypedSetupContext& ctx) {
    NODE_LOG_DEBUG("[ReservoirConfigNode] Setup (graph-scope initialization)");
}

void ReservoirConfigNode::TypedCompileImpl(TypedCompileContext& ctx) {
    NODE_LOG_INFO("[ReservoirConfigNode] Compile START");

    SetDevice(ctx.In(ReservoirConfigNodeConfig::VULKAN_DEVICE_IN));
    if (!GetDevice()) {
        throw std::runtime_error("[ReservoirConfigNode] VULKAN_DEVICE_IN is null");
    }

    static constexpr VkDeviceSize kBufferSize = sizeof(Vixen::Gpu::ReservoirConfig);

    // FR-7-style: the ring buffers are persistent across recompile — only create once.
    if (!perFrame_.IsInitialized()) {
        perFrame_.Initialize(GetDevice(), kRingSize);
        for (uint32_t i = 0; i < kRingSize; ++i) {
            perFrame_.CreateStorageBuffer(i, kBufferSize);
        }
        NODE_LOG_INFO("[ReservoirConfigNode] Allocated ring of " +
                      std::to_string(kRingSize) + " storage buffers (" +
                      std::to_string(static_cast<uint64_t>(kBufferSize)) + " bytes each)");
    } else {
        NODE_LOG_INFO("[ReservoirConfigNode] Reusing persistent ring buffers across recompile");
    }

    // Publish an initial buffer (frame 0) so any compile-time descriptor wiring
    // has a valid handle before the first Execute.
    ctx.Out(ReservoirConfigNodeConfig::RESERVOIR_CONFIG_BUFFER, perFrame_.GetUniformBuffer(0));

    NODE_LOG_INFO("[ReservoirConfigNode] Outputs published");
}

void ReservoirConfigNode::TypedExecuteImpl(TypedExecuteContext& ctx) {
    // Per-frame ring index from FrameSyncNode (clamp via modulo for safety).
    uint32_t frameIndex = ctx.In(ReservoirConfigNodeConfig::CURRENT_FRAME_INDEX) % kRingSize;

    // Static default content (no UI/authoring this milestone). Re-uploaded every
    // frame anyway: 32 B is negligible and this keeps the node ready for a future
    // SetReservoirConfig() with no rewiring.
    Vixen::Gpu::ReservoirConfig cfg = MakeDefaultReservoirConfig();

    // Sampled Lighting Inc3 M4: frameParity is THIS node's own monotonic per-Execute
    // counter -- deliberately NOT pc.accumFrameCount (which RESETS on camera motion,
    // see AccumulationConfigNode; a reset would repeat the same reservoir buffer twice
    // in a row and corrupt the ping-pong invariant "current always differs from
    // previous"). frameParityCounter_ increments unconditionally every Execute, so
    // frameParity&1 in DirectLighting.comp strictly alternates every frame regardless
    // of camera motion or accumulation state.
    cfg.frameParity = frameParityCounter_++;

    // Upload into this frame's ring buffer (host-coherent: no flush needed).
    void* mapped = perFrame_.GetUniformBufferMapped(frameIndex);
    if (mapped) {
        std::memcpy(mapped, &cfg, sizeof(cfg));
    }

    // Emit THIS frame's buffer so the descriptor binds the freshly written data.
    ctx.Out(ReservoirConfigNodeConfig::RESERVOIR_CONFIG_BUFFER, perFrame_.GetUniformBuffer(frameIndex));
}

void ReservoirConfigNode::TypedDeviceReleaseImpl(TypedCleanupContext& ctx) {
    // Device-scoped: kept across recompiles (CleanupImpl does not touch it); released on device
    // loss and shutdown.
    NODE_LOG_INFO("[ReservoirConfigNode] DeviceRelease - destroying ring buffers");
    perFrame_.Cleanup();
}

} // namespace Vixen::RenderGraph

// Self-registration: registrar kept in this TU; RenderGraphNodes is whole-archived so it is not stripped.
VIXEN_REGISTER_NODE(Vixen::RenderGraph::ReservoirConfigNodeType);
