// test_uber_shader_splice.cpp — Lazy-Procedural-Delta-Baseline Inc0 M5 Task 11.
//
// Pure-CPU / host-side gate: proves SpliceProceduralRecipesIntoSource produces a
// well-formed BodyInstanceRayMarch.comp that compiles clean through the REAL production
// path (ShaderBundleBuilder, same AddIncludePath/preprocessing BuildRenderGraph.cpp uses —
// not a hand-composed minimal shader like the M4 parity gate). ShaderBundleBuilder::Build()
// only invokes glslang (device-agnostic); it never creates a Vulkan device or dispatches
// anything, so this runs on every machine, GPU or not. Does NOT prove pixel-identical
// rendering (that's the windowed live gate, handed off) — only that the spliced text is
// syntactically/semantically valid GLSL the compiler accepts.
#include <gtest/gtest.h>
#include <fstream>
#include <sstream>
#include <bit>
#include <limits>
#include <array>
#include <unordered_set>
#include <unordered_map>
#include <filesystem>
#include <cstdlib>
#include <string_view>
#include <spirv/unified1/spirv.hpp>
#include "ShaderCompiler.h"
#include "Recipe/UberShaderSplice.h"
#include "Recipe/RecipeParityCorpus.h"
#include "ShaderBundleBuilder.h"

#ifndef BODY_INSTANCE_RAYMARCH_COMP_PATH
#  error "BODY_INSTANCE_RAYMARCH_COMP_PATH must be defined via CMake compile_definitions"
#endif
#ifndef VIXEN_SHADERS_DIR
#  error "VIXEN_SHADERS_DIR must be defined via CMake compile_definitions"
#endif
#ifndef VIXEN_SVO_SHADERS_DIR
#  error "VIXEN_SVO_SHADERS_DIR must be defined via CMake compile_definitions"
#endif

using namespace Vixen::SVO;
using namespace Vixen::SVO::Recipe;

namespace {

std::string ReadFile(const std::string& path) {
    std::ifstream f(path);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::size_t CountOccurrences(const std::string& haystack, const std::string& needle) {
    std::size_t count = 0;
    std::size_t position = 0;
    while ((position = haystack.find(needle, position)) != std::string::npos) {
        ++count;
        position += needle.size();
    }
    return count;
}

// Keep the entire host byte-for-byte outside the two declared insertion points.
// Also check the output assignment so a black store fails even in an edited host.
bool NeutralShaderMatches(const std::string& source, const std::string& host, const CompiledRecipes& recipes) {
    constexpr std::string_view marker = "// VIXEN_UBER_RECIPE_SPLICE_MARKER";
    const auto version = host.find('\n', host.find("#version"));
    const auto at = host.find(marker);
    if (at == std::string::npos || version >= at) return false;
    const auto split = at + marker.size();
    return source.find("PAYLOAD_ALBEDO(hitRecords[slot]) = worldHit.color;") != std::string::npos &&
        source == host.substr(0, version+1) + recipes.requirements +
            host.substr(version+1, split-version-1) + "\n#define VIXEN_UBER_RECIPE_SPLICED 1\n" +
            recipes.functions + host.substr(split);
}

// Interned fields share one dispatch case. Each row retains its own operands.
void ExpectSharedFieldRoutes(const std::string& source, const RecipeRegistry& registry) {
    const auto ids = registry.Ids();
    ASSERT_FALSE(ids.empty());
    const auto compiled = CompileRecipes(registry);
    const auto word = [&](size_t i) { return std::bit_cast<uint32_t>(compiled.words.at(i)); };
    EXPECT_EQ(word(0), ids.size());
    EXPECT_EQ(CountOccurrences(source, "float sdfRecipe_"), 1u);
    EXPECT_EQ(CountOccurrences(source, "case " + std::to_string(ids.front()) +
        "u: return sdfRecipe_" + std::to_string(ids.front()) + "(p, params, selector(row+8u)"), 1u);
    const auto selectors = word(1);
    ASSERT_EQ(selectors + 2*ids.size(), compiled.words.size());
    for (size_t slot = 0; slot < ids.size(); ++slot) {
        const auto row = 2 + slot * (RecipeDirectoryStride+2);
        EXPECT_EQ(word(row), ids[slot]);
        EXPECT_EQ(word(row+1), ids.front());
        const auto base = compiled.Metadata(slot).operandBase;
        EXPECT_EQ(word(selectors+2*slot), 0u);
        EXPECT_EQ(word(selectors+2*slot+1), base);
        if (slot) EXPECT_GT(base, compiled.Metadata(slot-1).operandBase);
    }
}

SdfInstruction sphere(glm::vec3 c, float r) {
    SdfInstruction in{};
    in.opCode = (uint8_t)SdfOpCode::Sphere;
    in.data[0] = c.x; in.data[1] = c.y; in.data[2] = c.z;
    in.data[3] = r;
    return in;
}

SdfInstruction box(glm::vec3 he) {
    SdfInstruction in{};
    in.opCode = (uint8_t)SdfOpCode::Box;
    in.data[0] = he.x; in.data[1] = he.y; in.data[2] = he.z;
    return in;
}

SdfInstruction combine(SdfOpCode op, float k = 0.f) {
    SdfInstruction in{};
    in.opCode = (uint8_t)op;
    in.data[2] = k;
    return in;
}

SdfInstruction glyph(uint32_t index) {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(SdfOpCode::GlyphOutline);
    in.data[0] = std::bit_cast<float>(index);
    return in;
}

SdfInstruction materialRef(uint32_t materialId) {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(SdfOpCode::MaterialRef);
    in.data[0] = static_cast<float>(materialId);
    return in;
}

SdfInstruction attach() {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(SdfOpCode::Attach);
    return in;
}

SdfInstruction output(std::uint32_t channel) {
    SdfInstruction in{};
    in.opCode = static_cast<std::uint8_t>(SdfOpCode::Output);
    in.data[0] = static_cast<float>(channel);
    in.data[1] = 1.0f;
    return in;
}

// Builds a compiled ShaderBundleBuilder::BuildResult for the given source, mirroring
// BuildRenderGraph.cpp's own builder configuration (include paths, program name, pipeline
// type) so this test exercises the SAME preprocessing/compile path production does.
ShaderManagement::ShaderBundleBuilder::BuildResult CompileSource(const std::string& source) {
    ShaderManagement::ShaderBundleBuilder builder;
    builder.SetProgramName("BodyInstanceRayMarch_SpliceTest")
           .SetPipelineType(ShaderManagement::PipelineTypeConstraint::Compute)
           .SetTargetVulkanVersion(130)
           .SetTargetSpirvVersion(160)
           .AddIncludePath(VIXEN_SHADERS_DIR)
           .AddIncludePath(VIXEN_SVO_SHADERS_DIR)
           .AddStage(ShaderManagement::ShaderStage::Compute, source, "main");
    return builder.Build();
}

} // namespace

// --- Zero-registration case: source passes through unchanged, still compiles -------------

TEST(UberShaderSplice, ZeroRegistrationsLeavesSourceCompiling) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty()) << "could not read " << BODY_INSTANCE_RAYMARCH_COMP_PATH;

    RecipeRegistry emptyRegistry;
    const std::string spliced = SpliceProceduralRecipesIntoSource(raw, emptyRegistry);
    EXPECT_EQ(spliced, raw) << "zero-registration splice must be a byte-identical passthrough";

    auto result = CompileSource(spliced);
    EXPECT_TRUE(result.success) << result.errorMessage;
}

