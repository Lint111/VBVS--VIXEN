// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
// Sampled Lighting Inc0 M3: light data wired via a generated [GpuStruct].

#include "Nodes/LightingConfigNode.h"
#include "Core/NodeRegistration.h"
#include "Core/RenderGraph.h"
#include "Core/NodeLogging.h"
#include "Data/Nodes/FrameSyncNodeConfig.h"
#include "Generated/LightingConfig.g.h"
#include "Generated/RenderSystems.g.h"
#include <glm/glm.hpp>
#include "Look/LookResolver.h"
#include "VulkanDevice.h"
#include <algorithm>
#include <cstddef>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace Vixen::RenderGraph {

using namespace Vixen::Vulkan::Resources;

// Ring size = frames-in-flight (the value CURRENT_FRAME_INDEX cycles through).
const uint32_t LightingConfigNode::kRingSize = FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;

namespace {

using RenderSystemProviderData = LightingConfigSupportRows;
static_assert(sizeof(RenderSystemProviderData) == LightingConfigNode::RenderSystemProviderSize(),
              "render-system provider rows must remain tightly packed");

float FiniteOr(float value, float fallback) {
    return std::isfinite(value) ? value : fallback;
}

float ClampFinite(float value, float fallback, float low, float high) {
    return std::clamp(FiniteOr(value, fallback), low, high);
}

float ReadClampedFloat(const LightingConfigNode& node, const char* parameter,
                       float fallback, float low, float high) {
    return ClampFinite(node.GetParameterValue<float>(parameter, fallback), fallback, low, high);
}

bool IsCornellDemo();

RenderSystemProviderData MakeRenderSystemProviderData(
    const LightingConfigNode& node, const ResolvedLook& look) {
    RenderSystemProviderData data{};
    data.cel.band_count = std::clamp(node.GetParameterValue<uint32_t>(
        LightingConfigNodeConfig::PARAM_CEL_BAND_COUNT,
        LightingConfigNodeConfig::DEFAULT_CEL_BAND_COUNT), 2u, 5u);
    data.cel.shadow_threshold = ClampFinite(
        look.celShadowThreshold, LightingConfigNodeConfig::DEFAULT_CEL_SHADOW_THRESHOLD, 0.0f, 1.0f);
    data.cel.lit_threshold = ClampFinite(
        look.celLitThreshold, LightingConfigNodeConfig::DEFAULT_CEL_LIT_THRESHOLD, 0.0f, 1.0f);
    if (data.cel.lit_threshold <= data.cel.shadow_threshold) {
        data.cel.shadow_threshold = LightingConfigNodeConfig::DEFAULT_CEL_SHADOW_THRESHOLD;
        data.cel.lit_threshold = LightingConfigNodeConfig::DEFAULT_CEL_LIT_THRESHOLD;
    }
    data.cel.ramp_softness = ClampFinite(
        look.celRampSoftness, LightingConfigNodeConfig::DEFAULT_CEL_RAMP_SOFTNESS, 0.0f, 0.5f);
    data.cel.lit_hue_shift = std::remainder(FiniteOr(node.GetParameterValue<float>(
        LightingConfigNodeConfig::PARAM_CEL_LIT_HUE_SHIFT_DEGREES,
        LightingConfigNodeConfig::DEFAULT_CEL_LIT_HUE_SHIFT_DEGREES),
        LightingConfigNodeConfig::DEFAULT_CEL_LIT_HUE_SHIFT_DEGREES), 360.0f);
    data.cel.shadow_hue_shift = std::remainder(FiniteOr(node.GetParameterValue<float>(
        LightingConfigNodeConfig::PARAM_CEL_SHADOW_HUE_SHIFT_DEGREES,
        LightingConfigNodeConfig::DEFAULT_CEL_SHADOW_HUE_SHIFT_DEGREES),
        LightingConfigNodeConfig::DEFAULT_CEL_SHADOW_HUE_SHIFT_DEGREES), 360.0f);
    data.cel.band_falloff_start = ReadClampedFloat(
        node, LightingConfigNodeConfig::PARAM_CEL_BAND_FALLOFF_START,
        LightingConfigNodeConfig::DEFAULT_CEL_BAND_FALLOFF_START, 0.0f, 1000000.0f);
    data.cel.band_falloff_end = ReadClampedFloat(
        node, LightingConfigNodeConfig::PARAM_CEL_BAND_FALLOFF_END,
        LightingConfigNodeConfig::DEFAULT_CEL_BAND_FALLOFF_END, 0.0f, 1000000.0f);
    if (data.cel.band_falloff_end <= data.cel.band_falloff_start) {
        data.cel.band_falloff_start = 0.0f;
        data.cel.band_falloff_end = 0.0f;
    }
    data.cel.light_spill_scale = ReadClampedFloat(
        node, LightingConfigNodeConfig::PARAM_CEL_LIGHT_SPILL_SCALE,
        LightingConfigNodeConfig::DEFAULT_CEL_LIGHT_SPILL_SCALE, 0.0f, 0.25f);
    data.cel.dim_band_floor = ClampFinite(
        look.dimBandFloor, LightingConfigNodeConfig::DEFAULT_DIM_BAND_FLOOR, 0.0f, 0.95f);

    // The CPU Light records retain Transform. The generated facet projector packs
    // each row into the renderer's 32-byte upload ABI at this boundary.
    using yeroket::render::Light;
    const auto project = [&data](uint32_t row, const Light& source) {
        data.lights[row] = yeroket::render::ProjectLightGpuFacet(source);
        data.lightSpillPurpose[row] = source.spill_purpose;
    };
    if (IsCornellDemo() && !look.lights) {
        Light ambient{};
        ambient.kind = 2u;
        ambient.intensity = 0.3f;
        ambient.spill_purpose = 1.0f;
        ambient.color = {1.0f, 1.0f, 1.0f};
        project(0u, ambient);
    } else if (look.lights) {
        const auto& set = *look.lights;
        const uint32_t count = std::min<uint32_t>(set.lightCount,
            yeroket::render::RENDER_LIGHTS_CAPACITY);
        for (uint32_t i = 0; i < count; ++i) project(i, set.lights[i]);
    } else {
        const float invLen = 1.0f / std::sqrt(3.0f);
        Light ambient{};
        ambient.kind = 2u;
        ambient.intensity = 0.3f;
        ambient.spill_purpose = 1.0f;
        ambient.color = {1.0f, 1.0f, 1.0f};
        project(0u, ambient);
        project(1u, MakeDirectionalLight(invLen, invLen, -invLen, 1.0f, 1.0f, 1.0f));
    }
    data.uv.value = {0.5f, 0.5f};
    return data;
}

// M11.1: the Cornell demo authors its own light -- the ceiling area-emitter
// (body 5, CornellBoxSceneDefinition.h kLightEmissionIntensity), baked into the
// light-tree and lit via ReSTIR-direct + DDGI-indirect. This global default's
// directional light was never authored by the Cornell scene; left on, it adds
// an unwanted second light whose grazing shadow rays produced the M10 floor/
// wall blotching. Scoped to the Cornell demo env-gate only (both variants, so
// baked vs virtual A/B stays apples-to-apples) -- every other scene keeps the
// directional light unchanged. Ambient stays: it's a flat baseline term, not
// the blotching source (the shadow ray on the directional light is).
bool IsCornellDemo() {
    return std::getenv("VIXEN_DDGI_CORNELL_BAKED_DEMO") != nullptr ||
           std::getenv("VIXEN_DDGI_CORNELL_VIRTUAL_DEMO") != nullptr;
}

}  // namespace

