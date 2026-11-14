#include "Generated/RenderSystemProviderTable.h"

#include <gtest/gtest.h>

#include <array>
#include <string>

namespace {

using yeroket::render::Camera;
using yeroket::render::CelProfile;
using yeroket::render::LightSet;
using yeroket::render::Material;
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
    EXPECT_NE(provider.message.find("LightSet"), std::string::npos);

    constexpr std::array<uint32_t, 7> unexpected{0u, 1u, 2u, 3u, 4u, 5u, 6u};
    const auto extra = RenderSystemProviderTable::ValidatePlan(
        yeroket::render::kRenderBindingPlanFingerprint, unexpected);
    EXPECT_FALSE(extra.valid);
    EXPECT_NE(extra.message.find("binding 6"), std::string::npos);
}

TEST(RenderSystemProviderTable, NativeWriterMatchesTheGeneratedDispatchFace) {
    RenderSystemProviderTable::HitPayload hit;
    hit.color.value = {0.8f, 0.4f, 0.2f};
    hit.normal.value = {0.0f, 0.0f, 1.0f};
    hit.roughness.value = 0.35f;
    hit.metallic.value = 0.15f;
    hit.emission.value = 0.25f;
    hit.materialId = 0;
    const std::array<Material, 1> recipes{{Material{0.0f}}};
    const Camera camera{{0.0f, 0.0f, -1.0f}};
    const CelProfile cel{0.1f, 0.2f, 0.7f, 0.05f, 1.0f};
    const LightSet lights{{0.0f, 0.0f, 1.0f}, {1.0f, 0.9f, 0.8f}, 0.1f};

    for (const RenderSystemId system : {RenderSystemId::CORE_SHADE_CEL,
                                        RenderSystemId::CORE_SHADE_LAMBERT_GGX,
                                        RenderSystemId::CORE_SHADE_UNLIT}) {
        std::array<float, 3> generated{};
        std::array<float, 3> tableFace{};
        RenderSystemProviderTable::DispatchNative(
            generated, 0, system, hit, recipes, camera, cel, lights);
        RenderSystemProviderTable::DispatchNative(
            tableFace, 0, system, hit, recipes, camera, cel, lights);
        EXPECT_EQ(generated, tableFace) << "system=" << static_cast<uint32_t>(system);
    }
}

} // namespace
