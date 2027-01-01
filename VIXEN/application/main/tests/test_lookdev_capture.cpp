#include "VulkanGraphApplication.h"
#include "Settings/RenderSettings.h"
#include <iostream>
#include "EnvironmentFlags.h"
#include "FrameTrace.h"
#include "LookdevLoadTier.h"
#include "Nodes/CameraNode.h"
#include "Nodes/LightNodeCache.h"
#include "Nodes/LightingConfigNode.h"
#include "Nodes/DeviceNode.h"
#include "Nodes/Common/GpuDeviceClass.h"
#include "Nodes/StorageBufferNode.h"
#include "Nodes/ComputeStageNode.h"
#include "Nodes/RenderTargetNode.h"
#include "Data/Nodes/AccumulationHistoryNodeConfig.h"
#include "Nodes/ReconstructionHistoryStateNode.h"
#include "Data/ReconstructionJitter.h"
#include "Nodes/SceneRadianceNode.h"
#include "Nodes/PickIdTargetNode.h"
#include "Nodes/VoxelSelectionProviderNode.h"
#include "Nodes/UIRenderNode.h"
#include "Data/Nodes/SceneRadianceNodeConfig.h"
#include <glm/gtc/packing.hpp>
#include "Debug/RenderTargetReadback.h"
#include "Nodes/PushConstantGathererNode.h"
#include "Data/Nodes/PushConstantGathererNodeConfig.h"
#include "Nodes/BodyOctreeSceneNode.h"
#include "Data/Nodes/CameraNodeConfig.h"
#include "Data/Nodes/FrameSyncNodeConfig.h"
#include "Nodes/ReservoirConfigNode.h"
#include "Core/NodeRegistration.h"
#include "Core/GPUPerformanceLogger.h"
#include "Core/RenderGraph.h"
#include "Text/GlyphAtlas.h"
#include "Text/GlyphOutline.h"
#include "SdfBake.h"
#include "ShellOctreeGpu.h"
#include "EditorDocumentFraming.h"
#include "EditorDocumentModel.h"
#include "PackRecipeSource.h"
#include "Recipe/generated/RecipeContainer.g.h"
#include "Recipe/RecipeBounds.h"
#include "Recipe/GlyphBakeCache.h"
#include "Recipe/RecipeIngest.h"
#include "Recipe/RecipeMarchReplay.h"
#include "Recipe/SdfRecipeEval.h"
#include "RuntimeMaterialTable.h"
#include "Recipe/LodSelection.h"
#include "Recipe/RecipeServices.h"
#include "Nodes/RecipeLodBandTable.h"
#include "Generated/RenderSystems.g.h"
#include "RuntimeMaterialTable.h"

#include <gtest/gtest.h>
#include "CapturePicture.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <algorithm>
#include <bit>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <numeric>
#include <memory>
#include <sstream>
#include <functional>
#include <type_traits>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace {
VulkanGraphApplication::RenderPathConfig gRenderPathConfig{};
}

namespace Vixen::RenderGraph {

CONSTEXPR_NODE_CONFIG(TestIndirectIrradianceNodeConfig, 0, 1, SlotArrayMode::Single) {
    OUTPUT_SLOT(INDIRECT_IRRADIANCE, glm::vec3, 0,
                SlotNullability::Required, SlotMutability::WriteOnly);

    TestIndirectIrradianceNodeConfig() {
        HandleDescriptor irradianceDesc{"glm::vec3"};
        INIT_OUTPUT_DESC(INDIRECT_IRRADIANCE, "indirect_irradiance",
                         ResourceLifetime::Transient, irradianceDesc);
    }
};

class TestIndirectIrradianceNode final : public TypedNode<TestIndirectIrradianceNodeConfig> {
public:
    TestIndirectIrradianceNode(const std::string& name, NodeType* nodeType)
        : TypedNode(name, nodeType) {}

protected:
    void TypedExecuteImpl(TypedExecuteContext& ctx) override {
        ctx.Out(TestIndirectIrradianceNodeConfig::INDIRECT_IRRADIANCE,
                glm::vec3(2.0f, 0.18f, 0.04f));
    }
};

class TestIndirectIrradianceNodeType final
    : public TypedNodeType<TestIndirectIrradianceNodeConfig> {
public:
    TestIndirectIrradianceNodeType() : TypedNodeType("TestIndirectIrradiance") {}

    std::unique_ptr<NodeInstance> CreateInstance(const std::string& name) const override {
        return std::make_unique<TestIndirectIrradianceNode>(
            name, const_cast<TestIndirectIrradianceNodeType*>(this));
    }
};

CONSTEXPR_NODE_CONFIG(TestIndirectLightingPorts, 0, 1, SlotArrayMode::Single) {
    OUTPUT_SLOT(INDIRECT_LIGHTING, glm::vec3, 0,
                SlotNullability::Required, SlotMutability::WriteOnly);

    TestIndirectLightingPorts() {
        HandleDescriptor irradianceDesc{"glm::vec3"};
        INIT_OUTPUT_DESC(INDIRECT_LIGHTING, "moduleIndirectIrradiance",
                         ResourceLifetime::Transient, irradianceDesc);
    }
};

class TestIndirectLightingModule final : public SubGraphType<TestIndirectLightingModule> {
public:
    static constexpr std::string_view TYPE_NAME = "TestIndirectLightingModule";
    static constexpr std::string_view CAPABILITY_NAME = "Test:IndirectLighting";
    struct Params {};
    using PortConfig = TestIndirectLightingPorts;

    void Build(GraphScope& scope, const Params&) {
        const NodeHandle source = scope.AddNode<TestIndirectIrradianceNodeType>("irradiance");
        scope.BindOutput(TestIndirectLightingPorts::INDIRECT_LIGHTING, source,
                         TestIndirectIrradianceNodeConfig::INDIRECT_IRRADIANCE);
    }
};

class LightingConfigNodeTestAccess {
public:
    static uint32_t FrameCount(const LightingConfigNode& node) {
        return node.perFrame_.GetFrameCount();
    }

    static bool ReadMappedBytes(const LightingConfigNode& node, uint32_t frameIndex,
                                std::array<std::byte, sizeof(Vixen::Gpu::LightingConfig)>& bytes) {
        if (frameIndex >= node.perFrame_.GetFrameCount()) return false;
        const void* mapped = node.perFrame_.GetUniformBufferMapped(frameIndex);
        if (!mapped) return false;
        std::memcpy(bytes.data(), mapped, bytes.size());
        return true;
    }

    static bool ReadSupportRows(const LightingConfigNode& node, uint32_t frameIndex,
                                LightingConfigSupportRows& rows) {
        if (frameIndex >= node.perFrame_.GetFrameCount()) return false;
        const auto* mapped = static_cast<const std::byte*>(node.perFrame_.GetUniformBufferMapped(frameIndex));
        if (!mapped) return false;
        std::memcpy(&rows, mapped + LightingConfigNode::RenderSystemProviderOffset(), sizeof(rows));
        return true;
    }
};

} // namespace Vixen::RenderGraph

VIXEN_REGISTER_NODE(Vixen::RenderGraph::TestIndirectIrradianceNodeType);
VIXEN_REGISTER_NODE(Vixen::RenderGraph::TestIndirectLightingModule);

namespace {

// Frames per angle are derived, not chosen: every per-frame ring (LightingConfig, camera,
// previous camera) holds kRingSlotCount slots and each must be rewritten for the new angle, so
// two full rings give a warmed, verified steady state. The reservoir path carries
// temporalCap=32 samples of history; when it is enabled the capture needs two full caps (64).
constexpr uint32_t kRingSlotCount = Vixen::RenderGraph::FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;
constexpr uint32_t kReservoirHistoryCap = 32;
constexpr uint32_t kMaxFramesPerScenario = 2 * kReservoirHistoryCap;
constexpr uint32_t kDefaultFramesPerScenario = 2 * kRingSlotCount;
constexpr double kDefaultProcessBudgetMs = 300000.0; // Cold-driver dzn compile is ~100 s; see reports/capturespeed.md.
constexpr double kBudgetReferencePixels = 500.0 * 500.0; // The default window the 300 s budget was measured at.
constexpr double kMaxScaledProcessBudgetMs = 900000.0;   // Same ceiling the registered high-resolution CTests set.
constexpr float kCapturePitchRadians = 0.45f;
constexpr uint32_t kGlyphSdfRecipeId = 0x47594c50u; // GLYP
constexpr uint32_t kGlyphSdfRtlPairRecipeId = kGlyphSdfRecipeId + 1U;
constexpr uint32_t kSdfFilterNonTextRecipeId = 0x5344464eu; // SDFN
constexpr uint32_t kExposureRoomRecipeId = 0x524f4f4du; // ROOM
constexpr uint32_t kExposureRoomPadRecipeId = 0x524f4f50u; // ROOP
constexpr float kCaptureFovDegrees = 45.0f;
// World scale of an analytic recipe instance; the stored twin is derived from it, never hand-tuned.
constexpr float kAnalyticInstanceScale = 0.30f;
constexpr float kFrameMargin = 1.25f;            // framing slack around the content bounds
constexpr float kCompareCenterX = 5.25f;         // analytic at -x, stored at +x
constexpr float kSceneCenterZ = 5.0f;
constexpr float kPlaqueHalfWidth = 14.0f;        // recipe units
constexpr float kPlaqueHalfHeight = 10.0f;
constexpr float kPlaqueHalfDepth = 1.8f;

#if UNDERSET_NATIVE_BENCHMARK
using CaptureClock = std::chrono::steady_clock;

double MsBetween(CaptureClock::time_point from, CaptureClock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

double Percentile(std::vector<double> samples, double fraction) {
    if (samples.empty()) return 0.0;
    std::sort(samples.begin(), samples.end());
    const auto index = static_cast<size_t>(fraction * static_cast<double>(samples.size() - 1) + 0.5);
    return samples[std::min(index, samples.size() - 1)];
}
#endif

// R676.2: canonical captures stay one raw unjittered sample. A look capture declares the
// presentation sampling path instead (VIXEN_LOOKDEV_CAPTURE_SAMPLING=presentation): the frame
// a player sees, with the anti-aliasing module's provider (`taa` by default) resolving jittered
// samples. Its Halton sequence and frame seed are fixed, so it stays byte-deterministic.
bool PresentationSamplingRequested() {
    const char* requested = std::getenv("VIXEN_LOOKDEV_CAPTURE_SAMPLING");
    return requested && std::string_view(requested) == "presentation";
}

uint32_t DefaultFramesPerScenario() {
    const uint32_t frames = Vixen::RenderGraph::ResolveReservoirEnabled() ? kMaxFramesPerScenario
                                                                          : kDefaultFramesPerScenario;
    // A presentation capture shows the converged resolve: two full jitter cycles, so every
    // pixel's history holds each Halton sample twice before the frame is written.
    return PresentationSamplingRequested()
        ? std::max(frames, 2u * Vixen::RenderGraph::kReconstructionJitterCycle) : frames;
}

uint32_t CaptureFramesPerScenario(std::string& error) {
    const char* requested = std::getenv("VIXEN_LOOKDEV_CAPTURE_FRAMES");
    if (!requested || *requested == '\0') return DefaultFramesPerScenario();

    char* end = nullptr;
    const unsigned long value = std::strtoul(requested, &end, 10);
    if (end == requested || *end != '\0' || value == 0 || value > kMaxFramesPerScenario) {
        error = "VIXEN_LOOKDEV_CAPTURE_FRAMES must be an integer from 1 through " +
            std::to_string(kMaxFramesPerScenario);
        return 0;
    }
    return static_cast<uint32_t>(value);
}

int CenteredBakeRegionSide(int gridResolution, float boundRadius,
                           float bandRecipeUnits, float recipeUnitsPerVoxel) {
    const float halfExtent = boundRadius + bandRecipeUnits +
        8.0f * recipeUnitsPerVoxel;
    const int requiredSide = static_cast<int>(std::ceil(
        2.0f * halfExtent / recipeUnitsPerVoxel));
    const int brickAlignedSide = ((requiredSide + 15) / 16) * 16;
    return std::clamp(brickAlignedSide, 16, gridResolution);
}

double EnvWindowDimension(const char* name, double fallback) {
    const char* requested = std::getenv(name);
    if (!requested || *requested == '\0') return fallback;
    const double value = std::strtod(requested, nullptr);
    return value > 0.0 ? value : fallback;
}

// The explicit VIXEN_LOOKDEV_CAPTURE_BUDGET_MS always wins. Otherwise per-frame cost grows with
// pixel count, so a larger window scales the default (never below it, capped at the high-resolution
// ceiling) instead of failing a valid 1000x1000 witness after its images were written (T-5239).
double ProcessBudgetMs() {
    const char* requested = std::getenv("VIXEN_LOOKDEV_CAPTURE_BUDGET_MS");
    if (requested && *requested != '\0') {
        char* end = nullptr;
        const double value = std::strtod(requested, &end);
        if (end != requested && *end == '\0' && value > 0.0) return value;
    }
    const double pixels = EnvWindowDimension("VIXEN_WINDOW_WIDTH", 500.0) *
        EnvWindowDimension("VIXEN_WINDOW_HEIGHT", 500.0);
    const double scaled = kDefaultProcessBudgetMs * (pixels / kBudgetReferencePixels);
    return std::clamp(scaled, kDefaultProcessBudgetMs, kMaxScaledProcessBudgetMs);
}

struct CaptureScenario {
    Vixen::App::Lookdev::LightingPreset lighting;
    float yawRadians = 0.0f;
    std::string filename;
    // Exposure-room scenarios place the camera directly (fixed mode) instead of orbiting.
    bool posed = false;
    glm::vec3 eye{0.0f};
    glm::vec3 target{0.0f};
    float saturation = 1.0f;   // SceneLook saturation for this capture
    // R860 RL0 band-switch fixture: the camera sits on the fixture's view axis at this multiple of
    // the computed switch distance (the pose is filled in once the fixture recipe is analysed),
    // and the band table of this capture uses this multiple of the shell tolerance.
    bool lodSwitch = false;
    float lodDistanceScale = 1.0f;
    float lodToleranceScale = 1.0f;
};

// R860 RL0 witness 2 (R892.27): a fixture recipe (a sphere with four small bumps, the RL1 corpus's
// multi:sphere-with-bumps) whose first kernel-certified shell (RL1) is the band the pair switches
// into. The shells are registered by the registry itself (content digest, registry-allocated key). The switch pair holds the camera where q equals the switch threshold computed from the
// shell's certified error and the shell tolerance (R860.7), and moves only the threshold across q
// (tolerance x (1 -+ kLodSwitchStep)): the two frames differ by the band switch alone. The control
// pair repeats the first frame (repeatability), and the reveal pair shows full vs shell at a fifth
// of the switch distance for review (not gated: there the shell's error is about 5 px).
bool LodSwitchRequested() { return std::getenv("VIXEN_LOOKDEV_LOD_SWITCH") != nullptr; }
constexpr uint32_t kLodFixtureRecipeId = 0x4c4f4430u;  // LOD0 (the subject; its shells get registry keys)
constexpr uint32_t kLodFixturePadRecipeId = 0x4c4f4450u;  // LODP
constexpr float kLodSwitchStep = 1.0e-3f;  // relative threshold step across the pose's q
const glm::vec3 kLodViewDirection = glm::normalize(glm::vec3(0.35f, 0.3f, 1.0f));

std::vector<Vixen::SVO::Recipe::SdfInstruction> LodFixtureInstructions() {
    using Vixen::SVO::Recipe::SdfInstruction;
    using Vixen::SVO::Recipe::SdfOpCode;
    auto sphere = [](float x, float y, float z, float radius) {
        SdfInstruction op{};
        op.opCode = static_cast<uint8_t>(SdfOpCode::Sphere);
        op.data[0] = x;
        op.data[1] = y;
        op.data[2] = z;
        op.data[3] = radius;
        return op;
    };
    SdfInstruction join{};
    join.opCode = static_cast<uint8_t>(SdfOpCode::Union);
    return {sphere(0.0f, 0.0f, 0.0f, 1.0f),
            sphere(0.95f, 0.0f, 0.0f, 0.04f), join, sphere(0.0f, 0.97f, 0.0f, 0.03f), join,
            sphere(0.0f, 0.0f, 0.9f, 0.12f), join, sphere(-0.9f, 0.0f, 0.0f, 0.2f), join};
}

std::vector<CaptureScenario> BuildLodSwitchScenarios() {
    const auto& presets = Vixen::App::Lookdev::LightingPresets();
    const auto lighting = *std::find_if(presets.begin(), presets.end(),
        [](const auto& preset) { return std::string_view(preset.name) == "midday"; });
    std::vector<CaptureScenario> scenarios;
    auto posed = [&](std::string filename, float distanceScale, float toleranceScale) {
        CaptureScenario scenario{lighting, 0.0f, std::move(filename)};
        scenario.posed = true;
        scenario.lodSwitch = true;
        scenario.lodDistanceScale = distanceScale;
        scenario.lodToleranceScale = toleranceScale;
        scenarios.push_back(std::move(scenario));
    };
    posed("lod-switch-before.png", 1.0f, 1.0f - kLodSwitchStep);
    posed("lod-switch-after.png", 1.0f, 1.0f + kLodSwitchStep);
    posed("lod-control-before.png", 1.0f, 1.0f - kLodSwitchStep);
    posed("lod-control-after.png", 1.0f, 1.0f - kLodSwitchStep);
    posed("lod-reveal-before.png", 0.2f, 1.0e-6f);
    posed("lod-reveal-after.png", 0.2f, 1.0e6f);
    return scenarios;
}

// Owner exposure acceptance scenes (2026-10-19): a closed room beside the look-dev stage, with a
// doorway in its +Z wall and a window in its +X wall, on a pale stone pad. Midday sun lights the
// exterior; the interior receives only what enters through the two openings.
// VIXEN_LOOKDEV_EXPOSURE_ROOM=door  : adapted outside, looking into the room through the doorway.
// VIXEN_LOOKDEV_EXPOSURE_ROOM=window: adapted inside, looking out of the window at the sunlit pad.
// VIXEN_LOOKDEV_EXPOSURE_ROOM=walk  : outside -> through the doorway -> inside -> back out, one
//                                     capture every 0.5 s of simulated time.
enum class ExposureRoomMode { Off, Door, Window, Walk };

ExposureRoomMode RequestedExposureRoom() {
    const char* mode = std::getenv("VIXEN_LOOKDEV_EXPOSURE_ROOM");
    if (!mode) return ExposureRoomMode::Off;
    const std::string_view value(mode);
    if (value == "door") return ExposureRoomMode::Door;
    if (value == "window") return ExposureRoomMode::Window;
    if (value == "walk") return ExposureRoomMode::Walk;
    return ExposureRoomMode::Off;
}

// World units (the look-dev stage spans 0..10; its ground top is y = 1.8).
constexpr glm::vec3 kRoomCenter{13.5f, 3.1f, 5.0f};
constexpr glm::vec3 kRoomOuterHalf{2.2f, 1.3f, 2.2f};
constexpr float kRoomWall = 0.15f;
constexpr glm::vec3 kRoomDoorCenter{13.5f, 2.75f, 7.2f};
constexpr glm::vec3 kRoomDoorHalf{0.6f, 0.95f, 0.4f};
constexpr glm::vec3 kRoomWindowCenter{15.7f, 3.25f, 5.0f};
constexpr glm::vec3 kRoomWindowHalf{0.4f, 0.5f, 0.8f};
// Ground pad under the room and its doorway approach, flush with the stage ground.
constexpr glm::vec3 kRoomPadCenter{14.5f, 1.65f, 7.0f};
constexpr glm::vec3 kRoomPadHalf{4.5f, 0.15f, 5.0f};
// The renderer's ambient term is an unoccluded sky fill, so the stage's midday ambient (0.14)
// would light the closed interior as brightly as open ground. The room scenes keep the midday
// sun and lower the fill to 0.01, about 6.8 EV under the sun (a real interior sits 5-8 EV under
// its sunlit exterior), so the interior is lit mainly through its openings.
constexpr float kRoomAmbient = 0.01f;
// The stage's authored sky is a dark navy (0.02-0.06) that would make "outside" darker than the
// room walls. The room scenes use a daylight sky at about a tenth of sunlit white, as a clear
// sky is next to a sunlit white wall.
constexpr glm::vec3 kRoomSkyColor{0.05f, 0.08f, 0.18f};
constexpr glm::vec3 kRoomOutsideEye{13.5f, 3.6f, 12.0f};
constexpr glm::vec3 kRoomOutsideTarget{13.5f, 2.5f, 5.0f};
constexpr glm::vec3 kRoomInsideEye{13.5f, 3.0f, 4.2f};
constexpr glm::vec3 kRoomInsideTarget{13.5f, 2.7f, -2.0f};
constexpr glm::vec3 kRoomWindowEye{11.6f, 3.1f, 5.0f};
constexpr glm::vec3 kRoomWindowTarget{20.0f, 2.4f, 5.0f};
constexpr float kRoomWalkCaptureSeconds = 0.5f;
constexpr float kRoomWalkSeconds = 13.0f;

// Walk timeline: 0-2 s outside, 2-3 s through the doorway, 3-8 s inside, 8-9 s back out,
// 9-13 s outside. Facing -Z throughout, so the inside hold looks at the dark back wall.
std::pair<glm::vec3, glm::vec3> RoomWalkPose(float seconds) {
    auto blend = [](float t) { return std::clamp(t, 0.0f, 1.0f); };
    float inside = 0.0f;
    if (seconds >= 2.0f && seconds < 3.0f) inside = blend(seconds - 2.0f);
    else if (seconds >= 3.0f && seconds < 8.0f) inside = 1.0f;
    else if (seconds >= 8.0f && seconds < 9.0f) inside = 1.0f - blend(seconds - 8.0f);
    return {glm::mix(kRoomOutsideEye, kRoomInsideEye, inside),
            glm::mix(kRoomOutsideTarget, kRoomInsideTarget, inside)};
}

float CaptureStepSeconds() {
    // Matches BuildRenderGraph's offscreen exposure step (1/60 s unless VIXEN_HDR_EXPOSURE_DT).
    const char* raw = std::getenv("VIXEN_HDR_EXPOSURE_DT");
    const float step = raw && *raw ? std::strtof(raw, nullptr) : 0.0f;
    return step > 0.0f ? step : 1.0f / 60.0f;
}

Vixen::SVO::Recipe::SdfInstruction RoomBox(const glm::vec3& center, const glm::vec3& half) {
    Vixen::SVO::Recipe::SdfInstruction op{};
    op.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::RoundedBox);
    op.data[0] = half.x;
    op.data[1] = half.y;
    op.data[2] = half.z;
    op.data[4] = center.x;
    op.data[5] = center.y;
    op.data[6] = center.z;
    return op;
}

// Outer box minus inner box (the shell), minus the doorway, minus the window.
std::vector<Vixen::SVO::Recipe::SdfInstruction> ExposureRoomInstructions() {
    Vixen::SVO::Recipe::SdfInstruction subtract{};
    subtract.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Subtract);
    return {RoomBox(kRoomCenter, kRoomOuterHalf), RoomBox(kRoomCenter, kRoomOuterHalf - glm::vec3(kRoomWall)),
            subtract, RoomBox(kRoomDoorCenter, kRoomDoorHalf), subtract,
            RoomBox(kRoomWindowCenter, kRoomWindowHalf), subtract};
}

std::vector<CaptureScenario> BuildExposureRoomScenarios(ExposureRoomMode mode) {
    const auto& presets = Vixen::App::Lookdev::LightingPresets();
    auto lighting = *std::find_if(presets.begin(), presets.end(),
        [](const auto& preset) { return std::string_view(preset.name) == "midday"; });
    lighting.ambient = kRoomAmbient;
    std::vector<CaptureScenario> scenarios;
    auto posed = [&](std::string filename, const glm::vec3& eye, const glm::vec3& target) {
        CaptureScenario scenario{lighting, 0.0f, std::move(filename)};
        scenario.posed = true;
        scenario.eye = eye;
        scenario.target = target;
        scenarios.push_back(std::move(scenario));
    };
    if (mode == ExposureRoomMode::Door) posed("room-door-outside.png", kRoomOutsideEye, kRoomOutsideTarget);
    if (mode == ExposureRoomMode::Window) posed("room-window-inside.png", kRoomWindowEye, kRoomWindowTarget);
    if (mode == ExposureRoomMode::Walk) {
        const int captures = static_cast<int>(kRoomWalkSeconds / kRoomWalkCaptureSeconds);
        for (int i = 1; i <= captures; ++i) {
            const float seconds = kRoomWalkCaptureSeconds * static_cast<float>(i);
            const auto [eye, target] = RoomWalkPose(seconds);
            std::ostringstream filename;
            filename << "room-walk-t" << std::setfill('0') << std::setw(5) << std::fixed
                     << std::setprecision(1) << seconds << ".png";
            posed(filename.str(), eye, target);
        }
    }
    return scenarios;
}

std::vector<CaptureScenario> BuildScenarios() {
    const auto& reviewAngles = Vixen::App::Lookdev::ReviewAngles();
    const auto& presets = Vixen::App::Lookdev::LightingPresets();
    const char* requestedState = std::getenv("VIXEN_LOOKDEV_CAPTURE_STATE");
    const char* requestedAngleText = std::getenv("VIXEN_LOOKDEV_CAPTURE_ANGLE");
    float storedSdfYawRadians = 0.0f;
    if (const char* yawText = std::getenv("VIXEN_GLYPHSDF_CAPTURE_YAW_DEGREES")) {
        char* end = nullptr;
        const float yawDegrees = std::strtof(yawText, &end);
        if (end != yawText && *end == '\0' && std::isfinite(yawDegrees) &&
            yawDegrees >= -180.0f && yawDegrees <= 180.0f) {
            storedSdfYawRadians = yawDegrees * 0.017453292519943295f;
        }
    }
    int requestedAngle = -1;
    if (requestedAngleText && *requestedAngleText != '\0') {
        char* end = nullptr;
        const long parsed = std::strtol(requestedAngleText, &end, 10);
        if (end != requestedAngleText && *end == '\0' && parsed >= 0 && parsed < 4) {
            requestedAngle = static_cast<int>(parsed);
        }
    }
    if (const ExposureRoomMode room = RequestedExposureRoom(); room != ExposureRoomMode::Off)
        return BuildExposureRoomScenarios(room);
    if (LodSwitchRequested()) return BuildLodSwitchScenarios();
    std::vector<CaptureScenario> scenarios;
    if (std::getenv("VIXEN_GLYPHSDF_SCENE") || std::getenv("VIXEN_SDF_FILTER_NON_TEXT")) {
        const char* variant = std::getenv("VIXEN_GLYPHSDF_VARIANT");
        const bool compare = std::getenv("VIXEN_GLYPHSDF_COMPARE") != nullptr ||
            std::getenv("VIXEN_SDF_FILTER_NON_TEXT") != nullptr;
        const auto preset = std::find_if(presets.begin(), presets.end(), [](const auto& value) {
            return value.name == "midday";
        });
        if (preset != presets.end())
            scenarios.push_back({*preset, storedSdfYawRadians, compare
                ? (std::getenv("VIXEN_SDF_FILTER_NON_TEXT")
                    ? "sdf-filter-nontext-analytic-vs-voxel.png"
                    : "glyphsdf-analytic-vs-voxel.png")
                : std::string("glyphsdf-") + (variant ? variant : "latin-carved") + ".png"});
        return scenarios;
    }

    const bool slowPan = std::getenv("VIXEN_LOOKDEV_CAPTURE_PAN") != nullptr;
    constexpr size_t kPanAngles = 24;
    const size_t angleCount = slowPan ? kPanAngles : reviewAngles.size();
    // VIXEN_LOOKDEV_CAPTURE_STATE selects one state, or an ordered comma list
    // (e.g. "night-service,midday") so one process witnesses exposure adaptation
    // across a lighting switch.
    std::vector<std::reference_wrapper<const std::decay_t<decltype(presets.front())>>> ordered;
    if (requestedState && *requestedState != '\0') {
        std::istringstream names(requestedState);
        for (std::string name; std::getline(names, name, ',');) {
            for (const auto& preset : presets)
                if (preset.name == name) ordered.emplace_back(preset);
        }
    } else {
        for (const auto& preset : presets) ordered.emplace_back(preset);
    }
    scenarios.reserve(ordered.size() * angleCount);
    for (const auto& presetRef : ordered) {
        const auto& preset = presetRef.get();
        for (size_t angle = 0; angle < angleCount; ++angle) {
            if (!slowPan && requestedAngle >= 0 && static_cast<int>(angle) != requestedAngle)
                continue;
            float yaw = slowPan
                ? 6.28318530718f * static_cast<float>(angle) / static_cast<float>(kPanAngles)
                : reviewAngles[angle].yawRadians;
            if (const char* offsetText = std::getenv("VIXEN_LOOKDEV_CAPTURE_YAW_OFFSET_DEGREES"))
                yaw += std::strtof(offsetText, nullptr) * 0.017453292519943295f;
            std::ostringstream filename;
            filename << preset.name << (slowPan ? "-pan-" : "-angle-")
                     << std::setfill('0') << std::setw(slowPan ? 2 : 0) << angle << ".png";
            scenarios.push_back({preset, yaw, filename.str()});
        }
    }
    return scenarios;
}

struct GlyphSdfSceneBundle {
    Vixen::SVO::ConcatenatedOctrees pool;
    std::vector<Vixen::SVO::BodyInstanceGpu> instances;
    std::vector<std::pair<uint32_t, Vixen::SVO::RecipeRegistry::RecipeEntry>> proceduralRecipes;
    glm::vec3 frameMin{std::numeric_limits<float>::max()};
    glm::vec3 frameMax{std::numeric_limits<float>::lowest()};
};

struct RecipePreviewSceneBundle {
    std::string recipeId;
    std::string sourcePath;
    uint32_t numericRecipeId = 0;
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    glm::vec3 frameCenter = Vixen::App::Lookdev::kStageAnchor;
    float scale = 0.08f;
    float boundRadius = 0.0f;
    uint32_t nestingDepth = 0;
    std::vector<std::pair<uint32_t, Vixen::SVO::RecipeRegistry::RecipeEntry>> dependencies;
};

// The pack recipe being captured: the id the enumerating test selected from the pack's own listing,
// else the explicit VIXEN_LOOKDEV_RECIPE_ID. Empty when neither is set.
std::string& SelectedPackRecipeId() {
    static std::string selected;
    return selected;
}

std::string RequestedPackRecipeId() {
    if (!SelectedPackRecipeId().empty()) return SelectedPackRecipeId();
    const char* env = std::getenv("VIXEN_LOOKDEV_RECIPE_ID");
    return env ? env : "";
}

bool RecipePreviewRequested() {
    return std::getenv("VIXEN_LOOKDEV_RECIPE_PATH") != nullptr ||
           (std::getenv("VIXEN_LOOKDEV_PACK_ROOT") != nullptr && !RequestedPackRecipeId().empty());
}

// Label text for a recipe's GlyphOutline rows, derived from the recipe's own id (the part after the
// pack prefix, separators as spaces, upper-cased) so no content id is named in engine code.
std::string RecipeGlyphLabel(const std::string& recipeId) {
    std::string label = recipeId.substr(recipeId.find(':') == std::string::npos ? 0 : recipeId.find(':') + 1);
    for (char& c : label)
        c = (c == '-' || c == '_') ? ' ' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return label;
}

std::string RecipePreviewFailure(const std::string& path, const std::string& op,
                                 const std::string& fix) {
    return "R796 recipe preview failed: '" + path + "' contains " + op + "; fix: " + fix;
}

bool ReadBinaryFile(const std::filesystem::path& path, std::vector<uint8_t>& bytes,
                    std::string& error) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        error = "R796 recipe preview failed: cannot open '" + path.string() +
            "'; fix: provide a readable .vrc/.vxd file";
        return false;
    }
    const auto size = file.tellg();
    if (size <= 0) {
        error = "R796 recipe preview failed: '" + path.string() +
            "' is empty; fix: export a VRC1 recipe or a VDC1 document";
        return false;
    }
    bytes.resize(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) {
        error = "R796 recipe preview failed: read error in '" + path.string() +
            "'; fix: replace the truncated recipe asset";
        return false;
    }
    return true;
}

