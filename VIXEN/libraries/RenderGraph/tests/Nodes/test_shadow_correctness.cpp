/**
 * @file test_shadow_correctness.cpp
 * @brief Sampled Lighting Inc1 M4 gate: exercises the REAL TraceWorldShadow via a real
 *        dispatch of the BodyInstanceRayMarch.comp -> ShadowVisibilityWave.comp ->
 *        SpatialReuseShade.comp chain against a known scene + known directional light, and
 *        asserts a pixel's occlusion state (as read from the shaded colour output) matches
 *        an independent CPU-traced reference shadow ray. This closes
 *        M2's deferred "GLSL traversal agrees with reference" gap: M2 only proved
 *        TraceWorldShadow returns SOME bool via a CPU mirror function; this test proves
 *        the GLSL shader itself (compiled, dispatched, real GPU/lavapipe) produces the
 *        correct SHADOWED/LIT classification for real geometry.
 *
 * Scene (all Procedural-provider spheres — traceProceduralBody, no octree needed):
 *   - occluder: a sphere placed directly between the "target" surface point and the light.
 *   - target:   a flat-ish sphere whose near-side surface point (facing the camera) is
 *               occluded from the light by `occluder`.
 *   - litControl: a second target-like sphere with NO occluder between it and the light —
 *                 must render LIT even with shadows enabled (proves the test isn't just
 *                 measuring "shadows make everything darker").
 *
 * Reference: an independent CPU ray-vs-sphere occlusion test (NOT calling into any VIXEN
 * traversal code — a from-scratch analytic sphere intersection), mirroring the
 * gpu-shader-debug convention (test_traceworld_mirror.cpp's own CPU mirror) but checked
 * against the REAL shader's pixel output this time, not another CPU mirror.
 *
 * Reuses the real-shader dispatch pattern from test_body_instance_occlusion_reject.cpp /
 * test_hitrecord_readback.cpp, extended with the production visibility-wave and shading
 * bindings for LightingConfig, HitRecord, and ShadowConfig.
 *
 * Run: ./test_shadow_correctness
 */

#include "Headers.h"
#include "Generated/PrevCameraConfig.g.h"
#include <gtest/gtest.h>
#include "merged/BodyInstanceRayMarch-SDI.g.h"
#include "merged/SpatialReuseShade-SDI.layout.g.h"

#include "Core/NodeContext.h"
#include "Data/Core/CompileTimeResourceSystem.h"
#include "Data/InputState.h"
#include "Data/Nodes/FrameSyncNodeConfig.h"
#include "Data/Nodes/VoxelSelectionProviderNodeConfig.h"
#include "Nodes/VoxelSelectionProviderNode.h"
#include "VulkanDevice.h"

#include "ShellOctreeGpu.h"   // Vixen::SVO::BodyInstanceGpu
#include "RenderGraphHeavyTestFixtures.h"
#include "TestVulkanDeviceShell.h"
#include "Generated/LightingConfig.g.h"
#include "Generated/RenderSystems.g.h"
#include "Recipe/UberShaderSplice.h"
#include <sstream>
#include "ShaderBundleBuilder.h"  // shading and visibility-wave shaders compiled at test runtime
#include "SPIRVReflection.h"    // descriptor layouts come from the SPIR-V itself, not hand tables

#include <vulkan/vulkan.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>
#include <glm/gtc/quaternion.hpp>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <vector>

using namespace Vixen::RenderGraph;
using Vixen::Vulkan::Resources::VulkanDevice;

#ifndef GLSL_RAYMARCH_SPV
#error "GLSL_RAYMARCH_SPV (path to compiled BodyInstanceRayMarch.spv) must be defined by CMake"
#endif

#ifndef VIXEN_SHADER_SOURCE_DIR
#error "VIXEN_SHADER_SOURCE_DIR (shaders/ tree, for shading/wave #includes) must be defined by CMake"
#endif

// ---------------------------------------------------------------------------
// ROOT CAUSE (2026-09-01): Sampled Lighting Inc3 M1 (KI-018, 784adff7) moved shading out of
// BodyInstanceRayMarch.comp -- "no image writes (imageSize() call only)" per that shader's own
// binding-0 comment -- and Inc3 M5 (747e156c) split the shading shader into DirectLighting.comp
// (pure reservoir-buffer producer, no image writes) and SpatialReuseShade.comp (the actual
// outputImage writer). W1b (6a8500a2) then made ShadowVisibilityWave.comp the producer of the
// analytic visibility bits consumed by SpatialReuseShade.comp. The test had been updated for
// the M1/M5 output path but still dispatched only march -> shade, so march's zero-initialized
// HitRecordBuffer.shadowVisibility made every shadow-enabled light appear occluded: both target and
// litControl became ambient-only (luma 11), while shadows-disabled bypassed the mask (luma 75).
// Fix: dispatch the complete current production chain -- march -> ShadowVisibilityWave ->
// SpatialReuseShade -- with barriers around the read/write HitRecordBuffer transitions.
// reservoirEnabled/probeGridEnabled stay 0 (both shaders' own byte-identity escape hatches),
// so SpatialReuseShade.comp's shading reduces to computeLightingWithShadows(...), the same
// analytic term this test was always meant to exercise, unwrapped from ReSTIR/DDGI.
// ---------------------------------------------------------------------------

namespace {

// The shading block includes the optional indirect-lighting tail. Its common
// prefix also satisfies march and visibility; zero initialization disables it.
using PushConstants = ::ShaderInterface::SpatialReuseShade::PushBlock;

// Use the same generated upload type as the runtime; reflection parity is
// checked separately against the shipped GLSL layout.
using LightingConfigCpu = Vixen::Gpu::LightingConfig;

// Host-side mirror of Generated/ShadowConfig.g.h (Sampled Lighting Inc1 M4).
struct ShadowConfigCpu {
    uint32_t enabled;
    uint32_t raysPerLight;
    float maxShadowDistance;
    float biasEpsilon;
};
static_assert(sizeof(ShadowConfigCpu) == 16, "ShadowConfigCpu std430 mirror size");

// Host-side mirrors of the additional Generated/*.g.h structs SpatialReuseShade.comp binds
// (bindings 19/20/22/23/24/25/26/27/31/34, see BuildRenderGraph.cpp's spatialReuseGatherer
// wiring) that BodyInstanceRayMarch.comp's own dispatch never needed. All disabled/zeroed --
// reservoirEnabled==0 and probeGridEnabled==0 are each shader's own byte-identity escape hatch
// (see DirectLighting.comp / SpatialReuseShade.comp main()), so this test exercises exactly
// computeLightingWithShadows(...), nothing ReSTIR/DDGI adds. Declared here, alongside
// PushConstants/LightingConfigCpu/ShadowConfigCpu above, because ShadowCorrectnessTest::
// RenderSceneShaded is a MEMBER FUNCTION using these types, and a class body compiles before
// anything declared textually after it -- these must precede `class ShadowCorrectnessTest`.
struct AccumulationConfigCpu {
    uint32_t enabled;
    float alpha;
    uint32_t maxFrames;
    uint32_t resetOnMotion;
    uint32_t reprojectionEnabled;
};
static_assert(sizeof(AccumulationConfigCpu) == 20, "AccumulationConfigCpu std430 mirror size");

using PrevCameraConfigCpu = Vixen::Gpu::PrevCameraConfig;
static_assert(sizeof(PrevCameraConfigCpu) == 96);

struct ReservoirConfigCpu {
    uint32_t reservoirEnabled;
    uint32_t candidateCount;
    float spatialRadius;
    uint32_t spatialCount;
    uint32_t temporalCap;
    uint32_t biasedModeEnabled;
    float lightTreeCutThreshold;
    uint32_t frameParity;
};
static_assert(sizeof(ReservoirConfigCpu) == 32, "ReservoirConfigCpu std430 mirror size");

struct LightTreeGpuNodeCpu {
    float worldPosX, worldPosY, worldPosZ;
    float worldExtent;
    float intensity;
    float coverage;
    float _reserved0, _reserved1;
};
static_assert(sizeof(LightTreeGpuNodeCpu) == 32, "LightTreeGpuNodeCpu std430 mirror size");

struct LightTreeBufferCpu {
    uint32_t nodeCount;
    uint8_t _pad0[12];
    LightTreeGpuNodeCpu nodes[64];
};
static_assert(sizeof(LightTreeBufferCpu) == 2064, "LightTreeBufferCpu std430 mirror size");

struct ReservoirRecordCpu {
    uint32_t y;
    float weightSum;
    uint32_t sampleCount;
    float targetPdf;
};
static_assert(sizeof(ReservoirRecordCpu) == 16, "ReservoirRecordCpu std430 mirror size");

struct ProbeGridConfigCpu {
    uint32_t probeGridEnabled;
    float originX, originY, originZ;
    float spacingX, spacingY, spacingZ;
    uint32_t countX, countY, countZ;
    uint32_t raysPerProbe;
    float hysteresisRate;
    uint32_t amortizationFactor;
    uint32_t frameCounter;
};
static_assert(sizeof(ProbeGridConfigCpu) == 56, "ProbeGridConfigCpu std430 mirror size");

// Mirrors SpatialReuseShade.comp's DDGILeakGateDebugShade struct (binding 31) -- unread by this
// test (ddgiLeakGateEnabled stays 0, gating every write inside the shader to it), but must still
// be sized+bound: SPIR-V reflection requires every declared binding to be satisfied.
struct DDGILeakGateDebugShadeCpu {
    uint32_t ddgiLeakGateEnabled;
    uint32_t chebyshevTestEnabled;
    uint32_t nearProbeIndex;
    uint32_t farProbeIndex;
    float farShadingPosX, farShadingPosY, farShadingPosZ;
    float gatheredLuma;
    uint32_t diagNearProbeHitCount;
    float diagNearProbeAvgRadianceLuma;
    float diagNearProbeAvgDepth;
    float diagNearProbeAvgDepth2;
    uint32_t shadeM5IndirectLumaBits;
    uint32_t diagShadeAnyHitCount;
};

// Procedural BodyInstance layout (only the fields this test needs to set).
Vixen::SVO::BodyInstanceGpu MakeProceduralSphere(glm::vec3 center, float radius,
                                                 float r, float g, float b) {
    Vixen::SVO::BodyInstanceGpu inst{};
    Vixen::SVO::SetInstanceTranslationComponent(inst, 0, center.x); Vixen::SVO::SetInstanceTranslationComponent(inst, 1, center.y); Vixen::SVO::SetInstanceTranslationComponent(inst, 2, center.z);
    Vixen::SVO::SetInstanceUniformScale(inst, 1.0f);   // unused by Procedural
    inst.material.color[0] = r; inst.material.color[1] = g; inst.material.color[2] = b;
    inst.material.octreeIndex  = 0u;     // unused by Procedural
    inst.material.providerKind = 1u;     // PROVIDER_PROCEDURAL
    inst.material.recipeId     = 0u;     // sphere
    inst.material.recipeParams[0] = radius;
    inst.material.recipeParams[1] = 0.0f;  // displaceAmp
    inst.material.recipeParams[2] = 0.0f;  // displaceFreq
    return inst;
}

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

// Independent CPU reference: analytic ray-vs-sphere intersection (NOT calling into any
// VIXEN traversal/shadow code) — the ground truth this test's shader dispatch is checked
// against.
bool RaySphereHit(const glm::vec3& ro, const glm::vec3& rd, const glm::vec3& center,
                  float radius, float tMin, float tMax) {
    const glm::vec3 oc = ro - center;
    const float b = glm::dot(oc, rd);
    const float c = glm::dot(oc, oc) - radius * radius;
    const float disc = b * b - c;
    if (disc < 0.0f) return false;
    const float sq = std::sqrt(disc);
    const float t0 = -b - sq;
    const float t1 = -b + sq;
    const float t = (t0 >= tMin) ? t0 : t1;
    return (t >= tMin && t <= tMax);
}

// Reference occlusion test for a surface point against every sphere in the scene
// (excluding the sphere the point sits on, identified by index) — mirrors exactly what
// TraceWorldShadow should report for a given (point, lightDir) pair.
bool ReferenceOccluded(const glm::vec3& surfacePoint, const glm::vec3& normal,
                       const glm::vec3& lightDir, float biasEpsilon, float maxDist,
                       const std::vector<glm::vec3>& centers, const std::vector<float>& radii,
                       int skipIndex) {
    const glm::vec3 origin = surfacePoint + normal * biasEpsilon;
    for (size_t i = 0; i < centers.size(); ++i) {
        if (static_cast<int>(i) == skipIndex) continue;
        if (RaySphereHit(origin, lightDir, centers[i], radii[i], biasEpsilon, maxDist)) {
            return true;
        }
    }
    return false;
}

}  // namespace