// --- Marker presence (drift-guard: fails loudly if the .comp anchor is ever removed) -----

TEST(UberShaderSplice, MarkerIsPresentInRealShaderSource) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());
    EXPECT_NE(raw.find("VIXEN_UBER_RECIPE_SPLICE_MARKER"), std::string::npos);
}

TEST(UberShaderSplice, SharedTraversalConsumersCompileTheSameRegisteredFields) {
    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry recipe{};
    recipe.bytecode = {sphere({0, 0, 0}, 1.0f)};
    ASSERT_EQ(registry.Register(100u, recipe), RecipeRegistry::RegisterResult::Ok);
    for (const char* shader : {"ShadowVisibilityWave.comp", "ShadowRayTrace.comp",
                              "DirectLighting.comp", "ProbeGather.comp", "HitAccumCellShade.comp"}) {
        SCOPED_TRACE(shader);
        const std::string raw = ReadFile(std::string(VIXEN_SHADERS_DIR)+"/"+shader);
        ASSERT_FALSE(raw.empty());
        const std::string spliced = SpliceProceduralRecipesIntoSource(raw, registry, nullptr);
        EXPECT_NE(spliced.find("sdfRecipe_100"), std::string::npos);
        EXPECT_NE(spliced.find("evalRecipeField"), std::string::npos);
        const auto result = CompileSource(spliced);
        EXPECT_TRUE(result.success) << result.errorMessage;
    }
}

// --- N=1 registered recipe: splice compiles, macro + generated functions present ---------

TEST(UberShaderSplice, SingleRegisteredRecipeCompiles) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry e{};
    e.bytecode = { sphere({64.f, 64.f, 64.f}, 5.f) };
    ASSERT_EQ(registry.Register(2u, e), RecipeRegistry::RegisterResult::Ok);

    const std::string spliced = SpliceProceduralRecipesIntoSource(raw, registry);
    EXPECT_NE(spliced.find("VIXEN_UBER_RECIPE_SPLICED"), std::string::npos);
    EXPECT_NE(spliced.find("sdfRecipe_2"), std::string::npos);
    EXPECT_NE(spliced.find("evalRecipeField"), std::string::npos);
    EXPECT_NE(spliced.find("getRecipeBoundSphere"), std::string::npos);

    auto result = CompileSource(spliced);
    EXPECT_TRUE(result.success) << result.errorMessage
        << "\n--- spliced source (first 4000 chars after marker) ---\n"
        << spliced.substr(spliced.find("VIXEN_UBER_RECIPE_SPLICE_MARKER"), 4000);
}

TEST(UberShaderSplice, NeutralRecipeEmitsOnlyGeometry) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({0.f, 0.f, 0.f}, 1.f)};
    ASSERT_EQ(registry.Register(2u, entry), RecipeRegistry::RegisterResult::Ok);

    const std::string spliced = SpliceProceduralRecipesIntoSource(raw, registry);
    EXPECT_EQ(spliced.find("EvalRecipeTape"), std::string::npos);
    EXPECT_NE(spliced.find("recipeWord("), std::string::npos);
    EXPECT_EQ(spliced.find("#define VIXEN_UBER_RECIPE_MATERIAL 1"), std::string::npos);
    EXPECT_TRUE(NeutralShaderMatches(spliced, raw, CompileRecipes(registry)));

    // A valid, compiling mutation that used to pass the feature checks.
    std::string black = spliced;
    constexpr std::string_view color = "worldHit.color";
    const auto hit = black.find(color, black.find("PAYLOAD_ALBEDO(hitRecords[slot])"));
    ASSERT_NE(hit, std::string::npos);
    black.replace(hit, color.size(), "vec3(0.0)");
    const auto result = CompileSource(black);
    ASSERT_TRUE(result.success) << result.errorMessage;
    EXPECT_FALSE(NeutralShaderMatches(black, raw, CompileRecipes(registry)));
}

TEST(UberShaderSplice, MaterialRecipeUsesParameterWordsAndCompiles) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({0.f, 0.f, 0.f}, 1.f), materialRef(2u), attach()};
    ASSERT_EQ(registry.Register(2u, entry), RecipeRegistry::RegisterResult::Ok);

    const std::string spliced = SpliceProceduralRecipesIntoSource(raw, registry);
    // R896: the splice only selects the variant (ahead of the static SceneBindings.glsl
    // include); it never prints a binding line of its own.
    const size_t definePos = spliced.find("#define VIXEN_UBER_RECIPE_MATERIAL 1");
    EXPECT_NE(definePos, std::string::npos);
    EXPECT_EQ(spliced.find("VIXEN_UBER_RECIPE_TAPE"), std::string::npos);  // R894: production never selects the tape variant
    const auto includePos = spliced.find("#include \"SceneBindings.glsl\"");
    ASSERT_NE(includePos, std::string::npos);
    EXPECT_LT(definePos, includePos);
    EXPECT_EQ(spliced.find("binding = 53"), std::string::npos);
    EXPECT_NE(spliced.find("recipeWord("), std::string::npos);
    const auto compiled = CompileRecipes(registry);
    const auto meta = compiled.Metadata(0);
    const auto width = std::size(entry.bytecode.front().data);
    ASSERT_EQ(meta.gridOffset, meta.operandBase + 1 + entry.bytecode.size() * width);
    ASSERT_EQ(meta.gridOffset, std::bit_cast<uint32_t>(compiled.words.at(1)));
    ASSERT_EQ(meta.gridOffset + 2u, compiled.words.size());
    EXPECT_EQ(std::bit_cast<uint32_t>(compiled.words.back()), meta.operandBase);
    EXPECT_EQ(static_cast<SdfOpCode>(registry.Get(2u)->bytecode.at(1).opCode), SdfOpCode::MaterialRef);
    for (size_t i = 0; i < entry.bytecode.size(); ++i)
        EXPECT_EQ(std::memcmp(&compiled.words.at(meta.operandBase + 1 + i * width),
                              entry.bytecode[i].data, sizeof(entry.bytecode[i].data)), 0);
    EXPECT_NE(spliced.find("recipeWord(recipeOperandBase + " + std::to_string(1 + width) + "u)"),
              std::string::npos) << compiled.functions;
    EXPECT_NE(compiled.fields.at(2u)->function.find("materialId = "), std::string::npos);
    const auto distance = spliced.find("float sdfDistance_2(");
    ASSERT_NE(distance, std::string::npos);
    const auto end = spliced.find('}', distance);
    ASSERT_NE(end, std::string::npos);
    const auto geometry = spliced.substr(distance, end - distance);
    EXPECT_EQ(geometry.find("materialId"), std::string::npos);
    EXPECT_EQ(geometry.find("emission"), std::string::npos);
    EXPECT_EQ(geometry.find("recipeWord(recipeOperandBase + " + std::to_string(1 + width) + "u)"),
              std::string::npos) << geometry;
    EXPECT_NE(spliced.find("case 2u: return sdfDistance_2("), std::string::npos);
    EXPECT_NE(spliced.find("case 2u: return sdfRecipe_2("), std::string::npos);
    const auto result = CompileSource(spliced);
    ASSERT_TRUE(result.success) << result.errorMessage;
    // The CPU/editor witness remains available, but the GPU material variant must not expose
    // a recipe tape binding or a tape operand read.
    EXPECT_EQ(spliced.find("recipeTape"), std::string::npos);
    EXPECT_EQ(spliced.find("TAPE_OPERANDS"), std::string::npos);
    ASSERT_TRUE(result.bundle && result.bundle->reflectionData);
    const auto& bindings = result.bundle->reflectionData->descriptorSets;
    for (const auto& [set, list] : bindings) {
        for (const auto& b : list) {
            EXPECT_NE(b.name, "RecipeTapeBuffer");
        }
    }
}