bool ParseRecipeParams(std::vector<float>& params, std::string& error) {
    const char* raw = std::getenv("VIXEN_LOOKDEV_RECIPE_PARAMS");
    if (!raw || *raw == '\0') return true;
    std::istringstream values(raw);
    std::string token;
    size_t index = 0;
    while (std::getline(values, token, ',')) {
        if (index == params.size()) params.push_back(0.f);
        char* end = nullptr;
        const float value = std::strtof(token.c_str(), &end);
        if (end == token.c_str() || *end != '\0' || !std::isfinite(value)) {
            error = "R796 recipe preview failed: invalid recipe value '" + token +
                    "'; fix: pass finite comma-separated floats in VIXEN_LOOKDEV_RECIPE_PARAMS";
            return false;
        }
        params[index++] = value;
    }
    return true;
}

bool ParseRecipeScale(float& scale, std::string& error) {
    const char* raw = std::getenv("VIXEN_LOOKDEV_RECIPE_SCALE");
    if (!raw || *raw == '\0') return true;
    char* end = nullptr;
    const float value = std::strtof(raw, &end);
    if (end == raw || *end != '\0' || !std::isfinite(value) || value <= 0.0f) {
        error = "R796 recipe preview failed: invalid VIXEN_LOOKDEV_RECIPE_SCALE; "
                "fix: pass one positive finite scale value";
        return false;
    }
    scale = value;
    return true;
}

// R892.14: the imported (baked) form of a bundled face, written by the build (vixen_glyph_bake).
std::shared_ptr<const Vixen::SVO::Recipe::GlyphBakeFace> LoadBundledGlyphBake(bool notoArabic, std::string& error) {
    std::string reason;
    // The decompressed image comes from the shared cache by content key (R892.19).
    auto bake = Vixen::SVO::Recipe::LoadGlyphBakeFace(
        notoArabic ? "NotoSansArabic-VF" : "LatoLatin-Regular", TEXT_GLYPH_BAKE_MANIFEST,
        Vixen::SVO::Recipe::GlyphBakeCacheDirectory(), &reason);
    if (!bake) error = "the baked glyphs of the bundled face are unavailable: " + reason;
    return bake;
}

bool LoadRecipeGlyphRows(Vixen::SVO::RecipeRegistry::RecipeEntry& entry,
                         const std::string& recipeId, const std::string& sourcePath,
                         std::string& error) {
    using Vixen::SVO::Recipe::SdfOpCode;
    size_t glyphCount = 0;
    for (const auto& instruction : entry.bytecode) {
        if (static_cast<SdfOpCode>(instruction.opCode) != SdfOpCode::GlyphOutline) continue;
        const auto localIndex = std::bit_cast<uint32_t>(instruction.data[0]);
        glyphCount = std::max(glyphCount, static_cast<size_t>(localIndex) + 1u);
    }
    if (glyphCount == 0) return true;

    std::string text = RecipeGlyphLabel(recipeId);
    if (const char* requested = std::getenv("VIXEN_LOOKDEV_RECIPE_TEXT"); requested && *requested)
        text = requested;

    FT_Library library = nullptr;
    FT_Face face = nullptr;
    if (FT_Init_FreeType(&library) != 0 || FT_New_Face(library, TEXT_LATO_FONT_PATH, 0, &face) != 0 ||
        FT_Set_Char_Size(face, 0, 24 * 64, 0, 0) != 0) {
        if (face) FT_Done_Face(face);
        if (library) FT_Done_FreeType(library);
        error = "R796 recipe preview failed for '" + sourcePath +
            "': GlyphOutline needs the bundled Lato face; fix: restore TEXT_LATO_FONT_PATH";
        return false;
    }
    Vixen::Text::GlyphAtlas atlas;
    const auto glyphBake = LoadBundledGlyphBake(false, error);
    if (!glyphBake) {
        FT_Done_Face(face);
        FT_Done_FreeType(library);
        return false;
    }
    atlas.AttachGlyphBake(face, glyphBake);
    for (const unsigned char character : text) {
        const FT_UInt glyphIndex = FT_Get_Char_Index(face, character);
        if (!glyphIndex) continue;
        // Only the atlas side effect is wanted: the rows are read back through OutlineBlob() below.
        static_cast<void>(atlas.GetOrAddOutlineIndex(face, glyphIndex));
    }
    const auto rows = atlas.OutlineBlob();
    if (rows.size() < glyphCount) {
        FT_Done_Face(face);
        FT_Done_FreeType(library);
        error = RecipePreviewFailure(sourcePath, "GlyphOutline row " + std::to_string(glyphCount - 1),
                                     "set VIXEN_LOOKDEV_RECIPE_TEXT to text with enough glyph rows for the VRC1 program");
        return false;
    }
    entry.glyphInstances.assign(rows.begin(), rows.begin() + glyphCount);
    const auto bakedRows = atlas.BakedBlob();
    entry.glyphBakedRows.assign(bakedRows.begin(), bakedRows.begin() + glyphCount);
    FT_Done_Face(face);
    FT_Done_FreeType(library);
    return true;
}

uint32_t RecipePreviewNumericId(std::string_view name) {
    uint32_t hash = 2166136261u;
    for (const unsigned char c : name) {
        hash ^= c;
        hash *= 16777619u;
    }
    return 0xA0000000u | (hash & 0x0FFFFFFFu);
}

bool LoadRecipeFile(const std::string& sourcePath, Vixen::SVO::RecipeRegistry::RecipeEntry& entry,
                    const Vixen::SVO::RuntimeMaterialTable* materialTable,
                    std::string& error) {
    const std::string extension = std::filesystem::path(sourcePath).extension().string();
    if (extension == ".vrc") {
        std::vector<uint8_t> blob;
        if (!ReadBinaryFile(sourcePath, blob, error)) return false;
        Yeroket::Sdf::Generated::RecipeContainerView view{};
        if (!Yeroket::Sdf::Generated::ReadRecipeContainer(blob.data(), blob.size(), view)) {
            error = "R796 recipe preview failed: '" + sourcePath +
                "' is not a valid VRC1 container; fix: export the flattened recipe with the pack baker";
            return false;
        }
        entry.bytecode.assign(view.instructions, view.instructions + view.header.instructionCount);
        entry.bakeResolution = view.header.bakeResolution;
        entry.bandVoxels = view.header.bandVoxels;
        entry.brickDepth = view.header.brickDepth;
    } else if (extension == ".vxd") {
        Vixen::Editor::EditorDocumentModel document;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        uint32_t documentDefaultMaterial = Vixen::SVO::kMaterialRefNone;
        const Vixen::Editor::EditorDocumentModel::MaterialReferenceResolver materialResolver =
            [materialTable](const std::string& reference, uint32_t& materialId) {
                if (!materialTable || !materialTable->Loaded()) return false;
                materialId = materialTable->GlobalRefFor(reference);
                return materialId != Vixen::SVO::kMaterialRefNone;
            };
        if (!document.Load(sourcePath, diagnostic) ||
            !document.FlattenToRecipeEntry(entry, document.CaptureBakeSnapshot(), {}, materialResolver,
                                           true, documentDefaultMaterial, diagnostic)) {
            error = "R796 recipe preview failed for '" + sourcePath + "': " + diagnostic.message +
                "; fix: repair the VDC1 layers or export a valid VRC1 blob";
            return false;
        }
        if (materialTable && materialTable->Loaded()) {
            std::string materialError;
            if (!materialTable->ConvertMaterialHandlesToRuntimeRows(
                    entry.bytecode, documentDefaultMaterial, materialError)) {
                error = "R796 recipe preview failed for '" + sourcePath + "': " + materialError;
                return false;
            }
        }
        entry.defaultMaterialId = documentDefaultMaterial;
        std::array<float, 3> previewCenter{};
        float previewRadius = 0.0f;
        document.DeriveBoundsOf(entry, previewCenter, previewRadius);
        entry.boundCenter = glm::vec3(previewCenter[0], previewCenter[1], previewCenter[2]);
        entry.boundRadius = previewRadius;
        const auto defaults = document.EffectiveParameterValues();
        entry.parameterValues.assign(defaults.begin(), defaults.end());
    } else {
        error = "R796 recipe preview failed: unsupported recipe file '" + sourcePath +
            "'; fix: provide a .vrc or .vxd render_recipe asset";
        return false;
    }
    return true;
}

bool LoadNamedRecipePreview(RecipePreviewSceneBundle& scene, std::string& error,
                            const Vixen::SVO::RuntimeMaterialTable* materialTable = nullptr) {
    if (!RecipePreviewRequested()) return true;

    std::string sourcePath;
    Vixen::Editor::PackRecipeSource packSource;
    std::vector<Vixen::Editor::PackRecipe> packRecipes;
    const char* packRoot = std::getenv("VIXEN_LOOKDEV_PACK_ROOT");
    const std::string requestedIdText = RequestedPackRecipeId();
    const char* requestedId = requestedIdText.empty() ? nullptr : requestedIdText.c_str();
    if (packRoot && requestedId) {
        const std::filesystem::path root(packRoot);
        const char* schemaEnv = std::getenv("VIXEN_LOOKDEV_PACK_SCHEMA");
        const std::filesystem::path schema = schemaEnv && *schemaEnv
            ? std::filesystem::path(schemaEnv) : root / "schemas.json";
        if (!packSource.Configure(root.string(), schema.string(), RECIPE_TOOL_PATH, error)) {
            error = "R796 recipe preview failed for pack '" + root.string() + "': " + error +
                    "; fix: provide manifest.utdl and schemas.json with render_recipe.assetFiles";
            return false;
        }
        const auto* recipe = packSource.Find(requestedId);
        if (recipe == nullptr) {
            error = "R796 recipe preview failed: unknown recipe id '" + std::string(requestedId) +
                    "' in pack '" + root.string() + "'; fix: choose one of the ids listed by PackRecipeSource";
            return false;
        }
        if (!packSource.Ready(*recipe, error)) return false;
        sourcePath = recipe->document;
        scene.recipeId = requestedId;
        packRecipes = packSource.Recipes();
    } else if (const char* path = std::getenv("VIXEN_LOOKDEV_RECIPE_PATH")) {
        sourcePath = path;
        scene.recipeId = std::filesystem::path(path).stem().string();
    } else {
        error = "R796 recipe preview failed: recipe path and pack/id must be supplied; "
                "fix: set VIXEN_LOOKDEV_RECIPE_PATH or VIXEN_LOOKDEV_PACK_ROOT plus VIXEN_LOOKDEV_RECIPE_ID";
        return false;
    }

    scene.sourcePath = sourcePath;
    scene.numericRecipeId = RecipePreviewNumericId(scene.recipeId);
    if (!LoadRecipeFile(sourcePath, scene.entry, materialTable, error)) return false;

    const bool editorDocumentPlacement = std::filesystem::path(sourcePath).extension() == ".vxd";
    if (editorDocumentPlacement) {
        // VDC1 documents keep their document-space geometry, but the look-dev turntable stages
        // each preview at the same authored anchor as the ordinary recipe preview.
        scene.frameCenter = Vixen::App::Lookdev::kStageAnchor;
        scene.scale = 1.0f;
    }
    if (!ParseRecipeParams(scene.entry.parameterValues, error) || !ParseRecipeScale(scene.scale, error)) return false;
    if (!LoadRecipeGlyphRows(scene.entry, scene.recipeId, sourcePath, error)) return false;
    std::vector<uint32_t> pending;
    for (const auto& instruction : scene.entry.bytecode)
        if (static_cast<Vixen::SVO::Recipe::SdfOpCode>(instruction.opCode) ==
            Vixen::SVO::Recipe::SdfOpCode::InvokeRecipe)
            pending.push_back(static_cast<uint32_t>(instruction.data[0]));
    for (uint32_t depth = 1; !pending.empty(); ++depth) {
        scene.nestingDepth = depth;
        if (depth > Vixen::SVO::RecipeRegistry::kMaxRecipeNestingDepth) {
            error = RecipePreviewFailure(sourcePath, "InvokeRecipe nesting beyond four hops",
                                         "flatten the recipe or keep the callee chain at four hops or fewer");
            return false;
        }
        std::vector<uint32_t> next;
        for (const uint32_t dependencyId : pending) {
            const auto alreadyLoaded = std::find_if(scene.dependencies.begin(), scene.dependencies.end(),
                [dependencyId](const auto& item) { return item.first == dependencyId; });
            if (alreadyLoaded != scene.dependencies.end()) continue;
            auto recipe = std::find_if(packRecipes.begin(), packRecipes.end(),
                [dependencyId](const auto& item) { return RecipePreviewNumericId(item.id) == dependencyId; });
            if (recipe == packRecipes.end()) {
                error = RecipePreviewFailure(sourcePath, "InvokeRecipe callee id " + std::to_string(dependencyId),
                                             "add that recipe to the configured pack and regenerate its recipe ids");
                return false;
            }
            Vixen::SVO::RecipeRegistry::RecipeEntry dependencyEntry;
            if (!packSource.Ready(*recipe, error) ||
                !LoadRecipeFile(recipe->document, dependencyEntry, materialTable, error) ||
                !LoadRecipeGlyphRows(dependencyEntry, recipe->id, recipe->path, error)) return false;
            for (const auto& instruction : dependencyEntry.bytecode)
                if (static_cast<Vixen::SVO::Recipe::SdfOpCode>(instruction.opCode) ==
                    Vixen::SVO::Recipe::SdfOpCode::InvokeRecipe)
                    next.push_back(static_cast<uint32_t>(instruction.data[0]));
            scene.dependencies.emplace_back(dependencyId, std::move(dependencyEntry));
        }
        pending = std::move(next);
    }
    auto validateProgram = [&](const std::string& path,
                               const Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
        for (const auto& instruction : entry.bytecode) {
            if (!Vixen::SVO::Recipe::IsValidSdfOpCode(instruction.opCode)) {
                error = RecipePreviewFailure(path,
                    "unknown opcode " + std::to_string(instruction.opCode),
                    "use an opcode in the generated SDF opcode catalogue");
                return false;
            }
            const auto op = static_cast<Vixen::SVO::Recipe::SdfOpCode>(instruction.opCode);
            if (op == Vixen::SVO::Recipe::SdfOpCode::InvokeRecipe && packRecipes.empty()) {
                error = RecipePreviewFailure(path, "InvokeRecipe without a pack-resolved callee",
                    "include the callee recipe in the pack and register it before the subject");
                return false;
            }
        }
        return true;
    };
    if (!validateProgram(sourcePath, scene.entry)) return false;
    for (const auto& dependency : scene.dependencies) {
        const auto recipe = std::find_if(packRecipes.begin(), packRecipes.end(),
            [&dependency](const auto& item) {
                return RecipePreviewNumericId(item.id) == dependency.first;
            });
        if (recipe != packRecipes.end() && !validateProgram(recipe->path, dependency.second)) return false;
    }

    // Recipe space is the document's own bake domain, not the origin: a pack document is authored
    // about the grid centre, so a fixed origin-centred fallback sphere would cull the whole body.
    Vixen::SVO::Recipe::RecipeBoundsResult bounds{};
    const char* boundsSource = "derived-interval";
    if (editorDocumentPlacement) {
        bounds.center = scene.entry.boundCenter;
        bounds.radius = scene.entry.boundRadius;
        bounds.ok = std::isfinite(bounds.radius) && bounds.radius > 0.0f;
        boundsSource = "document-model";
    } else {
        const std::span<const float> boundParams(scene.entry.parameterValues);
        bounds = Vixen::SVO::Recipe::DeriveConservativeBounds(
            scene.entry.bytecode.data(), static_cast<uint32_t>(scene.entry.bytecode.size()), boundParams);
        if (!bounds.ok) {
            bounds = Vixen::SVO::Recipe::DeriveSampledBounds(
                scene.entry.bytecode.data(), static_cast<uint32_t>(scene.entry.bytecode.size()),
                boundParams, scene.entry.bakeResolution);
            boundsSource = "sampled";
        }
    }
    if (!bounds.ok) {
        error = RecipePreviewFailure(sourcePath, "a program whose bounds cannot be derived (no surface in the bake domain, or InvokeRecipe)",
                                     "author geometry inside the document's bake grid; bounds for callee programs need an authored bound");
        return false;
    }
    scene.entry.boundCenter = bounds.center;
    scene.entry.boundRadius = bounds.radius;
    scene.boundRadius = bounds.radius;
    std::printf("[RECIPE_PREVIEW] id=%s source=%s ops=%zu nesting=%u bounds=%s center=%.2f,%.2f,%.2f radius=%.3f bucket=single\n",
                scene.recipeId.c_str(), scene.sourcePath.c_str(), scene.entry.bytecode.size(),
                scene.nestingDepth, boundsSource,
                scene.entry.boundCenter.x, scene.entry.boundCenter.y, scene.entry.boundCenter.z,
                scene.boundRadius);
    std::fflush(stdout);
    return true;
}

void IncludeInFrame(GlyphSdfSceneBundle& scene, const glm::vec3& worldCenter,
                    const glm::vec3& worldHalfExtent) {
    scene.frameMin = glm::min(scene.frameMin, worldCenter - worldHalfExtent);
    scene.frameMax = glm::max(scene.frameMax, worldCenter + worldHalfExtent);
}

// A stored octree spans the normalized [0,10]^3 body frame over its whole bake grid, so the scale
// that matches an analytic instance and the origin that puts the bake centre on worldCenter both
// follow from the grid; call sites never compensate by hand.
glm::mat4 StoredInstanceModel(float analyticScale, int bakeResolution, float recipeUnitsPerVoxel,
                              float bakeCenterCoordinate, const glm::vec3& worldCenter) {
    const float storedScale = analyticScale * static_cast<float>(bakeResolution) *
        recipeUnitsPerVoxel / 10.0f;
    const glm::vec3 storedOrigin = worldCenter - glm::vec3(
        10.0f * bakeCenterCoordinate / static_cast<float>(bakeResolution) * storedScale);
    return glm::translate(glm::mat4(1.0f), storedOrigin) *
        glm::scale(glm::mat4(1.0f), glm::vec3(storedScale));
}

// Distance from which the frame's xy extent fits the vertical FOV and the window aspect.
float FitOrbitDistance(const GlyphSdfSceneBundle& scene, float aspect) {
    const float tanHalfFov = std::tan(glm::radians(kCaptureFovDegrees) * 0.5f);
    const glm::vec3 halfExtent = (scene.frameMax - scene.frameMin) * 0.5f;
    return kFrameMargin * std::max(halfExtent.y / tanHalfFov, halfExtent.x / (tanHalfFov * aspect));
}

struct GlyphSdfRecipe {
    std::string label;
    std::vector<Vixen::SVO::Recipe::SdfInstruction> instructions;
    glm::vec3 bodyCenter{0.0f};
    glm::vec3 halfExtent{0.0f}; // recipe units, the plaques' union
    glm::vec3 color{1.0f};
    bool carved = false;
};

