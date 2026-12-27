/**
 * @file test_recipe_glsl_numerical_parity.cpp
 * @brief Lazy-Procedural-Delta-Baseline Inc1 M4 Task 9 — GLSL field-function
 *        numerical-parity harness: proves RecipeGpuField's output,
 *        when run on a REAL (non-lavapipe) GPU, produces the same sdf values as the
 *        CPU reference VM (evalRecipe), for every program in ParityCorpus::GetAll().
 *
 * SPLIT (this file runs three checks; only one needs a GPU):
 *
 *  (1) RecipeGlslCompiles (standalone TEST, no fixture) — runs on EVERY machine,
 *      CI or dev, GPU or not:
 *        - Emit GLSL via RecipeGpuField() for every corpus program.
 *        - Compile the composed GLSL (SdfCoreKernels.g.glsl + emitted function + a
 *          small compute wrapper) through the REAL glslang-backed ShaderCompiler.
 *          This is pure CPU/host-side work — glslang does not touch a GPU device —
 *          so it runs unconditionally and asserts success for all 88 programs. This
 *          is "gate B": proof the emitted GLSL actually round-trips through the real
 *          compiler, provable on this machine without any Vulkan device at all.
 *
 *  (2) RecipeGlslOpcodeCoverage (standalone TEST, no fixture) — also pure CPU: it
 *      proves every RecipeRegistry::IsValidSdfOpCode() opcode appears somewhere in
 *      the corpus, so the coverage claim can't silently rot as opcodes are added.
 *
 *  (3) RecipeGlslNumericalParityTest::GlslMatchesCpuEvalAcrossCorpus (TEST_F) — only
 *      runs when a REAL (discrete/integrated, non-software, non-Dozen) Vulkan GPU is
 *      present: CPU-evals the corpus via evalRecipe() (ground truth), emits + compiles
 *      GLSL per program, uploads the fixed sample-point grid, dispatches the compiled
 *      SPIR-V compute shader, reads back GPU-evaluated sdf values, and compares them
 *      to the CPU evalRecipe() values within NearlyEqual's tolerance. On a machine
 *      with no such device (this one — WSL2, no Vulkan ICD, not even lavapipe is
 *      permitted here per project policy) the fixture's SetUp() calls GTEST_SKIP()
 *      and this TEST_F reports SKIPPED rather than FAILED/CRASHED — but (1) and (2)
 *      above still run and still assert, since they aren't part of this fixture. Every
 *      corpus program is dispatched with a ZERO-FILLED params[6] (matching evalRecipe()'s
 *      own default-empty-span behavior) — this test proves structural opcode coverage
 *      including ReadParam/ReadParamFloat3's bounds-check-fail-safe path, NOT the
 *      params-vary-without-recompile claim; that is (4) below.
 *
 *  (4) RecipeGlslNumericalParityTest::ReadParamSweepAcrossValuesWithoutRecompile (TEST_F,
 *      Recipe-Parameterization M2 Task 7) — the harder, more important check the M1-era
 *      harness above does not cover: compiles ONE ReadParam/ReadParamFloat3-using corpus
 *      program to SPIR-V EXACTLY ONCE, then re-dispatches that SAME compiled module
 *      several times with DIFFERENT params[6] buffer contents (never re-invoking
 *      glslang between dispatches), asserting CPU evalRecipe(prog, p, params) and GPU
 *      sdfRecipe_0(p, params) agree at EACH value. This is the actual property P4 exists
 *      for — params vary without a shader recompile — which a per-program-fixed-value
 *      corpus sweep cannot exercise on its own. Same GPU-required/SKIP behavior as (3).
 *
 * HANDOFF — run part (2) on Windows-native (never through lavapipe; this harness's
 * IsRealGpu() gate explicitly excludes both llvmpipe/lavapipe AND Dozen (WARP/d3d12
 * software-over-WSL) — this is a REAL-hardware-only proof). From a Windows shell,
 * after a fresh MSVC build (see repo build docs), run the gtest binary DIRECTLY —
 * per KI-014, do NOT invoke via ctest, which can swallow gtest's own device-gate
 * skip/fail signal:
 *
 *     build\libraries\SVO\tests\Debug\test_recipe_glsl_numerical_parity.exe
 *
 * (Substitute Release for Debug per your configure.) No VK_ICD_FILENAMES override is
 * needed on a machine with a real GPU driver installed — the loader's default ICD
 * discovery finds it directly; VK_ICD_FILENAMES is only relevant for forcing a
 * specific ICD (e.g. to compare against a software path), which this harness
 * deliberately refuses to run against.
 *
 * Design notes:
 *   - Sample grid: a 5x5x5 lattice over [-3,3]^3 (125 points) plus a handful of
 *     extra points at likely singularities (origin, axis points) — kept modest since
 *     it runs per-corpus-program (88 programs today).
 *   - Tolerance: NearlyEqual(gpu, cpu, tol=1e-4f) uses a RELATIVE test with an
 *     absolute floor: |gpu-cpu| <= tol * max(1.0f, |cpu|). This is deliberately
 *     generous headroom for transcendental-function (sin/cos/exp/log/sqrt/pow) drift
 *     between glslang's GPU math and libm's CPU math. Tolerance may need loosening
 *     once this is actually run on real hardware — record what's actually needed in
 *     a follow-up if this proves too tight (or too loose to catch real bugs).
 */

#include "Recipe/GlyphBakeStream.h"
#include <cstdio>
#include <gtest/gtest.h>

#include "Recipe/RecipeParityCorpus.h"
#include "RecipeHash32TestVectors.h"
#include "Recipe/RecipeRegistry.h"
#include "Recipe/SdfInstruction.h"
#include "Recipe/RecipeServices.h"
#include "Recipe/UberShaderSplice.h"
#include "ShellOctreeGpu.h"
#include <filesystem>
#include "Recipe/generated/SdfCoreKernels.g.hpp"
#include "Recipe/generated/RecipeSimd.g.hpp"
#include "Recipe/SdfRecipeEval.h"
#include "ShaderCompiler.h"
#include "ShaderPreprocessor.h"
#include "VulkanGlobalNames.h"  // VixenSelectWslGpuIcd

#include <vulkan/vulkan.h>

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <regex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>  // S1 step 5: the kernel-emitted-GLSL handoff JSON

#ifndef SDF_CORE_KERNELS_GLSL_PATH
#  error "SDF_CORE_KERNELS_GLSL_PATH must be defined via CMake compile_definitions"
#endif
#ifndef GLYPH_OUTLINE_INSTANCE_GLSL_PATH
#  error "GLYPH_OUTLINE_INSTANCE_GLSL_PATH must be defined via CMake compile_definitions"
#endif

namespace {

using Vixen::SVO::Recipe::SdfInstruction;
using Vixen::SVO::Recipe::SdfOpCode;

static SdfInstruction ReadParamInstruction(uint32_t index) {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadParam);
    in.data[0] = static_cast<float>(index);
    return in;
}
static SdfInstruction ReadParamU32Instruction(uint32_t index) {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadParamU32);
    in.data[0] = static_cast<float>(index);
    return in;
}
static SdfInstruction ReadParamQ16Instruction(uint32_t index) {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadParamQ16);
    in.data[0] = static_cast<float>(index);
    return in;
}
static SdfInstruction Hash32Instruction() {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Hash32);
    return in;
}
static SdfInstruction Hash32CombineInstruction() {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Hash32Combine);
    return in;
}
static std::array<SdfInstruction, 12> BodySeedFoldProgram() {
    return {
        ReadParamU32Instruction(0), Hash32Instruction(),
        ReadParamU32Instruction(1), Hash32CombineInstruction(),
        ReadParamU32Instruction(2), Hash32CombineInstruction(),
        ReadParamU32Instruction(3), Hash32CombineInstruction(),
        ReadParamU32Instruction(4), Hash32CombineInstruction(),
        ReadParamU32Instruction(5), Hash32CombineInstruction(),
    };
}

// ---------------------------------------------------------------------------
// Tolerance helper — see file header comment for rationale.
// ---------------------------------------------------------------------------
bool NearlyEqual(float gpu, float cpu, float tol = 1e-4f) {
    const float allowed = tol * std::max(1.0f, std::fabs(cpu));
    return std::fabs(gpu - cpu) <= allowed;
}

