#include <gtest/gtest.h>

// MSVC's <windows.h> (pulled in transitively via ShellOctreeGpu.h -> SdfBake.h
// -> GaiaVoxelWorld.h) defines min/max as macros, colliding with std::max in
// SdfRecipes.h — same class of pre-existing gap fixed in SdfRecipeEval.h and
// every other SVO test file's own top-of-file #undef guard.
#undef far
#undef near
#undef min
#undef max

#include "VoxelChannelFormat.h"
#include "RuntimeMaterialTable.h"
#include "ShellOctreeGpu.h"
#include <filesystem>
#include <fstream>
using namespace Vixen::SVO;
TEST(ChannelFormat, EnumValuesAreStable) {
    EXPECT_EQ(SEM_SDF,0u); EXPECT_EQ(SEM_COLOR,1u); EXPECT_EQ(SEM_ROUGHNESS,2u);
    EXPECT_EQ(SEM_DENSITY,6u);
    EXPECT_EQ(SEM_MATERIAL_ID,7u);
    EXPECT_EQ(SEM_EDGE_SMOOTHNESS,15u);
    EXPECT_EQ(SEM_COUNT,18u);
    EXPECT_EQ(FK_DISTANCE,1u); EXPECT_EQ(FK_DENSITY,2u);
    EXPECT_EQ(SemanticElemCount(SEM_COLOR),3u); EXPECT_EQ(SemanticElemCount(SEM_SDF),1u);
    EXPECT_EQ(SEM_EMISSION,5u);
    // Sampled Lighting Inc3 M3: emissive intensity is SCALAR (RGB tint deferred to spectral).
    EXPECT_EQ(SemanticElemCount(SEM_EMISSION),1u);
}

TEST(ChannelFormat, RuntimeMaterialVocabularyCarriesLayoutWithoutPackRows) {
    EXPECT_EQ(MAT_COUNT, 0u);
    ASSERT_EQ(kMaterialPackRowFieldCount, 4u);
    EXPECT_STREQ(kMaterialPackRowFieldNames[0], "id");
    EXPECT_STREQ(kMaterialPackRowFieldTypes[0], "NamespacedId");
    EXPECT_STREQ(kMaterialPackRowFieldNames[1], "color_hex");
    EXPECT_STREQ(kMaterialPackRowFieldTypes[1], "uint32");
    EXPECT_STREQ(kMaterialPackRowFieldNames[2], "default_edge_smoothness");
    EXPECT_STREQ(kMaterialPackRowFieldTypes[2], "uint8");
    EXPECT_STREQ(kMaterialPackRowFieldNames[3], "visibility");
    EXPECT_STREQ(kMaterialPackRowFieldTypes[3], "uint8");

    const MaterialPackRow row{"core.rock", 0xA5946Cu, 192u, 1u};
    const MaterialPaletteSpec spec = MaterialPaletteSpecFromPackRow(3u, row);
    EXPECT_EQ(spec.id, 3u);
    EXPECT_EQ(spec.srgbColor, 0xA5946Cu);
    EXPECT_EQ(spec.defaultEdgeSmoothness, 192u);
    EXPECT_EQ(spec.visibility, 1u);
    EXPECT_STREQ(spec.name, "core.rock");
    EXPECT_GT(spec.linearAlbedo[0], 0.0f);
}

