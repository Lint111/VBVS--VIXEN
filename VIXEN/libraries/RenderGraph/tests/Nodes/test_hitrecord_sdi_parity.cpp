/**
 * @file test_hitrecord_sdi_parity.cpp
 * @brief The compiled raymarch payload must match the generated render-system type.
 */

#include <gtest/gtest.h>

#include "Generated/RenderSystems.g.h"
#include "SpirvReflector.h"
#include "SpirvReflectionData.h"
#include "ShaderStage.h"

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <vector>

#ifndef GLSL_RAYMARCH_SPV
#error "GLSL_RAYMARCH_SPV (path to compiled BodyInstanceRayMarch.spv) must be defined by CMake"
#endif

namespace {

std::vector<uint32_t> ReadSpirv(const char* path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    const std::streamsize size = file.tellg();
    if (size <= 0 || (size % 4) != 0) return {};
    std::vector<uint32_t> code(static_cast<std::size_t>(size) / 4);
    file.seekg(0);
    file.read(reinterpret_cast<char*>(code.data()), size);
    return code;
}

const ShaderManagement::SpirvStructMember* FindMember(
    const ShaderManagement::SpirvStructMember& parent,
    const char* name) {
    for (const auto& member : parent.members) {
        if (member.name == name) return &member;
    }
    return nullptr;
}

}  // namespace

TEST(HitRecordSdiParity, ReflectedLayoutMatchesGeneratedPayload) {
    using yeroket::render::FrameHitPayload;

    const auto spirv = ReadSpirv(GLSL_RAYMARCH_SPV);
    ASSERT_FALSE(spirv.empty()) << "Failed to read compiled SPIR-V at " << GLSL_RAYMARCH_SPV;

    ShaderManagement::SpirvReflector reflector;
    const auto reflection = reflector.ReflectStage(spirv, ShaderManagement::ShaderStage::Compute);
    ASSERT_NE(reflection, nullptr) << "SPIR-V reflection failed";

    const ShaderManagement::SpirvStructMember* hitRecords = nullptr;
    for (const auto& definition : reflection->structDefinitions) {
        for (const auto& member : definition.members) {
            if (member.name == "hitRecords") {
                hitRecords = &member;
                break;
            }
        }
        if (hitRecords) break;
    }
    ASSERT_NE(hitRecords, nullptr) << "reflection has no member 'hitRecords'";
    EXPECT_EQ(hitRecords->type.sizeInBytes, sizeof(FrameHitPayload));
    EXPECT_EQ(hitRecords->arrayStride, yeroket::render::kFrameHitPayloadStrideBytes);
    EXPECT_EQ(hitRecords->type.sizeInBytes, 96u);

    struct Field {
        const char* name;
        std::size_t generatedOffset;
    };
    const Field fields[] = {
        {"color", offsetof(FrameHitPayload, color)},
        {"roughness", offsetof(FrameHitPayload, roughness)},
        {"normal", offsetof(FrameHitPayload, normal)},
        {"emission", offsetof(FrameHitPayload, emission)},
        {"position", offsetof(FrameHitPayload, position)},
        {"shadowVisibility", offsetof(FrameHitPayload, shadowVisibility)},
    };
    for (const auto& field : fields) {
        const auto* reflected = FindMember(*hitRecords, field.name);
        ASSERT_NE(reflected, nullptr) << "shader payload is missing field '" << field.name << "'";
        EXPECT_EQ(reflected->offset, field.generatedOffset) << "offset drift on " << field.name;
    }
}