TEST(UberShaderSplice, PlacementIsPartOfTheSameClosedField) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({0.f, 0.f, 0.f}, 2.f)};
    SdfInstruction place{};
    place.opCode = static_cast<std::uint8_t>(SdfOpCode::Transform);
    place.data[0] = 2.0f;
    place.data[7] = 1.0f;
    std::fill_n(place.data + 8, 4, 1.0f);
    SdfInstruction element{};
    element.opCode = static_cast<std::uint8_t>(SdfOpCode::Cylinder);
    element.data[0] = 0.5f;
    element.data[1] = 1.0f;
    SdfInstruction restore{};
    restore.opCode = static_cast<std::uint8_t>(SdfOpCode::RestorePos);
    entry.planProgram = {place, element, restore};
    entry.boundCenter = glm::vec3(0.0f);
    entry.boundRadius = 2.0f;
    ASSERT_EQ(registry.Register(3771822081u, entry), RecipeRegistry::RegisterResult::Ok);

    const auto spliced = SpliceProceduralRecipesIntoSource(raw, registry);
    EXPECT_EQ(spliced.find("VIXEN_UBER_RECIPE_TAPE"), std::string::npos);
    EXPECT_EQ(spliced.find("RecipeTapePositionStackBuffer"), std::string::npos);
    EXPECT_EQ(spliced.find("RecipeTapeEval"), std::string::npos);
    EXPECT_EQ(spliced.find("EvalRecipeTape("), std::string::npos);
    EXPECT_NE(spliced.find("SdfCore_Transform("), std::string::npos);
    EXPECT_NE(spliced.find("SdfCore_Cylinder("), std::string::npos);
    EXPECT_NE(spliced.find("SdfCore_Union("), std::string::npos);
    const auto field = CompileRecipes(registry).fields.at(3771822081u)->function;
    const auto transform = field.find("SdfCore_Transform(");
    const auto cylinder = field.find("SdfCore_Cylinder(");
    const auto join = field.find("SdfCore_Union(");
    EXPECT_LT(transform, cylinder);
    EXPECT_LT(cylinder, join);
    EXPECT_NE(join, std::string::npos);
    const auto result = CompileSource(spliced);
    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_TRUE(result.bundle && result.bundle->reflectionData);
    for (const auto& [set, list] : result.bundle->reflectionData->descriptorSets)
        for (const auto& binding : list) {
            EXPECT_NE(binding.name, "RecipeTapeBuffer");
            EXPECT_NE(binding.name, "RecipeMetaBuffer");
        }
}

TEST(UberShaderSplice, PlanDataAndTopologyHaveDistinctInvalidations) {
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({0, 0, 0}, 1)};
    entry.planProgram = {sphere({3, 0, 0}, 1), materialRef(2), attach()};
    entry.planLayerOp = 1;
    entry.planBlendRadius = 0.2f;
    const auto compile = [&] {
        RecipeRegistry registry;
        EXPECT_EQ(registry.Register(4, entry), RecipeRegistry::RegisterResult::Ok);
        return CompileRecipes(registry);
    };
    auto first = compile();
    const std::array<glm::vec3,4> points{{{0,0,0}, {3,0,0}, {4,0,0}, {5,0,0}}};
    const auto cpu = EvaluateRecipe4(DrawnProgram(entry), points);
    ASSERT_EQ(cpu.status, YK_RECIPE_OK) << cpu.diagnostic;
    EXPECT_FLOAT_EQ(cpu.distances[1], -1);
    EXPECT_FLOAT_EQ(cpu.distances[2], 0);
    EXPECT_FLOAT_EQ(cpu.distances[3], 1);
    EXPECT_NE(first.functions.find("SdfCore_SmoothUnion("), std::string::npos);
    EXPECT_NE(first.functions.find("materialId = "), std::string::npos);
    entry.planBlendRadius = 0.4f;
    entry.defaultMaterialId = 5;
    entry.planProgram.front().data[3] = 2;
    const auto changed = compile();
    EXPECT_EQ(first.functions, changed.functions);
    EXPECT_NE(first.words, changed.words);
    entry.planLayerOp = 2;
    EXPECT_NE(compile().functions, changed.functions);
    for (uint8_t invalid : {4, 255}) { // Provide has no binary field operator.
        entry.planLayerOp = invalid;
        EXPECT_THROW((void)DrawnProgram(entry), std::runtime_error);
        RecipeRegistry rejected;
        EXPECT_EQ(rejected.Register(4, entry), RecipeRegistry::RegisterResult::BadOpCode);
        EXPECT_TRUE(rejected.Ids().empty());
    }
}

TEST(UberShaderSplice, ElevenPlacementsStayUnrolledAcrossColdAndWarmBuilds) {
    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({0, 0, 0}, 2)};
    for (int i = 0; i < 11; ++i) {
        SdfInstruction place{};
        place.opCode = static_cast<uint8_t>(SdfOpCode::Transform);
        place.data[0] = static_cast<float>(i);
        place.data[7] = 1;
        std::fill_n(place.data + 8, 4, 1.0f);
        SdfInstruction restore{};
        restore.opCode = static_cast<uint8_t>(SdfOpCode::RestorePos);
        entry.planProgram.insert(entry.planProgram.end(), {place, sphere({0,0,0}, 1), restore});
        if (i) entry.planProgram.push_back(combine(SdfOpCode::Union));
    }
    ASSERT_EQ(entry.planProgram.size(), 43u);
    ASSERT_EQ(registry.Register(9, entry), RecipeRegistry::RegisterResult::Ok);
    const auto cold = CompileRecipes(registry);
    const auto warm = CompileRecipes(registry, false, cold.fields);
    ASSERT_EQ(cold.fields.at(9), warm.fields.at(9));
    EXPECT_NE(cold.requirements.find("YK_RECIPE_NEEDS_SdfCore_Sphere "), std::string::npos);
    EXPECT_EQ(cold.requirements.find("YK_RECIPE_NEEDS_SdfCore_Cylinder "), std::string::npos);
    EXPECT_EQ(cold.functions, warm.functions);
    EXPECT_EQ(cold.words, warm.words);
    // The module also contains an unrelated union in the live edit evaluator.
    // Check the actual lowered field and require its fixed selector on both builds.
    const auto& field = *cold.fields.at(9);
    EXPECT_TRUE(field.edit.empty());
    EXPECT_EQ(CountOccurrences(field.function, "SdfCore_Transform("), 11u);
    EXPECT_EQ(CountOccurrences(field.function, "SdfCore_Union("), 11u);
    EXPECT_EQ(field.function.find("editedField("), std::string::npos);
    EXPECT_EQ(cold.functions.find("Tape"), std::string::npos);
    for (const char* shader : {"BodyInstanceRayMarch.comp", "ShadowVisibilityWave.comp", "ShadowRayTrace.comp", "ProbeGather.comp"}) {
        const auto raw = ReadFile(std::string(VIXEN_SHADERS_DIR) + "/" + shader);
        const auto source = SpliceProceduralRecipesIntoSource(raw, registry);
        for (int pass = 0; pass < 2; ++pass) {
            const auto result = CompileSource(source);
            ASSERT_TRUE(result.success) << shader << result.errorMessage;
        }
    }
}

