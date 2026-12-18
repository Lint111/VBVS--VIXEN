// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
#pragma once
#include "Core/TypedNodeInstance.h"
#include "Core/NodeType.h"
#include "Core/PerFrameResources.h"
#include "Data/Nodes/LightingConfigNodeConfig.h"
#include "Generated/LightingConfig.g.h"
#include <glm/glm.hpp>
#include "Generated/RenderSystems.g.h"
#include "Look/LookResolver.h"
#include <array>
#include <cstddef>
#include <span>
#include <iterator>
#include <memory>
#include <vector>

#ifndef UNDERSET_NATIVE_BENCHMARK
#define UNDERSET_NATIVE_BENCHMARK 0
#endif

namespace Vixen::RenderGraph {

// The packed upload is a composition of generated schema rows. The renderer
// and its legacy passes share it as one descriptor while their migrations
// converge on the generated Light GPU facet and CelProfile row.
struct LightingConfigSupportRows {
    yeroket::render::CelProfile cel{};
    std::uint8_t celToLightsPadding[8]{};
    yeroket::render::LightGpuFacet lights[yeroket::render::RENDER_LIGHTS_CAPACITY]{};
    float lightSpillPurpose[yeroket::render::RENDER_LIGHTS_CAPACITY]{};
    yeroket::render::Uv uv{};
};
struct LightingConfigUpload {
    Vixen::Gpu::LightingConfig lightingConfig{};
    LightingConfigSupportRows support{};
};
static_assert(offsetof(LightingConfigUpload, support) == sizeof(Vixen::Gpu::LightingConfig));
static_assert(offsetof(LightingConfigUpload, support) + offsetof(LightingConfigSupportRows, lights) ==
              sizeof(Vixen::Gpu::LightingConfig) + 48u);
static_assert(offsetof(LightingConfigSupportRows, lightSpillPurpose) == 48u +
              sizeof(yeroket::render::LightGpuFacet) * yeroket::render::RENDER_LIGHTS_CAPACITY);
static_assert(offsetof(LightingConfigSupportRows, uv) ==
              ((offsetof(LightingConfigSupportRows, lightSpillPurpose) +
                sizeof(float) * yeroket::render::RENDER_LIGHTS_CAPACITY + 7u) & ~7u));
static_assert(sizeof(LightingConfigSupportRows) ==
              ((offsetof(LightingConfigSupportRows, uv) + sizeof(yeroket::render::Uv) + 15u) & ~15u));

/**
 * @brief Node type for LightingConfigNode.
 */
class LightingConfigNode;

class LightingConfigNodeType : public TypedNodeType<LightingConfigNodeConfig, LightingConfigNode> {
public:
    LightingConfigNodeType(const std::string& typeName = "LightingConfig")
        : TypedNodeType<LightingConfigNodeConfig, LightingConfigNode>(typeName) {}
    virtual ~LightingConfigNodeType() = default;

};

/**
 * @brief Uploads a Vixen::Gpu::LightingConfig record into a ring-buffered,
 * host-visible storage buffer — one SSBO per frame-in-flight (mirrors
 * DynamicInstanceBufferNode's PerFrameResources ring pattern).
 *
 * The default content is a single directional light matching Lighting.glsl's
 * previously-hardcoded default. Hosts replace the shared light set (and every other look
 * channel) through a Look() layer without graph rewiring; the upload carries authored capacity
 * plus its ambient row.
 *
 * Lifecycle: the ring buffers persist across graph recompile; released on
 * FinalTeardown (see CleanupImpl).
 */
class LightingConfigNode : public TypedNode<LightingConfigNodeConfig> {
public:
    using Base = TypedNode<LightingConfigNodeConfig>;

    LightingConfigNode(const std::string& instanceName, NodeType* nodeType);
    ~LightingConfigNode() override = default;

    // The only source of look values (exposure, saturation, cel profile, sky, lights): hosts add layers
    // here and the node uploads the resolved result every frame.
    LookResolver& Look() { return look_; }
    const LookResolver& Look() const { return look_; }

    // Generated render support rows share the exposure/sky upload. The GPU
    // structs are schema-derived; this node packs the emitted rows by offset.
    static constexpr VkDeviceSize RenderSystemProviderOffset() noexcept {
        return offsetof(LightingConfigUpload, support);
    }
    static constexpr VkDeviceSize RenderSystemProviderLightsOffset() noexcept {
        return RenderSystemProviderOffset() + offsetof(LightingConfigSupportRows, lights);
    }
    static constexpr VkDeviceSize RenderSystemProviderUvOffset() noexcept {
        return RenderSystemProviderOffset() + offsetof(LightingConfigSupportRows, uv);
    }
    static constexpr VkDeviceSize RenderSystemProviderSize() noexcept {
        return sizeof(LightingConfigSupportRows);
    }
    VkBuffer GetRenderSystemProviderBuffer(uint32_t frameIndex) const {
        return perFrame_.GetUniformBuffer(frameIndex % kRingSize);
    }
#if UNDERSET_NATIVE_BENCHMARK
    // sn-recipecount1: the light rows (generated Light GPU facets + spill purposes) exactly as last
    // uploaded, for the per-frame input hash. Diagnostic builds only.
    [[nodiscard]] std::span<const std::byte> LastUploadedLightRows() const { return lastLightRows_; }
#endif

protected:
    void TypedSetupImpl(TypedSetupContext&    ctx) override;
    void TypedCompileImpl(TypedCompileContext& ctx) override;
    void TypedExecuteImpl(TypedExecuteContext& ctx) override;
    void TypedDeviceReleaseImpl(TypedCleanupContext& ctx) override;

private:
    friend class LightingConfigNodeTestAccess;

    static const uint32_t kRingSize;  // = FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT

    PerFrameResources perFrame_;
    LookResolver look_;
#if UNDERSET_NATIVE_BENCHMARK
    std::array<std::byte, sizeof(LightingConfigSupportRows::lights) + sizeof(LightingConfigSupportRows::lightSpillPurpose)> lastLightRows_{};
#endif
};

} // namespace Vixen::RenderGraph