// The flat corpus harness intentionally has no host document, wire, set, field-port, glyph,
// element-attribute, or path-instance inputs. Derive that exclusion from the generated kernel opcode metadata so
// newly-added document/port opcodes (including future GB1 additions) do not need a numeric list
// in this test. Stack-only metadata operations remain required corpus coverage.
bool RequiresStandaloneHostInput(const Vixen::SVO::Recipe::SdfOpInfo& info) {
    if (info.category == Vixen::SVO::Recipe::SdfOpCategory::Set) return true;
    const auto* arguments = Vixen::SVO::Recipe::SdfOpArguments(info);
    for (std::uint32_t index = 0; index < info.argumentCount; ++index) {
        const auto& argument = arguments[index];
        switch (argument.source) {
        case Vixen::SVO::Recipe::SdfArgumentSource::Wire:
        case Vixen::SVO::Recipe::SdfArgumentSource::FieldPort:
        case Vixen::SVO::Recipe::SdfArgumentSource::SetPort:
        case Vixen::SVO::Recipe::SdfArgumentSource::GlyphInstance:
        case Vixen::SVO::Recipe::SdfArgumentSource::FixedBucketInstance:
        case Vixen::SVO::Recipe::SdfArgumentSource::ElementAttribute:
            return true;
        case Vixen::SVO::Recipe::SdfArgumentSource::InstructionData:
            if (std::string_view(argument.type) == "wire") return true;
            break;
        default:
            break;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Fixed sample-point grid: 5x5x5 lattice over [-3,3]^3 plus a few singularity
// probes. ~150 points total, evaluated per corpus program.
// ---------------------------------------------------------------------------
std::vector<glm::vec3> BuildSamplePoints() {
    std::vector<glm::vec3> pts;
    pts.reserve(125 + 8);
    for (int xi = 0; xi < 5; ++xi) {
        for (int yi = 0; yi < 5; ++yi) {
            for (int zi = 0; zi < 5; ++zi) {
                const float x = -3.0f + xi * 1.5f;
                const float y = -3.0f + yi * 1.5f;
                const float z = -3.0f + zi * 1.5f;
                pts.emplace_back(x, y, z);
            }
        }
    }
    // Extra points at likely singularities: origin + axis points.
    pts.emplace_back(0.0f, 0.0f, 0.0f);
    pts.emplace_back(1.0f, 0.0f, 0.0f);
    pts.emplace_back(-1.0f, 0.0f, 0.0f);
    pts.emplace_back(0.0f, 1.0f, 0.0f);
    pts.emplace_back(0.0f, -1.0f, 0.0f);
    pts.emplace_back(0.0f, 0.0f, 1.0f);
    pts.emplace_back(0.0f, 0.0f, -1.0f);
    pts.emplace_back(0.001f, 0.001f, 0.001f);  // near-origin, avoids exact 0/0 in some math ops
    return pts;
}

// ---------------------------------------------------------------------------
// Emission of Make_M5_AttachEmission_FollowsTheNearerSphere. The expected values are written out here by hand, so an
// evaluator that drops or mixes up the emission cannot agree with them by making the same mistake twice.
// ---------------------------------------------------------------------------
struct FieldSamples {
    std::vector<float> distances;
    std::vector<float> emissions;
};

// The first point whose distance or emission is not the expected one, or an empty text.
std::string FirstEmissionMismatch(const std::vector<glm::vec3>& points, const FieldSamples& actual) {
    if (actual.distances.size() != points.size() || actual.emissions.size() != points.size())
        return "sample count";
    for (std::size_t i = 0; i < points.size(); ++i) {
        const float first = glm::length(points[i] - glm::vec3(-1.0f, 0.0f, 0.0f)) - 0.75f;
        const float second = glm::length(points[i] - glm::vec3(1.0f, 0.0f, 0.0f)) - 0.5f;
        const float distance = std::min(first, second);
        const float emission = second < first ? 7.0f : 3.0f + 0.5f * points[i].x;
        std::ostringstream at;
        at << " at (" << points[i].x << ", " << points[i].y << ", " << points[i].z << "): ";
        if (!NearlyEqual(actual.distances[i], distance))
            return "distance" + at.str() + std::to_string(actual.distances[i]) + ", expected " + std::to_string(distance);
        if (!NearlyEqual(actual.emissions[i], emission))
            return "emission" + at.str() + std::to_string(actual.emissions[i]) + ", expected " + std::to_string(emission);
    }
    return {};
}

// The evaluation that the bake uses for a recipe with emission.
FieldSamples EvaluateWithEmission(const std::vector<SdfInstruction>& program, const std::vector<glm::vec3>& points) {
    FieldSamples samples;
    Vixen::SVO::Recipe::LoweredRecipeProgram lowered;
    std::string error;
    if (!lowered.Lower(program.data(), static_cast<std::uint32_t>(program.size()), {}, /*requestMaterial=*/false,
                       /*requestEmission=*/true, /*materialDefault=*/0u, error)) {
        ADD_FAILURE() << error;
        return samples;
    }
    const std::size_t missing = lowered.OutputValueCount();
    std::size_t distanceRow = missing, emissionRow = missing;
    for (std::size_t index = 0; index < lowered.OutputCount(); ++index)
        (lowered.OutputAt(index).emissionSidecar ? emissionRow : distanceRow) = lowered.OutputAt(index).valueOffset;
    if (distanceRow == missing || emissionRow == missing) {
        ADD_FAILURE() << "the lowered program has no emission output";
        return samples;
    }
    std::vector<float> rows(lowered.OutputValueCount() * 4u);
    for (std::size_t start = 0; start < points.size(); start += 4u) {
        std::array<glm::vec3, 4> lanes{};
        const std::size_t count = std::min<std::size_t>(4u, points.size() - start);
        std::copy_n(points.begin() + static_cast<std::ptrdiff_t>(start), count, lanes.begin());
        if (!lowered.EvaluateOutputSet4(lanes.data(), rows.data(), rows.size(), nullptr, &error)) {
            ADD_FAILURE() << error;
            return samples;
        }
        for (std::size_t lane = 0; lane < count; ++lane) {
            samples.distances.push_back(rows[distanceRow * 4u + lane]);
            samples.emissions.push_back(rows[emissionRow * 4u + lane]);
        }
    }
    return samples;
}

// The GLSL field of a recipe with emission: `float sdfRecipe_0(vec3 p, float params[6], out float emission)`.
std::string EmissionField(const std::vector<SdfInstruction>& program) {
    return Vixen::SVO::Recipe::RecipeGpuField(program, /*recipeId=*/0u, /*declaredPositionOutParam=*/false, {},
        /*glyphIndexBase=*/0u, /*boundedGlyph=*/false, /*readInstructionOperands=*/false, /*carryMaterialId=*/false,
        /*materialDefault=*/0u, /*carryEmission=*/true);
}

// The program with the second sphere's emission left out, and with a wrong value: both keep the distance.
std::vector<std::vector<SdfInstruction>> ProgramsWithABrokenEmission() {
    using namespace Vixen::SVO::Recipe::ParityCorpus;
    const std::vector<SdfInstruction> program = Make_M5_AttachEmission_FollowsTheNearerSphere();
    std::vector<SdfInstruction> dropped = program, wrong = program;
    dropped.erase(dropped.end() - 3, dropped.end() - 1);
    wrong[wrong.size() - 3u].data[0] = 8.0f;
    return {dropped, wrong};
}

// ---------------------------------------------------------------------------
// Compose the full GLSL compute shader source for one corpus program:
//   #version 450 + SdfCoreKernels.g.glsl + emitted sdfRecipe_0(vec3, float[6]) + wrapper main().
//
// Recipe-Parameterization M2 Task 7: params are read from a THIRD SSBO binding (2), not
// baked as literals — this is what lets Task 7's dedicated sweep test below rewrite the
// params buffer and redispatch the SAME already-compiled SPIR-V module for several different
// parameter-array values, which is the actual property under test (params vary without
// recompile). Every corpus program in the main GlslMatchesCpuEvalAcrossCorpus loop and the
// RecipeGlslCompiles gate below still pass a caller-chosen (usually zero-filled) params
// buffer once per compile, matching evalRecipe()'s own default-empty-span CPU reference.
// ---------------------------------------------------------------------------
std::string ReadGlyphInstanceGlsl() {
    ShaderManagement::ShaderPreprocessor preprocessor;
    const auto result = preprocessor.PreprocessFile(GLYPH_OUTLINE_INSTANCE_GLSL_PATH);
    return result.success ? result.processedSource : std::string{};
}

std::string GlyphBufferDeclaration() {
    return "layout(set = 0, binding = 3, std430) readonly buffer InGlyphs { "
           "GlyphOutlineInstance glyphOutlineInstances[]; };\n";
}

std::string ComposeComputeShader(const std::string& sdfCoreGlsl,
                                  const std::string& emittedFieldFn) {
    std::ostringstream ss;
    ss << "#version 450\n";
    ss << ReadGlyphInstanceGlsl() << "\n";
    ss << GlyphBufferDeclaration();
    ss << sdfCoreGlsl << "\n";
    ss << emittedFieldFn << "\n";
    ss << R"GLSL(
layout(local_size_x = 64) in;

layout(set = 0, binding = 0, std430) readonly buffer InPoints {
    vec4 points[];
};
layout(set = 0, binding = 1, std430) writeonly buffer OutValues {
    float values[];
};
layout(set = 0, binding = 2, std430) readonly buffer InParams {
    float params[6];
};

void main() {
    if (gl_GlobalInvocationID.x >= points.length()) return;
    float p[6] = float[6](params[0], params[1], params[2], params[3], params[4], params[5]);
    values[gl_GlobalInvocationID.x] = sdfRecipe_0(points[gl_GlobalInvocationID.x].xyz, p);
}
)GLSL";
    return ss.str();
}

std::string ComposeGlyphComputeShader(const std::string& glyphInstanceGlsl,
                                      const std::string& sdfCoreGlsl,
                                      const std::string& emittedFieldFn) {
    std::ostringstream ss;
    ss << "#version 450\n" << glyphInstanceGlsl << "\n";
    // R631: the runtime glyph SSBO must be declared before the emitted field function is
    // parsed; the function now indexes this buffer instead of defining a local literal array.
    ss << GlyphBufferDeclaration() << sdfCoreGlsl << "\n";
    ss << emittedFieldFn << "\n";
    ss << R"GLSL(
layout(local_size_x = 64) in;
layout(set = 0, binding = 0, std430) readonly buffer InPoints { vec4 points[]; };
layout(set = 0, binding = 1, std430) writeonly buffer OutValues { float values[]; };
layout(set = 0, binding = 2, std430) readonly buffer InParams { float params[6]; };
void main() {
    if (gl_GlobalInvocationID.x >= points.length()) return;
    float p[6] = float[6](params[0], params[1], params[2], params[3], params[4], params[5]);
    values[gl_GlobalInvocationID.x] = sdfRecipe_0(points[gl_GlobalInvocationID.x].xyz, p);
}
)GLSL";
    return ss.str();
}

// ---------------------------------------------------------------------------
// Recipe-Diversity-Stress-Scene-Inc6 M1 — spatial-contract meta/resolve prototype variant.
// Same shape as ComposeComputeShader above, but the wrapper main() also reads back the
// emitted function's `out vec3 declaredPos` into a 4th SSBO binding (3) — proving the
// out-param convention actually threads a value out of the compute shader, not just that it
// compiles. sdfRecipe_0 here is expected to have been emitted with exactly one trailing
// out-param: `vec3 declaredPos` (emitDeclaredPositionOutParam=true) or `float emission`
// (carryEmission=true).
// ---------------------------------------------------------------------------
std::string ComposeComputeShaderWithSecondOutput(const std::string& sdfCoreGlsl,
                                                  const std::string& emittedFieldFn,
                                                  const std::string& outputType) {
    std::ostringstream ss;
    ss << "#version 450\n";
    ss << ReadGlyphInstanceGlsl() << "\n";
    ss << GlyphBufferDeclaration();
    ss << sdfCoreGlsl << "\n";
    ss << emittedFieldFn << "\n";
    ss << R"GLSL(
layout(local_size_x = 64) in;

layout(set = 0, binding = 0, std430) readonly buffer InPoints {
    vec4 points[];
};
layout(set = 0, binding = 1, std430) writeonly buffer OutValues {
    float values[];
};
layout(set = 0, binding = 2, std430) readonly buffer InParams {
    float params[6];
};
layout(set = 0, binding = 3, std430) writeonly buffer OutSecond {
    vec4 secondValues[];
};

vec4 Padded(vec3 value) { return vec4(value, 0.0); }
vec4 Padded(float value) { return vec4(value, 0.0, 0.0, 0.0); }

void main() {
    if (gl_GlobalInvocationID.x >= points.length()) return;
    float p[6] = float[6](params[0], params[1], params[2], params[3], params[4], params[5]);
    )GLSL" << outputType << R"GLSL( second;
    values[gl_GlobalInvocationID.x] = sdfRecipe_0(points[gl_GlobalInvocationID.x].xyz, p, second);
    secondValues[gl_GlobalInvocationID.x] = Padded(second);
}
)GLSL";
    return ss.str();
}

// ---------------------------------------------------------------------------
// GPU parity fixture. Device bring-up mirrors test_procedural_recipe_render.cpp's
// ProceduralRecipeRenderTest, but INVERTS the accept gate: this harness SKIPS
// (rather than asserting) when no REAL (discrete/integrated, non-software,
// non-Dozen) GPU is present, since lavapipe execution is forbidden for this task
// and Dozen-over-WSL is explicitly out of scope for M4's "Windows-native, real
// hardware" brief.
// ---------------------------------------------------------------------------
class RecipeGlslNumericalParityTest : public ::testing::Test {
protected:
    VkInstance       instance_       = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    VkDevice         logicalDevice_  = VK_NULL_HANDLE;
    VkQueue          queue_          = VK_NULL_HANDLE;
    VkCommandPool    commandPool_    = VK_NULL_HANDLE;
    uint32_t         queueFamily_    = 0;
    bool             realGpuConfirmed_ = false;
    std::string      selectedDeviceName_;

    // Strict: only DISCRETE_GPU / INTEGRATED_GPU count as "real" for this harness.
    // Unlike the M2 precedent test (which explicitly allows Dozen), M4's brief is
    // "Windows-native — handed off; NOT lavapipe", and Dozen-over-WSL is a grey area
    // that spec doesn't clear, so this harness excludes it too — CPU/software device
    // types (lavapipe/llvmpipe, Dozen/WARP reporting as CPU) never pass this gate.
    static bool IsRealGpu(const VkPhysicalDeviceProperties& props) {
        return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
               props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    }

    void SetUp() override {
        VixenSelectWslGpuIcd();
        const ::testing::TestInfo* currentTest =
            ::testing::UnitTest::GetInstance()->current_test_info();
        const bool glyphOutlineParity = currentTest &&
            std::string(currentTest->name()) == "GlyphOutlineBucketMatchesCpu";
        const char* icdPath = std::getenv("VK_ICD_FILENAMES");
        const bool dozenSelected = icdPath && std::string(icdPath).find("dzn") != std::string::npos;

        VkApplicationInfo appInfo{};
        appInfo.sType            = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "test_recipe_glsl_numerical_parity";
        appInfo.apiVersion       = VK_API_VERSION_1_3;

        VkInstanceCreateInfo instInfo{};
        instInfo.sType            = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instInfo.pApplicationInfo = &appInfo;

        if (vkCreateInstance(&instInfo, nullptr, &instance_) != VK_SUCCESS) {
            GTEST_SKIP() << "vkCreateInstance failed — no Vulkan available on this machine; "
                            "skipping GPU dispatch (see file header for the Windows-native "
                            "hand-off command).";
        }

        uint32_t count = 0;
        vkEnumeratePhysicalDevices(instance_, &count, nullptr);
        if (count == 0) {
            GTEST_SKIP() << "No Vulkan physical devices visible — skipping GPU dispatch.";
        }
        std::vector<VkPhysicalDevice> devices(count);
        vkEnumeratePhysicalDevices(instance_, &count, devices.data());

        for (VkPhysicalDevice dev : devices) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(dev, &props);
            if (IsRealGpu(props) || (glyphOutlineParity && dozenSelected)) {
                physicalDevice_     = dev;
                selectedDeviceName_ = props.deviceName;
                realGpuConfirmed_   = true;
                break;
            }
        }

        if (!realGpuConfirmed_) {
            GTEST_SKIP() << "No REAL (discrete/integrated) GPU found — only software "
                            "(lavapipe/llvmpipe) and/or Dozen devices are visible. Lavapipe "
                            "execution is forbidden for this task; skipping GPU dispatch. "
                            "See file header for the Windows-native hand-off command.";
        }

