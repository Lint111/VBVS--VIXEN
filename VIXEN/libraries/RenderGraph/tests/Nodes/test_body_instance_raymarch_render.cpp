/**
 * @file test_body_instance_raymarch_render.cpp
 * @brief Render the REAL GPU ray-march shader (BodyInstanceRayMarch.comp) to a PNG.
 *        The decisive crack test.
 *
 * The CPU reference renderer (cpu_body_render_main.cpp) draws the SP2 body scene by
 * the SVO library's CPU castRay path and shows dark "+" brick-boundary cracks at the
 * close-up. This test runs the ACTUAL shipped compute shader against the SAME octree
 * GPU buffers + the SAME synthetic scene + the SAME NEAR camera, so the two PNGs are
 * directly comparable: does the shipped renderer crack the same way, or render clean?
 *
 * ===========================================================================
 *  DEVICE SELECTION (identical contract to test_body_octree_lifetime.cpp)
 * ===========================================================================
 * Uses VixenSelectWslGpuIcd() so this runs on Mesa-Dozen (the real GPU) when
 * provisioned on WSL2, falling back to lavapipe otherwise — see
 * test_body_octree_lifetime.cpp's file header for the 2026-07-04 re-verification
 * that both paths are safe. A real discrete/integrated GPU is now PREFERRED, with
 * software (lavapipe/llvmpipe) or Dozen used only as a fallback when no real GPU is
 * visible — the earlier software/Dozen-only gate was a lavapipe-era artifact that
 * made this test unable to run on real hardware. Either way the picker still
 * hard-asserts it selected some usable device before ANY vkQueueSubmit; an
 * environment with none fails the test loud rather than risk it.
 *
 * Run: ./test_body_instance_raymarch_render
 *   (set VK_ICD_FILENAMES explicitly to force a specific ICD, e.g. for comparison.)
 *
 * Output: /tmp/glsl_shader_near.png  (512x512 RGBA8, the shipped shader's NEAR view).
 *
 * The SPIR-V is compiled at BUILD time by glslc (CMake custom command) and its path is
 * passed in via the GLSL_RAYMARCH_SPV compile definition.
 */

#include "ScopedEnvironment.h"
#include <gtest/gtest.h>
#include "merged/BodyInstanceRayMarch-SDI.layout.g.h"

#include "Nodes/BodyOctreeSceneNode.h"
#include "Nodes/VoxelSelectionProviderNode.h"
#include "Data/Nodes/BodyOctreeSceneNodeConfig.h"
#include "Data/Nodes/VoxelSelectionProviderNodeConfig.h"
#include "Data/Nodes/FrameSyncNodeConfig.h"
#include "Data/Core/CompileTimeResourceSystem.h"
#include "Core/NodeContext.h"
#include "Core/RenderGraph.h"
#include "Core/NodeTypeRegistry.h"
#include "MainCacher.h"
#include "VulkanDevice.h"

#include "ShellOctreeGpu.h"   // Vixen::SVO::BodyInstanceGpu
#include "Recipe/RecipeBaker.h"
#include "TestVkValidation.h"
#include "TestVulkanDeviceShell.h"
#include "VulkanGlobalNames.h"  // VixenSelectWslGpuIcd

#include <vulkan/vulkan.h>

// PNG writer (own TU impl — mirrors cpu_body_render_main.cpp; stb is an INTERFACE
// header-only dep so we instantiate the write impl here).
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>   // getenv + portable env set/unset (VIXEN_STORED_SDF_DEMO bake gate)
#include <filesystem>
#include <thread>

#include <cstring>
#include <fstream>
#include <string>
#include "Generated/LightingConfig.g.h"  // Sampled Lighting Inc0 M3: real default light content
                                          // (a zeroed LightingConfig has lightCount=0 -> pure
                                          // black shaded output -> this test's render assertions
                                          // would see an empty/near-black image)
#include <vector>
#include "merged/BodyInstanceRayMarch-Bindings.g.h"  // R896: generated binding numbers

namespace MarchBinding = ::ShaderInterface::BodyInstanceRayMarch::Bindings;

using namespace Vixen::RenderGraph;
using Vixen::Vulkan::Resources::VulkanDevice;

#ifndef GLSL_RAYMARCH_SPV
#error "GLSL_RAYMARCH_SPV (path to compiled BodyInstanceRayMarch.spv) must be defined by CMake"
#endif

// Portable set/unset for the VIXEN_STORED_SDF_DEMO bake-gate env var used below.
static void SetTestEnv(const char* name, const char* value) { Vixen::Core::Env::Set(name, value); }
static void UnsetTestEnv(const char* name) { Vixen::Core::Env::Unset(name); }

namespace {

std::string GpuPngPath(const char* filename) {
    std::filesystem::path root;
    if (const char* configured = std::getenv("VIXEN_GPU_CAPTURE_DIR"); configured && *configured)
        root = configured;
    else
        root = std::filesystem::temp_directory_path();
    std::error_code error;
    std::filesystem::create_directories(root, error);
    return (root / filename).string();
}

using PushConstants = ::ShaderInterface::BodyInstanceRayMarch::PushBlock;

// ---------------------------------------------------------------------------
// M2c fix: this file's colorImg (binding 0) readback went permanently dark when
// commit 784adff7 (Sampled Lighting Inc3 M1, KI-018) split shading out of
// BodyInstanceRayMarch.comp into DirectLighting.comp/SpatialReuseShade.comp —
// this shader now writes ONLY HitRecordBuffer (binding 18) and idOutputImage
// (binding 9), never outputImage. Every assertion in this file that used to
// read `rgba[i*4+...]` for "was this pixel hit" / "what color is it" now reads
// the HitRecord it actually wrote instead — same host-side mirror struct
// test_hitrecord_readback.cpp already established (see that file's own comment
// citing test_hitrecord_sdi_parity.cpp for the SPIR-V-reflection proof this
// matches HitRecord.glsl exactly). albedo carries the RAW (unshaded) material
// tint (TraceWorld.glsl's WorldHit.color/"tinted color" comment), so it stands
// in for the old color-classification checks too, not just hit/miss.
// ---------------------------------------------------------------------------
struct alignas(16) HitRecordCpu {
    float albedo[3];
    uint32_t _albedoPad;
    float roughness;
    uint32_t flags;
    uint32_t _pad0[1];
    float hitT;
    float worldNormal[3];
    float primaryFootprint;
    float emission;
    uint32_t _pad1[3];
    float worldPos[3];
    uint32_t shadowVisibility;
    uint32_t _pad2[3];
};
static_assert(sizeof(HitRecordCpu) == 96, "HitRecordCpu generated FrameHitPayload size");

constexpr uint32_t kHitRecordFlagHit = 0x1u;

// ---------------------------------------------------------------------------
// Read a compiled SPIR-V file into a uint32 vector.
// ---------------------------------------------------------------------------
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

// ---------------------------------------------------------------------------
// Lavapipe render fixture — reuses the device/instance/pool/node bring-up from
// test_body_octree_lifetime.cpp verbatim, then adds a compute render.
// ---------------------------------------------------------------------------
class BodyInstanceRayMarchRenderTest : public ::testing::Test {
protected:
    VkInstance       instance_       = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    VkDevice         logicalDevice_  = VK_NULL_HANDLE;
    VkQueue          queue_          = VK_NULL_HANDLE;
    VkCommandPool    commandPool_    = VK_NULL_HANDLE;
    uint32_t         queueFamily_    = 0;
    std::string      selectedDeviceName_;
    bool             softwareConfirmed_ = false;

    std::unique_ptr<VulkanDevice> deviceShell_;
    std::unique_ptr<TestQueueOwner> submitOwner_;

    // Real discrete/integrated GPUs are now PREFERRED; software/Dozen is only a
    // fallback when no real GPU is visible.
    static bool IsRealGpu(const VkPhysicalDeviceProperties& props) {
        return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
               props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    }

    // The software rasterizer (llvmpipe/lavapipe, CPU) or Mesa-Dozen (Vulkan-over-D3D12)
    // — accepted as a fallback when no real GPU is visible.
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
        // Same call every VIXEN executable makes before any Vulkan instance: auto-selects
        // Dozen on WSL2 when provisioned and no ICD was already chosen.
        VixenSelectWslGpuIcd();

        VkApplicationInfo appInfo{};
        appInfo.sType            = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "test_body_instance_raymarch_render";
        // The shader is compiled with --target-env=vulkan1.3 (SPIR-V 1.6), so the
        // instance/device must advertise Vulkan 1.3 or the shader module is rejected
        // ("Invalid SPIR-V binary version 1.6 for target environment SPIR-V 1.5").
        appInfo.apiVersion       = VK_API_VERSION_1_3;

        // ponytail: validation is a debug aid — only enabled when the SDK layer is installed
        const auto  enabledLayers = EnabledValidationLayers();
        const char* extensions[]  = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME};

        VkInstanceCreateInfo instInfo{};
        instInfo.sType                   = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instInfo.pApplicationInfo        = &appInfo;
        instInfo.enabledLayerCount       = static_cast<uint32_t>(enabledLayers.size());
        instInfo.ppEnabledLayerNames     = enabledLayers.empty() ? nullptr : enabledLayers.data();
        instInfo.enabledExtensionCount   = 1;
        instInfo.ppEnabledExtensionNames = extensions;

        ASSERT_EQ(vkCreateInstance(&instInfo, nullptr, &instance_), VK_SUCCESS)
            << "vkCreateInstance failed — is a Vulkan device available?";

        ASSERT_NO_FATAL_FAILURE(PickSoftwarePhysicalDevice());
        ASSERT_TRUE(softwareConfirmed_)
            << "Refusing to run: no usable Vulkan device found (real GPU, software "
               "rasterizer, or Dozen); nearest was '" << selectedDeviceName_ << "'. "
               "Aborting before any vkQueueSubmit.";

        ASSERT_NO_FATAL_FAILURE(CreateLogicalDevice());
        ASSERT_NO_FATAL_FAILURE(CreateCommandPool());