// ====== LightingConfigNodeType ======


// ====== LightingConfigNode ======

LightingConfigNode::LightingConfigNode(const std::string& n, NodeType* t)
    : TypedNode<LightingConfigNodeConfig>(n, t)
{
}

void LightingConfigNode::TypedSetupImpl(TypedSetupContext& ctx) {
    NODE_LOG_DEBUG("[LightingConfigNode] Setup (graph-scope initialization)");
}

void LightingConfigNode::TypedCompileImpl(TypedCompileContext& ctx) {
    NODE_LOG_INFO("[LightingConfigNode] Compile START");

    SetDevice(ctx.In(LightingConfigNodeConfig::VULKAN_DEVICE_IN));
    if (!GetDevice()) {
        throw std::runtime_error("[LightingConfigNode] VULKAN_DEVICE_IN is null");
    }

    static constexpr VkDeviceSize kBufferSize = sizeof(Vixen::Gpu::LightingConfig) +
        LightingConfigNode::RenderSystemProviderSize();

    // FR-7-style: the ring buffers are persistent across recompile — only create once.
    if (!perFrame_.IsInitialized()) {
        perFrame_.Initialize(GetDevice(), kRingSize);
        for (uint32_t i = 0; i < kRingSize; ++i) {
            perFrame_.CreateStorageBuffer(i, kBufferSize);
        }
        NODE_LOG_INFO("[LightingConfigNode] Allocated ring of " +
                      std::to_string(kRingSize) + " storage buffers (" +
                      std::to_string(static_cast<uint64_t>(kBufferSize)) + " bytes each)");
    } else {
        NODE_LOG_INFO("[LightingConfigNode] Reusing persistent ring buffers across recompile");
    }

    // Publish an initial buffer (frame 0) so any compile-time descriptor wiring
    // has a valid handle before the first Execute.
    ctx.Out(LightingConfigNodeConfig::LIGHTING_CONFIG_BUFFER, perFrame_.GetUniformBuffer(0));
    ctx.Out(LightingConfigNodeConfig::PRESENTATION_MODE, 0u);

    NODE_LOG_INFO("[LightingConfigNode] Outputs published");
}