        CreateLogicalDevice();
        CreateCommandPool();
    }

    void TearDown() override {
        if (commandPool_ != VK_NULL_HANDLE && logicalDevice_ != VK_NULL_HANDLE) {
            vkDestroyCommandPool(logicalDevice_, commandPool_, nullptr);
            commandPool_ = VK_NULL_HANDLE;
        }
        if (logicalDevice_ != VK_NULL_HANDLE) {
            vkDestroyDevice(logicalDevice_, nullptr);
            logicalDevice_ = VK_NULL_HANDLE;
        }
        if (instance_ != VK_NULL_HANDLE) {
            vkDestroyInstance(instance_, nullptr);
            instance_ = VK_NULL_HANDLE;
        }
    }

    void CreateLogicalDevice() {
        uint32_t qfCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &qfCount, nullptr);
        ASSERT_GT(qfCount, 0u);
        std::vector<VkQueueFamilyProperties> qfs(qfCount);
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &qfCount, qfs.data());
        bool found = false;
        for (uint32_t i = 0; i < qfCount; ++i) {
            if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { queueFamily_ = i; found = true; break; }
        }
        ASSERT_TRUE(found) << "No compute queue family on the selected GPU";

        float priority = 1.0f;
        VkDeviceQueueCreateInfo qInfo{};
        qInfo.sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qInfo.queueFamilyIndex = queueFamily_;
        qInfo.queueCount       = 1;
        qInfo.pQueuePriorities = &priority;

        VkDeviceCreateInfo dInfo{};
        dInfo.sType                = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dInfo.queueCreateInfoCount = 1;
        dInfo.pQueueCreateInfos    = &qInfo;
        ASSERT_EQ(vkCreateDevice(physicalDevice_, &dInfo, nullptr, &logicalDevice_), VK_SUCCESS);
        vkGetDeviceQueue(logicalDevice_, queueFamily_, 0, &queue_);
    }

    void CreateCommandPool() {
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = queueFamily_;
        ASSERT_EQ(vkCreateCommandPool(logicalDevice_, &poolInfo, nullptr, &commandPool_), VK_SUCCESS);
    }

    uint32_t FindMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags required) {
        VkPhysicalDeviceMemoryProperties memProps{};
        vkGetPhysicalDeviceMemoryProperties(physicalDevice_, &memProps);
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((typeFilter & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & required) == required)
                return i;
        }
        return UINT32_MAX;
    }

    // Host-visible/host-coherent buffer — mirrors ProceduralRecipeRenderTest::CreateHostBuffer.
    void CreateHostBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                           VkBuffer& outBuf, VkDeviceMemory& outMem) {
        VkBufferCreateInfo bi{};
        bi.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size        = size;
        bi.usage       = usage;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ASSERT_EQ(vkCreateBuffer(logicalDevice_, &bi, nullptr, &outBuf), VK_SUCCESS);
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(logicalDevice_, outBuf, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize  = req.size;
        ai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        ASSERT_NE(ai.memoryTypeIndex, UINT32_MAX);
        ASSERT_EQ(vkAllocateMemory(logicalDevice_, &ai, nullptr, &outMem), VK_SUCCESS);
        ASSERT_EQ(vkBindBufferMemory(logicalDevice_, outBuf, outMem, 0), VK_SUCCESS);
    }

    // Dispatch one compiled program against the sample-point grid; returns GPU sdf
    // values in outValues (one per input point). params (Recipe-Parameterization M2 Task 7,
    // default zero-filled to match evalRecipe()'s default-empty-span CPU reference) is
    // uploaded to a THIRD SSBO binding (2) — callers that want to exercise the "params vary
    // without recompile" claim can call this repeatedly with the SAME already-compiled
    // `spirv` blob and different `params` each time (glslang is never invoked again; only
    // the params buffer's contents change between calls).
    void DispatchAndReadback(const std::vector<uint32_t>& spirv,
                              const std::vector<glm::vec3>& points,
                              std::vector<float>& outValues,
                              const std::array<float, 6>& params = {},
                              std::span<const Yeroket::Sdf::Kernels::GlyphOutlineInstance> glyphInstances = {},
                              std::span<const std::uint32_t> binding3Words = {},
                              std::span<const Vixen::SVO::BodyInstanceMaterialGpu> frame = {}) {
        ASSERT_TRUE(realGpuConfirmed_) << "ABORT: not a confirmed GPU target; refusing vkQueueSubmit.";
        ASSERT_FALSE(spirv.empty());

        const uint32_t pointCount = static_cast<uint32_t>(points.size());

        // Input SSBO: vec4-padded points (std430 vec3 alignment simplicity).
        std::vector<glm::vec4> paddedPoints(pointCount);
        for (uint32_t i = 0; i < pointCount; ++i)
            paddedPoints[i] = glm::vec4(points[i], 0.0f);
        const VkDeviceSize inSize = static_cast<VkDeviceSize>(pointCount) * sizeof(glm::vec4);

        VkBuffer inBuf = VK_NULL_HANDLE; VkDeviceMemory inMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateHostBuffer(inSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, inBuf, inMem));
        {
            void* mapped = nullptr;
            ASSERT_EQ(vkMapMemory(logicalDevice_, inMem, 0, inSize, 0, &mapped), VK_SUCCESS);
            std::memcpy(mapped, paddedPoints.data(), static_cast<size_t>(inSize));
            vkUnmapMemory(logicalDevice_, inMem);
        }

        // Output SSBO: one float per point.
        const VkDeviceSize outSize = static_cast<VkDeviceSize>(pointCount) * sizeof(float);
        VkBuffer outBuf = VK_NULL_HANDLE; VkDeviceMemory outMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateHostBuffer(outSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, outBuf, outMem));

        // Field tests bind six arguments. The compiled test binds actual frame rows.
        const auto data = frame.empty() ? std::as_bytes(std::span<const float>(params)) : std::as_bytes(frame);
        const VkDeviceSize paramsSize = data.size();
        VkBuffer paramsBuf = VK_NULL_HANDLE; VkDeviceMemory paramsMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateHostBuffer(paramsSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, paramsBuf, paramsMem));
        {
            void* mapped = nullptr;
            ASSERT_EQ(vkMapMemory(logicalDevice_, paramsMem, 0, paramsSize, 0, &mapped), VK_SUCCESS);
            std::memcpy(mapped, data.data(), static_cast<size_t>(paramsSize));
            vkUnmapMemory(logicalDevice_, paramsMem);
        }

        const Yeroket::Sdf::Kernels::GlyphOutlineInstance emptyGlyph{};
        const std::span<const Yeroket::Sdf::Kernels::GlyphOutlineInstance> glyphRows =
            glyphInstances.empty()
                ? std::span<const Yeroket::Sdf::Kernels::GlyphOutlineInstance>(&emptyGlyph, 1)
                : glyphInstances;
        // binding3Words, when given, is the whole payload of binding 3 (the packed baked rows).
        const void* glyphData = binding3Words.empty() ? static_cast<const void*>(glyphRows.data())
                                                      : static_cast<const void*>(binding3Words.data());
        const VkDeviceSize glyphSize = static_cast<VkDeviceSize>(
            binding3Words.empty() ? glyphRows.size_bytes() : binding3Words.size_bytes());
        VkBuffer glyphBuf = VK_NULL_HANDLE; VkDeviceMemory glyphMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateHostBuffer(glyphSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, glyphBuf, glyphMem));
        {
            void* mapped = nullptr;
            ASSERT_EQ(vkMapMemory(logicalDevice_, glyphMem, 0, glyphSize, 0, &mapped), VK_SUCCESS);
            std::memcpy(mapped, glyphData, static_cast<size_t>(glyphSize));
            vkUnmapMemory(logicalDevice_, glyphMem);
        }

        VkShaderModuleCreateInfo smci{};
        smci.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = spirv.size() * sizeof(uint32_t);
        smci.pCode    = spirv.data();
        VkShaderModule shaderModule = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &smci, nullptr, &shaderModule), VK_SUCCESS);

        VkDescriptorSetLayoutBinding bindings[4]{};
        for (uint32_t i = 0; i < 4; ++i) {
            bindings[i].binding         = i;
            bindings[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        }

        VkDescriptorSetLayoutCreateInfo dslci{};
        dslci.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslci.bindingCount = 4;
        dslci.pBindings    = bindings;
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateDescriptorSetLayout(logicalDevice_, &dslci, nullptr, &dsl), VK_SUCCESS);

        VkPipelineLayoutCreateInfo plci{};
        plci.sType          = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1;
        plci.pSetLayouts    = &dsl;
        VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &plci, nullptr, &pipelineLayout), VK_SUCCESS);

        VkComputePipelineCreateInfo cpci{};
        cpci.sType       = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = shaderModule;
        cpci.stage.pName  = "main";
        cpci.layout       = pipelineLayout;
        VkPipeline pipeline = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateComputePipelines(logicalDevice_, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline),
                  VK_SUCCESS);

        VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4};
        VkDescriptorPoolCreateInfo dpci{};
        dpci.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets       = 1;
        dpci.poolSizeCount = 1;
        dpci.pPoolSizes    = &poolSize;
        VkDescriptorPool descPool = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &dpci, nullptr, &descPool), VK_SUCCESS);

        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool     = descPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts        = &dsl;
        VkDescriptorSet descSet = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &dsai, &descSet), VK_SUCCESS);

        VkDescriptorBufferInfo infos[4]{{inBuf, 0, VK_WHOLE_SIZE}, {outBuf, 0, VK_WHOLE_SIZE},
                                        {paramsBuf, 0, VK_WHOLE_SIZE}, {glyphBuf, 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet writes[4]{};
        for (uint32_t i = 0; i < 4; ++i) {
            writes[i].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet          = descSet;
            writes[i].dstBinding      = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo     = &infos[i];
        }
        vkUpdateDescriptorSets(logicalDevice_, 4, writes, 0, nullptr);

        VkCommandBufferAllocateInfo cbai{};
        cbai.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool        = commandPool_;
        cbai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateCommandBuffers(logicalDevice_, &cbai, &cmd), VK_SUCCESS);

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        ASSERT_EQ(vkBeginCommandBuffer(cmd, &bi), VK_SUCCESS);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                 pipelineLayout, 0, 1, &descSet, 0, nullptr);
        const uint32_t groups = (pointCount + 63) / 64;
        vkCmdDispatch(cmd, groups, 1, 1);

        VkBufferMemoryBarrier toHost{};
        toHost.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        toHost.srcAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;
        toHost.dstAccessMask       = VK_ACCESS_HOST_READ_BIT;
        toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toHost.buffer              = outBuf;
        toHost.offset              = 0;
        toHost.size                = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, nullptr, 1, &toHost, 0, nullptr);

        ASSERT_EQ(vkEndCommandBuffer(cmd), VK_SUCCESS);

        VkSubmitInfo si{};
        si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers    = &cmd;

        ASSERT_TRUE(realGpuConfirmed_) << "ABORT: not a confirmed GPU target; refusing vkQueueSubmit.";
        ASSERT_EQ(vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE), VK_SUCCESS);
        ASSERT_EQ(vkQueueWaitIdle(queue_), VK_SUCCESS);

        outValues.resize(pointCount);
        void* mapped = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, outMem, 0, outSize, 0, &mapped), VK_SUCCESS);
        std::memcpy(outValues.data(), mapped, static_cast<size_t>(outSize));
        vkUnmapMemory(logicalDevice_, outMem);

        vkDeviceWaitIdle(logicalDevice_);
        vkDestroyDescriptorPool(logicalDevice_, descPool, nullptr);
        vkDestroyPipeline(logicalDevice_, pipeline, nullptr);
        vkDestroyPipelineLayout(logicalDevice_, pipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(logicalDevice_, dsl, nullptr);
        vkDestroyShaderModule(logicalDevice_, shaderModule, nullptr);
        vkDestroyBuffer(logicalDevice_, outBuf, nullptr);
        vkFreeMemory(logicalDevice_, outMem, nullptr);
        vkDestroyBuffer(logicalDevice_, inBuf, nullptr);
        vkFreeMemory(logicalDevice_, inMem, nullptr);
        vkDestroyBuffer(logicalDevice_, paramsBuf, nullptr);
        vkFreeMemory(logicalDevice_, paramsMem, nullptr);
        vkDestroyBuffer(logicalDevice_, glyphBuf, nullptr);
        vkFreeMemory(logicalDevice_, glyphMem, nullptr);
    }

    // Recipe-Diversity-Stress-Scene-Inc6 M1 — spatial-contract meta/resolve prototype variant
    // of DispatchAndReadback above: same shape, plus a 4th SSBO (binding 3) that reads back
    // the emitted function's second output per sample point (a scalar comes back in x). `spirv` must
    // have been compiled from ComposeComputeShaderWithSecondOutput (a 4-binding pipeline layout),
    // not the plain 3-binding ComposeComputeShader.
    void DispatchAndReadbackWithSecondOutput(const std::vector<uint32_t>& spirv,
                                              const std::vector<glm::vec3>& points,
                                              std::vector<float>& outValues,
                                              std::vector<glm::vec3>& outSecondValues,
                                              const std::array<float, 6>& params = {}) {
        ASSERT_TRUE(realGpuConfirmed_) << "ABORT: not a confirmed real GPU; refusing vkQueueSubmit.";
        ASSERT_FALSE(spirv.empty());

        const uint32_t pointCount = static_cast<uint32_t>(points.size());

        std::vector<glm::vec4> paddedPoints(pointCount);
        for (uint32_t i = 0; i < pointCount; ++i)
            paddedPoints[i] = glm::vec4(points[i], 0.0f);
        const VkDeviceSize inSize = static_cast<VkDeviceSize>(pointCount) * sizeof(glm::vec4);

        VkBuffer inBuf = VK_NULL_HANDLE; VkDeviceMemory inMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateHostBuffer(inSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, inBuf, inMem));
        {
            void* mapped = nullptr;
            ASSERT_EQ(vkMapMemory(logicalDevice_, inMem, 0, inSize, 0, &mapped), VK_SUCCESS);
            std::memcpy(mapped, paddedPoints.data(), static_cast<size_t>(inSize));
            vkUnmapMemory(logicalDevice_, inMem);
        }

        const VkDeviceSize outSize = static_cast<VkDeviceSize>(pointCount) * sizeof(float);
        VkBuffer outBuf = VK_NULL_HANDLE; VkDeviceMemory outMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateHostBuffer(outSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, outBuf, outMem));

        const VkDeviceSize paramsSize = params.size() * sizeof(float);
        VkBuffer paramsBuf = VK_NULL_HANDLE; VkDeviceMemory paramsMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateHostBuffer(paramsSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, paramsBuf, paramsMem));
        {
            void* mapped = nullptr;
            ASSERT_EQ(vkMapMemory(logicalDevice_, paramsMem, 0, paramsSize, 0, &mapped), VK_SUCCESS);
            std::memcpy(mapped, params.data(), static_cast<size_t>(paramsSize));
            vkUnmapMemory(logicalDevice_, paramsMem);
        }

        // 4th binding: declared-position readback (vec4-padded, same std430 convention as points).
        const VkDeviceSize declPosSize = static_cast<VkDeviceSize>(pointCount) * sizeof(glm::vec4);
        VkBuffer declPosBuf = VK_NULL_HANDLE; VkDeviceMemory declPosMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateHostBuffer(declPosSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, declPosBuf, declPosMem));

        VkShaderModuleCreateInfo smci{};
        smci.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = spirv.size() * sizeof(uint32_t);
        smci.pCode    = spirv.data();
        VkShaderModule shaderModule = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &smci, nullptr, &shaderModule), VK_SUCCESS);

        VkDescriptorSetLayoutBinding bindings[4]{};
        for (int i = 0; i < 4; ++i) {
            bindings[i].binding         = i;
            bindings[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        }

        VkDescriptorSetLayoutCreateInfo dslci{};
        dslci.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslci.bindingCount = 4;
        dslci.pBindings    = bindings;
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateDescriptorSetLayout(logicalDevice_, &dslci, nullptr, &dsl), VK_SUCCESS);

        VkPipelineLayoutCreateInfo plci{};
        plci.sType          = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1;
        plci.pSetLayouts    = &dsl;
        VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &plci, nullptr, &pipelineLayout), VK_SUCCESS);

        VkComputePipelineCreateInfo cpci{};
        cpci.sType       = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = shaderModule;
        cpci.stage.pName  = "main";
        cpci.layout       = pipelineLayout;
        VkPipeline pipeline = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateComputePipelines(logicalDevice_, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline),
                  VK_SUCCESS);

        VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4};
        VkDescriptorPoolCreateInfo dpci{};
        dpci.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets       = 1;
        dpci.poolSizeCount = 1;
        dpci.pPoolSizes    = &poolSize;
        VkDescriptorPool descPool = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &dpci, nullptr, &descPool), VK_SUCCESS);

        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool     = descPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts        = &dsl;
        VkDescriptorSet descSet = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &dsai, &descSet), VK_SUCCESS);

        VkDescriptorBufferInfo inInfo{inBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo outInfo{outBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo paramsInfo{paramsBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo declPosInfo{declPosBuf, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet writes[4]{};
        VkDescriptorBufferInfo* infos[4] = {&inInfo, &outInfo, &paramsInfo, &declPosInfo};
        for (int i = 0; i < 4; ++i) {
            writes[i].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet          = descSet;
            writes[i].dstBinding      = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo     = infos[i];
        }
        vkUpdateDescriptorSets(logicalDevice_, 4, writes, 0, nullptr);

        VkCommandBufferAllocateInfo cbai{};
        cbai.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool        = commandPool_;
        cbai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateCommandBuffers(logicalDevice_, &cbai, &cmd), VK_SUCCESS);

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        ASSERT_EQ(vkBeginCommandBuffer(cmd, &bi), VK_SUCCESS);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                 pipelineLayout, 0, 1, &descSet, 0, nullptr);
        const uint32_t groups = (pointCount + 63) / 64;
        vkCmdDispatch(cmd, groups, 1, 1);

        VkBufferMemoryBarrier toHost[2]{};
        for (int i = 0; i < 2; ++i) {
            toHost[i].sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            toHost[i].srcAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;
            toHost[i].dstAccessMask       = VK_ACCESS_HOST_READ_BIT;
            toHost[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toHost[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toHost[i].offset              = 0;
            toHost[i].size                = VK_WHOLE_SIZE;
        }
        toHost[0].buffer = outBuf;
        toHost[1].buffer = declPosBuf;
        vkCmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, nullptr, 2, toHost, 0, nullptr);

        ASSERT_EQ(vkEndCommandBuffer(cmd), VK_SUCCESS);

        VkSubmitInfo si{};
        si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers    = &cmd;

        ASSERT_TRUE(realGpuConfirmed_) << "ABORT: not a confirmed real GPU; refusing vkQueueSubmit.";
        ASSERT_EQ(vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE), VK_SUCCESS);
        ASSERT_EQ(vkQueueWaitIdle(queue_), VK_SUCCESS);

        outValues.resize(pointCount);
        void* mappedOut = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, outMem, 0, outSize, 0, &mappedOut), VK_SUCCESS);
        std::memcpy(outValues.data(), mappedOut, static_cast<size_t>(outSize));
        vkUnmapMemory(logicalDevice_, outMem);

        std::vector<glm::vec4> paddedDeclPos(pointCount);
        void* mappedDecl = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, declPosMem, 0, declPosSize, 0, &mappedDecl), VK_SUCCESS);
        std::memcpy(paddedDeclPos.data(), mappedDecl, static_cast<size_t>(declPosSize));
        vkUnmapMemory(logicalDevice_, declPosMem);
        outSecondValues.resize(pointCount);
        for (uint32_t i = 0; i < pointCount; ++i)
            outSecondValues[i] = glm::vec3(paddedDeclPos[i]);

        vkDeviceWaitIdle(logicalDevice_);
        vkDestroyDescriptorPool(logicalDevice_, descPool, nullptr);
        vkDestroyPipeline(logicalDevice_, pipeline, nullptr);
        vkDestroyPipelineLayout(logicalDevice_, pipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(logicalDevice_, dsl, nullptr);
        vkDestroyShaderModule(logicalDevice_, shaderModule, nullptr);
        vkDestroyBuffer(logicalDevice_, outBuf, nullptr);
        vkFreeMemory(logicalDevice_, outMem, nullptr);
        vkDestroyBuffer(logicalDevice_, inBuf, nullptr);
        vkFreeMemory(logicalDevice_, inMem, nullptr);
        vkDestroyBuffer(logicalDevice_, paramsBuf, nullptr);
        vkFreeMemory(logicalDevice_, paramsMem, nullptr);
        vkDestroyBuffer(logicalDevice_, declPosBuf, nullptr);
        vkFreeMemory(logicalDevice_, declPosMem, nullptr);
    }
};

} // namespace