        deviceShell_ = MakeTestDeviceShell(physicalDevice_, logicalDevice_, queue_, queueFamily_);
        submitOwner_ = std::make_unique<TestQueueOwner>(logicalDevice_, queue_);
        submitOwner_->Attach(*deviceShell_);
    }

    void TearDown() override {
        if (deviceShell_) { deviceShell_->device = VK_NULL_HANDLE; deviceShell_.reset(); }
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
                physicalDevice_     = dev;
                selectedDeviceName_ = props.deviceName;
                softwareConfirmed_  = true;
                return;
            }
        }
        for (VkPhysicalDevice dev : devices) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(dev, &props);
            if (LooksLikeSoftware(props)) {
                physicalDevice_     = dev;
                selectedDeviceName_ = props.deviceName;
                softwareConfirmed_  = true;
                return;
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
        qInfo.sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qInfo.queueFamilyIndex = queueFamily_;
        qInfo.queueCount       = 1;
        qInfo.pQueuePriorities = &priority;

        // The shader writes to image2D/uimage2D WITHOUT a format qualifier
        // (SPIR-V capability StorageImageWriteWithoutFormat), which requires this
        // feature. lavapipe supports it; enable it so the shader module validates
        // and the pipeline executes correctly.
        VkPhysicalDeviceFeatures features{};
        features.shaderStorageImageWriteWithoutFormat = VK_TRUE;

        VkDeviceCreateInfo dInfo{};
        dInfo.sType                = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dInfo.queueCreateInfoCount = 1;
        dInfo.pQueueCreateInfos    = &qInfo;
        dInfo.pEnabledFeatures     = &features;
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

    template<typename T>
    static void SetHandleVal(Resource& res, T value) { res.SetHandle<T>(std::move(value)); }

    void ReadSelectionPixels(VkImage idImage, uint32_t width, uint32_t height,
                             const std::vector<uint32_t>& pixelIndices,
                             std::vector<SelectionCandidate>& outCandidates) {
        VoxelSelectionProviderNodeType providerType;
        VoxelSelectionProviderNode provider("test_pick_provider", &providerType);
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

    // Create an image (storage-usable + transfer-src) in the given format.
    void CreateImage(uint32_t w, uint32_t h, VkFormat format,
                     VkImage& outImage, VkDeviceMemory& outMem) {
        VkImageCreateInfo ci{};
        ci.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType     = VK_IMAGE_TYPE_2D;
        ci.format        = format;
        ci.extent        = {w, h, 1};
        ci.mipLevels     = 1;
        ci.arrayLayers   = 1;
        ci.samples       = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling        = VK_IMAGE_TILING_OPTIMAL;
        ci.usage         = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT;  // DST: canary clears (depth-distance readback)
        ci.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ASSERT_EQ(vkCreateImage(logicalDevice_, &ci, nullptr, &outImage), VK_SUCCESS);

        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(logicalDevice_, outImage, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize  = req.size;
        ai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        ASSERT_NE(ai.memoryTypeIndex, UINT32_MAX);
        ASSERT_EQ(vkAllocateMemory(logicalDevice_, &ai, nullptr, &outMem), VK_SUCCESS);
        ASSERT_EQ(vkBindImageMemory(logicalDevice_, outImage, outMem, 0), VK_SUCCESS);
    }

    VkImageView CreateView(VkImage image, VkFormat format) {
        VkImageViewCreateInfo vi{};
        vi.sType    = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image    = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format   = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        EXPECT_EQ(vkCreateImageView(logicalDevice_, &vi, nullptr, &view), VK_SUCCESS);
        return view;
    }

    // A small host-visible buffer (for the dummy trace/counter SSBOs the shader declares).
    void CreateHostBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                          VkBuffer& outBuf, VkDeviceMemory& outMem, bool zero) {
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
        if (zero) {
            void* m = nullptr;
            ASSERT_EQ(vkMapMemory(logicalDevice_, outMem, 0, size, 0, &m), VK_SUCCESS);
            std::memset(m, 0, static_cast<size_t>(size));
            vkUnmapMemory(logicalDevice_, outMem);
        }
    }

    // Sampled Lighting Inc0 M3: the same directional-light default LightingConfigNode uploads
    // in the real graph (MakeDefaultLightingConfig — direction normalize(1,1,-1), white
    // radiance, ambientIntensity 0.3) — this harness bypasses LightingConfigNode entirely, so
    // it must write this itself or the shaded output is pure black (lightCount=0).
    static Vixen::Gpu::LightingConfig MakeTestDefaultLightingConfig() {
        Vixen::Gpu::LightingConfig cfg{};
        cfg.lightCount       = 1u;
        cfg.ambientIntensity = 0.3f;
        const float dx = 1.0f, dy = 1.0f, dz = -1.0f;
        const float invLen = 1.0f / std::sqrt(dx*dx + dy*dy + dz*dz);
        cfg.lights[0].direction_or_positionX = dx * invLen;
        cfg.lights[0].direction_or_positionY = dy * invLen;
        cfg.lights[0].direction_or_positionZ = dz * invLen;
        cfg.lights[0].kind      = 0u;
        cfg.lights[0].radianceX = 1.0f;
        cfg.lights[0].radianceY = 1.0f;
        cfg.lights[0].radianceZ = 1.0f;
        cfg.lights[0].range     = 0.0f;
        return cfg;
    }

    void UploadBufferContent(VkDeviceMemory mem, const void* data, size_t size) {
        void* m = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, mem, 0, size, 0, &m), VK_SUCCESS);
        std::memcpy(m, data, size);
        vkUnmapMemory(logicalDevice_, mem);
    }

    // -----------------------------------------------------------------------
    // Run the REAL shader against the node's octree and split instance buffers with the
    // given push constants, at w*h, and return the rendered RGBA8 bytes (+ render
    // time). Stands up the compute pipeline + descriptor set for every binding the
    // shader uses (0,1,2,3,4,5,8,9,10), dispatches, and copies the colour image back.
    // The software (lavapipe) device MUST already be confirmed — asserted before submit.
    void RenderToRgba(VkBuffer nodesBuf, VkBuffer bricksBuf, VkBuffer materialsBuf,
                      VkBuffer configBuf, VkBuffer instanceBuf, VkBuffer instanceTransformBuf,
                      VkBuffer sdfBuf, VkBuffer brickLookupBuf,
                      const PushConstants& pc, uint32_t w, uint32_t h,
                      std::vector<uint8_t>& outRgba /*w*h*4*/, double& outRenderMs,
                      std::vector<HitRecordCpu>* outHitRecords = nullptr,
                      const std::vector<uint32_t>* skipMaskWords = nullptr,
                      // Recipe-Live-App-Bucketed-Dispatch Inc4 M2: pre-seed the HitRecord SSBO
                      // before dispatch, standing in for "a second writer (M3's future bucketed
                      // dispatch) already ran earlier this same frame" -- lets this same harness
                      // prove the conditional compositing write without M3's real indirect-dispatch
                      // plumbing existing yet. Must be exactly w*h HitRecordCpu entries when
                      // provided. nullptr (default) preserves today's zeroed-fresh-buffer behavior.
                      const std::vector<HitRecordCpu>* preSeedHitRecords = nullptr,
                      // Raster-proxy B1 M1: when non-null, read back the depth-distance image
                      // (binding 36, R32F euclidean hitT, miss = 1e30) as w*h floats. The image
                      // is canary-cleared to -1 before dispatch so an unwritten binding is
                      // unmistakable in assertions.
                      std::vector<float>* outDepthDistances = nullptr,
                      std::vector<SelectionCandidate>* outSelections = nullptr) {
        ASSERT_TRUE(softwareConfirmed_) << "ABORT: not the software rasterizer; refusing to submit.";
        ASSERT_NE(instanceTransformBuf, VK_NULL_HANDLE);

        // Dummy SSBOs for the trace (4) + counter (8) bindings the shader declares.
        // Baked-perf-pipeline M2 CORRECTION: the comment this replaces claimed zeroing
        // traceCapacity makes beginRayTrace() a no-op -- that's WRONG. traceCapacity
        // (SceneBindings.glsl) is declared but never actually READ by any shader code;
        // beginRayTrace's real gate is shouldCaptureDebug's grid-spacing/click-target check
        // (TraceRecording.glsl), which fires regardless of traceCapacity's value. A 256-byte
        // placeholder is UB the moment a grid sample or the reserved click-target slot writes
        // a real TraceStep into it -- see test_body_instance_occlusion_reject.cpp's identical
        // fix for the fuller citation. Size for the worst case (all 256 slots writable).
        constexpr VkDeviceSize kRayTraceBufferSize = 16 /*header*/ + 256 /*slots*/ * (16 + 64 * 48) /*TRACE_RAY_SIZE*/;
        VkBuffer traceBuf = VK_NULL_HANDLE, counterBuf = VK_NULL_HANDLE;
        VkDeviceMemory traceMem = VK_NULL_HANDLE, counterMem = VK_NULL_HANDLE;
        CreateHostBuffer(kRayTraceBufferSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, traceBuf, traceMem, true);
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, counterBuf, counterMem, true);

        // SDF (11) + brick-lookup (12) bindings the shader statically declares. For binary
        // bodies the shader never reads them at runtime (formatId==BINARY), but they MUST be
        // bound to satisfy the pipeline layout. Callers without SDF data pass VK_NULL_HANDLE;
        // create a 256-byte dummy here so the binding is always valid.
        VkBuffer dummySdf = VK_NULL_HANDLE, dummyLookup = VK_NULL_HANDLE;
        VkDeviceMemory dummySdfMem = VK_NULL_HANDLE, dummyLookupMem = VK_NULL_HANDLE;
        if (sdfBuf == VK_NULL_HANDLE) {
            CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummySdf, dummySdfMem, true);
            sdfBuf = dummySdf;
        }
        if (brickLookupBuf == VK_NULL_HANDLE) {
            CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyLookup, dummyLookupMem, true);
            brickLookupBuf = dummyLookup;
        }

        // Mip pool (13, Sparse-Mip ESVO LOD Inc1 M3): none of this test's callers baked a mip
        // pool (all bodies here go through CreateOctreeBuffers/BodyOctreeSceneNode with
        // residencyRequested_ defaulting true, so bricks are always fully resident and the
        // shader's readMipSample bounds-checks against mipPool.length() and never touches
        // this buffer at runtime) — a 256-byte dummy satisfies the pipeline layout.
        VkBuffer dummyMip = VK_NULL_HANDLE;
        VkDeviceMemory dummyMipMem = VK_NULL_HANDLE;
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyMip, dummyMipMem, true);

        // Per-instance iteration debug buffer (14, Sparse-Mip ESVO LOD Inc1 M4b): this test
        // never reads it back, but the shader unconditionally declares the binding, so it must
        // be bound to satisfy the pipeline layout — a 256-byte dummy suffices.
        VkBuffer dummyIter = VK_NULL_HANDLE;
        VkDeviceMemory dummyIterMem = VK_NULL_HANDLE;
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyIter, dummyIterMem, true);

        // Tier-ref table (15, Tiered-ESVO Inc2 M3): none of this test's scenes register a
        // tier-crossing leaf, so a 256-byte dummy satisfies the pipeline layout (the shader
        // bounds-checks against tierRefTable.length() before ever reading it).
        VkBuffer dummyTierRef = VK_NULL_HANDLE;
        VkDeviceMemory dummyTierRefMem = VK_NULL_HANDLE;
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyTierRef, dummyTierRefMem, true);

        // Occupancy grid (16, Lazy-Procedural-Delta-Baseline Inc0 M6 Task 13): none of this
        // test's scenes register a procedural recipe with a derivable grid, so a 256-byte
        // dummy satisfies the pipeline layout (shader gates on gridDim>0 per-recipe before
        // ever reading it).
        VkBuffer dummyOccGrid = VK_NULL_HANDLE;
        VkDeviceMemory dummyOccGridMem = VK_NULL_HANDLE;
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyOccGrid, dummyOccGridMem, true);

        // Instance skip mask (35, Recipe-Live-App-Bucketed-Dispatch Inc4 M1): a 256-byte
        // zeroed placeholder by default (isInstanceSkipped's own length() bounds-check in
        // SceneBindings.glsl makes a too-small placeholder always safe — see that function's
        // comment) — most callers never populate it. When skipMaskWords is provided (the
        // exclusion-mechanism proof test), upload it instead so specific instance indices are
        // actually excluded.
        VkBuffer dummySkipMask = VK_NULL_HANDLE;
        VkDeviceMemory dummySkipMaskMem = VK_NULL_HANDLE;
        const VkDeviceSize skipMaskBufSize =
            skipMaskWords != nullptr
                ? std::max<VkDeviceSize>(256, VkDeviceSize(skipMaskWords->size()) * sizeof(uint32_t))
                : 256;
        CreateHostBuffer(skipMaskBufSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummySkipMask, dummySkipMaskMem, true);
        if (skipMaskWords != nullptr && !skipMaskWords->empty()) {
            ASSERT_NO_FATAL_FAILURE(UploadBufferContent(dummySkipMaskMem, skipMaskWords->data(),
                                                        skipMaskWords->size() * sizeof(uint32_t)));
        }

        // Sampled Lighting Inc0-Inc2 bindings (17-22): this test only checks the raymarch
        // geometry/color output, not shading — LightingConfig/ShadowConfig/AccumulationConfig
        // are bound as zeroed placeholders (accumulationConfig.enabled==0 keeps the temporal
        // accumulation seam a pure passthrough; shadowConfig with enabled==0 skips shadow
        // rays); PrevCameraConfig/historyImage are unused this milestone scope. HitRecord IS
        // read back when outHitRecords!=nullptr (M2c fix — see this file's HitRecordCpu comment):
        // it's the buffer this shader actually still writes post-KI-018.
        VkBuffer dummyLighting = VK_NULL_HANDLE, dummyHitRecord = VK_NULL_HANDLE,
                 dummyShadow = VK_NULL_HANDLE, dummyAccum = VK_NULL_HANDLE, dummyPrevCam = VK_NULL_HANDLE;
        VkDeviceMemory dummyLightingMem = VK_NULL_HANDLE, dummyHitRecordMem = VK_NULL_HANDLE,
                       dummyShadowMem = VK_NULL_HANDLE, dummyAccumMem = VK_NULL_HANDLE, dummyPrevCamMem = VK_NULL_HANDLE;
        {
            const Vixen::Gpu::LightingConfig defaultLighting = MakeTestDefaultLightingConfig();
            const VkDeviceSize lightingBytes = std::max<VkDeviceSize>(256, sizeof(defaultLighting));
            CreateHostBuffer(lightingBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyLighting, dummyLightingMem, true);
            ASSERT_NO_FATAL_FAILURE(UploadBufferContent(dummyLightingMem, &defaultLighting, sizeof(defaultLighting)));
        }
        // HitRecord.glsl's HitRecord struct is 96 bytes; the shader indexes it by the FULL
        // flat pixel count (y*imgSize.x+x, up to w*h-1) every dispatch, so this buffer MUST be
        // sized for the actual w*h being rendered here -- a fixed small guess writes out of
        // bounds for any non-trivial w*h and silently corrupts/discards the round-trip.
        const VkDeviceSize hitRecordBufSize = VkDeviceSize(w) * VkDeviceSize(h) * sizeof(HitRecordCpu);
        CreateHostBuffer(hitRecordBufSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyHitRecord, dummyHitRecordMem, true);
        if (preSeedHitRecords != nullptr) {
            ASSERT_EQ(preSeedHitRecords->size(), static_cast<size_t>(w) * h)
                << "preSeedHitRecords must have exactly w*h entries";
            ASSERT_NO_FATAL_FAILURE(UploadBufferContent(dummyHitRecordMem, preSeedHitRecords->data(),
                                                        static_cast<size_t>(hitRecordBufSize)));
        }
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyShadow, dummyShadowMem, true);
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyAccum, dummyAccumMem, true);
        CreateHostBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummyPrevCam, dummyPrevCamMem, true);

        // Offscreen output images: rgba8 colour (0) + rg32ui pick target (9) + rgba8 history (21).
        const VkFormat kColorFmt = VK_FORMAT_R8G8B8A8_UNORM;
        const VkFormat kIdFmt    = VK_FORMAT_R32G32_UINT;
        VkImage colorImg = VK_NULL_HANDLE, idImg = VK_NULL_HANDLE, historyImg = VK_NULL_HANDLE;
        VkDeviceMemory colorMem = VK_NULL_HANDLE, idMem = VK_NULL_HANDLE, historyMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateImage(w, h, kColorFmt, colorImg, colorMem));
        ASSERT_NO_FATAL_FAILURE(CreateImage(w, h, kIdFmt, idImg, idMem));
        ASSERT_NO_FATAL_FAILURE(CreateImage(w, h, kColorFmt, historyImg, historyMem));
        VkImageView colorView   = CreateView(colorImg, kColorFmt);
        VkImageView idView      = CreateView(idImg, kIdFmt);
        VkImageView historyView = CreateView(historyImg, kColorFmt);
        ASSERT_NE(colorView, VK_NULL_HANDLE);
        ASSERT_NE(idView, VK_NULL_HANDLE);
        ASSERT_NE(historyView, VK_NULL_HANDLE);

        // Raster-proxy B1 M1: depth-distance image (binding 36, R32F euclidean hitT).
        const VkFormat kDepthFmt = VK_FORMAT_R32_SFLOAT;
        VkImage depthImg = VK_NULL_HANDLE; VkDeviceMemory depthMem = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateImage(w, h, kDepthFmt, depthImg, depthMem));
        VkImageView depthView = CreateView(depthImg, kDepthFmt);
        ASSERT_NE(depthView, VK_NULL_HANDLE);

        // SPIR-V -> shader module.
        const std::vector<uint32_t> spirv = ReadSpirv(GLSL_RAYMARCH_SPV);
        ASSERT_FALSE(spirv.empty()) << "Failed to read compiled SPIR-V at " << GLSL_RAYMARCH_SPV;
        VkShaderModuleCreateInfo smci{};
        smci.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = spirv.size() * sizeof(uint32_t);
        smci.pCode    = spirv.data();
        VkShaderModule shaderModule = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &smci, nullptr, &shaderModule), VK_SUCCESS);

        // Descriptor set layout (including the split material/transform instance streams).
        auto bind = [](uint32_t b, VkDescriptorType t) {
            VkDescriptorSetLayoutBinding lb{};
            lb.binding = b; lb.descriptorType = t; lb.descriptorCount = 1;
            lb.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            return lb;
        };
        const std::array<VkDescriptorSetLayoutBinding, 24> bindings = {
            bind(MarchBinding::outputImage,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            bind(MarchBinding::ESVOBuffer,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
            bind(MarchBinding::BrickBuffer,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
            bind(MarchBinding::MaterialBuffer,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
            bind(MarchBinding::RayTraceBuffer,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
            bind(MarchBinding::OctreeConfigsSSBO,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // I3.2: configs UBO→SSBO (runtime-sized)
            bind(MarchBinding::ShaderCountersBuffer,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
            bind(MarchBinding::idOutputImage,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            bind(MarchBinding::BodyInstanceBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
            bind(MarchBinding::ChannelPoolBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Inc2: SoA-SDF brick data
            bind(MarchBinding::BrickLookupBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Inc2: brick-grid lookup
            bind(MarchBinding::MipPoolBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Inc1 M3: sparse-mip pool
            bind(MarchBinding::InstanceIterDebugBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Inc1 M4b: per-instance iteration debug
            bind(MarchBinding::TierRefTableBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Tiered-ESVO Inc2 M3: tier-ref table
            bind(MarchBinding::OccupancyGridBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Lazy-Procedural-Delta-Baseline Inc0 M6: occupancy grid
            bind(MarchBinding::LightingConfigSSBO, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Sampled Lighting Inc0 M3: LightingConfigSSBO
            bind(MarchBinding::HitRecordBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Sampled Lighting Inc1 M3: HitRecordBuffer
            bind(MarchBinding::ShadowConfigSSBO, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Sampled Lighting Inc1 M4: ShadowConfigSSBO
            bind(MarchBinding::AccumulationConfigSSBO, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Sampled Lighting Inc2 M1: AccumulationConfigSSBO
            bind(MarchBinding::historyImage, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),   // Sampled Lighting Inc2 M1: historyImage
            bind(MarchBinding::PrevCameraConfigSSBO, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Sampled Lighting Inc2 M3: PrevCameraConfigSSBO
            bind(MarchBinding::InstanceSkipMaskBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // Recipe-Live-App-Bucketed-Dispatch Inc4 M1: InstanceSkipMaskBuffer
            bind(MarchBinding::depthDistanceImage, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),   // Raster-proxy B1 M1: depthDistanceImage
            bind(MarchBinding::BodyInstanceTransformBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),  // R424: hot localToWorld/worldToLocal stream
        };
        VkDescriptorSetLayoutCreateInfo dslci{};
        dslci.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslci.bindingCount = static_cast<uint32_t>(bindings.size());
        dslci.pBindings    = bindings.data();
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateDescriptorSetLayout(logicalDevice_, &dslci, nullptr, &dsl), VK_SUCCESS);

        VkPushConstantRange pcr{};
        pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        pcr.offset = 0; pcr.size = sizeof(PushConstants);
        VkPipelineLayoutCreateInfo plci{};
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1; plci.pSetLayouts = &dsl;
        plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
        VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &plci, nullptr, &pipelineLayout), VK_SUCCESS);

        VkComputePipelineCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = shaderModule; cpci.stage.pName = "main";
        cpci.layout = pipelineLayout;
        VkPipeline pipeline = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateComputePipelines(logicalDevice_, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline),
                  VK_SUCCESS);

        const std::array<VkDescriptorPoolSize, 2> poolSizes = {{
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  4},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 20},
        }};
        VkDescriptorPoolCreateInfo dpci{};
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = 1;
        dpci.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
        dpci.pPoolSizes = poolSizes.data();
        VkDescriptorPool descPool = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &dpci, nullptr, &descPool), VK_SUCCESS);

        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = descPool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &dsl;
        VkDescriptorSet descSet = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &dsai, &descSet), VK_SUCCESS);

        VkDescriptorImageInfo colorInfo{VK_NULL_HANDLE, colorView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo idInfo{VK_NULL_HANDLE, idView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo historyInfo{VK_NULL_HANDLE, historyView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo depthInfo{VK_NULL_HANDLE, depthView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo nodesInfo{nodesBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo bricksInfo{bricksBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo matsInfo{materialsBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo traceInfo{traceBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo configInfo{configBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo counterInfo{counterBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo instInfo{instanceBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo instTransformInfo{instanceTransformBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo sdfInfo{sdfBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo lookupInfo{brickLookupBuf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo mipInfo{dummyMip, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo iterInfo{dummyIter, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo tierRefInfo{dummyTierRef, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo occGridInfo{dummyOccGrid, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo lightingInfo{dummyLighting, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo hitRecordInfo{dummyHitRecord, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo shadowInfo{dummyShadow, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo accumInfo{dummyAccum, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo prevCamInfo{dummyPrevCam, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo skipMaskInfo{dummySkipMask, 0, VK_WHOLE_SIZE};

        auto wImg = [&](uint32_t b, VkDescriptorImageInfo* info) {
            VkWriteDescriptorSet w2{};
            w2.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w2.dstSet = descSet; w2.dstBinding = b; w2.descriptorCount = 1;
            w2.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; w2.pImageInfo = info;
            return w2;
        };
        auto wBuf = [&](uint32_t b, VkDescriptorType t, VkDescriptorBufferInfo* info) {
            VkWriteDescriptorSet w2{};
            w2.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w2.dstSet = descSet; w2.dstBinding = b; w2.descriptorCount = 1;
            w2.descriptorType = t; w2.pBufferInfo = info;
            return w2;
        };
        const std::array<VkWriteDescriptorSet, 24> writes = {
            wImg(MarchBinding::outputImage, &colorInfo),
            wBuf(MarchBinding::ESVOBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &nodesInfo),
            wBuf(MarchBinding::BrickBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bricksInfo),
            wBuf(MarchBinding::MaterialBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &matsInfo),
            wBuf(MarchBinding::RayTraceBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &traceInfo),
            wBuf(MarchBinding::OctreeConfigsSSBO, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &configInfo),  // I3.2: SSBO
            wBuf(MarchBinding::ShaderCountersBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &counterInfo),
            wImg(MarchBinding::idOutputImage, &idInfo),
            wBuf(MarchBinding::BodyInstanceBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &instInfo),
            wBuf(MarchBinding::ChannelPoolBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &sdfInfo),
            wBuf(MarchBinding::BrickLookupBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &lookupInfo),
            wBuf(MarchBinding::MipPoolBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &mipInfo),
            wBuf(MarchBinding::InstanceIterDebugBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &iterInfo),  // Inc1 M4b
            wBuf(MarchBinding::TierRefTableBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &tierRefInfo),   // Tiered-ESVO Inc2 M3
            wBuf(MarchBinding::OccupancyGridBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &occGridInfo),   // Lazy-Procedural-Delta-Baseline Inc0 M6
            wBuf(MarchBinding::LightingConfigSSBO, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &lightingInfo),  // Sampled Lighting Inc0 M3
            wBuf(MarchBinding::HitRecordBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &hitRecordInfo), // Sampled Lighting Inc1 M3
            wBuf(MarchBinding::ShadowConfigSSBO, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &shadowInfo),    // Sampled Lighting Inc1 M4
            wBuf(MarchBinding::AccumulationConfigSSBO, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &accumInfo),     // Sampled Lighting Inc2 M1
            wImg(MarchBinding::historyImage, &historyInfo),                                     // Sampled Lighting Inc2 M1
            wBuf(MarchBinding::PrevCameraConfigSSBO, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &prevCamInfo),   // Sampled Lighting Inc2 M3
            wBuf(MarchBinding::InstanceSkipMaskBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &skipMaskInfo),  // Recipe-Live-App-Bucketed-Dispatch Inc4 M1
            wImg(MarchBinding::depthDistanceImage, &depthInfo),                                        // Raster-proxy B1 M1
            wBuf(MarchBinding::BodyInstanceTransformBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &instTransformInfo), // R424 hot transform stream
        };
        vkUpdateDescriptorSets(logicalDevice_, static_cast<uint32_t>(writes.size()),
                               writes.data(), 0, nullptr);

        // Record + submit.
        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = commandPool_; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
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
        barrierToGeneral(idImg);
        barrierToGeneral(historyImg);
        barrierToGeneral(depthImg);

        // Canary-clear the depth image to -1: a binding the shader never writes stays
        // uniformly -1, which no legitimate value (hitT >= 0, miss = 1e30) can produce.
        {
            VkClearColorValue canary{}; canary.float32[0] = -1.0f;
            VkImageSubresourceRange full{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, depthImg, VK_IMAGE_LAYOUT_GENERAL, &canary, 1, &full);
            VkImageMemoryBarrier clearToWrite{};
            clearToWrite.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            clearToWrite.oldLayout = VK_IMAGE_LAYOUT_GENERAL; clearToWrite.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            clearToWrite.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; clearToWrite.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            clearToWrite.image = depthImg; clearToWrite.subresourceRange = full;
            clearToWrite.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            clearToWrite.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &clearToWrite);
        }

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &descSet, 0, nullptr);
        vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);

        // M2c fix: barrier the HitRecord SSBO (shader write -> host read) before the host
        // reads it below — same pattern test_body_instance_occlusion_reject.cpp's iteration
        // debug buffer already uses. dummyHitRecord is already HOST_VISIBLE|HOST_COHERENT
        // (CreateHostBuffer), so no copy-to-buffer stage is needed, just ordering.
        VkBufferMemoryBarrier hitRecordBarrier{};
        hitRecordBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        hitRecordBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        hitRecordBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        hitRecordBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hitRecordBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hitRecordBarrier.buffer = dummyHitRecord; hitRecordBarrier.offset = 0; hitRecordBarrier.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 0, nullptr, 1, &hitRecordBarrier, 0, nullptr);

        VkImageMemoryBarrier toSrc{};
        toSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toSrc.oldLayout = VK_IMAGE_LAYOUT_GENERAL; toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.image = colorImg; toSrc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        toSrc.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toSrc);

        const VkDeviceSize rbSize = static_cast<VkDeviceSize>(w) * h * 4;
        VkBuffer rbBuf = VK_NULL_HANDLE; VkDeviceMemory rbMem = VK_NULL_HANDLE;
        CreateHostBuffer(rbSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT, rbBuf, rbMem, false);

        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {w, h, 1};
        vkCmdCopyImageToBuffer(cmd, colorImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBuf, 1, &copy);

        // Raster-proxy B1 M1: read the depth-distance image back alongside the colour image.
        const VkDeviceSize depthRbSize = static_cast<VkDeviceSize>(w) * h * sizeof(float);
        VkBuffer depthRbBuf = VK_NULL_HANDLE; VkDeviceMemory depthRbMem = VK_NULL_HANDLE;
        CreateHostBuffer(depthRbSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT, depthRbBuf, depthRbMem, false);
        {
            VkImageMemoryBarrier depthToSrc = toSrc;
            depthToSrc.image = depthImg;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &depthToSrc);
            vkCmdCopyImageToBuffer(cmd, depthImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, depthRbBuf, 1, &copy);
        }

        ASSERT_EQ(vkEndCommandBuffer(cmd), VK_SUCCESS);

        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1; si.pCommandBuffers = &cmd;

        // FINAL SAFETY GATE before the only vkQueueSubmit.
        ASSERT_TRUE(softwareConfirmed_) << "ABORT: software device not confirmed; refusing vkQueueSubmit.";
        const auto t0 = std::chrono::steady_clock::now();
        ASSERT_EQ(vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE), VK_SUCCESS);
        ASSERT_EQ(vkQueueWaitIdle(queue_), VK_SUCCESS);
        const auto t1 = std::chrono::steady_clock::now();
        outRenderMs = static_cast<double>(
            std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());

        void* mapped = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, rbMem, 0, rbSize, 0, &mapped), VK_SUCCESS);
        outRgba.assign(static_cast<size_t>(w) * h * 4, 0);
        std::memcpy(outRgba.data(), mapped, static_cast<size_t>(rbSize));
        vkUnmapMemory(logicalDevice_, rbMem);

        if (outHitRecords != nullptr) {
            void* hrMapped = nullptr;
            ASSERT_EQ(vkMapMemory(logicalDevice_, dummyHitRecordMem, 0, hitRecordBufSize, 0, &hrMapped), VK_SUCCESS);
            outHitRecords->assign(static_cast<size_t>(w) * h, HitRecordCpu{});
            std::memcpy(outHitRecords->data(), hrMapped, static_cast<size_t>(hitRecordBufSize));
            vkUnmapMemory(logicalDevice_, dummyHitRecordMem);
        }

        if (outDepthDistances != nullptr) {
            void* dMapped = nullptr;
            ASSERT_EQ(vkMapMemory(logicalDevice_, depthRbMem, 0, depthRbSize, 0, &dMapped), VK_SUCCESS);
            outDepthDistances->assign(static_cast<size_t>(w) * h, 0.0f);
            std::memcpy(outDepthDistances->data(), dMapped, static_cast<size_t>(depthRbSize));
            vkUnmapMemory(logicalDevice_, depthRbMem);
        }

        if (outSelections != nullptr) {
            ASSERT_NE(outHitRecords, nullptr)
                << "selection witness needs HitRecord instance indices to choose known pixels";
            std::array<uint32_t, 3> selectedPixels{UINT32_MAX, UINT32_MAX, UINT32_MAX};
            for (uint32_t i = 0; i < outHitRecords->size(); ++i) {
                const HitRecordCpu& record = (*outHitRecords)[i];
                if ((record.flags & kHitRecordFlagHit) != 0u) {
                    const uint32_t instanceIndex = record._pad0[0];
                    if (instanceIndex < 2 && selectedPixels[instanceIndex] == UINT32_MAX) {
                        selectedPixels[instanceIndex] = i;
                    }
                } else if (selectedPixels[2] == UINT32_MAX) {
                    selectedPixels[2] = i;
                }
            }
            ASSERT_NE(selectedPixels[0], UINT32_MAX) << "render contained no covered pixel for instance 0";
            ASSERT_NE(selectedPixels[1], UINT32_MAX) << "render contained no covered pixel for instance 1";
            ASSERT_NE(selectedPixels[2], UINT32_MAX) << "render contained no background pixel";
            const std::vector<uint32_t> pixelIndices(selectedPixels.begin(), selectedPixels.end());
            ReadSelectionPixels(idImg, w, h, pixelIndices, *outSelections);
        }

        vkDeviceWaitIdle(logicalDevice_);
        vkDestroyBuffer(logicalDevice_, rbBuf, nullptr);    vkFreeMemory(logicalDevice_, rbMem, nullptr);
        vkDestroyBuffer(logicalDevice_, depthRbBuf, nullptr); vkFreeMemory(logicalDevice_, depthRbMem, nullptr);
        vkDestroyImageView(logicalDevice_, depthView, nullptr);
        vkDestroyImage(logicalDevice_, depthImg, nullptr);  vkFreeMemory(logicalDevice_, depthMem, nullptr);
        vkDestroyDescriptorPool(logicalDevice_, descPool, nullptr);
        vkDestroyPipeline(logicalDevice_, pipeline, nullptr);
        vkDestroyPipelineLayout(logicalDevice_, pipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(logicalDevice_, dsl, nullptr);
        vkDestroyShaderModule(logicalDevice_, shaderModule, nullptr);
        vkDestroyImageView(logicalDevice_, colorView, nullptr);
        vkDestroyImageView(logicalDevice_, idView, nullptr);
        vkDestroyImageView(logicalDevice_, historyView, nullptr);
        vkDestroyImage(logicalDevice_, colorImg, nullptr); vkFreeMemory(logicalDevice_, colorMem, nullptr);
        vkDestroyImage(logicalDevice_, idImg, nullptr);    vkFreeMemory(logicalDevice_, idMem, nullptr);
        vkDestroyImage(logicalDevice_, historyImg, nullptr); vkFreeMemory(logicalDevice_, historyMem, nullptr);
        vkDestroyBuffer(logicalDevice_, traceBuf, nullptr);   vkFreeMemory(logicalDevice_, traceMem, nullptr);
        vkDestroyBuffer(logicalDevice_, counterBuf, nullptr); vkFreeMemory(logicalDevice_, counterMem, nullptr);
        if (dummySdf != VK_NULL_HANDLE)    { vkDestroyBuffer(logicalDevice_, dummySdf, nullptr);    vkFreeMemory(logicalDevice_, dummySdfMem, nullptr); }
        if (dummyLookup != VK_NULL_HANDLE) { vkDestroyBuffer(logicalDevice_, dummyLookup, nullptr); vkFreeMemory(logicalDevice_, dummyLookupMem, nullptr); }
        vkDestroyBuffer(logicalDevice_, dummyMip, nullptr); vkFreeMemory(logicalDevice_, dummyMipMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyIter, nullptr); vkFreeMemory(logicalDevice_, dummyIterMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyTierRef, nullptr); vkFreeMemory(logicalDevice_, dummyTierRefMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyOccGrid, nullptr); vkFreeMemory(logicalDevice_, dummyOccGridMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyLighting, nullptr);   vkFreeMemory(logicalDevice_, dummyLightingMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyHitRecord, nullptr);  vkFreeMemory(logicalDevice_, dummyHitRecordMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyShadow, nullptr);     vkFreeMemory(logicalDevice_, dummyShadowMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyAccum, nullptr);      vkFreeMemory(logicalDevice_, dummyAccumMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummyPrevCam, nullptr);    vkFreeMemory(logicalDevice_, dummyPrevCamMem, nullptr);
        vkDestroyBuffer(logicalDevice_, dummySkipMask, nullptr);   vkFreeMemory(logicalDevice_, dummySkipMaskMem, nullptr);
    }
};

// ---------------------------------------------------------------------------
// Shared scene helpers
// ---------------------------------------------------------------------------
namespace {

constexpr float kBaseRadiusAu  = 0.05f;   // scene_instances.h kBaseRenderRadiusAu
constexpr float kWorldGridSize = 10.0f;   // ShellOctreeGpu::Serialize localToWorld scale

Vixen::SVO::BodyInstanceGpu MakeInstance(float x, float y, float z, float scale,
                                         uint32_t octreeIndex, float r, float g, float b) {
    Vixen::SVO::BodyInstanceGpu i{};
    Vixen::SVO::SetInstanceTranslationComponent(i, 0, x); Vixen::SVO::SetInstanceTranslationComponent(i, 1, y); Vixen::SVO::SetInstanceTranslationComponent(i, 2, z);
    Vixen::SVO::SetInstanceUniformScale(i, scale); i.material.octreeIndex = octreeIndex;
    i.material.color[0] = r; i.material.color[1] = g; i.material.color[2] = b;
    return i;
}

// The SHIPPED shader does NOT centre the body at worldPos. Its OctreeConfig
// (ShellOctreeGpu::Serialize) hardcodes localToWorld = scale(kWorldGridSize=10) with NO
// centring translate, and de-instances the ray as instOrigin=(rayOrigin-worldPos)/renderScale.
// So the shell sphere (which fills the octree's [0,1]^3 grid: radius 0.5 at centre 0.5) maps
// to an ACTUAL-WORLD ball spanning [worldPos, worldPos + kWorldGridSize*renderScale]^3:
//   centre = worldPos + 0.5*kWorldGridSize*renderScale,  radius = 0.5*kWorldGridSize*renderScale.
glm::vec3 ShaderBodyCentre(const Vixen::SVO::BodyInstanceGpu& inst) {
    return Vixen::SVO::TransformPoint(inst.transform.localToWorld,
                                      glm::vec3(0.5f * kWorldGridSize));
}
float ShaderBodyRadius(const Vixen::SVO::BodyInstanceGpu& inst) {
    return 0.5f * kWorldGridSize * Vixen::SVO::MaximumAxisScale(inst.transform.localToWorld);
}

// Build a look-at camera into the push-constant block (fov in DEGREES; the shader applies
// radians() itself). raySizeCoef=0 => full detail (no LOD), best for judging cracks.
PushConstants MakeCamera(const glm::vec3& eye, const glm::vec3& target,
                         uint32_t w, uint32_t h, int32_t instanceCount) {
    const glm::vec3 dir   = glm::normalize(target - eye);
    const glm::vec3 worldUp(0.0f, 1.0f, 0.0f);
    const glm::vec3 right  = glm::normalize(glm::cross(dir, worldUp));
    const glm::vec3 up     = glm::normalize(glm::cross(right, dir));
    PushConstants pc{};
    pc.accumFrameCount = 1u;
    pc.debugTargetPixel = glm::ivec2(-1, -1);
    pc.cameraPos   = eye;   pc.time   = 0.0f;
    pc.cameraDir   = dir;   pc.fov    = 45.0f;
    pc.cameraUp    = up;    pc.aspect = static_cast<float>(w) / static_cast<float>(h);
    pc.cameraRight = right; pc.debugMode = 0;
    pc.raySizeCoef = 0.0f;  pc.raySizeBias = 0.0f;
    pc.instanceCount = instanceCount;
    return pc;
}

glm::vec3 CameraRayForPixel(const PushConstants& pc, uint32_t x, uint32_t y,
                            uint32_t width, uint32_t height) {
    const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
    const float ndcX = 2.0f * u - 1.0f;
    const float ndcY = 1.0f - 2.0f * v; // CameraRay.glsl's Vulkan Y flip.
    const float tanHalfFov = std::tan(glm::radians(pc.fov * 0.5f));
    return glm::normalize(pc.cameraDir + pc.cameraRight * (ndcX * tanHalfFov * pc.aspect) +
                          pc.cameraUp * (ndcY * tanHalfFov));
}

bool ConservativeSphereTraceReference(const Vixen::SVO::BodyInstanceGpu& instance,
                                      const glm::vec3& rayOrigin, const glm::vec3& rayDirection,
                                      float maxDistance, float& hitDistance) {
    constexpr glm::vec3 kBodyLocalCenter(5.0f);
    constexpr float kSphereRadius = (26.0f / 64.0f) * kWorldGridSize;
    constexpr float kHitEpsilon = 0.003f;
    constexpr float kMinimumStep = 0.001f;
    const glm::vec3 localOrigin = Vixen::SVO::TransformPoint(
        instance.transform.worldToLocal, rayOrigin);
    const glm::vec3 localDirection = Vixen::SVO::TransformVector(
        instance.transform.worldToLocal, rayDirection);
    const float conservativeScale = Vixen::SVO::MinimumAxisScale(
        instance.transform.localToWorld);

    float distance = 0.0f;
    for (uint32_t step = 0; step < 1024u && distance <= maxDistance; ++step) {
        const glm::vec3 localPosition = localOrigin + localDirection * distance;
        const float signedDistance = glm::length(localPosition - kBodyLocalCenter) - kSphereRadius;
        if (signedDistance <= kHitEpsilon) {
            hitDistance = distance;
            return true;
        }
        distance += std::max(signedDistance * conservativeScale, kMinimumStep);
    }
    return false;
}

// Build the node, push `instances`, Compile+Execute, and return its published buffers.
struct NodeBuffers {
    VkBuffer nodes = VK_NULL_HANDLE, bricks = VK_NULL_HANDLE, materials = VK_NULL_HANDLE;
    VkBuffer config = VK_NULL_HANDLE, instance = VK_NULL_HANDLE, transform = VK_NULL_HANDLE;
    VkBuffer sdf = VK_NULL_HANDLE, brickLookup = VK_NULL_HANDLE;   // Inc2 bindings 11/12
};

}  // namespace

// ---------------------------------------------------------------------------
// Single-kind (octree 0) crack render — the decisive CPU-vs-GPU comparison image.
// ---------------------------------------------------------------------------
TEST_F(BodyInstanceRayMarchRenderTest, RenderRealShaderNearViewToPng) {
    std::cout << "[ lavapipe ] selected physical device: '" << selectedDeviceName_
              << "' (software rasterizer confirmed)\n";
    ASSERT_TRUE(softwareConfirmed_);

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_render");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    // One body on octree 0 (star shell) at the origin. The star shell is the same hollow-
    // sphere shell geometry as every kind, so cracks surface the same way as the CPU castRay.
    const std::vector<Vixen::SVO::BodyInstanceGpu> instances = {
        MakeInstance(0.0f, 0.0f, 0.0f, kBaseRadiusAu * 2.0f, 0, 1.00f, 0.95f, 0.60f),
    };
    node->SetInstances(instances);
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    ASSERT_NO_THROW(node->Execute());

    NodeBuffers b;
    b.nodes     = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.bricks    = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.materials = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.config    = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.instance  = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(b.nodes, VK_NULL_HANDLE);    ASSERT_NE(b.bricks, VK_NULL_HANDLE);
    ASSERT_NE(b.materials, VK_NULL_HANDLE); ASSERT_NE(b.config, VK_NULL_HANDLE);
    ASSERT_NE(b.instance, VK_NULL_HANDLE);

    constexpr uint32_t kW = 512, kH = 512;
    const glm::vec3 focus = ShaderBodyCentre(instances[0]);             // (0.5,0.5,0.5)
    const float     R     = ShaderBodyRadius(instances[0]);            // 0.50 AU
    const glm::vec3 eye   = focus + glm::normalize(glm::vec3(0.3f, 0.25f, 1.0f)) * (R * 4.0f);
    const PushConstants pc = MakeCamera(eye, focus, kW, kH, static_cast<int32_t>(instances.size()));

    // M2c fix: BodyInstanceRayMarch.comp stopped writing colorImg (binding 0) when shading
    // moved to DirectLighting.comp/SpatialReuseShade.comp (784adff7, KI-018) — colorImg is
    // now permanently black, so "hit" is read from HitRecordBuffer (the buffer this shader
    // still writes) instead. The PNG is rendered from HitRecord.albedo (the raw, unshaded
    // material tint) so it stays visually meaningful for inspection.
    std::vector<uint8_t> rgba; double renderMs = 0.0;
    std::vector<HitRecordCpu> hitRecords;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,  // binary: dummy SDF/lookup
                                         pc, kW, kH, rgba, renderMs, &hitRecords));

    std::vector<uint8_t> rgb(static_cast<size_t>(kW) * kH * 3);
    int hitPixels = 0;
    for (uint32_t i = 0; i < kW * kH; ++i) {
        const HitRecordCpu& rec = hitRecords[i];
        const bool hit = (rec.flags & kHitRecordFlagHit) != 0u;
        const uint8_t r  = static_cast<uint8_t>(std::clamp(rec.albedo[0], 0.0f, 1.0f) * 255.0f);
        const uint8_t g  = static_cast<uint8_t>(std::clamp(rec.albedo[1], 0.0f, 1.0f) * 255.0f);
        const uint8_t bb = static_cast<uint8_t>(std::clamp(rec.albedo[2], 0.0f, 1.0f) * 255.0f);
        rgb[i * 3 + 0] = hit ? r : 0; rgb[i * 3 + 1] = hit ? g : 0; rgb[i * 3 + 2] = hit ? bb : 0;
        if (hit) ++hitPixels;
    }
    const std::string outPath = GpuPngPath("glsl_shader_near.png");
    EXPECT_NE(stbi_write_png(outPath.c_str(), kW, kH, 3, rgb.data(), kW * 3), 0)
        << "stbi_write_png failed for " << outPath;
    std::printf("[NEAR] %ux%u | device='%s' | render=%.0f ms | body pixels=%d / %u | -> %s\n",
                kW, kH, selectedDeviceName_.c_str(), renderMs, hitPixels, kW * kH, outPath.c_str());
    EXPECT_GT(hitPixels, 0) << "Shader produced an all-sky image — the body was not hit.";

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

// ---------------------------------------------------------------------------
// Raster-proxy B1 M1 — the march must publish per-pixel euclidean hit distance
// as a real R32F storage image (binding 36): depth[px] == hitRecords[px].hitT
// for hits, 1e30 for misses (HiZ needs an image, not the HitRecord SSBO). The
// harness canary-clears the image to -1, so an unwritten binding fails loudly.
// One analytic spot-check pins the metric: the centre ray's first hit sits at
// ~|eye-centre| - R (hollow shell, camera looking at the centre).
// ---------------------------------------------------------------------------
TEST_F(BodyInstanceRayMarchRenderTest, DepthDistanceImageMatchesHitRecords) {
    ASSERT_TRUE(softwareConfirmed_);

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_depth_image");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    const std::vector<Vixen::SVO::BodyInstanceGpu> instances = {
        MakeInstance(0.0f, 0.0f, 0.0f, kBaseRadiusAu * 2.0f, 0, 1.00f, 0.95f, 0.60f),
    };
    node->SetInstances(instances);
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    ASSERT_NO_THROW(node->Execute());

    NodeBuffers b;
    b.nodes     = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.bricks    = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.materials = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.config    = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.instance  = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(b.nodes, VK_NULL_HANDLE);

    constexpr uint32_t kW = 256, kH = 256;
    const glm::vec3 focus = ShaderBodyCentre(instances[0]);
    const float     R     = ShaderBodyRadius(instances[0]);
    const glm::vec3 eye   = focus + glm::normalize(glm::vec3(0.3f, 0.25f, 1.0f)) * (R * 4.0f);
    const PushConstants pc = MakeCamera(eye, focus, kW, kH, static_cast<int32_t>(instances.size()));

    std::vector<uint8_t> rgba; double renderMs = 0.0;
    std::vector<HitRecordCpu> hitRecords;
    std::vector<float> depth;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,
                                         pc, kW, kH, rgba, renderMs, &hitRecords,
                                         /*skipMaskWords=*/nullptr, /*preSeedHitRecords=*/nullptr,
                                         &depth));
    ASSERT_EQ(depth.size(), static_cast<size_t>(kW) * kH);

    constexpr float kMissSentinel = 1.0e30f;
    uint32_t hitPixels = 0, missPixels = 0, mismatches = 0;
    for (uint32_t i = 0; i < kW * kH; ++i) {
        const bool hit = (hitRecords[i].flags & kHitRecordFlagHit) != 0u;
        if (hit) {
            ++hitPixels;
            if (depth[i] != hitRecords[i].hitT) {
                if (++mismatches <= 5) {
                    ADD_FAILURE() << "depth[" << i << "]=" << depth[i]
                                  << " != hitT=" << hitRecords[i].hitT;
                }
            }
        } else {
            ++missPixels;
            if (depth[i] != kMissSentinel) {
                if (++mismatches <= 5) {
                    ADD_FAILURE() << "miss depth[" << i << "]=" << depth[i]
                                  << " != sentinel 1e30";
                }
            }
        }
    }
    EXPECT_EQ(mismatches, 0u) << mismatches << " of " << (kW * kH)
                              << " pixels disagree between depth image and HitRecords";
    EXPECT_GT(hitPixels, 0u)  << "all-sky render: the body was not hit at all";
    EXPECT_GT(missPixels, 0u) << "no sky pixels: miss-sentinel path untested";

    // Metric pin: the centre ray's first hit is the shell's near surface.
    const uint32_t centreIdx = (kH / 2) * kW + (kW / 2);
    ASSERT_TRUE((hitRecords[centreIdx].flags & kHitRecordFlagHit) != 0u)
        << "centre pixel missed the body — camera setup broke";
    const float expected = glm::length(eye - focus) - R;
    EXPECT_NEAR(depth[centreIdx], expected, 0.15f * R)
        << "centre-pixel distance is not euclidean ray distance (expected ~|eye-centre| - R)";

    std::printf("[B1-M1] %ux%u | hits=%u misses=%u | centre depth=%.4f expected~%.4f\n",
                kW, kH, hitPixels, missPixels,
                depth[centreIdx], expected);

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

// ---------------------------------------------------------------------------
// MULTI-KIND render — the decisive proof of the OctreeConfig stride fix.
//
// Renders THREE bodies, one per octreeIndex (0=star, 1=planet, 2=moon), side by side.
// BEFORE the fix (sizeof(OctreeConfig)==260): only octreeIndex 0 drew; configs[1]/[2] read
// a 4/8-byte-misaligned transform → octreeIndex 1/2 bodies were blank. AFTER (sizeof==256):
// all three draw as correct solid shells. Per-kind hit counts are classified by each shell's
// material colour (BuildShellOctree(depth, materialId=kind+1) → palette idx1=red, idx2=green,
// idx3=white), with each instance tinted WHITE so the material colour shows pure. A non-zero
// kind-1 AND kind-2 count is the fix proof. Saves /tmp/glsl_shader_multikind.png.
// ---------------------------------------------------------------------------
TEST_F(BodyInstanceRayMarchRenderTest, RenderMultiKindBodiesProvesStrideFix) {
    std::cout << "[ lavapipe ] selected physical device: '" << selectedDeviceName_
              << "' (software rasterizer confirmed)\n";
    ASSERT_TRUE(softwareConfirmed_);

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_render_multikind");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    // Three equal-size bodies (renderScale 0.10 → shader radius 0.50 AU each), spread along X
    // by ~3 radii so they sit side by side. WHITE instance tint so each shell's MATERIAL colour
    // (red/green/white for kind 0/1/2) shows pure for unambiguous per-kind classification.
    const float scale = kBaseRadiusAu * 2.0f;                         // 0.10
    const float Rb    = 0.5f * kWorldGridSize * scale;               // 0.50 AU
    const float sep   = Rb * 3.0f;                                    // body-to-body world spacing
    const std::vector<Vixen::SVO::BodyInstanceGpu> instances = {
        MakeInstance(-sep, 0.0f, 0.0f, scale, 0, 1.0f, 1.0f, 1.0f),  // kind 0 star  shell (red mat)
        MakeInstance( 0.0f, 0.0f, 0.0f, scale, 1, 1.0f, 1.0f, 1.0f),  // kind 1 planet shell (green mat)
        MakeInstance( sep, 0.0f, 0.0f, scale, 2, 1.0f, 1.0f, 1.0f),  // kind 2 moon  shell (white mat)
    };
    node->SetInstances(instances);
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    ASSERT_NO_THROW(node->Execute());

    NodeBuffers b;
    b.nodes     = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.bricks    = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.materials = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.config    = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.instance  = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(b.config, VK_NULL_HANDLE);  ASSERT_NE(b.instance, VK_NULL_HANDLE);

    // The C++ OctreeConfig stride MUST equal the shader's std140 UBO-array stride (432 B) so
    // the node's std::array<OctreeConfig,3> upload aligns configs[1]/configs[2] with the shader.
    ASSERT_EQ(sizeof(Vixen::SVO::OctreeConfig), 432u)
        << "OctreeConfig must match the shader's 432-byte std140 configs[] ArrayStride";

    // Frame all three side by side. Aim at the MIDPOINT of the three shader-body centres
    // (not worldPos — the shader offsets the body to worldPos+0.5*kWorldGridSize*renderScale),
    // looking straight down -Z so the row sits across the wide frame, backed off just enough
    // to fit the span with margin.
    constexpr uint32_t kW = 768, kH = 256;   // wide framing for a side-by-side row
    const glm::vec3 c0 = ShaderBodyCentre(instances[0]);
    const glm::vec3 c2 = ShaderBodyCentre(instances[2]);
    const glm::vec3 centre = 0.5f * (c0 + c2);                        // midpoint of the row
    const float spanX = std::abs(c2.x - c0.x) + 2.0f * Rb;           // full row width
    // Distance to fit spanX horizontally at fov 45° with this aspect (+ margin), looking -Z.
    const float halfFov = glm::radians(45.0f) * 0.5f;
    const float aspect  = static_cast<float>(kW) / static_cast<float>(kH);
    const float dist    = (0.5f * spanX) / (std::tan(halfFov) * aspect) * 1.35f;
    const glm::vec3 eye = centre + glm::vec3(0.0f, 0.15f, 1.0f) * dist;  // slight tilt for shading
    const PushConstants pc = MakeCamera(eye, centre, kW, kH, static_cast<int32_t>(instances.size()));
    std::printf("[MULTIKIND] centres x=[%.2f, %.2f, %.2f] aim=(%.2f,%.2f,%.2f) eye=(%.2f,%.2f,%.2f) "
                "dist=%.2f spanX=%.2f\n",
                c0.x, ShaderBodyCentre(instances[1]).x, c2.x, centre.x, centre.y, centre.z,
                eye.x, eye.y, eye.z, dist, spanX);

    // M2c fix: classify by HitRecord.albedo (the raw, unshaded material tint this shader
    // still writes) instead of the dead colorImg — DO NOT revert to a colorImg readback here.
    // 784adff7 (Sampled Lighting Inc3 M1, KI-018) permanently stopped BodyInstanceRayMarch.comp
    // from writing outputImage/binding 0; see this file's HitRecordCpu comment for the full story.
    // Reading the RAW material tint is actually cleaner than the old lit-pixel heuristic
    // (no more "robust to Lambert dimming" hedging needed — there is no shading in this
    // buffer to begin with), but the same three-way hue classification still applies.
    std::vector<uint8_t> rgba; double renderMs = 0.0;
    std::vector<HitRecordCpu> hitRecords;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,  // binary: dummy SDF/lookup
                                         pc, kW, kH, rgba, renderMs, &hitRecords));

    // Per-kind hit classification by material hue:
    //   kind 0 = RED-dominant   (palette idx1 {0.75,0.1,0.1}) → r >> g,b
    //   kind 1 = GREEN-dominant (palette idx2 {0.1,0.75,0.1}) → g >> r,b
    //   kind 2 = GRAY/white     (palette idx3 {0.9,0.9,0.9})  → balanced channels (neither r- nor
    //            g-dominant).
    std::vector<uint8_t> rgb(static_cast<size_t>(kW) * kH * 3);
    int redPixels = 0, greenPixels = 0, grayPixels = 0, anyBody = 0;
    for (uint32_t i = 0; i < kW * kH; ++i) {
        const HitRecordCpu& rec = hitRecords[i];
        const bool body = (rec.flags & kHitRecordFlagHit) != 0u;
        const int r  = static_cast<int>(std::clamp(rec.albedo[0], 0.0f, 1.0f) * 255.0f);
        const int g  = static_cast<int>(std::clamp(rec.albedo[1], 0.0f, 1.0f) * 255.0f);
        const int bl = static_cast<int>(std::clamp(rec.albedo[2], 0.0f, 1.0f) * 255.0f);
        rgb[i * 3 + 0] = body ? static_cast<uint8_t>(r)  : 0;
        rgb[i * 3 + 1] = body ? static_cast<uint8_t>(g)  : 0;
        rgb[i * 3 + 2] = body ? static_cast<uint8_t>(bl) : 0;
        if (!body) continue;
        ++anyBody;
        if      (r > g + 25 && r > bl + 25) ++redPixels;       // kind 0 (star, red mat)
        else if (g > r + 25 && g > bl + 25) ++greenPixels;     // kind 1 (planet, green mat)
        else                                ++grayPixels;      // kind 2 (moon, gray/white mat)
    }

    const std::string outPath = GpuPngPath("glsl_shader_multikind.png");
    EXPECT_NE(stbi_write_png(outPath.c_str(), kW, kH, 3, rgb.data(), kW * 3), 0)
        << "stbi_write_png failed for " << outPath;

    std::printf("[MULTIKIND] %ux%u | device='%s' | render=%.0f ms | body px total=%d | "
                "kind0(red/star octree0)=%d  kind1(green/planet octree1)=%d  "
                "kind2(gray/moon octree2)=%d | -> %s\n",
                kW, kH, selectedDeviceName_.c_str(), renderMs, anyBody,
                redPixels, greenPixels, grayPixels, outPath.c_str());

    // The fix proof: octreeIndex 1 AND 2 must now render real bodies (non-zero), not blank.
    // (Before the 432-byte UBO-array-stride fix, kind1/kind2 were exactly 0.)
    EXPECT_GT(redPixels,   500) << "kind 0 (octreeIndex 0) body did not render";
    EXPECT_GT(greenPixels, 500) << "kind 1 (octreeIndex 1) body did not render — stride fix regressed";
    EXPECT_GT(grayPixels,  500) << "kind 2 (octreeIndex 2) body did not render — stride fix regressed";

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

// GPU pick witness for T-1126. The HitRecord's instance index is the independent oracle;
// clicks are then run through the production VoxelSelectionProviderNode against the live
// RG32_UINT image. The packed voxel address remains the SelectionId payload, and a miss
// must yield no instance optional.
TEST_F(BodyInstanceRayMarchRenderTest, PickSelectionReturnsInstanceForTwoBodiesAndNoneForBackground) {
    ASSERT_TRUE(softwareConfirmed_);

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_render_pick_instances");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    const float scale = kBaseRadiusAu * 2.0f;
    const float radius = 0.5f * kWorldGridSize * scale;
    const float separation = radius * 3.0f;
    std::vector<Vixen::SVO::BodyInstanceGpu> instances = {
        MakeInstance(-separation, 0.0f, 0.0f, scale, 0, 1.0f, 1.0f, 1.0f),
        MakeInstance( separation, 0.0f, 0.0f, scale, 0, 1.0f, 1.0f, 1.0f),
    };
    const glm::vec3 rotatedBodyCenter = ShaderBodyCentre(instances[1]);
    const glm::mat4 rotateSecondBody =
        glm::translate(glm::mat4(1.0f), rotatedBodyCenter) *
        glm::rotate(glm::mat4(1.0f), glm::radians(37.0f), glm::normalize(glm::vec3(0.2f, 0.5f, 0.8f))) *
        glm::translate(glm::mat4(1.0f), -rotatedBodyCenter);
    Vixen::SVO::SetInstanceTransform(
        instances[1], rotateSecondBody * Vixen::SVO::ToMat4(instances[1].transform.localToWorld));
    node->SetInstances(instances);
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    ASSERT_NO_THROW(node->Execute());

    NodeBuffers buffers;
    buffers.nodes     = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    buffers.bricks    = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    buffers.materials = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    buffers.config    = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    buffers.instance  = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    buffers.transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();

    constexpr uint32_t kW = 768, kH = 256;
    const glm::vec3 c0 = ShaderBodyCentre(instances[0]);
    const glm::vec3 c1 = ShaderBodyCentre(instances[1]);
    const glm::vec3 centre = 0.5f * (c0 + c1);
    const float spanX = std::abs(c1.x - c0.x) + 2.0f * radius;
    const float halfFov = glm::radians(45.0f) * 0.5f;
    const float aspect = static_cast<float>(kW) / static_cast<float>(kH);
    const float distance = (0.5f * spanX) / (std::tan(halfFov) * aspect) * 1.35f;
    const glm::vec3 eye = centre + glm::vec3(0.0f, 0.15f, 1.0f) * distance;
    const PushConstants pc = MakeCamera(eye, centre, kW, kH, static_cast<int32_t>(instances.size()));

    std::vector<uint8_t> rgba;
    std::vector<HitRecordCpu> hitRecords;
    std::vector<SelectionCandidate> selections;
    double renderMs = 0.0;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(
        buffers.nodes, buffers.bricks, buffers.materials, buffers.config, buffers.instance, buffers.transform,
        VK_NULL_HANDLE, VK_NULL_HANDLE, pc, kW, kH, rgba, renderMs,
        &hitRecords, nullptr, nullptr, nullptr, &selections));

    ASSERT_EQ(selections.size(), 3u);
    for (uint32_t expectedInstance = 0; expectedInstance < 2; ++expectedInstance) {
        const SelectionCandidate& selected = selections[expectedInstance];
        ASSERT_TRUE(selected.hit) << "covered instance " << expectedInstance << " became a miss";
        ASSERT_TRUE(selected.instanceIndex.has_value());
        EXPECT_EQ(*selected.instanceIndex, expectedInstance);
        EXPECT_EQ(selected.id.kind, ProviderKind::Voxel);
        EXPECT_NE(selected.id.payload, static_cast<uint64_t>(kInvalidSelectionId.payload));
    }
    EXPECT_FALSE(selections[2].hit);
    EXPECT_FALSE(selections[2].instanceIndex.has_value());
    EXPECT_EQ(selections[2].id, kInvalidSelectionId);

    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

// ---------------------------------------------------------------------------
// Recipe-Live-App-Bucketed-Dispatch Inc4 M1: per-instance skip mechanism proof.
//
// Reuses RenderMultiKindBodiesProvesStrideFix's exact 3-body side-by-side scene
// (kind0=red star, kind1=green planet, kind2=gray/white moon octree, octreeIndex
// 0/1/2 respectively) so the only variable between this test and that one is the
// skip mask. Renders the SAME scene/camera TWICE:
//   (a) skip mask unset (nullptr) — sanity re-check that all 3 kinds render (this
//       is redundant with the sibling test but cheap insurance against a scene-
//       setup regression masquerading as an exclusion-mechanism failure below).
//   (b) skip mask excluding instance index 1 (the green "planet") — instIdx 1's
//       bit set in word 0 (1u << 1 = 0x2u), instIdx 0 and 2 left unset.
// Proof: with instance 1 excluded, green pixels must collapse to ~0 (that body is
// never marched — TraceWorld's isInstanceSkipped early-continue fires for it) while
// red (kind 0) and gray (kind 2) pixel counts must stay materially unchanged versus
// the unskipped render — the OTHER instances still march and hit-test normally,
// proving this is a per-instance exclusion, not a global regression.
// ---------------------------------------------------------------------------
TEST_F(BodyInstanceRayMarchRenderTest, SkipMaskExcludesOnlyTargetedInstance) {
    std::cout << "[ lavapipe ] selected physical device: '" << selectedDeviceName_
              << "' (software rasterizer confirmed)\n";
    ASSERT_TRUE(softwareConfirmed_);

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_render_skipmask");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    const float scale = kBaseRadiusAu * 2.0f;
    const float Rb    = 0.5f * kWorldGridSize * scale;
    const float sep   = Rb * 3.0f;
    const std::vector<Vixen::SVO::BodyInstanceGpu> instances = {
        MakeInstance(-sep, 0.0f, 0.0f, scale, 0, 1.0f, 1.0f, 1.0f),  // instIdx 0: kind 0 (red)
        MakeInstance( 0.0f, 0.0f, 0.0f, scale, 1, 1.0f, 1.0f, 1.0f),  // instIdx 1: kind 1 (green) -- EXCLUDED below
        MakeInstance( sep, 0.0f, 0.0f, scale, 2, 1.0f, 1.0f, 1.0f),  // instIdx 2: kind 2 (gray)
    };
    node->SetInstances(instances);
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    ASSERT_NO_THROW(node->Execute());

    NodeBuffers b;
    b.nodes     = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.bricks    = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.materials = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.config    = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.instance  = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(b.config, VK_NULL_HANDLE);  ASSERT_NE(b.instance, VK_NULL_HANDLE);

    constexpr uint32_t kW = 768, kH = 256;
    const glm::vec3 c0 = ShaderBodyCentre(instances[0]);
    const glm::vec3 c2 = ShaderBodyCentre(instances[2]);
    const glm::vec3 centre = 0.5f * (c0 + c2);
    const float spanX = std::abs(c2.x - c0.x) + 2.0f * Rb;
    const float halfFov = glm::radians(45.0f) * 0.5f;
    const float aspect  = static_cast<float>(kW) / static_cast<float>(kH);
    const float dist    = (0.5f * spanX) / (std::tan(halfFov) * aspect) * 1.35f;
    const glm::vec3 eye = centre + glm::vec3(0.0f, 0.15f, 1.0f) * dist;
    const PushConstants pc = MakeCamera(eye, centre, kW, kH, static_cast<int32_t>(instances.size()));

    auto classify = [](const std::vector<HitRecordCpu>& hitRecords, uint32_t w, uint32_t h,
                       int& redPixels, int& greenPixels, int& grayPixels, int& anyBody) {
        redPixels = greenPixels = grayPixels = anyBody = 0;
        for (uint32_t i = 0; i < w * h; ++i) {
            const HitRecordCpu& rec = hitRecords[i];
            const bool body = (rec.flags & kHitRecordFlagHit) != 0u;
            if (!body) continue;
            ++anyBody;
            const int r  = static_cast<int>(std::clamp(rec.albedo[0], 0.0f, 1.0f) * 255.0f);
            const int g  = static_cast<int>(std::clamp(rec.albedo[1], 0.0f, 1.0f) * 255.0f);
            const int bl = static_cast<int>(std::clamp(rec.albedo[2], 0.0f, 1.0f) * 255.0f);
            if      (r > g + 25 && r > bl + 25) ++redPixels;
            else if (g > r + 25 && g > bl + 25) ++greenPixels;
            else                                ++grayPixels;
        }
    };

    // (a) Baseline: no skip mask (nullptr) — all 3 kinds must render, matching the sibling
    // stride-fix test's own gate. This is the empty-skip-set no-op case for THIS scene.
    std::vector<uint8_t> rgbaBaseline; double renderMsBaseline = 0.0;
    std::vector<HitRecordCpu> hitRecordsBaseline;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,
                                         pc, kW, kH, rgbaBaseline, renderMsBaseline,
                                         &hitRecordsBaseline, /*skipMaskWords=*/nullptr));
    int redBase, greenBase, grayBase, anyBase;
    classify(hitRecordsBaseline, kW, kH, redBase, greenBase, grayBase, anyBase);
    std::printf("[SKIPMASK] baseline (no skip): red=%d green=%d gray=%d\n", redBase, greenBase, grayBase);
    ASSERT_GT(redBase,   500) << "baseline: kind 0 (instIdx 0) did not render";
    ASSERT_GT(greenBase, 500) << "baseline: kind 1 (instIdx 1) did not render";
    ASSERT_GT(grayBase,  500) << "baseline: kind 2 (instIdx 2) did not render";

    // (b) Exclude instance index 1 (the green planet): bit 1 of word 0 set (1u << 1 = 0x2u).
    const std::vector<uint32_t> skipMask = {0x2u};
    std::vector<uint8_t> rgbaSkip; double renderMsSkip = 0.0;
    std::vector<HitRecordCpu> hitRecordsSkip;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,
                                         pc, kW, kH, rgbaSkip, renderMsSkip,
                                         &hitRecordsSkip, &skipMask));
    int redSkip, greenSkip, graySkip, anySkip;
    classify(hitRecordsSkip, kW, kH, redSkip, greenSkip, graySkip, anySkip);
    std::printf("[SKIPMASK] instance 1 excluded: red=%d green=%d gray=%d\n", redSkip, greenSkip, graySkip);

    // The exclusion proof: instance 1 (green) must vanish; instances 0/2 (red/gray) must be
    // BYTE-IDENTICAL pixel counts to baseline. Both dispatches share the same camera, octree
    // data, and push constants -- isInstanceSkipped()'s early-continue on instance 1 cannot
    // perturb any other instance's traversal (each instance loop iteration is independent, no
    // shared mutable state across iterations besides the nearest-hit compare), and the march
    // itself is a deterministic per-pixel computation (no accumulation/temporal feedback, no
    // randomness in this harness's pipeline) -- so there is no legitimate source of jitter
    // between the two runs. An exact-equality assertion is the decisive proof; a tolerance
    // would only mask a real regression.
    EXPECT_LT(greenSkip, 10) << "excluded instance 1 (green planet) still rendered — skip mechanism did not exclude it";
    EXPECT_EQ(redSkip,  redBase)  << "non-excluded instance 0 (red) pixel count changed when instance 1 was excluded — expected byte-identical";
    EXPECT_EQ(graySkip, grayBase) << "non-excluded instance 2 (gray) pixel count changed when instance 1 was excluded — expected byte-identical";

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

// ---------------------------------------------------------------------------
// Recipe-Live-App-Bucketed-Dispatch Inc4 M2 gate: reproduce Inc2 M3's exact proof
// (test_recipe_multi_bucket_compositing.cpp's OverlappingHotRecipesCompositeCorrectlyBothOrderings
// — real overlap scene, both dispatch orderings, byte-identical HitRecord comparison) but against
// the REAL BodyInstanceRayMarch.comp this time, not a hand-rolled GPU stand-in.
//
// Scene: same 3-instance layout as SkipMaskExcludesOnlyTargetedInstance (red/green/gray). Instance 1
// (green) is skip-masked out of tier-0's march — modeling M1's mechanism actively excluding an
// instance that a future M3 bucketed dispatch would claim. Since M3's real indirect-dispatch wiring
// doesn't exist yet, the "second writer" is stubbed: a synthetic HitRecord pre-seeded into the SSBO
// before tier-0's dispatch, at exactly the pixels the excluded green instance would have covered
// (read from the baseline's own HitRecord — no guessing at screen-space coordinates).
//
// Both dispatch orderings are exercised for real, not simulated:
//   (a) second-writer-then-tier-0: pre-seed the stub BEFORE tier-0 dispatches — tier-0's own
//       conditional write is exercised live against pre-existing content from "the other pass".
//   (b) tier-0-then-second-writer: tier-0 dispatches into a fresh buffer first; the second writer's
//       compositing (Inc2 M3's own proven nearest-hit-wins rule, applied here exactly as that
//       harness applies it) runs against tier-0's real GPU output afterward.
// Both must converge on the SAME final HitRecord content (nearest-hit-wins is order-independent by
// construction) -- byte-identical comparison via memcmp, matching Inc2 M3's own rigor.
TEST_F(BodyInstanceRayMarchRenderTest, HitRecordCompositingRealShaderBothOrderingsMatchOracle) {
    std::cout << "[ lavapipe ] selected physical device: '" << selectedDeviceName_
              << "' (software rasterizer confirmed)\n";
    ASSERT_TRUE(softwareConfirmed_);

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_render_m2_compositing");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    const float scale = kBaseRadiusAu * 2.0f;
    const float Rb    = 0.5f * kWorldGridSize * scale;
    const float sep   = Rb * 3.0f;
    const std::vector<Vixen::SVO::BodyInstanceGpu> instances = {
        MakeInstance(-sep, 0.0f, 0.0f, scale, 0, 1.0f, 1.0f, 1.0f),  // instIdx 0: kind 0 (red)
        MakeInstance( 0.0f, 0.0f, 0.0f, scale, 1, 1.0f, 1.0f, 1.0f),  // instIdx 1: kind 1 (green) -- SKIP-MASKED
        MakeInstance( sep, 0.0f, 0.0f, scale, 2, 1.0f, 1.0f, 1.0f),  // instIdx 2: kind 2 (gray)
    };
    node->SetInstances(instances);
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    ASSERT_NO_THROW(node->Execute());

    NodeBuffers b;
    b.nodes     = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.bricks    = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.materials = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.config    = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.instance  = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(b.config, VK_NULL_HANDLE);  ASSERT_NE(b.instance, VK_NULL_HANDLE);

    constexpr uint32_t kW = 768, kH = 256;
    const glm::vec3 c0 = ShaderBodyCentre(instances[0]);
    const glm::vec3 c2 = ShaderBodyCentre(instances[2]);
    const glm::vec3 centre = 0.5f * (c0 + c2);
    const float spanX = std::abs(c2.x - c0.x) + 2.0f * Rb;
    const float halfFov = glm::radians(45.0f) * 0.5f;
    const float aspect  = static_cast<float>(kW) / static_cast<float>(kH);
    const float dist    = (0.5f * spanX) / (std::tan(halfFov) * aspect) * 1.35f;
    const glm::vec3 eye = centre + glm::vec3(0.0f, 0.15f, 1.0f) * dist;
    const PushConstants pc = MakeCamera(eye, centre, kW, kH, static_cast<int32_t>(instances.size()));

    // -----------------------------------------------------------------------
    // Step 1: gate-OFF no-op proof -- empty skip mask, no pre-seed (buffer starts zeroed, exactly
    // CreateHostBuffer's own default). With genuinely only one writer, EVERY hit slot satisfies
    // existing.flags==0u (virgin) and every miss slot's unconditional branch fires -- byte-identical
    // to the pre-M2 unconditional `hitRecords[idx] = rec` in every case. Two independent renders of
    // the SAME scene/camera/push-constants must be memcmp-identical (deterministic march, no
    // temporal/accumulation feedback in this harness) -- this is the decisive no-op proof, stronger
    // than a pixel-count check.
    // -----------------------------------------------------------------------
    std::vector<uint8_t> rgbaA, rgbaB; double msA = 0.0, msB = 0.0;
    std::vector<HitRecordCpu> baselineA, baselineB;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,
                                         pc, kW, kH, rgbaA, msA, &baselineA, /*skipMaskWords=*/nullptr));
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,
                                         pc, kW, kH, rgbaB, msB, &baselineB, /*skipMaskWords=*/nullptr));
    const int noOpDiff = std::memcmp(baselineA.data(), baselineB.data(), baselineA.size() * sizeof(HitRecordCpu));
    std::printf("[M2-COMPOSITING] gate-OFF no-op proof: two independent renders, memcmp=%d (0=identical)\n", noOpDiff);
    ASSERT_EQ(noOpDiff, 0) << "gate-OFF (single writer) must be byte-identical across renders -- "
                              "conditional write introduced a behavior change with no second writer present";

    int redBase=0, greenBase=0, grayBase=0, anyBase=0;
    auto classify = [](const std::vector<HitRecordCpu>& hitRecords, uint32_t w, uint32_t h,
                       int& redPixels, int& greenPixels, int& grayPixels, int& anyBody) {
        redPixels = greenPixels = grayPixels = anyBody = 0;
        for (uint32_t i = 0; i < w * h; ++i) {
            const HitRecordCpu& rec = hitRecords[i];
            const bool body = (rec.flags & kHitRecordFlagHit) != 0u;
            if (!body) continue;
            ++anyBody;
            const int r  = static_cast<int>(std::clamp(rec.albedo[0], 0.0f, 1.0f) * 255.0f);
            const int g  = static_cast<int>(std::clamp(rec.albedo[1], 0.0f, 1.0f) * 255.0f);
            const int bl = static_cast<int>(std::clamp(rec.albedo[2], 0.0f, 1.0f) * 255.0f);
            if      (r > g + 25 && r > bl + 25) ++redPixels;
            else if (g > r + 25 && g > bl + 25) ++greenPixels;
            else                                ++grayPixels;
        }
    };
    classify(baselineA, kW, kH, redBase, greenBase, grayBase, anyBase);
    std::printf("[M2-COMPOSITING] baseline: red=%d green=%d gray=%d\n", redBase, greenBase, grayBase);
    ASSERT_GT(greenBase, 500) << "baseline: green instance did not render -- can't build a meaningful stub below";

    // -----------------------------------------------------------------------
    // Step 2: build the "second writer" stub -- exactly the green instance's own baseline pixels,
    // reused verbatim as what a bucketed-dispatch pass would have produced for those same pixels
    // (a real second writer would trace the SAME instance and get the SAME hit; reusing baseline's
    // own output is the most faithful stand-in available without M3's real second shader existing).
    // Stub hitT is nudged CLOSER than green's true hitT for half the stub pixels (by index parity)
    // and FARTHER for the other half, so both branches of the nearest-hit-wins compare
    // (`rec.hitT < existing.hitT` true AND false) are genuinely exercised, not just one.
    // -----------------------------------------------------------------------
    std::vector<HitRecordCpu> stubOverlay = baselineA;  // start from baseline; only green pixels differ below
    std::vector<uint8_t> isStubGreenPixel(static_cast<size_t>(kW) * kH, 0);
    int stubCloserCount = 0, stubFartherCount = 0;
    for (uint32_t i = 0; i < kW * kH; ++i) {
        const HitRecordCpu& rec = baselineA[i];
        if ((rec.flags & kHitRecordFlagHit) == 0u) continue;
        const int r  = static_cast<int>(std::clamp(rec.albedo[0], 0.0f, 1.0f) * 255.0f);
        const int g  = static_cast<int>(std::clamp(rec.albedo[1], 0.0f, 1.0f) * 255.0f);
        const int bl = static_cast<int>(std::clamp(rec.albedo[2], 0.0f, 1.0f) * 255.0f);
        const bool isGreen = (g > r + 25 && g > bl + 25);
        if (!isGreen) continue;
        isStubGreenPixel[i] = 1;
        HitRecordCpu stub = rec;
        if ((i & 1u) == 0u) { stub.hitT = rec.hitT * 0.5f;  ++stubCloserCount; }   // stub nearer than tier-0-would-be
        else                { stub.hitT = rec.hitT * 2.0f;  ++stubFartherCount; } // stub farther than tier-0-would-be
        stubOverlay[i] = stub;
    }
    std::printf("[M2-COMPOSITING] stub green pixels: closer=%d farther=%d\n", stubCloserCount, stubFartherCount);
    ASSERT_GT(stubCloserCount, 0);
    ASSERT_GT(stubFartherCount, 0);

    const std::vector<uint32_t> skipMask = {0x2u};  // exclude instance 1 (green) from tier-0's march

    // -----------------------------------------------------------------------
    // Step 3a: ORDERING A -- second writer runs FIRST (stub pre-seeded), tier-0 runs SECOND (skip
    // mask active, real GPU dispatch against the pre-seeded buffer). Exercises the real conditional
    // write's read-compare-write live, both branches (closer stub wins, farther stub loses to
    // tier-0's own miss-clear... except tier-0 SKIPS instance 1, so tier-0 itself never produces a
    // competing green hit here -- the real competition is tier-0's UNRELATED pixels (red/gray/miss)
    // correctly leaving the stub's green pixels untouched, i.e. this ordering mainly proves tier-0's
    // conditional write doesn't clobber a legitimate prior same-frame writer it has no opinion about.
    // -----------------------------------------------------------------------
    std::vector<uint8_t> rgbaOrderA; double msOrderA = 0.0;
    std::vector<HitRecordCpu> resultOrderA;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,
                                         pc, kW, kH, rgbaOrderA, msOrderA, &resultOrderA,
                                         &skipMask, &stubOverlay));

    // -----------------------------------------------------------------------
    // Step 3b: ORDERING B -- tier-0 runs FIRST (skip mask active, fresh buffer, real GPU dispatch),
    // second writer's compositing runs SECOND -- applied here via the SAME nearest-hit-wins rule
    // Inc2 M3's own harness uses (test_recipe_multi_bucket_compositing.cpp: `if (bestT <
    // existing.hitT || existing.flags==0u) overwrite`), against tier-0's REAL GPU output this time.
    // -----------------------------------------------------------------------
    std::vector<uint8_t> rgbaTier0Only; double msTier0Only = 0.0;
    std::vector<HitRecordCpu> resultOrderB;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,
                                         pc, kW, kH, rgbaTier0Only, msTier0Only, &resultOrderB,
                                         &skipMask, /*preSeedHitRecords=*/nullptr));
    for (uint32_t i = 0; i < kW * kH; ++i) {
        if (isStubGreenPixel[i] == 0) continue;
        const HitRecordCpu& stub = stubOverlay[i];
        HitRecordCpu& existing = resultOrderB[i];
        if (stub.hitT < existing.hitT || (existing.flags & kHitRecordFlagHit) == 0u) {
            existing = stub;
        }
    }

    // -----------------------------------------------------------------------
    // Step 4: ORACLE -- per-pixel nearest-of-{tier-0's real skip-masked output, the stub}, computed
    // independently of either ordering's own bookkeeping (a third, from-scratch derivation, not a
    // repeat of either ordering's own logic) -- the same standard Inc2 M3's own oracle used.
    // -----------------------------------------------------------------------
    // Recomputed from a THIRD fresh render (not reused from resultOrderB) so the oracle is derived
    // independently of either ordering's own bookkeeping.
    std::vector<uint8_t> rgbaTier0Fresh; double msTier0Fresh = 0.0;
    std::vector<HitRecordCpu> tier0Only;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,
                                         pc, kW, kH, rgbaTier0Fresh, msTier0Fresh, &tier0Only,
                                         &skipMask, /*preSeedHitRecords=*/nullptr));
    std::vector<HitRecordCpu> oracle = tier0Only;
    int oracleStubWins = 0, oracleTier0Wins = 0;
    for (uint32_t i = 0; i < kW * kH; ++i) {
        if (isStubGreenPixel[i] == 0) continue;
        const HitRecordCpu& stub = stubOverlay[i];
        const HitRecordCpu& t0   = tier0Only[i];
        const bool stubNearer = stub.hitT < t0.hitT || (t0.flags & kHitRecordFlagHit) == 0u;
        oracle[i] = stubNearer ? stub : t0;
        stubNearer ? ++oracleStubWins : ++oracleTier0Wins;
    }
    std::printf("[M2-COMPOSITING] oracle: stubWins=%d tier0Wins=%d (of %d stub pixels)\n",
                oracleStubWins, oracleTier0Wins, stubCloserCount + stubFartherCount);

    // -----------------------------------------------------------------------
    // Step 5: both real orderings must match the oracle byte-identically, AND match each other --
    // exactly Inc2 M3's own "0/N pixels differ between orderings" rigor, now against the real
    // production shader's own conditional write instead of a hand-rolled stand-in.
    // -----------------------------------------------------------------------
    const size_t hrBytes = static_cast<size_t>(kW) * kH * sizeof(HitRecordCpu);
    const int diffA_Oracle = std::memcmp(resultOrderA.data(), oracle.data(), hrBytes);
    int pixelsDifferAB = 0;
    for (uint32_t i = 0; i < kW * kH; ++i) {
        if (std::memcmp(&resultOrderA[i], &resultOrderB[i], sizeof(HitRecordCpu)) != 0) ++pixelsDifferAB;
    }
    std::printf("[M2-COMPOSITING] orderingA-vs-oracle memcmp=%d | orderingA-vs-orderingB pixel diffs=%d/%u\n",
                diffA_Oracle, pixelsDifferAB, kW * kH);
    EXPECT_EQ(diffA_Oracle, 0) << "ordering A (second-writer-then-tier-0) does not match the independent oracle";
    EXPECT_EQ(pixelsDifferAB, 0) << "the two dispatch orderings disagree -- compositing is not order-independent";

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

// ---------------------------------------------------------------------------
// Recipe-Live-App-Bucketed-Dispatch Inc4 M2 FIX-ROUND gate: proves the empty-skip-mask
// (tier0Exhaustive==true) HIT branch is now a fully unconditional overwrite, matching its MISS
// sibling, instead of the stale conditional compare an Opus validator found live on real GPU
// (61290/61290 body pixels kept a stale prior-frame closer hit instead of the current frame's
// genuine hit).
//
// Scene: same 3-instance layout as the sibling compositing test (red/green/gray), but with NO
// skip mask (anyInstanceSkipped()==false — tier-0 is the sole, exhaustive writer, exactly gate-OFF
// behavior). Pre-seed HitRecordBuffer with a synthetic "stale last-frame" hit at every real body
// pixel, with hitT deliberately CLOSER than this frame's genuine hit — the exact shape of the bug
// (a nearer stale record surviving a farther, but current and correct, hit). Since tier0Exhaustive
// is true here, the fixed shader must overwrite unconditionally regardless of the stale record's
// hitT — the pre-fix code would have kept the stale (closer) record at every one of these pixels.
// ---------------------------------------------------------------------------
TEST_F(BodyInstanceRayMarchRenderTest, EmptySkipMaskHitAlwaysOverwritesStaleCloserRecord) {
    std::cout << "[ lavapipe ] selected physical device: '" << selectedDeviceName_
              << "' (software rasterizer confirmed)\n";
    ASSERT_TRUE(softwareConfirmed_);

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_render_m2_stale_hit_fix");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    const float scale = kBaseRadiusAu * 2.0f;
    const float Rb    = 0.5f * kWorldGridSize * scale;
    const float sep   = Rb * 3.0f;
    const std::vector<Vixen::SVO::BodyInstanceGpu> instances = {
        MakeInstance(-sep, 0.0f, 0.0f, scale, 0, 1.0f, 1.0f, 1.0f),  // instIdx 0: kind 0 (red)
        MakeInstance( 0.0f, 0.0f, 0.0f, scale, 1, 1.0f, 1.0f, 1.0f),  // instIdx 1: kind 1 (green)
        MakeInstance( sep, 0.0f, 0.0f, scale, 2, 1.0f, 1.0f, 1.0f),  // instIdx 2: kind 2 (gray)
    };
    node->SetInstances(instances);
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    ASSERT_NO_THROW(node->Execute());

    NodeBuffers b;
    b.nodes     = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.bricks    = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.materials = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.config    = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.instance  = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(b.config, VK_NULL_HANDLE);  ASSERT_NE(b.instance, VK_NULL_HANDLE);

    constexpr uint32_t kW = 768, kH = 256;
    const glm::vec3 c0 = ShaderBodyCentre(instances[0]);
    const glm::vec3 c2 = ShaderBodyCentre(instances[2]);
    const glm::vec3 centre = 0.5f * (c0 + c2);
    const float spanX = std::abs(c2.x - c0.x) + 2.0f * Rb;
    const float halfFov = glm::radians(45.0f) * 0.5f;
    const float aspect  = static_cast<float>(kW) / static_cast<float>(kH);
    const float dist    = (0.5f * spanX) / (std::tan(halfFov) * aspect) * 1.35f;
    const glm::vec3 eye = centre + glm::vec3(0.0f, 0.15f, 1.0f) * dist;
    const PushConstants pc = MakeCamera(eye, centre, kW, kH, static_cast<int32_t>(instances.size()));

    // Step 1: get the genuine current-frame hit content (no skip mask, no pre-seed) to know which
    // pixels are real body pixels and what their real hitT is.
    std::vector<uint8_t> rgbaBaseline; double msBaseline = 0.0;
    std::vector<HitRecordCpu> baseline;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,
                                         pc, kW, kH, rgbaBaseline, msBaseline, &baseline,
                                         /*skipMaskWords=*/nullptr));
    int bodyPixelCount = 0;
    for (uint32_t i = 0; i < kW * kH; ++i) {
        if ((baseline[i].flags & kHitRecordFlagHit) != 0u) ++bodyPixelCount;
    }
    std::printf("[M2-FIX-STALE-HIT] baseline real body pixels=%d/%u\n", bodyPixelCount, kW * kH);
    ASSERT_GT(bodyPixelCount, 500) << "baseline scene did not render enough body pixels to be a meaningful gate";

    // Step 2: build a "stale last-frame" pre-seed -- at every real body pixel, a hit CLOSER than
    // this frame's genuine hitT (half the true distance), with a distinct flag/albedo so it's
    // unambiguously "the stale record" rather than a coincidental match. Non-body (background)
    // pixels are left zeroed (flags=0), matching a real stale buffer where the background never
    // got a hit either.
    std::vector<HitRecordCpu> staleSeed(static_cast<size_t>(kW) * kH, HitRecordCpu{});
    for (uint32_t i = 0; i < kW * kH; ++i) {
        const HitRecordCpu& real = baseline[i];
        if ((real.flags & kHitRecordFlagHit) == 0u) continue;
        HitRecordCpu stale = real;
        stale.hitT = real.hitT * 0.5f;  // strictly closer than this frame's genuine hit
        // Distinct albedo (pure blue) so the stale record is trivially distinguishable from any
        // real red/green/gray body color, independent of the hitT comparison itself.
        stale.albedo[0] = 0.0f; stale.albedo[1] = 0.0f; stale.albedo[2] = 1.0f;
        staleSeed[i] = stale;
    }

    // Step 3: run one march with EMPTY skip mask (tier0Exhaustive==true) and the stale-closer
    // pre-seed installed. The fixed shader's HIT branch must overwrite unconditionally in this
    // regime -- the current frame's real, farther hit must win at every single body pixel.
    std::vector<uint8_t> rgbaResult; double msResult = 0.0;
    std::vector<HitRecordCpu> result;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, b.instance, b.transform,
                                         VK_NULL_HANDLE, VK_NULL_HANDLE,
                                         pc, kW, kH, rgbaResult, msResult, &result,
                                         /*skipMaskWords=*/nullptr, &staleSeed));

    int currentFrameWins = 0, staleSurvived = 0;
    for (uint32_t i = 0; i < kW * kH; ++i) {
        if ((baseline[i].flags & kHitRecordFlagHit) == 0u) continue;  // only check real body pixels
        const HitRecordCpu& r = result[i];
        const bool isStaleBlue = (r.albedo[0] < 0.05f && r.albedo[1] < 0.05f && r.albedo[2] > 0.95f);
        const bool matchesRealHit = std::memcmp(&r, &baseline[i], sizeof(HitRecordCpu)) == 0;
        if (isStaleBlue) { ++staleSurvived; continue; }
        if (matchesRealHit) ++currentFrameWins;
    }
    std::printf("[M2-FIX-STALE-HIT] current-frame-wins=%d/%d stale-survived=%d (tier0Exhaustive regime)\n",
                currentFrameWins, bodyPixelCount, staleSurvived);

    // The decisive assertion: EVERY real body pixel must show the current frame's genuine hit,
    // byte-identical to the no-pre-seed baseline -- zero stale (blue) records may survive. Before
    // the fix, this would have been 0/N (the closer stale record always won the compare).
    EXPECT_EQ(staleSurvived, 0)
        << "a stale prior-frame closer hit survived tier-0's own current-frame hit in the "
           "exhaustive (empty-skip-mask) regime -- the HIT branch is not unconditional";
    EXPECT_EQ(currentFrameWins, bodyPixelCount)
        << "not every real body pixel shows the current frame's genuine hit -- expected " << bodyPixelCount
        << ", got " << currentFrameWins;

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

// ---------------------------------------------------------------------------
// STORED-SDF render (Inc2 M6) — decisive proof of the ESVO-leaf-hit redesign.
//
// Bakes the 3 Stored-SDF body kinds (VIXEN_STORED_SDF_DEMO → the node's SDF path:
// BakeRecipeToSdfWorld → BuildSdfBodyOctree → ConcatenateSdf; formatId=STORED_SDF;
// bindings 11/12 populated) and renders them through the SHIPPED
// BodyInstanceRayMarch.comp — which now drives the Stored-SDF iso-surface from the
// ESVO octree traversal (handleLeafHitInstancedSdf + marchBrickSdf), NOT the retired
// flat marchStoredSdf.
//
// Pre-redesign bug: POV/angle-dependent brick-aligned HOLES in the spheres.
// Oracle: a SMOOTH sphere's silhouette must be SOLID — within each scanline's body
// span there must be (almost) no interior background pixels. fillRatio =
// bodyPixels/spanPixels ≈ 1.0 for a clean render; interior holes drop it well below.
// Saves /tmp/glsl_sdf_smooth_near.png + /tmp/glsl_sdf_displaced_near.png for inspection.
// ---------------------------------------------------------------------------
TEST_F(BodyInstanceRayMarchRenderTest, RenderStoredSdfBodiesNoHoles) {
    std::cout << "[ lavapipe ] selected physical device: '" << selectedDeviceName_
              << "' (software rasterizer confirmed)\n";
    ASSERT_TRUE(softwareConfirmed_);

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_render_sdf");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    // Body world transform: SerializeSdf sets localToWorld = scale(kWorldGridSize=10) (NOT the grid
    // size), so the octree's normalized [0,1]^3 maps to a 10*renderScale world cube. The SDF sphere's
    // iso-surface sits at grid radius 26 of 64 (normalized 0.40625). Hence (matching the proven binary
    // helpers): world centre = worldPos + 0.5*10*renderScale = ShaderBodyCentre;
    //           shell-extent  = 0.5*10*renderScale = ShaderBodyRadius (the SDF iso is ~0.81 of this).
    // Place worldPos at origin; frame on the body's actual centre/extent.
    constexpr float kRS = 2.0f;   // → body ~8 world units across, fills the 512^2 frame
    const Vixen::SVO::BodyInstanceGpu frameInst = MakeInstance(0.0f, 0.0f, 0.0f, kRS, 0, 1.0f, 1.0f, 1.0f);

    // Seed with one body so Compile's ring allocation is valid; bake as Stored-SDF.
    node->SetInstances({ frameInst });
    node->Setup();
    // M2c fix: Stored-SDF octrees baked here are mip-capable (channelCount>0 + baked mips),
    // so DeriveResidencyDefaultIfUnset (BodyOctreeSceneNode.cpp:216) derives LAZY residency
    // (Lazy-Procedural-Delta-Baseline Inc0 M2 Task 4 — ResidencyDefault.h:52) unless asked
    // otherwise BEFORE the first Compile(). This test's whole premise is proving the eager
    // ESVO-leaf-hit SDF traversal has no holes — lazy residency would instead route through
    // the mip-fallback shading path (SceneBindings.glsl's brickResident==0u branch), never
    // exercising StoredSdf.glsl at all. Request eager residency explicitly.
    node->RequestBrickResidency(true);
    SetTestEnv("VIXEN_STORED_SDF_DEMO", "1");   // node bakes SDF in EnsureOctreesBuilt
    ASSERT_NO_THROW(node->Compile());
    UnsetTestEnv("VIXEN_STORED_SDF_DEMO");                       // clean for any later (binary) test

    NodeBuffers b;
    b.nodes       = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.bricks      = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.materials   = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.config      = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.sdf         = node->GetOutput(C::OCTREE_SDF_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.brickLookup = node->GetOutput(C::OCTREE_BRICKLOOKUP_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(b.config, VK_NULL_HANDLE);
    ASSERT_NE(b.sdf, VK_NULL_HANDLE);
    ASSERT_NE(b.brickLookup, VK_NULL_HANDLE);

    ASSERT_EQ(sizeof(Vixen::SVO::OctreeConfig), 432u)
        << "OctreeConfig must match the shader's 432-byte std140 configs[] ArrayStride";

    constexpr uint32_t kW = 512, kH = 512;
    const glm::vec3 focus = ShaderBodyCentre(frameInst);                       // worldPos + 5*renderScale
    const float     R     = ShaderBodyRadius(frameInst);                       // 5*renderScale (shell extent)
    const glm::vec3 eye   = focus + glm::normalize(glm::vec3(0.3f, 0.25f, 1.0f)) * (R * 4.0f);
    const PushConstants pc = MakeCamera(eye, focus, kW, kH, 1);

    // Render ONE Stored-SDF body (octreeIdx) alone, save a PNG, return its RGBA + HitRecords.
    // M2c fix: hit/no-hole classification reads HitRecordBuffer (the buffer this shader still
    // writes post-784adff7/KI-018 — see this file's HitRecordCpu comment) instead of the dead
    // colorImg; DO NOT revert to a colorImg readback. The PNG is still rendered from
    // HitRecord.albedo so it stays visually meaningful.
    auto renderBody = [&](uint32_t octreeIdx, const char* pngPath,
                          std::vector<HitRecordCpu>& outHitRecords) {
        node->SetInstances({ MakeInstance(0.0f, 0.0f, 0.0f, kRS, octreeIdx, 1.0f, 1.0f, 1.0f) });
        frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
        node->Execute();
        VkBuffer inst = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        VkBuffer transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        ASSERT_NE(inst, VK_NULL_HANDLE);
        double ms = 0.0;
        std::vector<uint8_t> outRgba;
        RenderToRgba(b.nodes, b.bricks, b.materials, b.config, inst, transform,
                     b.sdf, b.brickLookup, pc, kW, kH, outRgba, ms, &outHitRecords);
        std::vector<uint8_t> rgb(static_cast<size_t>(kW) * kH * 3);
        int bodyPx = 0;
        for (uint32_t i = 0; i < kW * kH; ++i) {
            const HitRecordCpu& rec = outHitRecords[i];
            const bool hit = (rec.flags & kHitRecordFlagHit) != 0u;
            rgb[i*3+0] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[0], 0.0f, 1.0f) * 255.0f) : 0;
            rgb[i*3+1] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[1], 0.0f, 1.0f) * 255.0f) : 0;
            rgb[i*3+2] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[2], 0.0f, 1.0f) * 255.0f) : 0;
            if (hit) ++bodyPx;
        }
        EXPECT_NE(stbi_write_png(pngPath, kW, kH, 3, rgb.data(), kW * 3), 0)
            << "stbi_write_png failed for " << pngPath;
        std::printf("[SDF] octree %u | render=%.0f ms | body px=%d / %u | -> %s\n",
                    octreeIdx, ms, bodyPx, kW * kH, pngPath);
    };

    // --- Smooth sphere (octree 0): STRICT solid-silhouette (no-holes) oracle ---
    std::vector<HitRecordCpu> smooth;
    ASSERT_NO_FATAL_FAILURE(renderBody(0u, GpuPngPath("glsl_sdf_smooth_near.png").c_str(), smooth));

    uint64_t totalBody = 0, totalSpan = 0;
    int bodyRows = 0, bodyPixels = 0;
    for (uint32_t y = 0; y < kH; ++y) {
        int first = -1, last = -1, cnt = 0;
        for (uint32_t x = 0; x < kW; ++x) {
            const HitRecordCpu& rec = smooth[static_cast<size_t>(y) * kW + x];
            if ((rec.flags & kHitRecordFlagHit) != 0u) { if (first < 0) first = int(x); last = int(x); ++cnt; }
        }
        if (first >= 0) { totalBody += cnt; totalSpan += (last - first + 1); ++bodyRows; bodyPixels += cnt; }
    }
    const double fillRatio = (totalSpan > 0) ? double(totalBody) / double(totalSpan) : 0.0;
    std::printf("[SDF] smooth sphere: bodyPx=%d rows=%d fillRatio=%.4f (1.0 = solid, holes drop it)\n",
                bodyPixels, bodyRows, fillRatio);

    EXPECT_GT(bodyPixels, 20000) << "Stored-SDF smooth sphere barely rendered — body not hit.";
    EXPECT_GT(fillRatio, 0.97)
        << "Stored-SDF smooth sphere has interior HOLES (fillRatio " << fillRatio
        << " < 0.97) — the ESVO-leaf-hit redesign did not close the brick-aligned gaps.";

    // R424 non-uniform instance-scale witness. The independent reference marches the
    // known local sphere SDF and advances by minimumAxisScale * localDistance, which is
    // conservative in world distance for this rotated, non-uniform affine.
    Vixen::SVO::BodyInstanceGpu nonUniform = MakeInstance(
        0.0f, 0.0f, 0.0f, kRS, 0u, 1.0f, 1.0f, 1.0f);
    const glm::vec3 localCenter(0.5f * kWorldGridSize);
    const glm::mat4 nonUniformLocalToWorld =
        glm::translate(glm::mat4(1.0f), focus) *
        glm::rotate(glm::mat4(1.0f), glm::radians(37.0f), glm::normalize(glm::vec3(0.3f, 0.8f, 0.5f))) *
        glm::scale(glm::mat4(1.0f), glm::vec3(2.0f, 1.35f, 0.7f)) *
        glm::translate(glm::mat4(1.0f), -localCenter);
    Vixen::SVO::SetInstanceTransform(nonUniform, nonUniformLocalToWorld);
    node->SetInstances({nonUniform});
    frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->Execute();
    const VkBuffer nonUniformMaterials =
        node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    const VkBuffer nonUniformTransforms =
        node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(nonUniformMaterials, VK_NULL_HANDLE);
    ASSERT_NE(nonUniformTransforms, VK_NULL_HANDLE);

    std::vector<HitRecordCpu> nonUniformHits;
    std::vector<uint8_t> nonUniformRgba;
    double nonUniformMs = 0.0;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(
        b.nodes, b.bricks, b.materials, b.config, nonUniformMaterials, nonUniformTransforms,
        b.sdf, b.brickLookup, pc, kW, kH, nonUniformRgba, nonUniformMs, &nonUniformHits));

    size_t referenceHits = 0, renderedHits = 0, unionPixels = 0, matchingHits = 0;
    size_t depthMatches = 0;
    float maxDepthError = 0.0f;
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            float referenceDistance = 0.0f;
            const bool referenceHit = ConservativeSphereTraceReference(
                nonUniform, pc.cameraPos, CameraRayForPixel(pc, x, y, kW, kH),
                100.0f, referenceDistance);
            const HitRecordCpu& record = nonUniformHits[static_cast<size_t>(y) * kW + x];
            const bool renderedHit = (record.flags & kHitRecordFlagHit) != 0u;
            referenceHits += referenceHit ? 1u : 0u;
            renderedHits += renderedHit ? 1u : 0u;
            unionPixels += (referenceHit || renderedHit) ? 1u : 0u;
            if (referenceHit && renderedHit) {
                ++matchingHits;
                const float error = std::abs(record.hitT - referenceDistance);
                maxDepthError = std::max(maxDepthError, error);
                depthMatches += error <= 0.5f ? 1u : 0u;
            }
        }
    }
    const double nonUniformIou = unionPixels == 0u
        ? 0.0 : static_cast<double>(matchingHits) / static_cast<double>(unionPixels);
    const double depthAgreement = matchingHits == 0u
        ? 0.0 : static_cast<double>(depthMatches) / static_cast<double>(matchingHits);
    std::printf("[R424-SDF] conservative reference=%zu GPU=%zu IoU=%.5f depth<=0.5=%.5f max-depth-error=%.4f render=%.0f ms\n",
                referenceHits, renderedHits, nonUniformIou, depthAgreement, maxDepthError, nonUniformMs);
    EXPECT_GT(referenceHits, 10000u);
    EXPECT_GT(renderedHits, 10000u);
    EXPECT_GT(nonUniformIou, 0.94)
        << "non-uniform Stored-SDF coverage differs from the conservative minimum-axis reference";
    EXPECT_GT(depthAgreement, 0.95)
        << "non-uniform Stored-SDF hit distances disagree with the conservative-step reference";

    // --- Displaced sphere (octree 1): lenient coverage + PNG for inspection ---
    std::vector<HitRecordCpu> displaced;
    ASSERT_NO_FATAL_FAILURE(renderBody(1u, GpuPngPath("glsl_sdf_displaced_near.png").c_str(), displaced));
    int dispBody = 0;
    for (uint32_t i = 0; i < kW * kH; ++i) {
        if ((displaced[i].flags & kHitRecordFlagHit) != 0u) ++dispBody;
    }
    EXPECT_GT(dispBody, 20000) << "Stored-SDF displaced sphere barely rendered — body not hit.";

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