bool BuildGlyphSdfScene(GlyphSdfSceneBundle& scene, const std::filesystem::path& evidenceDir,
                        bool compareAnalyticAndVoxel, std::string& error) {
    using Vixen::SVO::Recipe::SdfInstruction;
    using Vixen::SVO::Recipe::SdfOpCode;
    using Vixen::Text::GlyphOutlineInstance;
    using Vixen::Text::PathSegment;
    using Vixen::Text::PositionedGlyphOutline;
    using Vixen::Text::WorldTextLayout;

    const bool rtlProof = std::getenv("VIXEN_GLYPHSDF_RTL_PROOF") != nullptr;
    FT_Library library = nullptr;
    FT_Face face = nullptr;
    const char* fontPath = rtlProof ? TEXT_NOTO_ARABIC_FONT_PATH : TEXT_LATO_FONT_PATH;
    if (FT_Init_FreeType(&library) != 0 ||
        FT_New_Face(library, fontPath, 0, &face) != 0 ||
        FT_Set_Char_Size(face, 0, 24 * 64, 0, 0) != 0) {
        if (face) FT_Done_Face(face);
        if (library) FT_Done_FreeType(library);
        error = "could not initialize the bundled Lato face for GlyphOutline scene capture";
        return false;
    }

    Vixen::Text::GlyphAtlas glyphAtlas;
    const auto glyphBake = LoadBundledGlyphBake(rtlProof, error);
    if (!glyphBake) {
        FT_Done_Face(face);
        FT_Done_FreeType(library);
        return false;
    }
    glyphAtlas.AttachGlyphBake(face, glyphBake);
    constexpr std::array<std::uint32_t, 2> requiredScriptTags{{
        (static_cast<std::uint32_t>('L') << 24U) | (static_cast<std::uint32_t>('a') << 16U) |
        (static_cast<std::uint32_t>('t') << 8U) | static_cast<std::uint32_t>('n'),
        (static_cast<std::uint32_t>('A') << 24U) | (static_cast<std::uint32_t>('r') << 16U) |
        (static_cast<std::uint32_t>('a') << 8U) | static_cast<std::uint32_t>('b')}};
    const std::span<const std::uint32_t> requiredScripts(
        requiredScriptTags.data(), rtlProof ? requiredScriptTags.size() : 1U);
    const auto makePreset = [rtlProof](Vixen::Text::TextDirection direction) {
        Vixen::Text::PresetDesc preset{};
        preset.direction = direction;
        preset.shapingClass = Vixen::Text::ShapingClass::Default;
        preset.lineBreakingClass = Vixen::Text::LineBreakingClass::Word;
        preset.requiredScriptOrdinalCount = rtlProof ? 2 : 1;
        return preset;
    };

    constexpr std::string_view rtlProofText = "\xD8\xB3\xD9\x84\xD8\xA7\xD9\x85 ABC";
    const std::string_view latinText = rtlProof ? rtlProofText : "OPEN";
    const std::string_view rtlText = rtlProof ? rtlProofText : "NEPO";
    std::array<WorldTextLayout, 2> layouts{
        Vixen::Text::ShapeWorldText(makePreset(Vixen::Text::TextDirection::LeftToRight),
                                    requiredScripts, glyphAtlas, face, latinText, "en"),
        Vixen::Text::ShapeWorldText(makePreset(Vixen::Text::TextDirection::RightToLeft),
                                    requiredScripts, glyphAtlas, face, rtlText, "qps-rtl")};
    if (!layouts[0].valid || !layouts[1].valid || layouts[0].glyphs.empty() || layouts[1].glyphs.empty()) {
        FT_Done_Face(face);
        FT_Done_FreeType(library);
        error = "HarfBuzz did not produce positioned Latin and qps-rtl glyph runs";
        return false;
    }
    if (rtlProof) {
        const auto hasRtlRun = [](const WorldTextLayout& layout) {
            return std::any_of(layout.glyphs.begin(), layout.glyphs.end(),
                               [](const PositionedGlyphOutline& glyph) { return glyph.rightToLeft; });
        };
        const auto clustersInVisualOrder = [](const WorldTextLayout& layout) {
            std::vector<std::uint32_t> clusters;
            clusters.reserve(layout.glyphs.size());
            for (const PositionedGlyphOutline& glyph : layout.glyphs)
                clusters.push_back(glyph.cluster);
            return clusters;
        };
        if (layouts[1].direction != Vixen::Text::TextDirection::RightToLeft ||
            !layouts[1].mirrorX || !hasRtlRun(layouts[1]) ||
            clustersInVisualOrder(layouts[0]) == clustersInVisualOrder(layouts[1])) {
            std::ostringstream diagnostic;
            diagnostic << "the qps-rtl proof did not produce a mirrored RTL run with a distinct cluster order"
                       << " (direction="
                       << (layouts[1].direction == Vixen::Text::TextDirection::RightToLeft ? "RTL" : "LTR")
                       << ", mirror=" << (layouts[1].mirrorX ? "true" : "false")
                       << ", rtl_run=" << (hasRtlRun(layouts[1]) ? "true" : "false")
                       << ", clusters_differ="
                       << (clustersInVisualOrder(layouts[0]) != clustersInVisualOrder(layouts[1])
                               ? "true" : "false") << ")\n"
                       << "LTR glyphs:";
            for (const PositionedGlyphOutline& glyph : layouts[0].glyphs)
                diagnostic << ' ' << glyph.glyphId << '@' << glyph.cluster
                           << (glyph.rightToLeft ? 'R' : 'L');
            diagnostic << "\nRTL glyphs:";
            for (const PositionedGlyphOutline& glyph : layouts[1].glyphs)
                diagnostic << ' ' << glyph.glyphId << '@' << glyph.cluster
                           << (glyph.rightToLeft ? 'R' : 'L');
            FT_Done_Face(face);
            FT_Done_FreeType(library);
            error = diagnostic.str();
            return false;
        }
    }

    struct Variant {
        const char* name;
        std::size_t layoutIndex;
        bool carved;
    };
    constexpr std::array<Variant, 4> variants{{
        {"latin-carved", 0, true}, {"latin-embossed", 0, false},
        {"qps-rtl-carved", 1, true}, {"qps-rtl-embossed", 1, false}}};
    constexpr std::array<Variant, 1> rtlProofVariants{{
        {"rtl-proof-pair", 0, true}}};
    const char* requestedVariant = std::getenv("VIXEN_GLYPHSDF_VARIANT");
    const std::span<const Variant> selectedVariants = rtlProof
        ? std::span<const Variant>(rtlProofVariants)
        : std::span<const Variant>(variants);
    const auto selected = requestedVariant
        ? std::find_if(selectedVariants.begin(), selectedVariants.end(), [&](const Variant& value) {
              return value.name == std::string(requestedVariant);
          })
        : selectedVariants.begin();
    if (selected == selectedVariants.end()) {
        FT_Done_Face(face);
        FT_Done_FreeType(library);
        error = rtlProof
            ? "VIXEN_GLYPHSDF_VARIANT must select rtl-proof-pair"
            : "VIXEN_GLYPHSDF_VARIANT must select latin-carved, latin-embossed, "
              "qps-rtl-carved, or qps-rtl-embossed";
        return false;
    }
    if (compareAnalyticAndVoxel && selected->name != std::string("latin-carved")) {
        FT_Done_Face(face);
        FT_Done_FreeType(library);
        error = "the analytic-vs-voxel frame is authored for the Latin carved sign";
        return false;
    }

    if (rtlProof) {
        std::ofstream shaping(evidenceDir / "glyphsdf-shaping.txt", std::ios::out | std::ios::trunc);
        if (!shaping) {
            FT_Done_Face(face);
            FT_Done_FreeType(library);
            error = "could not write the GlyphOutline shaping evidence";
            return false;
        }
        shaping << "font=" << fontPath << '\n'
                << "input_utf8=" << rtlProofText << '\n'
                << "same_literal_for_both_presets=true\n"
                << "capture=side-by-side\n"
                << "screen_assignment=left:ltr(en),right:qps-rtl\n\n";
        const std::array<const char*, 2> labels{{"ltr", "qps-rtl"}};
        const std::array<const char*, 2> languages{{"en", "qps-rtl"}};
        for (std::size_t layoutIndex = 0; layoutIndex < layouts.size(); ++layoutIndex) {
            const WorldTextLayout& layout = layouts[layoutIndex];
            shaping << '[' << labels[layoutIndex] << "]\n"
                    << "language=" << languages[layoutIndex] << '\n'
                    << "direction=" << (layout.direction == Vixen::Text::TextDirection::RightToLeft
                                               ? "RightToLeft" : "LeftToRight") << '\n'
                    << "mirror_x=" << (layout.mirrorX ? "true" : "false") << '\n'
                    << "required_script_table_matches_preset="
                    << (layout.requiredScriptTableMatchesPreset ? "true" : "false") << '\n'
                    << "glyphs_in_visual_run_order=\n";
            for (const PositionedGlyphOutline& glyph : layout.glyphs) {
                shaping << "  glyph_id=" << glyph.glyphId
                        << " cluster=" << glyph.cluster
                        << " outline_segments=" << glyph.instance->SegmentCount
                        << " x=" << glyph.x
                        << " y=" << glyph.y
                        << " advance_x=" << glyph.xAdvance
                        << " rtl_run=" << (glyph.rightToLeft ? "true" : "false") << '\n';
            }
            shaping << '\n';
        }
    }

    const float kGridUnitsPerPixel = rtlProof ? 0.22f : 0.30f;
    const float kOutlineScale = kGridUnitsPerPixel / 64.0f;
    const float kWorldToOutlineUnits = 1.0f / kOutlineScale;
    // GlyphAtlas owns the immutable content-hash-deduplicated blob. Recipe transforms carry
    // placement and scale; no scene-local normalized copy of the outline is uploaded.
    const std::span<const GlyphOutlineInstance> glyphRows = glyphAtlas.OutlineBlob();
    std::array<std::vector<std::uint32_t>, 2> layoutRows;
    auto rowFor = [&](const PositionedGlyphOutline& glyph, std::uint32_t& row) {
        if (!glyph.instance || glyph.outlineIndex >= glyphRows.size()) return false;
        row = glyph.outlineIndex;
        return true;
    };

    const bool rtlProofPair = rtlProof && selected->name == std::string("rtl-proof-pair");
    for (std::size_t layoutIndex = 0; layoutIndex < layouts.size(); ++layoutIndex) {
        if (!rtlProofPair && layoutIndex != selected->layoutIndex) continue;
        for (const PositionedGlyphOutline& glyph : layouts[layoutIndex].glyphs) {
            std::uint32_t row = 0;
            if (!rowFor(glyph, row)) {
                FT_Done_Face(face);
                FT_Done_FreeType(library);
                error = "positioned text glyph did not carry its typed GlyphOutline bucket";
                return false;
            }
            layoutRows[layoutIndex].push_back(row);
        }
    }

    struct GlyphGroup {
        std::uint32_t row = 0;
        float centerX = 0.0f;
        float centerY = 0.0f;
        float width = 0.0f;
        float height = 0.0f;
    };
    std::vector<GlyphOutlineInstance> recipeGlyphRows(glyphRows.begin(), glyphRows.end());
    // R892.14: the baked form of every row, by the same index. A merged row places the baked
    // glyphs where the merge translated their segments.
    const std::span<const Vixen::SVO::Recipe::GlyphBakedRow> glyphBakedRows = glyphAtlas.BakedBlob();
    std::vector<Vixen::SVO::Recipe::GlyphBakedRow> recipeBakedRows(glyphBakedRows.begin(), glyphBakedRows.end());
    std::array<std::vector<GlyphGroup>, 2> glyphGroups;
    if (rtlProofPair) {
        for (std::size_t layoutIndex = 0; layoutIndex < layouts.size(); ++layoutIndex) {
            const WorldTextLayout& layout = layouts[layoutIndex];
            float layoutMinX = std::numeric_limits<float>::max();
            float layoutMinY = std::numeric_limits<float>::max();
            float layoutMaxX = std::numeric_limits<float>::lowest();
            float layoutMaxY = std::numeric_limits<float>::lowest();
            for (const PositionedGlyphOutline& glyph : layout.glyphs) {
                layoutMinX = std::min(layoutMinX, static_cast<float>(glyph.x) + glyph.instance->BoundsMin.X);
                layoutMinY = std::min(layoutMinY, static_cast<float>(glyph.y) + glyph.instance->BoundsMin.Y);
                layoutMaxX = std::max(layoutMaxX, static_cast<float>(glyph.x) + glyph.instance->BoundsMax.X);
                layoutMaxY = std::max(layoutMaxY, static_cast<float>(glyph.y) + glyph.instance->BoundsMax.Y);
            }
            const float textCenterX = (layoutMinX + layoutMaxX) * 0.5f;
            const float textCenterY = (layoutMinY + layoutMaxY) * 0.5f;
            GlyphOutlineInstance merged{};
            Vixen::SVO::Recipe::GlyphBakedRow mergedBaked;
            float minX = std::numeric_limits<float>::max();
            float minY = std::numeric_limits<float>::max();
            float maxX = std::numeric_limits<float>::lowest();
            float maxY = std::numeric_limits<float>::lowest();
            auto flushGroup = [&]() {
                if (merged.SegmentCount == 0) return;
                const float centerX = (minX + maxX) * 0.5f;
                const float centerY = (minY + maxY) * 0.5f;
                for (std::uint32_t segmentIndex = 0; segmentIndex < merged.SegmentCount; ++segmentIndex) {
                    PathSegment& segment = merged.Segments[segmentIndex];
                    const auto recenter = [centerX, centerY](auto& point) {
                        point.X -= centerX;
                        point.Y -= centerY;
                    };
                    recenter(segment.P0);
                    recenter(segment.P1);
                    recenter(segment.P2);
                    recenter(segment.P3);
                }
                for (Vixen::SVO::Recipe::GlyphBakePlacement& placement : mergedBaked.placements) {
                    placement.offsetX -= centerX;
                    placement.offsetY -= centerY;
                }
                merged.BoundsMin = {minX - centerX, minY - centerY, 0.0f};
                merged.BoundsMax = {maxX - centerX, maxY - centerY, 0.0f};
                glyphGroups[layoutIndex].push_back({
                    static_cast<std::uint32_t>(recipeGlyphRows.size()), centerX, centerY,
                    maxX - minX, maxY - minY});
                recipeGlyphRows.push_back(merged);
                recipeBakedRows.push_back(mergedBaked);
                merged = {};
                mergedBaked = {};
                minX = minY = std::numeric_limits<float>::max();
                maxX = maxY = std::numeric_limits<float>::lowest();
            };
            for (const PositionedGlyphOutline& glyph : layout.glyphs) {
                const GlyphOutlineInstance& outline = *glyph.instance;
                if (merged.SegmentCount != 0 &&
                    merged.SegmentCount + outline.SegmentCount >
                        static_cast<std::uint32_t>(Yeroket::Sdf::Kernels::SegmentCapacity)) {
                    flushGroup();
                }
                if (merged.SegmentCount == 0) merged.FillRule = outline.FillRule;
                const float glyphCenterX =
                    (outline.BoundsMin.X + outline.BoundsMax.X) * 0.5f;
                const float glyphCenterY =
                    (outline.BoundsMin.Y + outline.BoundsMax.Y) * 0.5f;
                const float rawX = static_cast<float>(glyph.x) + glyphCenterX - textCenterX;
                const float rawY = static_cast<float>(glyph.y) + glyphCenterY - textCenterY;
                const float translatedX = layout.mirrorX ? -rawX : rawX;
                if (const Vixen::SVO::Recipe::GlyphBakedRow& glyphBaked = glyphBakedRows[glyph.outlineIndex];
                    glyphBaked.Baked()) {
                    mergedBaked.face = glyphBaked.face;
                    mergedBaked.fontUnitsPerRowUnit = glyphBaked.fontUnitsPerRowUnit;
                    mergedBaked.placements.push_back({glyph.glyphId, translatedX, rawY});
                }
                for (std::uint32_t segmentIndex = 0; segmentIndex < outline.SegmentCount; ++segmentIndex) {
                    PathSegment segment = outline.Segments[segmentIndex];
                    const auto translate = [translatedX, rawY](auto& point) {
                        point.X += translatedX;
                        point.Y += rawY;
                    };
                    translate(segment.P0);
                    translate(segment.P1);
                    translate(segment.P2);
                    translate(segment.P3);
                    merged.Segments[merged.SegmentCount++] = segment;
                }
                minX = std::min(minX, translatedX + outline.BoundsMin.X);
                minY = std::min(minY, rawY + outline.BoundsMin.Y);
                maxX = std::max(maxX, translatedX + outline.BoundsMax.X);
                maxY = std::max(maxY, rawY + outline.BoundsMax.Y);
            }
            flushGroup();
        }
    }

    auto instruction = [](SdfOpCode opCode) {
        SdfInstruction result{};
        result.opCode = static_cast<std::uint8_t>(opCode);
        return result;
    };
    struct LayoutPlacement {
        std::size_t layoutIndex;
        float offsetX;
    };
    auto makeRecipe = [&](std::span<const LayoutPlacement> placements, bool carved,
                          glm::vec3 bodyCenter, glm::vec3 color, std::string label) {
        GlyphSdfRecipe result;
        result.label = std::move(label);
        result.bodyCenter = bodyCenter;
        result.color = color;
        result.carved = carved;
        const float bevel = 0.12f;
        const float halfDepth = carved ? 3.0f : 0.95f;
        const float textDepth = carved ? 0.0f : 2.25f;

        for (std::size_t placementIndex = 0; placementIndex < placements.size(); ++placementIndex) {
            const LayoutPlacement placement = placements[placementIndex];
            const WorldTextLayout& layout = layouts[placement.layoutIndex];
            if (placements.size() > 1) {
                SdfInstruction panelTransform = instruction(SdfOpCode::Transform);
                panelTransform.data[0] = placement.offsetX;
                panelTransform.data[7] = 1.0f;
                panelTransform.data[8] = 1.0f;
                panelTransform.data[9] = 1.0f;
                panelTransform.data[10] = 1.0f;
                panelTransform.data[11] = 1.0f;
                result.instructions.push_back(panelTransform);
            }
            SdfInstruction plaque = instruction(SdfOpCode::BoxRounded);
            plaque.data[0] = kPlaqueHalfWidth;
            plaque.data[1] = kPlaqueHalfHeight;
            plaque.data[2] = kPlaqueHalfDepth;
            plaque.data[3] = 0.9f;
            result.halfExtent = glm::max(result.halfExtent,
                glm::vec3(std::abs(placement.offsetX) + kPlaqueHalfWidth, kPlaqueHalfHeight,
                          kPlaqueHalfDepth));
            result.instructions.push_back(plaque);
            if (placements.size() > 1) {
                result.instructions.push_back(instruction(SdfOpCode::RestorePos));
                if (placementIndex > 0)
                    result.instructions.push_back(instruction(SdfOpCode::Union));
            }

            if (rtlProofPair) {
                for (const GlyphGroup& group : glyphGroups[placement.layoutIndex]) {
                    SdfInstruction transform = instruction(SdfOpCode::Transform);
                    // Merged rows are recentered around their own bounds before upload; restore
                    // each chunk's original layout offset in the outer world-to-row transform.
                    transform.data[0] = placement.offsetX + group.centerX * kOutlineScale;
                    transform.data[1] = group.centerY * kOutlineScale;
                    transform.data[2] = textDepth;
                    transform.data[4] = 0.0f;
                    transform.data[5] = 0.0f;
                    transform.data[6] = 0.0f;
                    transform.data[7] = 1.0f;
                    transform.data[8] = 1.0f / kOutlineScale;
                    transform.data[9] = 1.0f / kOutlineScale;
                    transform.data[10] = kWorldToOutlineUnits;
                    transform.data[11] = kOutlineScale;
                    result.instructions.push_back(transform);

                    SdfInstruction glyphOp = instruction(SdfOpCode::GlyphOutline);
                    glyphOp.data[0] = std::bit_cast<float>(group.row);
                    result.instructions.push_back(glyphOp);

                    SdfInstruction extrusion = instruction(SdfOpCode::Box);
                    extrusion.data[0] = group.width * 0.5f + bevel * kWorldToOutlineUnits;
                    extrusion.data[1] = group.height * 0.5f + bevel * kWorldToOutlineUnits;
                    extrusion.data[2] = halfDepth * kWorldToOutlineUnits;
                    result.instructions.push_back(extrusion);
                    result.instructions.push_back(instruction(SdfOpCode::Intersect));

                    SdfInstruction round = instruction(SdfOpCode::Round);
                    round.data[0] = 0.035f * kWorldToOutlineUnits;
                    result.instructions.push_back(round);
                    result.instructions.push_back(instruction(SdfOpCode::RestorePos));
                    result.instructions.push_back(instruction(carved ? SdfOpCode::Subtract : SdfOpCode::Union));
                }
                continue;
            }

            float minX = std::numeric_limits<float>::max();
            float minY = std::numeric_limits<float>::max();
            float maxX = std::numeric_limits<float>::lowest();
            float maxY = std::numeric_limits<float>::lowest();
            for (const PositionedGlyphOutline& glyph : layout.glyphs) {
                minX = std::min(minX, static_cast<float>(glyph.x) + glyph.instance->BoundsMin.X);
                minY = std::min(minY, static_cast<float>(glyph.y) + glyph.instance->BoundsMin.Y);
                maxX = std::max(maxX, static_cast<float>(glyph.x) + glyph.instance->BoundsMax.X);
                maxY = std::max(maxY, static_cast<float>(glyph.y) + glyph.instance->BoundsMax.Y);
            }
            const float textCenterX = (minX + maxX) * 0.5f;
            const float textCenterY = (minY + maxY) * 0.5f;

            for (std::size_t glyphIndex = 0; glyphIndex < layout.glyphs.size(); ++glyphIndex) {
                const PositionedGlyphOutline& glyph = layout.glyphs[glyphIndex];
                const float glyphCenterX =
                    (glyph.instance->BoundsMin.X + glyph.instance->BoundsMax.X) * 0.5f;
                const float glyphCenterY =
                    (glyph.instance->BoundsMin.Y + glyph.instance->BoundsMax.Y) * 0.5f;
                const float rawX = static_cast<float>(glyph.x) + glyphCenterX - textCenterX;
                const float rawY = static_cast<float>(glyph.y) + glyphCenterY - textCenterY;
                SdfInstruction transform = instruction(SdfOpCode::Transform);
                // The first transform maps the world sample into the immutable row's original
                // FreeType coordinates. A second domain transform below recenters only the
                // following extrusion Box, preserving the old normalized-row composition.
                transform.data[0] = placement.offsetX +
                    ((layout.mirrorX ? -rawX : rawX) - glyphCenterX) * kOutlineScale;
                transform.data[1] = (rawY - glyphCenterY) * kOutlineScale;
                transform.data[2] = textDepth;
                transform.data[4] = 0.0f;
                transform.data[5] = 0.0f;
                transform.data[6] = 0.0f;
                transform.data[7] = 1.0f;
                // Transform maps world coordinates to the immutable FreeType 26.6 row.
                // Its distance scale restores world-space SDF units after that inverse scale.
                transform.data[8] = 1.0f / kOutlineScale;
                transform.data[9] = 1.0f / kOutlineScale;
                transform.data[10] = kWorldToOutlineUnits;
                transform.data[11] = kOutlineScale;
                result.instructions.push_back(transform);

                SdfInstruction glyphOp = instruction(SdfOpCode::GlyphOutline);
                glyphOp.data[0] = std::bit_cast<float>(layoutRows[placement.layoutIndex][glyphIndex]);
                result.instructions.push_back(glyphOp);

                SdfInstruction boxCenter = instruction(SdfOpCode::Transform);
                boxCenter.data[0] = glyphCenterX;
                boxCenter.data[1] = glyphCenterY;
                boxCenter.data[7] = 1.0f;
                boxCenter.data[8] = 1.0f;
                boxCenter.data[9] = 1.0f;
                boxCenter.data[10] = 1.0f;
                boxCenter.data[11] = 1.0f;
                result.instructions.push_back(boxCenter);

                SdfInstruction extrusion = instruction(SdfOpCode::Box);
                extrusion.data[0] = (glyph.instance->BoundsMax.X - glyph.instance->BoundsMin.X) *
                    0.5f + bevel * kWorldToOutlineUnits;
                extrusion.data[1] = (glyph.instance->BoundsMax.Y - glyph.instance->BoundsMin.Y) *
                    0.5f + bevel * kWorldToOutlineUnits;
                extrusion.data[2] = halfDepth * kWorldToOutlineUnits;
                result.instructions.push_back(extrusion);
                result.instructions.push_back(instruction(SdfOpCode::Intersect));

                SdfInstruction round = instruction(SdfOpCode::Round);
                round.data[0] = 0.035f * kWorldToOutlineUnits;
                result.instructions.push_back(round);
                result.instructions.push_back(instruction(SdfOpCode::RestorePos));
                result.instructions.push_back(instruction(SdfOpCode::RestorePos));
                result.instructions.push_back(instruction(carved ? SdfOpCode::Subtract : SdfOpCode::Union));
            }
        }
        return result;
    };

    const glm::vec3 hullColor = Vixen::App::Lookdev::MaterialColor(
        Vixen::App::Lookdev::Material::Hull);
    std::vector<std::pair<uint32_t, GlyphSdfRecipe>> recipes;
    if (rtlProofPair) {
        constexpr float sideBySideOffset = 14.5f;
        constexpr std::array<LayoutPlacement, 1> ltrLayout{{{0, 0.0f}}};
        constexpr std::array<LayoutPlacement, 1> rtlLayout{{{1, 0.0f}}};
        recipes.emplace_back(kGlyphSdfRecipeId,
            makeRecipe(ltrLayout, true,
                       {-sideBySideOffset * kAnalyticInstanceScale, 0.0f, kSceneCenterZ},
                       hullColor, "rtl-proof-pair-ltr"));
        recipes.emplace_back(kGlyphSdfRtlPairRecipeId,
            makeRecipe(rtlLayout, true,
                       {sideBySideOffset * kAnalyticInstanceScale, 0.0f, kSceneCenterZ},
                       hullColor, "rtl-proof-pair-rtl"));
    } else {
        const std::array<LayoutPlacement, 1> selectedLayout{{
            {selected->layoutIndex, 0.0f}}};
        recipes.emplace_back(kGlyphSdfRecipeId,
            makeRecipe(selectedLayout, selected->carved,
                       {0.0f, 0.0f, 5.0f}, hullColor, selected->name));
    }

    FT_Done_Face(face);
    FT_Done_FreeType(library);

    for (const auto& [recipeId, recipe] : recipes) {
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        entry.bytecode = recipe.instructions;
        entry.glyphInstances = recipeGlyphRows;
        entry.glyphBakedRows = recipeBakedRows;
        entry.boundCenter = glm::vec3(0.0f);
        entry.boundRadius = 18.0f;
        entry.stepRelaxation = 0.9f;
        scene.proceduralRecipes.emplace_back(recipeId, std::move(entry));
    }

    auto makeAnalyticInstance = [&](const glm::vec3& center, uint32_t recipeId,
                                    const glm::vec3& color) {
        Vixen::SVO::BodyInstanceGpu instance{};
        const glm::mat4 model = glm::translate(glm::mat4(1.0f), center) *
            glm::scale(glm::mat4(1.0f), glm::vec3(kAnalyticInstanceScale));
        Vixen::SVO::SetInstanceTransform(instance, model);
        instance.material.color[0] = color.r;
        instance.material.color[1] = color.g;
        instance.material.color[2] = color.b;
        instance.material.providerKind = 1U;
        instance.material.recipeId = recipeId;
        return instance;
    };

    for (const auto& [recipeId, recipe] : recipes) {
        const glm::vec3 center = compareAnalyticAndVoxel
            ? glm::vec3(-kCompareCenterX, 0.0f, kSceneCenterZ) : recipe.bodyCenter;
        scene.instances.push_back(makeAnalyticInstance(center, recipeId, recipe.color));
        IncludeInFrame(scene, center, recipe.halfExtent * kAnalyticInstanceScale);
    }
    if (!compareAnalyticAndVoxel) return true;

    const GlyphSdfRecipe& recipe = recipes.front().second;
    // The CPU evaluates the baked rows the GPU walks (R619.1).
    std::vector<std::uint32_t> glyphBakeStream;
    if (!Vixen::SVO::Recipe::BuildGlyphBakeStream(recipeBakedRows, {}, glyphBakeStream, &error)) return false;

    int bakeResolution = 256;
    if (const char* requestedResolution = std::getenv("VIXEN_GLYPHSDF_BAKE_RESOLUTION")) {
        char* parseEnd = nullptr;
        const long parsedResolution = std::strtol(requestedResolution, &parseEnd, 10);
        if (parseEnd == requestedResolution || *parseEnd != '\0' ||
            (parsedResolution != 128 && parsedResolution != 256)) {
            error = "VIXEN_GLYPHSDF_BAKE_RESOLUTION must be 128 or 256";
            return false;
        }
        bakeResolution = static_cast<int>(parsedResolution);
    }
    // Keep the same 64-unit world-space grid at both resolutions, but bake only
    // a centered, brick-aligned region around the sign. The additional eight
    // voxel half-margin preserves the baker's one-brick allocation halo.
    const float recipeUnitsPerVoxel = 64.0f / static_cast<float>(bakeResolution);
    constexpr float bandRecipeUnits = 2.5f;
    const float bakeBandDistance = bandRecipeUnits;
    const int bakeRegionSide = CenteredBakeRegionSide(
        bakeResolution, 18.0f, bakeBandDistance, recipeUnitsPerVoxel);
    const float bakeCenterCoordinate = static_cast<float>(bakeRegionSide) * 0.5f;
    const glm::vec3 bakeCenter{bakeCenterCoordinate};
    std::ofstream comparison(evidenceDir / "glyphsdf-voxel-vs-analytic.txt", std::ios::out | std::ios::trunc);
    if (!comparison) {
        error = "could not write the GlyphOutline bake comparison evidence";
        return false;
    }
    comparison << "variant bake_resolution recipe_units_per_voxel band_recipe_units sample_width sample_height "
                  "nearest_changed_samples trilinear_changed_samples nearest_max_delta "
                  "trilinear_max_delta trilinear_max_delta_with_band_clamp unallocated_samples\n";
    constexpr int imageWidth = 256;
    constexpr int imageHeight = 160;
    auto evaluate = [&](const glm::vec3& gridPoint) {
        return Vixen::SVO::Recipe::evalRecipe(
            recipe.instructions.data(), static_cast<std::uint32_t>(recipe.instructions.size()),
            (gridPoint - bakeCenter) * recipeUnitsPerVoxel, {}, nullptr, nullptr, glyphRows,
            {}, nullptr, 0u, nullptr, 0u, glyphBakeStream);
    };
    const auto neutralVoxelColor = [](const glm::vec3&) { return glm::vec3(1.0f); };
    auto baked = Vixen::SVO::BakeSdfWorld(evaluate, bakeCenter, bakeResolution, bakeBandDistance, 3,
                                           Vixen::SVO::NoEmission, neutralVoxelColor,
                                           glm::ivec3(bakeRegionSide));
    float nearestMaxDelta = 0.0f;
    float trilinearMaxDelta = 0.0f;
    float trilinearMaxDeltaWithBandClamp = 0.0f;
    std::uint32_t nearestChangedSamples = 0;
    std::uint32_t trilinearChangedSamples = 0;
    std::uint32_t unallocatedSamples = 0;
    const float sampleZ = recipe.carved ? 0.0f : 2.35f;
    for (int y = 0; y < imageHeight; ++y) {
        for (int x = 0; x < imageWidth; ++x) {
            const glm::vec3 localPoint(
                -15.0f + (static_cast<float>(x) + 0.5f) * 30.0f / imageWidth,
                -10.0f + (static_cast<float>(y) + 0.5f) * 20.0f / imageHeight,
                sampleZ);
            const float analytic = Vixen::SVO::Recipe::evalRecipe(
                recipe.instructions.data(), static_cast<std::uint32_t>(recipe.instructions.size()),
                localPoint, {}, nullptr, nullptr, glyphRows, {}, nullptr, 0u, nullptr, 0u, glyphBakeStream);
            const glm::vec3 gridPoint = bakeCenter + localPoint / recipeUnitsPerVoxel;
            const auto nearest = baked.sampleStored(gridPoint);
            const auto trilinear = baked.sampleStoredTrilinear(gridPoint);
            const float voxel = trilinear.value_or(std::max(bandRecipeUnits + 1.0f,
                                                            analytic));
            if (nearest) {
                nearestMaxDelta = std::max(nearestMaxDelta, std::abs(analytic - *nearest));
                if ((analytic < 0.0f) != (*nearest < 0.0f)) ++nearestChangedSamples;
            } else {
                ++unallocatedSamples;
            }
            if (trilinear)
                trilinearMaxDelta = std::max(trilinearMaxDelta, std::abs(analytic - *trilinear));
            trilinearMaxDeltaWithBandClamp = std::max(
                trilinearMaxDeltaWithBandClamp, std::abs(analytic - voxel));
            if ((analytic < 0.0f) != (voxel < 0.0f)) ++trilinearChangedSamples;
        }
    }
    comparison << recipe.label << ' ' << bakeResolution << ' ' << recipeUnitsPerVoxel << ' '
               << bandRecipeUnits << ' '
               << imageWidth << ' ' << imageHeight
               << ' ' << nearestChangedSamples << ' ' << trilinearChangedSamples << ' '
               << nearestMaxDelta << ' ' << trilinearMaxDelta << ' '
               << trilinearMaxDeltaWithBandClamp
               << ' ' << unallocatedSamples << '\n';

    auto bakedBody = Vixen::SVO::BuildSdfBodyOctree(baked, 3);
    const std::vector<const Vixen::SVO::SdfBodyOctree*> bodyPointers{&bakedBody};
    scene.pool = Vixen::SVO::ConcatenateSdf(bodyPointers);
    Vixen::SVO::BodyInstanceGpu storedInstance{};
    const glm::vec3 storedCenter{kCompareCenterX, 0.0f, kSceneCenterZ};
    Vixen::SVO::SetInstanceTransform(storedInstance, StoredInstanceModel(
        kAnalyticInstanceScale, bakeResolution, recipeUnitsPerVoxel, bakeCenterCoordinate,
        storedCenter));
    IncludeInFrame(scene, storedCenter, recipe.halfExtent * kAnalyticInstanceScale);
    storedInstance.material.color[0] = recipe.color.r;
    storedInstance.material.color[1] = recipe.color.g;
    storedInstance.material.color[2] = recipe.color.b;
    storedInstance.material.octreeIndex = 0U;
    storedInstance.material.providerKind = 0U;
    scene.instances.push_back(storedInstance);
    return true;
}

bool BuildSdfFilterNonTextScene(GlyphSdfSceneBundle& scene, std::string& error) {
    using Vixen::SVO::Recipe::SdfInstruction;
    using Vixen::SVO::Recipe::SdfOpCode;

    int bakeResolution = 128;
    if (const char* requestedResolution = std::getenv("VIXEN_SDF_FILTER_NON_TEXT_RESOLUTION")) {
        char* parseEnd = nullptr;
        const long parsedResolution = std::strtol(requestedResolution, &parseEnd, 10);
        if (parseEnd == requestedResolution || *parseEnd != '\0' ||
            (parsedResolution != 128 && parsedResolution != 256)) {
            error = "VIXEN_SDF_FILTER_NON_TEXT_RESOLUTION must be 128 or 256";
            return false;
        }
        bakeResolution = static_cast<int>(parsedResolution);
    }
    const float recipeUnitsPerVoxel = 64.0f / static_cast<float>(bakeResolution);
    constexpr float bandRecipeUnits = 2.5f;
    float bakeBandDistance = bandRecipeUnits;
    if (std::getenv("VIXEN_SDF_FILTER_NON_TEXT_EXTRA_APRON")) {
        // Allocate one additional 8-voxel exterior brick while keeping every
        // stored distance value unchanged in the original active region.
        bakeBandDistance += 8.0f * recipeUnitsPerVoxel;
    }
    constexpr float sphereRadius = 16.0f;
    const int bakeRegionSide = CenteredBakeRegionSide(
        bakeResolution, sphereRadius, bakeBandDistance, recipeUnitsPerVoxel);
    const float bakeCenterCoordinate = static_cast<float>(bakeRegionSide) * 0.5f;
    const glm::vec3 bakeCenter(bakeCenterCoordinate);

    SdfInstruction sphere{};
    sphere.opCode = static_cast<std::uint8_t>(SdfOpCode::Sphere);
    sphere.data[3] = sphereRadius;
    const std::vector<SdfInstruction> instructions{sphere};

    Vixen::SVO::RecipeRegistry::RecipeEntry recipe{};
    recipe.bytecode = instructions;
    recipe.boundCenter = glm::vec3(0.0f);
    recipe.boundRadius = sphereRadius;
    recipe.stepRelaxation = 0.9f;
    scene.proceduralRecipes.emplace_back(kSdfFilterNonTextRecipeId, std::move(recipe));

    auto evaluate = [&](const glm::vec3& gridPoint) {
        return Vixen::SVO::Recipe::evalRecipe(
            instructions.data(), static_cast<std::uint32_t>(instructions.size()),
            (gridPoint - bakeCenter) * recipeUnitsPerVoxel);
    };
    const auto flatVoxelColor = [](const glm::vec3&) { return glm::vec3(1.0f); };
    auto baked = Vixen::SVO::BakeSdfWorld(evaluate, bakeCenter, bakeResolution, bakeBandDistance, 3,
                                           Vixen::SVO::NoEmission, flatVoxelColor,
                                           glm::ivec3(bakeRegionSide));
    auto bakedBody = Vixen::SVO::BuildSdfBodyOctree(baked, 3);
    const std::vector<const Vixen::SVO::SdfBodyOctree*> bodyPointers{&bakedBody};
    scene.pool = Vixen::SVO::ConcatenateSdf(bodyPointers);

    const glm::vec3 hullColor = Vixen::App::Lookdev::MaterialColor(
        Vixen::App::Lookdev::Material::Hull);
    auto makeInstance = [&](const glm::vec3& center) {
        Vixen::SVO::BodyInstanceGpu instance{};
        const glm::mat4 model = glm::translate(glm::mat4(1.0f), center) *
            glm::scale(glm::mat4(1.0f), glm::vec3(kAnalyticInstanceScale));
        Vixen::SVO::SetInstanceTransform(instance, model);
        instance.material.color[0] = hullColor.r;
        instance.material.color[1] = hullColor.g;
        instance.material.color[2] = hullColor.b;
        return instance;
    };

    auto analytic = makeInstance(glm::vec3(-kCompareCenterX, 0.0f, kSceneCenterZ));
    analytic.material.providerKind = 1U;
    analytic.material.recipeId = kSdfFilterNonTextRecipeId;
    scene.instances.push_back(analytic);
    IncludeInFrame(scene, glm::vec3(-kCompareCenterX, 0.0f, kSceneCenterZ),
                   glm::vec3(sphereRadius * kAnalyticInstanceScale));

    Vixen::SVO::BodyInstanceGpu stored{};
    const glm::vec3 storedCenter{kCompareCenterX, 0.0f, kSceneCenterZ};
    Vixen::SVO::SetInstanceTransform(stored, StoredInstanceModel(
        kAnalyticInstanceScale, bakeResolution, recipeUnitsPerVoxel, bakeCenterCoordinate,
        storedCenter));
    IncludeInFrame(scene, storedCenter, glm::vec3(sphereRadius * kAnalyticInstanceScale));
    stored.material.color[0] = hullColor.r;
    stored.material.color[1] = hullColor.g;
    stored.material.color[2] = hullColor.b;
    stored.material.octreeIndex = 0U;
    stored.material.providerKind = 0U;
    scene.instances.push_back(stored);

    if (scene.pool.channelPool.empty()) {
        error = "the non-text distance-filter recipe produced an empty stored-SDF pool";
        return false;
    }
    return true;
}

// Pixel goldens are recorded and compared on native Vulkan only (owner ruling 11-08). Every capture
// directory gets a capture-device.json naming the device class (GpuDeviceClass); a directory that is
// a golden (it already holds golden-device.json, or VIXEN_PIXEL_GOLDEN_RECORD is set) is refused on a
// translated device, and a recording run stamps golden-device.json beside the images.
bool RecordCaptureDevice(const Vixen::Vulkan::Resources::VulkanDevice& device,
                         const std::filesystem::path& outputDir, std::string& error) {
    namespace fs = std::filesystem;
    const std::string deviceClass = Vixen::RenderGraph::GpuDeviceClassName(device);
    const bool goldenTarget = fs::exists(outputDir / "golden-device.json") ||
        std::getenv("VIXEN_PIXEL_GOLDEN_RECORD") != nullptr;
    if (goldenTarget && deviceClass == "translated") {
        error = "refusing to record or overwrite a pixel golden on a translated device (Dozen/Venus/"
                "llvmpipe/SwiftShader); goldens are native Vulkan only: " + outputDir.string();
        return false;
    }
    std::string deviceName, driverName, driverInfo;
    if (const auto capability = device.GetCapabilityGraph().GetCapability("BuildFact:ObservedDeviceDriverIdentity")) {
        if (const auto* fact = dynamic_cast<const Vixen::BuildFactCapability*>(capability.get())) {
            if (const auto* identity = std::get_if<Vixen::DeviceDriverIdentityBuildFact>(&fact->GetValue())) {
                deviceName = identity->deviceName;
                driverName = identity->driverName;
                driverInfo = identity->driverInfo;
            }
        }
    }
    const auto quote = [](const std::string& text) {
        std::string quoted = "\"";
        for (const char c : text) {
            if (c == '"' || c == '\\') quoted += '\\';
            quoted += c;
        }
        return quoted + '"';
    };
    std::ostringstream record;
    record << "{\"schema\":\"vixen-capture-device/v1\",\"device_class\":" << quote(deviceClass)
           << ",\"device\":" << quote(deviceName) << ",\"driver\":" << quote(driverName)
           << ",\"driver_info\":" << quote(driverInfo) << "}\n";
    for (const char* name : {"capture-device.json", "golden-device.json"}) {
        if (name[0] == 'g' && !goldenTarget) continue;
        std::ofstream file(outputDir / name, std::ios::out | std::ios::trunc);
        file << record.str();
        if (!file) {
            error = std::string("could not write ") + name + " in " + outputDir.string();
            return false;
        }
    }
    return true;
}

class LookdevCaptureApplication : public VulkanGraphApplication {
public:
    // Model a resize after graph construction, before the extent-dependent
    // resources compile. Never submit a frame against an undersized cache.
    VkExtent2D grownExtent{};
    LookdevCaptureApplication(std::filesystem::path outputDir,
                              std::vector<CaptureScenario> scenarios,
                              uint32_t framesPerScenario)
        : outputDir_(std::move(outputDir)), scenarios_(std::move(scenarios)),
          framesPerScenario_(framesPerScenario) {
        SetPresentationTarget(PresentationTarget::Offscreen);
        auto config = gRenderPathConfig;
        // The application constructor applied VIXEN_ANTI_ALIASING; keep that request.
        config.antiAliasing = GetRenderPathConfig().antiAliasing;
        // R860 RL0: native captures are the exact preset (R892.4) unless --shell-tolerance-px= or
        // VIXEN_SHELL_TOLERANCE_PX asks for a tolerance.
        if (config.shellTolerancePx == 0.0f && std::getenv("VIXEN_SHELL_TOLERANCE_PX") != nullptr)
            config.shellTolerancePx = GetRenderPathConfig().shellTolerancePx;
        config.samplingPath = config.renderScale == 1.0f && config.upscaler == UpscalerKind::None &&
                !PresentationSamplingRequested()
            ? Vixen::RenderGraph::ReconstructionSamplingPath::CanonicalCapture
            : Vixen::RenderGraph::ReconstructionSamplingPath::InteractiveVisual;
        if (std::getenv("VIXEN_LOOKDEV_JITTER_PROBE")) {
            config.samplingPath = Vixen::RenderGraph::ReconstructionSamplingPath::InteractiveVisual;
            config.temporalJitter = true;
        }
        SetRenderPathConfig(config);
    }

#if UNDERSET_NATIVE_BENCHMARK
    void SetProcessStart(CaptureClock::time_point start) { processStart_ = start; }
#endif

    void BuildRenderGraph() override {
#if UNDERSET_NATIVE_BENCHMARK
        const auto buildStart = CaptureClock::now();
        buildGraphBeginMs_ = MsBetween(processStart_, buildStart);
#endif
        BuildRenderGraphTimed();
#if UNDERSET_NATIVE_BENCHMARK
        buildGraphEndMs_ = MsBetween(processStart_, CaptureClock::now());
#endif
    }

    void PrintTimingSummary() const {
#if UNDERSET_NATIVE_BENCHMARK
        const double total = frameWallMs_.empty() ? 0.0
            : std::accumulate(frameWallMs_.begin(), frameWallMs_.end(), 0.0);
        std::printf("[CAPTURE_TIMING] startup_to_build_graph_ms=%.1f build_graph_ms=%.1f "
                    "build_graph_end_to_first_frame_ms=%.1f first_frame_ms=%.1f startup_total_ms=%.1f\n",
            buildGraphBeginMs_, buildGraphEndMs_ - buildGraphBeginMs_,
            firstFrameBeginMs_ - buildGraphEndMs_,
            frameWallMs_.empty() ? 0.0 : frameWallMs_.front(), firstFrameBeginMs_);
        std::printf("[CAPTURE_TIMING] frames=%zu frame_total_ms=%.1f frame_p50_ms=%.2f frame_p95_ms=%.2f "
                    "frame_max_ms=%.2f png_capture_total_ms=%.1f\n",
            frameWallMs_.size(), total, Percentile(frameWallMs_, 0.50), Percentile(frameWallMs_, 0.95),
            Percentile(frameWallMs_, 1.0), captureWallMs_);
        std::fflush(stdout);
#endif
    }

