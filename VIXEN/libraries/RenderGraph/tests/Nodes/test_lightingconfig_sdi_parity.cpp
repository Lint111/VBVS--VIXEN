/**
 * @file test_lightingconfig_sdi_parity.cpp
 * @brief Drift-guard: the generated `Vixen::Gpu::LightingConfig` C++ layout MUST match
 *        the layout the shipped `SpatialReuseShade.comp` actually compiles to.
 *
 * Sampled Lighting Inc0 M1 (test_lightingconfig_parity.cpp) proved the generated header's
 * own static_asserts hold. The cel shading mode consumes the new fields in
 * SpatialReuseShade.comp, so this SPIR-V-reflection sibling verifies the active consumer —
 * mirrors test_octree_config_sdi_parity.cpp's pattern:
 * reflect the compiled shader via ShaderManagement's SpirvReflector (SPIRV-Reflect) and
 * assert the reflected LightingConfig member's per-field byte offsets match the C++
 * struct's offsetof values. Pure CPU — reflection only, no Vulkan device / no render.
 *
 * GLSL_CEL_SHADE_SPV (path to the build-time-compiled SpatialReuseShade.spv) is
 * supplied by CMake.
 */

#include <gtest/gtest.h>

#include "SpirvReflector.h"
#include "SpirvReflectionData.h"
#include "ShaderStage.h"

#include "Generated/LightingConfig.g.h"
#include "Generated/RenderSystems.g.h"
#include "Nodes/LightingConfigNode.h"

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifndef GLSL_CEL_SHADE_SPV
#error "GLSL_CEL_SHADE_SPV (path to compiled SpatialReuseShade.spv) must be defined by CMake"
#endif

using namespace ShaderManagement;

namespace {

std::vector<uint32_t> ReadSpirv(const char* path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    const std::streamsize sz = f.tellg();
    if (sz <= 0 || (sz % 4) != 0) return {};
    std::vector<uint32_t> code(static_cast<size_t>(sz) / 4);
    f.seekg(0);
    f.read(reinterpret_cast<char*>(code.data()), sz);
    return code;
}

// First member named `memberName` across all reflected struct definitions.
const SpirvStructMember* FindMember(const SpirvReflectionData& r, const std::string& memberName) {
    for (const auto& sd : r.structDefinitions)
        for (const auto& m : sd.members)
            if (m.name == memberName) return &m;
    return nullptr;
}

// A named sub-member of a struct member (by name).
const SpirvStructMember* FindSubMember(const SpirvStructMember& parent, const std::string& name) {
    for (const auto& m : parent.members)
        if (m.name == name) return &m;
    return nullptr;
}

}  // namespace