void LightingConfigNode::TypedExecuteImpl(TypedExecuteContext& ctx) {
    // Per-frame ring index from FrameSyncNode (clamp via modulo for safety).
    uint32_t frameIndex = ctx.In(LightingConfigNodeConfig::CURRENT_FRAME_INDEX) % kRingSize;

    // The resolver is the only source of look values; config and generated
    // support rows are re-uploaded every frame so layer changes take effect.
    const ResolvedLook look = look_.Resolve();
    Vixen::Gpu::LightingConfig cfg{};
    cfg.exposureCompensationEV = ClampFinite(
        look.exposureCompensationEV, LightingConfigNodeConfig::DEFAULT_EXPOSURE_COMPENSATION_EV,
        LightingConfigNodeConfig::MIN_EXPOSURE_COMPENSATION_EV,
        LightingConfigNodeConfig::MAX_EXPOSURE_COMPENSATION_EV);
    const auto& exposureDefaults = LightingConfigNodeConfig::EXPOSURE_PRESETS[0];
    cfg.exposureKeyValue = ClampFinite(look.exposureKeyValue, exposureDefaults.keyValue, 0.001f, 10.0f);
    cfg.exposureMinEV100 = ClampFinite(look.exposureMinEV100, exposureDefaults.minEV100, -32.0f, 32.0f);
    cfg.exposureMaxEV100 = ClampFinite(
        look.exposureMaxEV100, exposureDefaults.maxEV100, cfg.exposureMinEV100, 32.0f);
    cfg.exposureLowPercent = ClampFinite(look.exposureLowPercent, exposureDefaults.lowPercent, 0.0f, 100.0f);
    cfg.exposureHighPercent = ClampFinite(
        look.exposureHighPercent, exposureDefaults.highPercent, cfg.exposureLowPercent, 100.0f);
    cfg.exposureSpeedUp = ClampFinite(look.exposureSpeedUp, exposureDefaults.speedUp, 0.0f, 100.0f);
    cfg.exposureSpeedDown = ClampFinite(look.exposureSpeedDown, exposureDefaults.speedDown, 0.0f, 100.0f);
    cfg.lookSaturation = ClampFinite(look.saturation, 1.0f, 0.0f, 2.0f);
    cfg.frameSeed = frameIndex;
    cfg.defaultRenderSystem = GetParameterValue<uint32_t>(
        LightingConfigNodeConfig::PARAM_DEFAULT_RENDER_JOB, 0u);
    // Adaptation advances by this frame's step: a pinned step keeps captures
    // deterministic, otherwise the graph's frame time keeps it rate independent.
    const float fixedDeltaSeconds = ReadClampedFloat(
        *this, LightingConfigNodeConfig::PARAM_EXPOSURE_FIXED_DELTA_SECONDS, 0.0f,
        0.0f, LightingConfigNodeConfig::MAX_EXPOSURE_DELTA_SECONDS);
    const RenderGraph* graph = GetOwningGraph();
    const float frameDeltaSeconds = graph ? FiniteOr(graph->GetTime().GetDeltaTime(), 0.0f) : 0.0f;
    cfg.exposureDeltaSeconds = fixedDeltaSeconds > 0.0f
        ? fixedDeltaSeconds
        : std::clamp(frameDeltaSeconds, 0.0f, LightingConfigNodeConfig::MAX_EXPOSURE_DELTA_SECONDS);
    cfg.skyMode = look.skyMode == LightingConfigNodeConfig::SKY_MODE_SOLID
        ? LightingConfigNodeConfig::SKY_MODE_SOLID
        : LightingConfigNodeConfig::SKY_MODE_GRADIENT;
    cfg.skyColorX = ClampFinite(look.skyColor[0], LightingConfigNodeConfig::DEFAULT_SKY_COLOR_R, 0.0f, 1000.0f);
    cfg.skyColorY = ClampFinite(look.skyColor[1], LightingConfigNodeConfig::DEFAULT_SKY_COLOR_G, 0.0f, 1000.0f);
    cfg.skyColorZ = ClampFinite(look.skyColor[2], LightingConfigNodeConfig::DEFAULT_SKY_COLOR_B, 0.0f, 1000.0f);
    cfg.hazeColorX = ClampFinite(look.hazeColor[0], 0.0f, 0.0f, 1000.0f);
    cfg.hazeColorY = ClampFinite(look.hazeColor[1], 0.0f, 0.0f, 1000.0f);
    cfg.hazeColorZ = ClampFinite(look.hazeColor[2], 0.0f, 0.0f, 1000.0f);
    cfg.hazeCenterX = FiniteOr(look.hazeCenter[0], 0.0f);
    cfg.hazeCenterY = FiniteOr(look.hazeCenter[1], 0.0f);
    cfg.hazeCenterZ = FiniteOr(look.hazeCenter[2], 0.0f);
    cfg.hazeDensity = std::max(0.0f, FiniteOr(look.hazeDensity, 0.0f));
    cfg.hazeRadius = std::max(0.0f, FiniteOr(look.hazeRadius, 0.0f));
    cfg.skyGradientSlope = ClampFinite(
        look.skyGradientSlope, LightingConfigNodeConfig::DEFAULT_SKY_GRADIENT_SLOPE, 0.0f, 1.0f);

    const RenderSystemProviderData providers = MakeRenderSystemProviderData(*this, look);
#if UNDERSET_NATIVE_BENCHMARK
    // Only when perf.csv is being written (the hash is its only reader): nothing is copied otherwise.
    static const bool captureLightRows = std::getenv("VIXEN_PERF_CSV") != nullptr;
    if (captureLightRows) {
        std::memcpy(lastLightRows_.data(), &providers.lights, sizeof(providers.lights));
        std::memcpy(lastLightRows_.data() + sizeof(providers.lights), &providers.lightSpillPurpose,
                    sizeof(providers.lightSpillPurpose));
    }
#endif

    // Upload into this frame's ring buffer (host-coherent: no flush needed).
    void* mapped = perFrame_.GetUniformBufferMapped(frameIndex);
    if (mapped) {
        std::memcpy(mapped, &cfg, sizeof(cfg));
        std::memcpy(static_cast<std::byte*>(mapped) + RenderSystemProviderOffset(),
                    &providers, sizeof(providers));
    }

    // Emit THIS frame's buffer so the descriptor binds the freshly written data.
    ctx.Out(LightingConfigNodeConfig::LIGHTING_CONFIG_BUFFER, perFrame_.GetUniformBuffer(frameIndex));
    ctx.Out(LightingConfigNodeConfig::PRESENTATION_MODE,
            look.presentationMode == 1u ? 1u : 0u);
}

void LightingConfigNode::TypedDeviceReleaseImpl(TypedCleanupContext& ctx) {
    // Device-scoped: kept across recompiles (CleanupImpl does not touch it); released on device
    // loss and shutdown.
    NODE_LOG_INFO("[LightingConfigNode] DeviceRelease - destroying ring buffers");
    perFrame_.Cleanup();
}

} // namespace Vixen::RenderGraph

// Self-registration: registrar kept in this TU; RenderGraphNodes is whole-archived so it is not stripped.
VIXEN_REGISTER_NODE(Vixen::RenderGraph::LightingConfigNodeType);