// ---------------------------------------------------------------------------
// MULTI-CHANNEL render gate (Inc3 M4) — decisive proof that per-voxel color
// and roughness channels reach the GPU shader and produce visible variation.
//
// Renders the smooth Stored-SDF sphere (octree 0) which is baked with:
//   color = 0.5 + 0.5*cos(p*0.12 + {0, 2.094, 4.188})  (smooth RGB bands)
//   roughness = clamp(0.2 + 0.6*fract(p.y*0.0625), 0, 1) (Y-stripe)
//
// Assertions:
//   (a) SDF still SOLID -- fillRatio > 0.97 (no-regression from RenderStoredSdfBodiesNoHoles)
//   (b) Per-voxel COLOR varies -- sample a horizontal row of body pixels; the
//       per-channel range (max-min) must exceed 0.10 on at least one of R/G/B.
//       A flat tint (color not routed to shader) would FAIL this.
//   (c) PNG written to /tmp/glsl_sdf_multichannel.png for visual inspection.
// ---------------------------------------------------------------------------
TEST_F(BodyInstanceRayMarchRenderTest, RenderStoredSdfMultiChannel) {
    std::cout << "[ lavapipe ] selected physical device: '" << selectedDeviceName_
              << "' (software rasterizer confirmed)\n";
    ASSERT_TRUE(softwareConfirmed_);

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_render_multichannel");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    constexpr float kRS = 2.0f;
    const Vixen::SVO::BodyInstanceGpu frameInst = MakeInstance(0.0f, 0.0f, 0.0f, kRS, 0, 1.0f, 1.0f, 1.0f);

    node->SetInstances({ frameInst });
    node->Setup();
    // M2c fix: request eager brick residency BEFORE Compile — see RenderStoredSdfBodiesNoHoles's
    // identical comment. Without this, this mip-capable Stored-SDF octree defaults to lazy
    // residency and the shader shades from the mip fallback instead of the SDF channel data
    // this test exists to prove reaches the shader.
    node->RequestBrickResidency(true);
    SetTestEnv("VIXEN_STORED_SDF_DEMO", "1");
    ASSERT_NO_THROW(node->Compile());
    UnsetTestEnv("VIXEN_STORED_SDF_DEMO");

    NodeBuffers b;
    b.nodes       = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.bricks      = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.materials   = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.config      = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.sdf         = node->GetOutput(C::OCTREE_SDF_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.brickLookup = node->GetOutput(C::OCTREE_BRICKLOOKUP_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(b.config, VK_NULL_HANDLE);
    ASSERT_NE(b.sdf, VK_NULL_HANDLE);
    ASSERT_NE(b.brickLookup, VK_NULL_HANDLE);

    ASSERT_EQ(sizeof(Vixen::SVO::OctreeConfig), 432u)
        << "OctreeConfig must match the shader's 432-byte std140 configs[] ArrayStride";

    constexpr uint32_t kW = 512, kH = 512;
    const glm::vec3 focus = ShaderBodyCentre(frameInst);
    const float     R     = ShaderBodyRadius(frameInst);
    const glm::vec3 eye   = focus + glm::normalize(glm::vec3(0.3f, 0.25f, 1.0f)) * (R * 4.0f);
    const PushConstants pc = MakeCamera(eye, focus, kW, kH, 1);

    // Render the Stored-SDF sphere (octree 0) into RGBA.
    node->SetInstances({ MakeInstance(0.0f, 0.0f, 0.0f, kRS, 0u, 1.0f, 1.0f, 1.0f) });
    frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->Execute();
    VkBuffer inst = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    VkBuffer transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(inst, VK_NULL_HANDLE);

    // M2c fix: hit/hole/color-variation all read HitRecordBuffer (the buffer this shader
    // still writes post-784adff7/KI-018) instead of the dead colorImg — DO NOT revert to a
    // colorImg readback; see this file's HitRecordCpu comment. albedo is the RAW unshaded
    // material tint, so it's actually a BETTER oracle
    // for "does per-voxel color reach the shader" than the old lit-pixel readback (no risk
    // of lighting washing out/masking the band variation).
    std::vector<uint8_t> rgba; double renderMs = 0.0;
    std::vector<HitRecordCpu> hitRecords;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, inst, transform,
                                          b.sdf, b.brickLookup, pc, kW, kH, rgba, renderMs, &hitRecords));

    // ------------------------------------------------------------------
    // (a) SDF solid: fillRatio > 0.97 (no-regression oracle)
    // ------------------------------------------------------------------
    uint64_t totalBody = 0, totalSpan = 0;
    int bodyRows = 0, bodyPixels = 0;
    for (uint32_t y = 0; y < kH; ++y) {
        int first = -1, last = -1, cnt = 0;
        for (uint32_t x = 0; x < kW; ++x) {
            const HitRecordCpu& rec = hitRecords[static_cast<size_t>(y) * kW + x];
            if ((rec.flags & kHitRecordFlagHit) != 0u) {
                if (first < 0) first = int(x); last = int(x); ++cnt;
            }
        }
        if (first >= 0) { totalBody += cnt; totalSpan += (last - first + 1); ++bodyRows; bodyPixels += cnt; }
    }
    const double fillRatio = (totalSpan > 0) ? double(totalBody) / double(totalSpan) : 0.0;
    std::printf("[MULTICHANNEL] smooth sphere: bodyPx=%d rows=%d fillRatio=%.4f\n",
                bodyPixels, bodyRows, fillRatio);

    EXPECT_GT(bodyPixels, 20000) << "Multi-channel Stored-SDF sphere barely rendered.";
    EXPECT_GT(fillRatio, 0.97)
        << "Multi-channel Stored-SDF sphere has HOLES (fillRatio=" << fillRatio << " < 0.97)";

    // ------------------------------------------------------------------
    // (b) Per-voxel color varies: scan a horizontal row near the centre of the
    //     sphere disk, collect body pixels, and assert that the range of at
    //     least one channel (R/G/B) exceeds 0.10 (flat tint would FAIL).
    // ------------------------------------------------------------------
    // Pick the row in the vertical-centre half with the most body pixels.
    uint32_t bestRow = kH / 2;
    int bestCnt = 0;
    for (uint32_t y = kH / 4; y < 3 * kH / 4; ++y) {
        int cnt = 0;
        for (uint32_t x = 0; x < kW; ++x) {
            if ((hitRecords[static_cast<size_t>(y) * kW + x].flags & kHitRecordFlagHit) != 0u) ++cnt;
        }
        if (cnt > bestCnt) { bestCnt = cnt; bestRow = y; }
    }

    float rMin = 1.0f, rMax = 0.0f;
    float gMin = 1.0f, gMax = 0.0f;
    float blMin = 1.0f, blMax = 0.0f;
    int rowBodyPx = 0;
    for (uint32_t x = 0; x < kW; ++x) {
        const HitRecordCpu& rec = hitRecords[static_cast<size_t>(bestRow) * kW + x];
        if ((rec.flags & kHitRecordFlagHit) == 0u) continue;
        ++rowBodyPx;
        const float rf  = std::clamp(rec.albedo[0], 0.0f, 1.0f);
        const float gf  = std::clamp(rec.albedo[1], 0.0f, 1.0f);
        const float bff = std::clamp(rec.albedo[2], 0.0f, 1.0f);
        if (rf  < rMin)  rMin  = rf;   if (rf  > rMax)  rMax  = rf;
        if (gf  < gMin)  gMin  = gf;   if (gf  > gMax)  gMax  = gf;
        if (bff < blMin) blMin = bff;  if (bff > blMax) blMax = bff;
    }
    const float rRange  = rMax  - rMin;
    const float gRange  = gMax  - gMin;
    const float blRange = blMax - blMin;
    std::printf("[MULTICHANNEL] color range row=%u bodyPx=%d | R=[%.3f,%.3f] range=%.3f | "
                "G=[%.3f,%.3f] range=%.3f | B=[%.3f,%.3f] range=%.3f\n",
                bestRow, rowBodyPx, rMin, rMax, rRange, gMin, gMax, gRange, blMin, blMax, blRange);

    const float maxRange = (rRange > gRange) ? (rRange > blRange ? rRange : blRange)
                                              : (gRange > blRange ? gRange : blRange);
    EXPECT_GT(maxRange, 0.10f)
        << "Per-voxel color shows no variation (max channel range=" << maxRange
        << ") -- color channel is NOT reaching the shader (flat tint / color not wired).";

    // ------------------------------------------------------------------
    // (c) Write PNG for visual inspection (from HitRecord.albedo, not the dead colorImg)
    // ------------------------------------------------------------------
    std::vector<uint8_t> rgb(static_cast<size_t>(kW) * kH * 3);
    for (uint32_t i = 0; i < kW * kH; ++i) {
        const HitRecordCpu& rec = hitRecords[i];
        const bool hit = (rec.flags & kHitRecordFlagHit) != 0u;
        rgb[i * 3 + 0] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[0], 0.0f, 1.0f) * 255.0f) : 0;
        rgb[i * 3 + 1] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[1], 0.0f, 1.0f) * 255.0f) : 0;
        rgb[i * 3 + 2] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[2], 0.0f, 1.0f) * 255.0f) : 0;
    }
    const std::string outPath = GpuPngPath("glsl_sdf_multichannel.png");
    EXPECT_NE(stbi_write_png(outPath.c_str(), kW, kH, 3, rgb.data(), kW * 3), 0)
        << "stbi_write_png failed for " << outPath;
    std::printf("[MULTICHANNEL] %ux%u | render=%.0f ms | -> %s\n", kW, kH, renderMs, outPath.c_str());

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