TEST(UberShaderSplice, MaterialOutputSemanticSelectsMaterialVariant) {
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({0.f, 0.f, 0.f}, 1.0f),
                      output(RecipeMaterialSidecarChannelFor(SEM_MATERIAL_ID))};
    EXPECT_TRUE(RecipeRequiresMaterialVariant(&entry))
        << "an Output(MaterialId) instruction must select the carry-capable field/tape variant";
}

TEST(UberShaderSplice, OutputSlotMapsToMaterialStorageSpec) {
    EXPECT_EQ(RecipeOutputInstructionChannelFor(SEM_MATERIAL_ID),
              RecipeOutputSlotFor(SEM_MATERIAL_ID));
    const auto* material = FindRecipeOutputChannelForDescriptor(
        RecipeOutputInstructionChannelFor(SEM_MATERIAL_ID));
    ASSERT_NE(material, nullptr);
    EXPECT_EQ(material->semantic, SEM_MATERIAL_ID);
    const auto* sidecar = FindRecipeOutputChannelForDescriptor(
        RecipeMaterialSidecarChannelFor(SEM_MATERIAL_ID), true);
    ASSERT_NE(sidecar, nullptr);
    EXPECT_EQ(sidecar->semantic, SEM_MATERIAL_ID);

    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({0.f, 0.f, 0.f}, 1.0f), output(RecipeOutputSlotFor(SEM_MATERIAL_ID))};
    ASSERT_EQ(registry.Register(2u, entry), RecipeRegistry::RegisterResult::Ok);
    EXPECT_FALSE(RecipeRequiresMaterialVariant(registry.Get(2u)));
}

// T-2895: the shared SdfTraceProbe.glsl contract must compile into the real march shader when
// a harness defines VIXEN_SDF_TRACE_PROBE, and must add nothing when it does not.
TEST(UberShaderSplice, SdfTraceProbeCompilesWhenEnabled) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry e{};
    e.bytecode = { sphere({64.f, 64.f, 64.f}, 5.f) };
    ASSERT_EQ(registry.Register(2u, e), RecipeRegistry::RegisterResult::Ok);
    std::string spliced = SpliceProceduralRecipesIntoSource(raw, registry);

    const size_t versionEnd = spliced.find('\n');
    ASSERT_NE(versionEnd, std::string::npos);
    std::string probed = spliced;
    probed.insert(versionEnd + 1, "#define VIXEN_SDF_TRACE_PROBE 1\n");

    auto withProbe = CompileSource(probed);
    EXPECT_TRUE(withProbe.success) << withProbe.errorMessage;
    auto withoutProbe = CompileSource(spliced);
    EXPECT_TRUE(withoutProbe.success) << withoutProbe.errorMessage;
}

TEST(UberShaderSplice, PlacementGlyphUsesTheRegistryIndexAndRejectsMissingRows) {
    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry first{};
    first.bytecode = {glyph(0)};
    first.glyphInstances.emplace_back();
    ASSERT_EQ(registry.Register(20, first), RecipeRegistry::RegisterResult::Ok);
    RecipeRegistry::RecipeEntry placed{};
    placed.bytecode = {sphere({0,0,0}, 1)};
    placed.planProgram = {glyph(0)};
    EXPECT_EQ(registry.Register(23, placed), RecipeRegistry::RegisterResult::InvalidGlyphIndex);
    placed.glyphInstances.emplace_back();
    placed.glyphInstances.front().SegmentCount = 1;
    ASSERT_EQ(registry.Register(23, placed), RecipeRegistry::RegisterResult::Ok);
    EXPECT_EQ(std::bit_cast<uint32_t>(registry.Get(23)->planProgram.front().data[0]), 1u);
}

TEST(UberShaderSplice, SharedGlyphRowsUseOneDeduplicatedRuntimeBuffer) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    for (uint32_t recipeId = 100; recipeId < 103; ++recipeId) {
        RecipeRegistry::RecipeEntry entry{};
        entry.bytecode = {glyph(/*localIndex=*/0)};
        entry.glyphInstances.emplace_back();
        if (recipeId == 102)
            entry.glyphInstances.back().SegmentCount = 1U;
        ASSERT_EQ(registry.Register(recipeId, entry), RecipeRegistry::RegisterResult::Ok);
    }

    std::vector<float> occupancy;
    std::vector<Yeroket::Sdf::Kernels::GlyphOutlineInstance> glyphRows;
    const std::string spliced = SpliceProceduralRecipesIntoSource(
        raw, registry, &occupancy, &glyphRows);

    ASSERT_EQ(glyphRows.size(), 2u);
    EXPECT_EQ(registry.GlyphOutlineBytes(), 2u * sizeof(Yeroket::Sdf::Kernels::GlyphOutlineInstance));
    constexpr std::size_t legacyBytes = 3u * sizeof(Yeroket::Sdf::Kernels::GlyphOutlineInstance);
    EXPECT_LT(registry.GlyphOutlineBytes(), legacyBytes);
    EXPECT_EQ(CountOccurrences(spliced, "SdfCore_GlyphOutlineBounded(p, floatBitsToUint(recipeWord("), 1u);
    ExpectSharedFieldRoutes(spliced, registry);
    auto compiled = CompileRecipes(registry);
    for (size_t slot = 0; slot < 3; ++slot) {
        const auto operand = compiled.Metadata(slot).operandBase + 1;
        EXPECT_EQ(std::bit_cast<uint32_t>(compiled.words.at(operand)), slot == 2 ? 1u : 0u);
    }
    EXPECT_EQ(spliced.find("GlyphOutlineInstance glyphOutlineInstances["), std::string::npos)
        << "glyph outlines must not be emitted as shader-local arrays";

    const auto result = CompileSource(spliced);
    EXPECT_TRUE(result.success) << result.errorMessage;
}

// --- N=10 registered recipes: proves the switch scales + the N=3/N=10 measurement scene
// wiring (Task 11's scope-refinement measurement) compiles at both scale points -----------

