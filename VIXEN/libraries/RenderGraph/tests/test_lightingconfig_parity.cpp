/**
 * @file test_lightingconfig_parity.cpp
 * @brief Drift guards for the exposure/sky config and derived render Light.
 */

#include <gtest/gtest.h>

#include "Generated/LightingConfig.g.h"
#include "Generated/RenderSystems.g.h"

#include <cstddef>
#include <type_traits>

using Vixen::Gpu::LightingConfig;
using yeroket::render::Light;
using yeroket::render::LightGpuFacet;

TEST(LightingConfigParity, ExposureSkyLayout) {
    EXPECT_EQ(sizeof(LightingConfig), 112u);
    EXPECT_EQ(offsetof(LightingConfig, exposureCompensationEV), 0u);
    EXPECT_EQ(offsetof(LightingConfig, skyColorX), 16u);
    EXPECT_EQ(offsetof(LightingConfig, skyMode), 28u);
    EXPECT_EQ(offsetof(LightingConfig, skyGradientSlope), 32u);
    EXPECT_EQ(offsetof(LightingConfig, exposureKeyValue), 36u);
    EXPECT_EQ(offsetof(LightingConfig, exposureMinEV100), 40u);
    EXPECT_EQ(offsetof(LightingConfig, exposureMaxEV100), 44u);
    EXPECT_EQ(offsetof(LightingConfig, exposureLowPercent), 48u);
    EXPECT_EQ(offsetof(LightingConfig, exposureHighPercent), 52u);
    EXPECT_EQ(offsetof(LightingConfig, exposureSpeedUp), 56u);
    EXPECT_EQ(offsetof(LightingConfig, exposureSpeedDown), 60u);
    EXPECT_EQ(offsetof(LightingConfig, exposureDeltaSeconds), 64u);
    EXPECT_EQ(offsetof(LightingConfig, lookSaturation), 68u);
    EXPECT_EQ(offsetof(LightingConfig, frameSeed), 72u);
    EXPECT_EQ(offsetof(LightingConfig, defaultRenderSystem), 76u);
    EXPECT_EQ(offsetof(LightingConfig, hazeColorX), 80u);
    EXPECT_EQ(offsetof(LightingConfig, hazeDensity), 92u);
    EXPECT_EQ(offsetof(LightingConfig, hazeCenterX), 96u);
    EXPECT_EQ(offsetof(LightingConfig, hazeRadius), 108u);
}

TEST(LightingConfigParity, RenderLightIsSchemaDerivedAndArrayReady) {
    EXPECT_EQ(sizeof(Light), 128u);
    EXPECT_EQ(offsetof(Light, kind), 0u);
    EXPECT_EQ(offsetof(Light, intensity), 4u);
    EXPECT_EQ(offsetof(Light, range), 8u);
    EXPECT_EQ(offsetof(Light, spill_purpose), 12u);
    EXPECT_EQ(offsetof(Light, local), 16u);
    EXPECT_EQ(offsetof(Light, color), 112u);
    EXPECT_TRUE(std::is_standard_layout_v<Light>);
    EXPECT_TRUE(std::is_trivially_copyable_v<Light>);
}

TEST(LightingConfigParity, RenderLightGpuFacetMatchesVx11PackedStd430Layout) {
    EXPECT_EQ(sizeof(LightGpuFacet), 32u);
    EXPECT_EQ(offsetof(LightGpuFacet, direction_or_position), 0u);
    EXPECT_EQ(offsetof(LightGpuFacet, kind), 12u);
    EXPECT_EQ(offsetof(LightGpuFacet, radiance), 16u);
    EXPECT_EQ(offsetof(LightGpuFacet, range), 28u);
    EXPECT_EQ(yeroket::render::RENDER_LIGHTS_CAPACITY, 5u);
    EXPECT_EQ(yeroket::render::RENDER_LIGHTS_AUTHORED_CAPACITY, 4u);
    EXPECT_TRUE(std::is_standard_layout_v<LightGpuFacet>);
    EXPECT_TRUE(std::is_trivially_copyable_v<LightGpuFacet>);
}

TEST(LightingConfigParity, ExposureSkyConfigIsTriviallyCopyable) {
    EXPECT_TRUE(std::is_standard_layout_v<LightingConfig>);
    EXPECT_TRUE(std::is_trivially_copyable_v<LightingConfig>);
}