    void BuildRenderGraphTimed() {
        const char* packRoot = std::getenv("VIXEN_LOOKDEV_PACK_ROOT");
        const Vixen::SVO::RuntimeMaterialTable materialTable = packRoot != nullptr
            ? Vixen::SVO::RuntimeMaterialTable::LoadFromPackRoot(packRoot)
            : Vixen::SVO::RuntimeMaterialTable::Neutral(
                "material table unavailable: VIXEN_LOOKDEV_PACK_ROOT is unset");
        if (!materialTable.Loaded()) {
            std::fprintf(stderr, "[LOOKDEV_MATERIALS] %s\n", materialTable.Diagnostic().c_str());
        }
        const auto recipes = Vixen::App::Lookdev::BuildMaterialRecipes(
            scenarios_.front().lighting, &materialTable);
        Vixen::SVO::RecipeBakeResult storedHullBake;
        const bool useStoredHull = materialTable.Loaded();
        bool haveStoredHull = false;
        for (const auto& recipe : recipes) {
            if (useStoredHull && recipe.material == Vixen::App::Lookdev::Material::Hull) {
                storedHullBake = Vixen::App::Lookdev::BakeStoredHull(recipe);
                if (!storedHullBake.ok) {
                    captureError_ = "could not bake look-dev hull: " + storedHullBake.err;
                    return;
                }
                haveStoredHull = true;
                continue;
            }
            const auto result = RegisterProceduralRecipe(recipe.recipeId, recipe.entry);
            if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
                captureError_ = "could not register look-dev material recipe " +
                    std::to_string(recipe.recipeId) + " (status " +
                    std::to_string(static_cast<int>(result)) + ")";
                return;
            }
        }

        const bool recipePreview = RecipePreviewRequested();
        RecipePreviewSceneBundle recipeScene;
        if (recipePreview) {
            if (!LoadNamedRecipePreview(recipeScene, captureError_, &materialTable)) return;
            for (auto dependency = recipeScene.dependencies.rbegin();
                 dependency != recipeScene.dependencies.rend(); ++dependency) {
                const auto result = RegisterProceduralRecipe(dependency->first, dependency->second);
                if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
                    captureError_ = "R796 recipe preview failed for '" + recipeScene.sourcePath +
                        "': dependency recipe " + std::to_string(dependency->first) +
                        " was rejected (code " + std::to_string(static_cast<int>(result)) +
                        "); fix: correct the dependency before the subject is captured";
                    return;
                }
            }
            const auto result = RegisterProceduralRecipe(recipeScene.numericRecipeId, recipeScene.entry);
            if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
                captureError_ = "R796 recipe preview failed for '" + recipeScene.sourcePath +
                    "': RegisterProceduralRecipe rejected the program (code " +
                    std::to_string(static_cast<int>(result)) +
                    "); fix: correct the recipe opcode stack shape or its nested recipe dependencies";
                return;
            }
        }

        const bool glyphSdfScene = std::getenv("VIXEN_GLYPHSDF_SCENE") != nullptr;
        const bool glyphSdfCompare = std::getenv("VIXEN_GLYPHSDF_COMPARE") != nullptr;
        const bool sdfFilterNonText = std::getenv("VIXEN_SDF_FILTER_NON_TEXT") != nullptr;
        GlyphSdfSceneBundle glyphScene;
        if (glyphSdfScene || sdfFilterNonText) {
            const bool sceneBuilt = glyphSdfScene
                ? BuildGlyphSdfScene(glyphScene, outputDir_, glyphSdfCompare, captureError_)
                : BuildSdfFilterNonTextScene(glyphScene, captureError_);
            if (!sceneBuilt) return;
            for (auto& [recipeId, recipe] : glyphScene.proceduralRecipes) {
                const auto result = RegisterProceduralRecipe(recipeId, std::move(recipe));
                if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
                    captureError_ = "could not register GlyphOutline sign recipe " +
                        std::to_string(recipeId) + " (status " +
                        std::to_string(static_cast<int>(result)) + ")";
                    return;
                }
            }
        }
        const bool lodSwitch = scenarios_.front().lodSwitch;
        if (lodSwitch && !RegisterLodFixture()) return;
        const bool exposureRoom = scenarios_.front().posed && !lodSwitch;
        if (exposureRoom) {
            Vixen::SVO::RecipeRegistry::RecipeEntry room{};
            room.bytecode = ExposureRoomInstructions();
            room.boundCenter = kRoomCenter;
            room.boundRadius = glm::length(kRoomOuterHalf) + 0.1f;
            room.stepRelaxation = 0.9f;
            Vixen::SVO::RecipeRegistry::RecipeEntry pad{};
            pad.bytecode = {RoomBox(kRoomPadCenter, kRoomPadHalf)};
            pad.boundCenter = kRoomPadCenter;
            pad.boundRadius = glm::length(kRoomPadHalf) + 0.1f;
            pad.stepRelaxation = 0.9f;
            for (auto& [recipeId, recipe] : {std::pair{kExposureRoomRecipeId, room}, std::pair{kExposureRoomPadRecipeId, pad}}) {
                if (RegisterProceduralRecipe(recipeId, recipe) != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
                    captureError_ = "could not register exposure-room recipe " + std::to_string(recipeId);
                    return;
                }
            }
        }

        VulkanGraphApplication::BuildRenderGraph();
        if (grownExtent.width) {
            auto* target = GetRenderGraph()->GetInstanceByName("main_offscreen_target");
            target->SetParameter(Vixen::RenderGraph::RenderTargetNodeConfig::PARAM_WIDTH, grownExtent.width);
            target->SetParameter(Vixen::RenderGraph::RenderTargetNodeConfig::PARAM_HEIGHT, grownExtent.height);
        }
        // R889 removes diagnostic getenv reads from Release product objects. Preserve the test's
        // HUD-free capture contract through an explicit test-only node seam instead.
        if (std::getenv("VIXEN_HUD_SUPPRESS") != nullptr) {
            if (auto* ui = GetUiRenderNode()) ui->SetHudSuppressedForCapture(true);
        }
        auto* graph = GetRenderGraph();
        camera_ = graph ? dynamic_cast<Vixen::RenderGraph::CameraNode*>(
            graph->GetInstanceByName("raymarch_camera")) : nullptr;
        lighting_ = graph ? dynamic_cast<Vixen::RenderGraph::LightingConfigNode*>(
            graph->GetInstanceByName("lighting_config")) : nullptr;
        if (!camera_ || !lighting_) {
            captureError_ = "production graph is missing raymarch_camera or lighting_config";
            return;
        }
        SetMaterialTable(materialTable.BuildGpuBuffer());
        if (haveStoredHull) {
            SetRecipePool(std::move(storedHullBake.pool));
            const auto hullRecipe = std::find_if(recipes.begin(), recipes.end(), [](const auto& recipe) {
                return recipe.material == Vixen::App::Lookdev::Material::Hull;
            });
            if (hullRecipe != recipes.end()) {
                const auto coverage = Vixen::App::Lookdev::MeasureHullMaterialCoverage(
                    storedHullBake.owned.front().recipeOutputSet,
                    Vixen::App::Lookdev::MaterialReference(
                        &materialTable, Vixen::App::Lookdev::Material::Hull),
                    Vixen::App::Lookdev::MaterialReference(
                        &materialTable, Vixen::App::Lookdev::Material::HullAccent));
                std::fprintf(stderr, "[LOOKDEV_MATERIAL_COVERAGE] major=%.6f minor=%.6f major_voxels=%u minor_voxels=%u\n",
                    coverage.majorFraction, coverage.minorFraction,
                    coverage.majorVoxels, coverage.minorVoxels);
            }
        }

        // The ordinary look-dev capture below is procedural-only, so it cannot
        // prove the composed DDA fallback. When the existing stored-SDF scene is
        // requested, keep its six FORMAT_STORED_SDF instances and frame the
        // central displaced-sphere recipe (world center 64,64,64) for the capture.
        const bool storedSdfScene = std::getenv("VIXEN_BRICKMAP_SCENE") != nullptr;
        // The regular capture camera remains byte-compatible with vx11; document previews use the
        // editor's review pose so the VDC1 preview can be compared directly to the viewport.
        const float cameraFovDegrees = recipePreview
            ? Vixen::App::Lookdev::kReviewVerticalFovDegrees
            : kCaptureFovDegrees;
        const float cameraPitchRadians = recipePreview
            ? Vixen::App::Lookdev::kReviewPitchRadians
            : kCapturePitchRadians;
        camera_->SetParameter(Vixen::RenderGraph::CameraNodeConfig::PARAM_FOV, cameraFovDegrees);
        if (lodSwitch) {
            if (!PoseLodSwitchScenarios()) return;
        } else if (exposureRoom) {
            // Posed per frame in Render(); no orbit parameter is set, so the camera stays fixed.
        } else if (storedSdfScene) {
            // The brickmap scene is authored at world-space centers near (64,64,64).
            // Use an explicit fixed pose so this capture does not depend on the main
            // graph's preset camera or its orbit-mode setup.
            camera_->SetPositionForTest(glm::vec3(64.0f, 64.0f, 88.0f));
            camera_->SetLookTargetNoOrbitForTest(glm::vec3(64.0f, 64.0f, 64.0f));
        } else {
            const bool framedScene = glyphSdfScene || sdfFilterNonText || recipePreview;
            // Recipe-space bounds to world: the editor's own bounds framing, with one recipe unit
            // spanning `scale` world units (worldGridSize == bakeResolution makes the grid factor 1).
            Vixen::Editor::EditorCameraFrame recipeFrame{};
            if (recipePreview)
                recipeFrame = Vixen::Editor::FitEditorCameraToBounds(
                    recipeScene.entry.boundCenter, recipeScene.boundRadius, glm::vec3(0.0f),
                    static_cast<int>(recipeScene.entry.bakeResolution),
                    static_cast<float>(recipeScene.entry.bakeResolution), recipeScene.scale,
                    cameraFovDegrees);
            const glm::vec3 orbitCenter = framedScene
                ? (recipePreview
                    ? recipeScene.frameCenter + recipeFrame.center
                    : (glyphScene.frameMin + glyphScene.frameMax) * 0.5f)
                : glm::vec3(5.0f);
            const float orbitCenterX = orbitCenter.x;
            const float orbitCenterY = orbitCenter.y;
            const float orbitCenterZ = orbitCenter.z;
            // VIXEN_LOOKDEV_CAPTURE_DISTANCE_SCALE=k moves the camera k times farther along the same
            // line of sight (far-view witnesses of LOD shells, R892.23); CameraNode clamps the result.
            float distanceScale = 1.0f;
            if (const char* scaleText = std::getenv("VIXEN_LOOKDEV_CAPTURE_DISTANCE_SCALE")) {
                const float parsed = std::strtof(scaleText, nullptr);
                if (std::isfinite(parsed) && parsed > 0.0f) distanceScale = parsed;
            }
            const float orbitDistance = distanceScale * (framedScene
                ? (recipePreview
                    ? recipeFrame.distance
                    : FitOrbitDistance(glyphScene, GetWindowAspect()))
                : 14.0f);
            camera_->SetParameter(Vixen::RenderGraph::CameraNodeConfig::PARAM_ORBIT_CENTER_X, orbitCenterX);
            camera_->SetParameter(Vixen::RenderGraph::CameraNodeConfig::PARAM_ORBIT_CENTER_Y, orbitCenterY);
            camera_->SetParameter(Vixen::RenderGraph::CameraNodeConfig::PARAM_ORBIT_CENTER_Z, orbitCenterZ);
            camera_->SetParameter(Vixen::RenderGraph::CameraNodeConfig::PARAM_ORBIT_DISTANCE, orbitDistance);
            camera_->SetParameter(Vixen::RenderGraph::CameraNodeConfig::PARAM_YAW, scenarios_.front().yawRadians);
            camera_->SetParameter(Vixen::RenderGraph::CameraNodeConfig::PARAM_PITCH, cameraPitchRadians);
            if (const char* shiftText = std::getenv("VIXEN_LOOKDEV_CAPTURE_LOOK_SHIFT")) {
                char* end = nullptr;
                const float shiftX = std::strtof(shiftText, &end);
                const float shiftY = (end && *end == ',') ? std::strtof(end + 1, &end) : 0.0f;
                const float shiftZ = (end && *end == ',') ? std::strtof(end + 1, nullptr) : 0.0f;
                camera_->SetParameter(Vixen::RenderGraph::CameraNodeConfig::PARAM_LOOK_TARGET_X, orbitCenterX + shiftX);
                camera_->SetParameter(Vixen::RenderGraph::CameraNodeConfig::PARAM_LOOK_TARGET_Y, orbitCenterY + shiftY);
                camera_->SetParameter(Vixen::RenderGraph::CameraNodeConfig::PARAM_LOOK_TARGET_Z, orbitCenterZ + shiftZ);
            }
        }

        Vixen::App::SetSceneLightsLayer(*lighting_, LightSetFor(scenarios_.front().lighting));
        sceneLook_ = Vixen::App::Lookdev::SceneLookDeclaration();
        sceneLook_.exposure.compensationEV = scenarios_.front().lighting.exposureCompensationEV;
        sceneLook_.saturation = scenarios_.front().saturation;
        if (exposureRoom) {
            sceneLook_.environment.color[0] = kRoomSkyColor.r;
            sceneLook_.environment.color[1] = kRoomSkyColor.g;
            sceneLook_.environment.color[2] = kRoomSkyColor.b;
        }
        Vixen::App::ApplySceneLook(
            *lighting_,
            graph ? dynamic_cast<Vixen::RenderGraph::SkySphereNode*>(graph->GetInstanceByName("sky_sphere")) : nullptr,
            sceneLook_);
        if (lodSwitch) {
            std::vector<Vixen::SVO::BodyInstanceGpu> instances;
            for (const auto& [recipeId, color] : {std::pair{kLodFixtureRecipeId, glm::vec3(0.62f, 0.22f, 0.08f)},
                                                  std::pair{kLodFixturePadRecipeId, glm::vec3(0.45f, 0.45f, 0.42f)}}) {
                Vixen::SVO::BodyInstanceGpu instance{};
                Vixen::SVO::SetInstanceTransform(instance, glm::mat4(1.0f));
                instance.material.color[0] = color.r;
                instance.material.color[1] = color.g;
                instance.material.color[2] = color.b;
                instance.material.providerKind = 1u;
                instance.material.recipeId = recipeId;
                instances.push_back(instance);
            }
            SetBodyInstances(std::move(instances));
        } else if (recipePreview) {
            Vixen::SVO::BodyInstanceGpu instance{};
            const glm::mat4 model = glm::translate(glm::mat4(1.0f), recipeScene.frameCenter) *
                glm::scale(glm::mat4(1.0f), glm::vec3(recipeScene.scale));
            Vixen::SVO::SetInstanceTransform(instance, model);
            // Authored MaterialRef rows supply the recipe's albedo. Keep the instance multiplier
            // neutral, as the editor preview does, so a legacy presentation tint cannot repaint
            // every resolved material row.
            instance.material.color[0] = 1.0f;
            instance.material.color[1] = 1.0f;
            instance.material.color[2] = 1.0f;
            instance.material.providerKind = 1u;
            instance.material.recipeId = recipeScene.numericRecipeId;
            instance.values = {0u, static_cast<uint32_t>(recipeScene.entry.parameterValues.size())};
            SetBodyInstances({instance}, recipeScene.entry.parameterValues);
        } else if (glyphSdfScene || sdfFilterNonText) {
            if (glyphSdfCompare || sdfFilterNonText)
                SetRecipePool(std::move(glyphScene.pool));
            SetBodyInstances(std::move(glyphScene.instances));
        } else if (!storedSdfScene) {
            auto instances = Vixen::App::Lookdev::BodyInstances(
                recipes, scenarios_.front().lighting, &materialTable, haveStoredHull);
            if (const char* tier = std::getenv("VIXEN_LOOKDEV_LOAD_TIER")) {
                const int level = std::stoi(tier);
                if (level < 0 || size_t(level) >= Vixen::App::Lookdev::kTierSide.size())
                    throw std::runtime_error("Invalid lookdev load tier");
                instances = Vixen::App::Lookdev::BuildTier(instances, level, 0, 0.0f);
            }
            if (exposureRoom) {
                using Vixen::App::Lookdev::Material;
                for (const auto& [recipeId, material] : {std::pair{kExposureRoomRecipeId, Material::Hull},
                                                         std::pair{kExposureRoomPadRecipeId, Material::Rock}}) {
                    Vixen::SVO::BodyInstanceGpu instance{};
                    Vixen::SVO::SetInstanceTransform(instance, glm::mat4(1.0f));
                    const glm::vec3 color = Vixen::App::Lookdev::MaterialColor(material, &materialTable);
                    instance.material.color[0] = color.r;
                    instance.material.color[1] = color.g;
                    instance.material.color[2] = color.b;
                    instance.material.providerKind = 1u;
                    instance.material.recipeId = recipeId;
                    instances.push_back(instance);
                }
            }
            SetBodyInstances(std::move(instances));
        }
        if (lodSwitch || std::getenv("VIXEN_LOOKDEV_READBACK") || std::getenv("VIXEN_LOOKDEV_REPLAY_PIXELS")) {
            auto* records = dynamic_cast<Vixen::RenderGraph::StorageBufferNode*>(
                graph->GetInstanceByName("hit_record_buffer"));
            if (!records) throw std::runtime_error("missing shadow snapshot source");
            records->SetParameter(Vixen::RenderGraph::StorageBufferNodeConfig::PARAM_EXTRA_USAGE_FLAGS,
                                  static_cast<uint32_t>(VK_BUFFER_USAGE_TRANSFER_SRC_BIT));
            auto* wave = dynamic_cast<Vixen::RenderGraph::ComputeStageNode*>(
                graph->GetInstanceByName("shadow_visibility_wave"));
            if (!wave) throw std::runtime_error("missing shadow snapshot stage");
            wave->SetPostDispatchRecorderForTest([this, records](VkCommandBuffer cmd) {
                auto* deviceNode = dynamic_cast<Vixen::RenderGraph::DeviceNode*>(
                    GetRenderGraph()->GetInstanceByName("main_device"));
                auto* device = deviceNode ? deviceNode->GetVulkanDevice() : nullptr;
                if (!device) throw std::runtime_error("missing shadow snapshot device");
                if (!snapshotBuffer_) {
                    snapshotSize_ = records->GetSizeBytes();
                    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                    info.size = snapshotSize_;
                    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
                    if (vkCreateBuffer(device->device, &info, nullptr, &snapshotBuffer_) != VK_SUCCESS)
                        throw std::runtime_error("shadow snapshot buffer allocation failed");
                    snapshotDevice_ = device->device;
                    VkMemoryRequirements requirements{};
                    vkGetBufferMemoryRequirements(device->device, snapshotBuffer_, &requirements);
                    VkPhysicalDeviceMemoryProperties properties{};
                    vkGetPhysicalDeviceMemoryProperties(*device->gpu, &properties);
                    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                    allocation.allocationSize = requirements.size;
                    allocation.memoryTypeIndex = properties.memoryTypeCount;
                    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i)
                        if ((requirements.memoryTypeBits & (1u << i)) &&
                            (properties.memoryTypes[i].propertyFlags &
                             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                            allocation.memoryTypeIndex = i;
                            break;
                        }
                    if (allocation.memoryTypeIndex == properties.memoryTypeCount ||
                        vkAllocateMemory(device->device, &allocation, nullptr, &snapshotMemory_) != VK_SUCCESS ||
                        vkBindBufferMemory(device->device, snapshotBuffer_, snapshotMemory_, 0) != VK_SUCCESS)
                        throw std::runtime_error("shadow snapshot host memory allocation failed");
                }
                VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 1, &barrier, 0, nullptr, 0, nullptr);
                const VkBufferCopy copy{0, 0, snapshotSize_};
                vkCmdCopyBuffer(cmd, records->GetBufferHandle(), snapshotBuffer_, 1, &copy);
                barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                                     0, 1, &barrier, 0, nullptr, 0, nullptr);
            });
            // The snapshot buffer is a child of main_device: release it at shutdown, before the device
            // node's own cleanup (a recompile of the wave keeps it).
            graph->RegisterExternalCleanup("main_device",
                [this]() {
                    if (!snapshotDevice_) return;
                    vkDeviceWaitIdle(snapshotDevice_);
                    vkDestroyBuffer(snapshotDevice_, snapshotBuffer_, nullptr);
                    vkFreeMemory(snapshotDevice_, snapshotMemory_, nullptr);
                    snapshotBuffer_ = VK_NULL_HANDLE;
                    snapshotMemory_ = VK_NULL_HANDLE;
                    snapshotDevice_ = VK_NULL_HANDLE;
        }, "lookdev shadow snapshot");
        }
    }

    // R860 RL0: the fixture, its first certified shell as the only other band, and a pad that
    // catches its shadow. The shell is registered first (the ladder names it).
    bool RegisterLodFixture() {
        Vixen::SVO::RecipeRegistry::RecipeEntry fixture{};
        fixture.bytecode = LodFixtureInstructions();
        if (const auto result = RegisterProceduralRecipe(kLodFixtureRecipeId, fixture);
            result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
            captureError_ = "LOD fixture: the recipe was rejected (status " +
                std::to_string(static_cast<int>(result)) + ")";
            return false;
        }
        Vixen::SVO::RecipeRegistry::RecipeEntry pad{};
        pad.bytecode = {RoomBox(glm::vec3(0.0f, -1.3f, 0.0f), glm::vec3(8.0f, 0.1f, 8.0f))};
        if (RegisterProceduralRecipe(kLodFixturePadRecipeId, pad) != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
            captureError_ = "LOD fixture: the pad was rejected";
            return false;
        }
        // The framing needs the first shell's certified error even on the exact preset, where nothing
        // registers shells: analyse a copy of the fixture with shells on (registration-time analysis).
        lodFixtureShells_ = LodFixtureInstructions();
        Vixen::SVO::RecipeRegistry::RecipeEntry probe{};
        probe.bytecode = lodFixtureShells_;
        Vixen::SVO::Recipe::RecipeRegistrationOptions options;
        options.shells = true;
        (void)Vixen::SVO::Recipe::AnalyzeRecipeRegistration(probe, 24.0f, 0.9f, 64u, 16u, options);
        if (probe.derivedShells.empty()) {
            captureError_ = "LOD fixture: the kernel derived no certified shell for the fixture";
            return false;
        }
        lodFixtureFirstShell_ = probe.derivedShells.front();
        lodFixtureShellRadius_ = probe.derivedShellBoundRadius;
        const auto* keys = ProceduralRecipes().ShellVariants(kLodFixtureRecipeId);
        std::printf("[LOD_FIXTURE] shells=%zu level1 certifiedError=%.9g toleranceScale=%.3g rules=%u "
                    "instructions=%zu->%zu registered_keys=%zu\n",
                    probe.derivedShells.size(), static_cast<double>(lodFixtureFirstShell_.certifiedError),
                    static_cast<double>(lodFixtureFirstShell_.toleranceScale), lodFixtureFirstShell_.rules,
                    probe.bytecode.size(), lodFixtureFirstShell_.bytecode.size(), keys ? keys->size() : 0u);
        std::fflush(stdout);
        return true;
    }

    // The switch distance from the camera to the fixture's nearest bound point: q = d / (2 R f)
    // reaches the derived threshold maxQ(0) = e / (2 R T) (TileBinOps.LodQ, DeriveLodThresholds).
    bool PoseLodSwitchScenarios() {
        const auto* entry = ProceduralRecipes().Get(kLodFixtureRecipeId);
        if (entry == nullptr) {
            captureError_ = "LOD fixture is not registered";
            return false;
        }
        const float tolerance = GetRenderPathConfig().shellTolerancePx;
        // The exact preset never switches; frame it where a 1/8 px tolerance would.
        const float framingTolerance = tolerance > 0.0f ? tolerance : 0.125f;
        const float threshold = Vixen::SVO::ShellSwitchQ(lodFixtureFirstShell_.certifiedError,
            lodFixtureShellRadius_, framingTolerance, lodFixtureFirstShell_.toleranceScale);
        const char* heightText = std::getenv("VIXEN_WINDOW_HEIGHT");
        const float height = heightText && std::atoi(heightText) > 0 ? static_cast<float>(std::atoi(heightText)) : 500.0f;
        const float focal = 0.5f * height * GetRenderPathConfig().renderScale /
            std::tan(0.5f * kCaptureFovDegrees * 0.017453292519943295f);
        // q uses the instance's bound (the recipe's), so the pose solves q = threshold for it.
        const float switchNear = threshold * 2.0f * entry->boundRadius * focal;
        const glm::vec3 center = entry->boundCenter;
        for (auto& scenario : scenarios_) {
            const float nearDistance = switchNear * scenario.lodDistanceScale;
            scenario.eye = center + kLodViewDirection * (nearDistance + entry->boundRadius);
            scenario.target = center;
        }
        std::printf("[LOD_FIXTURE] R=%.9g R_shell=%.9g T=%.9g switchQ=%.9g focal=%.9g switch_near=%.9g\n",
                    static_cast<double>(entry->boundRadius), static_cast<double>(lodFixtureShellRadius_),
                    static_cast<double>(tolerance), static_cast<double>(threshold), static_cast<double>(focal),
                    static_cast<double>(switchNear));
        std::fflush(stdout);
        return true;
    }

    // The scene's band table for this capture: the preset tolerance times the scenario's multiple.
    std::vector<Vixen::SVO::Recipe::SdfInstruction> lodFixtureShells_;
    Vixen::SVO::RecipeRegistry::RecipeEntry::DerivedShell lodFixtureFirstShell_{};
    float lodFixtureShellRadius_ = 0.0f;

    void ApplyLodSwitchTolerance(const CaptureScenario& scenario) {
        auto* scene = dynamic_cast<Vixen::RenderGraph::BodyOctreeSceneNode*>(
            GetRenderGraph()->GetInstanceByName("body_octree_scene"));
        if (scene == nullptr) {
            captureError_ = "LOD fixture: the graph has no body_octree_scene";
            return;
        }
        const float tolerance = GetRenderPathConfig().shellTolerancePx * scenario.lodToleranceScale;
        scene->SetRecipeLodBands(Vixen::RenderGraph::BuildRecipeLodBandTable(ProceduralRecipes(), tolerance));
        std::printf("[LOD_FIXTURE] capture=%s tolerance=%.9g\n", scenario.filename.c_str(), static_cast<double>(tolerance));
        std::fflush(stdout);
    }

    // VIXEN_LOOKDEV_ROWS_BEFORE=<n> puts n dark copies of the first body, far outside the view, in
    // front of the scene's rows. Compare two runs that both set it (100 and 300 rows must give the same picture),
    // not with a run without it: that run never sends a new list on the first frame.
    bool AddRowsBeforeTheScene() {
        const char* requested = std::getenv("VIXEN_LOOKDEV_ROWS_BEFORE");
        if (!requested || rowsBeforeAdded_) return true;
        rowsBeforeAdded_ = true;
        auto* scene = static_cast<Vixen::RenderGraph::BodyOctreeSceneNode*>(
            GetRenderGraph()->GetInstanceByName("body_octree_scene"));
        if (!scene || scene->GetInstances().empty()) {
            captureError_ = "VIXEN_LOOKDEV_ROWS_BEFORE: body_octree_scene has no instance rows";
            return false;
        }
        Vixen::SVO::BodyInstanceGpu dark = scene->GetInstances().front();
        for (float& channel : dark.material.color) channel = 0.0f;
        dark.material.emission = 0.0f;
        const float startX = dark.transform.localToWorld.rows[0][3] + 5000.0f;
        std::vector<Vixen::SVO::BodyInstanceGpu> rows;
        for (uint32_t i = 0; i < std::strtoul(requested, nullptr, 10); ++i) {
            Vixen::SVO::SetInstanceTranslationComponent(dark, 0, startX + 100.0f * static_cast<float>(i));
            rows.push_back(dark);
        }
        rows.insert(rows.end(), scene->GetInstances().begin(), scene->GetInstances().end());
        std::printf("[ROWS_BEFORE] added=%s rows=%zu\n", requested, rows.size());
        SetBodyInstances(std::move(rows), scene->GetHostRecipeValues());
        return true;
    }

    // VIXEN_LOOKDEV_MOVE_BODY=<instance row> slides that body from its own place along world +X
    // every frame, so a capture shows a moving body together with the shadow it casts.
    bool MoveRequestedBody() {
        const char* requested = std::getenv("VIXEN_LOOKDEV_MOVE_BODY");
        if (!requested) return true;
        auto* scene = static_cast<Vixen::RenderGraph::BodyOctreeSceneNode*>(
            GetRenderGraph()->GetInstanceByName("body_octree_scene"));
        const uint32_t row = static_cast<uint32_t>(std::strtoul(requested, nullptr, 10));
        if (!scene || row >= scene->GetInstances().size()) {
            captureError_ = "VIXEN_LOOKDEV_MOVE_BODY: no body_octree_scene instance row " + std::string(requested);
            return false;
        }
        constexpr float kUnitsPerFrame = 0.05f;
        Vixen::SVO::BodyInstanceRowDelta delta{row, scene->GetInstances()[row]};
        if (movedBodyFrames_ == 0) movedBodyStartX_ = delta.instance.transform.localToWorld.rows[0][3];
        Vixen::SVO::SetInstanceTranslationComponent(
            delta.instance, 0, movedBodyStartX_ + kUnitsPerFrame * static_cast<float>(++movedBodyFrames_));
        if (!UpdateBodyInstanceRows({&delta, 1u})) {
            captureError_ = "VIXEN_LOOKDEV_MOVE_BODY: the row update was refused";
            return false;
        }
        const auto built = scene->GetRtQueryBuildCounts();
        std::printf("[MOVING_BODY] frame=%u row=%u kind=%u shapes=%llu lists=%llu waits=%llu\n", movedBodyFrames_, row,
                    delta.instance.material.providerKind, static_cast<unsigned long long>(built.blas),
                    static_cast<unsigned long long>(built.tlas), static_cast<unsigned long long>(built.deviceWaits));
        return true;
    }

    bool Render() override {
        if (grownExtent.width) {
            using namespace Vixen::RenderGraph;
            auto* target = dynamic_cast<RenderTargetNode*>(GetRenderGraph()->GetInstanceByName("compute_render_target"));
            auto* cache = dynamic_cast<StorageBufferNode*>(GetRenderGraph()->GetInstanceByName("light_node_cache"));
            const auto required = LightNodeCache::Bytes(grownExtent.width, grownExtent.height)
                                + LightNodeCache::ObservationBytes(grownExtent.width, grownExtent.height);
            if (!target || !cache || target->Extent().width != grownExtent.width ||
                target->Extent().height != grownExtent.height || cache->GetSizeBytes() < required) {
                captureError_ = "grown target requires " + std::to_string(required)
                    + " light cache bytes, got " + std::to_string(cache ? cache->GetSizeBytes() : 0);
                return false;
            }
        }
#if UNDERSET_NATIVE_BENCHMARK
        const auto frameStart = CaptureClock::now();
#endif
        // Frame trace: the capture test's own per-frame work, before and after the engine's Render().
        VIXEN_FRAME_TRACE_BEGIN(harnessPre, "harness", "capture-pre-render");
        if (framesInScenario_ == 0) {
#if UNDERSET_NATIVE_BENCHMARK
            firstFrameBeginMs_ = MsBetween(processStart_, frameStart);
#endif
            if (scenarios_[scenarioIndex_].lodSwitch) ApplyLodSwitchTolerance(scenarios_[scenarioIndex_]);
        }
        // The device record is written once, on the process's first frame; frameWallMs_ is only
        // filled in benchmark builds, so the first frame is scenario 0, frame 0.
        if (scenarioIndex_ == 0 && framesInScenario_ == 0) {
            auto* deviceNode = dynamic_cast<Vixen::RenderGraph::DeviceNode*>(
                GetRenderGraph()->GetInstanceByName("main_device"));
            auto* device = deviceNode ? deviceNode->GetVulkanDevice() : nullptr;
            if (!device) {
                captureError_ = "missing capture device for the device record";
                return false;
            }
            VIXEN_FRAME_TRACE_SCOPE("harness", "record-device");
            if (!RecordCaptureDevice(*device, outputDir_, captureError_)) return false;
        }
        if (std::getenv("VIXEN_LOOKDEV_MOTION_PROBE") && camera_)
            camera_->SetYawForTest(scenarios_[scenarioIndex_].yawRadians + 0.002f * float(framesInScenario_));
        // A steady pan for temporal-resolve ghosting checks: frame n of a scenario sits n steps
        // along, so the captured (last) frame of N sits at (N - 1) * step degrees.
        if (const char* step = std::getenv("VIXEN_LOOKDEV_CAPTURE_PAN_STEP_DEGREES"); step && camera_)
            camera_->SetYawForTest(scenarios_[scenarioIndex_].yawRadians +
                                   std::strtof(step, nullptr) * 0.017453292519943295f * float(framesInScenario_));
        if (scenarios_[scenarioIndex_].posed && camera_) {
            // Fixed-mode pose, re-applied every frame: graph compile re-reads the default
            // PARAM_CAMERA_* pose. On the walk, frame n of the whole run shows time (n + 1) * step, so
            // the last frame of capture k lands on k * kRoomWalkCaptureSeconds.
            auto [eye, target] = std::pair{scenarios_[scenarioIndex_].eye, scenarios_[scenarioIndex_].target};
            if (RequestedExposureRoom() == ExposureRoomMode::Walk)
                std::tie(eye, target) = RoomWalkPose(CaptureStepSeconds() * static_cast<float>(
                    scenarioIndex_ * framesPerScenario_ + framesInScenario_ + 1));
            camera_->SetPositionForTest(eye);
            camera_->SetLookTargetNoOrbitForTest(target);
        }
        const bool historyProbe = std::getenv("VIXEN_LOOKDEV_HISTORY_PROBE") != nullptr;
        if (historyProbe && framesInScenario_ == 1u) SetReconstructionViewportActive(false);
        if (historyProbe && framesInScenario_ == 2u) {
            SetReconstructionViewportActive(true);
            NotifyReconstructionCameraCut();
        }
        if (!AddRowsBeforeTheScene() || !MoveRequestedBody()) return false;
        if (std::getenv("VIXEN_LOOKDEV_MOVE_SUN") && scenarioIndex_ < scenarios_.size()) {
            auto preset = scenarios_[scenarioIndex_].lighting;
            const float angle = glm::radians(45.f) * float(framesInScenario_ + 1) / float(framesPerScenario_);
            const auto d = preset.keyDirection;
            preset.keyDirection = {d.x * std::cos(angle) - d.z * std::sin(angle), d.y,
                                   d.x * std::sin(angle) + d.z * std::cos(angle)};
            Vixen::App::SetSceneLightsLayer(*lighting_, LightSetFor(preset));
        }
        VIXEN_FRAME_TRACE_END(harnessPre);
        if (!captureError_.empty() || !VulkanGraphApplication::Render()) return false;
        VIXEN_FRAME_TRACE_BEGIN(harnessPost, "harness", "capture-post-render");
        // The two drain ticks still render so the queue owner can issue and retire the
        // final readback, but must not count the last scenario again after it was captured.
        if (capturedCount_ >= scenarios_.size()) return true;
        if (historyProbe && framesInScenario_ >= 1u && framesInScenario_ <= 3u) {
            auto* state = GetRenderGraph()->GetInstanceByName("render_path/reconstruction_history/state");
            const auto valid = state->GetOutput(ReconstructionHistoryStateNodeConfig::VALID.index)->GetHandle<uint32_t>();
            const auto reasons = state->GetOutput(ReconstructionHistoryStateNodeConfig::RESET_REASONS.index)->GetHandle<uint32_t>();
            if ((framesInScenario_ < 3u && valid != 0u) || (framesInScenario_ == 3u && valid != 1u) ||
                (framesInScenario_ == 2u && !(reasons & static_cast<uint32_t>(ReconstructionHistoryReset::CameraCut)))) {
                captureError_ = "viewport switch/cut history acknowledgement failed";
                return false;
            }
        }
#if UNDERSET_NATIVE_BENCHMARK
        frameWallMs_.push_back(MsBetween(frameStart, CaptureClock::now()));
#endif
        if (!modulePushChecked_ && std::getenv("VIXEN_LOOKDEV_TEST_INDIRECT_LIGHTING")) {
            modulePushChecked_ = true;
            auto* graph = GetRenderGraph();
            auto* gatherer = graph ? graph->GetInstanceByName("spatial_reuse_push_gatherer") : nullptr;
            auto* packedResource = gatherer
                ? gatherer->GetOutput(PushConstantGathererNodeConfig::PUSH_CONSTANT_DATA.index)
                : nullptr;
            if (!packedResource || !packedResource->IsValid()) {
                captureError_ = "indirect-light test module did not produce push-constant data";
                return false;
            }
            const auto packed = packedResource->GetHandle<std::vector<uint8_t>>();
            constexpr size_t kModuleIrradianceOffset = 96;
            constexpr glm::vec3 kExpectedModuleIrradiance{2.0f, 0.18f, 0.04f};
            if (packed.size() < kModuleIrradianceOffset + sizeof(kExpectedModuleIrradiance)) {
                captureError_ = "indirect-light push-constant block is too short: " +
                    std::to_string(packed.size()) + " bytes";
                return false;
            }
            glm::vec3 packedIrradiance{};
            std::memcpy(&packedIrradiance, packed.data() + kModuleIrradianceOffset,
                        sizeof(packedIrradiance));
            if (std::memcmp(&packedIrradiance, &kExpectedModuleIrradiance,
                            sizeof(packedIrradiance)) != 0) {
                std::ostringstream message;
                message << "indirect-light module push value mismatch: got ("
                        << packedIrradiance.x << ", " << packedIrradiance.y << ", "
                        << packedIrradiance.z << "), packedBytes=" << packed.size();
                auto* variadic = dynamic_cast<IVariadicNode*>(gatherer);
                const auto* slot = variadic ? variadic->GetVariadicSlotInfo(14) : nullptr;
                message << ", variadicSlot14=" << (slot ? "present" : "missing");
                if (slot) {
                    message << ", sourceHandle=" << slot->sourceNode.index
                            << ", sourceOutput=" << slot->sourceOutput
                            << ", resource=" << (slot->resource ? "present" : "null");
                }
                auto* sourceNode = graph->GetInstanceByName(
                    "capture_test_indirect_lighting/irradiance");
                auto* sourceOutput = sourceNode
                    ? sourceNode->GetOutput(TestIndirectIrradianceNodeConfig::INDIRECT_IRRADIANCE.index)
                    : nullptr;
                message << ", moduleOutput=" << (sourceOutput && sourceOutput->IsValid()
                    ? "valid" : "missing");
                if (sourceOutput && sourceOutput->IsValid()) {
                    const glm::vec3 sourceValue = sourceOutput->GetHandle<glm::vec3>();
                    message << " (" << sourceValue.x << ", " << sourceValue.y
                            << ", " << sourceValue.z << ")";
                }
                captureError_ = message.str();
                return false;
            }
        }
        if (std::getenv("VIXEN_LOOKDEV_PICK_TRACE") && !TracePick()) return false;
        ++framesInScenario_;
        if (framesInScenario_ < framesPerScenario_) return true;

        const auto& scenario = scenarios_[scenarioIndex_];
        // Verifying every LightingConfig ring slot needs each slot rewritten at least once;
        // a capture shorter than the ring only exercises rendering.
        if (scenarioIndex_ == 0 && framesPerScenario_ >= kRingSlotCount) {
            VIXEN_FRAME_TRACE_SCOPE("harness", "verify-exposure");
            if (!VerifyUploadedExposure(scenario)) return false;
        }
        const std::filesystem::path output = outputDir_ / scenario.filename;
#if UNDERSET_NATIVE_BENCHMARK
        const auto captureStart = CaptureClock::now();
#endif
        {
            VIXEN_FRAME_TRACE_SCOPE("harness", "capture-png");
            if (!CaptureOffscreenFrameToPng(output.string(), captureError_)) return false;
        }
#if UNDERSET_NATIVE_BENCHMARK
        captureWallMs_ += MsBetween(captureStart, CaptureClock::now());
#endif
        if (std::getenv("VIXEN_LOOKDEV_READBACK") && !ExportLightingReadback(scenario)) return false;
        if ((scenario.lodSwitch || std::getenv("VIXEN_LOOKDEV_REPLAY_PIXELS")) && !CheckAndReplayHits(scenario)) return false;
        if (std::getenv("VIXEN_LOOKDEV_DEPTH_READBACK") && !ExportDepthReadback(scenario)) return false;
        ++capturedCount_;

        if (capturedCount_ < scenarios_.size()) {
            scenarioIndex_ = capturedCount_;
            framesInScenario_ = 0;
            const auto& next = scenarios_[scenarioIndex_];
            if (!next.posed) {
                camera_->SetYawForTest(next.yawRadians);
                camera_->SetPitchForTest(RecipePreviewRequested()
                    ? Vixen::App::Lookdev::kReviewPitchRadians
                    : kCapturePitchRadians);
            }
            Vixen::App::SetSceneLightsLayer(*lighting_, LightSetFor(next.lighting));
            sceneLook_.exposure.compensationEV = next.lighting.exposureCompensationEV;
            sceneLook_.saturation = next.saturation;
            Vixen::App::SetSceneLookLayer(*lighting_, sceneLook_);
        }
        return true;
    }

    size_t CapturedCount() const { return capturedCount_; }
    uint32_t CompletedWalks() const { return completedWalks_; }
    double BouncedDirectEnergy() const { return bouncedDirectEnergy_; }
    double CachedEnergy() const { return cachedEnergy_; }
    const std::string& CaptureError() const { return captureError_; }