TEST(UberShaderSplice, TenRegisteredRecipesCompile) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    for (uint32_t i = 2; i < 12; ++i) {
        RecipeRegistry::RecipeEntry e{};
        // Mix leaf + CSG + Round so the corpus isn't ten copies of the same emitted body.
        e.bytecode = {
            box(glm::vec3(2.f + 0.1f * i, 2.f, 2.f)),
            sphere(glm::vec3(float(i), 0.f, 0.f), 1.5f),
            combine(SdfOpCode::SmoothUnion, 0.15f),
        };
        ASSERT_EQ(registry.Register(i, e), RecipeRegistry::RegisterResult::Ok) << "id=" << i;
    }
    ASSERT_EQ(registry.Ids().size(), 10u);

    const std::string spliced = SpliceProceduralRecipesIntoSource(raw, registry);
    ExpectSharedFieldRoutes(spliced, registry);
    auto result = CompileSource(spliced);
    EXPECT_TRUE(result.success) << result.errorMessage;
}

// --- Mixing legacy ids (0/1) with registry ids (>=2) — the two paths coexist -------------

TEST(UberShaderSplice, LegacyAndRegistryRecipesCoexist) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry e{};
    e.bytecode = { sphere({0.f, 0.f, 0.f}, 3.f) };
    ASSERT_EQ(registry.Register(2u, e), RecipeRegistry::RegisterResult::Ok);

    const std::string spliced = SpliceProceduralRecipesIntoSource(raw, registry);
    // Built-in and registered fields link the same generated solver.
    EXPECT_NE(spliced.find("sdfRecipe_2("), std::string::npos);
    EXPECT_NE(spliced.find("#include \"SceneBindings.glsl\""), std::string::npos);

    auto result = CompileSource(spliced);
    EXPECT_TRUE(result.success) << result.errorMessage;
}

// --- Recipe-Diversity-Stress-Scene Inc6 M2 repro: N=100 DeclarePosition-using recipes -----
// Isolates the live-app crash (VIXEN.exe exits 1, no exception logged, during
// BodyInstanceRayMarch.comp's Compute-stage compile) from the rest of the app, using the
// SAME production compile path (ShaderBundleBuilder) this file's other tests already use.
TEST(UberShaderSplice, OneHundredDeclarePositionRecipesCompile) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    for (uint32_t i = 2; i < 102; ++i) {
        SdfInstruction readPos{}; readPos.opCode = (uint8_t)SdfOpCode::ReadParamFloat3;
        readPos.paramMask = 1; readPos.data[0] = 0.0f;
        SdfInstruction declarePos{}; declarePos.opCode = (uint8_t)SdfOpCode::DeclarePosition;

        RecipeRegistry::RecipeEntry e{};
        e.bytecode = {
            readPos, declarePos,
            box(glm::vec3(2.f + 0.1f * i, 2.f, 2.f)),
            sphere(glm::vec3(float(i % 10), 0.f, 0.f), 1.5f),
            combine(SdfOpCode::SmoothUnion, 0.15f),
        };
        e.boundCenter = glm::vec3(float(i), 64.f, 64.f);
        e.boundRadius = 12.0f;
        ASSERT_EQ(registry.Register(i, e), RecipeRegistry::RegisterResult::Ok) << "id=" << i;
    }
    ASSERT_EQ(registry.Ids().size(), 100u);

    const std::string spliced = SpliceProceduralRecipesIntoSource(raw, registry);
    ExpectSharedFieldRoutes(spliced, registry);
    auto result = CompileSource(spliced);
    EXPECT_TRUE(result.success) << result.errorMessage;
}

// --- Marker-missing input throws (rather than silently producing a stale shader) ---------

TEST(UberShaderSplice, MissingMarkerThrows) {
    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry e{};
    e.bytecode = { sphere({0,0,0}, 1.f) };
    registry.Register(2u, e);

    EXPECT_THROW(
        SpliceProceduralRecipesIntoSource("#version 460\nvoid main() {}\n", registry),
        std::runtime_error);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

TEST(UberShaderSplice, BoundsAndOccupancyKeepAuthoredBits) {
    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere(glm::vec3(0.0f), 0.5f)};
    entry.boundCenter = {1.23456789e-12f, std::bit_cast<float>(0x00000001u), -0.0f};
    entry.boundRadius = 0.123456789f;
    entry.stepRelaxation = 1.0f / 3.0f;
    entry.occupancyGridDim = 1;
    entry.occupancyGridValues = {0.0f};
    entry.occupancyGridAabbMin = entry.boundCenter;
    entry.occupancyGridCellSize = 1.23456789e-12f;
    ASSERT_EQ(registry.Register(2, entry), RecipeRegistry::RegisterResult::Ok);
    const auto compiled = CompileRecipes(registry);
    auto meta = compiled.Metadata(0);
    EXPECT_EQ(std::memcmp(meta.boundCenter, &entry.boundCenter, sizeof meta.boundCenter), 0);
    EXPECT_EQ(std::memcmp(meta.gridAabbMin, &entry.occupancyGridAabbMin, sizeof meta.gridAabbMin), 0);
    EXPECT_EQ(meta.boundRadius, entry.boundRadius);
    EXPECT_EQ(meta.stepRelaxation, entry.stepRelaxation);
    EXPECT_EQ(meta.gridCellSize, entry.occupancyGridCellSize);
}

TEST(UberShaderSplice, FirstValueEditPreservesGeneratedSource) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());
    RecipeRegistry before;
    RecipeRegistry changed;
    RecipeRegistry::RecipeEntry first{};
    first.bytecode = {sphere({0.f, 0.f, 0.f}, 1.f)};
    ASSERT_EQ(before.Register(9u, first), RecipeRegistry::RegisterResult::Ok);
    auto second = first;
    second.bytecode.front().data[0] = 4.0f;
    ASSERT_EQ(changed.Register(9u, second), RecipeRegistry::RegisterResult::Ok);
    const auto sourceBefore = SpliceProceduralRecipesIntoSource(raw, before);
    const auto sourceChanged = SpliceProceduralRecipesIntoSource(raw, changed);
    EXPECT_EQ(sourceBefore, sourceChanged);
    const auto original = CompileRecipes(before);
    const auto edited = CompileRecipes(changed);
    const auto delta = ChangedRecipeWords(original.words, edited.words);
    ASSERT_EQ(delta.size(), 1u);
    EXPECT_EQ(delta.data(), edited.words.data() + edited.Metadata(0).operandBase + 1);
    EXPECT_EQ(delta.front(), 4.f);
}

TEST(UberShaderSplice, GridOffsetsAddressTheSameGeneration) {
    RecipeRegistry registry;
    for (uint32_t id : {2u, 3u, 4u}) {
        RecipeRegistry::RecipeEntry entry{};
        entry.bytecode = {sphere(glm::vec3(0.0f), 0.5f + 0.1f * static_cast<float>(id))};
        entry.occupancyGridDim = 1;
        entry.occupancyGridValues = {static_cast<float>(id)};
        entry.occupancyGridCellSize = 1.0f;
        ASSERT_EQ(registry.Register(id, entry), RecipeRegistry::RegisterResult::Ok);
    }
    const auto compiled = CompileRecipes(registry);
    ExpectSharedFieldRoutes(compiled.functions, registry);
    for (uint32_t slot = 0; slot < 3; ++slot) {
        const auto meta = compiled.Metadata(slot);
        EXPECT_EQ(meta.gridDim, 1u);
        ASSERT_LT(meta.gridOffset, compiled.words.size());
        EXPECT_EQ(compiled.words[meta.gridOffset], float(slot + 2));
    }
}