// The second set of inputs for the corpus: no two are equal and none is zero. The fixture exporter's kTierParams holds the
// same numbers.
constexpr std::array<float, 6> kDistinctInputs = {1.5f, -2.25f, 7.5f, 0.75f, 42.0f, -0.5f};

// ---------------------------------------------------------------------------
// THE TEST — one program at a time (loop over the whole corpus inside a single
// TEST_F so a single SetUp/TearDown device lifetime is reused for all 88 programs).
// ---------------------------------------------------------------------------
// Use the actual production splice and binary word directory. Each dispatch in
// the sweep reuses exactly the same SPIR-V, including animated position reads.
TEST_F(RecipeGlslNumericalParityTest, CompiledPlacementAndMotionMatchTheCpuQueries) {
    using namespace Vixen::SVO::Recipe;
    using Vixen::SVO::RecipeRegistry;
    const auto compile = [](float radius, uint32_t material) {
        RecipeRegistry registry;
        RecipeRegistry::RecipeEntry pair{};
        pair.bytecode = {ParityCorpus::sphere(glm::vec3(-1, 0, 0), 0.75f),
                         ParityCorpus::pushParamOp(3), ParityCorpus::attachEmissionOp()};
        pair.planProgram = {ParityCorpus::sphere(glm::vec3(1, 0, 0), radius),
                            ParityCorpus::pushParamOp(7), ParityCorpus::attachEmissionOp()};
        pair.defaultMaterialId = material;
        EXPECT_EQ(registry.Register(10, pair), RecipeRegistry::RegisterResult::Ok);
        RecipeRegistry::RecipeEntry animated{};
        animated.bytecode = ParityCorpus::Make_InterpolateTransform_ValueFromParameter();
        EXPECT_EQ(registry.Register(11, animated), RecipeRegistry::RegisterResult::Ok);
        return registry;
    };
    const auto original = CompileRecipes(compile(0.5f, 13));
    std::ifstream kernels(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernels.good());
    std::ifstream layout(std::filesystem::path(VIXEN_RECIPE_GLYPH_BINDINGS_GLSL_PATH).parent_path()
                         / "Generated/BodyInstance.glsl");
    ASSERT_TRUE(layout.good());
    std::ostringstream source;
    source << "#version 450\n" << layout.rdbuf() << "\n" << kernels.rdbuf() << R"(
layout(local_size_x = 64) in;
layout(std430,binding=0) readonly buffer Points { vec4 points[]; };
layout(std430,binding=1) writeonly buffer Results { float results[]; };
layout(std430,binding=2) readonly buffer Inputs { BodyInstance bodies[]; };
layout(std430,binding=3) readonly buffer Words { float occupancyGrid[]; };
// VIXEN_UBER_RECIPE_SPLICE_MARKER
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= points.length()) return;
    uint material;
    float emission;
    vec3 p = points[i].xyz;
    BodyInstance body = bodies[1];
    float d = evalRecipeField(10u, p, body.recipeParams, material, emission);
    switch (i % 9u) {
        case 0u: results[i] = d; break;
        case 1u: results[i] = float(material); break;
        case 2u: results[i] = emission; break;
        case 3u: results[i] = evalRecipeField(body.recipeId, p, body.recipeParams); break;
        case 4u: results[i] = RecipeRootProbe(0.75, 0.25, -0.125, 0.5); break;
        case 6u: results[i] = body.previousRecipeParams[3]; break;
        case 7u: results[i] = float(body.recipeFrame); break;
        case 8u: results[i] = body.recipeBoundRadius; break;
        case 5u: results[i] = RecipeBracketRoot(0.25, 1.0, 0.25, -0.125); break;
    }
}
)";
    ShaderManagement::ShaderCompiler compiler;
    const auto module = compiler.Compile(ShaderManagement::ShaderStage::Compute,
        SpliceProceduralRecipesIntoSource(source.str(), original), "main", {});
    ASSERT_TRUE(module.success) << module.GetFullLog();
    std::vector<glm::vec3> points;
    for (int x = -12; x <= 12; ++x)
        points.insert(points.end(), 9, glm::vec3(x * 0.125f, 0.25f, -0.125f));
    Vixen::SVO::BodyInstanceGpu animated{};
    animated.material.recipeId = 11;
    animated.material.providerKind = 1;
    Vixen::SVO::RecipeFrameState start{{}, {}, 2};
    auto end = start;
    end.arguments[3] = 1;
    end.radius = 4;
    uint32_t frame = 0;
    for (const float phase : {0.0f, 0.5f, 1.0f}) {
        const auto material = 13u + static_cast<uint32_t>(phase * 4);
        const auto registry = compile(0.5f + phase, material);
        const auto compiled = CompileRecipes(registry);
        ASSERT_TRUE(original.SameCode(compiled));
        const auto emission = EvaluateWithEmission(DrawnProgram(*registry.Get(10)), points);
        ASSERT_EQ(emission.distances.size(), points.size());
        const auto motion = DrawnProgram(*registry.Get(11));
        std::array<float, 6> params{};
        const float previous = animated.material.recipeParams[3];
        ASSERT_TRUE(Vixen::SVO::AdvanceRecipeFrame(animated, ++frame, start, end, phase));
        std::copy_n(animated.material.recipeParams, params.size(), params.begin());
        EXPECT_EQ(params[3], phase);
        const Vixen::SVO::BodyInstanceMaterialGpu rows[] = {{}, animated.material};
        std::vector<uint32_t> words(compiled.words.size());
        std::memcpy(words.data(), compiled.words.data(), words.size() * sizeof(uint32_t));
        std::vector<float> actual;
        ASSERT_NO_FATAL_FAILURE(DispatchAndReadback(module.spirv, points, actual, {}, {}, words, rows));
        for (size_t i = 0; i < points.size(); i += 9) {
            SCOPED_TRACE("phase=" + std::to_string(phase) + " point=" + std::to_string(i));
            EXPECT_TRUE(NearlyEqual(actual[i], emission.distances[i]));
            EXPECT_EQ(actual[i+1], static_cast<float>(material));
            EXPECT_EQ(actual[i+2], emission.emissions[i]);
            EXPECT_TRUE(NearlyEqual(actual[i+3], evalRecipe(motion.data(), static_cast<uint32_t>(motion.size()),
                                                          points[i], params)));
            EXPECT_FLOAT_EQ(actual[i+6], previous);
            EXPECT_FLOAT_EQ(actual[i+7], float(frame));
            EXPECT_FLOAT_EQ(actual[i+8], 2 + 2 * phase);
            EXPECT_FLOAT_EQ(actual[i+4], Yeroket::Sdf::Kernels::RecipeRootProbe(0.75f, 0.25f, -0.125f, 0.5f));
            EXPECT_FLOAT_EQ(actual[i+5], Yeroket::Sdf::Kernels::RecipeBracketRoot(0.25f, 1.f, 0.25f, -0.125f));
        }
    }
}

TEST_F(RecipeGlslNumericalParityTest, GlslMatchesCpuEvalAcrossCorpus) {
    const std::vector<glm::vec3> samplePoints = BuildSamplePoints();
    const auto corpus = Vixen::SVO::Recipe::ParityCorpus::GetAll();
    ASSERT_FALSE(corpus.empty());

    ShaderManagement::ShaderCompiler compiler;

    // Step 1: read the vendored SdfCoreKernels GLSL (host-side).
    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good())
        << "Cannot open vendored GLSL: " << SDF_CORE_KERNELS_GLSL_PATH;
    std::ostringstream kss;
    kss << kernelFile.rdbuf();
    const std::string sdfCoreGlsl = kss.str();

    for (const auto& entry : corpus) {
        SCOPED_TRACE("corpus program: " + entry.name);

        // (1) Emit the GLSL field function and compile it once. (Gate B, every corpus program evaluated on the CPU, emitted and
        // compiled without a GPU, is the RecipeGlslCompiles test in this file.)
        const std::string fieldFn = Vixen::SVO::Recipe::RecipeGpuField(
            entry.program.data(),
            static_cast<uint32_t>(entry.program.size()),
            /*recipeId=*/0);
        const std::string shaderSrc = ComposeComputeShader(sdfCoreGlsl, fieldFn);

        ShaderManagement::CompilationOptions opts;
        opts.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
        auto compOut = compiler.Compile(ShaderManagement::ShaderStage::Compute, shaderSrc, "main", opts);
        ASSERT_TRUE(compOut.success)
            << "GLSL compile failed for corpus program '" << entry.name << "':\n"
            << compOut.GetFullLog()
            << "\n--- emitted field function ---\n" << fieldFn
            << "\n--- full composed source (first 3000 chars) ---\n"
            << shaderSrc.substr(0, 3000);
        ASSERT_FALSE(compOut.spirv.empty());

        // (2) Compare the GPU with the CPU, first with every input at zero and then with inputs that all differ.
        for (const auto& params : {std::array<float, 6>{}, kDistinctInputs}) {
            SCOPED_TRACE("first input: " + std::to_string(params[0]));
            std::vector<float> gpuValues;
            ASSERT_NO_FATAL_FAILURE(DispatchAndReadback(compOut.spirv, samplePoints, gpuValues, params));
            ASSERT_EQ(gpuValues.size(), samplePoints.size());
            for (size_t i = 0; i < samplePoints.size(); ++i) {
                const float cpu = Vixen::SVO::Recipe::evalRecipe(
                    entry.program.data(), static_cast<uint32_t>(entry.program.size()), samplePoints[i], params);
                EXPECT_TRUE(NearlyEqual(gpuValues[i], cpu))
                    << "Mismatch for corpus program '" << entry.name << "' at point ("
                    << samplePoints[i].x << ", " << samplePoints[i].y << ", " << samplePoints[i].z
                    << "): gpu=" << gpuValues[i] << " cpu=" << cpu
                    << " |diff|=" << std::fabs(gpuValues[i] - cpu);
            }
        }
    }
}