class ShadowCorrectnessTest
    : public Vixen::RenderGraph::Tests::RenderGraphHeavyVulkanTest {
protected:
    void VerifyDirectionalShadow(bool registeredRecipes);
    std::unique_ptr<TestQueueOwner> submitOwner_;

    template <typename T>
    static void SetHandleVal(Resource& res, T value) { res.SetHandle<T>(std::move(value)); }

    void ReadSelectionPixels(VkImage idImage, uint32_t width, uint32_t height,
                             const std::vector<uint32_t>& pixelIndices,
                             std::vector<SelectionCandidate>& outCandidates) {
        VoxelSelectionProviderNodeType providerType;
        VoxelSelectionProviderNode provider("test_emissive_pick_provider", &providerType);
        InputState input;

        Resource inputRes; SetHandleVal<InputStatePtr>(inputRes, &input);
        Resource imageRes; SetHandleVal<VkImage>(imageRes, idImage);
        Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
        Resource poolRes; SetHandleVal<VkCommandPool>(poolRes, commandPool_);
        Resource frameRes; SetHandleVal<uint32_t>(frameRes, 0u);
        Resource widthRes; SetHandleVal<uint32_t>(widthRes, width);
        Resource heightRes; SetHandleVal<uint32_t>(heightRes, height);
        Resource candidateRes; candidateRes.SetHandle<SelectionCandidate>(SelectionCandidate{});

        provider.SetInput(VoxelSelectionProviderNodeConfig::INPUT_STATE_Slot::index, 0, &inputRes);
        provider.SetInput(VoxelSelectionProviderNodeConfig::ID_IMAGE_Slot::index, 0, &imageRes);
        provider.SetInput(VoxelSelectionProviderNodeConfig::VULKAN_DEVICE_Slot::index, 0, &deviceRes);
        provider.SetInput(VoxelSelectionProviderNodeConfig::COMMAND_POOL_Slot::index, 0, &poolRes);
        provider.SetInput(VoxelSelectionProviderNodeConfig::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);
        provider.SetInput(VoxelSelectionProviderNodeConfig::VIEWPORT_WIDTH_Slot::index, 0, &widthRes);
        provider.SetInput(VoxelSelectionProviderNodeConfig::VIEWPORT_HEIGHT_Slot::index, 0, &heightRes);
        static_cast<INodeWiring&>(provider).SetOutput(
            VoxelSelectionProviderNodeConfig::CANDIDATE_Slot::index, 0, &candidateRes);

        provider.Setup();
        provider.Compile();
        outCandidates.clear();
        outCandidates.reserve(pixelIndices.size());
        for (uint32_t pixelIndex : pixelIndices) {
            ASSERT_LT(pixelIndex, width * height);
            input.clicksThisFrame = {{static_cast<int>(Vixen::EventBus::MouseButton::Left), true,
                                      static_cast<float>(pixelIndex % width),
                                      static_cast<float>(pixelIndex / width)}};
            provider.Execute();
            submitOwner_->Drain();
            input.clicksThisFrame.clear();
            provider.Execute();
            outCandidates.push_back(candidateRes.GetHandle<SelectionCandidate>());
        }
        provider.Cleanup(CleanupReason::FinalTeardown);
    }

    // Real discrete/integrated GPUs are now PREFERRED; software/Dozen is only a
    // fallback when no real GPU is visible.
    static bool IsRealGpu(const VkPhysicalDeviceProperties& props) {
        return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
               props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    }

    static bool LooksLikeSoftware(const VkPhysicalDeviceProperties& props) {
        std::string name(props.deviceName);
        for (char& c : name) c = static_cast<char>(::tolower(c));
        const bool isSoftware =
            (name.find("llvmpipe") != std::string::npos ||
             name.find("lavapipe") != std::string::npos) &&
            props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        const bool isDozen = name.find("direct3d12") != std::string::npos;
        return isSoftware || isDozen;
    }

    void SetUp() override {
        BeginVulkanTest("test_shadow_correctness");

        ASSERT_NO_FATAL_FAILURE(PickSoftwarePhysicalDevice());
        ASSERT_TRUE(softwareConfirmed_)
            << "Refusing to run: no usable Vulkan device found (real GPU, software "
               "rasterizer, or Dozen); nearest was '" << selectedDeviceName_ << "'.";

        ASSERT_NO_FATAL_FAILURE(CreateLogicalDevice());
        ASSERT_NO_FATAL_FAILURE(CreateCommandPool());

        deviceShell_ = MakeTestDeviceShell(physicalDevice_, logicalDevice_, queue_, queueFamily_);
        submitOwner_ = std::make_unique<TestQueueOwner>(logicalDevice_, queue_);
        submitOwner_->Attach(*deviceShell_);
    }

    void TearDown() override { EndVulkanTest(); }

    void PickSoftwarePhysicalDevice() {
        uint32_t count = 0;
        ASSERT_EQ(vkEnumeratePhysicalDevices(instance_, &count, nullptr), VK_SUCCESS);
        ASSERT_GT(count, 0u) << "No Vulkan physical devices visible.";
        std::vector<VkPhysicalDevice> devices(count);
        ASSERT_EQ(vkEnumeratePhysicalDevices(instance_, &count, devices.data()), VK_SUCCESS);
        // Prefer a real discrete/integrated GPU; fall back to software/Dozen only
        // when no real GPU is visible.
        for (VkPhysicalDevice dev : devices) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(dev, &props);
            if (IsRealGpu(props)) {
                physicalDevice_ = dev; selectedDeviceName_ = props.deviceName;
                softwareConfirmed_ = true; return;
            }
        }
        for (VkPhysicalDevice dev : devices) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(dev, &props);
            if (LooksLikeSoftware(props)) {
                physicalDevice_ = dev; selectedDeviceName_ = props.deviceName;
                softwareConfirmed_ = true; return;
            }
        }
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(devices[0], &props);
        selectedDeviceName_ = props.deviceName;
        softwareConfirmed_  = false;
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
        ASSERT_TRUE(found) << "No compute queue family on the software device";

        float priority = 1.0f;
        VkDeviceQueueCreateInfo qInfo{};
        qInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qInfo.queueFamilyIndex = queueFamily_; qInfo.queueCount = 1; qInfo.pQueuePriorities = &priority;

        VkPhysicalDeviceFeatures features{};
        features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
        // The generated Light row carries the authored transform as f64.  The
        // generated render-system module therefore declares Float64; enabling
        // the feature is part of creating the device used by this contract
        // test, rather than relying on a driver to accept an undeclared
        // capability.
        VkPhysicalDeviceFeatures supported{};
        vkGetPhysicalDeviceFeatures(physicalDevice_, &supported);
        ASSERT_TRUE(supported.shaderFloat64)
            << "generated Light rows require VkPhysicalDeviceFeatures::shaderFloat64";
        features.shaderFloat64 = VK_TRUE;

        VkDeviceCreateInfo dInfo{};
        dInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dInfo.queueCreateInfoCount = 1; dInfo.pQueueCreateInfos = &qInfo;
        dInfo.pEnabledFeatures = &features;
        ASSERT_EQ(vkCreateDevice(physicalDevice_, &dInfo, nullptr, &logicalDevice_), VK_SUCCESS);
        vkGetDeviceQueue(logicalDevice_, queueFamily_, 0, &queue_);
    }

    void CreateCommandPool() {
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = queueFamily_;
        ASSERT_EQ(vkCreateCommandPool(logicalDevice_, &poolInfo, nullptr, &commandPool_), VK_SUCCESS);
    }

    uint32_t FindMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags required) {
        VkPhysicalDeviceMemoryProperties memProps{};
        vkGetPhysicalDeviceMemoryProperties(physicalDevice_, &memProps);
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((typeFilter & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & required) == required) {
                return i;
            }
        }
        return UINT32_MAX;
    }

    void CreateImage(uint32_t w, uint32_t h, VkFormat format, VkImage& outImage, VkDeviceMemory& outMem) {
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D; ci.format = format; ci.extent = {w, h, 1};
        ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ASSERT_EQ(vkCreateImage(logicalDevice_, &ci, nullptr, &outImage), VK_SUCCESS);

        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(logicalDevice_, outImage, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        ASSERT_NE(ai.memoryTypeIndex, UINT32_MAX);
        ASSERT_EQ(vkAllocateMemory(logicalDevice_, &ai, nullptr, &outMem), VK_SUCCESS);
        ASSERT_EQ(vkBindImageMemory(logicalDevice_, outImage, outMem, 0), VK_SUCCESS);
    }

    VkImageView CreateView(VkImage image, VkFormat format) {
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        EXPECT_EQ(vkCreateImageView(logicalDevice_, &vi, nullptr, &view), VK_SUCCESS);
        return view;
    }

    void CreateHostBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                          VkBuffer& outBuf, VkDeviceMemory& outMem, bool zero) {
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = size; bi.usage = usage; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ASSERT_EQ(vkCreateBuffer(logicalDevice_, &bi, nullptr, &outBuf), VK_SUCCESS);
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(logicalDevice_, outBuf, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        ASSERT_NE(ai.memoryTypeIndex, UINT32_MAX);
        ASSERT_EQ(vkAllocateMemory(logicalDevice_, &ai, nullptr, &outMem), VK_SUCCESS);
        ASSERT_EQ(vkBindBufferMemory(logicalDevice_, outBuf, outMem, 0), VK_SUCCESS);
        if (zero) {
            void* m = nullptr;
            ASSERT_EQ(vkMapMemory(logicalDevice_, outMem, 0, size, 0, &m), VK_SUCCESS);
            std::memset(m, 0, static_cast<size_t>(size));
            vkUnmapMemory(logicalDevice_, outMem);
        }
    }

    void UploadHostBuffer(VkDeviceMemory mem, const void* data, VkDeviceSize size) {
        void* m = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, mem, 0, size, 0, &m), VK_SUCCESS);
        std::memcpy(m, data, static_cast<size_t>(size));
        vkUnmapMemory(logicalDevice_, mem);
    }

    // Compiles SpatialReuseShade.comp once per test process (ShaderBundleBuilder does its own
    // internal caching by content hash, but there's no reason to re-run reflection/SDI-gen per
    // RenderSceneShaded() call within a test). Mirrors BuildRenderGraph.cpp's own
    // spatialReuseShaderLibNode registration (AddStageFromFile + the same two include paths),
    // just without that function's env-gated debug #define injection (VIXEN_SHADOW_DBG /
    // VIXEN_SHADOW_NO_MIP_ANYHIT) -- this test doesn't need either.
    static const std::vector<uint32_t>& SpatialReuseShadeSpirv() {
        static const std::vector<uint32_t> spirv = [] {
            const std::filesystem::path shaderDir(VIXEN_SHADER_SOURCE_DIR);
            ShaderManagement::ShaderBundleBuilder builder;
            builder.SetProgramName("SpatialReuseShade")
                   .SetTargetVulkanVersion(12)
                   .SetTargetSpirvVersion(15)
                   .SetPipelineType(ShaderManagement::PipelineTypeConstraint::Compute)
                   .AddIncludePath(shaderDir)
                   .AddSvoShaderIncludePaths(shaderDir)
                   .AddStageFromFile(ShaderManagement::ShaderStage::Compute,
                                     shaderDir / "SpatialReuseShade.comp", "main")
                   .EnableSdiGeneration(false);
            ShaderManagement::ShaderBundleBuilder::BuildResult result = builder.Build();
            if (!result.success || !result.bundle) {
                ADD_FAILURE() << "SpatialReuseShade.comp failed to build: " << result.errorMessage;
                return std::vector<uint32_t>{};
            }
            return result.bundle->GetSpirv(ShaderManagement::ShaderStage::Compute);
        }();
        return spirv;
    }

    // Compiles the W1b visibility producer used by the current production chain. It must run
    // between BodyInstanceRayMarch.comp and SpatialReuseShade.comp: march initializes the
    // HitRecordBuffer policy word, this pass fills its analytic shadow bits, and shade consumes
    // those bits. Keeping this pass in the test is what makes its shadow-enabled path match the
    // production march -> ShadowVisibilityWave -> SpatialReuseShade contract.
    static const std::vector<uint32_t>& ShadowVisibilityWaveSpirv() {
        static const std::vector<uint32_t> spirv = [] {
            const std::filesystem::path shaderDir(VIXEN_SHADER_SOURCE_DIR);
            ShaderManagement::ShaderBundleBuilder builder;
            builder.SetProgramName("ShadowVisibilityWave")
                   .SetTargetVulkanVersion(12)
                   .SetTargetSpirvVersion(15)
                   .SetPipelineType(ShaderManagement::PipelineTypeConstraint::Compute)
                   .AddIncludePath(shaderDir)
                   .AddSvoShaderIncludePaths(shaderDir)
                   .AddStageFromFile(ShaderManagement::ShaderStage::Compute,
                                     shaderDir / "ShadowVisibilityWave.comp", "main")
                   .EnableSdiGeneration(false);
            ShaderManagement::ShaderBundleBuilder::BuildResult result = builder.Build();
            if (!result.success || !result.bundle) {
                ADD_FAILURE() << "ShadowVisibilityWave.comp failed to build: " << result.errorMessage;
                return std::vector<uint32_t>{};
            }
            return result.bundle->GetSpirv(ShaderManagement::ShaderStage::Compute);
        }();
        return spirv;
    }

    static const std::vector<uint32_t>& GeneratedRenderSystemsSpirv() {
        static const std::vector<uint32_t> spirv = [] {
            const std::filesystem::path shaderDir(VIXEN_SHADER_SOURCE_DIR);
            ShaderManagement::ShaderBundleBuilder builder;
            builder.SetProgramName("GeneratedRenderSystems")
                   .SetTargetVulkanVersion(12)
                   .SetTargetSpirvVersion(15)
                   .SetPipelineType(ShaderManagement::PipelineTypeConstraint::Compute)
                   .AddIncludePath(shaderDir)
                   .AddStageFromFile(ShaderManagement::ShaderStage::Compute,
                                     shaderDir / "Generated" / "RenderSystems.glsl", "main")
                   .EnableSdiGeneration(false);
            const auto result = builder.Build();
            if (!result.success || !result.bundle) {
                ADD_FAILURE() << "Generated/RenderSystems.glsl failed to build: "
                               << result.errorMessage;
                return std::vector<uint32_t>{};
            }
            if (result.bundle->reflectionData != nullptr) {
                for (const auto& push : result.bundle->reflectionData->pushConstants) {
                    std::printf("[GENERATED-PUSH-DEBUG] %s size=%u", push.name.c_str(), push.size);
                    for (const auto& member : push.structDef.members)
                        std::printf(" %s@%u", member.name.c_str(), member.offset);
                    std::printf("\n");
                }
            }
            return result.bundle->GetSpirv(ShaderManagement::ShaderStage::Compute);
        }();
        return spirv;
    }

    // Reflects the single descriptor set of a compute module with the production reflector, so
    // the layout and pool counts below can never drift from the shader's declared bindings.
    static ShaderManagement::DescriptorLayoutSpec ReflectComputeLayout(
        const std::vector<uint32_t>& spirv) {
        ShaderManagement::CompiledProgram program{};
        program.stages.push_back({ShaderManagement::ShaderStage::Compute, spirv, "main"});
        auto layout = ShaderManagement::ReflectDescriptorLayout(program);
        EXPECT_NE(layout, nullptr) << "descriptor reflection failed";
        return layout ? *layout : ShaderManagement::DescriptorLayoutSpec{};
    }

    // One write table serves every shader variant (plain and recipe-spliced); only the bindings
    // the variant's SPIR-V declares can be written, so the rest are dropped here.
    static std::vector<VkWriteDescriptorSet> WritesForDeclaredBindings(
        const ShaderManagement::DescriptorLayoutSpec& layout,
        const VkWriteDescriptorSet* writes, size_t count) {
        std::set<uint32_t> declared;
        for (const auto& b : layout.bindings) declared.insert(b.binding);
        std::vector<VkWriteDescriptorSet> kept;
        for (size_t i = 0; i < count; ++i)
            if (declared.count(writes[i].dstBinding)) kept.push_back(writes[i]);
        return kept;
    }

    static std::vector<uint32_t> RecipeConsumerSpirv(
        const char* filename, const Vixen::SVO::RecipeRegistry& registry) {
        const std::filesystem::path shaderDir(VIXEN_SHADER_SOURCE_DIR);
        std::ifstream file(shaderDir / filename);
        std::ostringstream source;
        source << file.rdbuf();
        ShaderManagement::ShaderBundleBuilder builder;
        builder.SetProgramName(filename)
            .SetTargetVulkanVersion(12)
            .SetTargetSpirvVersion(15)
            .SetPipelineType(ShaderManagement::PipelineTypeConstraint::Compute)
            .AddIncludePath(shaderDir)
            .AddSvoShaderIncludePaths(shaderDir)
            .AddStage(ShaderManagement::ShaderStage::Compute,
                Vixen::SVO::Recipe::SpliceProceduralRecipesIntoSource(source.str(), registry))
            .EnableSdiGeneration(false);
        const auto result = builder.Build();
        if (!result.success || !result.bundle) {
            ADD_FAILURE() << filename << ": " << result.errorMessage;
            return {};
        }
        return result.bundle->GetSpirv(ShaderManagement::ShaderStage::Compute);
    }

    // Dispatches the REAL current production shading chain: BodyInstanceRayMarch.comp writes
    // HitRecordBuffer, ShadowVisibilityWave.comp writes its analytic visibility bits, and
    // SpatialReuseShade.comp reads that same HitRecordBuffer and writes outputImage. This is
    // the chain introduced by Sampled Lighting Inc3 M1/M5 and W1b (784adff7 / 747e156c / 6a8500a2).
    // Binding set for SpatialReuseShade.comp mirrors BuildRenderGraph.cpp's spatialReuseGatherer
    // wiring exactly: 0,1,2,3,5,10-13,15-27,31,32-35. reservoir/probeGrid stay disabled (see
    // the struct comments above), so shading reduces to computeLightingWithShadows after the
    // wave has populated the hit-record visibility word.
    void RenderSceneShaded(const std::vector<Vixen::SVO::BodyInstanceGpu>& instances,
                           const LightingConfigCpu& lighting, const ShadowConfigCpu& shadow,
                           const PushConstants& pc, uint32_t w, uint32_t h,
                           std::vector<uint8_t>& outRgba,
                           const std::vector<uint32_t>* selectionPixelIndices = nullptr,
                           std::vector<SelectionCandidate>* outSelections = nullptr,
                           const Vixen::SVO::RecipeRegistry* registry = nullptr) {
        ASSERT_TRUE(softwareConfirmed_) << "ABORT: not the software rasterizer; refusing to submit.";
        ASSERT_EQ(selectionPixelIndices != nullptr, outSelections != nullptr)
            << "pick readback requires both requested pixel indices and an output vector";

        const std::vector<uint32_t>& shadeSpirv = SpatialReuseShadeSpirv();
        ASSERT_FALSE(shadeSpirv.empty()) << "SpatialReuseShade.comp SPIR-V is empty (build failed above)";
        const std::vector<uint32_t>& generatedSpirv = GeneratedRenderSystemsSpirv();
        ASSERT_FALSE(generatedSpirv.empty()) << "Generated render-system SPIR-V is empty (build failed above)";
        const std::vector<uint32_t> waveSpirv = registry
            ? RecipeConsumerSpirv("ShadowVisibilityWave.comp", *registry)
            : ShadowVisibilityWaveSpirv();
        ASSERT_FALSE(waveSpirv.empty()) << "ShadowVisibilityWave.comp SPIR-V is empty (build failed above)";

        // --- Scene SSBOs shared by BOTH dispatches (read-only in both, same content). ---
        constexpr VkDeviceSize kRayTraceBufferSize = 16 + 256 * (16 + 64 * 48);
        VkBuffer traceBuf = VK_NULL_HANDLE, counterBuf = VK_NULL_HANDLE;
        VkDeviceMemory traceMem = VK_NULL_HANDLE, counterMem = VK_NULL_HANDLE;
        CreateHostBuffer(kRayTraceBufferSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, traceBuf, traceMem, true);
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, counterBuf, counterMem, true);

        VkBuffer dummyNodes = VK_NULL_HANDLE, dummyBricks = VK_NULL_HANDLE, dummyMats = VK_NULL_HANDLE,
                 dummyConfig = VK_NULL_HANDLE, dummySdf = VK_NULL_HANDLE, dummyLookup = VK_NULL_HANDLE,
                 dummyMip = VK_NULL_HANDLE, dummyTierRef = VK_NULL_HANDLE, dummyIter = VK_NULL_HANDLE;
        VkDeviceMemory dummyNodesMem = VK_NULL_HANDLE, dummyBricksMem = VK_NULL_HANDLE, dummyMatsMem = VK_NULL_HANDLE,
                       dummyConfigMem = VK_NULL_HANDLE, dummySdfMem = VK_NULL_HANDLE, dummyLookupMem = VK_NULL_HANDLE,
                       dummyMipMem = VK_NULL_HANDLE, dummyTierRefMem = VK_NULL_HANDLE, dummyIterMem = VK_NULL_HANDLE;
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyNodes, dummyNodesMem, true);
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyBricks, dummyBricksMem, true);
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyMats, dummyMatsMem, true);
        CreateHostBuffer(432, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyConfig, dummyConfigMem, true);
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummySdf, dummySdfMem, true);
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyLookup, dummyLookupMem, true);
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyMip, dummyMipMem, true);
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyTierRef, dummyTierRefMem, true);
        CreateHostBuffer(static_cast<VkDeviceSize>(instances.size()) * sizeof(uint32_t) + 4,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyIter, dummyIterMem, true);

        const std::vector<uint8_t> materialBytes = Vixen::SVO::PackInstanceMaterials(instances);
        const std::vector<uint8_t> transformBytes = Vixen::SVO::PackInstanceTransforms(instances);
        VkBuffer instBuf = VK_NULL_HANDLE, transformBuf = VK_NULL_HANDLE;
        VkDeviceMemory instMem = VK_NULL_HANDLE, transformMem = VK_NULL_HANDLE;
        CreateHostBuffer(materialBytes.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, instBuf, instMem, false);
        CreateHostBuffer(transformBytes.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, transformBuf, transformMem, false);
        UploadHostBuffer(instMem, materialBytes.data(), materialBytes.size());
        UploadHostBuffer(transformMem, transformBytes.data(), transformBytes.size());

        VkBuffer lightBuf = VK_NULL_HANDLE; VkDeviceMemory lightMem = VK_NULL_HANDLE;
        CreateHostBuffer(sizeof(LightingConfigCpu), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, lightBuf, lightMem, false);
        UploadHostBuffer(lightMem, &lighting, sizeof(LightingConfigCpu));

        // Bind the generated support rows as their declared records. Separate buffers make
        // each row independently aligned in this focused fixture; production packs these same
        // rows into LightingConfig's aligned provider tail.
        yeroket::render::CelProfile generatedCel{};
        generatedCel.band_count = lighting.celBandCount;
        generatedCel.shadow_threshold = lighting.celShadowThreshold;
        generatedCel.lit_threshold = lighting.celLitThreshold;
        generatedCel.ramp_softness = lighting.celRampSoftness;
        generatedCel.lit_hue_shift = lighting.celLitHueShiftDegrees;
        generatedCel.shadow_hue_shift = lighting.celShadowHueShiftDegrees;
        generatedCel.band_falloff_start = lighting.celBandFalloffStart;
        generatedCel.band_falloff_end = lighting.celBandFalloffEnd;
        generatedCel.light_spill_scale = lighting.celLightSpillScale;
        generatedCel.dim_band_floor = lighting.dimBandFloor;
        std::array<yeroket::render::Light, 4> generatedLights{};
        const uint32_t generatedSourceCount = std::min<uint32_t>(lighting.lightCount, 4u);
        for (uint32_t source = 0; source < generatedSourceCount; ++source) {
            auto& dst = generatedLights[source];
            const auto& src = lighting.lights[source];
            dst.kind = src.kind;
            dst.intensity = 1.0f;
            dst.range = src.range;
            dst.spill_purpose = lighting.celSpillPurposeScales[source];
            dst.color = {src.radianceX, src.radianceY, src.radianceZ};
            if (src.kind == 1u) {
                dst.local.Tx = src.direction_or_positionX;
                dst.local.Ty = src.direction_or_positionY;
                dst.local.Tz = src.direction_or_positionZ;
            } else {
                dst.local.M02 = src.direction_or_positionX;
                dst.local.M12 = src.direction_or_positionY;
                dst.local.M22 = src.direction_or_positionZ;
            }
        }
        uint32_t generatedAmbientSlot = generatedSourceCount;
        if (generatedSourceCount == 4u) {
            for (uint32_t source = 0u; source < generatedSourceCount; ++source) {
                const auto& authored = lighting.lights[source];
                if (authored.radianceX == 0.0f && authored.radianceY == 0.0f &&
                    authored.radianceZ == 0.0f) {
                    generatedAmbientSlot = source;
                    break;
                }
            }
        }
        if (generatedAmbientSlot < 4u) {
            generatedLights[generatedAmbientSlot].kind = 2u;
            generatedLights[generatedAmbientSlot].intensity = lighting.ambientIntensity;
            generatedLights[generatedAmbientSlot].color = {1.0f, 1.0f, 1.0f};
        }
        const yeroket::render::Uv generatedUv{{0.5f, 0.5f}};
        VkBuffer generatedCelBuf = VK_NULL_HANDLE, generatedLightsBuf = VK_NULL_HANDLE,
                 generatedUvBuf = VK_NULL_HANDLE;
        VkDeviceMemory generatedCelMem = VK_NULL_HANDLE, generatedLightsMem = VK_NULL_HANDLE,
                        generatedUvMem = VK_NULL_HANDLE;
        CreateHostBuffer(sizeof(generatedCel), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         generatedCelBuf, generatedCelMem, false);
        CreateHostBuffer(sizeof(generatedLights), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         generatedLightsBuf, generatedLightsMem, false);
        CreateHostBuffer(sizeof(generatedUv), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         generatedUvBuf, generatedUvMem, false);
        UploadHostBuffer(generatedCelMem, &generatedCel, sizeof(generatedCel));
        UploadHostBuffer(generatedLightsMem, generatedLights.data(), sizeof(generatedLights));
        UploadHostBuffer(generatedUvMem, &generatedUv, sizeof(generatedUv));

        VkBuffer shadowBuf = VK_NULL_HANDLE; VkDeviceMemory shadowMem = VK_NULL_HANDLE;
        CreateHostBuffer(sizeof(ShadowConfigCpu), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, shadowBuf, shadowMem, false);
        UploadHostBuffer(shadowMem, &shadow, sizeof(ShadowConfigCpu));

        VkBuffer dummySkipMask = VK_NULL_HANDLE; VkDeviceMemory dummySkipMaskMem = VK_NULL_HANDLE;
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummySkipMask, dummySkipMaskMem, true);

        // HitRecordBuffer: WRITTEN by march, then read/written by ShadowVisibilityWave, then
        // READ by shade. All three dispatches go through ONE command buffer with barriers between
        // the producer/consumer transitions below, so no separate submit is needed.
        const VkDeviceSize hitRecordSize = static_cast<VkDeviceSize>(w) * h *
                                           yeroket::render::kFrameHitPayloadStrideBytes;
        VkBuffer hitRecordBuf = VK_NULL_HANDLE; VkDeviceMemory hitRecordMem = VK_NULL_HANDLE;
        CreateHostBuffer(hitRecordSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hitRecordBuf, hitRecordMem, true);
        // Temporary generated-face isolation: feed the generated shader a known payload so
        // the descriptor/decoder path can be separated from the march/wave producer chain.
        VkBuffer generatedProbeBuf = VK_NULL_HANDLE; VkDeviceMemory generatedProbeMem = VK_NULL_HANDLE;
        CreateHostBuffer(hitRecordSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         generatedProbeBuf, generatedProbeMem, true);
        std::vector<yeroket::render::FrameHitPayload> generatedProbeHits(
            static_cast<size_t>(w) * h);
        for (auto& probeHit : generatedProbeHits) {
            probeHit.color.value = {0.9f, 0.9f, 0.9f};
            probeHit.roughness.value = 0.2f;
            probeHit.normal.value = {0.3f, 0.3f, 0.3f};
            probeHit.emission.value = 0.4f;
            probeHit.position.value = {0.5f, 0.5f, 0.5f};
            std::fill(reinterpret_cast<std::uint32_t*>(&probeHit),
                      reinterpret_cast<std::uint32_t*>(&probeHit) + 24u, 0x3f666666u);
        }
        std::printf("[GENERATED-PROBE-HOST] center color=(%g,%g,%g) stride=%zu bytes=%llu\n",
                    generatedProbeHits[(h / 2u) * w + w / 2u].color.value[0],
                    generatedProbeHits[(h / 2u) * w + w / 2u].color.value[1],
                    generatedProbeHits[(h / 2u) * w + w / 2u].color.value[2],
                    sizeof(yeroket::render::FrameHitPayload),
                    static_cast<unsigned long long>(hitRecordSize));
        UploadHostBuffer(generatedProbeMem, generatedProbeHits.data(), hitRecordSize);

        // --- SpatialReuseShade-only bindings (19/20/22/23/24/25/26/27/31/34/48/49; 21 is
        // the march's own too but unread by both here, still bound to satisfy reflection). ---
        const AccumulationConfigCpu accum{};  // all-zero: enabled=0 skips the accumulate seam
        VkBuffer accumBuf = VK_NULL_HANDLE; VkDeviceMemory accumMem = VK_NULL_HANDLE;
        CreateHostBuffer(sizeof(AccumulationConfigCpu), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, accumBuf, accumMem, false);
        UploadHostBuffer(accumMem, &accum, sizeof(AccumulationConfigCpu));

        const VkFormat kHistoryFmt = VK_FORMAT_R16G16B16A16_SFLOAT;
        VkImage historyImg = VK_NULL_HANDLE; VkDeviceMemory historyMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateImage(w, h, kHistoryFmt, historyImg, historyMem));
        VkImageView historyView = CreateView(historyImg, kHistoryFmt);
        ASSERT_NE(historyView, VK_NULL_HANDLE);
        VkImage historyOutputImg = VK_NULL_HANDLE; VkDeviceMemory historyOutputMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateImage(w, h, kHistoryFmt, historyOutputImg, historyOutputMem));
        VkImageView historyOutputView = CreateView(historyOutputImg, kHistoryFmt);
        ASSERT_NE(historyOutputView, VK_NULL_HANDLE);

        const PrevCameraConfigCpu prevCamera{};  // all-zero: reprojectionEnabled=0 skips its use
        VkBuffer prevCameraBuf = VK_NULL_HANDLE; VkDeviceMemory prevCameraMem = VK_NULL_HANDLE;
        CreateHostBuffer(sizeof(PrevCameraConfigCpu), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, prevCameraBuf, prevCameraMem, false);
        UploadHostBuffer(prevCameraMem, &prevCamera, sizeof(PrevCameraConfigCpu));

        const VkFormat kWorldPosFmt = VK_FORMAT_R32G32B32A32_SFLOAT;
        VkImage worldPosImg = VK_NULL_HANDLE; VkDeviceMemory worldPosMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateImage(w, h, kWorldPosFmt, worldPosImg, worldPosMem));
        VkImageView worldPosView = CreateView(worldPosImg, kWorldPosFmt);
        ASSERT_NE(worldPosView, VK_NULL_HANDLE);
        VkImage worldPosOutputImg = VK_NULL_HANDLE; VkDeviceMemory worldPosOutputMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateImage(w, h, kWorldPosFmt, worldPosOutputImg, worldPosOutputMem));
        VkImageView worldPosOutputView = CreateView(worldPosOutputImg, kWorldPosFmt);
        ASSERT_NE(worldPosOutputView, VK_NULL_HANDLE);

        const ReservoirConfigCpu reservoirCfg{};  // all-zero: reservoirEnabled=0 (byte-identity escape hatch)
        VkBuffer reservoirCfgBuf = VK_NULL_HANDLE; VkDeviceMemory reservoirCfgMem = VK_NULL_HANDLE;
        CreateHostBuffer(sizeof(ReservoirConfigCpu), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, reservoirCfgBuf, reservoirCfgMem, false);
        UploadHostBuffer(reservoirCfgMem, &reservoirCfg, sizeof(ReservoirConfigCpu));

        const LightTreeBufferCpu lightTree{};  // all-zero: nodeCount=0, RIS/spatial reuse are no-ops
        VkBuffer lightTreeBuf = VK_NULL_HANDLE; VkDeviceMemory lightTreeMem = VK_NULL_HANDLE;
        CreateHostBuffer(sizeof(LightTreeBufferCpu), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, lightTreeBuf, lightTreeMem, false);
        UploadHostBuffer(lightTreeMem, &lightTree, sizeof(LightTreeBufferCpu));

        const VkDeviceSize reservoirBufSize = static_cast<VkDeviceSize>(w) * h * sizeof(ReservoirRecordCpu);
        VkBuffer reservoirA = VK_NULL_HANDLE, reservoirB = VK_NULL_HANDLE, spatialDebugBuf = VK_NULL_HANDLE;
        VkDeviceMemory reservoirAMem = VK_NULL_HANDLE, reservoirBMem = VK_NULL_HANDLE, spatialDebugMem = VK_NULL_HANDLE;
        CreateHostBuffer(reservoirBufSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, reservoirA, reservoirAMem, true);
        CreateHostBuffer(reservoirBufSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, reservoirB, reservoirBMem, true);
        CreateHostBuffer(reservoirBufSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, spatialDebugBuf, spatialDebugMem, true);

        const DDGILeakGateDebugShadeCpu ddgiDebug{};  // ddgiLeakGateEnabled=0
        VkBuffer ddgiDebugBuf = VK_NULL_HANDLE; VkDeviceMemory ddgiDebugMem = VK_NULL_HANDLE;
        CreateHostBuffer(sizeof(DDGILeakGateDebugShadeCpu), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, ddgiDebugBuf, ddgiDebugMem, false);
        UploadHostBuffer(ddgiDebugMem, &ddgiDebug, sizeof(DDGILeakGateDebugShadeCpu));

        // SpatialReuseShade.comp declares these at DIFFERENT channel counts (binding 32
        // rgba16f vs binding 33 rg16f) -- a native-hardware validation run caught a prior
        // version of this test using ONE 4-channel format for both, which is a genuine
        // format-mismatch on binding 33 (harmless here since probeGridEnabled=0 means
        // neither is ever actually read, but real UB per the Vulkan spec if it ever
        // were). Two formats, matching the shader exactly.
        const VkFormat kProbeIrrFmt = VK_FORMAT_R16G16B16A16_SFLOAT;  // rgba16f, binding 32
        const VkFormat kProbeVisFmt = VK_FORMAT_R16G16_SFLOAT;        // rg16f,   binding 33
        VkImage probeIrrImg = VK_NULL_HANDLE, probeVisImg = VK_NULL_HANDLE;
        VkDeviceMemory probeIrrMem = VK_NULL_HANDLE, probeVisMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateImage(4, 4, kProbeIrrFmt, probeIrrImg, probeIrrMem));
        ASSERT_NO_FATAL_FAILURE(CreateImage(4, 4, kProbeVisFmt, probeVisImg, probeVisMem));
        VkImageView probeIrrView = CreateView(probeIrrImg, kProbeIrrFmt);
        VkImageView probeVisView = CreateView(probeVisImg, kProbeVisFmt);
        ASSERT_NE(probeIrrView, VK_NULL_HANDLE); ASSERT_NE(probeVisView, VK_NULL_HANDLE);

        // SpatialReuseShade always declares the sky cache at binding 35, even when
        // the test configuration disables reading it. Keep its reflected type exact.
        VkImage skySphereImg = VK_NULL_HANDLE; VkDeviceMemory skySphereMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateImage(4, 4, kProbeIrrFmt, skySphereImg, skySphereMem));
        VkImageView skySphereView = CreateView(skySphereImg, kProbeIrrFmt);
        ASSERT_NE(skySphereView, VK_NULL_HANDLE);

        const ProbeGridConfigCpu probeGrid{};  // all-zero: probeGridEnabled=0 (byte-identity escape hatch)
        VkBuffer probeGridBuf = VK_NULL_HANDLE; VkDeviceMemory probeGridMem = VK_NULL_HANDLE;
        CreateHostBuffer(sizeof(ProbeGridConfigCpu), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, probeGridBuf, probeGridMem, false);
        UploadHostBuffer(probeGridMem, &probeGrid, sizeof(ProbeGridConfigCpu));

        // The generated render-system plan declares ShadedRadiance as rgba16f at binding 2
        // (VK_FORMAT_R16G16B16A16_SFLOAT). Keep this fixture on that contract: the old R8
        // allocation was the legacy output format and is rejected by the generated shader.
        const VkFormat kColorFmt = VK_FORMAT_R16G16B16A16_SFLOAT;
        const VkFormat kIdFmt    = VK_FORMAT_R32G32_UINT;
        VkImage colorImg = VK_NULL_HANDLE, idImg = VK_NULL_HANDLE;
        VkDeviceMemory colorMem = VK_NULL_HANDLE, idMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateImage(w, h, kColorFmt, colorImg, colorMem));
        ASSERT_NO_FATAL_FAILURE(CreateImage(w, h, kIdFmt, idImg, idMem));
        VkImageView colorView = CreateView(colorImg, kColorFmt);
        VkImageView idView    = CreateView(idImg, kIdFmt);
        ASSERT_NE(colorView, VK_NULL_HANDLE); ASSERT_NE(idView, VK_NULL_HANDLE);
        const VkDeviceSize rgbaSize = static_cast<VkDeviceSize>(w) * h * 4 * sizeof(uint16_t);
        VkBuffer generatedDebugBuf = VK_NULL_HANDLE; VkDeviceMemory generatedDebugMem = VK_NULL_HANDLE;
        CreateHostBuffer(rgbaSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                         generatedDebugBuf, generatedDebugMem, false);

        // --- Pass 1: BodyInstanceRayMarch.comp. It initializes HitRecordBuffer and leaves
        // outputImage declared but unwritten; only HitRecordBuffer/idOutputImage are outputs. ---
        const std::vector<uint32_t> marchSpirv = registry
            ? RecipeConsumerSpirv("BodyInstanceRayMarch.comp", *registry)
            : ReadSpirv(GLSL_RAYMARCH_SPV);
        ASSERT_FALSE(marchSpirv.empty()) << "Failed to read compiled SPIR-V at " << GLSL_RAYMARCH_SPV;
        VkShaderModuleCreateInfo marchSmci{};
        marchSmci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        marchSmci.codeSize = marchSpirv.size() * sizeof(uint32_t); marchSmci.pCode = marchSpirv.data();
        VkShaderModule marchModule = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &marchSmci, nullptr, &marchModule), VK_SUCCESS);

        VkShaderModuleCreateInfo shadeSmci{};
        shadeSmci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        shadeSmci.codeSize = shadeSpirv.size() * sizeof(uint32_t); shadeSmci.pCode = shadeSpirv.data();
        VkShaderModule shadeModule = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &shadeSmci, nullptr, &shadeModule), VK_SUCCESS);

        VkShaderModuleCreateInfo waveSmci{};
        waveSmci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        waveSmci.codeSize = waveSpirv.size() * sizeof(uint32_t); waveSmci.pCode = waveSpirv.data();
        VkShaderModule waveModule = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &waveSmci, nullptr, &waveModule), VK_SUCCESS);

        VkShaderModuleCreateInfo generatedSmci{};
        generatedSmci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        generatedSmci.codeSize = generatedSpirv.size() * sizeof(uint32_t);
        generatedSmci.pCode = generatedSpirv.data();
        VkShaderModule generatedModule = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &generatedSmci, nullptr, &generatedModule), VK_SUCCESS);

        // Each pass's descriptor set layout and pool counts are reflected from its own SPIR-V
        // (the same reflector the production shader bundles use); the write tables below are
        // checked against that reflected binding set.
        auto createSetLayout = [&](const ShaderManagement::DescriptorLayoutSpec& spec,
                                   VkDescriptorSetLayout& out) {
            const std::vector<VkDescriptorSetLayoutBinding> vkBindings = spec.ToVulkanBindings();
            VkDescriptorSetLayoutCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            ci.bindingCount = static_cast<uint32_t>(vkBindings.size()); ci.pBindings = vkBindings.data();
            return vkCreateDescriptorSetLayout(logicalDevice_, &ci, nullptr, &out);
        };
        const ShaderManagement::DescriptorLayoutSpec marchLayout = ReflectComputeLayout(marchSpirv);
        const ShaderManagement::DescriptorLayoutSpec shadeLayout = ReflectComputeLayout(shadeSpirv);
        const ShaderManagement::DescriptorLayoutSpec waveLayout = ReflectComputeLayout(waveSpirv);
        const ShaderManagement::DescriptorLayoutSpec generatedLayout = ReflectComputeLayout(generatedSpirv);
        ASSERT_TRUE(marchLayout.IsValid() && shadeLayout.IsValid() && waveLayout.IsValid() &&
                    generatedLayout.IsValid());
        for (const auto& binding : generatedLayout.bindings) {
            std::printf("[GENERATED-LAYOUT] binding=%u type=%d count=%u name=%s\n",
                        binding.binding, static_cast<int>(binding.descriptorType),
                        binding.descriptorCount, binding.name.c_str());
        }
        VkDescriptorSetLayout marchDsl = VK_NULL_HANDLE;
        ASSERT_EQ(createSetLayout(marchLayout, marchDsl), VK_SUCCESS);

        VkDescriptorSetLayout shadeDsl = VK_NULL_HANDLE;
        ASSERT_EQ(createSetLayout(shadeLayout, shadeDsl), VK_SUCCESS);
        VkDescriptorSetLayout waveDsl = VK_NULL_HANDLE;
        ASSERT_EQ(createSetLayout(waveLayout, waveDsl), VK_SUCCESS);
        VkDescriptorSetLayout generatedDsl = VK_NULL_HANDLE;
        ASSERT_EQ(createSetLayout(generatedLayout, generatedDsl), VK_SUCCESS);

        VkPushConstantRange pcr{};
        pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT; pcr.offset = 0; pcr.size = sizeof(PushConstants);

        VkPipelineLayoutCreateInfo marchPlci{};
        marchPlci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        marchPlci.setLayoutCount = 1; marchPlci.pSetLayouts = &marchDsl;
        marchPlci.pushConstantRangeCount = 1; marchPlci.pPushConstantRanges = &pcr;
        VkPipelineLayout marchPipelineLayout = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &marchPlci, nullptr, &marchPipelineLayout), VK_SUCCESS);

        VkPipelineLayoutCreateInfo shadePlci{};
        shadePlci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        shadePlci.setLayoutCount = 1; shadePlci.pSetLayouts = &shadeDsl;
        shadePlci.pushConstantRangeCount = 1; shadePlci.pPushConstantRanges = &pcr;
        VkPipelineLayout shadePipelineLayout = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &shadePlci, nullptr, &shadePipelineLayout), VK_SUCCESS);

        VkPipelineLayoutCreateInfo wavePlci{};
        wavePlci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        wavePlci.setLayoutCount = 1; wavePlci.pSetLayouts = &waveDsl;
        wavePlci.pushConstantRangeCount = 1; wavePlci.pPushConstantRanges = &pcr;
        VkPipelineLayout wavePipelineLayout = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &wavePlci, nullptr, &wavePipelineLayout), VK_SUCCESS);

        struct alignas(16) GeneratedPushConstants {
            uint32_t systemIndex;
            uint32_t systemIndexPad;
            uint32_t extent[2];
            uint32_t frame;
            uint32_t framePad[3];
            glm::vec3 cameraPosition;
            uint32_t cameraPositionPad;
            glm::vec3 cameraDirection;
            uint32_t cameraDirectionPad;
        };
        static_assert(sizeof(GeneratedPushConstants) == 64, "generated render-system push layout");
        static_assert(offsetof(GeneratedPushConstants, extent) == 8, "generated extent@8");
        static_assert(offsetof(GeneratedPushConstants, frame) == 16, "generated frame@16");
        static_assert(offsetof(GeneratedPushConstants, cameraPosition) == 32, "generated camera@32");
        VkPushConstantRange generatedPcr{};
        generatedPcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        generatedPcr.offset = 0;
        generatedPcr.size = sizeof(GeneratedPushConstants);
        VkPipelineLayoutCreateInfo generatedPlci{};
        generatedPlci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        generatedPlci.setLayoutCount = 1;
        generatedPlci.pSetLayouts = &generatedDsl;
        generatedPlci.pushConstantRangeCount = 1;
        generatedPlci.pPushConstantRanges = &generatedPcr;
        VkPipelineLayout generatedPipelineLayout = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &generatedPlci, nullptr,
                                         &generatedPipelineLayout), VK_SUCCESS);

        VkComputePipelineCreateInfo marchCpci{};
        marchCpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        marchCpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        marchCpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        marchCpci.stage.module = marchModule; marchCpci.stage.pName = "main";
        marchCpci.layout = marchPipelineLayout;
        VkPipeline marchPipeline = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateComputePipelines(logicalDevice_, VK_NULL_HANDLE, 1, &marchCpci, nullptr, &marchPipeline), VK_SUCCESS);

        VkComputePipelineCreateInfo shadeCpci{};
        shadeCpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        shadeCpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        shadeCpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        shadeCpci.stage.module = shadeModule; shadeCpci.stage.pName = "main";
        shadeCpci.layout = shadePipelineLayout;
        VkPipeline shadePipeline = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateComputePipelines(logicalDevice_, VK_NULL_HANDLE, 1, &shadeCpci, nullptr, &shadePipeline), VK_SUCCESS);

        VkComputePipelineCreateInfo waveCpci{};
        waveCpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        waveCpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        waveCpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        waveCpci.stage.module = waveModule; waveCpci.stage.pName = "main";
        waveCpci.layout = wavePipelineLayout;
        VkPipeline wavePipeline = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateComputePipelines(logicalDevice_, VK_NULL_HANDLE, 1, &waveCpci, nullptr, &wavePipeline), VK_SUCCESS);

        VkComputePipelineCreateInfo generatedCpci{};
        generatedCpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        generatedCpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        generatedCpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        generatedCpci.stage.module = generatedModule;
        generatedCpci.stage.pName = "main";
        generatedCpci.layout = generatedPipelineLayout;
        VkPipeline generatedPipeline = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateComputePipelines(logicalDevice_, VK_NULL_HANDLE, 1, &generatedCpci,
                                           nullptr, &generatedPipeline), VK_SUCCESS);

        const auto marchPoolSizes = marchLayout.ToPoolSizes();
        VkDescriptorPoolCreateInfo marchDpci{};
        marchDpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        marchDpci.maxSets = 1; marchDpci.poolSizeCount = static_cast<uint32_t>(marchPoolSizes.size()); marchDpci.pPoolSizes = marchPoolSizes.data();
        VkDescriptorPool marchDescPool = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &marchDpci, nullptr, &marchDescPool), VK_SUCCESS);

        VkDescriptorSetAllocateInfo marchDsai{};
        marchDsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        marchDsai.descriptorPool = marchDescPool; marchDsai.descriptorSetCount = 1; marchDsai.pSetLayouts = &marchDsl;
        VkDescriptorSet marchDescSet = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &marchDsai, &marchDescSet), VK_SUCCESS);

        const auto shadePoolSizes = shadeLayout.ToPoolSizes();
        VkDescriptorPoolCreateInfo shadeDpci{};
        shadeDpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        shadeDpci.maxSets = 1; shadeDpci.poolSizeCount = static_cast<uint32_t>(shadePoolSizes.size()); shadeDpci.pPoolSizes = shadePoolSizes.data();
        VkDescriptorPool shadeDescPool = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &shadeDpci, nullptr, &shadeDescPool), VK_SUCCESS);

        VkDescriptorSetAllocateInfo shadeDsai{};
        shadeDsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        shadeDsai.descriptorPool = shadeDescPool; shadeDsai.descriptorSetCount = 1; shadeDsai.pSetLayouts = &shadeDsl;
        VkDescriptorSet shadeDescSet = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &shadeDsai, &shadeDescSet), VK_SUCCESS);

        const auto wavePoolSizes = waveLayout.ToPoolSizes();
        VkDescriptorPoolCreateInfo waveDpci{};
        waveDpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        waveDpci.maxSets = 1; waveDpci.poolSizeCount = static_cast<uint32_t>(wavePoolSizes.size()); waveDpci.pPoolSizes = wavePoolSizes.data();
        VkDescriptorPool waveDescPool = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &waveDpci, nullptr, &waveDescPool), VK_SUCCESS);

        VkDescriptorSetAllocateInfo waveDsai{};
        waveDsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        waveDsai.descriptorPool = waveDescPool; waveDsai.descriptorSetCount = 1; waveDsai.pSetLayouts = &waveDsl;
        VkDescriptorSet waveDescSet = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &waveDsai, &waveDescSet), VK_SUCCESS);

        const auto generatedPoolSizes = generatedLayout.ToPoolSizes();
        VkDescriptorPoolCreateInfo generatedDpci{};
        generatedDpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        generatedDpci.maxSets = 1;
        generatedDpci.poolSizeCount = static_cast<uint32_t>(generatedPoolSizes.size());
        generatedDpci.pPoolSizes = generatedPoolSizes.data();
        VkDescriptorPool generatedDescPool = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &generatedDpci, nullptr,
                                         &generatedDescPool), VK_SUCCESS);
        VkDescriptorSetAllocateInfo generatedDsai{};
        generatedDsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        generatedDsai.descriptorPool = generatedDescPool;
        generatedDsai.descriptorSetCount = 1;
        generatedDsai.pSetLayouts = &generatedDsl;
        VkDescriptorSet generatedDescSet = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &generatedDsai, &generatedDescSet), VK_SUCCESS);

        VkDescriptorImageInfo colorInfo{VK_NULL_HANDLE, colorView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo idInfo{VK_NULL_HANDLE, idView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo nodesInfo{dummyNodes, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo bricksInfo{dummyBricks, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo matsInfo{dummyMats, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo traceInfo{traceBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo configInfo{dummyConfig, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo counterInfo{counterBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo instInfo{instBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo transformInfo{transformBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo sdfInfo{dummySdf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo lookupInfo{dummyLookup, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo mipInfo{dummyMip, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo iterInfo{dummyIter, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo tierRefInfo{dummyTierRef, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo lightInfo{lightBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo hitRecordInfo{hitRecordBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo shadowInfo{shadowBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo skipMaskInfo{dummySkipMask, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo accumInfo{accumBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorImageInfo historyInfo{VK_NULL_HANDLE, historyView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo historyOutputInfo{VK_NULL_HANDLE, historyOutputView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo prevCameraInfo{prevCameraBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorImageInfo worldPosInfo{VK_NULL_HANDLE, worldPosView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo worldPosOutputInfo{VK_NULL_HANDLE, worldPosOutputView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo reservoirCfgInfo{reservoirCfgBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo lightTreeInfo{lightTreeBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo reservoirAInfo{reservoirA, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo reservoirBInfo{reservoirB, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo spatialDebugInfo{spatialDebugBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo ddgiDebugInfo{ddgiDebugBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorImageInfo probeIrrInfo{VK_NULL_HANDLE, probeIrrView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo probeVisInfo{VK_NULL_HANDLE, probeVisView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo skySphereInfo{VK_NULL_HANDLE, skySphereView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo probeGridInfo{probeGridBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo generatedCelInfo{generatedCelBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo generatedLightsInfo{generatedLightsBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo generatedUvInfo{generatedUvBuf, 0, VK_WHOLE_SIZE};

        auto wImg = [&](VkDescriptorSet set, uint32_t b, VkDescriptorImageInfo* info) {
            VkWriteDescriptorSet w2{};
            w2.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w2.dstSet = set; w2.dstBinding = b; w2.descriptorCount = 1;
            w2.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; w2.pImageInfo = info;
            return w2;
        };
        auto wBuf = [&](VkDescriptorSet set, uint32_t b, VkDescriptorType t, VkDescriptorBufferInfo* info) {
            VkWriteDescriptorSet w2{};
            w2.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w2.dstSet = set; w2.dstBinding = b; w2.descriptorCount = 1;
            w2.descriptorType = t; w2.pBufferInfo = info;
            return w2;
        };

        const std::array<VkWriteDescriptorSet, 5> generatedWrites = {
            wBuf(generatedDescSet, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &hitRecordInfo),
            wImg(generatedDescSet, 2, &colorInfo),
            wBuf(generatedDescSet, 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &generatedCelInfo),
            wBuf(generatedDescSet, 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &generatedLightsInfo),
            wBuf(generatedDescSet, 5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &generatedUvInfo),
        };
        vkUpdateDescriptorSets(logicalDevice_, static_cast<uint32_t>(generatedWrites.size()),
                               generatedWrites.data(), 0, nullptr);

        const std::array<VkWriteDescriptorSet, 18> marchWrites = {
            wImg(marchDescSet, 0, &colorInfo),
            wBuf(marchDescSet, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &nodesInfo),
            wBuf(marchDescSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bricksInfo),
            wBuf(marchDescSet, 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &matsInfo),
            wBuf(marchDescSet, 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &traceInfo),
            wBuf(marchDescSet, 5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &configInfo),
            wBuf(marchDescSet, 8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &counterInfo),
            wImg(marchDescSet, 9, &idInfo),
            wBuf(marchDescSet, 10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &instInfo),
            wBuf(marchDescSet, 11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &sdfInfo),
            wBuf(marchDescSet, 12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &lookupInfo),
            wBuf(marchDescSet, 13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &mipInfo),
            wBuf(marchDescSet, 14, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &iterInfo),
            wBuf(marchDescSet, 15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &tierRefInfo),
            wBuf(marchDescSet, 18, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &hitRecordInfo),  // HitRecordBuffer (real slot, not 17)
            wBuf(marchDescSet, 35, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &skipMaskInfo),
            wBuf(marchDescSet, 47, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &transformInfo),
            wBuf(marchDescSet, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &sdfInfo),
        };
        const auto marchDeclared = WritesForDeclaredBindings(marchLayout, marchWrites.data(), marchWrites.size());
        vkUpdateDescriptorSets(logicalDevice_, static_cast<uint32_t>(marchDeclared.size()), marchDeclared.data(), 0, nullptr);

        const std::array<VkWriteDescriptorSet, 30> shadeWrites = {
            wImg(shadeDescSet, 0, &colorInfo),
            wBuf(shadeDescSet, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &nodesInfo),
            wBuf(shadeDescSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bricksInfo),
            wBuf(shadeDescSet, 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &matsInfo),
            wBuf(shadeDescSet, 5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &configInfo),
            wBuf(shadeDescSet, 10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &instInfo),
            wBuf(shadeDescSet, 11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &sdfInfo),
            wBuf(shadeDescSet, 12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &lookupInfo),
            wBuf(shadeDescSet, 13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &mipInfo),
            wBuf(shadeDescSet, 15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &tierRefInfo),
            wBuf(shadeDescSet, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &lightInfo),
            wBuf(shadeDescSet, 17, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &hitRecordInfo),
            wBuf(shadeDescSet, 18, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &shadowInfo),
            wBuf(shadeDescSet, 19, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &accumInfo),
            wImg(shadeDescSet, 20, &historyInfo),
            wBuf(shadeDescSet, 21, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &prevCameraInfo),
            wImg(shadeDescSet, 22, &worldPosInfo),
            wBuf(shadeDescSet, 23, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &reservoirCfgInfo),
            wBuf(shadeDescSet, 24, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &lightTreeInfo),
            wBuf(shadeDescSet, 25, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &reservoirAInfo),
            wBuf(shadeDescSet, 26, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &reservoirBInfo),
            wBuf(shadeDescSet, 27, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &spatialDebugInfo),
            wBuf(shadeDescSet, 31, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &ddgiDebugInfo),
            wImg(shadeDescSet, 32, &probeIrrInfo),
            wImg(shadeDescSet, 33, &probeVisInfo),
            wBuf(shadeDescSet, 34, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &probeGridInfo),
            wImg(shadeDescSet, 35, &skySphereInfo),
            wBuf(shadeDescSet, 47, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &transformInfo),
            wImg(shadeDescSet, 48, &historyOutputInfo),
            wImg(shadeDescSet, 49, &worldPosOutputInfo),
        };
        const auto shadeDeclared = WritesForDeclaredBindings(shadeLayout, shadeWrites.data(), shadeWrites.size());
        vkUpdateDescriptorSets(logicalDevice_, static_cast<uint32_t>(shadeDeclared.size()), shadeDeclared.data(), 0, nullptr);

        const std::array<VkWriteDescriptorSet, 17> waveWrites = {
            wBuf(waveDescSet, 1,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &nodesInfo),
            wBuf(waveDescSet, 2,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bricksInfo),
            wBuf(waveDescSet, 3,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &matsInfo),
            wBuf(waveDescSet, 4,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &traceInfo),
            wBuf(waveDescSet, 5,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &configInfo),
            wBuf(waveDescSet, 10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &instInfo),
            wBuf(waveDescSet, 11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &sdfInfo),
            wBuf(waveDescSet, 12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &lookupInfo),
            wBuf(waveDescSet, 13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &mipInfo),
            wBuf(waveDescSet, 14, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &iterInfo),
            wBuf(waveDescSet, 15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &tierRefInfo),
            wBuf(waveDescSet, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &lightInfo),
            wBuf(waveDescSet, 17, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &hitRecordInfo),
            wBuf(waveDescSet, 18, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &shadowInfo),
            wBuf(waveDescSet, 35, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &skipMaskInfo),
            wBuf(waveDescSet, 47, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &transformInfo),
            wBuf(waveDescSet, 48, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &sdfInfo),
        };
        const auto waveDeclared = WritesForDeclaredBindings(waveLayout, waveWrites.data(), waveWrites.size());
        vkUpdateDescriptorSets(logicalDevice_, static_cast<uint32_t>(waveDeclared.size()), waveDeclared.data(), 0, nullptr);

        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = commandPool_; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateCommandBuffers(logicalDevice_, &cbai, &cmd), VK_SUCCESS);

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        ASSERT_EQ(vkBeginCommandBuffer(cmd, &bi), VK_SUCCESS);

        auto barrierToGeneral = [&](VkImage img) {
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            b.srcAccessMask = 0; b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        };
        barrierToGeneral(colorImg);
        // Temporary generated-face probe: make a no-write result distinguishable from a
        // successful imageStore, since newly allocated optimal images have undefined contents.
        VkClearColorValue generatedClear{{0.0f, 0.0f, 0.0f, 0.0f}};
        VkImageSubresourceRange generatedClearRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier generatedClearBarrier{};
        generatedClearBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        generatedClearBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        generatedClearBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        generatedClearBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        generatedClearBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        generatedClearBarrier.image = colorImg;
        generatedClearBarrier.subresourceRange = generatedClearRange;
        generatedClearBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        generatedClearBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                             1, &generatedClearBarrier);
        vkCmdClearColorImage(cmd, colorImg, VK_IMAGE_LAYOUT_GENERAL, &generatedClear,
                             1, &generatedClearRange);
        generatedClearBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        generatedClearBarrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                             1, &generatedClearBarrier);
        barrierToGeneral(idImg);
        barrierToGeneral(historyImg);
        barrierToGeneral(historyOutputImg);
        barrierToGeneral(worldPosImg);
        barrierToGeneral(worldPosOutputImg);
        barrierToGeneral(probeIrrImg);
        barrierToGeneral(probeVisImg);
        barrierToGeneral(skySphereImg);

        // Pass 1: march. Writes HitRecordBuffer (+ idOutputImage).
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, marchPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, marchPipelineLayout, 0, 1, &marchDescSet, 0, nullptr);
        vkCmdPushConstants(cmd, marchPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);

        // Buffer barrier: march writes the record that the visibility wave will read and update.
        VkBufferMemoryBarrier hitRecordBarrier{};
        hitRecordBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        hitRecordBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        hitRecordBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        hitRecordBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hitRecordBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hitRecordBarrier.buffer = hitRecordBuf; hitRecordBarrier.offset = 0; hitRecordBarrier.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 1, &hitRecordBarrier, 0, nullptr);

        // Pass 2: visibility wave. Reads scene/light inputs, traces the configured shadow rays,
        // and writes analytic visibility bits into HitRecordBuffer.shadowVisibility.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, wavePipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, wavePipelineLayout, 0, 1, &waveDescSet, 0, nullptr);
        vkCmdPushConstants(cmd, wavePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        // ShadowVisibilityWave.comp is a 1-D buffer pass: waveSlot() indexes
        // gl_GlobalInvocationID.x directly across the flattened hit-record array.
        vkCmdDispatch(cmd, (w * h + 63) / 64, 1, 1);

        // Visibility wave write -> shade read.
        hitRecordBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        hitRecordBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 1, &hitRecordBarrier, 0, nullptr);

        // Pass 3: generated render-system face. It consumes the generated FrameHitPayload
        // directly and owns ShadedRadiance at the plan-declared rgba16f image binding.
        GeneratedPushConstants generatedPc{};
        generatedPc.systemIndex = static_cast<uint32_t>(yeroket::render::RenderSystemId::CORE_SHADE_LAMBERT_GGX);
        generatedPc.extent[0] = w;
        generatedPc.extent[1] = h;
        generatedPc.frame = pc.accumFrameCount;
        generatedPc.cameraPosition = pc.cameraPos;
        generatedPc.cameraDirection = pc.cameraDir;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, generatedPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, generatedPipelineLayout,
                                0, 1, &generatedDescSet, 0, nullptr);
        VkBufferMemoryBarrier generatedProbeBarrier{};
        generatedProbeBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        generatedProbeBarrier.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
        generatedProbeBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        generatedProbeBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        generatedProbeBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        generatedProbeBarrier.buffer = generatedProbeBuf;
        generatedProbeBarrier.offset = 0;
        generatedProbeBarrier.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1,
                             &generatedProbeBarrier, 0, nullptr);
        vkCmdPushConstants(cmd, generatedPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(generatedPc), &generatedPc);
        // GeneratedRenderSystems.glsl is a 64x1 2-D workgroup; dispatch rows explicitly.
        vkCmdDispatch(cmd, (w + 63) / 64, h, 1);

        VkImageMemoryBarrier generatedImageBarrier{};
        generatedImageBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        generatedImageBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        generatedImageBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        generatedImageBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        generatedImageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        generatedImageBarrier.image = colorImg;
        generatedImageBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        generatedImageBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        generatedImageBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                             1, &generatedImageBarrier);

        VkImageMemoryBarrier generatedToTransfer = generatedImageBarrier;
        generatedToTransfer.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        generatedToTransfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                             1, &generatedToTransfer);
        VkBufferImageCopy generatedCopy{};
        generatedCopy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        generatedCopy.imageExtent = {w, h, 1};
        vkCmdCopyImageToBuffer(cmd, colorImg, VK_IMAGE_LAYOUT_GENERAL,
                               generatedDebugBuf, 1, &generatedCopy);
        VkImageMemoryBarrier transferToShade = generatedImageBarrier;
        transferToShade.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        transferToShade.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                             1, &transferToShade);

        // Pass 4: shade composite. Reads the generated image and preserves the existing
        // sky/optional-composite behavior.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, shadePipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, shadePipelineLayout, 0, 1, &shadeDescSet, 0, nullptr);
        vkCmdPushConstants(cmd, shadePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);

        VkImageMemoryBarrier toSrc{};
        toSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toSrc.oldLayout = VK_IMAGE_LAYOUT_GENERAL; toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.image = colorImg; toSrc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        toSrc.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toSrc);

        VkBuffer rgbaBuf = VK_NULL_HANDLE; VkDeviceMemory rgbaMem = VK_NULL_HANDLE;
        CreateHostBuffer(rgbaSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT, rgbaBuf, rgbaMem, false);
        VkBufferImageCopy colorCopy{};
        colorCopy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        colorCopy.imageExtent = {w, h, 1};
        vkCmdCopyImageToBuffer(cmd, colorImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rgbaBuf, 1, &colorCopy);

        ASSERT_EQ(vkEndCommandBuffer(cmd), VK_SUCCESS);

        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1; si.pCommandBuffers = &cmd;

        ASSERT_TRUE(softwareConfirmed_) << "ABORT: software device not confirmed; refusing vkQueueSubmit.";
        ASSERT_EQ(vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE), VK_SUCCESS);
        ASSERT_EQ(vkQueueWaitIdle(queue_), VK_SUCCESS);

        void* mappedGeneratedDebug = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, generatedDebugMem, 0, rgbaSize, 0,
                              &mappedGeneratedDebug), VK_SUCCESS);
        const auto* generatedHalfDebug = static_cast<const uint16_t*>(mappedGeneratedDebug);
        const size_t generatedCenter = (static_cast<size_t>(h / 2u) * w + w / 2u) * 4u;
        std::printf("[GENERATED-DEBUG] center rgba=(%g,%g,%g,%g)\n",
                    glm::unpackHalf1x16(generatedHalfDebug[generatedCenter + 0u]),
                    glm::unpackHalf1x16(generatedHalfDebug[generatedCenter + 1u]),
                    glm::unpackHalf1x16(generatedHalfDebug[generatedCenter + 2u]),
                    glm::unpackHalf1x16(generatedHalfDebug[generatedCenter + 3u]));
        vkUnmapMemory(logicalDevice_, generatedDebugMem);

        // Temporary r8 diagnosis: prove whether the migrated payload survives the
        // march/wave/generated/shade chain before attributing zero luma to the output image.
        // Remove after the native witness identifies the failing boundary.
        void* mappedHitDebug = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, hitRecordMem, 0, hitRecordSize, 0, &mappedHitDebug), VK_SUCCESS);
        const auto* hitWordsDebug = static_cast<const uint32_t*>(mappedHitDebug);
        const size_t centerWord = (static_cast<size_t>(h / 2u) * w + w / 2u) * 24u;
        std::printf("[HIT-DEBUG] center words: flags=%u instance=%u hitT=%g albedo=(%g,%g,%g) normal=(%g,%g,%g) pos=(%g,%g,%g) shadow=%u\n",
                    hitWordsDebug[centerWord + 5u], hitWordsDebug[centerWord + 6u],
                    *reinterpret_cast<const float*>(hitWordsDebug + centerWord + 7u),
                    *reinterpret_cast<const float*>(hitWordsDebug + centerWord + 0u),
                    *reinterpret_cast<const float*>(hitWordsDebug + centerWord + 1u),
                    *reinterpret_cast<const float*>(hitWordsDebug + centerWord + 2u),
                    *reinterpret_cast<const float*>(hitWordsDebug + centerWord + 8u),
                    *reinterpret_cast<const float*>(hitWordsDebug + centerWord + 9u),
                    *reinterpret_cast<const float*>(hitWordsDebug + centerWord + 10u),
                    *reinterpret_cast<const float*>(hitWordsDebug + centerWord + 16u),
                    *reinterpret_cast<const float*>(hitWordsDebug + centerWord + 17u),
                    *reinterpret_cast<const float*>(hitWordsDebug + centerWord + 18u),
                    hitWordsDebug[centerWord + 20u]);
        vkUnmapMemory(logicalDevice_, hitRecordMem);

        void* mappedRgba = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, rgbaMem, 0, rgbaSize, 0, &mappedRgba), VK_SUCCESS);
        // Preserve the test's byte-oriented luma interface while reading the generated half-float
        // output. Do not reinterpret the R16G16B16A16_SFLOAT payload as four UNORM bytes.
        const auto* halfPixels = static_cast<const uint16_t*>(mappedRgba);
        outRgba.assign(static_cast<size_t>(w) * h * 4, 0);
        for (size_t i = 0; i < outRgba.size(); ++i) {
            const float value = glm::unpackHalf1x16(halfPixels[i]);
            outRgba[i] = static_cast<uint8_t>(glm::clamp(value * 255.0f, 0.0f, 255.0f));
        }
        vkUnmapMemory(logicalDevice_, rgbaMem);

        if (outSelections != nullptr) {
            ReadSelectionPixels(idImg, w, h, *selectionPixelIndices, *outSelections);
        }

        vkDeviceWaitIdle(logicalDevice_);
        vkDestroyBuffer(logicalDevice_, rgbaBuf, nullptr); vkFreeMemory(logicalDevice_, rgbaMem, nullptr);
        vkDestroyBuffer(logicalDevice_, generatedDebugBuf, nullptr); vkFreeMemory(logicalDevice_, generatedDebugMem, nullptr);
        vkDestroyBuffer(logicalDevice_, generatedProbeBuf, nullptr); vkFreeMemory(logicalDevice_, generatedProbeMem, nullptr);
        vkDestroyDescriptorPool(logicalDevice_, marchDescPool, nullptr);
        vkDestroyDescriptorPool(logicalDevice_, shadeDescPool, nullptr);
        vkDestroyDescriptorPool(logicalDevice_, waveDescPool, nullptr);
        vkDestroyDescriptorPool(logicalDevice_, generatedDescPool, nullptr);
        vkDestroyPipeline(logicalDevice_, marchPipeline, nullptr);
        vkDestroyPipeline(logicalDevice_, shadePipeline, nullptr);
        vkDestroyPipeline(logicalDevice_, wavePipeline, nullptr);
        vkDestroyPipeline(logicalDevice_, generatedPipeline, nullptr);
        vkDestroyPipelineLayout(logicalDevice_, marchPipelineLayout, nullptr);
        vkDestroyPipelineLayout(logicalDevice_, shadePipelineLayout, nullptr);
        vkDestroyPipelineLayout(logicalDevice_, wavePipelineLayout, nullptr);
        vkDestroyPipelineLayout(logicalDevice_, generatedPipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(logicalDevice_, marchDsl, nullptr);
        vkDestroyDescriptorSetLayout(logicalDevice_, shadeDsl, nullptr);
        vkDestroyDescriptorSetLayout(logicalDevice_, waveDsl, nullptr);
        vkDestroyDescriptorSetLayout(logicalDevice_, generatedDsl, nullptr);
        vkDestroyShaderModule(logicalDevice_, marchModule, nullptr);
        vkDestroyShaderModule(logicalDevice_, shadeModule, nullptr);
        vkDestroyShaderModule(logicalDevice_, waveModule, nullptr);
        vkDestroyShaderModule(logicalDevice_, generatedModule, nullptr);
        vkDestroyImageView(logicalDevice_, colorView, nullptr);
        vkDestroyImageView(logicalDevice_, idView, nullptr);
        vkDestroyImageView(logicalDevice_, historyView, nullptr);
        vkDestroyImageView(logicalDevice_, historyOutputView, nullptr);
        vkDestroyImageView(logicalDevice_, worldPosView, nullptr);
        vkDestroyImageView(logicalDevice_, worldPosOutputView, nullptr);
        vkDestroyImageView(logicalDevice_, probeIrrView, nullptr);
        vkDestroyImageView(logicalDevice_, probeVisView, nullptr);
        vkDestroyImageView(logicalDevice_, skySphereView, nullptr);
        vkDestroyImage(logicalDevice_, colorImg, nullptr); vkFreeMemory(logicalDevice_, colorMem, nullptr);
        vkDestroyImage(logicalDevice_, idImg, nullptr);    vkFreeMemory(logicalDevice_, idMem, nullptr);
        vkDestroyImage(logicalDevice_, historyImg, nullptr); vkFreeMemory(logicalDevice_, historyMem, nullptr);
        vkDestroyImage(logicalDevice_, historyOutputImg, nullptr); vkFreeMemory(logicalDevice_, historyOutputMem, nullptr);
        vkDestroyImage(logicalDevice_, worldPosImg, nullptr); vkFreeMemory(logicalDevice_, worldPosMem, nullptr);
        vkDestroyImage(logicalDevice_, worldPosOutputImg, nullptr); vkFreeMemory(logicalDevice_, worldPosOutputMem, nullptr);
        vkDestroyImage(logicalDevice_, probeIrrImg, nullptr); vkFreeMemory(logicalDevice_, probeIrrMem, nullptr);
        vkDestroyImage(logicalDevice_, probeVisImg, nullptr); vkFreeMemory(logicalDevice_, probeVisMem, nullptr);
        vkDestroyImage(logicalDevice_, skySphereImg, nullptr); vkFreeMemory(logicalDevice_, skySphereMem, nullptr);
        vkDestroyBuffer(logicalDevice_, traceBuf, nullptr);   vkFreeMemory(logicalDevice_, traceMem, nullptr);
        vkDestroyBuffer(logicalDevice_, counterBuf, nullptr); vkFreeMemory(logicalDevice_, counterMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyNodes, nullptr);   vkFreeMemory(logicalDevice_, dummyNodesMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyBricks, nullptr);  vkFreeMemory(logicalDevice_, dummyBricksMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyMats, nullptr);    vkFreeMemory(logicalDevice_, dummyMatsMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyConfig, nullptr);  vkFreeMemory(logicalDevice_, dummyConfigMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummySdf, nullptr);     vkFreeMemory(logicalDevice_, dummySdfMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyLookup, nullptr);  vkFreeMemory(logicalDevice_, dummyLookupMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyMip, nullptr);     vkFreeMemory(logicalDevice_, dummyMipMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyTierRef, nullptr); vkFreeMemory(logicalDevice_, dummyTierRefMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyIter, nullptr);    vkFreeMemory(logicalDevice_, dummyIterMem, nullptr);
        vkDestroyBuffer(logicalDevice_, instBuf, nullptr);      vkFreeMemory(logicalDevice_, instMem, nullptr);
        vkDestroyBuffer(logicalDevice_, transformBuf, nullptr); vkFreeMemory(logicalDevice_, transformMem, nullptr);
        vkDestroyBuffer(logicalDevice_, lightBuf, nullptr);     vkFreeMemory(logicalDevice_, lightMem, nullptr);
        vkDestroyBuffer(logicalDevice_, generatedCelBuf, nullptr); vkFreeMemory(logicalDevice_, generatedCelMem, nullptr);
        vkDestroyBuffer(logicalDevice_, generatedLightsBuf, nullptr); vkFreeMemory(logicalDevice_, generatedLightsMem, nullptr);
        vkDestroyBuffer(logicalDevice_, generatedUvBuf, nullptr); vkFreeMemory(logicalDevice_, generatedUvMem, nullptr);
        vkDestroyBuffer(logicalDevice_, hitRecordBuf, nullptr); vkFreeMemory(logicalDevice_, hitRecordMem, nullptr);
        vkDestroyBuffer(logicalDevice_, shadowBuf, nullptr);    vkFreeMemory(logicalDevice_, shadowMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummySkipMask, nullptr); vkFreeMemory(logicalDevice_, dummySkipMaskMem, nullptr);
        vkDestroyBuffer(logicalDevice_, accumBuf, nullptr); vkFreeMemory(logicalDevice_, accumMem, nullptr);
        vkDestroyBuffer(logicalDevice_, prevCameraBuf, nullptr); vkFreeMemory(logicalDevice_, prevCameraMem, nullptr);
        vkDestroyBuffer(logicalDevice_, reservoirCfgBuf, nullptr); vkFreeMemory(logicalDevice_, reservoirCfgMem, nullptr);
        vkDestroyBuffer(logicalDevice_, lightTreeBuf, nullptr); vkFreeMemory(logicalDevice_, lightTreeMem, nullptr);
        vkDestroyBuffer(logicalDevice_, reservoirA, nullptr); vkFreeMemory(logicalDevice_, reservoirAMem, nullptr);
        vkDestroyBuffer(logicalDevice_, reservoirB, nullptr); vkFreeMemory(logicalDevice_, reservoirBMem, nullptr);
        vkDestroyBuffer(logicalDevice_, spatialDebugBuf, nullptr); vkFreeMemory(logicalDevice_, spatialDebugMem, nullptr);
        vkDestroyBuffer(logicalDevice_, ddgiDebugBuf, nullptr); vkFreeMemory(logicalDevice_, ddgiDebugMem, nullptr);
        vkDestroyBuffer(logicalDevice_, probeGridBuf, nullptr); vkFreeMemory(logicalDevice_, probeGridMem, nullptr);
    }
};

namespace {

// A single directional light pointing "up and toward the camera" (matches Lighting.glsl's
// legacy hardcoded default direction convention: direction_or_position is the direction
// AWAY from the surface toward the light).
LightingConfigCpu MakeLighting(const glm::vec3& lightDir) {
    LightingConfigCpu cfg{};
    cfg.lightCount = 1u;
    cfg.ambientIntensity = 0.05f;  // low ambient so shadowed vs lit is visually decisive
    cfg.lights[0].direction_or_positionX = lightDir.x;
    cfg.lights[0].direction_or_positionY = lightDir.y;
    cfg.lights[0].direction_or_positionZ = lightDir.z;
    cfg.lights[0].kind = 0u;  // directional
    cfg.lights[0].radianceX = 1.0f;
    cfg.lights[0].radianceY = 1.0f;
    cfg.lights[0].radianceZ = 1.0f;
    cfg.lights[0].range = 0.0f;
    return cfg;
}

LightingConfigCpu MakePointLighting(const glm::vec3& lightPosition, const glm::vec3& radiance,
                                    float range, float ambientIntensity) {
    LightingConfigCpu cfg{};
    cfg.lightCount = 1u;
    cfg.ambientIntensity = ambientIntensity;
    cfg.lights[0].direction_or_positionX = lightPosition.x;
    cfg.lights[0].direction_or_positionY = lightPosition.y;
    cfg.lights[0].direction_or_positionZ = lightPosition.z;
    cfg.lights[0].kind = 1u;  // point
    cfg.lights[0].radianceX = radiance.x;
    cfg.lights[0].radianceY = radiance.y;
    cfg.lights[0].radianceZ = radiance.z;
    cfg.lights[0].range = range;
    return cfg;
}

ShadowConfigCpu MakeShadow(bool enabled) {
    ShadowConfigCpu cfg{};
    cfg.enabled = enabled ? 1u : 0u;
    cfg.raysPerLight = 1u;
    cfg.maxShadowDistance = 1000.0f;
    cfg.biasEpsilon = 0.02f;
    return cfg;
}

}  // namespace

// ---------------------------------------------------------------------------
// The decisive test: an occluder sphere sits directly between a target sphere's
// camera-facing point and the light. With shadows enabled, that pixel must render
// dark (occluded classification agrees with the CPU reference); a second, unoccluded
// "litControl" sphere in the same frame must stay bright — proving the test isolates
// real occlusion, not a global darkening.
// ---------------------------------------------------------------------------
// @last-pass: 2026-09-01
void ShadowCorrectnessTest::VerifyDirectionalShadow(bool registeredRecipes) {
    std::cout << "[ lavapipe ] selected physical device: '" << selectedDeviceName_
              << "' (software rasterizer confirmed)\n";
    ASSERT_TRUE(softwareConfirmed_);

    // Light comes from +Y (straight overhead) — an occluder placed directly above the
    // target's north pole casts a shadow onto that exact point, independent of camera
    // azimuth. Both target and litControl are on the ground plane; only target has an
    // occluder above it.
    const glm::vec3 lightDir = glm::normalize(glm::vec3(0.0f, 1.0f, 0.0f));

    const glm::vec3 targetCenter(0.0f, 0.0f, 0.0f);
    const float targetRadius = 3.0f;
    const glm::vec3 occluderCenter(0.0f, targetRadius + 4.0f, 0.0f);  // directly above target
    const float occluderRadius = 2.0f;

    const glm::vec3 litControlCenter(12.0f, 0.0f, 0.0f);  // far to the side, no occluder above it
    const float litControlRadius = 3.0f;

    std::vector<Vixen::SVO::BodyInstanceGpu> instances = {
        MakeProceduralSphere(targetCenter, targetRadius, 0.9f, 0.9f, 0.9f),        // slot 0: target
        MakeProceduralSphere(occluderCenter, occluderRadius, 0.2f, 0.2f, 0.2f),    // slot 1: occluder
        MakeProceduralSphere(litControlCenter, litControlRadius, 0.9f, 0.9f, 0.9f),// slot 2: control
    };

    Vixen::SVO::RecipeRegistry registry;
    if (registeredRecipes) {
        for (size_t i = 0; i < instances.size(); ++i) {
            Vixen::SVO::RecipeRegistry::RecipeEntry entry{};
            Vixen::SVO::Recipe::SdfInstruction sphere{};
            sphere.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Sphere);
            sphere.data[3] = instances[i].material.recipeParams[0];
            entry.bytecode = {sphere};
            entry.boundRadius = sphere.data[3] + 0.01f;
            entry.stepRelaxation = 0.9f;
            const uint32_t recipeId = 2u + static_cast<uint32_t>(i);
            ASSERT_EQ(registry.Register(recipeId, entry), Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
            instances[i].material.recipeId = recipeId;
        }
    }
    const auto* recipes = registeredRecipes ? &registry : nullptr;

    // GEOMETRY FIX (2026-08-03): the camera used to sit at surfacePoint+(0,0,20) aimed at the
    // sphere CENTER -- but "aim at center from a point offset along the surface normal" only
    // actually LANDS on that surface point when the offset axis and the normal axis are the
    // SAME axis. Here they were perpendicular (offset along +Z, normal along +Y for target /
    // +Z for litControl's OWN offset, but computed independently of where the ray actually
    // lands) -- so neither dispatch ever sampled anywhere near its claimed "north pole"; the
    // real ray-sphere hit was NdotL~0.15 (target) / NdotL~0.0 (litControl) against an
    // overhead light, never the "nearly head-on" this test's own assertions assume. Fixed by
    // deriving the camera from a 30-degree-off-+Y offset (between +Y and +Z) for BOTH spheres:
    // verified independently (ray-sphere + ray-vs-occluder analytic checks) this keeps the
    // camera's own sightline clear of the occluder (occluder centered directly above target,
    // only ~30 degrees off +Y at its 2-unit radius), keeps target'S SHADOW ray genuinely
    // occluded (straight up from the near-+Y-facing hit point still passes through the
    // occluder), keeps litControl genuinely UNoccluded, and gets NdotL~0.87 for both --
    // strongly lit, not grazing. The hit point is computed via the SAME analytic ray-sphere
    // formula RaySphereHit uses (not assumed), so ReferenceOccluded below checks the EXACT
    // point the camera ray actually lands on, not a different unreachable point.
    auto rayHitPoint = [](const glm::vec3& origin, const glm::vec3& dir,
                          const glm::vec3& center, float radius) {
        const glm::vec3 oc = origin - center;
        const float b = glm::dot(oc, dir);
        const float c = glm::dot(oc, oc) - radius * radius;
        const float t = -b - std::sqrt(b * b - c);  // near intersection (b*b-c > 0 by construction)
        return origin + dir * t;
    };
    constexpr float kCameraAngleDeg = 30.0f;  // between +Y (light) and +Z; see comment above
    const glm::vec3 cameraOffsetDir = glm::normalize(glm::vec3(
        0.0f, std::cos(glm::radians(kCameraAngleDeg)), std::sin(glm::radians(kCameraAngleDeg))));

    const glm::vec3 eyeTarget = targetCenter + cameraOffsetDir * 20.0f;
    const glm::vec3 dirTarget = glm::normalize(targetCenter - eyeTarget);
    const glm::vec3 targetSurfacePoint = rayHitPoint(eyeTarget, dirTarget, targetCenter, targetRadius);
    const glm::vec3 targetNormal = glm::normalize(targetSurfacePoint - targetCenter);

    const glm::vec3 eyeLit = litControlCenter + cameraOffsetDir * 20.0f;
    const glm::vec3 dirLit = glm::normalize(litControlCenter - eyeLit);
    const glm::vec3 litSurfacePoint = rayHitPoint(eyeLit, dirLit, litControlCenter, litControlRadius);
    const glm::vec3 litNormal = glm::normalize(litSurfacePoint - litControlCenter);

    const glm::vec3 worldUp(0.0f, 1.0f, 0.0f);
    auto makeCamera = [&](const glm::vec3& eye, const glm::vec3& dir, int32_t instanceCount) {
        glm::vec3 up = worldUp;
        glm::vec3 right = glm::cross(dir, up);
        if (glm::length(right) < 1e-4f) { up = glm::vec3(0.0f, 0.0f, 1.0f); right = glm::cross(dir, up); }
        right = glm::normalize(right);
        up = glm::normalize(glm::cross(right, dir));
        PushConstants pc{};
        pc.accumFrameCount = 1u;
        pc.debugTargetPixel = glm::ivec2(-1, -1);
        pc.cameraPos = eye; pc.time = 0.0f;
        pc.cameraDir = dir; pc.fov = 1.0f;  // narrow FOV: dead-center pixel maps ~exactly to the surface point
        pc.cameraUp = up; pc.aspect = 1.0f;
        pc.cameraRight = right; pc.debugMode = 0;
        pc.raySizeCoef = 0.0f; pc.raySizeBias = 0.0f;
        pc.instanceCount = instanceCount;
        return pc;
    };

    constexpr uint32_t kW = 8, kH = 8;  // small; only the dead-center pixel is checked
    const uint32_t centerX = kW / 2, centerY = kH / 2;

    LightingConfigCpu lighting = MakeLighting(lightDir);
    if (registeredRecipes) {
        // Only the last declared slot carries energy: a lost high visibility bit
        // would wrongly darken the lit control despite a correct first four bits.
        const uint32_t last = static_cast<uint32_t>(std::size(lighting.lights) - 1);
        const auto light = lighting.lights[0];
        for (uint32_t i = 0; i <= last; ++i) {
            lighting.lights[i] = light;
            lighting.celSpillPurposeScales[i] = 1.0f;
            if (i != last)
                lighting.lights[i].radianceX = lighting.lights[i].radianceY = lighting.lights[i].radianceZ = 0.0f;
        }
        lighting.lightCount = last + 1;
    }

    // --- Reference: independent CPU ray-vs-sphere occlusion check ---
    const std::vector<glm::vec3> centers = {targetCenter, occluderCenter, litControlCenter};
    const std::vector<float> radii = {targetRadius, occluderRadius, litControlRadius};
    const float biasEps = 0.02f, maxDist = 1000.0f;

    const bool targetShouldBeOccluded =
        ReferenceOccluded(targetSurfacePoint, targetNormal, lightDir, biasEps, maxDist,
                          centers, radii, /*skipIndex=*/0);
    const bool litShouldBeOccluded =
        ReferenceOccluded(litSurfacePoint, litNormal, lightDir, biasEps, maxDist,
                          centers, radii, /*skipIndex=*/2);

    ASSERT_TRUE(targetShouldBeOccluded) << "test setup bug: the reference itself says target is NOT occluded";
    ASSERT_FALSE(litShouldBeOccluded) << "test setup bug: the reference itself says litControl IS occluded";

    // --- Real shader dispatch: shadows ENABLED ---
    // RenderSceneShaded (not the plain RenderScene): the march alone no longer writes colour
    // (see this file's ROOT CAUSE comment up top) — dispatch march -> ShadowVisibilityWave.comp
    // -> SpatialReuseShade.comp, the real current production chain, and read colour back from
    // the shade pass.
    const ShadowConfigCpu shadowOn = MakeShadow(true);
    std::vector<uint8_t> rgbaTarget, rgbaLit;
    ASSERT_NO_FATAL_FAILURE(RenderSceneShaded(instances, lighting, shadowOn,
        makeCamera(eyeTarget, dirTarget, static_cast<int32_t>(instances.size())), kW, kH, rgbaTarget, nullptr, nullptr, recipes));
    ASSERT_NO_FATAL_FAILURE(RenderSceneShaded(instances, lighting, shadowOn,
        makeCamera(eyeLit, dirLit, static_cast<int32_t>(instances.size())), kW, kH, rgbaLit, nullptr, nullptr, recipes));

    auto luminance = [&](const std::vector<uint8_t>& rgba, uint32_t x, uint32_t y, uint32_t w) {
        const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
        return (static_cast<int>(rgba[idx + 0]) + rgba[idx + 1] + rgba[idx + 2]) / 3;
    };

    const int targetLuma = luminance(rgbaTarget, centerX, centerY, kW);
    const int litLuma    = luminance(rgbaLit, centerX, centerY, kW);
    std::printf("[SHADOW-CORRECTNESS] target(occluded expected) luma=%d | litControl(unoccluded expected) luma=%d\n",
                targetLuma, litLuma);

    // The occluded target's dead-center pixel must be substantially darker than the
    // unoccluded control's (ambient-only vs ambient+direct) — the shader agreeing with
    // the independent CPU reference's occlusion classification.
    EXPECT_LT(targetLuma, litLuma - 20)
        << "occluded target pixel is not meaningfully darker than the unoccluded control; "
           "shader's shadow classification disagrees with the CPU reference";

    // Sanity: the occluded pixel is still non-black (ambient term survives) and the lit
    // pixel is bright (direct light landed, matching evalBRDF*radiance*NdotL — near
    // dead-center the light is nearly head-on for both spheres' facing normals).
    EXPECT_GT(targetLuma, 0) << "occluded pixel is pure black — ambient term missing";
    EXPECT_GT(litLuma, 60) << "unoccluded control pixel is too dark for a direct hit";

    // --- Control: shadows DISABLED — the target pixel must brighten back up (same
    // unshadowed direct term the litControl pixel already gets), proving the darkening
    // above was caused by the shadow term, not some other scene difference. ---
    const ShadowConfigCpu shadowOff = MakeShadow(false);
    std::vector<uint8_t> rgbaTargetNoShadow;
    ASSERT_NO_FATAL_FAILURE(RenderSceneShaded(instances, lighting, shadowOff,
        makeCamera(eyeTarget, dirTarget, static_cast<int32_t>(instances.size())), kW, kH, rgbaTargetNoShadow, nullptr, nullptr, recipes));
    const int targetLumaNoShadow = luminance(rgbaTargetNoShadow, centerX, centerY, kW);
    std::printf("[SHADOW-CORRECTNESS] target with shadows DISABLED luma=%d\n", targetLumaNoShadow);
    EXPECT_GT(targetLumaNoShadow, targetLuma + 20)
        << "disabling shadows did not brighten the previously-occluded pixel";
}

TEST_F(ShadowCorrectnessTest, OccludedPixelMatchesCpuReferenceShadowRay) {
    VerifyDirectionalShadow(false);
}

TEST_F(ShadowCorrectnessTest, RegisteredRecipesCastAndReceiveThroughLastDeclaredLight) {
    VerifyDirectionalShadow(true);
}

TEST_F(ShadowCorrectnessTest, CelPointLightFalloffAndPurposeRemainLocalThroughLastSlot) {
    // Hold albedo, normal, band and view angle constant. Radial distance is the
    // only changing input, so other scene lights cannot conceal broken falloff.
    constexpr uint32_t width = 8, height = 8;
    const glm::vec3 source(0.0f);
    const glm::vec3 albedo(0.35f, 0.18f, 0.08f);
    const uint32_t last = static_cast<uint32_t>(std::size(LightingConfigCpu{}.lights)-1);
    for (const uint32_t slot : {0u, last}) {
        float previousLuma = 1000.0f;
        for (const float fraction : {0.20f, 0.45f, 0.70f, 1.05f}) {
            constexpr float range = 8.0f;
            const glm::vec3 center(0.0f, 0.0f, -(fraction*range+1.0f));
            const auto target = MakeProceduralSphere(center, 1.0f, albedo.r, albedo.g, albedo.b);
            auto lighting = MakePointLighting(source, glm::vec3(0.8f, 0.6f, 0.3f), range, 0.05f);
            const auto light = lighting.lights[0];
            for (uint32_t i = 0; i <= slot; ++i) {
                lighting.lights[i] = light;
                lighting.celSpillPurposeScales[i] = 4.0f;
                if (i != slot) lighting.lights[i].radianceX =
                    lighting.lights[i].radianceY = lighting.lights[i].radianceZ = 0.0f;
            }
            lighting.lightCount = slot+1;
            lighting.celBandCount = 4u;
            lighting.celShadowThreshold = 0.2f;
            lighting.celLitThreshold = 0.7f;
            lighting.celRampSoftness = 0.05f;
            lighting.celLitHueShiftDegrees = 18.0f;
            lighting.celShadowHueShiftDegrees = -18.0f;
            lighting.celBandFalloffStart = 100.0f;
            lighting.celBandFalloffEnd = 200.0f;
            lighting.celLightSpillScale = 0.012f;
            PushConstants pc{};
            pc.cameraPos = center + glm::vec3(0, 0, 20);
            pc.cameraDir = glm::vec3(0, 0, -1);
            pc.cameraUp = glm::vec3(0, 1, 0);
            pc.cameraRight = glm::vec3(1, 0, 0);
            pc.fov = 1.0f;
            pc.aspect = 1.0f;
            pc.instanceCount = 1;
            std::vector<uint8_t> rgba;
            ASSERT_NO_FATAL_FAILURE(RenderSceneShaded({target}, lighting, MakeShadow(true),
                pc, width, height, rgba));
            const size_t offset = (height/2*width+width/2)*4;
            const float luminance = .2126f*rgba[offset]+.7152f*rgba[offset+1]+.0722f*rgba[offset+2];
            std::printf("[CEL-RADIAL] slot=%u distance/range=%.2f luma=%.3f\n", slot, fraction, luminance);
            EXPECT_LT(luminance, previousLuma);
            previousLuma = luminance;
            if (fraction > 1.0f) EXPECT_LT(luminance, 6.0f) << "out-of-range receiver must be ambient-only";
        }
    }
}

TEST_F(ShadowCorrectnessTest, EmissivePointLightFacesThreeBodiesTowardTheStar) {
    ASSERT_TRUE(softwareConfirmed_);

    const glm::vec3 starCenter(64.0f, 64.0f, 64.0f);
    const glm::vec3 starColor(1.0f, 0.72f, 0.24f);
    constexpr float kStarEmission = 16.0f;
    constexpr float kLightRange = 100.0f;
    auto star = MakeProceduralSphere(starCenter, 8.0f, starColor.x, starColor.y, starColor.z);
    star.material.recipeParams[3] = kStarEmission;
    const LightingConfigCpu lighting = MakePointLighting(
        Vixen::SVO::TransformPoint(star.transform.localToWorld, glm::vec3(0.0f)),
        starColor * kStarEmission, kLightRange, 0.04f);
    const ShadowConfigCpu shadows = MakeShadow(true);

    const glm::vec3 bodyCenters[] = {
        starCenter + glm::vec3(-23.0f, 12.0f, -25.0f),
        starCenter + glm::vec3(23.0f, 12.0f, -25.0f),
        starCenter + glm::vec3(23.0f, -14.0f, -25.0f),
    };
    const glm::vec3 configuredPosition(lighting.lights[0].direction_or_positionX,
                                       lighting.lights[0].direction_or_positionY,
                                       lighting.lights[0].direction_or_positionZ);

    constexpr uint32_t kW = 8, kH = 8;
    const auto centerLuma = [](const std::vector<uint8_t>& rgba) {
        const size_t idx = (static_cast<size_t>(kH / 2) * kW + kW / 2) * 4;
        return (static_cast<int>(rgba[idx]) + static_cast<int>(rgba[idx + 1]) +
                static_cast<int>(rgba[idx + 2])) / 3;
    };

    for (uint32_t i = 0; i < 3; ++i) {
        const glm::vec3 expectedDirection = glm::normalize(starCenter - bodyCenters[i]);
        const glm::vec3 actualDirection = glm::normalize(configuredPosition - bodyCenters[i]);
        EXPECT_NEAR(actualDirection.x, expectedDirection.x, 1e-6f);
        EXPECT_NEAR(actualDirection.y, expectedDirection.y, 1e-6f);
        EXPECT_NEAR(actualDirection.z, expectedDirection.z, 1e-6f);
        std::printf("[STARLIGHT-DIRECTION] body=%u star-minus-body=(%.4f, %.4f, %.4f)\n",
                    i, actualDirection.x, actualDirection.y, actualDirection.z);

        const glm::vec3 cameraOffsetDir = glm::normalize(
            expectedDirection + glm::vec3(0.0f, 0.0f, 0.2f));
        const glm::vec3 eye = bodyCenters[i] + cameraOffsetDir * 20.0f;
        const glm::vec3 direction = glm::normalize(bodyCenters[i] - eye);
        const glm::vec3 worldUp(0.0f, 1.0f, 0.0f);
        glm::vec3 right = glm::normalize(glm::cross(direction, worldUp));
        const glm::vec3 up = glm::normalize(glm::cross(right, direction));
        PushConstants pc{};
        pc.accumFrameCount = 1u;
        pc.debugTargetPixel = glm::ivec2(-1, -1);
        pc.cameraPos = eye; pc.time = 0.0f;
        pc.cameraDir = direction; pc.fov = 1.0f;
        pc.cameraUp = up; pc.aspect = 1.0f;
        pc.cameraRight = right; pc.debugMode = 0;
        pc.raySizeCoef = 0.0f; pc.raySizeBias = 0.0f;
        pc.instanceCount = 2;

        auto rotatedBody = MakeProceduralSphere(bodyCenters[i], 5.0f, 0.9f, 0.9f, 0.9f);
        const glm::mat4 rotatedBodyLocalToWorld =
            glm::translate(glm::mat4(1.0f), bodyCenters[i]) *
            glm::rotate(glm::mat4(1.0f), glm::radians(53.0f), glm::normalize(glm::vec3(0.4f, 0.7f, 0.2f))) *
            glm::scale(glm::mat4(1.0f), glm::vec3(1.25f, 0.8f, 1.0f));
        Vixen::SVO::SetInstanceTransform(rotatedBody, rotatedBodyLocalToWorld);
        const std::vector<Vixen::SVO::BodyInstanceGpu> instances = {star, rotatedBody};
        std::vector<uint8_t> rgba;
        ASSERT_NO_FATAL_FAILURE(RenderSceneShaded(instances, lighting, shadows, pc, kW, kH, rgba));
        const int luma = centerLuma(rgba);
        std::printf("[STARLIGHT-DIRECTION] body=%u facing-surface luma=%d\n", i, luma);
        EXPECT_GT(luma, 60) << "point light did not illuminate the surface facing the emissive star";
    }
}

// Uses the first star/planet/camera tuple from EmissivePointLightFacesThreeBodiesTowardTheStar.
// Searches the 8x8 output for a pixel whose rendered brightness and production pick identify
// the same lit planet from this march -> visibility -> shade dispatch and live RG32 pick image.
TEST_F(ShadowCorrectnessTest, EmissivePointLightPickReturnsTheLitBodyInstance) {
    ASSERT_TRUE(softwareConfirmed_);

    const glm::vec3 starCenter(64.0f, 64.0f, 64.0f);
    const glm::vec3 starColor(1.0f, 0.72f, 0.24f);
    constexpr float kStarEmission = 16.0f;
    constexpr float kLightRange = 100.0f;
    auto star = MakeProceduralSphere(starCenter, 8.0f, starColor.x, starColor.y, starColor.z);
    star.material.recipeParams[3] = kStarEmission;
    const glm::vec3 bodyCenter = starCenter + glm::vec3(-23.0f, 12.0f, -25.0f);
    const LightingConfigCpu lighting = MakePointLighting(
        starCenter, starColor * kStarEmission, kLightRange, 0.04f);
    const ShadowConfigCpu shadows = MakeShadow(true);

    const glm::vec3 expectedDirection = glm::normalize(starCenter - bodyCenter);
    const glm::vec3 cameraOffsetDir = glm::normalize(
        expectedDirection + glm::vec3(0.0f, 0.0f, 0.2f));
    const glm::vec3 eye = bodyCenter + cameraOffsetDir * 20.0f;
    const glm::vec3 direction = glm::normalize(bodyCenter - eye);
    const glm::vec3 worldUp(0.0f, 1.0f, 0.0f);
    const glm::vec3 right = glm::normalize(glm::cross(direction, worldUp));
    const glm::vec3 up = glm::normalize(glm::cross(right, direction));

    PushConstants pc{};
    pc.accumFrameCount = 1u;
    pc.debugTargetPixel = glm::ivec2(-1, -1);
    pc.cameraPos = eye; pc.time = 0.0f;
    pc.cameraDir = direction; pc.fov = 1.0f;
    pc.cameraUp = up; pc.aspect = 1.0f;
    pc.cameraRight = right; pc.debugMode = 0;
    pc.raySizeCoef = 0.0f; pc.raySizeBias = 0.0f;
    pc.instanceCount = 2;

    const std::vector<Vixen::SVO::BodyInstanceGpu> instances = {
        star,
        MakeProceduralSphere(bodyCenter, 5.0f, 0.9f, 0.9f, 0.9f),
    };
    constexpr uint32_t kW = 8, kH = 8;
    std::vector<uint32_t> selectionPixels(kW * kH);
    for (uint32_t pixel = 0; pixel < selectionPixels.size(); ++pixel) {
        selectionPixels[pixel] = pixel;
    }
    std::vector<uint8_t> rgba;
    std::vector<SelectionCandidate> selections;
    ASSERT_NO_FATAL_FAILURE(RenderSceneShaded(instances, lighting, shadows, pc, kW, kH, rgba,
                                               &selectionPixels, &selections));

    ASSERT_EQ(selections.size(), selectionPixels.size());
    uint32_t litBodyPixel = UINT32_MAX;
    int litBodyLuma = 0;
    for (uint32_t pixel = 0; pixel < selections.size(); ++pixel) {
        const size_t offset = static_cast<size_t>(pixel) * 4;
        const int luma = (static_cast<int>(rgba[offset]) +
                          static_cast<int>(rgba[offset + 1]) +
                          static_cast<int>(rgba[offset + 2])) / 3;
        if (luma > 60 && selections[pixel].hit &&
            selections[pixel].instanceIndex == std::optional<uint32_t>{1u}) {
            litBodyPixel = pixel;
            litBodyLuma = luma;
            break;
        }
    }

    ASSERT_NE(litBodyPixel, UINT32_MAX)
        << "no pixel was both visibly lit and picked as body instance 1";
    EXPECT_GT(litBodyLuma, 60);
    EXPECT_TRUE(selections[litBodyPixel].hit);
    ASSERT_TRUE(selections[litBodyPixel].instanceIndex.has_value());
    EXPECT_EQ(*selections[litBodyPixel].instanceIndex, 1u)
        << "the live RG32 pick target must preserve the lit planet's body-instance index";
}