private:
    static Vixen::RenderGraph::LookLightSet LightSetFor(const Vixen::App::Lookdev::LightingPreset& preset) {
        return Vixen::App::Lookdev::LookLightSetFor(preset);
    }

    bool ReadTargetBytesNow(Vixen::Vulkan::Resources::VulkanDevice* device,
                            Vixen::Vulkan::Resources::IRenderTarget* target,
                            VkQueue queue, uint32_t queueFamilyIndex,
                            std::vector<uint8_t>& bytes, std::string& error) {
        auto* graph = GetRenderGraph();
        if (!graph || !device) {
            error = "readback requires the render graph and device";
            return false;
        }
        auto pending = Debug::BeginReadRenderTargetBytes(
            device, target, queue, queueFamilyIndex, error);
        if (!pending) return false;

        // Debug readbacks publish through the graph owner. This diagnostic path is deliberately
        // synchronous at the capture boundary so the byte-level oracle can run in this frame;
        // production captures retain the pending handle and poll from PostTick instead.
        const auto waited = graph->FlushSubmittedWork(device);
        if (!waited.Ok()) {
            error = "readback queue wait failed: " + std::to_string(waited.result);
            return false;
        }
        error.clear();
        if (!pending->Poll(bytes, error)) {
            error = "readback was not retired after the graph flush";
            return false;
        }
        return error.empty();
    }

    // Per frame: the raw centre texel of the pick image (a single jittered read) next to the voted crosshair pick.
    bool TracePick() {
        using namespace Vixen::RenderGraph;
        auto* graph = GetRenderGraph();
        auto* deviceNode = dynamic_cast<DeviceNode*>(graph->GetInstanceByName("main_device"));
        auto* device = deviceNode ? deviceNode->GetVulkanDevice() : nullptr;
        auto* pickNode = graph->GetInstanceByName("pick_id_target");
        auto* provider = dynamic_cast<VoxelSelectionProviderNode*>(graph->GetInstanceByName("voxel_selection_provider"));
        auto* sourceNode = graph->GetInstanceByName("compute_render_target");
        auto* sourceOutput = sourceNode ? sourceNode->GetOutput(RenderTargetNodeConfig::RENDER_TARGET.index) : nullptr;
        if (!device || !pickNode || !provider || !sourceOutput) {
            captureError_ = "pick trace needs the pick target, provider and render target";
            return false;
        }
        Vixen::Vulkan::Resources::RenderTargetData pickTarget;
        pickTarget.buffers = {{pickNode->GetOutput(PickIdTargetNodeConfig::ID_IMAGE.index)->GetHandle<VkImage>(),
            VK_NULL_HANDLE, pickNode->GetOutput(PickIdTargetNodeConfig::ID_IMAGE_VIEW.index)->GetHandle<VkImageView>(),
            VK_IMAGE_LAYOUT_GENERAL}};
        pickTarget.format = VK_FORMAT_R32G32_UINT;
        pickTarget.imageUsageFlags = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        pickTarget.extent = sourceOutput->GetHandle<Vixen::Vulkan::Resources::IRenderTarget*>()->GetExtent();
        std::vector<uint8_t> bytes;
        if (!ReadTargetBytesNow(device, &pickTarget, device->queue, device->graphicsQueueIndex, bytes, captureError_) ||
            bytes.size() != size_t(pickTarget.extent.width) * pickTarget.extent.height * 8u) return false;
        uint32_t centre[2];
        std::memcpy(centre, bytes.data() +
            (size_t(pickTarget.extent.height / 2u) * pickTarget.extent.width + pickTarget.extent.width / 2u) * 8u, sizeof(centre));
        const PickVoteResult vote = provider->CrosshairVote();
        pickTrace_ += std::to_string(framesInScenario_) + ',' + std::to_string(centre[0]) + ',' + std::to_string(centre[1]) +
                      ',' + std::to_string(vote.address) + ',' + std::to_string(vote.instance) + ',' +
                      std::to_string(vote.sampleCount) + '\n';
        std::ofstream(outputDir_ / "pick_trace.csv") << "frame,raw_address,raw_instance,vote_address,vote_instance,vote_samples\n" << pickTrace_;
        return true;
    }

    bool ExportDepthReadback(const CaptureScenario& scenario) {
        using namespace Vixen::RenderGraph;
        auto* graph = GetRenderGraph();
        auto* deviceNode = dynamic_cast<DeviceNode*>(graph->GetInstanceByName("main_device"));
        auto* device = deviceNode ? deviceNode->GetVulkanDevice() : nullptr;
        const auto targetByName = [graph](const char* name) {
            auto* node = graph->GetInstanceByName(name);
            auto* resource = node ? node->GetOutput(RenderTargetNodeConfig::RENDER_TARGET.index) : nullptr;
            return resource ? resource->GetHandle<Vixen::Vulkan::Resources::IRenderTarget*>() : nullptr;
        };
        auto* source = targetByName("compute_render_target");
        // GB1 keeps view depth as a two-image history (the scatter reads last frame's depth),
        // so the module's view-depth node is an AccumulationHistoryNode; this frame's depth is
        // its CURRENT_HISTORY_TARGET output.
        auto* viewDepthNode = graph->GetInstanceByName("render_path/reconstruction_inputs/view_depth_history");
        auto* viewDepthOutput = viewDepthNode
            ? viewDepthNode->GetOutput(AccumulationHistoryNodeConfig::CURRENT_HISTORY_TARGET.index) : nullptr;
        auto* view = viewDepthOutput
            ? viewDepthOutput->GetHandle<Vixen::Vulkan::Resources::IRenderTarget*>() : nullptr;
        auto* normalized = targetByName("render_path/reconstruction_inputs/normalized_depth");
        if (!device || !source || !view || !normalized ||
            view->GetFormat() != VK_FORMAT_R32_SFLOAT || normalized->GetFormat() != VK_FORMAT_R32_SFLOAT ||
            view->GetExtent().width != source->GetExtent().width ||
            view->GetExtent().height != source->GetExtent().height ||
            normalized->GetExtent().width != view->GetExtent().width ||
            normalized->GetExtent().height != view->GetExtent().height) {
            captureError_ = "reconstruction depth guides must be R32F at the internal extent";
            return false;
        }
        std::vector<uint8_t> viewBytes, normalizedBytes;
        if (!ReadTargetBytesNow(device, view, device->queue, device->graphicsQueueIndex,
                                         viewBytes, captureError_) ||
            !ReadTargetBytesNow(device, normalized, device->queue, device->graphicsQueueIndex,
                                         normalizedBytes, captureError_)) return false;
        void* mapped = nullptr;
        if (!snapshotMemory_ || vkMapMemory(device->device, snapshotMemory_, 0, snapshotSize_, 0, &mapped) != VK_SUCCESS) {
            captureError_ = "depth witness requires the matching primary hit-record snapshot";
            return false;
        }
        const auto extent = view->GetExtent();
        const size_t count = size_t(extent.width) * extent.height;
        const auto& camera = camera_->GetCurrentCameraData();
        const glm::mat4 projection = glm::inverse(camera.invProjection);
        size_t hits = 0, misses = 0, offAxis = 0, failures = 0;
        float maxViewError = 0.0f, maxNormalizedError = 0.0f;
        std::vector<uint8_t> preview(count * 3);
        if (viewBytes.size() != count * sizeof(float) || normalizedBytes.size() != viewBytes.size() ||
            snapshotSize_ < count * sizeof(yeroket::render::FrameHitPayload)) {
            vkUnmapMemory(device->device, snapshotMemory_);
            captureError_ = "depth readback byte count does not match the internal extent";
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            float viewDepth, normalizedDepth, hitT;
            uint32_t flags;
            glm::vec3 world;
            const auto* record = static_cast<const uint8_t*>(mapped) + i * sizeof(yeroket::render::FrameHitPayload);
            std::memcpy(&hitT, record + 28, sizeof(hitT));
            std::memcpy(&world, record + offsetof(yeroket::render::FrameHitPayload, position), sizeof(world));
            std::memcpy(&flags, record + offsetof(yeroket::render::FrameHitPayload, roughness) + sizeof(float), sizeof(flags));
            std::memcpy(&viewDepth, viewBytes.data() + i * 4, 4);
            std::memcpy(&normalizedDepth, normalizedBytes.data() + i * 4, 4);
            if ((flags & 1u) != 0u) {
                ++hits;
                const float expectedView = glm::dot(world - camera.cameraPos, camera.cameraDir);
                // Independent forward projection, rather than the shader's inverse equation.
                const glm::vec4 clip = projection * glm::vec4(0.0f, 0.0f, -expectedView, 1.0f);
                const float expectedNormalized = glm::clamp(clip.z / clip.w, 0.0f, 1.0f);
                maxViewError = std::max(maxViewError, std::abs(viewDepth - expectedView));
                maxNormalizedError = std::max(maxNormalizedError, std::abs(normalizedDepth - expectedNormalized));
                failures += !std::isfinite(viewDepth) || !std::isfinite(normalizedDepth) ||
                    std::abs(viewDepth - expectedView) > std::max(1.0e-4f, expectedView * 2.0e-5f) ||
                    std::abs(normalizedDepth - expectedNormalized) > 2.0e-6f;
                offAxis += hitT > expectedView + 1.0e-3f;
            } else {
                ++misses;
                failures += viewDepth != 1.0e30f || normalizedDepth != 1.0f;
            }
            // Fixed, documented visualization; retain unmodified R32F bytes below.
            const uint8_t shade = (flags & 1u) ? static_cast<uint8_t>(255.0f * std::exp(-viewDepth / 20.0f)) : 0;
            preview[i * 3] = preview[i * 3 + 1] = preview[i * 3 + 2] = shade;
        }
        vkUnmapMemory(device->device, snapshotMemory_);
        const auto stem = outputDir_ / std::filesystem::path(scenario.filename).stem();
        std::ofstream viewFile(stem.string() + ".view-depth.f32", std::ios::binary);
        viewFile.write(reinterpret_cast<const char*>(viewBytes.data()), viewBytes.size());
        std::ofstream normalizedFile(stem.string() + ".normalized-depth.f32", std::ios::binary);
        normalizedFile.write(reinterpret_cast<const char*>(normalizedBytes.data()), normalizedBytes.size());
        std::ofstream result(stem.string() + ".depth.json");
        result << "{\"width\":" << extent.width << ",\"height\":" << extent.height
               << ",\"hits\":" << hits << ",\"misses\":" << misses << ",\"off_axis_hits\":" << offAxis
               << ",\"failures\":" << failures << ",\"max_view_error\":" << maxViewError
               << ",\"max_normalized_error\":" << maxNormalizedError << "}\n";
        const bool png = stbi_write_png((stem.string() + ".view-depth.png").c_str(),
            int(extent.width), int(extent.height), 3, preview.data(), int(extent.width) * 3) != 0;
        if (!viewFile || !normalizedFile || !result || !png || !hits || !misses || !offAxis || failures) {
            captureError_ = "depth witness failed: " + std::to_string(failures) + " pixel mismatches; " +
                std::to_string(hits) + " hits, " + std::to_string(misses) + " misses";
            return false;
        }
        auto* motion = targetByName("render_path/reconstruction_motion/motion");
        auto* validity = targetByName("render_path/reconstruction_motion/validity");
        std::vector<uint8_t> motionBytes, validityBytes;
        if (!motion || !validity || motion->GetFormat() != VK_FORMAT_R32G32_SFLOAT ||
            validity->GetFormat() != VK_FORMAT_R32_SFLOAT ||
            !ReadTargetBytesNow(device, motion, device->queue, device->graphicsQueueIndex, motionBytes, captureError_) ||
            !ReadTargetBytesNow(device, validity, device->queue, device->graphicsQueueIndex, validityBytes, captureError_)) return false;
        if (motionBytes.size() != size_t(extent.width) * extent.height * 8u ||
            validityBytes.size() != size_t(extent.width) * extent.height * 4u) return false;
        if (vkMapMemory(device->device, snapshotMemory_, 0, snapshotSize_, 0, &mapped) != VK_SUCCESS) return false;
        const auto previousVP = camera_->GetOutput(CameraNodeConfig::PREV_VIEW_PROJ.index)->GetHandle<const glm::mat4&>();
        const auto currentVP = camera_->GetCurrentViewProj();
        size_t motionFailures = 0, nonzeroMotion = 0;
        float maxMotionError = 0.0f;
        std::vector<uint8_t> motionPreview(size_t(extent.width) * extent.height * 3u, 0);
        for (size_t i = 0; i < size_t(extent.width) * extent.height; ++i) {
            float vector[2], correspondence;
            std::memcpy(vector, motionBytes.data() + i * 8u, 8u);
            std::memcpy(&correspondence, validityBytes.data() + i * 4u, 4u);
            const auto* record = static_cast<const uint8_t*>(mapped) + i * sizeof(yeroket::render::FrameHitPayload);
            uint32_t flags;
            glm::vec3 world;
            std::memcpy(&world, record + offsetof(yeroket::render::FrameHitPayload, position), sizeof(world));
            std::memcpy(&flags, record + offsetof(yeroket::render::FrameHitPayload, roughness) + sizeof(float), sizeof(flags));
            glm::vec2 expected(0.0f);
            float expectedCorrespondence = 0.0f;
            if (flags & 1u) {
                const auto previous = previousVP * glm::vec4(world, 1.0f);
                const auto current = currentVP * glm::vec4(world, 1.0f);
                if (previous.w > 0.0f && current.w > 0.0f)
                    expected = (glm::vec2(previous) / previous.w - glm::vec2(current) / current.w) * 0.5f;
            } else {
                // A miss is the background at infinity: the unjittered pixel-centre direction
                // through the previous view-projection with w = 0 (rotation only).
                const glm::dvec2 uv((double(i % extent.width) + 0.5) / double(extent.width),
                                    (double(i / extent.width) + 0.5) / double(extent.height));
                const glm::dvec2 ndc = uv * 2.0 - 1.0;
                const glm::dmat4 inverseVP = glm::inverse(glm::dmat4(currentVP));
                const glm::dvec4 nearPoint = inverseVP * glm::dvec4(ndc, 0.25, 1.0);
                const glm::dvec4 farPoint = inverseVP * glm::dvec4(ndc, 0.75, 1.0);
                const glm::dvec3 direction = glm::dvec3(farPoint) / farPoint.w - glm::dvec3(nearPoint) / nearPoint.w;
                const glm::dvec4 previous = glm::dmat4(previousVP) * glm::dvec4(direction, 0.0);
                if (previous.w > 0.0) {
                    const glm::dvec2 previousUV = glm::dvec2(previous) / previous.w * 0.5 + 0.5;
                    expected = glm::vec2(previousUV - uv);
                    expectedCorrespondence = previousUV.x >= 0.0 && previousUV.y >= 0.0 &&
                        previousUV.x < 1.0 && previousUV.y < 1.0 ? 1.0f : 0.0f;
                }
            }
            const float error = glm::length(glm::vec2(vector[0], vector[1]) - expected);
            maxMotionError = std::max(maxMotionError, error);
            motionFailures += !std::isfinite(vector[0]) || !std::isfinite(vector[1]) || error > 3e-6f ||
                correspondence != expectedCorrespondence;
            nonzeroMotion += glm::length(expected) > 1e-5f;
            if (flags & 1u) {
                motionPreview[i * 3] = uint8_t(glm::clamp(128.0f + vector[0] * float(extent.width) * 32.0f, 0.0f, 255.0f));
                motionPreview[i * 3 + 1] = uint8_t(glm::clamp(128.0f + vector[1] * float(extent.height) * 32.0f, 0.0f, 255.0f));
                motionPreview[i * 3 + 2] = 128u;
            }
        }
        vkUnmapMemory(device->device, snapshotMemory_);
        std::ofstream motionFile(stem.string() + ".motion.f32", std::ios::binary);
        motionFile.write(reinterpret_cast<const char*>(motionBytes.data()), motionBytes.size());
        std::ofstream validityFile(stem.string() + ".motion-validity.f32", std::ios::binary);
        validityFile.write(reinterpret_cast<const char*>(validityBytes.data()), validityBytes.size());
        std::ofstream motionResult(stem.string() + ".motion.json");
        motionResult << "{\"convention\":\"previousUV-currentUV; right/down; unjittered cameras\",\"failures\":"
                     << motionFailures << ",\"nonzero_camera_vectors\":" << nonzeroMotion
                     << ",\"max_uv_error\":" << maxMotionError
                     << ",\"procedural_correspondence_valid\":false}\n";
        if (!motionFile || !validityFile || !motionResult || motionFailures ||
            (std::getenv("VIXEN_LOOKDEV_MOTION_PROBE") && !nonzeroMotion) ||
            !stbi_write_png((stem.string() + ".motion.png").c_str(), int(extent.width), int(extent.height),
                            3, motionPreview.data(), int(extent.width) * 3)) {
            captureError_ = "motion guide oracle failed: " + std::to_string(motionFailures);
            return false;
        }
        auto* historyA = targetByName("render_path/reconstruction_history/history_a");
        auto* historyB = targetByName("render_path/reconstruction_history/history_b");
        auto* display = targetByName("main_offscreen_target");
        auto* historyState = dynamic_cast<ReconstructionHistoryStateNode*>(
            graph->GetInstanceByName("render_path/reconstruction_history/state"));
        if (!historyA || !historyB || !display || !historyState ||
            historyA->GetImageCount() != 1 || historyB->GetImageCount() != 1 ||
            historyA->GetImage(0) == VK_NULL_HANDLE || historyB->GetImage(0) == VK_NULL_HANDLE ||
            historyA->GetImage(0) == historyB->GetImage(0) ||
            (historyA->GetView(0) != VK_NULL_HANDLE && historyA->GetView(0) == historyB->GetView(0)) ||
            historyA->GetFormat() != VK_FORMAT_R16G16B16A16_SFLOAT ||
            historyB->GetFormat() != VK_FORMAT_R16G16B16A16_SFLOAT ||
            historyA->GetExtent().width != display->GetExtent().width ||
            historyA->GetExtent().height != display->GetExtent().height ||
            historyB->GetExtent().width != display->GetExtent().width ||
            historyB->GetExtent().height != display->GetExtent().height ||
            historyState->GetOutput(ReconstructionHistoryStateNodeConfig::RESET.index)->GetHandle<uint32_t>() != (framesPerScenario_ < 2u ? 1u : 0u) ||
            historyState->GetOutput(ReconstructionHistoryStateNodeConfig::VALID.index)->GetHandle<uint32_t>() != (framesPerScenario_ < 2u ? 0u : 1u)) {
            captureError_ = "viewport history must own distinct output-size images and commit only written frames";
            return false;
        }
        // The PNG encoder drops alpha. Retain the complete presentation
        // sample beside the depth and motion readbacks for adjacent builds.
        std::vector<uint8_t> rgba;
        if (display->GetFormat() != VK_FORMAT_R8G8B8A8_UNORM ||
            !ReadTargetBytesNow(device, display, device->queue, device->graphicsQueueIndex, rgba, captureError_) ||
            rgba.size() != size_t(display->GetExtent().width) * display->GetExtent().height * 4u) {
            if (captureError_.empty()) captureError_ = "expected an RGBA8 presentation target";
            return false;
        }
        std::ofstream presentation(stem.string() + ".rgba8", std::ios::binary);
        presentation.write(reinterpret_cast<const char*>(rgba.data()), rgba.size());
        if (!presentation) {
            captureError_ = "could not write presentation readback";
            return false;
        }
        auto* radianceNode = graph->GetInstanceByName("scene_radiance");
        auto* radiance = radianceNode->GetOutput(SceneRadianceNodeConfig::HISTORY_TARGET.index)
            ->GetHandle<Vixen::Vulkan::Resources::IRenderTarget*>();
        std::vector<uint8_t> radianceBytes;
        if (!ReadTargetBytesNow(device, radiance, device->queue, device->graphicsQueueIndex,
                                         radianceBytes, captureError_)) return false;
        std::ofstream sourceRaw(stem.string() + ".history-source.f16", std::ios::binary);
        sourceRaw.write(reinterpret_cast<const char*>(radianceBytes.data()), radianceBytes.size());
        if (!sourceRaw || radiance->GetExtent().width != extent.width || radiance->GetExtent().height != extent.height) {
            captureError_ = "scene history source extent mismatch";
            return false;
        }
        const auto writeIndex = historyState->GetOutput(ReconstructionHistoryStateNodeConfig::WRITE_INDEX.index)->GetHandle<uint32_t>();
        size_t historyFailures = 0, positiveHistory = 0;
        for (uint32_t imageIndex = 0; imageIndex < 2; ++imageIndex) {
            auto* target = imageIndex == 0 ? historyA : historyB;
            std::vector<uint8_t> bytes;
            if (!ReadTargetBytesNow(device, target, device->queue, device->graphicsQueueIndex,
                                             bytes, captureError_)) return false;
            const auto outputExtent = target->GetExtent();
            std::vector<uint8_t> preview(size_t(outputExtent.width) * outputExtent.height * 3u);
            for (uint32_t y = 0; y < outputExtent.height; ++y) for (uint32_t x = 0; x < outputExtent.width; ++x) {
                const size_t i = size_t(y) * outputExtent.width + x;
                const uint32_t sx = std::min(uint32_t((float(x) + 0.5f) * float(extent.width) / float(outputExtent.width)), extent.width - 1);
                const uint32_t sy = std::min(uint32_t((float(y) + 0.5f) * float(extent.height) / float(outputExtent.height)), extent.height - 1);
                if (imageIndex == writeIndex)
                    historyFailures += std::memcmp(bytes.data() + i * 8u,
                        radianceBytes.data() + (size_t(sy) * extent.width + sx) * 8u, 8u) != 0;
                for (size_t c = 0; c < 3; ++c) {
                    uint16_t half;
                    std::memcpy(&half, bytes.data() + i * 8u + c * 2u, 2u);
                    const float value = glm::unpackHalf1x16(half);
                    historyFailures += !std::isfinite(value) || value < 0.0f;
                    positiveHistory += value > 0.0f;
                    const float mappedValue = std::pow(std::max(value, 0.0f) / (1.0f + std::max(value, 0.0f)), 1.0f / 2.2f);
                    preview[i * 3u + c] = uint8_t(glm::clamp(mappedValue * 255.0f, 0.0f, 255.0f));
                }
            }
            const std::string imageStem = stem.string() + (imageIndex == 0 ? ".history-a" : ".history-b");
            std::ofstream raw(imageStem + ".f16", std::ios::binary);
            raw.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            if (!raw || !stbi_write_png((imageStem + ".png").c_str(), int(outputExtent.width), int(outputExtent.height),
                                        3, preview.data(), int(outputExtent.width) * 3)) return false;
        }
        std::ofstream historyResult(stem.string() + ".history.json");
        historyResult << "{\"kind\":\"unblended scene-linear seed; not temporal reconstruction\",\"failures\":"
                      << historyFailures << ",\"positive_channels\":" << positiveHistory
                      << ",\"write_index\":" << writeIndex << "}\n";
        if (!historyResult || historyFailures || !positiveHistory) {
            captureError_ = "history seed oracle failed: " + std::to_string(historyFailures);
            return false;
        }
        auto* pickNode = graph->GetInstanceByName("pick_id_target");
        if (!pickNode) { captureError_ = "missing native picking target"; return false; }
        Vixen::Vulkan::Resources::RenderTargetData pickTarget;
        pickTarget.buffers = {{pickNode->GetOutput(PickIdTargetNodeConfig::ID_IMAGE.index)->GetHandle<VkImage>(),
            VK_NULL_HANDLE, pickNode->GetOutput(PickIdTargetNodeConfig::ID_IMAGE_VIEW.index)->GetHandle<VkImageView>(),
            VK_IMAGE_LAYOUT_GENERAL}};
        pickTarget.format = VK_FORMAT_R32G32_UINT;
        pickTarget.imageUsageFlags = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        pickTarget.extent = extent;
        std::vector<uint8_t> pickingBytes;
        if (!ReadTargetBytesNow(device, &pickTarget, device->queue, device->graphicsQueueIndex,
                                         pickingBytes, captureError_)) return false;
        std::ofstream pickRaw(stem.string() + ".picking.rg32ui", std::ios::binary);
        pickRaw.write(reinterpret_cast<const char*>(pickingBytes.data()), pickingBytes.size());
        auto* jitterResource = historyState->GetOutput(ReconstructionHistoryStateNodeConfig::JITTER.index);
        const auto jitter = jitterResource->GetHandle<glm::vec2>();

        // The pick is the weighted vote over the last jitter cycle at the crosshair texel (the centre of
        // the render-extent pick image); without jitter it is the single current hit, which is the raw
        // centre texel and is not voted.
        auto* provider = dynamic_cast<VoxelSelectionProviderNode*>(graph->GetInstanceByName("voxel_selection_provider"));
        if (!provider || pickingBytes.size() != size_t(pickTarget.extent.width) * pickTarget.extent.height * 8u) {
            captureError_ = "missing voxel selection provider or pick image size mismatch";
            return false;
        }
        uint32_t centre[2];
        std::memcpy(centre, pickingBytes.data() +
            (size_t(pickTarget.extent.height / 2u) * pickTarget.extent.width + pickTarget.extent.width / 2u) * 8u, sizeof(centre));
        const PickVoteResult vote = provider->CrosshairVote();
        const bool jittered = jitter != glm::vec2(0.0f);
        // Every voter agreeing must agree with the newest trace's centre texel (a split vote is a voxel edge).
        const bool pickFailed = jittered ? (!vote.Valid() || (vote.unanimous && vote.sampleCount > 1 && vote.address != centre[0]))
                                         : vote.Valid();
        std::ofstream samplingResult(stem.string() + ".sampling.json");
        samplingResult << "{\"jitter_input_pixels\":[" << jitter.x << ',' << jitter.y
                       << "],\"pick_width\":" << pickTarget.extent.width
                       << ",\"pick_height\":" << pickTarget.extent.height
                       << ",\"pick_vote\":{\"samples\":" << vote.sampleCount << ",\"address\":" << vote.address
                       << ",\"instance\":" << vote.instance << ",\"weight\":" << vote.weight
                       << ",\"unanimous\":" << (vote.unanimous ? "true" : "false")
                       << ",\"centre_address\":" << centre[0] << "}}\n";
        if (pickFailed) {
            captureError_ = "voted crosshair pick disagrees with the pick image: samples=" +
                std::to_string(vote.sampleCount) + " voted=" + std::to_string(vote.address) +
                " centre=" + std::to_string(centre[0]);
            return false;
        }
        if (!pickRaw || !samplingResult ||
            (std::getenv("VIXEN_LOOKDEV_JITTER_PROBE") && jitter == glm::vec2(0.0f))) return false;
        auto* exposure = targetByName("render_path/reconstruction_exposure/exposure");
        std::vector<uint8_t> exposureBytes;
        auto* meter = dynamic_cast<StorageBufferNode*>(graph->GetInstanceByName("exposure_meter_buffer"));
        if (!exposure || exposure->GetExtent().width != 1 || exposure->GetExtent().height != 1 ||
            exposure->GetFormat() != VK_FORMAT_R32_SFLOAT || !meter ||
            !ReadTargetBytesNow(device, exposure, device->queue, device->graphicsQueueIndex,
                                         exposureBytes, captureError_) || exposureBytes.size() != 4) {
            captureError_ = "reconstruction exposure must be a 1x1 R32F image";
            return false;
        }
        void* mappedMeter = meter->MapForReadback(device);
        if (!mappedMeter) {
            captureError_ = "cannot read the whole-frame exposure meter";
            return false;
        }
        float log2Exposure, actualExposure;
        std::memcpy(&log2Exposure, mappedMeter, sizeof(log2Exposure));
        std::memcpy(&actualExposure, exposureBytes.data(), sizeof(actualExposure));
        meter->UnmapReadback(device);
        const float expectedExposure = std::exp2(log2Exposure + scenario.lighting.exposureCompensationEV);
        std::ofstream exposureFile(stem.string() + ".exposure.f32", std::ios::binary);
        exposureFile.write(reinterpret_cast<const char*>(exposureBytes.data()), exposureBytes.size());
        std::ofstream exposureResult(stem.string() + ".exposure.json");
        exposureResult << "{\"exposure\":" << actualExposure << ",\"expected\":" << expectedExposure
                       << ",\"log2Exposure\":" << log2Exposure << ",\"pre_exposure\":1}\n";
        if (!exposureFile || !exposureResult || !std::isfinite(actualExposure) || actualExposure <= 0.0f ||
            std::abs(actualExposure - expectedExposure) > expectedExposure * 2.0e-5f) {
            captureError_ = "reconstruction exposure does not match the scene-linear meter scale";
            return false;
        }
        return true;
    }

    bool ExportLightingReadback(const CaptureScenario& scenario) {
        auto* graph = GetRenderGraph();
        auto* deviceNode = dynamic_cast<Vixen::RenderGraph::DeviceNode*>(
            graph->GetInstanceByName("main_device"));
        auto* records = dynamic_cast<Vixen::RenderGraph::StorageBufferNode*>(
            graph->GetInstanceByName("hit_record_buffer"));
        auto* device = deviceNode ? deviceNode->GetVulkanDevice() : nullptr;
        if (!device || !records || vkDeviceWaitIdle(device->device) != VK_SUCCESS) {
            captureError_ = "could not synchronize look-dev shadow readback";
            return false;
        }
        const auto stem = outputDir_ / std::filesystem::path(scenario.filename).stem();
        void* mapped = nullptr;
        if (!snapshotMemory_ || vkMapMemory(device->device, snapshotMemory_, 0, snapshotSize_, 0, &mapped) != VK_SUCCESS) {
            captureError_ = "could not map look-dev HitRecord buffer";
            return false;
        }
        std::ofstream hits(stem.string() + ".hits.bin", std::ios::binary);
        hits.write(static_cast<const char*>(mapped), static_cast<std::streamsize>(snapshotSize_));
        vkUnmapMemory(device->device, snapshotMemory_);
        std::array<std::byte, sizeof(Vixen::Gpu::LightingConfig)> bytes{};
        if (!hits || !Vixen::RenderGraph::LightingConfigNodeTestAccess::ReadMappedBytes(*lighting_, 0, bytes)) {
            captureError_ = "could not export look-dev lighting buffers";
            return false;
        }
        std::ofstream config(stem.string() + ".lighting.bin", std::ios::binary);
        config.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        if (!config) {
            captureError_ = "could not export look-dev LightingConfig";
            return false;
        }
        auto* meterBuffer = dynamic_cast<Vixen::RenderGraph::StorageBufferNode*>(
            graph->GetInstanceByName("exposure_meter_buffer"));
        void* mappedMeter = meterBuffer ? meterBuffer->MapForReadback(device) : nullptr;
        if (!mappedMeter) {
            captureError_ = "could not export exposure meter";
            return false;
        }
        std::ofstream meter(stem.string() + ".meter.bin", std::ios::binary);
        meter.write(static_cast<const char*>(mappedMeter), sizeof(float));
        meterBuffer->UnmapReadback(device);
        if (!meter) {
            captureError_ = "could not write exposure meter";
            return false;
        }
        auto* cache = dynamic_cast<Vixen::RenderGraph::StorageBufferNode*>(
            graph->GetInstanceByName("light_node_cache"));
        auto* data = cache ? static_cast<const uint32_t*>(cache->MapForReadback(device)) : nullptr;
        if (!data) {
            captureError_ = "could not map light walk observations";
            return false;
        }
        const auto words = cache->GetSizeBytes() / sizeof(uint32_t);
        const uint32_t candidates = data[words-2], limit = data[words-1];
        if (!candidates || limit > candidates ||
            (6ull*candidates+2)*sizeof(uint32_t) + LightNodeCache::fixedBytes > cache->GetSizeBytes()) {
            cache->UnmapReadback(device);
            captureError_ = "missing or invalid light walk observations";
            return false;
        }
        uint32_t walks = 0;
        std::array<double,4> energy{};
        const auto* row = data + words - 2 - 6ull*candidates;
        for (uint32_t i = 0; i < limit; ++i, row += 6) {
            if (!row[0]) continue;
            ++walks;
            for (size_t k = 0; k < energy.size(); ++k)
                energy[k] += std::bit_cast<float>(row[2+k]);
        }
        cache->UnmapReadback(device);
        completedWalks_ = walks;
        bouncedDirectEnergy_ = energy[1];
        cachedEnergy_ = energy[2];
        std::ofstream report(stem.string() + ".walks.json");
        report << std::setprecision(12) << "{\"candidates\":" << candidates
               << ",\"scheduled\":" << limit << ",\"walks\":" << walks
               << ",\"sumLinearLuminance\":{\"sky\":" << energy[0]
               << ",\"bouncedDirect\":" << energy[1] << ",\"cached\":" << energy[2]
               << ",\"sampledEmitter\":" << energy[3] << "}}\n";
        report.close();
        if (!report || !std::all_of(energy.begin(), energy.end(),
                                    [](double e) { return std::isfinite(e) && e >= 0; })) {
            captureError_ = "invalid light walk energy or unwritable report";
            return false;
        }
        std::ofstream scene(stem.string() + ".scene.json");
        const auto recipes = Vixen::App::Lookdev::BuildMaterialRecipes(scenario.lighting);
        scene << std::setprecision(9) << "{\"lightCapacity\":"
              << std::size(Vixen::RenderGraph::LightingConfigSupportRows{}.lights)
              << ",\"exposureOffset\":" << offsetof(Vixen::Gpu::LightingConfig, exposureCompensationEV)
              << ",\"instances\":[";
        const auto* bodyScene = dynamic_cast<Vixen::RenderGraph::BodyOctreeSceneNode*>(
            graph->GetInstanceByName("body_octree_scene"));
        if (!bodyScene) {
            captureError_ = "missing runtime body order for shadow snapshot";
            return false;
        }
        const auto& runtimeInstances = bodyScene->GetInstances();
        for (size_t i = 0; i < runtimeInstances.size(); ++i) {
            if (i) scene << ',';
            const auto recipe = std::find_if(recipes.begin(), recipes.end(), [&](const auto& value) {
                return value.recipeId == runtimeInstances[i].material.recipeId;
            });
            if (recipe == recipes.end()) throw std::runtime_error("unknown runtime recipe in capture");
            scene << "{\"index\":" << i << ",\"material\":" << static_cast<unsigned>(recipe->material)
                  << ",\"recipeId\":" << recipe->recipeId << '}';
        }
        scene << "],\"primitives\":[";
        bool first = true;
        auto primitive = [&](const Vixen::App::Lookdev::Primitive& authored) {
            if (std::none_of(recipes.begin(), recipes.end(), [&](const auto& recipe) {
                    return recipe.material == authored.material;
                })) return;
            const auto value = Vixen::App::Lookdev::PrimitiveForLighting(authored, scenario.lighting);
            if (!first) scene << ',';
            first = false;
            const auto center = Vixen::App::Lookdev::GridToWorld(value.center);
            const auto extent = Vixen::App::Lookdev::GridToWorld(value.extent);
            scene << "{\"group\":" << static_cast<unsigned>(value.group)
                  << ",\"material\":" << static_cast<unsigned>(value.material)
                  << ",\"center\":[" << center.x << ',' << center.y << ',' << center.z
                  << "],\"extent\":[" << extent.x << ',' << extent.y << ',' << extent.z << "]}";
        };
        for (const auto& value : Vixen::App::Lookdev::Primitives()) primitive(value);
        for (const auto& value : Vixen::App::Lookdev::FigureAppendages()) primitive(value);
        scene << "]}\n";
        if (!scene) {
            captureError_ = "could not export look-dev scene metadata";
            return false;
        }
        return true;
    }

    // VIXEN_LOOKDEV_REPLAY_PIXELS="x:y+x:y": replays the camera ray and the analytic shadow rays of
    // each listed pixel on the CPU (Recipe/RecipeMarchReplay.h, the field the GPU walks) and writes
    // <capture>.replay.txt beside the image: the pixel's HitRecord, the replayed march, a dense
    // scan of the field along each shadow ray, and the agreement of the replay with the HitRecords
    // of the surrounding pixels. With VIXEN_LOOKDEV_REPLAY_SUPERSAMPLE it also writes the window
    // around each pixel at 16 x 16 rays per pixel (<capture>.replay-<x>-<y>.pgm). Registry recipes on axis-aligned, uniformly scaled instances.
    bool CheckAndReplayHits(const CaptureScenario& scenario) {
        using Vixen::SVO::Recipe::RecipeMarchExit;
        using Vixen::SVO::Recipe::RecipeMarchReplay;
        using Vixen::SVO::Recipe::RecipeMarchReplayInput;
        auto* graph = GetRenderGraph();
        auto* deviceNode = dynamic_cast<Vixen::RenderGraph::DeviceNode*>(graph->GetInstanceByName("main_device"));
        const auto* bodyScene = dynamic_cast<Vixen::RenderGraph::BodyOctreeSceneNode*>(
            graph->GetInstanceByName("body_octree_scene"));
        auto* device = deviceNode ? deviceNode->GetVulkanDevice() : nullptr;
        if (!device || !bodyScene || !snapshotMemory_ || vkDeviceWaitIdle(device->device) != VK_SUCCESS) {
            captureError_ = "pixel replay needs the device, the body scene and the HitRecord snapshot";
            return false;
        }
        using Record = yeroket::render::FrameHitPayload;
        auto wordAt = [](const Record& record, std::size_t offset) {
            std::uint32_t word = 0;
            std::memcpy(&word, record._pad0 + offset, sizeof(word));
            return word;
        };
        auto flagsOf = [&](const Record& record) { return wordAt(record, 0); };
        auto instanceIndexOf = [&](const Record& record) { return wordAt(record, 4); };
        auto hitDistanceOf = [&](const Record& record) {
            const std::uint32_t bits = wordAt(record, 8);
            return std::bit_cast<float>(bits);
        };
        auto setWordAt = [](Record& record, std::size_t offset, std::uint32_t word) {
            std::memcpy(record._pad0 + offset, &word, sizeof(word));
        };
        auto setHitDistance = [&](Record& record, float distance) {
            setWordAt(record, 8, std::bit_cast<std::uint32_t>(distance));
        };
        auto setFootprint = [](Record& record, float footprint) {
            const std::uint32_t bits = std::bit_cast<std::uint32_t>(footprint);
            std::memcpy(record.normal._pad0, &bits, sizeof(bits));
        };
        auto setPosition = [](Record& record, const glm::vec3& position) {
            record.position.value = {position.x, position.y, position.z};
        };
        auto setNormal = [](Record& record, const glm::vec3& normal) {
            record.normal.value = {normal.x, normal.y, normal.z};
        };
        auto shadowMaskOf = [](const Record& record) {
            std::uint32_t mask = 0;
            std::memcpy(&mask, record._pad2, sizeof(mask));
            return mask;
        };
        auto footprintOf = [](const Record& record) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, record.normal._pad0, sizeof(bits));
            return std::bit_cast<float>(bits);
        };
        auto positionOf = [](const Record& record) {
            return glm::vec3(record.position.value[0], record.position.value[1], record.position.value[2]);
        };
        auto normalOf = [](const Record& record) {
            return glm::vec3(record.normal.value[0], record.normal.value[1], record.normal.value[2]);
        };
        std::vector<Record> records(static_cast<std::size_t>(snapshotSize_ / sizeof(Record)));
        void* mapped = nullptr;
        if (vkMapMemory(device->device, snapshotMemory_, 0, snapshotSize_, 0, &mapped) != VK_SUCCESS) {
            captureError_ = "could not map the HitRecord snapshot for the pixel replay";
            return false;
        }
        std::memcpy(records.data(), mapped, records.size() * sizeof(Record));
        vkUnmapMemory(device->device, snapshotMemory_);

        // Matching pictures can hide the same invalid winner in both frames. The LOD
        // pad top is at y = -1.2 and the sphere and its bumps end at y = -1.
        // The plane halfway across that gap identifies the body independently of its slot.
        if (scenario.lodSwitch) {
            const auto& bodies = bodyScene->GetInstances();
            for (size_t pixel = 0; pixel < records.size(); ++pixel) {
                const auto& record = records[pixel];
                if ((flagsOf(record) & 1u) == 0u) continue;
                const auto index = instanceIndexOf(record);
                const auto normal = normalOf(record);
                const float y = positionOf(record).y;
                const auto expected = y < -1.1f ? kLodFixturePadRecipeId : kLodFixtureRecipeId;
                if (index >= bodies.size() || bodies[index].material.recipeId != expected ||
                    !std::isfinite(y) || !std::isfinite(glm::dot(normal, normal))) {
                    ADD_FAILURE() << scenario.filename << " invalid LOD hit at pixel " << pixel
                                  << " instance=" << index << " normal=(" << normal.x << ','
                                  << normal.y << ',' << normal.z << ')';
                    break;
                }
            }
            if (!std::getenv("VIXEN_LOOKDEV_REPLAY_PIXELS")) return true;
        }

        // The lights are static over a capture; a short capture has not written every ring slot,
        // so take a slot that holds them.
        Vixen::RenderGraph::LightingConfigSupportRows lighting{};
        std::uint32_t activeLightCount = 0;
        std::uint32_t firstActiveLight = static_cast<std::uint32_t>(std::size(lighting.lights));
        for (uint32_t slot = 0; slot < Vixen::RenderGraph::LightingConfigNodeTestAccess::FrameCount(*lighting_); ++slot) {
            Vixen::RenderGraph::LightingConfigSupportRows candidate{};
            if (!Vixen::RenderGraph::LightingConfigNodeTestAccess::ReadSupportRows(*lighting_, slot, candidate)) continue;
            std::uint32_t candidateCount = 0;
            std::uint32_t candidateFirst = static_cast<std::uint32_t>(std::size(candidate.lights));
            for (std::uint32_t i = 0; i < std::size(candidate.lights); ++i) {
                const auto& light = candidate.lights[i];
                if (light.kind == 2U ||
                    (light.radiance[0] == 0.0f && light.radiance[1] == 0.0f && light.radiance[2] == 0.0f)) continue;
                if (candidateFirst == std::size(candidate.lights)) candidateFirst = i;
                ++candidateCount;
            }
            if (candidateCount > activeLightCount) {
                lighting = candidate;
                activeLightCount = candidateCount;
                firstActiveLight = candidateFirst;
            }
        }
        if (activeLightCount == 0U) {
            captureError_ = "no generated Light rows are active for the pixel replay";
            return false;
        }

        const auto& camera = camera_->GetCurrentCameraData();
        const int height = static_cast<int>(std::lround(std::sqrt(static_cast<double>(records.size()) / camera.aspect)));
        const int width = height > 0 ? static_cast<int>(records.size() / static_cast<std::size_t>(height)) : 0;
        if (width <= 0 || static_cast<std::size_t>(width) * static_cast<std::size_t>(height) != records.size()) {
            captureError_ = "the HitRecord count does not match the camera aspect";
            return false;
        }
        // ShadowConfigNode defaults and BuildRenderGraph's secondary cone; printed with the result.
        const float kBiasEpsilon = 0.01f;
        const float kMaxShadowDistance = 1000.0f;
        float secondaryCone = 0.05f;
        if (const char* text = std::getenv("VIXEN_SECONDARY_RAY_SIZE_COEF")) secondaryCone = std::strtof(text, nullptr);
        const float primaryCone = 2.0f * std::tan((glm::radians(camera.fov) / static_cast<float>(height)) * 0.5f);

        const Vixen::SVO::RecipeRegistry& registry = ProceduralRecipes();
        std::vector<std::uint32_t> glyphStream;
        std::string streamError;
        if (!registry.BuildGlyphBakeStream(glyphStream, &streamError)) {
            captureError_ = "pixel replay could not pack the glyph rows: " + streamError;
            return false;
        }
        const auto& instances = bodyScene->GetInstances();

        struct Body {
            const Vixen::SVO::RecipeRegistry::RecipeEntry* entry = nullptr;
            glm::vec3 translation{0.0f};
            float scale = 1.0f;
            std::span<const float> params;
        };
        auto bodyOf = [&](std::uint32_t index, Body& body) {
            if (index >= instances.size()) return false;
            const auto& instance = instances[index];
            const auto& rows = instance.transform.localToWorld.rows;
            if (instance.material.providerKind != 1U || instance.material.recipeId < 2U) return false;
            if (rows[0][1] != 0.0f || rows[0][2] != 0.0f || rows[1][0] != 0.0f || rows[1][2] != 0.0f ||
                rows[2][0] != 0.0f || rows[2][1] != 0.0f || rows[0][0] != rows[1][1] || rows[0][0] != rows[2][2])
                return false;
            body.entry = registry.Get(instance.material.recipeId);
            body.translation = {rows[0][3], rows[1][3], rows[2][3]};
            body.scale = rows[0][0];
            body.params = bodyScene->InstanceInputs(index);
            return body.entry != nullptr;
        };
        auto fieldOf = [&](const Body& body) {
            return [&registry, &glyphStream, body,
                    program = Vixen::SVO::Recipe::DrawnProgram(*body.entry)](glm::vec3 p) {
                return Vixen::SVO::Recipe::evalRecipe(
                    program.data(), static_cast<std::uint32_t>(program.size()), p,
                    body.params, nullptr, &registry, registry.GlyphOutlineBlob(), body.entry->pathInstances, nullptr, 0u, nullptr, 0u,
                    glyphStream);
            };
        };
        auto marchInput = [](const Body& body) {
            RecipeMarchReplayInput in;
            in.boundCenter = body.entry->boundCenter;
            in.boundRadius = body.entry->boundRadius;
            in.relaxation = body.entry->stepRelaxation;
            in.gridDim = body.entry->occupancyGridValues.empty() ? 0u : body.entry->occupancyGridDim;
            in.gridAabbMin = body.entry->occupancyGridAabbMin;
            in.gridCellSize = body.entry->occupancyGridCellSize;
            in.grid = body.entry->occupancyGridValues;
            return in;
        };
        // (x, y) is a position in pixels; a pixel's own ray is at its centre, +0.5.
        auto cameraRay = [&](float x, float y) {
            const float tanHalfFov = std::tan(glm::radians(camera.fov * 0.5f));
            glm::vec2 ndc = glm::vec2(x, y) /
                glm::vec2(static_cast<float>(width), static_cast<float>(height)) * 2.0f - 1.0f;
            ndc.y = -ndc.y;
            return glm::normalize(camera.cameraDir + camera.cameraRight * ndc.x * tanHalfFov * camera.aspect +
                                  camera.cameraUp * ndc.y * tanHalfFov);
        };
        // The camera march of TraceWorld for one registry instance (one instance wins every pixel
        // of these scenes; the replay marches the instance the HitRecord names).
        auto replayPrimaryAt = [&](const Body& body, float x, float y) {
            RecipeMarchReplayInput in = marchInput(body);
            in.ro = (camera.cameraPos - body.translation) / body.scale;
            in.rd = cameraRay(x, y);
            in.pixelAngle = primaryCone;
            return Vixen::SVO::Recipe::ReplayRecipeMarch(in, fieldOf(body));
        };
        auto replayPrimary = [&](const Body& body, int x, int y) {
            return replayPrimaryAt(body, static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f);
        };
        struct ShadowRay {
            bool traced = false;
            float nDotL = 0.0f;
            float bias = 0.0f;
            glm::vec3 originLocal{0.0f};
            glm::vec3 direction{0.0f};
            RecipeMarchReplay march;
            bool occluded = false;
        };
        // ShadowVisibilityWave's analytic phase for one light, from the pixel's own HitRecord.
        auto replayShadow = [&](const Body& body, const Record& record, const yeroket::render::LightGpuFacet& light) {
            ShadowRay ray;
            const glm::vec3 lightVector(light.direction_or_position[0], light.direction_or_position[1],
                                        light.direction_or_position[2]);
            float distanceToLight = 0.0f;
            if (light.kind == 1U) {
                const glm::vec3 toLight = lightVector - positionOf(record);
                distanceToLight = glm::length(toLight);
                ray.direction = distanceToLight > 1e-6f ? toLight / distanceToLight : glm::vec3(0.0f);
            } else {
                ray.direction = glm::normalize(lightVector);
            }
            ray.nDotL = std::max(glm::dot(normalOf(record), ray.direction), 0.0f);
            if (ray.nDotL <= 0.0f) return ray;
            ray.traced = true;
            ray.bias = std::max(kBiasEpsilon, 4.0f * 0.25f * std::max(footprintOf(record), 0.0f));
            const glm::vec3 origin = positionOf(record) + normalOf(record) * ray.bias;
            float tmax = kMaxShadowDistance;
            if (light.kind == 1U) tmax = std::min(tmax, distanceToLight);
            RecipeMarchReplayInput in = marchInput(body);
            ray.originLocal = (origin - body.translation) / body.scale;
            in.ro = ray.originLocal;
            in.rd = ray.direction;
            in.pixelAngle = secondaryCone;
            in.tMin = 0.0f;
            in.tMax = tmax / body.scale;
            in.occlusionOnly = true;
            ray.march = Vixen::SVO::Recipe::ReplayRecipeMarch(in, fieldOf(body));
            const float worldT = ray.march.hitT * body.scale;
            ray.occluded = ray.march.hit && worldT >= 0.0f && worldT <= tmax;
            return ray;
        };
        auto exitName = [](RecipeMarchExit exit) {
            switch (exit) {
                case RecipeMarchExit::BoundMiss: return "bound-miss";
                case RecipeMarchExit::Hit: return "hit";
                case RecipeMarchExit::RefinedHit: return "refined-hit";
                case RecipeMarchExit::LeftInterval: return "left-interval";
                case RecipeMarchExit::StartInside: return "start-inside";
                case RecipeMarchExit::Budget: return "budget";
                case RecipeMarchExit::ClosestHit: return "closest-hit";
                case RecipeMarchExit::Stalled: return "stalled";
            }
            return "?";
        };

        const auto stem = outputDir_ / std::filesystem::path(scenario.filename).stem();
        std::ofstream out(stem.string() + ".replay.txt", std::ios::trunc);
        out << std::setprecision(9);
        out << "image " << width << "x" << height << " camera pos=(" << camera.cameraPos.x << ',' << camera.cameraPos.y
            << ',' << camera.cameraPos.z << ") dir=(" << camera.cameraDir.x << ',' << camera.cameraDir.y << ','
            << camera.cameraDir.z << ") fov=" << camera.fov << " primaryCone=" << primaryCone
            << " secondaryCone=" << secondaryCone << " bias=" << kBiasEpsilon << " lights=" << activeLightCount << '\n';
        for (std::uint32_t i = 0; i < std::size(lighting.lights); ++i) {
            const auto& light = lighting.lights[i];
            if (light.kind == 2U ||
                (light.radiance[0] == 0.0f && light.radiance[1] == 0.0f && light.radiance[2] == 0.0f)) continue;
            const glm::vec3 lightVector(light.direction_or_position[0], light.direction_or_position[1],
                                        light.direction_or_position[2]);
            out << "light " << i << " kind=" << light.kind << " dir_or_pos=(" << lightVector.x << ','
                << lightVector.y << ',' << lightVector.z << ")\n";
        }

        const char* cursor = std::getenv("VIXEN_LOOKDEV_REPLAY_PIXELS");
        while (cursor && *cursor) {
            char* end = nullptr;
            const int px = static_cast<int>(std::strtol(cursor, &end, 10));
            if (end == cursor || *end != ':') break;
            cursor = end + 1;
            const int py = static_cast<int>(std::strtol(cursor, &end, 10));
            if (end == cursor) break;
            cursor = *end == '+' ? end + 1 : end;
            if (px < 0 || py < 0 || px >= width || py >= height) {
                out << "\n=== pixel (" << px << ',' << py << ") outside the image\n";
                continue;
            }
            const Record& record = records[static_cast<std::size_t>(py) * width + px];
            const glm::vec3 worldPosition = positionOf(record);
            const glm::vec3 worldNormal = normalOf(record);
            const std::uint32_t flags = flagsOf(record);
            const std::uint32_t instanceIndex = instanceIndexOf(record);
            out << "\n=== pixel (" << px << ',' << py << ") flags=0x" << std::hex << flags << " word2=0x"
                << wordAt(record, 8) << std::dec << " instance=" << instanceIndex << " hitT=" << hitDistanceOf(record)
                << " footprint=" << footprintOf(record) << "\n  gpu worldPos=(" << worldPosition.x << ','
                << worldPosition.y << ',' << worldPosition.z << ") normal=(" << worldNormal.x << ','
                << worldNormal.y << ',' << worldNormal.z << ")\n";
            Body body;
            if ((flags & 1U) == 0U) {
                // A pixel without a hit: replay the camera ray against every registry instance and
                // say how each march ended (a hole in a solid shows here as a march that left its
                // interval or used its budget).
                for (std::uint32_t index = 0; index < instances.size(); ++index) {
                    Body candidate;
                    if (!bodyOf(index, candidate)) continue;
                    const RecipeMarchReplay missed = replayPrimary(candidate, px, py);
                    out << "  no hit recorded; cpu primary against instance " << index << ": " << exitName(missed.exit)
                        << " steps=" << missed.samples.size() << " interval(local)=[" << missed.tNear << ',' << missed.tEnd
                        << "] bound=(" << candidate.entry->boundCenter.x << ',' << candidate.entry->boundCenter.y << ','
                        << candidate.entry->boundCenter.z << ") r=" << candidate.entry->boundRadius << " grid="
                        << candidate.entry->occupancyGridDim << '\n';
                    const std::size_t from = missed.samples.size() > 12 ? missed.samples.size() - 12 : 0;
                    for (std::size_t i = from; i < missed.samples.size(); ++i)
                        out << "    primary sample " << i << " t(local)=" << missed.samples[i].t << " d=" << missed.samples[i].d
                            << " step=" << missed.samples[i].step << '\n';
                    // The field along the ray, independent of the march.
                    const glm::vec3 origin = (camera.cameraPos - candidate.translation) / candidate.scale;
                    const glm::vec3 direction = cameraRay(static_cast<float>(px) + 0.5f, static_cast<float>(py) + 0.5f);
                    auto field = fieldOf(candidate);
                    double least = 1e30, leastT = 0.0;
                    for (double t = missed.tNear; t <= missed.tEnd; t += 1e-3) {
                        const float d = field(origin + direction * static_cast<float>(t));
                        if (d < least) { least = d; leastT = t; }
                    }
                    out << "    scan: least field value " << least << " at t(local)=" << leastT << '\n';
                }
                continue;
            }
            if (!bodyOf(instanceIndex, body)) {
                out << "  not a registry recipe hit on an axis-aligned uniform instance: no replay\n";
                continue;
            }
            auto field = fieldOf(body);
            const glm::vec3 hitLocal = (worldPosition - body.translation) / body.scale;
            const glm::vec3 gradientAtHit = Vixen::SVO::Recipe::MarchReplayDetail::FieldGradient(field, hitLocal);
            out << "  local hit=(" << hitLocal.x << ',' << hitLocal.y << ',' << hitLocal.z << ") field there="
                << field(hitLocal) << " gradient there=(" << gradientAtHit.x << ',' << gradientAtHit.y << ','
                << gradientAtHit.z << ") length/2h=" << glm::length(gradientAtHit) / 2e-3f << '\n';

            const RecipeMarchReplay primary = replayPrimary(body, px, py);
            const glm::vec3 primaryNormal = glm::length(primary.gradient) > 0.0f
                ? glm::normalize(primary.gradient) : glm::vec3(0.0f);
            out << "  cpu primary: " << exitName(primary.exit) << " steps=" << primary.samples.size() << " hitT(world)="
                << primary.hitT * body.scale << " outsideT(world)=" << primary.outsideT * body.scale << " normal=("
                << primaryNormal.x << ',' << primaryNormal.y << ',' << primaryNormal.z << ") gradient length/2h="
                << glm::length(primary.gradient) / 2e-3f << " retreated=" << primary.gradientRetreated
                << " normal.gpu=" << glm::dot(primaryNormal, worldNormal) << '\n';
            const std::size_t tail = primary.samples.size() > 6 ? primary.samples.size() - 6 : 0;
            for (std::size_t i = tail; i < primary.samples.size(); ++i)
                out << "    primary sample " << i << " t(local)=" << primary.samples[i].t << " d=" << primary.samples[i].d
                    << " step=" << primary.samples[i].step << '\n';

            for (std::uint32_t lightIndex = 0; lightIndex < std::size(lighting.lights); ++lightIndex) {
                const auto& light = lighting.lights[lightIndex];
                if (light.kind == 2U ||
                    (light.radiance[0] == 0.0f && light.radiance[1] == 0.0f && light.radiance[2] == 0.0f)) continue;
                const ShadowRay ray = replayShadow(body, record, lighting.lights[lightIndex]);
                const bool gpuVisible = (shadowMaskOf(record) >> lightIndex) & 1U;
                out << "  light " << lightIndex << ": gpu " << (gpuVisible ? "visible" : "occluded") << ", NdotL=" << ray.nDotL;
                if (!ray.traced) {
                    out << ", not traced (faces away)\n";
                    continue;
                }
                out << ", cpu " << (ray.occluded ? "occluded" : "visible") << " (" << exitName(ray.march.exit)
                    << ", steps=" << ray.march.samples.size() << ", hitT(local)=" << ray.march.hitT << ") bias(world)="
                    << ray.bias << " origin(local)=(" << ray.originLocal.x << ',' << ray.originLocal.y << ','
                    << ray.originLocal.z << ") dir=(" << ray.direction.x << ',' << ray.direction.y << ','
                    << ray.direction.z << ")\n";
                for (std::size_t i = 0; i < ray.march.samples.size() && i < 40; ++i)
                    out << "    shadow sample " << i << " t=" << ray.march.samples[i].t << " d=" << ray.march.samples[i].d
                        << " step=" << ray.march.samples[i].step
                        << (ray.march.samples[i].startSurface ? " start-surface" : "") << '\n';
                // The field along the ray, independent of the march: every stretch below zero.
                const double scanStep = 2.5e-4;
                const double scanEnd = std::min<double>(ray.march.tEnd, 40.0);
                double minimum = 1e30, minimumT = 0.0, runStart = -1.0, runMinimum = 0.0;
                int runs = 0;
                for (double t = 0.0; t <= scanEnd; t += scanStep) {
                    const float d = field(ray.originLocal + ray.direction * static_cast<float>(t));
                    if (t > 4.0 * scanStep && d < minimum) { minimum = d; minimumT = t; }
                    if (d <= 0.0f) {
                        if (runStart < 0.0) { runStart = t; runMinimum = d; }
                        runMinimum = std::min<double>(runMinimum, d);
                    } else if (runStart >= 0.0) {
                        if (runs++ < 12)
                            out << "    scan: inside from t=" << runStart << " to " << t << " (length " << t - runStart
                                << ", deepest " << runMinimum << ")\n";
                        runStart = -1.0;
                    }
                }
                if (runStart >= 0.0)
                    out << "    scan: inside from t=" << runStart << " to the end of the scan (deepest " << runMinimum << ")\n";
                out << "    scan: " << runs << " stretches inside up to t=" << scanEnd << "; least field value after the start "
                    << minimum << " at t=" << minimumT << '\n';
            }

            // The same window at kSub x kSub rays per pixel, as an image: what one ray per pixel
            // samples. Grey = 40 + 215 * NdotL of light 0 where the replayed shadow ray is clear,
            // 40 in shadow or facing away, 0 where the camera ray misses.
            if (std::getenv("VIXEN_LOOKDEV_REPLAY_SUPERSAMPLE")) {
                const int kSub = 16, kRadius = 6, side = (2 * kRadius + 1) * kSub;
                std::vector<unsigned char> grey(static_cast<std::size_t>(side) * side, 0);
                for (int sy = 0; sy < side; ++sy) {
                    for (int sx = 0; sx < side; ++sx) {
                        const float fx = static_cast<float>(px - kRadius) + (static_cast<float>(sx) + 0.5f) / kSub;
                        const float fy = static_cast<float>(py - kRadius) + (static_cast<float>(sy) + 0.5f) / kSub;
                        const RecipeMarchReplay sub = replayPrimaryAt(body, fx, fy);
                        if (!sub.hit) continue;
                        Record subRecord{};
                        const float hitDistance = sub.hitT * body.scale;
                        setHitDistance(subRecord, hitDistance);
                        setPosition(subRecord, camera.cameraPos + cameraRay(fx, fy) * hitDistance);
                        setNormal(subRecord, glm::normalize(sub.gradient));
                        setFootprint(subRecord, hitDistance * primaryCone);
                        const ShadowRay subRay = replayShadow(body, subRecord, lighting.lights[firstActiveLight]);
                        const float lit = subRay.traced && !subRay.occluded ? subRay.nDotL : 0.0f;
                        grey[static_cast<std::size_t>(sy) * side + sx] = static_cast<unsigned char>(40.0f + 215.0f * lit);
                    }
                }
                std::ofstream image(stem.string() + ".replay-" + std::to_string(px) + "-" + std::to_string(py) + ".pgm",
                                    std::ios::binary | std::ios::trunc);
                image << "P5\n" << side << ' ' << side << "\n255\n";
                image.write(reinterpret_cast<const char*>(grey.data()), static_cast<std::streamsize>(grey.size()));
                out << "  supersampled window: " << side << "x" << side << " (" << kSub << " rays per pixel side, radius "
                    << kRadius << " pixels)\n";
            }

            // Agreement of the replay with the capture around the pixel.
            const int radius = 4;
            int compared = 0, hitAgree = 0, shadowCompared = 0, shadowAgree = 0;
            float worstT = 0.0f, worstNormal = 1.0f;
            out << "  neighbourhood (surface of the captured hit: W wall, T/P a +z face above/below this pixel's hit, = at its height; then light 0 as captured and as replayed, V visible, O occluded, - not traced):\n";
            for (int y = py - radius; y <= py + radius; ++y) {
                out << "    ";
                for (int x = px - radius; x <= px + radius; ++x) {
                    if (x < 0 || y < 0 || x >= width || y >= height) { out << " .. "; continue; }
                    const Record& other = records[static_cast<std::size_t>(y) * width + x];
                    Body otherBody;
                    const glm::vec3 otherPosition = positionOf(other);
                    const glm::vec3 otherNormal = normalOf(other);
                    if ((flagsOf(other) & 1U) == 0U || !bodyOf(instanceIndexOf(other), otherBody)) { out << " .. "; continue; }
                    // Surface of the capture hit: W wall (normal across z), else a +z face above (T),
                    // below (P) or at (=) the height of this pixel's hit; ? other.
                    const float otherZ = (otherPosition.z - otherBody.translation.z) / otherBody.scale;
                    const float hitZ = (worldPosition.z - body.translation.z) / body.scale;
                    out << (std::abs(otherNormal.z) < 0.5f ? 'W'
                            : otherNormal.z < 0.9f ? '?' : otherZ > hitZ + 0.5f ? 'T' : otherZ < hitZ - 0.5f ? 'P' : '=');
                    const RecipeMarchReplay otherPrimary = replayPrimary(otherBody, x, y);
                    ++compared;
                    if (otherPrimary.hit) {
                        const float dt = std::abs(otherPrimary.hitT * otherBody.scale - hitDistanceOf(other));
                        const float nn = glm::dot(glm::normalize(otherPrimary.gradient), otherNormal);
                        if (dt < 1e-3f && nn > 0.999f) ++hitAgree;
                        worstT = std::max(worstT, dt);
                        worstNormal = std::min(worstNormal, nn);
                    }
                    const ShadowRay otherRay = activeLightCount > 0U
                        ? replayShadow(otherBody, other, lighting.lights[firstActiveLight]) : ShadowRay{};
                    const char gpuBit = (shadowMaskOf(other) & (1U << firstActiveLight)) ? 'V' : 'O';
                    if (!otherRay.traced) { out << gpuBit << "- "; continue; }
                    ++shadowCompared;
                    const char cpuBit = otherRay.occluded ? 'O' : 'V';
                    if (cpuBit == gpuBit) ++shadowAgree;
                    out << gpuBit << cpuBit << (cpuBit == gpuBit ? ' ' : '!');
                }
                out << '\n';
            }
            out << "  neighbourhood: primary replay within 1e-3 world and 0.999 normal on " << hitAgree << " of " << compared
                << " (worst dt " << worstT << ", worst normal dot " << worstNormal << "); shadow answer equal on "
                << shadowAgree << " of " << shadowCompared << '\n';
        }
        if (!out) {
            captureError_ = "could not write the pixel replay";
            return false;
        }
        return true;
    }

    bool VerifyUploadedExposure(const CaptureScenario& scenario) {
        const std::size_t exposureOffset = offsetof(Vixen::Gpu::LightingConfig, exposureCompensationEV);
        std::ofstream readback(outputDir_ / "lighting-config-readback.txt", std::ios::trunc);
        if (!readback) {
            captureError_ = "could not create LightingConfig readback report";
            return false;
        }

        for (uint32_t frameIndex = 0;
             frameIndex < Vixen::RenderGraph::LightingConfigNodeTestAccess::FrameCount(*lighting_);
             ++frameIndex) {
            std::array<std::byte, sizeof(Vixen::Gpu::LightingConfig)> bytes{};
            if (!Vixen::RenderGraph::LightingConfigNodeTestAccess::ReadMappedBytes(
                    *lighting_, frameIndex, bytes)) {
                captureError_ = "could not read mapped LightingConfig ring slot " +
                    std::to_string(frameIndex);
                return false;
            }

            float uploadedExposureEV = 0.0f;
            std::memcpy(&uploadedExposureEV, bytes.data() + exposureOffset, sizeof(uploadedExposureEV));

            std::ostringstream line;
            line << "frame_slot=" << frameIndex
                 << " offset=" << exposureOffset
                 << " bytes=" << std::hex << std::setfill('0')
                 << std::setw(2) << std::to_integer<unsigned>(bytes[exposureOffset]) << ' '
                 << std::setw(2) << std::to_integer<unsigned>(bytes[exposureOffset + 1]) << ' '
                 << std::setw(2) << std::to_integer<unsigned>(bytes[exposureOffset + 2]) << ' '
                 << std::setw(2) << std::to_integer<unsigned>(bytes[exposureOffset + 3])
                 << std::dec << std::setprecision(9)
                 << " value=" << uploadedExposureEV
                 << " expected=" << scenario.lighting.exposureCompensationEV;
            readback << line.str() << '\n';

            if (uploadedExposureEV != scenario.lighting.exposureCompensationEV) {
                captureError_ = "LightingConfig SSBO exposure readback mismatch: " + line.str();
                return false;
            }
        }
        return true;
    }

    std::filesystem::path outputDir_;
    std::vector<CaptureScenario> scenarios_;
    uint32_t framesPerScenario_ = kDefaultFramesPerScenario;
