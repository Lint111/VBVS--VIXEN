#include "Generated/RenderSystemProviderTable.h"

#include <gtest/gtest.h>

#include <array>
#include <string>

namespace {

using yeroket::render::Camera;
using yeroket::render::CelProfile;
using yeroket::render::FrameHitPayload;
using yeroket::render::Light;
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
    std::array<Light, 2> lights{};
    lights[0].kind = 2u;
    lights[0].intensity = 0.1f;
    lights[0].color = {1.0f, 1.0f, 1.0f};
    lights[1].kind = 0u;
    lights[1].intensity = 1.0f;
    lights[1].spill_purpose = 1.0f;
    lights[1].local.M02 = 0.0;
    lights[1].local.M12 = 0.0;
    lights[1].local.M22 = 1.0;
    lights[1].color = {1.0f, 0.9f, 0.8f};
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