TEST(ChannelFormat, RuntimeMaterialTableLoadsPackRowsInDeclarationOrder) {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "vixen-edmat2-material-table-test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "core", ec);
    ASSERT_FALSE(ec);
    {
    std::ofstream out(root / "core" / "materials.utdl");
        out << "namespace core { type: material\n"
               "{ id: hull_metal_major, color_hex: \"#2A3234\", default_edge_smoothness: 192, visibility: 1 }\n"
               "{ id: hull_metal_minor, color_hex: \"#D9DBDB\", default_edge_smoothness: 240, visibility: 0 }\n}\n";
    }
    std::filesystem::create_directories(root / "content", ec);
    {
        std::ofstream out(root / "content" / "content-ids.g.json");
        out << R"({"ids":["0","core:other","core:hull_metal_major","core:unused","core:hull_metal_minor"]})";
    }
    const RuntimeMaterialTable table = RuntimeMaterialTable::LoadFromPackRoot(root.string());
    ASSERT_TRUE(table.Loaded()) << table.Diagnostic();
    ASSERT_EQ(table.Rows().size(), 2u);
    EXPECT_EQ(table.RefFor("core:hull_metal_major"), 1u);
    EXPECT_EQ(table.RefFor("core:hull_metal_minor"), 2u);
    EXPECT_EQ(table.GlobalRefFor("core:hull_metal_major"), 3u);
    EXPECT_EQ(table.GlobalRefFor("core:hull_metal_minor"), 5u);
    EXPECT_EQ(table.RuntimeRefForGlobal(3u), 1u);
    EXPECT_EQ(table.RuntimeRefForGlobal(5u), 2u);
    EXPECT_EQ(table.Rows()[0].defaultEdgeSmoothness, 192u);

    std::vector<Recipe::SdfInstruction> instructions(2u);
    instructions[0].opCode = static_cast<std::uint8_t>(Recipe::SdfOpCode::MaterialRef);
    instructions[0].data[0] = 3.0f;
    instructions[1].opCode = static_cast<std::uint8_t>(Recipe::SdfOpCode::MaterialRef);
    instructions[1].data[0] = 5.0f;
    std::uint32_t defaultMaterial = 3u;
    std::string conversionError;
    ASSERT_TRUE(table.ConvertMaterialHandlesToRuntimeRows(instructions, defaultMaterial, conversionError))
        << conversionError;
    EXPECT_FLOAT_EQ(instructions[0].data[0], 1.0f);
    EXPECT_FLOAT_EQ(instructions[1].data[0], 2.0f);
    EXPECT_EQ(defaultMaterial, 1u);

    const auto gpuBytes = table.BuildGpuBuffer();
    ASSERT_EQ(gpuBytes.size(), 64u * sizeof(GPUMaterial));
    GPUMaterial major{};
    GPUMaterial minor{};
    std::memcpy(&major, gpuBytes.data() + sizeof(GPUMaterial), sizeof(major));
    std::memcpy(&minor, gpuBytes.data() + 2u * sizeof(GPUMaterial), sizeof(minor));
    for (std::size_t channel = 0u; channel < 3u; ++channel) {
        EXPECT_FLOAT_EQ(major.albedo[channel], table.Rows()[0].linearAlbedo[channel]);
        EXPECT_FLOAT_EQ(minor.albedo[channel], table.Rows()[1].linearAlbedo[channel]);
    }
    std::filesystem::remove_all(root, ec);
}

TEST(ChannelFormat, RuntimeMaterialTableUsesPackOrderWithoutFrozenContentIds) {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "vixen-edmat2-standalone-material-table-test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "core", ec);
    ASSERT_FALSE(ec);
    {
        std::ofstream out(root / "core" / "materials.utdl");
        out << "namespace core { type: material\n"
               "{ id: hull_metal_major, color_hex: \"#2A3234\", default_edge_smoothness: 24, visibility: 0 }\n"
               "{ id: emissive_trim, color_hex: \"#F3D7AD\", default_edge_smoothness: 96, visibility: 0 }\n}\n";
    }
    const RuntimeMaterialTable table = RuntimeMaterialTable::LoadFromPackRoot(root.string());
    ASSERT_TRUE(table.Loaded()) << table.Diagnostic();
    EXPECT_EQ(table.GlobalRefFor("core:hull_metal_major"), 1u);
    EXPECT_EQ(table.GlobalRefFor("core:emissive_trim"), 2u);
    EXPECT_EQ(table.RuntimeRefForGlobal(1u), 1u);
    EXPECT_EQ(table.RuntimeRefForGlobal(2u), 2u);
    std::filesystem::remove_all(root, ec);
}

TEST(ChannelFormat, OctreeConfigStillMatchesShaderStride) {
    EXPECT_EQ(sizeof(OctreeConfig), 432u);
}