#if UNDERSET_NATIVE_BENCHMARK
    CaptureClock::time_point processStart_ = CaptureClock::now();
    double buildGraphBeginMs_ = 0.0;
    double buildGraphEndMs_ = 0.0;
    double firstFrameBeginMs_ = 0.0;
    double captureWallMs_ = 0.0;
    std::vector<double> frameWallMs_;
#endif
    Vixen::RenderGraph::CameraNode* camera_ = nullptr;
    Vixen::RenderGraph::LightingConfigNode* lighting_ = nullptr;
    Vixen::App::SceneLook sceneLook_;
    size_t scenarioIndex_ = 0;
    size_t capturedCount_ = 0;
    uint32_t framesInScenario_ = 0;
    bool rowsBeforeAdded_ = false;
    uint32_t movedBodyFrames_ = 0;
    float movedBodyStartX_ = 0.0f;
    bool modulePushChecked_ = false;
    std::string captureError_;
    uint32_t completedWalks_ = 0;
    double bouncedDirectEnergy_ = 0;
    double cachedEnergy_ = 0;
    std::string pickTrace_;
    VkDevice snapshotDevice_ = VK_NULL_HANDLE;
    VkBuffer snapshotBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory snapshotMemory_ = VK_NULL_HANDLE;
    VkDeviceSize snapshotSize_ = 0;
};

