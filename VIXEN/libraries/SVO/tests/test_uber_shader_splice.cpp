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
#include <array>
#include <unordered_set>
#include <unordered_map>
#include <filesystem>
#include <cstdlib>
#include <string_view>
#include <spirv/unified1/spirv.hpp>
#include "ShaderCompiler.h"
#include "Recipe/UberShaderSplice.h"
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

std::uint64_t Fnv1a(std::string_view text) {
    std::uint64_t hash = 1469598103934665603ull;
    for (const unsigned char byte : text) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    return hash;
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

TEST(UberShaderSplice, NeutralRecipeKeepsPreMaterialShaderDigest) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({0.f, 0.f, 0.f}, 1.f)};
    ASSERT_EQ(registry.Register(2u, entry), RecipeRegistry::RegisterResult::Ok);

    const std::string spliced = SpliceProceduralRecipesIntoSource(raw, registry);
    // The neutral source has no hand-written HitRecord material side-channel. The editor
    // deliberately forces the material-capable variant for every document; this digest guards
    // the neutral, non-active-variant text while the active macro remains absent here.
    // R896 re-pinned: the source now spells bindings VXB_<Name> and includes the generated
    // bindings file and RecipeEditBindings.glsl (a text change only; the neutral variant is unchanged).
    // The source also names the bounded glyph outline helper for the generic plan evaluator.
    // This digest includes that source annotation while the neutral compiled variant stays unchanged.
    EXPECT_EQ(Fnv1a(spliced), 0x3a2422aff63f9dbbull)
        << "digest=" << std::hex << Fnv1a(spliced);
    EXPECT_EQ(spliced.find("#define VIXEN_UBER_RECIPE_MATERIAL 1"), std::string::npos);
}

TEST(UberShaderSplice, MaterialRecipeUsesLiteralOperandsAndCompiles) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({0.f, 0.f, 0.f}, 1.f), materialRef(2u), attach()};
    ASSERT_EQ(registry.Register(2u, entry), RecipeRegistry::RegisterResult::Ok);

    std::vector<YkRecipeGpuTapeInstruction> tape;
    const std::string spliced = SpliceProceduralRecipesIntoSource(raw, registry,
                                                                    nullptr, nullptr, &tape);
    // R896: the splice only selects the variant (ahead of the static RecipeEditBindings.glsl
    // include); it never prints a binding line of its own.
    const size_t definePos = spliced.find("#define VIXEN_UBER_RECIPE_MATERIAL 1");
    EXPECT_NE(definePos, std::string::npos);
    EXPECT_EQ(spliced.find("VIXEN_UBER_RECIPE_TAPE"), std::string::npos);  // R894: production never selects the tape variant
    EXPECT_LT(definePos, spliced.find("#include \"RecipeEditBindings.glsl\""));
    EXPECT_EQ(spliced.find("binding = 53"), std::string::npos);
    ASSERT_EQ(tape.size(), entry.bytecode.size());
    EXPECT_EQ(tape[1].opCode & 0xffu, static_cast<std::uint32_t>(SdfOpCode::MaterialRef));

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