// Catches drift between the exposure/sky config, generated support rows, and
// the packed block consumed by SpatialReuseShade.
TEST(LightingConfigSdiParity, ReflectedLayoutMatchesCppStruct) {
    using yeroket::render::CelProfile;
    using yeroket::render::LightGpuFacet;
    using Vixen::Gpu::LightingConfig;

    const std::vector<uint32_t> spirv = ReadSpirv(GLSL_CEL_SHADE_SPV);
    ASSERT_FALSE(spirv.empty()) << "Failed to read compiled SPIR-V at " << GLSL_CEL_SHADE_SPV;

    SpirvReflector reflector;
    auto refl = reflector.ReflectStage(spirv, ShaderStage::Compute);
    ASSERT_NE(refl, nullptr) << "SPIR-V reflection failed";

    // Locate the lightingConfig SSBO member (its type is the LightingConfig struct).
    const SpirvStructMember* lightingConfig = FindMember(*refl, "lightingConfig");
    ASSERT_NE(lightingConfig, nullptr)
        << "reflection has no member 'lightingConfig' — LightingConfigSSBO changed or names were stripped";

    std::cout << "[reflected LightingConfig] size=" << lightingConfig->type.sizeInBytes
              << " members=" << lightingConfig->members.size() << "\n";
    for (const auto& m : lightingConfig->members) {
        std::cout << "    ." << m.name << " offset=" << m.offset << "\n";
    }

    // The generated exposure and environment row precedes the cel and light rows.
    const std::size_t reflectedExtent = lightingConfig->type.sizeInBytes;
    const std::size_t cppAlignment = alignof(LightingConfig);
    const std::size_t roundedExtent =
        (reflectedExtent + cppAlignment - 1u) / cppAlignment * cppAlignment;
    EXPECT_EQ(reflectedExtent, 112u);
    EXPECT_EQ(cppAlignment, 16u);
    EXPECT_EQ(roundedExtent, sizeof(LightingConfig));

    // (b) Top-level field offsets.
    ASSERT_FALSE(lightingConfig->members.empty())
        << "SpirvReflector did not surface LightingConfig members";

    struct ConfigField { const char* name; std::size_t cppOffset; };
    const ConfigField configFields[] = {
        {"exposureCompensationEV", offsetof(LightingConfig, exposureCompensationEV)},
        {"skyColor", offsetof(LightingConfig, skyColorX)},
        {"skyMode", offsetof(LightingConfig, skyMode)},
        {"skyGradientSlope", offsetof(LightingConfig, skyGradientSlope)},
        {"exposureKeyValue", offsetof(LightingConfig, exposureKeyValue)},
        {"exposureMinEV100", offsetof(LightingConfig, exposureMinEV100)},
        {"exposureMaxEV100", offsetof(LightingConfig, exposureMaxEV100)},
        {"exposureLowPercent", offsetof(LightingConfig, exposureLowPercent)},
        {"exposureHighPercent", offsetof(LightingConfig, exposureHighPercent)},
        {"exposureSpeedUp", offsetof(LightingConfig, exposureSpeedUp)},
        {"exposureSpeedDown", offsetof(LightingConfig, exposureSpeedDown)},
        {"exposureDeltaSeconds", offsetof(LightingConfig, exposureDeltaSeconds)},
        {"lookSaturation", offsetof(LightingConfig, lookSaturation)},
        {"frameSeed", offsetof(LightingConfig, frameSeed)},
        {"defaultRenderSystem", offsetof(LightingConfig, defaultRenderSystem)},
        {"hazeColor", offsetof(LightingConfig, hazeColorX)},
        {"hazeDensity", offsetof(LightingConfig, hazeDensity)},
        {"hazeCenter", offsetof(LightingConfig, hazeCenterX)},
        {"hazeRadius", offsetof(LightingConfig, hazeRadius)},
    };
    for (const auto& f : configFields) {
        const SpirvStructMember* sm = FindSubMember(*lightingConfig, f.name);
        ASSERT_NE(sm, nullptr) << "shader LightingConfig is missing field '" << f.name << "'";
        EXPECT_EQ(static_cast<std::size_t>(sm->offset), f.cppOffset);
    }

    const SpirvStructMember* cel = FindMember(*refl, "celProfile");
    ASSERT_NE(cel, nullptr) << "generated CelProfile row is missing";
    EXPECT_EQ(cel->type.sizeInBytes, sizeof(CelProfile));
    EXPECT_EQ(cel->offset, 112u);

    const SpirvStructMember* lights = FindMember(*refl, "lights");
    ASSERT_NE(lights, nullptr) << "generated Light array row is missing";
    EXPECT_EQ(lights->offset, 160u);
    ASSERT_FALSE(lights->members.empty())
        << "SpirvReflector did not recurse into the generated Light struct";
    EXPECT_EQ(static_cast<std::size_t>(lights->arrayStride), sizeof(LightGpuFacet))
        << "generated Light array stride drift";

    struct LightField { const char* name; std::size_t cppOffset; };
    const LightField lightFields[] = {
        {"direction_or_position", offsetof(LightGpuFacet, direction_or_position)},
        {"kind", offsetof(LightGpuFacet, kind)},
        {"radiance", offsetof(LightGpuFacet, radiance)},
        {"range", offsetof(LightGpuFacet, range)},
    };
    for (const auto& f : lightFields) {
        const SpirvStructMember* sm = FindSubMember(*lights, f.name);
        ASSERT_NE(sm, nullptr) << "shader LightGpuFacet is missing field '" << f.name << "'";
        EXPECT_EQ(static_cast<std::size_t>(sm->offset), f.cppOffset)
            << "offset drift on generated Light field '" << f.name << "'";
    }

    const SpirvStructMember* spillPurposes = FindMember(*refl, "lightSpillPurpose");
    ASSERT_NE(spillPurposes, nullptr) << "CPU-authored spill-purpose sidecar is missing";
    EXPECT_EQ(spillPurposes->offset, 320u);
    EXPECT_EQ(spillPurposes->arrayStride, sizeof(float));
    const SpirvStructMember* uv = FindMember(*refl, "lightUv");
    ASSERT_NE(uv, nullptr) << "generated Uv support row is missing";
    EXPECT_EQ(uv->offset,
              offsetof(Vixen::RenderGraph::LightingConfigUpload, support) +
              offsetof(Vixen::RenderGraph::LightingConfigSupportRows, uv));
}