using Vixen::App::Test::DecodedPng;
using Vixen::App::Test::DecodePng;
using Vixen::App::Test::ShowsPicture;

bool CaptureSequence(const std::filesystem::path& outputDir,
                     const std::vector<CaptureScenario>& scenarios,
                     uint32_t framesPerScenario,
                     std::string& error) {
    std::error_code ec;
    // The directory is supplied by the CTest runner. Create it if needed, but
    // do not recursively delete caller-owned paths when the test is invoked
    // directly with a custom VIXEN_LOOKDEV_CAPTURE_DIR.
    std::filesystem::create_directories(outputDir, ec);
    if (ec) {
        error = "could not create capture directory: " + outputDir.string() + ": " + ec.message();
        return false;
    }

    // R851.7 (design D10): the capture executable defaults to INFO like the player; per-frame DEBUG
    // logging cost about 31 ms of every capture frame. VIXEN_LOG_LEVEL=DEBUG still overrides.
    Vixen::Log::Logger::ApplyLevelFromEnvironment(Vixen::Log::LogLevel::LOG_INFO);
    // R796: resolve and validate authored recipe inputs before constructing the Vulkan
    // application. Unknown ids, malformed VRC1/VDC1, unsupported opcodes and invalid
    // nested calls therefore fail before the GPU run starts, with the source and repair.
    if (RecipePreviewRequested()) {
        RecipePreviewSceneBundle preflight;
        const char* packRoot = std::getenv("VIXEN_LOOKDEV_PACK_ROOT");
        const auto materialTable = packRoot != nullptr
            ? Vixen::SVO::RuntimeMaterialTable::LoadFromPackRoot(packRoot)
            : Vixen::SVO::RuntimeMaterialTable::Neutral(
                "material table unavailable: VIXEN_LOOKDEV_PACK_ROOT is unset");
        if (!LoadNamedRecipePreview(preflight, error, &materialTable)) return false;
    }

    LookdevCaptureApplication app(outputDir, scenarios, framesPerScenario);
#if UNDERSET_NATIVE_BENCHMARK
    const auto processStart = CaptureClock::now();
    app.SetProcessStart(processStart);
#endif
    const uint32_t frameCount = framesPerScenario * static_cast<uint32_t>(scenarios.size());
    // The final capture is published from frame N, issued by the graph owner on N+1, and
    // retired/read by PostTick on N+2. Keep two drain frames so this witness exercises the
    // asynchronous handoff rather than destroying a still-pending request during teardown.
    const int result = app.Run(RunOptions{.exitAfterFrames = frameCount + 2u});
#if UNDERSET_NATIVE_BENCHMARK
    const double processMs = MsBetween(processStart, CaptureClock::now());
    const double budgetMs = ProcessBudgetMs();
#endif
    app.PrintTimingSummary();
#if UNDERSET_NATIVE_BENCHMARK
    std::printf("[CAPTURE_TIMING] frames_per_angle=%u process_total_ms=%.1f budget_ms=%.0f\n",
        framesPerScenario, processMs, budgetMs);
    std::fflush(stdout);
#endif
    if (result != 0 || app.CapturedCount() != scenarios.size()) {
        error = app.CaptureError().empty()
            ? "application exited before all look-dev captures were written (result=" +
                std::to_string(result) + ", captured=" + std::to_string(app.CapturedCount()) +
                ", expected=" + std::to_string(scenarios.size()) + ")"
            : app.CaptureError();
        return false;
    }
#if UNDERSET_NATIVE_BENCHMARK
    if (processMs > budgetMs) {
        error = "look-dev capture exceeded its runtime budget: " + std::to_string(processMs) +
            " ms > " + std::to_string(budgetMs) + " ms (default scales with VIXEN_WINDOW_WIDTH*HEIGHT; set VIXEN_LOOKDEV_CAPTURE_BUDGET_MS to override)";
        return false;
    }
#endif
    for (const auto& scenario : scenarios) {
        const auto path = outputDir / scenario.filename;
        if (!std::filesystem::exists(path) || std::filesystem::file_size(path, ec) == 0) {
            error = "capture file was not written: " + path.string();
            return false;
        }
        if (!ShowsPicture(path, error)) return false;
    }
    return true;
}

namespace {
// Defined with the other frame measurements below; the stored-SDF capture asserts it after rendering.
bool ValidateVisibleGeometry(const std::filesystem::path& path, std::string& error);
}  // namespace

TEST(LookdevCapture, EditedAndAddedRecipesPublishCurrentShells) {
    using Registry = Vixen::SVO::RecipeRegistry;
    struct EditCapture final : LookdevCaptureApplication {
        using LookdevCaptureApplication::LookdevCaptureApplication;
        bool checked = false;
        std::vector<uint32_t> previousKeys;

        void BuildRenderGraph() override {
            LookdevCaptureApplication::BuildRenderGraph();
            Registry::RecipeEntry row{};
            row.bytecode = LodFixtureInstructions();
            ASSERT_EQ(RegisterProceduralRecipe(kLodFixtureRecipeId, row), Registry::RegisterResult::Ok);
            CheckShells(kLodFixtureRecipeId, 1.f);
            row.bytecode.front().data[3] = 1.1f;
            ASSERT_EQ(ReplaceProceduralRecipe(kLodFixtureRecipeId, row), Registry::RegisterResult::Ok);
            CheckShells(kLodFixtureRecipeId, 1.1f);
        }

        void CheckShells(uint32_t id, float radius) {
            const auto& registry = ProceduralRecipes();
            const auto* keys = registry.ShellVariants(id);
            ASSERT_NE(keys, nullptr) << id;
            ASSERT_FALSE(keys->empty());
            ASSERT_EQ(keys->size(), registry.Get(id)->derivedShells.size());
            if (id == kLodFixtureRecipeId) {
                for (auto key : previousKeys) EXPECT_EQ(registry.Get(key), nullptr);
                previousKeys = *keys;
            }
            for (auto key : *keys) {
                const auto* shell = registry.Get(key);
                ASSERT_NE(shell, nullptr);
                ASSERT_FALSE(shell->bytecode.empty());
                EXPECT_FLOAT_EQ(shell->bytecode.front().data[3], radius);
            }
        }

        bool Render() override {
            if (!checked) {
                Registry::RecipeEntry row{};
                row.bytecode = LodFixtureInstructions();
                row.bytecode.resize(7); // remove the final union
                row.bytecode.front().data[3] = 1.2f;
                EXPECT_EQ(ReplaceProceduralRecipe(kLodFixtureRecipeId, row), Registry::RegisterResult::Ok);
                row.bytecode.front().data[3] = 1.3f;
                EXPECT_EQ(RegisterProceduralRecipe(kLodFixturePadRecipeId, row), Registry::RegisterResult::Ok);
                RecompileProceduralShader();
                FlushProceduralShaderSwap();
                EXPECT_FALSE(IsRecipePicturePending());
                CheckShells(kLodFixtureRecipeId, 1.2f);
                CheckShells(kLodFixturePadRecipeId, 1.3f);
                checked = true;
            }
            return LookdevCaptureApplication::Render();
        }
    };
    const char* directory = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(directory, nullptr);
    std::filesystem::create_directories(directory);
    EditCapture app(directory, BuildScenarios(), 4);
    auto config = app.GetRenderPathConfig();
    config.shellTolerancePx = VulkanGraphApplication::kRealtimeShellTolerancePx;
    app.SetRenderPathConfig(config);
    EXPECT_EQ(app.Run(RunOptions{.exitAfterFrames = 6u}), 0);
    EXPECT_TRUE(app.checked) << app.CaptureError();
}

TEST(LookdevCapture, LightCacheFollowsGrowthAfterGraphConstruction) {
    const char* directory = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(directory, nullptr);
    ASSERT_NE(std::getenv("VIXEN_LOOKDEV_READBACK"), nullptr);
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    ASSERT_FALSE(ec) << ec.message();
    const auto scenarios = BuildScenarios();
    ASSERT_EQ(scenarios.size(), 1u);
    LookdevCaptureApplication app(directory, scenarios, 4);
    app.grownExtent = {641, 361};
    const int result = app.Run(RunOptions{.exitAfterFrames = 6u});
    ASSERT_TRUE(app.CaptureError().empty()) << app.CaptureError();
    ASSERT_EQ(result, 0);
    ASSERT_EQ(app.CapturedCount(), 1u);
    EXPECT_GT(app.CompletedWalks(), 0u);
}

TEST(LookdevCapture, DefaultSessionLaunchesWalks) {
    ASSERT_TRUE(Vixen::RenderGraph::RenderSettingsQualityProfile().empty());
    ASSERT_NE(std::getenv("VIXEN_LOOKDEV_READBACK"), nullptr);
    const char* directory = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(directory, nullptr);
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    ASSERT_FALSE(ec) << ec.message();
    const auto scenarios = BuildScenarios();
    ASSERT_EQ(scenarios.size(), 1u);
    constexpr uint32_t frames = 4;
    LookdevCaptureApplication app(directory, scenarios, frames);
    ASSERT_EQ(app.Run(RunOptions{.exitAfterFrames = frames + 2u}), 0);
    ASSERT_EQ(app.CapturedCount(), 1u) << app.CaptureError();
    EXPECT_GT(app.CompletedWalks(), 0u);
}

// The fixed target funds every candidate in this scene. A valid primary
// and sky can hide a broken secondary material lookup in a picture alone.
TEST(LookdevCapture, SecondarySurfacesReturnDirectAndCachedLight) {
    const char* directory = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(directory, nullptr);
    ASSERT_NE(std::getenv("VIXEN_LOOKDEV_READBACK"), nullptr);
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    ASSERT_FALSE(ec) << ec.message();
    const auto scenarios = BuildScenarios();
    ASSERT_EQ(scenarios.size(), 1u);
    LookdevCaptureApplication app(directory, scenarios, 6);
    ASSERT_EQ(app.Run(RunOptions{.exitAfterFrames = 8u}), 0);
    ASSERT_EQ(app.CapturedCount(), 1u) << app.CaptureError();
    ASSERT_GT(app.CompletedWalks(), 0u);
    EXPECT_GT(app.BouncedDirectEnergy(), 0.);
    EXPECT_GT(app.CachedEnergy(), 0.);
}

TEST(LookdevCapture, TransportPreservesCelShadowHue) {
    const char* directory = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(directory, nullptr);
    ASSERT_NE(std::getenv("VIXEN_LOOKDEV_READBACK"), nullptr);
    const auto scenarios = BuildScenarios();
    ASSERT_EQ(scenarios.size(), 1u);
    std::filesystem::create_directories(directory);
    LookdevCaptureApplication app(directory, scenarios, 6);
    ASSERT_EQ(app.Run(RunOptions{.exitAfterFrames = 8u}), 0);
    ASSERT_EQ(app.CapturedCount(), 1u) << app.CaptureError();
    ASSERT_GT(app.CompletedWalks(), 0u);
    const auto image = DecodePng(std::filesystem::path(directory) / scenarios.front().filename);
    ASSERT_EQ(image.width, 640);
    ASSERT_EQ(image.height, 360);
    ASSERT_EQ(image.rgba.size(), 640u * 360u * 4u);
    // Midday angle zero puts both flat HullAccent faces in the shadow band.
    // The -18 degree shift puts them in the red sector (within 15 degrees
    // of red, halfway to orange). Average interior pixels to tolerate noise.
    // For red dominant RGB, hue in degrees is 60 * (G - B) / chroma.
    for (int y : {225, 150}) {
        int r = 0, g = 0, b = 0;
        for (int x = 315; x <= 325; ++x) {
            const int i = (y * image.width + x) * 4;
            r += image.rgba[i];
            g += image.rgba[i + 1];
            b += image.rgba[i + 2];
        }
        EXPECT_GT(r, g);
        EXPECT_LT(4 * std::abs(g - b), r - std::min(g, b)) << "HullAccent row " << y << " RGB sums " << r << " " << g << " " << b;
    }
}

TEST(LookdevCapture, RendersFourStatesAtFourAnglesDeterministically) {
    const char* outputEnv = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(outputEnv, nullptr) << "CTest must configure the look-dev capture directory";
    const std::filesystem::path outputDir(outputEnv);
    const std::vector<CaptureScenario> scenarios = BuildScenarios();
    const bool slowPan = std::getenv("VIXEN_LOOKDEV_CAPTURE_PAN") != nullptr;
    const bool oneAngleRequested = std::getenv("VIXEN_LOOKDEV_CAPTURE_ANGLE") != nullptr;
    const char* stateList = std::getenv("VIXEN_LOOKDEV_CAPTURE_STATE");
    const size_t requestedStates = stateList
        ? 1u + static_cast<size_t>(std::count(stateList, stateList + std::strlen(stateList), ','))
        : 1u;
    ASSERT_EQ(scenarios.size(), requestedStates * (slowPan ? 24u : (oneAngleRequested ? 1u : 4u)))
        << "CTest must select supported look-dev lighting presets";
    std::string error;
    const uint32_t framesPerScenario = CaptureFramesPerScenario(error);
    ASSERT_NE(framesPerScenario, 0u) << error;
    ASSERT_TRUE(CaptureSequence(outputDir, scenarios, framesPerScenario, error)) << error;
}

// With VIXEN_LOOKDEV_RECIPE_PATH or VIXEN_LOOKDEV_PACK_ROOT + VIXEN_LOOKDEV_RECIPE_ID: capture that one
// recipe into VIXEN_LOOKDEV_CAPTURE_DIR. With only VIXEN_LOOKDEV_PACK_ROOT: capture every recipe the pack
// lists (PackRecipeSource), each into VIXEN_LOOKDEV_CAPTURE_DIR/<recipe stem>.
TEST(LookdevCapture, RendersNamedRecipe) {
    const bool packOnly = std::getenv("VIXEN_LOOKDEV_PACK_ROOT") != nullptr &&
                          std::getenv("VIXEN_LOOKDEV_RECIPE_PATH") == nullptr &&
                          RequestedPackRecipeId().empty();
    ASSERT_TRUE(RecipePreviewRequested() || packOnly)
        << "set VIXEN_LOOKDEV_RECIPE_PATH, or VIXEN_LOOKDEV_PACK_ROOT (optionally with VIXEN_LOOKDEV_RECIPE_ID)";
    const char* outputEnv = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(outputEnv, nullptr) << "CTest must configure the look-dev capture directory";
    const std::vector<CaptureScenario> scenarios = BuildScenarios();
    ASSERT_FALSE(scenarios.empty());
    std::string error;
    const uint32_t framesPerScenario = CaptureFramesPerScenario(error);
    ASSERT_NE(framesPerScenario, 0u) << error;
    if (!packOnly) {
        ASSERT_TRUE(CaptureSequence(std::filesystem::path(outputEnv), scenarios, framesPerScenario, error)) << error;
        return;
    }
    const std::filesystem::path root(std::getenv("VIXEN_LOOKDEV_PACK_ROOT"));
    const char* schemaEnv = std::getenv("VIXEN_LOOKDEV_PACK_SCHEMA");
    const std::filesystem::path schema = schemaEnv && *schemaEnv ? std::filesystem::path(schemaEnv)
                                                                  : root / "schemas.json";
    Vixen::Editor::PackRecipeSource packSource;
    ASSERT_TRUE(packSource.Configure(root.string(), schema.string(), RECIPE_TOOL_PATH, error))
        << "R796 recipe preview failed for pack '" << root.string() << "': " << error;
    const std::vector<Vixen::Editor::PackRecipe> recipes = packSource.Recipes();
    ASSERT_FALSE(recipes.empty()) << "R796 recipe preview failed: pack '" << root.string()
        << "' lists no render_recipe documents; fix: author recipes under its render_recipe asset directory";
    for (const auto& recipe : recipes) {
        SelectedPackRecipeId() = recipe.id;
        const std::string stem = std::filesystem::path(recipe.path).stem().string();
        const bool ok = CaptureSequence(std::filesystem::path(outputEnv) / stem, scenarios, framesPerScenario, error);
        SelectedPackRecipeId().clear();
        ASSERT_TRUE(ok) << recipe.id << ": " << error;
    }
}

TEST(LookdevCapture, UnknownRecipeIdFailsWithR796) {
    if (!std::getenv("VIXEN_LOOKDEV_EXPECT_UNKNOWN_RECIPE")) GTEST_SKIP();
    ASSERT_NE(std::getenv("VIXEN_LOOKDEV_PACK_ROOT"), nullptr)
        << "set VIXEN_LOOKDEV_PACK_ROOT for the PackRecipeSource negative witness";
    ASSERT_NE(std::getenv("VIXEN_LOOKDEV_RECIPE_ID"), nullptr)
        << "set VIXEN_LOOKDEV_RECIPE_ID for the PackRecipeSource negative witness";
    RecipePreviewSceneBundle scene;
    std::string error;
    ASSERT_FALSE(LoadNamedRecipePreview(scene, error));
    EXPECT_NE(error.find("R796"), std::string::npos) << error;
    EXPECT_NE(error.find(std::getenv("VIXEN_LOOKDEV_RECIPE_ID")), std::string::npos) << error;
    std::printf("[R796] %s\n", error.c_str());
}