TEST(UberShaderSplice, InputCountCoversPlacedCopiesAndSurvivesCachedLowering) {
    using namespace Vixen::SVO::Recipe::ParityCorpus;
    const auto reading = [](int index) {
        return std::vector<SdfInstruction>{readParamOp(index),
            ParityCorpus::sphere(glm::vec3(0.f), 0.5f), mathMaxOp()};
    };
    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry;
    entry.bytecode = reading(4);
    entry.planProgram = reading(7);
    entry.parameterValues.resize(8);
    ASSERT_EQ(registry.Register(17, entry), RecipeRegistry::RegisterResult::Ok);
    auto first = CompileRecipes(registry, true);
    ASSERT_EQ(first.fields.at(17)->parameterCount, 8u);
    EXPECT_NE(first.functions.find("recipeParameters[params + 7u]"), std::string::npos);
    const auto cached = CompileRecipes(registry, true, first.fields);
    EXPECT_EQ(cached.fields.at(17), first.fields.at(17));
    EXPECT_EQ(cached.fields.at(17)->parameterCount, 8u);
}

// R485: validate the compiled representation, rather than parsing text with a CPU parser.
TEST(UberShaderSplice, AuthoredBinary32WordsSurviveGlslCompilation) {
    constexpr std::array<std::uint32_t, 14> words{
        0x00000000u, 0x80000000u, 0x00000001u, 0x007fffffu, 0x00800000u,
        0x80000001u, 0x3dcccccdu, 0x3eaaaaabu, 0x3dfcd6eau, 0x2badbcfcu,
        0x3f800001u, 0xbf800001u, 0x7f7fffffu, 0xff7fffffu};
    std::string source = "#version 450\nlayout(local_size_x=1) in;\n"
        "layout(set=0,binding=0,std430) buffer Output { float values[]; };\n";
    for (std::size_t i = 0; i < words.size(); ++i) {
        SdfInstruction instruction{};
        instruction.opCode = static_cast<std::uint8_t>(SdfOpCode::PushParam);
        instruction.data[0] = std::bit_cast<float>(words[i]);
        source += RecipeGpuField(&instruction, 1, static_cast<std::uint32_t>(i));
    }
    source += "void main() { uint params = 0u;\n";
    for (std::size_t i = 0; i < words.size(); ++i)
        source += "values[" + std::to_string(i) + "] = sdfRecipe_" + std::to_string(i)
            + "(vec3(0.0), params);\n";
    source += "}\n";
    ShaderManagement::ShaderCompiler compiler;
    for (bool optimize : {false, true}) {
        ShaderManagement::CompilationOptions options;
        options.optimizePerformance = optimize;
        const auto compiled = compiler.Compile(ShaderManagement::ShaderStage::Compute, source, "main", options);
        ASSERT_TRUE(compiled.success) << compiled.GetFullLog();
        std::unordered_set<std::uint32_t> floatTypes, constants;
        std::unordered_map<std::uint32_t, std::uint32_t> integerConstants;
        std::unordered_set<std::uint32_t> uintTypes;
        for (std::size_t i = 5; i < compiled.spirv.size();) {
            const std::uint32_t instruction = compiled.spirv[i];
            const auto opcode = static_cast<spv::Op>(instruction & 0xffffu);
            const std::size_t length = instruction >> 16;
            ASSERT_GT(length, 0u);
            ASSERT_LE(i + length, compiled.spirv.size());
            if (opcode == spv::OpTypeFloat && compiled.spirv[i + 2] == 32u)
                floatTypes.insert(compiled.spirv[i + 1]);
            if (opcode == spv::OpTypeInt && compiled.spirv[i + 2] == 32u && compiled.spirv[i + 3] == 0u)
                uintTypes.insert(compiled.spirv[i + 1]);
            if (opcode == spv::OpConstant && length == 4) {
                if (floatTypes.contains(compiled.spirv[i + 1])) constants.insert(compiled.spirv[i + 3]);
                if (uintTypes.contains(compiled.spirv[i + 1]))
                    integerConstants[compiled.spirv[i + 2]] = compiled.spirv[i + 3];
            }
            if (opcode == spv::OpBitcast && length == 4 && floatTypes.contains(compiled.spirv[i + 1])) {
                const auto value = integerConstants.find(compiled.spirv[i + 3]);
                if (value != integerConstants.end()) constants.insert(value->second);
            }
            i += length;
        }
        for (const auto word : words)
            EXPECT_TRUE(constants.contains(word)) << "missing authored word " << std::hex << word
                << " optimize=" << optimize;
    }
}

TEST(UberShaderSplice, DISABLED_CompileDiagnosticShaderDirectory) {
    const char* directory = std::getenv("BOUNDSCORE_DIAGNOSTIC_SHADER_DIR");
    ASSERT_NE(directory, nullptr) << "set BOUNDSCORE_DIAGNOSTIC_SHADER_DIR to a directory of .comp files (ctest UberShaderSplice.DiagnosticShaderDirectory declares a scratch fixture)";
    ShaderManagement::ShaderCompiler compiler;
    ShaderManagement::CompilationOptions options;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.path().extension() != ".comp") continue;
        const auto compiled = compiler.Compile(ShaderManagement::ShaderStage::Compute,
            ReadFile(entry.path().string()), "main", options);
        ASSERT_TRUE(compiled.success) << entry.path() << "\n" << compiled.GetFullLog();
        auto output = entry.path(); output.replace_extension(".spv");
        std::ofstream stream(output, std::ios::binary);
        stream.write(reinterpret_cast<const char*>(compiled.spirv.data()), compiled.spirv.size() * 4);
        ASSERT_TRUE(stream.good()) << output;
    }
}