TEST_F(RecipeGlslNumericalParityTest, GlyphOutlineBucketMatchesCpu) {
    using GlyphInstance = Yeroket::Sdf::Kernels::GlyphOutlineInstance;
    using GlyphSegment = Yeroket::Sdf::Kernels::PathSegment;

    auto appendContour = [](GlyphInstance& glyph, std::initializer_list<glm::vec2> vertices) {
        ASSERT_GE(vertices.size(), 3U);
        for (size_t i = 0; i < vertices.size(); ++i) {
            ASSERT_LT(glyph.SegmentCount, std::size(glyph.Segments));
            const auto current = *(vertices.begin() + static_cast<std::ptrdiff_t>(i));
            const auto next = *(vertices.begin() + static_cast<std::ptrdiff_t>((i + 1) % vertices.size()));
            GlyphSegment segment{};
            segment.P0.X = current.x; segment.P0.Y = current.y;
            segment.P1.X = next.x;    segment.P1.Y = next.y;
            segment.P2.X = next.x;    segment.P2.Y = next.y;
            segment.P3.X = next.x;    segment.P3.Y = next.y;
            segment.Kind = 0U;
            segment.ContourStart = i == 0U ? 1U : 0U;
            glyph.Segments[glyph.SegmentCount++] = segment;
        }
    };

    auto makeGlyph = [&](bool doubleHole) {
        GlyphInstance glyph{};
        glyph.BoundsMin.X = -1.0f; glyph.BoundsMin.Y = doubleHole ? -1.0f : -1.4f;
        glyph.BoundsMax.X = 1.0f;  glyph.BoundsMax.Y = 1.0f;
        glyph.FillRule = 0U; // FreeType's non-zero winding rule.
        appendContour(glyph, {{-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f}});
        if (doubleHole) {
            appendContour(glyph, {{-0.3f, 0.18f}, {-0.3f, 0.62f}, {0.3f, 0.62f}, {0.3f, 0.18f}});
            appendContour(glyph, {{-0.3f, -0.62f}, {-0.3f, -0.18f}, {0.3f, -0.18f}, {0.3f, -0.62f}});
        } else {
            appendContour(glyph, {{-0.4f, -0.4f}, {-0.4f, 0.4f}, {0.4f, 0.4f}, {0.4f, -0.4f}});
            // Keep the closed winding while exercising the actual quadratic and cubic
            // evaluator branches used by FreeType outlines.
            glyph.Segments[0].Kind = 2U;
            glyph.Segments[0].P1.X = -0.5f; glyph.Segments[0].P1.Y = -1.35f;
            glyph.Segments[0].P2.X = 0.5f;  glyph.Segments[0].P2.Y = -1.35f;
            glyph.Segments[7].Kind = 1U;
            glyph.Segments[7].P1.X = 0.0f;  glyph.Segments[7].P1.Y = -0.62f;
            glyph.Segments[7].P2.X = -0.4f;  glyph.Segments[7].P2.Y = -0.4f;
            glyph.Segments[7].P3.X = -0.4f;  glyph.Segments[7].P3.Y = -0.4f;
        }
        return glyph;
    };

    std::array<GlyphInstance, 2> glyphInstances{makeGlyph(false), makeGlyph(true)};
    const std::span<const GlyphInstance> glyphRows(glyphInstances);

    ShaderManagement::ShaderPreprocessor glyphPreprocessor;
    const auto glyphSource = glyphPreprocessor.PreprocessFile(GLYPH_OUTLINE_INSTANCE_GLSL_PATH);
    ASSERT_TRUE(glyphSource.success) << "Cannot resolve generated glyph layout: "
                                     << GLYPH_OUTLINE_INSTANCE_GLSL_PATH << ": " << glyphSource.errorMessage;
    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good()) << "Cannot open generated SDF kernels: "
                                   << SDF_CORE_KERNELS_GLSL_PATH;
    std::ostringstream kernelSource;
    kernelSource << kernelFile.rdbuf();

    const std::array<std::vector<glm::vec3>, 2> samples{{
        {{0.7f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, {1.5f, 0.0f, 0.0f}},
        {{0.0f, 0.4f, 0.0f}, {0.0f, -0.4f, 0.0f}, {0.0f, 0.0f, 0.0f}, {1.5f, 0.0f, 0.0f}},
    }};
    const std::array<std::array<float, 4>, 2> expectedSigns{{
        {{-1.0f, 1.0f, 1.0f, 0.0f}},
        {{1.0f, 1.0f, -1.0f, 1.0f}},
    }};

    ShaderManagement::ShaderCompiler compiler;
    for (uint32_t glyphIndex = 0; glyphIndex < glyphInstances.size(); ++glyphIndex) {
        SCOPED_TRACE(glyphIndex == 0 ? "o: one winding hole" : "8: two winding holes");
        SdfInstruction instruction{};
        instruction.opCode = static_cast<uint8_t>(SdfOpCode::GlyphOutline);
        instruction.data[0] = std::bit_cast<float>(glyphIndex);

        std::vector<float> cpuValues(samples[glyphIndex].size());
        for (size_t i = 0; i < samples[glyphIndex].size(); ++i) {
            cpuValues[i] = Vixen::SVO::Recipe::evalRecipe(
                &instruction, 1U, samples[glyphIndex][i], std::span<const float>{}, nullptr, nullptr, glyphRows);
            EXPECT_EQ(std::signbit(cpuValues[i]), expectedSigns[glyphIndex][i] < 0.0f)
                << "wrong fill sign at sample " << i << ": " << cpuValues[i];
        }

        const std::string fieldFn = Vixen::SVO::Recipe::RecipeGpuField(
            &instruction, 1U, /*recipeId=*/0, false, nullptr, glyphRows);
        const std::string shaderSource = ComposeGlyphComputeShader(
            glyphSource.processedSource, kernelSource.str(), fieldFn);
        ShaderManagement::CompilationOptions options;
        options.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
        auto compiled = compiler.Compile(ShaderManagement::ShaderStage::Compute, shaderSource, "main", options);
        ASSERT_TRUE(compiled.success) << compiled.GetFullLog() << "\n--- emitted function ---\n" << fieldFn;
        ASSERT_FALSE(compiled.spirv.empty());

        std::vector<float> gpuValues;
        ASSERT_NO_FATAL_FAILURE(DispatchAndReadback(
            compiled.spirv, samples[glyphIndex], gpuValues, {}, glyphRows));
        ASSERT_EQ(gpuValues.size(), cpuValues.size());
        for (size_t i = 0; i < gpuValues.size(); ++i) {
            EXPECT_TRUE(NearlyEqual(gpuValues[i], cpuValues[i]))
                << "distance mismatch at sample " << i << ": gpu=" << gpuValues[i]
                << " cpu=" << cpuValues[i] << " |diff|=" << std::fabs(gpuValues[i] - cpuValues[i]);
        }
    }
}

// R892.14 / R619.1: the shader walk over baked glyph rows against its CPU face, on the packed
// words both read. The shader text is the production walk, cut out of RecipeGlyphBindings.glsl.
// The sign must agree at every sample that is not on the outline. The distance may differ by the
// rounding the GPU is allowed in a division and a square root: the projection onto a chord
// subtracts numbers of the size of the sample coordinates, so the bound is two units in the
// last place of the larger coordinate. The test prints how many samples are bit-equal.
TEST_F(RecipeGlslNumericalParityTest, BakedGlyphRowsMatchTheCpuFace) {
    using namespace Vixen::SVO::Recipe;
    std::ifstream bindingsFile(VIXEN_RECIPE_GLYPH_BINDINGS_GLSL_PATH);
    ASSERT_TRUE(bindingsFile.good()) << VIXEN_RECIPE_GLYPH_BINDINGS_GLSL_PATH;
    std::ostringstream bindings;
    bindings << bindingsFile.rdbuf();
    const std::string bindingsText = bindings.str();
    // Compile the same guarded walk as a specialized recipe. Starting at the
    // function declaration would copy the closing #endif without its #if.
    const size_t walkBegin = bindingsText.find("#if !defined(YK_RECIPE_SPECIALIZED)");
    const size_t walkEnd = bindingsText.find("// Rename the fixed-capacity generated helper below.");
    ASSERT_NE(walkBegin, std::string::npos);
    ASSERT_NE(walkEnd, std::string::npos);
    ASSERT_LT(walkBegin, walkEnd);
    const std::string shaderSource = std::string("#version 450\n#extension GL_EXT_control_flow_attributes : enable\n") +
        "layout(set = 0, binding = 3, std430) readonly buffer GlyphOutlineFlatBuffer { uint glyphOutlineWords[]; };\n" +
        "#define YK_RECIPE_SPECIALIZED 1\n#define YK_RECIPE_NEEDS_SdfCore_GlyphOutlineBounded 1\n" +
        bindingsText.substr(walkBegin, walkEnd - walkBegin) + R"GLSL(
layout(local_size_x = 64) in;
layout(set = 0, binding = 0, std430) readonly buffer InPoints { vec4 points[]; };
layout(set = 0, binding = 1, std430) writeonly buffer OutValues { float values[]; };
layout(set = 0, binding = 2, std430) readonly buffer InParams { float params[6]; };
void main() {
    if (gl_GlobalInvocationID.x >= points.length()) return;
    values[gl_GlobalInvocationID.x] = SdfCore_GlyphOutlineBounded(points[gl_GlobalInvocationID.x].xyz, uint(params[0]));
}
)GLSL";
    ShaderManagement::ShaderCompiler compiler;
    ShaderManagement::CompilationOptions options;
    options.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
    auto compiled = compiler.Compile(ShaderManagement::ShaderStage::Compute, shaderSource, "main", options);
    ASSERT_TRUE(compiled.success) << compiled.GetFullLog();

    struct Font { const char* name; const char* image; float fontPerRow; };
    const Font fonts[] = {{"Lato", GLYPH_BAKE_LATO_IMAGE, 2000.0f / 1536.0f},
                          {"NotoSansArabic", GLYPH_BAKE_NOTO_IMAGE, 1000.0f / 1536.0f}};
    std::vector<GlyphBakedRow> rows;
    std::vector<std::shared_ptr<const GlyphBakeImage>> images;
    for (const Font& font : fonts) {
        std::string error;
        auto image = GlyphBakeImage::Load(font.image, &error);
        ASSERT_NE(image, nullptr) << error;
        images.push_back(image);
        auto face = std::make_shared<GlyphBakeFace>();
        face->name = font.name;
        face->images.push_back(image);
        std::vector<std::uint32_t> ids;
        for (std::uint32_t glyphId = 0; glyphId < image->GlyphCount(); ++glyphId)
            if (!image->Block(glyphId).empty()) ids.push_back(glyphId);
        ASSERT_GT(ids.size(), 400u);
        // Forty glyphs spread over the font, each alone in a row, then one row of four.
        for (std::size_t pick = 0; pick < 40; ++pick)
            rows.push_back({face, font.fontPerRow, {{ids[pick * ids.size() / 40], 0.0f, 0.0f}}});
        rows.push_back({face, font.fontPerRow, {{ids[ids.size() / 7], -1400.0f, 30.0f}, {ids[ids.size() / 5], 0.0f, 0.0f},
                                                {ids[ids.size() / 3], 1500.0f, -50.0f}, {ids[ids.size() / 2], 3100.0f, 0.0f}}});
    }
    std::vector<std::uint32_t> stream;
    std::string error;
    ASSERT_TRUE(BuildGlyphBakeStream(rows, {}, stream, &error)) << error;

    std::uint64_t samples = 0, bitEqual = 0, signMismatches = 0, beyondTolerance = 0, inside = 0, chords = 0;
    float worstDifference = 0.0f, worstAllowed = 0.0f;
    std::uint32_t state = 2026u;
    for (std::uint32_t rowIndex = 0; rowIndex < rows.size(); ++rowIndex) {
        const GlyphBakeImage& image = *images[rowIndex < 41 ? 0 : 1];
        float minX, minY, maxX, maxY;
        ASSERT_TRUE(rows[rowIndex].Bounds(image, minX, minY, maxX, maxY));
        const float margin = 0.2f * std::max(maxX - minX, maxY - minY);
        std::vector<glm::vec3> points(4096);
        for (glm::vec3& point : points) {
            auto next = [&state]() { state = state * 1664525u + 1013904223u; return static_cast<float>(state >> 8) / 16777216.0f; };
            point = {minX - margin + next() * (maxX - minX + 2.0f * margin),
                     minY - margin + next() * (maxY - minY + 2.0f * margin), 0.0f};
        }
        std::vector<float> gpuValues;
        std::array<float, 6> params{};
        params[0] = static_cast<float>(rowIndex);
        ASSERT_NO_FATAL_FAILURE(DispatchAndReadback(compiled.spirv, points, gpuValues, params, {}, stream));
        ASSERT_EQ(gpuValues.size(), points.size());
        for (std::size_t i = 0; i < points.size(); ++i) {
            const float cpu = EvaluateGlyphBakeRow(stream, rowIndex, points[i].x, points[i].y, &chords);
            const float gpu = gpuValues[i];
            ++samples;
            inside += cpu < 0.0f ? 1u : 0u;
            const std::uint32_t cpuBits = std::bit_cast<std::uint32_t>(cpu), gpuBits = std::bit_cast<std::uint32_t>(gpu);
            if (cpuBits == gpuBits) { ++bitEqual; continue; }
            const bool onOutline = std::fabs(cpu) <= 1e-3f && std::fabs(gpu) <= 1e-3f;
            if (std::signbit(cpu) != std::signbit(gpu)) {
                if (!onOutline && ++signMismatches <= 5)
                    ADD_FAILURE() << "sign differs in row " << rowIndex << " at (" << points[i].x << ", " << points[i].y
                                  << "): cpu " << cpu << " gpu " << gpu;
                continue;
            }
            const float coordinate = std::max(1.0f, std::max(std::fabs(points[i].x), std::fabs(points[i].y)));
            const float allowed = 2.0f * coordinate * std::numeric_limits<float>::epsilon() + 1e-6f * std::fabs(cpu);
            if (std::fabs(cpu - gpu) > worstDifference) { worstDifference = std::fabs(cpu - gpu); worstAllowed = allowed; }
            if (std::fabs(cpu - gpu) > allowed && ++beyondTolerance <= 5)
                ADD_FAILURE() << "distance differs in row " << rowIndex << " at (" << points[i].x << ", " << points[i].y
                              << "): cpu " << cpu << " gpu " << gpu;
        }
    }
    std::printf("[GLYPH_BAKE_GPU] rows=%zu samples=%llu bit_equal=%llu sign_mismatches=%llu beyond_tolerance=%llu "
                "worst_difference=%.3g (allowed there %.3g, row units) inside=%llu chords_per_sample=%.2f\n",
                rows.size(), static_cast<unsigned long long>(samples), static_cast<unsigned long long>(bitEqual),
                static_cast<unsigned long long>(signMismatches), static_cast<unsigned long long>(beyondTolerance),
                static_cast<double>(worstDifference), static_cast<double>(worstAllowed),
                static_cast<unsigned long long>(inside), static_cast<double>(chords) / static_cast<double>(samples));
    EXPECT_EQ(signMismatches, 0u);
    EXPECT_EQ(beyondTolerance, 0u);
    EXPECT_GT(inside, samples / 20u);
}

