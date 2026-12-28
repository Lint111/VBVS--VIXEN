// Semantic Shader Wiring S3 sub-slice 1 — per-binding access from SPIR-V.
// (docs/plans/2026-08-03-semantic-shader-wiring.md, undertow repo, S3 entry)
//
// The reflector derives each binding's access mode: storage-kind descriptors
// from their NonWritable/NonReadable decorations, inherently-read-only kinds
// (UBO, sampled image, sampler...) normalized to ReadOnly. This is the
// prerequisite for DERIVING sync/hazard sets instead of hand-feeding them.
//
// Real glslang compile + real reflection, CPU-side (no Vulkan device) — same
// dependency shape as test_shader_family.

#include <gtest/gtest.h>
#include "SpirvReflector.h"
#include "ShaderCompiler.h"
#include "ShaderProgram.h"

#include <map>

using namespace ShaderManagement;

TEST(SpirvAccess, ReflectsAccessQualifiers) {
    std::string source = R"(
        #version 450
        layout(local_size_x = 1) in;
        layout(set = 0, binding = 0) uniform Config { vec4 params; } cfg;
        layout(set = 0, binding = 1) readonly buffer InBuf { float src[]; };
        layout(set = 0, binding = 2) writeonly buffer OutBuf { float dst[]; };
        layout(set = 0, binding = 3) buffer InOutBuf { float acc[]; };
        layout(set = 0, binding = 4, r32f) writeonly uniform image2D outImg;
        void main() {
            dst[0] = src[0] * cfg.params.x;
            acc[0] += src[0];
            imageStore(outImg, ivec2(0), vec4(acc[0]));
        }
    )";

    ShaderCompiler compiler;
    auto compileResult = compiler.Compile(ShaderStage::Compute, source);
    ASSERT_TRUE(compileResult.success);

    CompiledProgram program;
    program.programId = 0;
    program.name = "AccessProbe";
    program.pipelineType = PipelineTypeConstraint::Compute;
    CompiledShaderStage stage;
    stage.stage = ShaderStage::Compute;
    stage.spirvCode = compileResult.spirv;
    stage.entryPoint = "main";
    program.stages.push_back(std::move(stage));

    SpirvReflector reflector;
    auto reflection = reflector.Reflect(program);
    ASSERT_TRUE(reflection);
    const auto& data = *reflection;
    ASSERT_FALSE(data.descriptorSets.empty());

    std::map<uint32_t, SpirvResourceAccess> accessByBinding;
    for (const auto& [setIdx, bindings] : data.descriptorSets)
        for (const auto& b : bindings) accessByBinding[b.binding] = b.access;

    ASSERT_EQ(accessByBinding.size(), 5u);
    EXPECT_EQ(accessByBinding.at(0), SpirvResourceAccess::ReadOnly);   // UBO: inherent
    EXPECT_EQ(accessByBinding.at(1), SpirvResourceAccess::ReadOnly);   // readonly SSBO
    EXPECT_EQ(accessByBinding.at(2), SpirvResourceAccess::WriteOnly);  // writeonly SSBO
    EXPECT_EQ(accessByBinding.at(3), SpirvResourceAccess::ReadWrite);  // plain SSBO
    EXPECT_EQ(accessByBinding.at(4), SpirvResourceAccess::WriteOnly);  // writeonly image
}