TEST(UberShaderSplice, ClosedUnionCallsKeepSmoothGroupsAndShareEditedPrograms) {
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({-6, 0, 0}, 1), sphere({-2, 0, 0}, 1), combine(SdfOpCode::Union),
        sphere({2, 0, 0}, 1), sphere({4, 0, 0}, 1), combine(SdfOpCode::SmoothUnion, .4f),
        combine(SdfOpCode::Union)};
    RecipeRegistry registry;
    ASSERT_EQ(registry.Register(7, entry), RecipeRegistry::RegisterResult::Ok);
    entry.bytecode[3].data[0] = 8;
    ASSERT_EQ(registry.Register(8, entry), RecipeRegistry::RegisterResult::Ok);
    const auto compiled = CompileRecipes(registry, true);
    const auto& calls = compiled.fields.at(7)->calls;
    ASSERT_EQ(calls.size(), 3u);
    EXPECT_EQ(calls[2].begin, 3u);
    EXPECT_EQ(calls[2].end, 6u);
    EXPECT_LT(calls[2].low.x, 0.9f);
    EXPECT_GT(calls[2].high.x, 5.1f);
    EXPECT_GT(compiled.fields.at(8)->calls[2].high.x, 9.1f);
    EXPECT_EQ(compiled.fields.at(7)->function, compiled.fields.at(8)->function);
    EXPECT_EQ(CountOccurrences(compiled.functions, "if (!recipeExcluded("), 2u);
    const auto row = compiled.Metadata(0);
    const auto cert = row.operandBase + 1 + entry.bytecode.size() * std::size(entry.bytecode[0].data);
    EXPECT_EQ(compiled.words.at(cert), calls[1].low.x);
    EXPECT_EQ(compiled.words.at(cert + 7 + 3), calls[2].high.x);
    for (const char* shader : {"BodyInstanceRayMarch.comp", "ShadowVisibilityWave.comp", "ProbeGather.comp"}) {
        const auto raw = ReadFile(std::string(VIXEN_SHADERS_DIR) + "/" + shader);
        const auto result = CompileSource(SpliceProceduralRecipesIntoSource(raw, registry));
        ASSERT_TRUE(result.success) << shader << result.errorMessage;
    }
    auto composite = SpliceProceduralRecipesIntoSource(ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH), compiled);
    composite.insert(composite.find('\n') + 1, "#define VIXEN_REGIME3_COMPOSITE 1\n");
    const auto result = CompileSource(composite);
    ASSERT_TRUE(result.success) << result.errorMessage;
    entry.bytecode[0].paramMask = 1;
    EXPECT_TRUE(RecipeCalls(entry.bytecode).empty());
    entry.bytecode[0].paramMask = 0;
    entry.bytecode.back() = combine(SdfOpCode::Subtract);
    EXPECT_TRUE(RecipeCalls(entry.bytecode).empty());
}

TEST(UberShaderSplice, CrossingSphereProofLimitOnlyChangesData) {
    const auto compile = [](float x, const RecipeFieldCache& previous = {}) {
        RecipeRegistry registry;
        RecipeRegistry::RecipeEntry entry{};
        entry.bytecode = {sphere({0,0,0}, 1), sphere({x,0,0}, 1), combine(SdfOpCode::Union)};
        entry.boundRadius = 1100;
        EXPECT_EQ(registry.Register(7, entry), RecipeRegistry::RegisterResult::Ok);
        return CompileRecipes(registry, false, previous);
    };
    const auto first = compile(1024);
    const auto edited = compile(1025, first.fields);
    const auto restored = compile(1024, edited.fields);
    ASSERT_TRUE(first.SameCode(edited));
    EXPECT_TRUE(first.SameCode(compile(1025)));
    EXPECT_TRUE(first.SameCode(restored));
    EXPECT_EQ(first.words, restored.words);
    EXPECT_NE(first.words, edited.words);
    EXPECT_EQ(first.words.size(), edited.words.size());
}

TEST(UberShaderSplice, ValueEditsKeepUnionCodeAndOperandLayoutByteIdentical) {
    const auto join = combine(SdfOpCode::Union);
    const auto unit = sphere({0, 0, 0}, 1);
    const auto compile = [](const std::vector<SdfInstruction>& program, bool material,
                            const RecipeFieldCache& cache = {}) {
        RecipeRegistry registry;
        RecipeRegistry::RecipeEntry entry{};
        entry.bytecode = program;
        entry.boundRadius = 4096;
        EXPECT_EQ(registry.Register(7, entry), RecipeRegistry::RegisterResult::Ok);
        return CompileRecipes(registry, material, cache);
    };
    const auto sweep = [&](std::vector<SdfInstruction> program) {
        for (bool material : {false, true}) {
            SCOPED_TRACE(material);
            const auto original = compile(program, material);
            ASSERT_NE(original.functions.find("sdfCall_"), std::string::npos);
            for (size_t i = 0; i < program.size(); ++i) {
                SCOPED_TRACE(i);
                for (float& word : program[i].data) {
                    SCOPED_TRACE(&word - program[i].data);
                    const float initial = word;
                    for (float value : {-1025.f, -1024.f, -1.f, 0.f, 1.e-5f, 1.e-4f,
                                        1000.f, 1024.f, 1025.f, std::numeric_limits<float>::infinity(),
                                        std::numeric_limits<float>::quiet_NaN()}) {
                        if (value == initial) continue;
                        SCOPED_TRACE(value);
                        word = value;
                        const auto edited = compile(program, material, original.fields);
                        ASSERT_EQ(original.functions, edited.functions);
                        ASSERT_EQ(original.requirements, edited.requirements);
                        ASSERT_TRUE(original.SameCode(edited));
                        ASSERT_EQ(original.words.size(), edited.words.size());
                        ASSERT_FALSE(ChangedRecipeWords(original.words, edited.words).empty());
                    }
                    word = initial;
                }
            }
        }
    };
    sweep({unit, sphere({1024, 0, 0}, 1), join});
    auto box = combine(SdfOpCode::RoundedBox);
    std::fill_n(box.data, 3, 1.f);
    auto ellipsoid = box;
    ellipsoid.opCode = static_cast<uint8_t>(SdfOpCode::Ellipsoid);
    sweep({unit, box, ellipsoid, combine(SdfOpCode::SmoothUnion, .5f), join});
}

TEST(UberShaderSplice, ADeclaredDefaultMaterialCanCrossZeroWithoutChangingCode) {
    const auto compile = [](uint32_t material, const RecipeFieldCache& previous = {}) {
        RecipeRegistry registry;
        RecipeRegistry::RecipeEntry entry{};
        entry.bytecode = {sphere({}, 1)};
        entry.defaultMaterialId = material;
        EXPECT_EQ(registry.Register(7, entry), RecipeRegistry::RegisterResult::Ok);
        return CompileRecipes(registry, false, previous);
    };
    const auto neutral = compile(0);
    const auto painted = compile(5, neutral.fields);
    EXPECT_TRUE(neutral.SameCode(painted));
    EXPECT_TRUE(painted.SameCode(compile(0, painted.fields)));
    EXPECT_TRUE(painted.material);
    EXPECT_EQ(std::bit_cast<uint32_t>(painted.words[painted.Metadata(0).operandBase]), 5u);
}