TEST_F(RecipeGlslNumericalParityTest, Hash32GoldenVectorsMatchCpuAndGpuBitwise) {
    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good()) << "Cannot open vendored GLSL: " << SDF_CORE_KERNELS_GLSL_PATH;
    std::ostringstream kss;
    kss << kernelFile.rdbuf();
    const std::string sdfCoreGlsl = kss.str();
    ShaderManagement::ShaderCompiler compiler;
    ShaderManagement::CompilationOptions opts;
    opts.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;

    const std::array<SdfInstruction, 2> hashProgram = {
        ReadParamU32Instruction(0), Hash32Instruction(),
    };
    const std::string hashFn = Vixen::SVO::Recipe::RecipeGpuField(
        hashProgram.data(), static_cast<uint32_t>(hashProgram.size()), 0);
    const auto hashSpirv = compiler.Compile(
        ShaderManagement::ShaderStage::Compute, ComposeComputeShader(sdfCoreGlsl, hashFn), "main", opts);
    ASSERT_TRUE(hashSpirv.success) << hashSpirv.GetFullLog();
    ASSERT_FALSE(hashSpirv.spirv.empty());

    const std::vector<glm::vec3> onePoint = {glm::vec3(0.0f)};
    for (const auto& vector : Vixen::SVO::Recipe::TestVectors::Hash32GoldenVectors) {
        std::array<float, 6> params{};
        params[0] = std::bit_cast<float>(vector.input);
        const float cpu = Vixen::SVO::Recipe::evalRecipe(
            hashProgram.data(), static_cast<uint32_t>(hashProgram.size()), onePoint[0],
            std::span<const float>(params.data(), params.size()));
        EXPECT_EQ(std::bit_cast<uint32_t>(cpu), vector.expected)
            << "CPU Hash32 input 0x" << std::hex << vector.input;

        std::vector<float> gpu;
        ASSERT_NO_FATAL_FAILURE(DispatchAndReadback(hashSpirv.spirv, onePoint, gpu, params));
        ASSERT_EQ(gpu.size(), 1u);
        EXPECT_EQ(std::bit_cast<uint32_t>(gpu[0]), vector.expected)
            << "GPU Hash32 input 0x" << std::hex << vector.input;
    }

    const std::array<SdfInstruction, 3> combineProgram = {
        ReadParamU32Instruction(0), ReadParamU32Instruction(1), Hash32CombineInstruction(),
    };
    const std::string combineFn = Vixen::SVO::Recipe::RecipeGpuField(
        combineProgram.data(), static_cast<uint32_t>(combineProgram.size()), 0);
    const auto combineSpirv = compiler.Compile(
        ShaderManagement::ShaderStage::Compute, ComposeComputeShader(sdfCoreGlsl, combineFn), "main", opts);
    ASSERT_TRUE(combineSpirv.success) << combineSpirv.GetFullLog();
    ASSERT_FALSE(combineSpirv.spirv.empty());
    for (const auto& vector : Vixen::SVO::Recipe::TestVectors::Hash32CombineGoldenVectors) {
        std::array<float, 6> params{};
        params[0] = std::bit_cast<float>(vector.state);
        params[1] = std::bit_cast<float>(vector.value);
        const float cpu = Vixen::SVO::Recipe::evalRecipe(
            combineProgram.data(), static_cast<uint32_t>(combineProgram.size()), onePoint[0],
            std::span<const float>(params.data(), params.size()));
        EXPECT_EQ(std::bit_cast<uint32_t>(cpu), vector.expected)
            << "CPU Hash32Combine state 0x" << std::hex << vector.state;

        std::vector<float> gpu;
        ASSERT_NO_FATAL_FAILURE(DispatchAndReadback(combineSpirv.spirv, onePoint, gpu, params));
        ASSERT_EQ(gpu.size(), 1u);
        EXPECT_EQ(std::bit_cast<uint32_t>(gpu[0]), vector.expected)
            << "GPU Hash32Combine state 0x" << std::hex << vector.state;
    }

    const auto foldProgram = BodySeedFoldProgram();
    const std::string foldFn = Vixen::SVO::Recipe::RecipeGpuField(
        foldProgram.data(), static_cast<uint32_t>(foldProgram.size()), 0);
    const auto foldSpirv = compiler.Compile(
        ShaderManagement::ShaderStage::Compute, ComposeComputeShader(sdfCoreGlsl, foldFn), "main", opts);
    ASSERT_TRUE(foldSpirv.success) << foldSpirv.GetFullLog();
    ASSERT_FALSE(foldSpirv.spirv.empty());
    const std::array<float, 6> foldParams = {
        std::bit_cast<float>(0x12345678u), std::bit_cast<float>(3u),
        std::bit_cast<float>(static_cast<uint32_t>(-4)), std::bit_cast<float>(7u),
        std::bit_cast<float>(12u), std::bit_cast<float>(0xdeadbeefu),
    };
    const float foldCpu = Vixen::SVO::Recipe::evalRecipe(
        foldProgram.data(), static_cast<uint32_t>(foldProgram.size()), onePoint[0],
        std::span<const float>(foldParams.data(), foldParams.size()));
    EXPECT_EQ(std::bit_cast<uint32_t>(foldCpu), Vixen::SVO::Recipe::TestVectors::BodySeedFoldExpected);
    std::vector<float> foldGpu;
    ASSERT_NO_FATAL_FAILURE(DispatchAndReadback(foldSpirv.spirv, onePoint, foldGpu, foldParams));
    ASSERT_EQ(foldGpu.size(), 1u);
    EXPECT_EQ(std::bit_cast<uint32_t>(foldGpu[0]), Vixen::SVO::Recipe::TestVectors::BodySeedFoldExpected);
}

TEST_F(RecipeGlslNumericalParityTest, TypedRecipeValueGoldenVectorsMatchCpuAndGpu) {
    enum class InputType { Float, U32, Q16, DirectU32, DirectQ16 };
    struct Vector {
        SdfOpCode opcode;
        InputType inputType;
        bool binary;
        bool outputFloat;
        uint32_t a;
        uint32_t b;
        uint32_t expectedRaw;
        float floatInput;
        float expectedFloat;
    };
    const std::vector<Vector> vectors = {
        {SdfOpCode::ReadParamU32, InputType::DirectU32, false, false, 0xffffffffu, 0u, 0xffffffffu, 0, 0},
        {SdfOpCode::ReadParamQ16, InputType::DirectQ16, false, false, 0x80000000u, 0u, 0x80000000u, 0, 0},
        {SdfOpCode::U32Add, InputType::U32, true, false, 0xffffffffu, 1u, 0u, 0, 0},
        {SdfOpCode::U32Sub, InputType::U32, true, false, 0u, 1u, 0xffffffffu, 0, 0},
        {SdfOpCode::U32Mul, InputType::U32, true, false, 0x10000u, 0x10000u, 0u, 0, 0},
        {SdfOpCode::U32Min, InputType::U32, true, false, 9u, 4u, 4u, 0, 0},
        {SdfOpCode::U32Max, InputType::U32, true, false, 9u, 4u, 9u, 0, 0},
        {SdfOpCode::U32Equal, InputType::U32, true, false, 9u, 9u, 1u, 0, 0},
        {SdfOpCode::U32NotEqual, InputType::U32, true, false, 9u, 4u, 1u, 0, 0},
        {SdfOpCode::U32Less, InputType::U32, true, false, 4u, 9u, 1u, 0, 0},
        {SdfOpCode::U32LessEqual, InputType::U32, true, false, 9u, 9u, 1u, 0, 0},
        {SdfOpCode::U32Greater, InputType::U32, true, false, 9u, 4u, 1u, 0, 0},
        {SdfOpCode::U32GreaterEqual, InputType::U32, true, false, 9u, 9u, 1u, 0, 0},
        {SdfOpCode::Q16Add, InputType::Q16, true, false, 0x7fffffffu, 1u, 0x7fffffffu, 0, 0},
        {SdfOpCode::Q16Sub, InputType::Q16, true, false, 0x80000000u, 1u, 0x80000000u, 0, 0},
        {SdfOpCode::Q16Mul, InputType::Q16, true, false, 1u, 32768u, 0u, 0, 0},
        {SdfOpCode::Q16Mul, InputType::Q16, true, false, 3u, 32768u, 2u, 0, 0},
        {SdfOpCode::Q16Mul, InputType::Q16, true, false, 0xffffffffu, 32768u, 0u, 0, 0},
        {SdfOpCode::Q16Mul, InputType::Q16, true, false, 0xfffffffdu, 32768u, 0xfffffffeu, 0, 0},
        {SdfOpCode::Q16Mul, InputType::Q16, true, false, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0, 0},
        {SdfOpCode::Q16Mul, InputType::Q16, true, false, 0x80000000u, 0x7fffffffu, 0x80000000u, 0, 0},
        {SdfOpCode::Q16Min, InputType::Q16, true, false, 0xffff0000u, 0x00020000u, 0xffff0000u, 0, 0},
        {SdfOpCode::Q16Max, InputType::Q16, true, false, 0xffff0000u, 0x00020000u, 0x00020000u, 0, 0},
        {SdfOpCode::Q16Equal, InputType::Q16, true, false, 0x00020000u, 0x00020000u, 1u, 0, 0},
        {SdfOpCode::Q16NotEqual, InputType::Q16, true, false, 0x00020000u, 0xffff0000u, 1u, 0, 0},
        {SdfOpCode::Q16Less, InputType::Q16, true, false, 0xffff0000u, 0x00020000u, 1u, 0, 0},
        {SdfOpCode::Q16LessEqual, InputType::Q16, true, false, 0xffff0000u, 0xffff0000u, 1u, 0, 0},
        {SdfOpCode::Q16Greater, InputType::Q16, true, false, 0x00020000u, 0xffff0000u, 1u, 0, 0},
        {SdfOpCode::Q16GreaterEqual, InputType::Q16, true, false, 0x00020000u, 0x00020000u, 1u, 0, 0},
        {SdfOpCode::FloatToQ16, InputType::Float, false, false, 0, 0, 0u, 0x1.0p-17f, 0},
        {SdfOpCode::FloatToQ16, InputType::Float, false, false, 0, 0, 2u, 0x3.0p-17f, 0},
        {SdfOpCode::FloatToQ16, InputType::Float, false, false, 0, 0, 0u, -0x1.0p-17f, 0},
        {SdfOpCode::FloatToQ16, InputType::Float, false, false, 0, 0, 0xfffffffeu, -0x3.0p-17f, 0},
        {SdfOpCode::FloatToQ16, InputType::Float, false, false, 0, 0, 0x7fffffffu, 32768.0f, 0},
        {SdfOpCode::FloatToQ16, InputType::Float, false, false, 0, 0, 0x80000000u, -32769.0f, 0},
        {SdfOpCode::FloatToQ16, InputType::Float, false, false, 0, 0, 0u, std::numeric_limits<float>::quiet_NaN(), 0},
        {SdfOpCode::FloatToQ16, InputType::Float, false, false, 0, 0, 0x7fffffffu, std::numeric_limits<float>::infinity(), 0},
        {SdfOpCode::FloatToQ16, InputType::Float, false, false, 0, 0, 0x80000000u, -std::numeric_limits<float>::infinity(), 0},
        {SdfOpCode::Q16ToFloat, InputType::Q16, false, true, 0xffff4000u, 0, 0, 0, -0.75f},
        {SdfOpCode::U32ToQ16, InputType::U32, false, false, 0xffffffffu, 0, 0x7fffffffu, 0, 0},
        {SdfOpCode::Q16ToU32, InputType::Q16, false, false, 0xffff0000u, 0, 0u, 0, 0},
        {SdfOpCode::Q16ToU32, InputType::Q16, false, false, 0x00018000u, 0, 2u, 0, 0},
        {SdfOpCode::Q16ToU32, InputType::Q16, false, false, 0x00028000u, 0, 2u, 0, 0},
        {SdfOpCode::Q16ToU32, InputType::Q16, false, false, 0x7fffffffu, 0, 32768u, 0, 0},
        {SdfOpCode::U32ToFloat, InputType::U32, false, true, 16777217u, 0, 0, 0, 16777216.0f},
    };

    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good()) << "Cannot open vendored GLSL: " << SDF_CORE_KERNELS_GLSL_PATH;
    std::ostringstream kss;
    kss << kernelFile.rdbuf();
    const std::string sdfCoreGlsl = kss.str();
    ShaderManagement::ShaderCompiler compiler;
    ShaderManagement::CompilationOptions opts;
    opts.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
    const std::vector<glm::vec3> onePoint = {glm::vec3(0.0f)};
    std::map<int, std::vector<uint32_t>> compiledPrograms;

    auto makeProgram = [](const Vector& vector) {
        std::vector<SdfInstruction> program;
        if (vector.inputType == InputType::DirectU32) {
            program.push_back(ReadParamU32Instruction(0));
            return program;
        }
        if (vector.inputType == InputType::DirectQ16) {
            program.push_back(ReadParamQ16Instruction(0));
            return program;
        }
        switch (vector.inputType) {
            case InputType::Float: program.push_back(ReadParamInstruction(0)); break;
            case InputType::U32: program.push_back(ReadParamU32Instruction(0)); break;
            case InputType::Q16: program.push_back(ReadParamQ16Instruction(0)); break;
            case InputType::DirectU32:
            case InputType::DirectQ16: break;
        }
        if (vector.binary) {
            if (vector.inputType == InputType::U32)
                program.push_back(ReadParamU32Instruction(1));
            else
                program.push_back(ReadParamQ16Instruction(1));
        }
        SdfInstruction operation{};
        operation.opCode = static_cast<uint8_t>(vector.opcode);
        program.push_back(operation);
        return program;
    };

    for (const Vector& vector : vectors) {
        const int key = static_cast<int>(vector.opcode);
        if (!compiledPrograms.contains(key)) {
            const std::vector<SdfInstruction> program = makeProgram(vector);
            const std::string fieldFn = Vixen::SVO::Recipe::RecipeGpuField(
                program.data(), static_cast<uint32_t>(program.size()), 0);
            const auto compiled = compiler.Compile(
                ShaderManagement::ShaderStage::Compute,
                ComposeComputeShader(sdfCoreGlsl, fieldFn), "main", opts);
            ASSERT_TRUE(compiled.success) << static_cast<int>(vector.opcode) << ": " << compiled.GetFullLog();
            ASSERT_FALSE(compiled.spirv.empty());
            compiledPrograms.emplace(key, compiled.spirv);
        }

        const std::vector<SdfInstruction> program = makeProgram(vector);
        std::array<float, 6> params{};
        params[0] = vector.inputType == InputType::Float
            ? vector.floatInput : std::bit_cast<float>(vector.a);
        if (vector.binary)
            params[1] = std::bit_cast<float>(vector.b);
        const float cpu = Vixen::SVO::Recipe::evalRecipe(
            program.data(), static_cast<uint32_t>(program.size()), onePoint[0],
            std::span<const float>(params.data(), params.size()));
        std::vector<float> gpu;
        ASSERT_NO_FATAL_FAILURE(DispatchAndReadback(compiledPrograms.at(key), onePoint, gpu, params));
        ASSERT_EQ(gpu.size(), 1u);
        if (vector.outputFloat) {
            EXPECT_EQ(cpu, vector.expectedFloat) << static_cast<int>(vector.opcode);
            EXPECT_EQ(gpu[0], vector.expectedFloat) << static_cast<int>(vector.opcode);
            EXPECT_EQ(gpu[0], cpu) << static_cast<int>(vector.opcode);
        } else {
            EXPECT_EQ(std::bit_cast<uint32_t>(cpu), vector.expectedRaw) << static_cast<int>(vector.opcode);
            EXPECT_EQ(std::bit_cast<uint32_t>(gpu[0]), vector.expectedRaw) << static_cast<int>(vector.opcode);
            EXPECT_EQ(std::bit_cast<uint32_t>(gpu[0]), std::bit_cast<uint32_t>(cpu))
                << static_cast<int>(vector.opcode);
        }
    }
}