// The frame thread asks this when a pipeline changes. The declarations have the answer; reading a large shader's function
// bodies for it stopped the editor for up to 43 ms per pass at every shader swap.
TEST(SpirvAccess, TileabilityComesFromTheDeclarationsAlone) {
    const auto declarations = [](ShaderStage stage, const std::string& source) {
        ShaderCompiler compiler;
        auto compiled = compiler.Compile(stage, source);
        EXPECT_TRUE(compiled.success) << compiled.GetFullLog();
        constexpr size_t kHeaderWords = 5;
        constexpr uint32_t kOpFunction = 54;
        auto& words = compiled.spirv;
        size_t at = kHeaderWords;
        while (at < words.size() && (words[at] & 0xffff) != kOpFunction) at += words[at] >> 16;
        EXPECT_LT(at, words.size());
        if (at < words.size()) words.resize(at + (words[at] >> 16));   // the first function begins, but has no body
        return words;
    };
    const auto compute = [&](const std::string& value) {
        return declarations(ShaderStage::Compute, R"(
            #version 450
            layout(local_size_x = 8) in;
            layout(set = 0, binding = 0, std430) buffer Output { uvec3 values[]; };
            void main() { values[gl_GlobalInvocationID.x] = )" + value + "; }");
    };
    EXPECT_TRUE(SpirvReflector::CanPreserveWorkgroupBuiltinsWhenTiled(compute("gl_WorkGroupID")));
    EXPECT_FALSE(SpirvReflector::CanPreserveWorkgroupBuiltinsWhenTiled(compute("gl_NumWorkGroups")));
    EXPECT_FALSE(SpirvReflector::CanPreserveWorkgroupBuiltinsWhenTiled(
        declarations(ShaderStage::Vertex, "#version 450\nvoid main() { gl_Position = vec4(0); }")));

    auto broken = compute("gl_WorkGroupID");
    broken.resize(6);   // ends within its first instruction
    EXPECT_FALSE(SpirvReflector::CanPreserveWorkgroupBuiltinsWhenTiled(broken));
}

// Modules that the GLSL compiler does not write: the decoration as the last instruction before the functions, and several
// entry points, of which each has to allow the tiling.
TEST(SpirvAccess, TileabilityLooksAtEveryDeclaration) {
    constexpr uint32_t kCompute = 5, kVertex = 0, kNumWorkgroups = 24, kWorkgroupId = 26;
    const auto entryPoint = [](uint32_t model, uint32_t function) {
        return std::vector<uint32_t>{5u << 16 | 15u, model, function, 'm', 9u};   // OpEntryPoint, named "m", with variable 9
    };
    const auto builtIn = [](uint32_t value) { return std::vector<uint32_t>{4u << 16 | 71u, 9u, 11u, value}; };   // OpDecorate
    const auto memberBuiltIn = [](uint32_t value) { return std::vector<uint32_t>{5u << 16 | 72u, 9u, 0u, 11u, value}; };
    const auto tileable = [](std::initializer_list<std::vector<uint32_t>> declarations) {
        std::vector<uint32_t> words{0x07230203u, 0x00010600u, 0u, 16u, 0u};
        for (const auto& declaration : declarations) words.insert(words.end(), declaration.begin(), declaration.end());
        words.insert(words.end(), {5u << 16 | 54u, 1u, 2u, 0u, 3u});   // OpFunction
        return SpirvReflector::CanPreserveWorkgroupBuiltinsWhenTiled(words);
    };
    const auto main = entryPoint(kCompute, 2u);
    EXPECT_TRUE(tileable({main, builtIn(kWorkgroupId)}));
    EXPECT_FALSE(tileable({main, builtIn(kWorkgroupId), builtIn(kNumWorkgroups)}));
    EXPECT_FALSE(tileable({main, builtIn(kWorkgroupId), memberBuiltIn(kNumWorkgroups)}));

    EXPECT_TRUE(tileable({main, entryPoint(kCompute, 4u), builtIn(kWorkgroupId)}));
    EXPECT_FALSE(tileable({main, entryPoint(kCompute, 4u), builtIn(kNumWorkgroups)}));
    EXPECT_FALSE(tileable({main, entryPoint(kVertex, 4u), builtIn(kWorkgroupId)}));
    EXPECT_FALSE(tileable({entryPoint(kVertex, 4u), main, builtIn(kWorkgroupId)}));
    EXPECT_FALSE(tileable({builtIn(kWorkgroupId)}));
}