TEST(UberShaderSplice, EditorLayerChangesUseTheLiveLibraryAndReturnToTheOriginalFamily) {
    using Op = SdfOpCode;
    constexpr uint32_t id = 0xe0d17001u;
    auto compile = [](const std::vector<SdfInstruction>& program, const RecipeFieldCache& previous = {}) {
        RecipeRegistry registry;
        RecipeRegistry::RecipeEntry entry{};
        entry.bytecode = program;
        entry.defaultMaterialId = 5;
        entry.boundRadius = 10.f;
        EXPECT_EQ(registry.Register(id, entry), RecipeRegistry::RegisterResult::Ok);
        return CompileRecipes(registry, true, previous);
    };
    auto transform = combine(Op::Transform);
    transform.data[0] = 2.f;
    std::fill_n(transform.data + 7, 5, 1.f);
    transform.data[11] = .75f;
    auto box = combine(Op::RoundedBox);
    std::fill_n(box.data, 3, 1.f);
    auto join = combine(Op::Union);
    join.inputMask = 3;
    auto scalar = combine(Op::PushParam);
    scalar.data[0] = 1.4f;
    const std::vector<SdfInstruction> initial{sphere({}, 1), materialRef(7), attach()};
    auto program = initial;
    program.insert(program.end(), {transform, box, combine(Op::RestorePos), materialRef(8),
                                  attach(), scalar, combine(Op::AttachEmission), join});
    const auto boot = compile(initial);
    ASSERT_TRUE(boot.Library());
    const auto live = compile(program, boot.fields);
    ASSERT_EQ(live.Library(), boot.Library());
    ASSERT_TRUE(live.SameCode(boot));
    const Program ops{uint32_t(Op::Sphere), uint32_t(Op::RoundedBox), uint32_t(Op::Union)};
    const auto edits = live.Edits();
    ASSERT_EQ(edits.at(id), ops);
    const auto base = live.Metadata(0).operandBase;
    ASSERT_EQ(std::bit_cast<uint32_t>(live.words.at(base-2)), id);
    EXPECT_EQ(std::bit_cast<uint32_t>(live.words.at(base-1)), ops.size());
    const auto first = base+1;
    const auto second = first+std::size(box.data);
    EXPECT_EQ(live.words.at(first+LiveOperands::Emission), 0.f);
    EXPECT_EQ(live.words.at(first+LiveOperands::Material), 7.f);
    EXPECT_EQ(live.words.at(second+LiveOperands::Material), 8.f);
    EXPECT_EQ(live.words.at(second+LiveOperands::Emission), 1.4f);
    for (size_t i=0; i<12; ++i)
        EXPECT_EQ(live.words.at(second+LiveOperands::Transform+i), transform.data[i]);
    program[8].data[0] = 0.f;
    const auto value = compile(program, live.fields);
    EXPECT_TRUE(live.SameCode(value));
    EXPECT_EQ(live.Edits(), value.Edits());
    EXPECT_EQ(ChangedRecipeWords(live.words, value.words).size(), 1u);
    program.erase(program.begin()+8, program.begin()+10);
    const auto dark = compile(program, value.fields);
    EXPECT_EQ(dark.Edits(), live.Edits());
    EXPECT_TRUE(ChangedRecipeWords(dark.words, value.words).empty());
    const auto undo = compile(initial, dark.fields);
    EXPECT_TRUE(undo.SameCode(boot));
    EXPECT_TRUE(undo.Edits().empty());
    EXPECT_TRUE(ChangedRecipeWords(boot.words, undo.words).empty());
    for (const char* shader : {"BodyInstanceRayMarch.comp", "ShadowVisibilityWave.comp", "ProbeGather.comp"}) {
        auto raw = ReadFile(std::string(VIXEN_SHADERS_DIR) + "/" + shader);
        auto result = CompileSource(SpliceProceduralRecipesIntoSource(raw, live));
        ASSERT_TRUE(result.success) << shader << result.errorMessage;
    }
}

TEST(UberShaderSplice, LiveSurfaceRejectsUnrepresentableDataAndRebuildsIncompatibleReaders) {
    using Op = SdfOpCode;
    auto unit = sphere({}, 1);
    auto join = combine(Op::SmoothUnion, .2f);
    auto reject = [](std::vector<SdfInstruction> rows) {
        EXPECT_TRUE(PackLive(rows, true).ops.empty());
    };
    reject({unit, materialRef(1), attach(), unit, join});
    reject({combine(Op::Transform), unit, unit, join, combine(Op::RestorePos)});
    reject({unit, combine(Op::PushParam)});
    reject({unit, unit, combine(Op::Subtract)});
    reject(std::vector<SdfInstruction>(OperandDepth+1, unit));
    join.inputMask = 1;
    reject({unit, unit, join});
    unit.paramMask = 1;
    reject({unit});
    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({}, 1)};
    ASSERT_EQ(registry.Register(7, entry), RecipeRegistry::RegisterResult::Ok);
    const auto neutral = CompileRecipes(registry);
    const auto channels = CompileRecipes(registry, true, neutral.fields);
    EXPECT_FALSE(channels.SameCode(neutral));
    EXPECT_TRUE(neutral.SameCode(CompileRecipes(registry, false, channels.fields)));
    entry.bytecode = {sphere({}, 1), sphere({}, .5f), combine(Op::Subtract)};
    ASSERT_EQ(registry.Replace(7, entry), RecipeRegistry::RegisterResult::Ok);
    const auto fallback = CompileRecipes(registry, true, channels.fields);
    EXPECT_FALSE(fallback.SameCode(channels));
    EXPECT_TRUE(fallback.Edits().empty());
}

TEST(UberShaderSplice, RelightingEditorPanelsKeepsTheBootFamilyAndOnlyUpdatesRetiredSlots) {
    auto compile = [](int lit, const RecipeFieldCache& previous = {}) {
        RecipeRegistry registry;
        RecipeRegistry::RecipeEntry entry{};
        for (int i=0; i<2; ++i) {
            entry.bytecode.push_back(sphere({float(i),0,0}, 1));
            entry.bytecode.push_back(materialRef(7+i));
            entry.bytecode.push_back(attach());
            if (i==lit) {
                auto scalar = combine(SdfOpCode::PushParam);
                scalar.data[0] = 2.f;
                entry.bytecode.push_back(scalar);
                entry.bytecode.push_back(combine(SdfOpCode::AttachEmission));
            }
        }
        entry.bytecode.push_back(combine(SdfOpCode::Union));
        entry.boundRadius = 3.f;
        EXPECT_EQ(registry.Register(27, entry), RecipeRegistry::RegisterResult::Ok);
        return CompileRecipes(registry, true, previous);
    };
    const auto left = compile(0);
    const auto right = compile(1, left.fields);
    const auto dark = compile(-1, right.fields);
    EXPECT_TRUE(left.SameCode(right) && right.SameCode(dark));
    EXPECT_TRUE(right.Edits().empty() && dark.Edits().empty());
    ASSERT_EQ(left.words.size(), right.words.size());
    ASSERT_EQ(dark.words.size(), right.words.size());
    const auto delta = RecipeWordUpdate::Between(7, right.words, dark.words);
    const auto changed = delta.ForSlot(dark.words, 7, false);
    ASSERT_EQ(changed.size(), 1u);
    EXPECT_EQ(changed.front(), 0.f);
    auto slot = right.words;
    std::copy(changed.begin(), changed.end(), slot.begin()+delta.first);
    EXPECT_TRUE(ChangedRecipeWords(slot, dark.words).empty());
    EXPECT_EQ(delta.ForSlot(dark.words, 6, false).size(), dark.words.size());
    EXPECT_EQ(delta.ForSlot(dark.words, 7, true).size(), dark.words.size());
    EXPECT_EQ(RecipeWordUpdate::Between(0, right.words, dark.words).ForSlot(dark.words, 0, false).size(),
              dark.words.size());
    EXPECT_TRUE(RecipeWordUpdate::Between(9, dark.words, dark.words).ForSlot(dark.words, 9, false).empty());
}