namespace {

struct GlyphTextEdgeStats {
    std::size_t edgePixels = 0;
    int maxDelta = 0;
};

GlyphTextEdgeStats MeasureGlyphTextEdges(const DecodedPng& image, bool rtlProofPair) {
    GlyphTextEdgeStats stats;
    if (image.width < 3 || image.height < 3 || image.rgba.empty()) return stats;

    const int yBegin = image.height * 38 / 100;
    const int yEnd = image.height * 70 / 100;
    const std::array<std::pair<int, int>, 2> bands = rtlProofPair
        ? std::array<std::pair<int, int>, 2>{
            std::pair{image.width * 12 / 100, image.width * 45 / 100},
            std::pair{image.width * 55 / 100, image.width * 88 / 100}}
        : std::array<std::pair<int, int>, 2>{
            std::pair{image.width * 25 / 100, image.width * 75 / 100},
            std::pair{0, 0}};
    const auto luma = [&](int x, int y) {
        const std::size_t offset = (static_cast<std::size_t>(y) * image.width + x) * 4u;
        return 0.2126f * image.rgba[offset] + 0.7152f * image.rgba[offset + 1] +
               0.0722f * image.rgba[offset + 2];
    };

    for (const auto [xBegin, xEnd] : bands) {
        if (xEnd <= xBegin) continue;
        for (int y = yBegin; y < yEnd; ++y) {
            for (int x = std::max(1, xBegin); x < std::min(image.width - 1, xEnd); ++x) {
                const int horizontal = static_cast<int>(std::abs(luma(x + 1, y) - luma(x - 1, y)));
                const int vertical = static_cast<int>(std::abs(luma(x, y + 1) - luma(x, y - 1)));
                const int delta = std::max(horizontal, vertical);
                stats.maxDelta = std::max(stats.maxDelta, delta);
                if (delta >= 12) ++stats.edgePixels;
            }
        }
    }
    return stats;
}

bool ValidateGlyphTextInvariant(const std::filesystem::path& path, bool rtlProofPair,
                                std::string& error) {
    const DecodedPng image = DecodePng(path);
    if (image.width == 0 || image.height == 0 || image.rgba.empty()) {
        error = "could not decode GlyphSdf capture: " + path.string();
        return false;
    }
    const GlyphTextEdgeStats stats = MeasureGlyphTextEdges(image, rtlProofPair);
    // The plaque's lighting gradient is smooth in this band. A rendered glyph outline
    // contributes hundreds of local high-contrast edge samples; this deliberately checks
    // scene semantics rather than comparing against a captured golden image.
    constexpr std::size_t kMinimumTextEdgePixels = 200;
    if (stats.edgePixels < kMinimumTextEdgePixels || stats.maxDelta < 24) {
        error = "GlyphSdf text invariant failed: edgePixels=" + std::to_string(stats.edgePixels) +
            ", maxDelta=" + std::to_string(stats.maxDelta) + ", capture=" + path.string();
        return false;
    }
    return true;
}

// Counts pixels whose local luma step is a geometry edge. A smooth sky or lighting gradient has none, while a
// visible silhouette contributes a perimeter of them, so a frame of background alone is told apart without
// comparing against a golden image.
std::size_t CountGeometryEdgePixels(const DecodedPng& image) {
    if (image.width < 3 || image.height < 3 || image.rgba.empty()) return 0;
    const auto luma = [&](int x, int y) {
        const std::size_t offset = (static_cast<std::size_t>(y) * image.width + x) * 4u;
        return 0.2126f * image.rgba[offset] + 0.7152f * image.rgba[offset + 1] +
               0.0722f * image.rgba[offset + 2];
    };
    std::size_t edgePixels = 0;
    for (int y = 1; y < image.height - 1; ++y) {
        for (int x = 1; x < image.width - 1; ++x) {
            const float horizontal = std::abs(luma(x + 1, y) - luma(x - 1, y));
            const float vertical = std::abs(luma(x, y + 1) - luma(x, y - 1));
            if (std::max(horizontal, vertical) >= 12.0f) ++edgePixels;
        }
    }
    return edgePixels;
}

bool ValidateVisibleGeometry(const std::filesystem::path& path, std::string& error) {
    const DecodedPng image = DecodePng(path);
    if (image.rgba.empty()) {
        error = "could not decode stored-SDF capture: " + path.string();
        return false;
    }
    constexpr std::size_t kMinimumGeometryEdgePixels = 200;
    const std::size_t edgePixels = CountGeometryEdgePixels(image);
    if (edgePixels < kMinimumGeometryEdgePixels) {
        error = "stored-SDF capture shows no visible geometry (" + std::to_string(edgePixels) +
            " edge pixels, need " + std::to_string(kMinimumGeometryEdgePixels) +
            "): the frame is background only, so the witness is vacuous; check the camera pose "
            "and the scene bounds against " + path.string();
        return false;
    }
    return true;
}

float SrgbToLinear(uint8_t code) {
    const float c = static_cast<float>(code) / 255.0f;
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

struct SaturationStats {
    int maxChannelSpread = 0;      // largest max(R,G,B) - min(R,G,B), in 8-bit codes
    double meanSpread = 0.0;       // mean of that spread, in codes
    double meanLinearLuma = 0.0;
};

SaturationStats MeasureSaturation(const DecodedPng& image) {
    SaturationStats stats;
    const size_t pixelCount = static_cast<size_t>(image.width) * image.height;
    for (size_t i = 0; i < pixelCount; ++i) {
        const uint8_t r = image.rgba[i * 4], g = image.rgba[i * 4 + 1], b = image.rgba[i * 4 + 2];
        const int spread = std::max({r, g, b}) - std::min({r, g, b});
        stats.maxChannelSpread = std::max(stats.maxChannelSpread, spread);
        stats.meanSpread += spread;
        stats.meanLinearLuma += 0.2126 * SrgbToLinear(r) + 0.7152 * SrgbToLinear(g) + 0.0722 * SrgbToLinear(b);
    }
    stats.meanSpread /= static_cast<double>(pixelCount);
    stats.meanLinearLuma /= static_cast<double>(pixelCount);
    return stats;
}

// The tone-map stage scales chroma about the scene luma in LINEAR radiance, then applies the per-channel ACES curve
// (ExposureTonemapReference.comp; ExposureTonemapSystem.comp is the same arithmetic). That preserves SCENE luma, not
// the luma of the displayed frame: the curve is concave, so a grey pixel displays brighter than the same scene luma
// spread over colour. The luma of a saturated capture is therefore predicted from the neutral capture by inverting
// the curve per channel, applying the stage's saturation and re-applying the curve, instead of being asserted equal
// to the neutral frame's luma.
float AcesFitted(float x) {
    return std::clamp((x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f), 0.0f, 1.0f);
}

// Exact inverse of AcesFitted on [0, 1): the root of (2.43t - 2.51)x^2 + (0.59t - 0.03)x + 0.14t = 0 that is >= 0.
float InverseAcesFitted(float t) {
    const double a = 2.43 * t - 2.51, b = 0.59 * t - 0.03, c = 0.14 * t;
    return static_cast<float>((-b - std::sqrt(b * b - 4.0 * a * c)) / (2.0 * a));
}

double DisplayLuma(float r, float g, float b) { return 0.2126 * r + 0.7152 * g + 0.0722 * b; }

struct ModelledLuma {
    double predicted = 0.0;  // mean display-linear luma the stage's arithmetic gives from the neutral frame
    double displayReferred = 0.0;  // the same, had saturation been applied after the curve (display luma preserved)
    double measured = 0.0;   // mean display-linear luma of the captured frame over the same pixels
    size_t pixels = 0;
    size_t totalPixels = 0;
};

// Pixels whose neutral display-linear value is above this sit on the curve's shoulder, where the inverse is
// ill-conditioned (the curve clips at 1.0 and cannot be inverted); they are left out of both means.
constexpr float kInvertibleDisplayLinear = 0.9f;
// Bound on |measured - predicted| / predicted. Measured on ws (AMD 8060S, native Release): 0.03-0.04% with the system
// shader (its dither averages the 8-bit quantisation out) and 0.10-0.39% with the undithered reference shader, the
// same on every run (the frames are bit-identical run to run). The scene-referred and display-referred predictions
// differ by 1.5-1.6% at saturation 0 and 4.3-4.4% at saturation 2 on this frame, so 1% separates the two stage
// orders; the EXPECT_LT on the two distances is the order check that does not depend on this number.
constexpr double kSaturationLumaModelTolerance = 0.01;

ModelledLuma ModelSaturatedLuma(const DecodedPng& neutral, const DecodedPng& frame, float saturation) {
    ModelledLuma out;
    out.totalPixels = static_cast<size_t>(neutral.width) * neutral.height;
    for (size_t i = 0; i < out.totalPixels; ++i) {
        float display[3], radiance[3];
        bool invertible = true;
        for (int channel = 0; channel < 3; ++channel) {
            display[channel] = SrgbToLinear(neutral.rgba[i * 4 + channel]);
            invertible = invertible && display[channel] <= kInvertibleDisplayLinear;
        }
        if (!invertible) continue;
        for (int channel = 0; channel < 3; ++channel) radiance[channel] = InverseAcesFitted(display[channel]);
        const float luma = static_cast<float>(DisplayLuma(radiance[0], radiance[1], radiance[2]));
        float shown[3];
        for (int channel = 0; channel < 3; ++channel) {
            shown[channel] = AcesFitted(std::max(radiance[channel] * saturation + luma * (1.0f - saturation), 0.0f));
        }
        out.predicted += DisplayLuma(shown[0], shown[1], shown[2]);
        const float displayLuma = static_cast<float>(DisplayLuma(display[0], display[1], display[2]));
        float afterCurve[3];
        for (int channel = 0; channel < 3; ++channel) {
            afterCurve[channel] = std::clamp(
                std::max(display[channel] * saturation + displayLuma * (1.0f - saturation), 0.0f), 0.0f, 1.0f);
        }
        out.displayReferred += DisplayLuma(afterCurve[0], afterCurve[1], afterCurve[2]);
        out.measured += DisplayLuma(SrgbToLinear(frame.rgba[i * 4]), SrgbToLinear(frame.rgba[i * 4 + 1]),
                                    SrgbToLinear(frame.rgba[i * 4 + 2]));
        ++out.pixels;
    }
    if (out.pixels > 0) {
        out.predicted /= static_cast<double>(out.pixels);
        out.displayReferred /= static_cast<double>(out.pixels);
        out.measured /= static_cast<double>(out.pixels);
    }
    return out;
}

}  // namespace

// The saturation channel (S1): one midday frame at saturation 1 (the default), 0 and 2, switched live through
// the scene layer of the look resolver. 0 is greyscale, 2 boosts chroma, and luminance is preserved.
TEST(LookdevCapture, SaturationChannel) {
    const char* outputEnv = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(outputEnv, nullptr) << "CTest must configure the look-dev capture directory";
    const std::filesystem::path outputDir(outputEnv);
    const std::vector<CaptureScenario> base = BuildScenarios();
    ASSERT_EQ(base.size(), 1u) << "CTest must select one state and one angle";
    std::vector<CaptureScenario> scenarios;
    for (const float saturation : {1.0f, 0.0f, 2.0f}) {
        CaptureScenario scenario = base.front();
        scenario.saturation = saturation;
        scenario.filename = "saturation-" + std::to_string(static_cast<int>(saturation)) + ".png";
        scenarios.push_back(scenario);
    }
    std::string error;
    const uint32_t framesPerScenario = CaptureFramesPerScenario(error);
    ASSERT_NE(framesPerScenario, 0u) << error;
    ASSERT_TRUE(CaptureSequence(outputDir, scenarios, framesPerScenario, error)) << error;

    const DecodedPng neutral = DecodePng(outputDir / scenarios[0].filename);
    const DecodedPng grey = DecodePng(outputDir / scenarios[1].filename);
    const DecodedPng boosted = DecodePng(outputDir / scenarios[2].filename);
    ASSERT_FALSE(neutral.rgba.empty());
    ASSERT_EQ(grey.rgba.size(), neutral.rgba.size());
    ASSERT_EQ(boosted.rgba.size(), neutral.rgba.size());
    const SaturationStats n = MeasureSaturation(neutral);
    const SaturationStats g = MeasureSaturation(grey);
    const SaturationStats b = MeasureSaturation(boosted);
    std::printf("[SATURATION] spread mean/max sat0=%.3f/%d sat1=%.3f/%d sat2=%.3f/%d; linear luma sat0=%.5f sat1=%.5f sat2=%.5f\n",
        g.meanSpread, g.maxChannelSpread, n.meanSpread, n.maxChannelSpread, b.meanSpread, b.maxChannelSpread,
        g.meanLinearLuma, n.meanLinearLuma, b.meanLinearLuma);
    std::fflush(stdout);

    // The reference shader writes the tone-mapped value as is, so greyscale is exact (1 code of rounding). The system
    // shader adds presentation dither to each channel independently (look-dev declares PresentationMode::Presentation):
    // an offset of up to +-4 codes (ditherStep 8/255 in ExposureTonemapSystem.comp) plus rounding, so two channels of a
    // grey pixel can differ by up to 8 + 1 codes.
    const char* referenceFlag = std::getenv("VIXEN_EXPOSURE_TONEMAP_REFERENCE");
    const bool referenceToneMap = referenceFlag != nullptr && std::string_view(referenceFlag) == "1";
    const int greyscaleSpreadCodes = referenceToneMap ? 1 : 9;
    EXPECT_GT(n.meanSpread, 1.0) << "the neutral frame must carry colour for this test to mean anything";
    EXPECT_LE(g.maxChannelSpread, greyscaleSpreadCodes) << "saturation 0 is greyscale";
    EXPECT_GT(b.meanSpread, n.meanSpread * 1.3) << "saturation 2 boosts chroma";

    // Scene luma is preserved by construction; the displayed luma follows the tone curve (see ModelSaturatedLuma).
    const ModelledLuma greyModel = ModelSaturatedLuma(neutral, grey, 0.0f);
    const ModelledLuma boostedModel = ModelSaturatedLuma(neutral, boosted, 2.0f);
    std::printf("[SATURATION_MODEL] pixels=%zu/%zu sat0 predicted=%.5f measured=%.5f displayReferred=%.5f sat2 predicted=%.5f measured=%.5f displayReferred=%.5f\n",
        greyModel.pixels, greyModel.totalPixels, greyModel.predicted, greyModel.measured, greyModel.displayReferred,
        boostedModel.predicted, boostedModel.measured, boostedModel.displayReferred);
    std::fflush(stdout);
    ASSERT_GT(greyModel.pixels, greyModel.totalPixels / 2) << "too few invertible pixels for the luma model to mean anything";
    EXPECT_LT(std::abs(greyModel.measured - greyModel.predicted), std::abs(greyModel.measured - greyModel.displayReferred))
        << "saturation is applied to scene radiance before the tone curve, not to the displayed frame";
    EXPECT_NEAR(greyModel.measured, greyModel.predicted, greyModel.predicted * kSaturationLumaModelTolerance)
        << "saturation 0 luma follows the tone curve applied to scene-luma-preserved radiance";
    EXPECT_NEAR(boostedModel.measured, boostedModel.predicted, boostedModel.predicted * kSaturationLumaModelTolerance)
        << "saturation 2 luma follows the tone curve applied to scene-luma-preserved radiance";
}

TEST(LookdevCapture, RendersExposureRoomAcceptance) {
    const ExposureRoomMode mode = RequestedExposureRoom();
    ASSERT_NE(mode, ExposureRoomMode::Off) << "CTest must set VIXEN_LOOKDEV_EXPOSURE_ROOM=door|window|walk";
    const char* outputEnv = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(outputEnv, nullptr) << "CTest must configure the look-dev capture directory";
    const std::vector<CaptureScenario> scenarios = BuildScenarios();
    ASSERT_FALSE(scenarios.empty());
    std::string error;
    const uint32_t framesPerScenario = CaptureFramesPerScenario(error);
    ASSERT_NE(framesPerScenario, 0u) << error;
    if (mode == ExposureRoomMode::Walk) {
        // Each walk capture must land on its 0.5 s mark of simulated time.
        ASSERT_NEAR(static_cast<float>(framesPerScenario) * CaptureStepSeconds(), kRoomWalkCaptureSeconds, 1.0e-4f)
            << "set VIXEN_LOOKDEV_CAPTURE_FRAMES * VIXEN_HDR_EXPOSURE_DT to 0.5 s";
    }
    ASSERT_TRUE(CaptureSequence(std::filesystem::path(outputEnv), scenarios, framesPerScenario, error)) << error;
}

TEST(LookdevCaptureGeometryEdges, UniformFrameHasNoEdgesAndSphereDoes) {
    DecodedPng frame;
    frame.width = 128;
    frame.height = 128;
    frame.rgba.assign(static_cast<std::size_t>(frame.width) * frame.height * 4u, 90);
    EXPECT_EQ(CountGeometryEdgePixels(frame), 0u) << "a uniform background carries no edges";

    for (int y = 0; y < frame.height; ++y) {
        for (int x = 0; x < frame.width; ++x) {
            const int dx = x - 64, dy = y - 64;
            if (dx * dx + dy * dy < 30 * 30) {
                const std::size_t offset = (static_cast<std::size_t>(y) * frame.width + x) * 4u;
                frame.rgba[offset] = frame.rgba[offset + 1] = frame.rgba[offset + 2] = 200;
            }
        }
    }
    EXPECT_GT(CountGeometryEdgePixels(frame), 200u) << "a lit sphere silhouette is a perimeter of edges";
}

TEST(LookdevCaptureGeometryEdges, BlackAndFlatFramesAreNotPictures) {
    DecodedPng frame{128, 128, std::vector<uint8_t>(128u * 128u * 4u, 0)};
    EXPECT_EQ(Vixen::App::Test::CountPicturePixels(frame), 0u) << "a black frame";
    frame.rgba.assign(frame.rgba.size(), 90);
    EXPECT_EQ(Vixen::App::Test::CountPicturePixels(frame), 0u) << "a flat frame";
    for (std::size_t i = 0; i < 400u; ++i) frame.rgba[i * 4u] = 200;
    EXPECT_EQ(Vixen::App::Test::CountPicturePixels(frame), 400u) << "the pixels that stand out";
}

TEST(LookdevCapture, RendersGlyphSdfLocalizedSign) {
    ASSERT_NE(std::getenv("VIXEN_GLYPHSDF_SCENE"), nullptr)
        << "CTest must enable the fixed-bucket localized sign scene";
    ASSERT_NE(std::getenv("VIXEN_GLYPHSDF_VARIANT"), nullptr)
        << "CTest must select one Latin or qps-rtl carve/emboss variant";
    ASSERT_EQ(std::getenv("VIXEN_GLYPHSDF_COMPARE"), nullptr)
        << "use the analytic-vs-voxel capture test for the split comparison frame";
    const char* outputEnv = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(outputEnv, nullptr) << "CTest must configure the glyph look-dev capture directory";
    const std::filesystem::path outputDir(outputEnv);
    const std::vector<CaptureScenario> scenarios = BuildScenarios();
    ASSERT_EQ(scenarios.size(), 1U);
    std::string error;
    const uint32_t framesPerScenario = CaptureFramesPerScenario(error);
    ASSERT_NE(framesPerScenario, 0u) << error;
    ASSERT_TRUE(CaptureSequence(outputDir, scenarios, framesPerScenario, error)) << error;
    // The invariant expects readable glyphs at the framed distance: not a far view, not a shell.
    if (std::getenv("VIXEN_GLYPHSDF_TEXT_INVARIANT") && !std::getenv("VIXEN_LOOKDEV_CAPTURE_DISTANCE_SCALE") &&
        !std::getenv("VIXEN_RECIPE_FORCE_SHELL_LEVEL")) {
        ASSERT_TRUE(ValidateGlyphTextInvariant(
            outputDir / scenarios.front().filename, std::getenv("VIXEN_GLYPHSDF_RTL_PROOF") != nullptr, error))
            << error;
    }
    if (VIXEN_DIAGNOSTIC_ENV("VIXEN_GPU_SUBMIT_GUARD")) {
        // Row 106: this scene lost the device (Windows TDR) when its per-pixel glyph walk ran every
        // segment of every merged row. Every measured submission must stay under the guard, a quarter
        // of the native watchdog, so a return of unbounded per-invocation work fails here first.
        using Vixen::RenderGraph::GPUPerformanceLogger;
        const GPUPerformanceLogger::MeasuredSubmission worst = GPUPerformanceLogger::WorstSubmission();
        std::printf("[GPU_SUBMIT_GUARD] worst pass=%s gpu_ms=%.3f guard_ms=%.0f\n", worst.pass.c_str(),
                    worst.gpuMs, GPUPerformanceLogger::kSubmitGuardMs);
        std::fflush(stdout);
        ASSERT_GT(worst.gpuMs, 0.0)
            << "no GPU submission was measured; the guard needs frames past the timestamp ring "
               "(set VIXEN_LOOKDEV_CAPTURE_FRAMES to at least 6)";
        ASSERT_LT(worst.gpuMs, GPUPerformanceLogger::kSubmitGuardMs)
            << "pass '" << worst.pass << "' measured " << worst.gpuMs << " ms in one submission";
    }
}

TEST(LookdevCapture, RendersGlyphSdfAnalyticVsVoxel) {
    ASSERT_NE(std::getenv("VIXEN_GLYPHSDF_SCENE"), nullptr)
        << "CTest must enable the fixed-bucket localized sign scene";
    ASSERT_NE(std::getenv("VIXEN_GLYPHSDF_COMPARE"), nullptr)
        << "CTest must request the analytic-vs-voxel split frame";
    const char* outputEnv = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(outputEnv, nullptr) << "CTest must configure the glyph comparison directory";
    const std::filesystem::path outputDir(outputEnv);
    const std::vector<CaptureScenario> scenarios = BuildScenarios();
    ASSERT_EQ(scenarios.size(), 1U);
    std::string error;
    const uint32_t framesPerScenario = CaptureFramesPerScenario(error);
    ASSERT_NE(framesPerScenario, 0u) << error;
    ASSERT_TRUE(CaptureSequence(outputDir, scenarios, framesPerScenario, error)) << error;
}

// R860 RL0 witness 2 (R892.27 "we don't want pops to be visible"): the frames either side of the
// fixture's band switch differ by no more than 8 levels in any channel. A larger difference is a
// defect to fix (tighten the tolerance, fold colour), never a threshold to raise. Both frames of a
// pair share the camera; the switch pair moves only the threshold across the pose's q, and the
// control pair (the same table twice) must be byte-identical.
TEST(LookdevCapture, LodBandSwitchIsInvisible) {
    ASSERT_TRUE(LodSwitchRequested()) << "CTest must set VIXEN_LOOKDEV_LOD_SWITCH";
    const char* outputEnv = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(outputEnv, nullptr) << "CTest must configure the LOD switch capture directory";
    const std::filesystem::path outputDir(outputEnv);
    const std::vector<CaptureScenario> scenarios = BuildScenarios();
    ASSERT_EQ(scenarios.size(), 6U);
    std::string error;
    const uint32_t framesPerScenario = CaptureFramesPerScenario(error);
    ASSERT_NE(framesPerScenario, 0u) << error;
    ASSERT_TRUE(CaptureSequence(outputDir, scenarios, framesPerScenario, error)) << error;
    constexpr int kInvisibleLevels = 8;
    for (const std::string pair : {"switch", "control", "reveal"}) {
        const DecodedPng before = DecodePng(outputDir / ("lod-" + pair + "-before.png"));
        const DecodedPng after = DecodePng(outputDir / ("lod-" + pair + "-after.png"));
        ASSERT_FALSE(before.rgba.empty() || after.rgba.empty()) << pair << ": capture missing";
        ASSERT_EQ(before.rgba.size(), after.rgba.size()) << pair;
        int maxDelta = 0;
        std::size_t changed = 0;
        std::size_t visible = 0;
        std::vector<uint8_t> diff(before.rgba.size(), 255u);
        for (std::size_t pixel = 0; pixel < before.rgba.size() / 4u; ++pixel) {
            int delta = 0;
            for (std::size_t channel = 0; channel < 3u; ++channel)
                delta = std::max(delta, std::abs(int(before.rgba[pixel * 4 + channel]) -
                                                 int(after.rgba[pixel * 4 + channel])));
            maxDelta = std::max(maxDelta, delta);
            changed += delta > 0 ? 1u : 0u;
            visible += delta > kInvisibleLevels ? 1u : 0u;
            // Review image: black where equal, amplified x16 elsewhere, red above the threshold.
            const uint8_t level = static_cast<uint8_t>(std::min(255, delta * 16));
            diff[pixel * 4 + 0] = delta > kInvisibleLevels ? 255u : level;
            diff[pixel * 4 + 1] = delta > kInvisibleLevels ? 0u : level;
            diff[pixel * 4 + 2] = delta > kInvisibleLevels ? 0u : level;
        }
        stbi_write_png((outputDir / ("lod-" + pair + "-diff-x16.png")).string().c_str(), before.width,
                       before.height, 4, diff.data(), before.width * 4);
        std::printf("[LOD_SWITCH_PAIR] pair=%s max_delta=%d changed_pixels=%zu above_%d=%zu\n", pair.c_str(),
                    maxDelta, changed, kInvisibleLevels, visible);
        std::fflush(stdout);
        if (pair == "reveal") continue;  // review only: full vs shell well inside the shell's band
        EXPECT_LE(maxDelta, pair == "control" ? 0 : kInvisibleLevels) << pair << ": the band switch is visible ("
            << visible << " pixels above " << kInvisibleLevels << " levels); see lod-" << pair << "-diff-x16.png";
    }
}

// opus-rl0 STOP 2 (i): CPU march replay of the load scenario's swapped-in hull (0x4c4f4144). The
// swap registers the Hull recipe with its first primitive's half extents scaled by 0.85 after the
// graph compiled. The vx11 references of the recipe-swap leg show only the red accent plates where
// that hull stands; with the occupancy grid published at the swap the GPU draws a white box. This
// replays the recipe's own march (RecipeMarchReplay, the 1:1 mirror of QueryVisibility)
// with the recipe's own grid and with no grid, on a 3/4 view, and writes both images: if the hull
// body is solid there, the white box is right and the references lost the body.
TEST(RecipeSwapReplay, SwappedInHullHasASolidBody) {
    const char* outputEnv = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    if (outputEnv == nullptr) GTEST_SKIP() << "set VIXEN_LOOKDEV_CAPTURE_DIR for the replay images";
    std::filesystem::create_directories(outputEnv);
    const auto& presets = Vixen::App::Lookdev::LightingPresets();
    const auto recipes = Vixen::App::Lookdev::BuildMaterialRecipes(presets.front());
    const auto hull = std::find_if(recipes.begin(), recipes.end(), [](const auto& recipe) {
        return recipe.material == Vixen::App::Lookdev::Material::Hull;
    });
    ASSERT_NE(hull, recipes.end());
    for (const bool swapped : {false, true}) {
        Vixen::SVO::RecipeRegistry::RecipeEntry entry = hull->entry;
        if (swapped)  // test_load_scenario.cpp SwapInRecipe
            for (int axis = 0; axis < 3; ++axis) entry.bytecode.front().data[axis] *= 0.85f;
        // The application's registration analysis (VulkanGraphApplicationRecipes.cpp AnalyzeEntry).
        Vixen::SVO::Recipe::RecipeRegistrationOptions options;
        options.preferDerivedBound = entry.boundRadius > 0.0f;
        options.occupancy = true;
        (void)Vixen::SVO::Recipe::AnalyzeRecipeRegistration(entry, 24.0f, 0.9f, 64u, 16u, options);
        ASSERT_GT(entry.boundRadius, 0.0f);
        const glm::vec3 center = entry.boundCenter;
        const glm::vec3 eye = center + glm::normalize(glm::vec3(0.8f, 0.5f, 1.0f)) * (entry.boundRadius * 2.6f);
        const glm::vec3 forward = glm::normalize(center - eye);
        const glm::vec3 right = glm::normalize(glm::cross(forward, glm::vec3(0.0f, 1.0f, 0.0f)));
        const glm::vec3 up = glm::cross(right, forward);
        constexpr int kWidth = 160, kHeight = 120;
        const float tanHalfFov = std::tan(glm::radians(22.5f));
        const auto program = Vixen::SVO::Recipe::DrawnProgram(entry);
        for (const bool withGrid : {true, false}) {
            std::vector<uint8_t> rgba(static_cast<size_t>(kWidth) * kHeight * 4u, 0u);
            std::size_t hits = 0;
            for (int y = 0; y < kHeight; ++y) {
                for (int x = 0; x < kWidth; ++x) {
                    Vixen::SVO::Recipe::RecipeMarchReplayInput in;
                    in.boundCenter = entry.boundCenter;
                    in.boundRadius = entry.boundRadius;
                    in.relaxation = entry.stepRelaxation;
                    if (withGrid && !entry.occupancyGridValues.empty()) {
                        in.gridDim = entry.occupancyGridDim;
                        in.gridAabbMin = entry.occupancyGridAabbMin;
                        in.gridCellSize = entry.occupancyGridCellSize;
                        in.grid = entry.occupancyGridValues;
                    }
                    const float nx = ((static_cast<float>(x) + 0.5f) / kWidth * 2.0f - 1.0f) * tanHalfFov *
                        (static_cast<float>(kWidth) / kHeight);
                    const float ny = -((static_cast<float>(y) + 0.5f) / kHeight * 2.0f - 1.0f) * tanHalfFov;
                    in.ro = eye;
                    in.rd = glm::normalize(forward + right * nx + up * ny);
                    in.pixelAngle = 2.0f * tanHalfFov / kHeight;
                    const auto march = Vixen::SVO::Recipe::ReplayRecipeMarch(in, [&](glm::vec3 p) {
                        return Vixen::SVO::Recipe::evalRecipe(program.data(),
                            static_cast<std::uint32_t>(program.size()), p);
                    });
                    uint8_t* pixel = &rgba[(static_cast<size_t>(y) * kWidth + x) * 4u];
                    pixel[3] = 255u;
                    if (!march.hit) { pixel[0] = 30u; pixel[1] = 30u; pixel[2] = 70u; continue; }
                    ++hits;
                    const glm::vec3 n = glm::length(march.gradient) > 0.0f ? glm::normalize(march.gradient)
                                                                           : -in.rd;
                    const float shade = 0.25f + 0.75f * std::max(0.0f, glm::dot(n, glm::normalize(glm::vec3(0.4f, 1.0f, 0.6f))));
                    pixel[0] = pixel[1] = pixel[2] = static_cast<uint8_t>(std::min(255.0f, 230.0f * shade));
                }
            }
            const std::string name = std::string(swapped ? "swapped" : "original") + "-hull-" +
                (withGrid ? "own-grid" : "no-grid") + ".png";
            EXPECT_TRUE(stbi_write_png((std::filesystem::path(outputEnv) / name).string().c_str(), kWidth, kHeight, 4,
                           rgba.data(), kWidth * 4)) << name;
            std::printf("[RECIPE_SWAP_REPLAY] %s hits=%zu of %d bound_radius=%.6g grid_dim=%u\n", name.c_str(),
                        hits, kWidth * kHeight, static_cast<double>(entry.boundRadius), entry.occupancyGridDim);
            std::fflush(stdout);
            EXPECT_GT(hits, static_cast<std::size_t>(kWidth * kHeight / 20)) << name << ": the hull body is missing";
        }
    }
}

TEST(LookdevCapture, RendersSdfFilterNonText) {
    ASSERT_NE(std::getenv("VIXEN_SDF_FILTER_NON_TEXT"), nullptr)
        << "CTest must enable the analytic and stored SDF sphere pair";
    ASSERT_EQ(std::getenv("VIXEN_GLYPHSDF_SCENE"), nullptr)
        << "the distance-filter witness is a non-text recipe";
    const char* outputEnv = std::getenv("VIXEN_LOOKDEV_CAPTURE_DIR");
    ASSERT_NE(outputEnv, nullptr) << "CTest must configure the non-text SDF capture directory";
    const std::filesystem::path outputDir(outputEnv);
    const std::vector<CaptureScenario> scenarios = BuildScenarios();
    ASSERT_EQ(scenarios.size(), 1U);
    std::string error;
    const uint32_t framesPerScenario = CaptureFramesPerScenario(error);
    ASSERT_NE(framesPerScenario, 0u) << error;
    ASSERT_TRUE(CaptureSequence(outputDir, scenarios, framesPerScenario, error)) << error;
    // T-4918: a stored-SDF capture once passed with a uniform-background frame, which proved nothing.
    ASSERT_TRUE(ValidateVisibleGeometry(outputDir / scenarios.front().filename, error)) << error;
}

} // namespace

int main(int argc, char** argv) {
    // R859: a capture refuses a settings record it cannot fully resolve (strict), so the image always
    // names the settings it was rendered with.
    {
        std::string settingsError;
        if (!Vixen::RenderGraph::ConsumeRenderSettingsArgument(argc, argv, /*strict=*/true, settingsError)) {
            std::cerr << settingsError << std::endl;
            return 2;
        }
        const std::string profile(Vixen::RenderGraph::RenderSettingsQualityProfile());
        std::cout << "[lookdev] render quality profile "
                  << (profile.empty() ? "<defaults>" : profile) << std::endl;
        std::cout << "[lookdev] render settings hash "
                  << Vixen::RenderGraph::RenderSettingsHash(Vixen::RenderGraph::ActiveRenderSettings()) << std::endl;
    }
    int forwardedArgc = 1;
    for (int index = 1; index < argc; ++index) {
        const std::string argument(argv[index]);
        if (argument.starts_with("--render-scale=")) {
            gRenderPathConfig.renderScale = std::stof(argument.substr(15));
        } else if (argument.starts_with("--shell-tolerance-px=")) {
            gRenderPathConfig.shellTolerancePx = std::stof(argument.substr(21));
        } else if (argument == "--upscaler=none") {
            gRenderPathConfig.upscaler = VulkanGraphApplication::UpscalerKind::None;
        } else if (argument == "--upscaler=linear") {
            gRenderPathConfig.upscaler = VulkanGraphApplication::UpscalerKind::Linear;
        } else if (argument == "--upscaler=fsr1") {
            gRenderPathConfig.upscaler = VulkanGraphApplication::UpscalerKind::Fsr1;
        } else if (argument == "--upscaler=fsr3") {
            gRenderPathConfig.upscaler = VulkanGraphApplication::UpscalerKind::Fsr3;
        } else {
            argv[forwardedArgc++] = argv[index];
        }
    }
    argc = forwardedArgc;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