// ---------------------------------------------------------------------------
// P2.1 M2 — Recipe-baked body render gate.
//
// Injects a sphere∪sphere peanut recipe into octree 0 via SetBakeRecipe before
// Compile. The resulting body cannot be produced by any hardcoded recipe, which
// proves the materialization path (recipe → BakeRecipeInstructionsToSdfWorld →
// Stored octree → shipped BodyInstanceRayMarch.comp shader) end-to-end.
//
// Oracle: peanut silhouette is SOLID — fillRatio > 0.97, bodyPixels > 20000.
// PNG: /tmp/glsl_sdf_recipe_peanut.png (controller reads it).
// ---------------------------------------------------------------------------
TEST_F(BodyInstanceRayMarchRenderTest, RenderRecipeBakedBody) {
    std::cout << "[ lavapipe ] selected physical device: '" << selectedDeviceName_
              << "' (software rasterizer confirmed)\n";
    ASSERT_TRUE(softwareConfirmed_);

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_render_recipe");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    constexpr float kRS = 2.0f;
    const Vixen::SVO::BodyInstanceGpu frameInst = MakeInstance(0.0f, 0.0f, 0.0f, kRS, 0, 1.0f, 1.0f, 1.0f);
    node->SetInstances({ frameInst });

    // Build a sphere∪sphere peanut recipe, OBJECT-CENTERED (Inc2a re-derivation): the node's
    // VIXEN_STORED_SDF_DEMO path bakes bakeRecipe_ via BakeRecipeInstructionsToSdfWorld with
    // center=(32,32,32) (BodyOctreeSceneNode.cpp's kSdfCenter), which now applies `p - center`
    // before evalRecipe -- and Sphere's data[0..2] is its OWN local center offset, added on top
    // of that already-centered point. So a sphere must be authored RELATIVE to local origin, not
    // at the old raw-grid-absolute (26/38, 32, 32) (which pre-fix coincided with grid-absolute
    // since center was ignored; post-fix that same value would double-offset by center, landing
    // near grid (-6,0,0)/(6,0,0) as an absolute coordinate rather than the intended local one).
    // Two overlapping spheres at local x=-6 and x=+6, radius=16 each → forms a peanut shape the
    // hardcoded recipes cannot produce; center=(32,32,32) places the pair back at grid (26,32,32)
    // / (38,32,32) -- the same effective grid position as before the fix.
    auto makeSph = [](glm::vec3 c, float r) {
        Vixen::SVO::Recipe::SdfInstruction in{};
        in.opCode  = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Sphere);
        in.data[0] = c.x; in.data[1] = c.y; in.data[2] = c.z; in.data[3] = r;
        return in;
    };
    Vixen::SVO::Recipe::SdfInstruction uni{};
    uni.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Union);

    node->SetBakeRecipe({
        makeSph({-6.0f, 0.0f, 0.0f}, 16.0f),  // left lobe (local; grid-absolute 26,32,32)
        makeSph({ 6.0f, 0.0f, 0.0f}, 16.0f),  // right lobe (local; grid-absolute 38,32,32)
        uni                                     // union → peanut
    });

    node->Setup();
    // M2c fix: request eager brick residency BEFORE Compile — see RenderStoredSdfBodiesNoHoles's
    // identical comment. This recipe-baked octree is mip-capable too, so it would otherwise
    // default to lazy residency and never exercise the SDF traversal this test proves out.
    node->RequestBrickResidency(true);
    SetTestEnv("VIXEN_STORED_SDF_DEMO", "1");
    ASSERT_NO_THROW(node->Compile());
    UnsetTestEnv("VIXEN_STORED_SDF_DEMO");

    NodeBuffers b;
    b.nodes       = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.bricks      = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.materials   = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.config      = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.sdf         = node->GetOutput(C::OCTREE_SDF_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    b.brickLookup = node->GetOutput(C::OCTREE_BRICKLOOKUP_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(b.config,      VK_NULL_HANDLE);
    ASSERT_NE(b.sdf,         VK_NULL_HANDLE);
    ASSERT_NE(b.brickLookup, VK_NULL_HANDLE);

    ASSERT_EQ(sizeof(Vixen::SVO::OctreeConfig), 432u)
        << "OctreeConfig must match the shader's 432-byte std140 configs[] ArrayStride";

    constexpr uint32_t kW = 512, kH = 512;
    const glm::vec3 focus = ShaderBodyCentre(frameInst);
    const float     R     = ShaderBodyRadius(frameInst);
    const glm::vec3 eye   = focus + glm::normalize(glm::vec3(0.3f, 0.25f, 1.0f)) * (R * 4.0f);
    const PushConstants pc = MakeCamera(eye, focus, kW, kH, 1);

    // Render octree 0 (recipe-baked peanut).
    node->SetInstances({ MakeInstance(0.0f, 0.0f, 0.0f, kRS, 0u, 1.0f, 1.0f, 1.0f) });
    frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->Execute();
    VkBuffer inst = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    VkBuffer transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(inst, VK_NULL_HANDLE);

    // M2c fix: hit/hole oracle reads HitRecordBuffer (still written post-784adff7/KI-018)
    // instead of the dead colorImg — DO NOT revert to a colorImg readback; see this file's
    // HitRecordCpu comment. PNG rendered from albedo.
    std::vector<uint8_t> rgba; double ms = 0.0;
    std::vector<HitRecordCpu> hitRecords;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, inst, transform,
                                         b.sdf, b.brickLookup, pc, kW, kH, rgba, ms, &hitRecords));

    // Write PNG (controller reads this to verify visually).
    const std::string outPath = GpuPngPath("glsl_sdf_recipe_peanut.png");
    {
        std::vector<uint8_t> rgb(static_cast<size_t>(kW) * kH * 3);
        for (uint32_t i = 0; i < kW * kH; ++i) {
            const HitRecordCpu& rec = hitRecords[i];
            const bool hit = (rec.flags & kHitRecordFlagHit) != 0u;
            rgb[i*3+0] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[0], 0.0f, 1.0f) * 255.0f) : 0;
            rgb[i*3+1] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[1], 0.0f, 1.0f) * 255.0f) : 0;
            rgb[i*3+2] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[2], 0.0f, 1.0f) * 255.0f) : 0;
        }
        EXPECT_NE(stbi_write_png(outPath.c_str(), kW, kH, 3, rgb.data(), kW * 3), 0)
            << "stbi_write_png failed for " << outPath;
    }

    // Solid-silhouette oracle (same as RenderStoredSdfBodiesNoHoles smooth sphere check).
    uint64_t totalBody = 0, totalSpan = 0;
    int bodyRows = 0, bodyPixels = 0;
    for (uint32_t y = 0; y < kH; ++y) {
        int first = -1, last = -1, cnt = 0;
        for (uint32_t x = 0; x < kW; ++x) {
            const HitRecordCpu& rec = hitRecords[static_cast<size_t>(y) * kW + x];
            if ((rec.flags & kHitRecordFlagHit) != 0u) {
                if (first < 0) first = int(x); last = int(x); ++cnt;
            }
        }
        if (first >= 0) { totalBody += cnt; totalSpan += (last - first + 1); ++bodyRows; bodyPixels += cnt; }
    }
    const double fillRatio = (totalSpan > 0) ? double(totalBody) / double(totalSpan) : 0.0;
    std::printf("[RECIPE] peanut: bodyPx=%d rows=%d fillRatio=%.4f | render=%.0f ms | -> %s\n",
                bodyPixels, bodyRows, fillRatio, ms, outPath.c_str());

    EXPECT_GT(bodyPixels, 20000) << "recipe-baked body barely rendered";
    EXPECT_GT(fillRatio, 0.97)   << "recipe-baked body has interior holes (fillRatio=" << fillRatio << ")";

    // Rotate the asymmetric peanut 90 degrees about the camera axis. The affine is
    // centered on the same world point, so the exact CPU screen-space oracle is a
    // quarter-turn of the identity hit mask: (x,y) -> (width-1-y,x).
    const glm::mat4 rotateAboutCamera =
        glm::translate(glm::mat4(1.0f), focus) *
        glm::rotate(glm::mat4(1.0f), glm::radians(90.0f), glm::normalize(pc.cameraDir)) *
        glm::translate(glm::mat4(1.0f), -focus);
    Vixen::SVO::BodyInstanceGpu rotatedPeanut = frameInst;
    Vixen::SVO::SetInstanceTransform(
        rotatedPeanut, rotateAboutCamera * Vixen::SVO::ToMat4(frameInst.transform.localToWorld));
    node->SetInstances({rotatedPeanut});
    frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->Execute();
    const VkBuffer rotatedMaterials =
        node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    const VkBuffer rotatedTransforms =
        node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    ASSERT_NE(rotatedMaterials, VK_NULL_HANDLE);
    ASSERT_NE(rotatedTransforms, VK_NULL_HANDLE);
    std::vector<HitRecordCpu> rotatedHits;
    std::vector<uint8_t> rotatedRgba;
    double rotatedMs = 0.0;
    ASSERT_NO_FATAL_FAILURE(RenderToRgba(
        b.nodes, b.bricks, b.materials, b.config, rotatedMaterials, rotatedTransforms,
        b.sdf, b.brickLookup, pc, kW, kH, rotatedRgba, rotatedMs, &rotatedHits));

    size_t identityCount = 0, rotatedCount = 0, rotatedIntersection = 0, changedPixels = 0;
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const bool identityHit =
                (hitRecords[static_cast<size_t>(y) * kW + x].flags & kHitRecordFlagHit) != 0u;
            const bool rotatedHit =
                (rotatedHits[static_cast<size_t>(y) * kW + x].flags & kHitRecordFlagHit) != 0u;
            identityCount += identityHit ? 1u : 0u;
            rotatedCount += rotatedHit ? 1u : 0u;
            changedPixels += identityHit != rotatedHit ? 1u : 0u;
            if (identityHit) {
                const uint32_t quarterTurnX = kW - 1u - y;
                const uint32_t quarterTurnY = x;
                rotatedIntersection +=
                    (rotatedHits[static_cast<size_t>(quarterTurnY) * kW + quarterTurnX].flags &
                     kHitRecordFlagHit) != 0u ? 1u : 0u;
            }
        }
    }
    const size_t rotatedUnion = identityCount + rotatedCount - rotatedIntersection;
    const double rotatedMathIou = rotatedUnion == 0u
        ? 0.0 : static_cast<double>(rotatedIntersection) / static_cast<double>(rotatedUnion);
    std::printf("[R424-ROTATION] identity=%zu rotated=%zu quarter-turn IoU=%.5f changed=%zu render=%.0f ms\n",
                identityCount, rotatedCount, rotatedMathIou, changedPixels, rotatedMs);
    EXPECT_GT(rotatedMathIou, 0.985)
        << "rotated asymmetric Stored-SDF recipe does not match the affine quarter-turn math";
    EXPECT_GT(changedPixels, 1000u)
        << "rotating the asymmetric peanut did not change its projected silhouette";

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