TEST(UberShaderSplice, PlanAwareTapeIsConsumedByTheMaterialVariant) {
    const std::string raw = ReadFile(BODY_INSTANCE_RAYMARCH_COMP_PATH);
    ASSERT_FALSE(raw.empty());

    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphere({0.f, 0.f, 0.f}, 2.f)};
    SdfInstruction sample{};
    sample.opCode = static_cast<std::uint8_t>(SdfOpCode::SampleSurface);
    sample.data[2] = 2.0f;
    sample.data[3] = 1.0f;
    sample.data[5] = 2.0f;
    SdfInstruction element{};
    element.opCode = static_cast<std::uint8_t>(SdfOpCode::Cylinder);
    element.data[0] = 0.5f;
    element.data[1] = 1.0f;
    SdfInstruction instance{};
    instance.opCode = static_cast<std::uint8_t>(SdfOpCode::Instance);
    instance.data[2] = 1.0f;
    instance.data[3] = 1.0f;
    instance.data[4] = 1.0f;
    entry.planInstructions = {sample, element, instance};
    entry.planLayerName = "rivets";
    entry.planElementName = "rivet";
    entry.planLayerOp = 0u;
    entry.planContextAvailable = true;
    entry.boundCenter = glm::vec3(0.0f);
    entry.boundRadius = 2.0f;
    ASSERT_EQ(registry.Register(3771822081u, entry), RecipeRegistry::RegisterResult::Ok);

    std::vector<YkRecipeGpuTapeInstruction> tape;
    // R894: plan tape evaluation is the editor preview route only; production stays literal.
    const std::string production = SpliceProceduralRecipesIntoSource(raw, registry);
    EXPECT_EQ(production.find("VIXEN_UBER_RECIPE_TAPE"), std::string::npos);
    EXPECT_EQ(production.find("EvalRecipeTape("), std::string::npos);
    const std::string spliced = SpliceProceduralRecipesIntoSource(
        raw, registry, nullptr, nullptr, &tape,
        /*forceMaterialVariant=*/false, RecipeEditSet{}, /*editorTapeRoute=*/true);
    ASSERT_GT(tape.size(), entry.bytecode.size());
    EXPECT_NE(spliced.find("#define VIXEN_UBER_RECIPE_TAPE 1"), std::string::npos);
    EXPECT_NE(spliced.find("#include \"recipe/RecipeTapeEval.g.glsl\""), std::string::npos);
    EXPECT_NE(spliced.find("EvalRecipeTape("), std::string::npos);
    EXPECT_NE(spliced.find("SdfCore_Union(baseDistance, planDistance)"), std::string::npos);
    EXPECT_EQ(spliced.find("RecipeTapePositionStackBuffer"), std::string::npos);

    const auto result = CompileSource(spliced);
    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_TRUE(result.bundle && result.bundle->reflectionData);
    bool hasRecipeTape = false;
    for (const auto& [set, list] : result.bundle->reflectionData->descriptorSets)
        for (const auto& binding : list)
            if (binding.name == "RecipeTapeBuffer") hasRecipeTape = true;
    EXPECT_TRUE(hasRecipeTape);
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
    EXPECT_EQ(CountOccurrences(spliced, "SdfCore_GlyphOutlineBounded(p, 0u)"), 2u);
    EXPECT_EQ(CountOccurrences(spliced, "SdfCore_GlyphOutlineBounded(p, 1u)"), 1u);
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
    for (uint32_t i = 2; i < 12; ++i) {
        EXPECT_NE(spliced.find("sdfRecipe_" + std::to_string(i)), std::string::npos) << "id=" << i;
    }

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
    // Legacy path (traceProceduralBody, RECIPE_SPHERE/RECIPE_DISPLACED_SPHERE) is untouched
    // text from SdfRecipes.glsl — still present after the splice.
    EXPECT_NE(spliced.find("traceProceduralBody"), std::string::npos);
    EXPECT_NE(spliced.find("traceUberRecipeBody"), std::string::npos);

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
    EXPECT_NE(spliced.find("sdfRecipe_50"), std::string::npos);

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
    // The generated source keeps authored bounds and occupancy metadata as binary32 literals.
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
    const auto spliced = SpliceProceduralRecipesIntoSource(
        "// VIXEN_UBER_RECIPE_SPLICE_MARKER\n", registry);
    for (const auto value : {entry.boundCenter.x, entry.boundCenter.y, entry.boundCenter.z,
            entry.boundRadius, entry.stepRelaxation, entry.occupancyGridCellSize}) {
        const std::string expected = "uintBitsToFloat(" + std::to_string(std::bit_cast<std::uint32_t>(value)) + "u)";
        EXPECT_NE(spliced.find(expected), std::string::npos) << expected << "\n" << spliced;
    }
}

TEST(UberShaderSplice, LiteralEditChangesGeneratedSource) {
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
    EXPECT_NE(SpliceProceduralRecipesIntoSource(raw, before),
              SpliceProceduralRecipesIntoSource(raw, changed));
    EXPECT_NE(sourceBefore, sourceChanged);
}

TEST(UberShaderSplice, EditedRecipeGridMovesToBlobTail) {
    RecipeRegistry registry;
    for (uint32_t id : {2u, 3u, 4u}) {
        RecipeRegistry::RecipeEntry entry{};
        entry.bytecode = {sphere(glm::vec3(0.0f), 0.5f + 0.1f * static_cast<float>(id))};
        entry.occupancyGridDim = 1;
        entry.occupancyGridValues = {static_cast<float>(id)};
        entry.occupancyGridCellSize = 1.0f;
        ASSERT_EQ(registry.Register(id, entry), RecipeRegistry::RegisterResult::Ok);
    }
    const auto spliced = SpliceProceduralRecipesIntoSource(
        "// VIXEN_UBER_RECIPE_SPLICE_MARKER\n", registry);
    EXPECT_NE(spliced.find("case 4u: gridOffset = 2u;"), std::string::npos);
    EXPECT_NE(spliced.find("case 3u: gridOffset = 1u;"), std::string::npos);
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
    source += "void main() { float params[6];\n";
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
