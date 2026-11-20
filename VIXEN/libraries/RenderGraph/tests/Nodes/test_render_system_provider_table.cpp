#include "Generated/RenderSystemProviderTable.h"

#include <gtest/gtest.h>

#include <array>
#include <string>

namespace {

using yeroket::render::Camera;
using yeroket::render::CelProfile;
using yeroket::render::FrameHitPayload;
using yeroket::render::Light;
using yeroket::render::LightGpuFacet;
using yeroket::render::Uv;
using yeroket::render::RenderSystemId;
using yeroket::render::RenderSystemProviderTable;

TEST(RenderSystemProviderTable, CoversGeneratedBindingPlan) {
    constexpr std::array<uint32_t, 6> bindings{0u, 1u, 2u, 3u, 4u, 5u};
    const auto result = RenderSystemProviderTable::ValidatePlan(
        yeroket::render::kRenderBindingPlanFingerprint, bindings);
    ASSERT_TRUE(result.valid) << result.message;
    EXPECT_EQ(RenderSystemProviderTable::Find("HitRecords")->vixenResource,
              std::string("hit_record_buffer"));
    EXPECT_EQ(RenderSystemProviderTable::Find("Radiance")->binding, 2u);
    EXPECT_EQ(RenderSystemProviderTable::Find("SystemIndexExtent")->kind,
              yeroket::render::RenderSystemProviderKind::PushConstants);
}

TEST(RenderSystemProviderTable, LocatesFingerprintAndProviderDrift) {
    constexpr std::array<uint32_t, 6> bindings{0u, 1u, 2u, 3u, 4u, 5u};
    const auto fingerprint = RenderSystemProviderTable::ValidatePlan("stale", bindings);
    EXPECT_FALSE(fingerprint.valid);
    EXPECT_NE(fingerprint.message.find("fingerprint"), std::string::npos);

    constexpr std::array<uint32_t, 5> missing{0u, 1u, 2u, 3u, 4u};
    const auto provider = RenderSystemProviderTable::ValidatePlan(
        yeroket::render::kRenderBindingPlanFingerprint, missing);
    EXPECT_FALSE(provider.valid);
    EXPECT_NE(provider.message.find("Uv"), std::string::npos);

    constexpr std::array<uint32_t, 7> unexpected{0u, 1u, 2u, 3u, 4u, 5u, 6u};
    const auto extra = RenderSystemProviderTable::ValidatePlan(
        yeroket::render::kRenderBindingPlanFingerprint, unexpected);
    EXPECT_FALSE(extra.valid);
    EXPECT_NE(extra.message.find("binding 6"), std::string::npos);
}

TEST(RenderSystemProviderTable, NativeWriterMatchesTheGeneratedDispatchFace) {
    FrameHitPayload hit{};
    hit.color.value = {0.8f, 0.4f, 0.2f};
    hit.normal.value = {0.0f, 0.0f, 1.0f};
    hit.roughness.value = 0.35f;
    hit.emission.value = 0.25f;
    hit.position.value = {0.0f, 0.0f, 0.0f};
    hit.shadowVisibility.bits = 0xffffffffu;
    Camera camera{};
    camera.position = {0.0f, 0.0f, -1.0f};
    camera.direction = {0.0f, 0.0f, 1.0f};
    CelProfile cel{};
    cel.band_count = 3u;
    cel.shadow_threshold = 0.1f;
    cel.lit_threshold = 0.7f;
    cel.ramp_softness = 0.05f;
    cel.lit_hue_shift = 18.0f;
    cel.shadow_hue_shift = -18.0f;
    cel.light_spill_scale = 0.012f;
    std::array<LightGpuFacet, 2> lights{};
    Light ambient{};
    ambient.kind = 2u;
    ambient.intensity = 0.1f;
    ambient.color = {1.0f, 1.0f, 1.0f};
    lights[0] = yeroket::render::ProjectLightGpuFacet(ambient);
    Light directional{};
    directional.kind = 0u;
    directional.intensity = 1.0f;
    directional.local.M22 = 1.0;
    directional.color = {1.0f, 0.9f, 0.8f};
    lights[1] = yeroket::render::ProjectLightGpuFacet(directional);
    Uv uv{{0.5f, 0.5f}};

    for (const RenderSystemId system : {RenderSystemId::CORE_SHADE_CEL,
                                        RenderSystemId::CORE_SHADE_LAMBERT_GGX,
                                        RenderSystemId::CORE_SHADE_UNLIT}) {
        std::array<float, 3> generated{};
        std::array<float, 3> tableFace{};
        RenderSystemProviderTable::DispatchNative(
            generated, 0, system, hit, camera, cel, lights, uv);
        RenderSystemProviderTable::DispatchNative(
            tableFace, 0, system, hit, camera, cel, lights, uv);
        EXPECT_EQ(generated, tableFace) << "system=" << static_cast<uint32_t>(system);
    }
}

} // namespace
