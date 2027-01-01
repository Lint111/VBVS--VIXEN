// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
// Sampled Lighting Inc4 M2: DDGI probe-grid placement + compute budget as drift-guarded data.

#include "Nodes/ProbeGridConfigNode.h"
#include "Core/NodeRegistration.h"
#include "Settings/RenderSettings.h"
#include "EnvironmentFlags.h"
#include "Core/RenderGraph.h"
#include "Core/NodeLogging.h"
#include "Data/Nodes/FrameSyncNodeConfig.h"
#include "Generated/ProbeGridConfig.g.h"
#include "VulkanDevice.h"
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace Vixen::RenderGraph {

using namespace Vixen::Vulkan::Resources;

// Ring size = frames-in-flight (the value CURRENT_FRAME_INDEX cycles through).
const uint32_t ProbeGridConfigNode::kRingSize = FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;

// Sampled Lighting Inc6 M1: single-source-of-truth for the DDGI amortization
// factor (see the header's own doc comment) -- MakeDefaultProbeGridConfig
// below and BuildRenderGraph.cpp's probeUpdateNode dispatch-X computation
// both call this instead of each reading probe_gi_settings.amortization_factor
// separately, so the two can never drift out of sync.
uint32_t ResolveDdgiAmortizationFactor() {
    return ActiveRenderSettings().probe_gi_settings.amortization_factor;
}

// Baked-Perf M4 Task 4.3: single-source-of-truth accessor for the probe grid switch, read by
// MakeDefaultProbeGridConfig below and by BuildRenderGraph.cpp's CPU-side dispatch-skip guard.
bool ResolveProbeGridEnabled() {
    // Preserve the diagnostic atlas for the leak and edit-loop witnesses.
    // A legacy settings row alone must never dispatch a second GI estimator.
    return Vixen::Core::Env::Enabled("VIXEN_DDGI_LEAK_GATE_DEMO") ||
           Vixen::Core::Env::Enabled("VIXEN_DDGI_EDIT_LOOP_DEMO");
}

namespace {

// Default content: probeGridEnabled=0 (M2 ships scaffolding only — no probe-update/
// gather shading logic reads this yet, that's M3+). origin/spacing/count are pre-set
// to a sane default grid covering a 32-unit cube centered on (16,16,16) -- the same
// world region VIXEN_RESTIR_GATE_DEMO's own emissive gate scene occupies (kCenter,
// kR=10 in BuildRenderGraph.cpp) -- so the struct is ready to flip on with no further
// authoring once the probe-update pass (M3) lands. 8x8x8 = 512 probes at 4-unit
// spacing is a generous-but-bounded starting grid; M6's real-GPU probe-ray-budget
// bench is the design's own flagged pass-2 open question for finalizing this density,
// not a guess made here.
Vixen::Gpu::ProbeGridConfig MakeDefaultProbeGridConfig(ProbeLayout grid) {
    Vixen::Gpu::ProbeGridConfig cfg{};
    // R859: every option comes from the render settings (probe_gi_settings); origin and spacing are
    // scene fields and stay here.
    const auto& probe = ActiveRenderSettings().probe_gi_settings;
    cfg.probeGridEnabled = ResolveProbeGridEnabled();
    cfg.originX          = 0.0f;    // grid corner -- covers [0,32) on each axis at 4-unit spacing
    cfg.originY          = 0.0f;
    cfg.originZ          = 0.0f;
    cfg.spacingX         = 4.0f;    // world units between adjacent probes
    cfg.spacingY         = 4.0f;
    cfg.spacingZ         = 4.0f;
    cfg.countX           = grid.x;
    cfg.countY           = grid.y;
    cfg.countZ           = grid.z;
    cfg.raysPerProbe     = probe.rays_per_probe;
    cfg.hysteresisRate   = probe.hysteresis_rate;
    cfg.amortizationFactor = grid.rotation;
    return cfg;
}

}  // namespace

// ====== ProbeGridConfigNodeType ======


// ====== ProbeGridConfigNode ======

ProbeGridConfigNode::ProbeGridConfigNode(const std::string& n, NodeType* t)
    : TypedNode<ProbeGridConfigNodeConfig>(n, t)
{
    const auto& p = ActiveRenderSettings().probe_gi_settings;
    layout_ = ProbeLayout::Fit(p.count_x, p.count_y, p.count_z, ResolveDdgiAmortizationFactor());
}

void ProbeGridConfigNode::TypedSetupImpl(TypedSetupContext& ctx) {
    NODE_LOG_DEBUG("[ProbeGridConfigNode] Setup (graph-scope initialization)");
}

void ProbeGridConfigNode::TypedCompileImpl(TypedCompileContext& ctx) {
    NODE_LOG_INFO("[ProbeGridConfigNode] Compile START");

    SetDevice(ctx.In(ProbeGridConfigNodeConfig::VULKAN_DEVICE_IN));
    if (!GetDevice()) {
        throw std::runtime_error("[ProbeGridConfigNode] VULKAN_DEVICE_IN is null");
    }

    static constexpr VkDeviceSize kBufferSize = sizeof(Vixen::Gpu::ProbeGridConfig);

    // FR-7-style: the ring buffers are persistent across recompile — only create once.
    if (!perFrame_.IsInitialized()) {
        perFrame_.Initialize(GetDevice(), kRingSize);
        for (uint32_t i = 0; i < kRingSize; ++i) {
            perFrame_.CreateStorageBuffer(i, kBufferSize);
        }
        NODE_LOG_INFO("[ProbeGridConfigNode] Allocated ring of " +
                      std::to_string(kRingSize) + " storage buffers (" +
                      std::to_string(static_cast<uint64_t>(kBufferSize)) + " bytes each)");
    } else {
        NODE_LOG_INFO("[ProbeGridConfigNode] Reusing persistent ring buffers across recompile");
    }

    // Publish an initial buffer (frame 0) so any compile-time descriptor wiring
    // has a valid handle before the first Execute.
    ctx.Out(ProbeGridConfigNodeConfig::PROBE_GRID_CONFIG_BUFFER, perFrame_.GetUniformBuffer(0));

    NODE_LOG_INFO("[ProbeGridConfigNode] Outputs published");
}

void ProbeGridConfigNode::TypedExecuteImpl(TypedExecuteContext& ctx) {
    // Per-frame ring index from FrameSyncNode (clamp via modulo for safety).
    uint32_t frameIndex = ctx.In(ProbeGridConfigNodeConfig::CURRENT_FRAME_INDEX) % kRingSize;

    // Static default content (no UI/authoring this milestone). Re-uploaded every
    // frame anyway: 56 B is negligible and this keeps the node ready for a future
    // SetProbeGridConfig() with no rewiring.
    Vixen::Gpu::ProbeGridConfig cfg = MakeDefaultProbeGridConfig(layout_);

    // Inc5 M1: monotonic per-Execute counter driving amortizationFactor's
    // round-robin subset selection in ProbeUpdate.comp -- increments
    // unconditionally every Execute, mirroring ReservoirConfigNode's
    // frameParityCounter_ precedent (deliberately NOT pc.accumFrameCount,
    // which resets on camera motion and would repeat the same active-probe
    // subset on every reset instead of continuing the rotation).
    cfg.frameCounter = amortizationFrameCounter_++;

    // Upload into this frame's ring buffer (host-coherent: no flush needed).
    void* mapped = perFrame_.GetUniformBufferMapped(frameIndex);
    if (mapped) {
        std::memcpy(mapped, &cfg, sizeof(cfg));
    }

    // Emit THIS frame's buffer so the descriptor binds the freshly written data.
    ctx.Out(ProbeGridConfigNodeConfig::PROBE_GRID_CONFIG_BUFFER, perFrame_.GetUniformBuffer(frameIndex));
}

void ProbeGridConfigNode::TypedDeviceReleaseImpl(TypedCleanupContext& ctx) {
    // Device-scoped: kept across recompiles (CleanupImpl does not touch it); released on device
    // loss and shutdown.
    NODE_LOG_INFO("[ProbeGridConfigNode] DeviceRelease - destroying ring buffers");
    perFrame_.Cleanup();
}

} // namespace Vixen::RenderGraph

// Self-registration: registrar kept in this TU; RenderGraphNodes is whole-archived so it is not stripped.
VIXEN_REGISTER_NODE(Vixen::RenderGraph::ProbeGridConfigNodeType);