// ---------------------------------------------------------------------------
// Recipe-Parameterization M2 Task 7 — the harder, more important check: compile ONE
// ReadParam/ReadParamFloat3-using program ONCE, then sweep SEVERAL DIFFERENT params[6]
// values through the SAME compiled SPIR-V module (never recompiling between them),
// confirming CPU evalRecipe(prog, p, params) and GPU sdfRecipe_0(p, params) agree at
// EACH value. This is the actual claim under test — param values vary without a shader
// recompile. GlslMatchesCpuEvalAcrossCorpus above does the same for every program, with
// two sets of values only.
// ---------------------------------------------------------------------------
TEST_F(RecipeGlslNumericalParityTest, ReadParamSweepAcrossValuesWithoutRecompile) {
    const std::vector<glm::vec3> samplePoints = BuildSamplePoints();
    const auto corpus = Vixen::SVO::Recipe::ParityCorpus::GetAll();

    const auto it = std::find_if(corpus.begin(), corpus.end(), [](const auto& e) {
        return e.name == "M2_ReadParam_MatchesIndexedRead";
    });
    ASSERT_NE(it, corpus.end())
        << "M2_ReadParam_MatchesIndexedRead missing from ParityCorpus::GetAll()";
    const auto& entry = *it;

    ShaderManagement::ShaderCompiler compiler;
    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good())
        << "Cannot open vendored GLSL: " << SDF_CORE_KERNELS_GLSL_PATH;
    std::ostringstream kss;
    kss << kernelFile.rdbuf();
    const std::string sdfCoreGlsl = kss.str();

    // Compile EXACTLY ONCE — this SPIR-V module is reused verbatim for every params value
    // swept below, proving the recompile-avoidance claim (only the params SSBO's contents
    // change between vkCmdDispatch calls, never the shader module/pipeline).
    const std::string fieldFn = Vixen::SVO::Recipe::RecipeGpuField(
        entry.program.data(), static_cast<uint32_t>(entry.program.size()), /*recipeId=*/0);
    const std::string shaderSrc = ComposeComputeShader(sdfCoreGlsl, fieldFn);
    ShaderManagement::CompilationOptions opts;
    opts.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
    auto compOut = compiler.Compile(ShaderManagement::ShaderStage::Compute, shaderSrc, "main", opts);
    ASSERT_TRUE(compOut.success)
        << "GLSL compile failed for '" << entry.name << "':\n" << compOut.GetFullLog();
    ASSERT_FALSE(compOut.spirv.empty());

    // Several distinct params[6] values, including one that deliberately exercises the
    // out-of-range bounds-check fail-safe (idx=0 is in range; the program only reads
    // params[0], so params[1..5] varying is inert but included for realism).
    const std::vector<std::array<float, 6>> paramSweep = {
        {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {-2.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {7.25f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {0.001f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
    };

    for (const auto& params : paramSweep) {
        SCOPED_TRACE("params[0]=" + std::to_string(params[0]));

        std::vector<float> cpuRef(samplePoints.size());
        for (size_t i = 0; i < samplePoints.size(); ++i) {
            cpuRef[i] = Vixen::SVO::Recipe::evalRecipe(
                entry.program.data(), static_cast<uint32_t>(entry.program.size()),
                samplePoints[i], std::span<const float>(params.data(), params.size()));
        }

        std::vector<float> gpuValues;
        ASSERT_NO_FATAL_FAILURE(
            DispatchAndReadback(compOut.spirv, samplePoints, gpuValues, params));
        ASSERT_EQ(gpuValues.size(), cpuRef.size());

        for (size_t i = 0; i < samplePoints.size(); ++i) {
            EXPECT_TRUE(NearlyEqual(gpuValues[i], cpuRef[i]))
                << "Mismatch at params[0]=" << params[0] << ", point ("
                << samplePoints[i].x << ", " << samplePoints[i].y << ", " << samplePoints[i].z
                << "): gpu=" << gpuValues[i] << " cpu=" << cpuRef[i]
                << " |diff|=" << std::fabs(gpuValues[i] - cpuRef[i]);
        }
    }
}

// ---------------------------------------------------------------------------
// Recipe-Diversity-Stress-Scene-Inc6 M1 — spatial-contract meta/resolve prototype's own
// dedicated GPU parity test. Proves, on real hardware, the THREE claims the direction doc's
// "suggested first step" asks for:
//   (a) the declared position (meta segment's `out vec3 declaredPos`) matches between CPU
//       (evalRecipe's outDeclaredPos) and GPU (the emitted out-param, read back via SSBO),
//       and both match the actual ReadParam-supplied value;
//   (b) the resolve segment's own field value is correct GIVEN that position — i.e. changing
//       the declared position via ReadParam moves WHERE the shape renders (queried at a FIXED
//       world point, its sdf value changes as the declared position sweeps toward/away from
//       it), not just a disconnected reported number;
//   (c) compiled EXACTLY ONCE, re-dispatched with different params — mirrors P4's own
//       proven no-recompile invariant (ReadParamSweepAcrossValuesWithoutRecompile above),
//       confirmed to still hold for this new opcode.
// Same GPU-required/SKIP behavior as the rest of this fixture.
// ---------------------------------------------------------------------------
TEST_F(RecipeGlslNumericalParityTest, DeclaredPositionMatchesAcrossCpuAndGpu) {
    using namespace Vixen::SVO::Recipe;
    const std::vector<glm::vec3> samplePoints = BuildSamplePoints();

    // Meta segment: ReadParamFloat3(idx=0) + DeclarePosition. Resolve segment: Sphere(center=0,r=0.5).
    const SdfInstruction prog[] = {
        [] { SdfInstruction in{}; in.opCode = (uint8_t)SdfOpCode::ReadParamFloat3; in.paramMask = 1; in.data[0] = 0.0f; return in; }(),
        [] { SdfInstruction in{}; in.opCode = (uint8_t)SdfOpCode::DeclarePosition; return in; }(),
        [] { SdfInstruction in{}; in.opCode = (uint8_t)SdfOpCode::Sphere; in.data[3] = 0.5f; return in; }(),
    };
    constexpr uint32_t kCount = 3;

    ShaderManagement::ShaderCompiler compiler;
    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good())
        << "Cannot open vendored GLSL: " << SDF_CORE_KERNELS_GLSL_PATH;
    std::ostringstream kss;
    kss << kernelFile.rdbuf();
    const std::string sdfCoreGlsl = kss.str();

    // Compile EXACTLY ONCE (claim (c) above) — emitted WITH the out-param (emitDeclaredPositionOutParam=true).
    const std::string fieldFn = RecipeGpuField(
        prog, kCount, /*recipeId=*/0, /*emitDeclaredPositionOutParam=*/true);
    const std::string shaderSrc = ComposeComputeShaderWithSecondOutput(sdfCoreGlsl, fieldFn, "vec3");

    ShaderManagement::CompilationOptions opts;
    opts.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
    auto compOut = compiler.Compile(ShaderManagement::ShaderStage::Compute, shaderSrc, "main", opts);
    ASSERT_TRUE(compOut.success)
        << "GLSL compile failed for Inc6 M1 declared-position prototype:\n" << compOut.GetFullLog()
        << "\n--- emitted field function ---\n" << fieldFn;
    ASSERT_FALSE(compOut.spirv.empty());

    // Fixed query point in world space — used for claim (b): its sdf value must change as the
    // declared position sweeps toward/away from it.
    const glm::vec3 fixedQueryPoint(5.0f, 0.0f, 0.0f);

    const std::vector<glm::vec3> declaredPositionSweep = {
        glm::vec3(0.0f, 0.0f, 0.0f),
        glm::vec3(2.0f, 0.0f, 0.0f),
        glm::vec3(-1.5f, 3.0f, 0.75f),
        glm::vec3(5.0f, 0.0f, 0.0f),   // == fixedQueryPoint: sphere should land exactly on it
    };

    for (const glm::vec3& declared : declaredPositionSweep) {
        SCOPED_TRACE("declared=(" + std::to_string(declared.x) + "," +
                     std::to_string(declared.y) + "," + std::to_string(declared.z) + ")");
        const std::array<float, 6> params = {declared.x, declared.y, declared.z, 0.0f, 0.0f, 0.0f};

        // CPU reference: full sample grid + the fixed query point, plus outDeclaredPos capture.
        std::vector<float> cpuRef(samplePoints.size());
        glm::vec3 cpuDeclaredFromGrid(-999.0f);
        for (size_t i = 0; i < samplePoints.size(); ++i) {
            cpuRef[i] = evalRecipe(prog, kCount, samplePoints[i],
                                    std::span<const float>(params.data(), params.size()),
                                    &cpuDeclaredFromGrid);
        }
        glm::vec3 cpuDeclaredAtQuery(-999.0f);
        float cpuAtFixedQuery = evalRecipe(prog, kCount, fixedQueryPoint,
                                            std::span<const float>(params.data(), params.size()),
                                            &cpuDeclaredAtQuery);

        // (a) CPU out-param must equal the ReadParam-supplied value exactly (evalRecipe is
        // deterministic C++, no GPU involved yet).
        EXPECT_NEAR(cpuDeclaredFromGrid.x, declared.x, 1e-6f);
        EXPECT_NEAR(cpuDeclaredFromGrid.y, declared.y, 1e-6f);
        EXPECT_NEAR(cpuDeclaredFromGrid.z, declared.z, 1e-6f);

        // GPU dispatch: same already-compiled SPIR-V, different params each iteration (claim (c)).
        std::vector<float> gpuValues;
        std::vector<glm::vec3> gpuDeclaredPositions;
        ASSERT_NO_FATAL_FAILURE(DispatchAndReadbackWithSecondOutput(
            compOut.spirv, samplePoints, gpuValues, gpuDeclaredPositions, params));
        ASSERT_EQ(gpuValues.size(), cpuRef.size());
        ASSERT_EQ(gpuDeclaredPositions.size(), cpuRef.size());

        for (size_t i = 0; i < samplePoints.size(); ++i) {
            EXPECT_TRUE(NearlyEqual(gpuValues[i], cpuRef[i]))
                << "Field-value mismatch at point (" << samplePoints[i].x << ","
                << samplePoints[i].y << "," << samplePoints[i].z << "): gpu=" << gpuValues[i]
                << " cpu=" << cpuRef[i];
            // (a) GPU out-param must match the CPU out-param (and thus the declared value)
            // at every dispatched invocation, not just invocation 0.
            EXPECT_NEAR(gpuDeclaredPositions[i].x, declared.x, 1e-4f) << "GPU declaredPos.x at sample " << i;
            EXPECT_NEAR(gpuDeclaredPositions[i].y, declared.y, 1e-4f) << "GPU declaredPos.y at sample " << i;
            EXPECT_NEAR(gpuDeclaredPositions[i].z, declared.z, 1e-4f) << "GPU declaredPos.z at sample " << i;
        }

        // (b) The resolve segment's field value at the FIXED query point must reflect the
        // declared position actually moving the shape: sdf(fixedQueryPoint) == -radius exactly
        // when declared == fixedQueryPoint, and > -radius (further from the surface, since the
        // sphere is elsewhere) otherwise. This is the crux check: a disconnected/reported-only
        // declared position would NOT correlate with this value at all.
        if (declared == fixedQueryPoint) {
            EXPECT_NEAR(cpuAtFixedQuery, -0.5f, 1e-5f)
                << "CPU: expected fixedQueryPoint to be the sphere's center when declared==fixedQueryPoint";
        } else {
            EXPECT_GT(cpuAtFixedQuery, -0.5f)
                << "CPU: expected fixedQueryPoint OUTSIDE the sphere's center when declared!=fixedQueryPoint";
        }
    }
}

// AttachEmission leaves the distance alone, so the corpus loop above cannot see a wrong emission. This test reads the
// emission of the shipped GLSL field back and compares it, and the CPU evaluation, with values written out by hand.
TEST_F(RecipeGlslNumericalParityTest, AttachedEmissionMatchesOnCpuAndGpu) {
    const std::vector<glm::vec3> points = BuildSamplePoints();
    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good()) << "Cannot open vendored GLSL: " << SDF_CORE_KERNELS_GLSL_PATH;
    const std::string sdfCoreGlsl{std::istreambuf_iterator<char>(kernelFile), {}};
    ShaderManagement::ShaderCompiler compiler;
    const auto onGpu = [&](const std::vector<SdfInstruction>& program, FieldSamples& samples) {
        ShaderManagement::CompilationOptions opts;
        opts.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
        const std::string field = EmissionField(program);
        const auto compiled = compiler.Compile(ShaderManagement::ShaderStage::Compute,
            ComposeComputeShaderWithSecondOutput(sdfCoreGlsl, field, "float"), "main", opts);
        ASSERT_TRUE(compiled.success) << compiled.GetFullLog() << "\n" << field;
        std::vector<glm::vec3> emissions;
        ASSERT_NO_FATAL_FAILURE(
            DispatchAndReadbackWithSecondOutput(compiled.spirv, points, samples.distances, emissions));
        for (const glm::vec3& emission : emissions) samples.emissions.push_back(emission.x);
    };

    const auto program = Vixen::SVO::Recipe::ParityCorpus::Make_M5_AttachEmission_FollowsTheNearerSphere();
    EXPECT_EQ(FirstEmissionMismatch(points, EvaluateWithEmission(program, points)), "") << "CPU";
    FieldSamples gpu;
    ASSERT_NO_FATAL_FAILURE(onGpu(program, gpu));
    EXPECT_EQ(FirstEmissionMismatch(points, gpu), "") << "GPU";

    for (const auto& broken : ProgramsWithABrokenEmission()) {
        FieldSamples samples;
        ASSERT_NO_FATAL_FAILURE(onGpu(broken, samples));
        EXPECT_TRUE(FirstEmissionMismatch(points, samples).starts_with("emission"));
    }
}

TEST(RecipeEmission, CpuEvaluationReturnsTheEmissionOfTheNearerSphere) {
    const std::vector<glm::vec3> points = BuildSamplePoints();
    const auto program = Vixen::SVO::Recipe::ParityCorpus::Make_M5_AttachEmission_FollowsTheNearerSphere();
    EXPECT_EQ(FirstEmissionMismatch(points, EvaluateWithEmission(program, points)), "");
}

TEST(RecipeEmission, ADroppedOrWrongEmissionIsReported) {
    const std::vector<glm::vec3> points = BuildSamplePoints();
    for (const auto& program : ProgramsWithABrokenEmission())
        EXPECT_TRUE(FirstEmissionMismatch(points, EvaluateWithEmission(program, points)).starts_with("emission"));
}

// ---------------------------------------------------------------------------
// Gate B — glslang-compile gate, pure CPU/host-side. Standalone (non-fixture)
// TEST so it runs unconditionally on every machine, GPU or not (mirrors
// RecipeGlslOpcodeCoverage below, which is immune to the TEST_F's GTEST_SKIP()
// for the same reason). ShaderManagement::ShaderCompiler's ctor only calls
// glslang::InitializeProcess() — it never touches a Vulkan device — so this
// proves the emitter's output actually round-trips through the real compiler
// with no GPU required. Catches emitter syntax / undeclared-identifier /
// float-literal-class defects, which is exactly what the emitter is most
// likely to ship. Does NOT create a Vulkan device or dispatch anything, and
// does NOT compare GPU values to CPU evalRecipe() — that numerical comparison
// stays in the GPU-gated TEST_F above.
// ---------------------------------------------------------------------------
TEST(RecipeGlslCompiles, EmittedGlslCompilesForEveryCorpusProgram) {
    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good())
        << "Cannot open vendored GLSL: " << SDF_CORE_KERNELS_GLSL_PATH;
    std::ostringstream kss;
    kss << kernelFile.rdbuf();
    const std::string sdfCoreGlsl = kss.str();

    const auto corpus = Vixen::SVO::Recipe::ParityCorpus::GetAll();
    ASSERT_FALSE(corpus.empty());

    ShaderManagement::ShaderCompiler compiler;

    for (const auto& entry : corpus) {
        SCOPED_TRACE("corpus program: " + entry.name);

        const std::string fieldFn = Vixen::SVO::Recipe::RecipeGpuField(
            entry.program.data(),
            static_cast<uint32_t>(entry.program.size()),
            /*recipeId=*/0);
        const std::string shaderSrc = ComposeComputeShader(sdfCoreGlsl, fieldFn);

        ShaderManagement::CompilationOptions opts;
        opts.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
        auto compOut = compiler.Compile(ShaderManagement::ShaderStage::Compute, shaderSrc, "main", opts);
        EXPECT_TRUE(compOut.success)
            << "GLSL compile failed for corpus program '" << entry.name << "':\n"
            << compOut.GetFullLog()
            << "\n--- emitted field function ---\n" << fieldFn
            << "\n--- full composed source (first 3000 chars) ---\n"
            << shaderSrc.substr(0, 3000);
        EXPECT_FALSE(compOut.spirv.empty());
    }
}