// ---------------------------------------------------------------------------
// P2.3 M2 — Live edit → re-materialize → re-render gate.
//
// Renders octree 0 as a single sphere (A), edits the recipe to a sphere∪sphere
// peanut (B) via SetBakeRecipe AFTER Compile, drives one Execute (which
// re-materializes), re-reads the (new) handles, and re-renders. B must be a
// WIDER body than A — proving the GPU saw the edit with no graph rebuild.
//
// PNGs: /tmp/glsl_sdf_remat_A.png (sphere), /tmp/glsl_sdf_remat_B.png (peanut).
// ---------------------------------------------------------------------------
TEST_F(BodyInstanceRayMarchRenderTest, RematerializeEditLoop) {
    ASSERT_TRUE(softwareConfirmed_);
    using C = BodyOctreeSceneNodeConfig;

    CashSystem::MainCacher mainCacher;
    NodeTypeRegistry registry;
    RenderGraph asyncGraph(&registry, nullptr, nullptr, &mainCacher);
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_render_remat");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);
    node->SetOwningGraph(&asyncGraph);

    Resource deviceRes; SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;   SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;  uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    constexpr float kRS = 2.0f;
    const Vixen::SVO::BodyInstanceGpu frameInst = MakeInstance(0.0f, 0.0f, 0.0f, kRS, 0, 1.0f, 1.0f, 1.0f);
    node->SetInstances({ frameInst });

    auto makeSph = [](glm::vec3 c, float r) {
        Vixen::SVO::Recipe::SdfInstruction in{};
        in.opCode  = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Sphere);
        in.data[0] = c.x; in.data[1] = c.y; in.data[2] = c.z; in.data[3] = r;
        return in;
    };
    Vixen::SVO::Recipe::SdfInstruction uni{};
    uni.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Union);

    // Recipe A: a single centred sphere (one round lobe). Inc2a: object-centered (local
    // origin) -- center=(32,32,32) (kSdfCenter) places it at grid (32,32,32), same effective
    // position as the old grid-absolute (32,32,32) (this one was already at grid-center, so
    // migrating to local (0,0,0) is a no-op in effective grid position).
    node->SetBakeRecipe({ makeSph({0.0f, 0.0f, 0.0f}, 18.0f) });

    node->Setup();
    // M2c fix: request eager brick residency BEFORE the first Compile — see
    // RenderStoredSdfBodiesNoHoles's identical comment (this recipe-baked octree is
    // mip-capable too, defaulting to lazy residency otherwise). residencyExplicitlyRequested_
    // latches this as an explicit grant, which survives the post-edit Rematerialize() below
    // by design (BodyOctreeSceneNode.h's own doc comment on that field) — so one call here
    // covers both A and B renders.
    node->RequestBrickResidency(true);
    // Keep STORED_SDF_DEMO set across BOTH executes — the edit Execute's Rematerialize()
    // re-runs EnsureOctreesBuilt(), which gates on this env var.
    SetTestEnv("VIXEN_STORED_SDF_DEMO", "1");
    ASSERT_NO_THROW(node->Compile());      // bakes recipe A; clears recipeDirty_
    ASSERT_TRUE(node->HasPublishedShellGeneration())
        << "initial shell generation must be published before Compile exposes its buffers";
    ASSERT_EQ(node->ShellFullDeriveCount(), 1u);
    frameIndex = 0;
    SetHandleVal<uint32_t>(frameRes, frameIndex);
    ASSERT_NO_THROW(node->Execute()); // initialize the per-frame instance stream before rendering A
    constexpr uint32_t kW = 512, kH = 512;
    const glm::vec3 focus = ShaderBodyCentre(frameInst);
    const float     R     = ShaderBodyRadius(frameInst);
    const glm::vec3 eye   = focus + glm::normalize(glm::vec3(0.3f, 0.25f, 1.0f)) * (R * 4.0f);
    const PushConstants pc = MakeCamera(eye, focus, kW, kH, 1);

    // Re-reads handles each call so a re-materialized (recreated) buffer is picked up.
    auto renderAndMeasure = [&](const char* png, int& outWidth, int& outBodyPx,
                                std::vector<uint8_t>* outStableBytes = nullptr) {
        NodeBuffers b;
        b.nodes       = node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        b.bricks      = node->GetOutput(C::OCTREE_BRICKS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        b.materials   = node->GetOutput(C::OCTREE_MATERIALS_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        b.config      = node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        b.sdf         = node->GetOutput(C::OCTREE_SDF_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        b.brickLookup = node->GetOutput(C::OCTREE_BRICKLOOKUP_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        VkBuffer inst = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        VkBuffer transform = node->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        ASSERT_NE(b.sdf, VK_NULL_HANDLE);
        ASSERT_NE(inst,  VK_NULL_HANDLE);

        // M2c fix: width/hit oracle reads HitRecordBuffer (still written post-784adff7/KI-018)
        // instead of the dead colorImg — DO NOT revert to a colorImg readback; see this file's
        // HitRecordCpu comment. PNG from albedo.
        std::vector<uint8_t> rgba; double ms = 0.0;
        std::vector<HitRecordCpu> hitRecords;
        ASSERT_NO_FATAL_FAILURE(RenderToRgba(b.nodes, b.bricks, b.materials, b.config, inst, transform,
                                             b.sdf, b.brickLookup, pc, kW, kH, rgba, ms, &hitRecords));
        if (outStableBytes != nullptr) {
            // HitRecordCpu has four std430 padding words. Compare only its defined
            // render payload plus instance index, excluding any driver-dependent tail.
            constexpr size_t kStableBytesPerPixel = 52u;
            outStableBytes->resize(hitRecords.size() * kStableBytesPerPixel);
            for (size_t i = 0; i < hitRecords.size(); ++i) {
                uint8_t* dst = outStableBytes->data() + i * kStableBytesPerPixel;
                std::memcpy(dst, &hitRecords[i], 48u);
                std::memcpy(dst + 48u, &hitRecords[i]._pad0[0], sizeof(uint32_t));
            }
        }
        {
            std::vector<uint8_t> rgb(static_cast<size_t>(kW) * kH * 3);
            for (uint32_t i = 0; i < kW * kH; ++i) {
                const HitRecordCpu& rec = hitRecords[i];
                const bool hit = (rec.flags & kHitRecordFlagHit) != 0u;
                rgb[i*3+0] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[0], 0.0f, 1.0f) * 255.0f) : 0;
                rgb[i*3+1] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[1], 0.0f, 1.0f) * 255.0f) : 0;
                rgb[i*3+2] = hit ? static_cast<uint8_t>(std::clamp(rec.albedo[2], 0.0f, 1.0f) * 255.0f) : 0;
            }
            if (png != nullptr) {
                EXPECT_NE(stbi_write_png(png, kW, kH, 3, rgb.data(), kW*3), 0)
                    << "stbi_write_png failed for " << png;
            }
        }
        int minX = int(kW), maxX = -1, bodyPx = 0;
        for (uint32_t y = 0; y < kH; ++y) for (uint32_t x = 0; x < kW; ++x) {
            const HitRecordCpu& rec = hitRecords[static_cast<size_t>(y)*kW + x];
            if ((rec.flags & kHitRecordFlagHit) != 0u) {
                if (int(x) < minX) minX = int(x);
                if (int(x) > maxX) maxX = int(x);
                ++bodyPx;
            }
        }
        outWidth  = (maxX < minX) ? 0 : (maxX - minX + 1);
        outBodyPx = bodyPx;
    };

    // --- render A (single sphere) ---
    int widthA = 0, pxA = 0;
    renderAndMeasure(GpuPngPath("glsl_sdf_remat_A.png").c_str(), widthA, pxA);

    // --- EDIT at runtime: sphere∪sphere peanut (two offset lobes, wider than A) ---
    // Inc2a: object-centered (local); center=(32,32,32) places the pair back at the same
    // effective grid position as the old grid-absolute (24,32,32)/(40,32,32).
    const uint64_t generationA = node->PublishedShellGeneration();
    node->SetBakeRecipe({
        makeSph({-8.0f, 0.0f, 0.0f}, 16.0f),
        makeSph({ 8.0f, 0.0f, 0.0f}, 16.0f),
        uni
    });
    for (uint32_t frame = 0; frame < 1000u &&
         node->PublishedShellGeneration() == generationA; ++frame) {
        frameIndex = frame % 2u;
        SetHandleVal<uint32_t>(frameRes, frameIndex);
        ASSERT_NO_THROW(node->Execute());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_GT(node->PublishedShellGeneration(), generationA) << "edited shell generation timed out";
    ASSERT_EQ(node->ShellFullDeriveCount(), 2u);
    UnsetTestEnv("VIXEN_STORED_SDF_DEMO");

    // --- render B on eight consecutive frames after the publication flip ---
    int widthB = 0, pxB = 0;
    std::vector<uint8_t> firstFrameBytes;
    renderAndMeasure(GpuPngPath("glsl_sdf_remat_B.png").c_str(), widthB, pxB, &firstFrameBytes);
    const uint64_t generationB = node->PublishedShellGeneration();
    for (uint32_t frame = 1; frame < 8u; ++frame) {
        frameIndex = frame % 2u;
        SetHandleVal<uint32_t>(frameRes, frameIndex);
        ASSERT_NO_THROW(node->Execute());
        ASSERT_EQ(node->PublishedShellGeneration(), generationB);
        std::vector<uint8_t> frameBytes;
        int frameWidth = 0, framePixels = 0;
        renderAndMeasure(nullptr, frameWidth, framePixels, &frameBytes);
        EXPECT_EQ(frameBytes, firstFrameBytes) << "render bytes changed on post-flip frame " << frame;
    }
    UnsetTestEnv("VIXEN_STORED_SDF_DEMO");

    std::printf("[REMAT] A: width=%d px=%d  B: width=%d px=%d  (B = wider peanut)\n",
                widthA, pxA, widthB, pxB);
    EXPECT_GT(widthA, 0) << "shape A (sphere) did not render";
    EXPECT_GT(pxB, 20000) << "shape B barely rendered";
    EXPECT_GT(widthB, static_cast<int>(widthA * 1.15f))
        << "edit did NOT re-materialize: B not wider than A (widthA=" << widthA
        << " widthB=" << widthB << ")";

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
}

}  // namespace