TEST(RecipeGlslCompiles, AFieldWithAnEmissionOutputCompiles) {
    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good()) << "Cannot open vendored GLSL: " << SDF_CORE_KERNELS_GLSL_PATH;
    const std::string sdfCoreGlsl{std::istreambuf_iterator<char>(kernelFile), {}};
    const std::string field =
        EmissionField(Vixen::SVO::Recipe::ParityCorpus::Make_M5_AttachEmission_FollowsTheNearerSphere());
    ShaderManagement::CompilationOptions opts;
    opts.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
    ShaderManagement::ShaderCompiler compiler;
    const auto compiled = compiler.Compile(ShaderManagement::ShaderStage::Compute,
        ComposeComputeShaderWithSecondOutput(sdfCoreGlsl, field, "float"), "main", opts);
    EXPECT_TRUE(compiled.success) << compiled.GetFullLog() << "\n" << field;
}

TEST(RecipeGlslCompiles, Hash32AndCombineEmissionCompiles) {
    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good()) << "Cannot open vendored GLSL: " << SDF_CORE_KERNELS_GLSL_PATH;
    std::ostringstream kss;
    kss << kernelFile.rdbuf();
    const std::string sdfCoreGlsl = kss.str();
    const auto program = BodySeedFoldProgram();
    const std::string fieldFn = Vixen::SVO::Recipe::RecipeGpuField(
        program.data(), static_cast<uint32_t>(program.size()), 0);
    ShaderManagement::CompilationOptions opts;
    opts.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
    ShaderManagement::ShaderCompiler compiler;
    const auto compOut = compiler.Compile(
        ShaderManagement::ShaderStage::Compute, ComposeComputeShader(sdfCoreGlsl, fieldFn), "main", opts);
    ASSERT_TRUE(compOut.success) << compOut.GetFullLog() << "\n" << fieldFn;
    EXPECT_FALSE(compOut.spirv.empty());
}

// ---------------------------------------------------------------------------
// Opcode-coverage assertion — pure CPU, no GPU, no glslang needed. Runs on every
// machine unconditionally (not part of the TEST_F fixture above, so it is
// immune to that fixture's GTEST_SKIP()).
//
// Proves: union of every SdfInstruction::opCode byte appearing across the whole
// ParityCorpus equals the full valid-opcode set accepted by
// Vixen::SVO::IsValidSdfOpCode(). If a new opcode is ever wired into
// RecipeRegistry without a corresponding corpus program exercising it, this
// test fails — the coverage claim can't silently rot.
// ---------------------------------------------------------------------------
TEST(RecipeGlslOpcodeCoverage, CorpusCoversEveryValidOpcode) {
    std::set<uint8_t> corpusOpcodes;
    for (const auto& entry : Vixen::SVO::Recipe::ParityCorpus::GetAll())
        for (const auto& instr : entry.program)
            corpusOpcodes.insert(instr.opCode);

    std::set<uint8_t> validOpcodes;
    for (int raw = 0; raw <= 255; ++raw)
        if (Vixen::SVO::IsValidSdfOpCode(static_cast<uint8_t>(raw)))
            validOpcodes.insert(static_cast<uint8_t>(raw));

    ASSERT_FALSE(validOpcodes.empty()) << "IsValidSdfOpCode accepted nothing 0..255 — broken enum?";

    // Recipe-Diversity-Stress-Scene-Inc6 M1 exemption: DeclarePosition (the spatial-contract
    // meta/resolve prototype's marker opcode) is deliberately NOT in GetAll()'s standard corpus
    // — it requires the emitDeclaredPositionOutParam=true emitter path and a 3rd out-param SSBO
    // readback the shared corpus loop below doesn't thread through (same class of exclusion as
    // the M4d_N1_*_KernelProbe cases above, which also opt out of the shared harness shape).
    // Its own dedicated GPU parity test (DeclaredPositionMatchesAcrossCpuAndGpu, below) exercises
    // it directly instead — this exemption only says "not in the SHARED loop," not "untested."
    validOpcodes.erase(static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::DeclarePosition));

    // Recipe-Nested-Invocation M1 exemption, same shape as DeclarePosition above: InvokeRecipe
    // requires a RecipeRegistry with an already-registered callee threaded through both
    // evalRecipe and RecipeGpuField — a call shape this shared corpus-loop
    // harness (single flat program, no registry) doesn't support. Its own dedicated correctness
    // gate (test_recipe_nested_invocation.cpp) exercises it directly, including the mandatory
    // GPU-verified CPU/GLSL parity check — this exemption only says "not in the SHARED loop,"
    // not "untested."
    validOpcodes.erase(static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::InvokeRecipe));

    // Hash32 results are raw uint32 float-slot payloads and often look like NaNs, so they do not
    // belong in the corpus's approximate-float comparison loop. The dedicated bitwise golden
    // fixture above exercises both hash opcodes on CPU and GPU.
    validOpcodes.erase(static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Hash32));
    validOpcodes.erase(static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Hash32Combine));

    // The generated argument metadata marks document/port and per-instance inputs that the flat
    // corpus loop cannot supply. Those opcodes are intentionally checked by their dedicated
    // lowering/render gates; this is an exemption by declared property, not by opcode number.
    for (auto it = validOpcodes.begin(); it != validOpcodes.end();) {
        const auto* info = Vixen::SVO::Recipe::FindSdfOpInfo(
            static_cast<Vixen::SVO::Recipe::SdfOpCode>(*it));
        if (info != nullptr && RequiresStandaloneHostInput(*info)) it = validOpcodes.erase(it);
        else ++it;
    }

    std::vector<int> missingFromCorpus;   // valid but never exercised by the corpus
    for (uint8_t v : validOpcodes)
        if (!corpusOpcodes.count(v))
            missingFromCorpus.push_back(static_cast<int>(v));

    std::vector<int> extraInCorpus;       // corpus uses a byte IsValidSdfOpCode rejects
    for (uint8_t c : corpusOpcodes)
        if (!validOpcodes.count(c)) extraInCorpus.push_back(static_cast<int>(c));

    std::ostringstream diag;
    if (!missingFromCorpus.empty()) {
        diag << "Opcodes accepted by IsValidSdfOpCode but NOT exercised by any corpus program: ";
        for (int v : missingFromCorpus) diag << v << " ";
        diag << "\n";
    }
    if (!extraInCorpus.empty()) {
        diag << "Opcodes used by the corpus but rejected by IsValidSdfOpCode: ";
        for (int v : extraInCorpus) diag << v << " ";
        diag << "\n";
    }

    EXPECT_TRUE(missingFromCorpus.empty() && extraInCorpus.empty()) << diag.str();
}

// ---------------------------------------------------------------------------
// Recipe-compiler uplift S1 step 5 (task #26, 2026-08-04): GPU numeric parity
// for the KERNEL-FRAMEWORK-emitted GLSL face (GlslAstVisitor) — the sibling of
// test_recipe_kernel_glsl_roundtrip's CPU compile gate, running the SAME
// handoff JSON's functions on real hardware against the SAME evalRecipe oracle
// every other gate in this file trusts.
//
// Doubly gated: the fixture's SetUp() GTEST_SKIPs on non-real GPUs (this WSL
// box's Dozen included — Windows-native is where this seals, same hand-off as
// the header documents), and without VIXEN_S1_EMITTED_GLSL=<handoff.json> it
// SKIPs loudly too.
//
// BOTH param tiers per compiled program, same SPIR-V module (the compile-once
// property inherited from the Task 7 sweep's own precedent): zero params vs
// evalRecipe(p) — the tier-1 equivalence — then the schema-2 fixture's shared
// nonzero array vs evalRecipe(p, params) — the tier-2/dynamic-read seal. The
// array MUST stay identical to the fixture exporter's kTierParams so the C#
// gate (kernel repo) and this GPU gate remain value-comparable.
// ---------------------------------------------------------------------------
TEST_F(RecipeGlslNumericalParityTest, KernelEmittedGlslMatchesCpuEval_BothParamTiers) {
    const char* jsonPath = std::getenv("VIXEN_S1_EMITTED_GLSL");
    if (!jsonPath || !jsonPath[0]) {
        GTEST_SKIP() << "set VIXEN_S1_EMITTED_GLSL=<s1-emitted-glsl.json> to run the kernel-face GPU parity";
    }

    std::ifstream jf(jsonPath);
    ASSERT_TRUE(jf.good()) << "cannot open " << jsonPath;
    nlohmann::json doc = nlohmann::json::parse(jf, nullptr, /*allow_exceptions=*/false);
    ASSERT_FALSE(doc.is_discarded()) << "JSON parse failed for " << jsonPath;
    ASSERT_TRUE(doc.contains("functions") && doc["functions"].is_array());
    std::map<std::string, std::string> emitted;
    for (const auto& fn : doc["functions"])
        emitted[fn.value("name", "")] = fn.value("text", "");

    const std::vector<glm::vec3> samplePoints = BuildSamplePoints();
    const auto corpus = Vixen::SVO::Recipe::ParityCorpus::GetAll();
    ASSERT_FALSE(corpus.empty());

    const std::array<float, 6>& kTierParams = kDistinctInputs;
    const std::array<float, 6> kZeroParams = {};

    ShaderManagement::ShaderCompiler compiler;
    ShaderManagement::CompilationOptions opts;
    opts.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;

    std::ifstream kernelFile(SDF_CORE_KERNELS_GLSL_PATH);
    ASSERT_TRUE(kernelFile.good());
    std::ostringstream kss;
    kss << kernelFile.rdbuf();
    const std::string sdfCoreGlsl = kss.str();

    const std::regex fnNameRe(R"(float\s+(sdfRecipe_\w+)\s*\()");

    for (const auto& entry : corpus) {
        SCOPED_TRACE("kernel-emitted program: " + entry.name);
        auto it = emitted.find(entry.name);
        if (it == emitted.end() || it->second.empty()) {
            ADD_FAILURE() << "'" << entry.name << "' missing from the handoff JSON — export incomplete";
            continue;
        }

        std::smatch m;
        ASSERT_TRUE(std::regex_search(it->second, m, fnNameRe))
            << "'" << entry.name << "': no sdfRecipe declaration in emitted text";

        // Compose with the emitted function's OWN declared name (the kernel
        // side owns the <id> choice — same tolerance as the CPU round-trip).
        std::ostringstream ss;
        ss << "#version 450\n" << ReadGlyphInstanceGlsl() << "\n"
           << GlyphBufferDeclaration() << sdfCoreGlsl << "\n" << it->second << "\n"
           << "layout(local_size_x = 64) in;\n"
           << "layout(set = 0, binding = 0, std430) readonly buffer InPoints { vec4 points[]; };\n"
           << "layout(set = 0, binding = 1, std430) writeonly buffer OutValues { float values[]; };\n"
           << "layout(set = 0, binding = 2, std430) readonly buffer InParams { float params[6]; };\n"
           << "void main() {\n"
           << "    if (gl_GlobalInvocationID.x >= points.length()) return;\n"
           << "    float p[6] = float[6](params[0], params[1], params[2], params[3], params[4], params[5]);\n"
           << "    values[gl_GlobalInvocationID.x] = " << m[1].str()
           << "(points[gl_GlobalInvocationID.x].xyz, p);\n"
           << "}\n";

        auto compOut = compiler.Compile(ShaderManagement::ShaderStage::Compute, ss.str(), "main", opts);
        ASSERT_TRUE(compOut.success)
            << "'" << entry.name << "' compile failed:\n" << compOut.GetFullLog();
        ASSERT_FALSE(compOut.spirv.empty());

        // ONE compiled module, TWO dispatches — tier 1 (zero) then tier 2.
        for (const auto* tier : {&kZeroParams, &kTierParams}) {
            SCOPED_TRACE(tier == &kZeroParams ? "tier 1 (zero params)" : "tier 2 (nonzero params)");
            std::vector<float> cpuRef(samplePoints.size());
            for (size_t i = 0; i < samplePoints.size(); ++i) {
                cpuRef[i] = Vixen::SVO::Recipe::evalRecipe(
                    entry.program.data(), static_cast<uint32_t>(entry.program.size()),
                    samplePoints[i], std::span<const float>(tier->data(), tier->size()));
            }
            std::vector<float> gpuValues;
            ASSERT_NO_FATAL_FAILURE(
                DispatchAndReadback(compOut.spirv, samplePoints, gpuValues, *tier));
            ASSERT_EQ(gpuValues.size(), cpuRef.size());
            for (size_t i = 0; i < samplePoints.size(); ++i) {
                EXPECT_TRUE(NearlyEqual(gpuValues[i], cpuRef[i]))
                    << "Mismatch at point (" << samplePoints[i].x << ", " << samplePoints[i].y
                    << ", " << samplePoints[i].z << "): gpu=" << gpuValues[i]
                    << " cpu=" << cpuRef[i] << " |diff|=" << std::fabs(gpuValues[i] - cpuRef[i]);
            }
        }
    }
}
