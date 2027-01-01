/**
 * @file test_body_octree_lifetime.cpp
 * @brief GPU-resource lifetime test for BodyOctreeSceneNode.
 *
 * Empirically verifies the per-frame RING + create-once/teardown-once lifecycle that
 * BodyOctreeSceneNode was fixed to use, under the Khronos validation layer. The whole
 * point is to RUN the real node lifecycle on a real device and let validation catch
 * object-lifetime errors (destroy-while-bound, double-free, freeing mapped memory,
 * leaked objects at device destroy).
 *
 * Hardware GPU required. Software debugging requires VIXEN_ALLOW_SOFTWARE_VULKAN=1.
 *
 * WHAT THIS PROVES vs DEFERS (honest scope):
 *   PROVES (validation catches these on a real driver):
 *     - per-frame ring upload does NOT destroy/recreate per frame (no destroy-while-bound),
 *     - grow path (after the slot fence) reallocates with no
 *       destroy-while-bound and capacity actually grows,
 *     - Cleanup(Recompile) keeps the buffers (no "destroyed object still in use"),
 *     - Cleanup(FinalTeardown)+vkDestroyDevice reports NO leaked objects, no double-free.
 *   DEFERS: a true multi-frame GPU TIMING race on lavapipe (which serializes submits) — Dozen
 *     runs are a stronger check here since it does not serialize the same way.
 *
 * Run: ./test_body_octree_lifetime
 *   (VixenSelectWslGpuIcd() auto-selects Dozen on WSL2 if provisioned; set VK_ICD_FILENAMES
 *   explicitly to force a specific ICD, e.g. lavapipe for comparison.)
 */

#include "VulkanAdapterPolicy.h"
#include <gtest/gtest.h>
#include <latch>

#include "Nodes/BodyOctreeSceneNode.h"
#include "Data/Nodes/BodyOctreeSceneNodeConfig.h"
#include "Data/Nodes/FrameSyncNodeConfig.h"         // MAX_FRAMES_IN_FLIGHT (== node's kRingSize)
#include "Data/Core/CompileTimeResourceSystem.h"   // Resource
#include "Core/NodeContext.h"                       // CleanupReason
#include "Core/RenderGraph.h"
#include "Core/NodeTypeRegistry.h"
#include "MainCacher.h"
#include "VulkanDevice.h"

#include "ShellOctreeGpu.h"                          // Vixen::SVO::BodyInstanceGpu
#include "SdfBake.h"                                 // BakeRecipeToSdfWorld / BuildSdfBodyOctree
#include "SdfRecipes.h"                              // RECIPE_SPHERE, RecipeParams
#include "Recipe/RecipeRegistry.h"                   // Recipe-Parameterization M3 Task 9: ReadParam program
#include "Recipe/SdfInstruction.h"
#include "TestVkValidation.h"
#include "VulkanGlobalNames.h"                        // VixenSelectWslGpuIcd
#include "Memory/DeviceBudgetManager.h"
#include "Memory/DirectAllocator.h"
#include "ShaderCompiler.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace Vixen::RenderGraph;
using Vixen::Vulkan::Resources::VulkanDevice;

namespace Vixen::RenderGraph {

// Check the device bytes as well as the host copies. A rollback that only resets
// the serial, or restores a handle after overwriting its memory, must fail.
struct RecipeSceneProbe {
    // Register a synthetic layout without a compiled field. Real scenes can
    // only install layouts along with their programs via PublishRecipes.
    static auto Register(BodyOctreeSceneNode& scene, uint32_t id, uint32_t needed, std::span<const float> defaults) {
        return scene.recipeValues_.SetRecipe(id, needed, defaults);
    }

    static const auto& Materials(const BodyOctreeSceneNode& scene) { return scene.instanceMaterials_; }

    static const float* DistanceSlot(BodyOctreeSceneNode& scene, uint32_t slot) {
        return static_cast<const float*>(scene.distanceFrames_.GetUniformBufferMapped(slot));
    }

    static const auto* MaterialSlot(BodyOctreeSceneNode& scene, uint32_t slot) {
        return static_cast<const Vixen::SVO::BodyInstanceMaterialGpu*>(
            scene.materialPerFrame_.GetUniformBufferMapped(slot));
    }

    static size_t CapacityWords(BodyOctreeSceneNode& scene, uint32_t slot) {
        if (!scene.distanceFrames_.IsInitialized()) return 0;
        return scene.distanceFrames_.GetFrameData(slot).uniformBufferSize / sizeof(float);
    }

    static size_t InputBytes(const BodyOctreeSceneNode& scene, uint32_t slot) {
        return scene.distanceVersions_.at(slot).inputBytesWritten;
    }

    // Feed the ray-query builder a controlled shell directory. The ID shader reads only
    // the TLAS, so the first octree can occupy a large prefix without baking a large world.
    static void SetProxyCount(BodyOctreeSceneNode& scene, uint32_t index, size_t count) {
        scene.shellCache_.perOctree.at(index).proxyAabbs.assign(count,
            Vixen::SVO::ShellProxyAabb{{-1.f, -1.f, -1.f}, 0, {1.f, 1.f, 1.f}, index});
        ++scene.rtQueryGeometryEpoch_;
    }

    static auto Handles(const BodyOctreeSceneNode& scene) {
        return std::tuple{scene.occupancyGridBuffer_, scene.distanceSerial_,
                          scene.glyphOutlineBuffer_, scene.glyphOutlineFlatBuffer_,
                          scene.rtQueryGeometryEpoch_, scene.recipeLodBandGeneration_,
                          scene.pendingRetire_.size(), scene.uploadLedger_.size(),
                          scene.CurrentRtQueryTlas(), scene.distanceLayout_.get()};
    }

    template<class T>
    static void CheckBuffer(VkDevice device, VkDeviceMemory memory, Resource* output,
                            VkBuffer handle, const std::vector<T>& expected) {
        ASSERT_NE(output, nullptr);
        ASSERT_EQ(output->GetHandle<VkBuffer>(), handle);
        void* mapped = nullptr;
        const auto bytes = expected.size() * sizeof(T);
        ASSERT_EQ(vkMapMemory(device, memory, 0, bytes, 0, &mapped), VK_SUCCESS);
        EXPECT_EQ(std::memcmp(mapped, expected.data(), bytes), 0);
        vkUnmapMemory(device, memory);
    }

    static void CheckFrame(BodyOctreeSceneNode& scene, uint32_t slot, uint32_t value) {
        using C = BodyOctreeSceneNodeConfig;
        ASSERT_NO_THROW(scene.Execute());
        EXPECT_EQ(scene.GetOutput(C::INSTANCE_TRANSFORM_BUFFER.index, 0)->GetHandle<VkBuffer>(),
                  scene.transformPerFrame_.GetUniformBuffer(slot));
        ASSERT_GE(scene.cameraBounds_.size(), 2u);
        EXPECT_EQ(scene.cameraBounds_.front().radius, float(value));
        EXPECT_EQ(scene.cameraBounds_[1].centerX, float(value));
        EXPECT_EQ(scene.recipeLodBands_.rows.at(0).variantRecipeId, value);
        // The published words now prefix the camera slot's actual distance buffer.
        CameraData camera{};
        camera.cameraPos={0,0,-10};
        camera.cameraDir={0,0,1};
        camera.cameraRight={1,0,0};
        camera.cameraUp={0,1,0};
        camera.fov=45;
        camera.aspect=1;
        auto view=MakeTileBinView(camera,64,64,1);
        auto buffer=scene.DistanceFrame(slot,view);
        ASSERT_NE(buffer,VK_NULL_HANDLE);
        ASSERT_EQ(buffer,scene.distanceFrames_.GetUniformBuffer(slot));
        const auto* data=DistanceSlot(scene, slot);
        ASSERT_NE(data,nullptr);
        ASSERT_GE(scene.distanceFrames_.GetFrameData(slot).uniformBufferSize,scene.occupancyGrid_.size()*sizeof(float));
        EXPECT_EQ(std::memcmp(data,scene.occupancyGrid_.data(),scene.occupancyGrid_.size()*sizeof(float)),0);
        const auto* material = MaterialSlot(scene, slot);
        ASSERT_NE(material, nullptr);
        ASSERT_EQ(material->recipeId, 7u);
        ASSERT_EQ(scene.InstanceInputs(0).size(), 8u);
        EXPECT_EQ(data[material->parameterStart + 7u], 100.f + value);
    }

    static void Check(BodyOctreeSceneNode& scene, VkDevice device, uint32_t value, size_t words) {
        using C = BodyOctreeSceneNodeConfig;
        const std::vector<float> expected(words, float(value));
        EXPECT_EQ(scene.occupancyGrid_, expected);
        ASSERT_NE(scene.recipeBoundSpheres_.at(7).field, nullptr);
        EXPECT_EQ(scene.recipeBoundSpheres_.at(7).field->calls.size(), words);
        ASSERT_EQ(scene.cameraBounds_.size(), words + 1);
        EXPECT_EQ(scene.cameraBounds_[1].centerX, float(value));
        EXPECT_EQ(scene.glyphOutlineInstances_.at(0).SegmentCount, value);
        EXPECT_EQ(scene.glyphOutlineFlatWords_.at(0), value);
        EXPECT_EQ(scene.emitterShapes_.surfaceCells.at(0), value);
        EXPECT_EQ(scene.recipeBoundSpheres_.at(7).radius, float(value));
        EXPECT_EQ(scene.recipeLodBands_.rows.at(0).variantRecipeId, value);

        CheckBuffer(device, scene.glyphOutlineMemory_, scene.GetOutput(C::GLYPH_OUTLINE_BUFFER.index, 0),
                    scene.glyphOutlineBuffer_, scene.glyphOutlineInstances_);
        CheckBuffer(device, scene.glyphOutlineFlatMemory_, scene.GetOutput(C::GLYPH_OUTLINE_FLAT_BUFFER.index, 0),
                    scene.glyphOutlineFlatBuffer_, scene.glyphOutlineFlatWords_);
    }
};

} // namespace Vixen::RenderGraph

namespace {

// ---------------------------------------------------------------------------
// Validation message capture
// ---------------------------------------------------------------------------
// A process-global sink the debug-utils messenger writes into. gtest fixtures are
// instantiated per-test; the messenger callback is a C function pointer, so the
// simplest robust wiring is a file-local sink guarded by a mutex.
struct ValidationSink {
    std::mutex mu;
    std::vector<std::string> errors;    // ERROR severity (always fails the test)
    std::vector<std::string> warnings;  // WARNING severity (reported; lifetime ones fail)

    void Reset() {
        std::lock_guard<std::mutex> lock(mu);
        errors.clear();
        warnings.clear();
    }
};

ValidationSink g_sink;

VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* /*userData*/)
{
    if (!data || !data->pMessage) {
        return VK_FALSE;
    }
    std::lock_guard<std::mutex> lock(g_sink.mu);
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        // The Windows validation loader emits this registry lookup diagnostic for
        // an optional device GUID on AMD drivers. It is not a Vulkan object-lifetime
        // validation message and appears before the first test operation.
#ifdef _WIN32
        const std::string message(data->pMessage);
        if (message.find("windows_get_device_registry_files: unable to obtain GUID for:7 error:37")
                == std::string::npos)
            g_sink.errors.push_back(message);
#else
        g_sink.errors.emplace_back(data->pMessage);
#endif
    } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        g_sink.warnings.emplace_back(data->pMessage);
    }
    return VK_FALSE;  // never abort the offending call; we assert in the test
}

// Lifetime-relevant substrings — a WARNING containing any of these is treated as a
// hard failure (validation sometimes reports use-after-free / leaks at WARNING).
bool IsLifetimeMessage(const std::string& m) {
    static const char* kNeedles[] = {
        "in use", "still in use", "freed", "destroyed", "has not been destroyed",
        "was destroyed", "double", "leak", "VkBuffer", "VkDeviceMemory",
        "bound to", "mapped",
    };
    for (const char* n : kNeedles) {
        if (m.find(n) != std::string::npos) return true;
    }
    return false;
}

TEST(BodyInstanceRtTransform, CopiesLocalToWorldRowsWithoutTranspose) {
    Vixen::SVO::Affine3x4Gpu localToWorld{};
    for (uint32_t row = 0; row < 3u; ++row) {
        for (uint32_t column = 0; column < 4u; ++column) {
            localToWorld.rows[row][column] = static_cast<float>(row * 4u + column) + 0.25f;
        }
    }
    const Vixen::SVO::Affine3x4Gpu identityChild{};
    const Vixen::SVO::Affine3x4Gpu composed = Vixen::SVO::ComposeAffine(localToWorld, identityChild);
    const VkTransformMatrixKHR rtTransform = ToVkTransformMatrix(composed);

    EXPECT_EQ(std::memcmp(rtTransform.matrix, localToWorld.rows, sizeof(localToWorld.rows)), 0)
        << "VkTransformMatrixKHR must receive localToWorld's row-major 3x4 bytes directly";
}

TEST(BodyOctreeRecipeGeneration, ParameterOnlyDeltaInvalidatesOffCameraGeometry) {
    BodyOctreeSceneNodeType type("BodyOctreeScene");
    auto base = type.CreateInstance("animated_caster");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(base.get());
    ASSERT_NE(node, nullptr);
    Vixen::SVO::BodyInstanceGpu caster{};
    Vixen::SVO::SetInstanceTranslationScale(caster, {20000,0,0}, 1.0f);
    caster.material.providerKind = 1u;
    caster.material.recipeId = 7u;
    std::vector<float> host(8);
    caster.values = {0u, 8u};
    ASSERT_FALSE(RecipeSceneProbe::Register(*node, 7u, 8u, host));
    node->SetInstances({caster}, host);
    node->ClearNeedsRecompile();
    const auto epoch = node->GetInstanceEpoch();
    const std::array changed{21.f};
    ASSERT_TRUE(node->UpdateValues(7, changed));
    EXPECT_NE(node->GetInstanceEpoch(), epoch);
    EXPECT_FALSE(node->NeedsRecompile());
    const auto after = node->GetInstanceEpoch();
    ASSERT_TRUE(node->UpdateValues(7, changed));
    EXPECT_EQ(node->GetInstanceEpoch(), after);
}

TEST(BodyOctreeRecipeGeneration, OnlyTheLatestCompleteProgramCanBePublished) {
    using namespace Vixen::SVO::Recipe;
    RecipePublication versions;
    auto stage = [&](uint64_t generation, float value) {
        CompiledRecipes snapshot;
        snapshot.words.push_back(value);
        snapshot.functions = std::to_string(value);
        versions.Stage(generation, std::move(snapshot));
    };
    stage(1, 1);
    ASSERT_TRUE(versions.Publish(1));
    stage(2, 2);
    stage(3, 3);
    EXPECT_FALSE(versions.Publish(2));
    EXPECT_EQ(versions.Live().words[0], 1);
    EXPECT_EQ(versions.Live().functions, std::to_string(1.f));
    EXPECT_TRUE(versions.Pending());
    ASSERT_TRUE(versions.Publish(3));
    EXPECT_FALSE(versions.Pending());
    EXPECT_EQ(versions.Live().words[0], 3);
    EXPECT_EQ(versions.Live().functions, std::to_string(3.f));
    EXPECT_FALSE(versions.Publish(3));
}

TEST(BodyOctreeRecipeGeneration, WorkerPublishesOnlyTheLatestCompleteEdit) {
    using namespace Vixen::SVO::Recipe;
    using Product = BodyOctreeSceneNode::Product;
    RecipeJit::FrameBuilder<Product> worker;
    RecipePublication live;
    std::exception_ptr failure;
    const auto build = [](uint32_t id) {
        Product product;
        product.code.words.assign(2, float(id));
        product.code.functions = std::to_string(id);
        return product;
    };
    live.Stage(1, build(1).code);
    ASSERT_TRUE(live.Publish(1));

    std::latch started{1}, release{1};
    worker.submit(2, [&] {
        started.count_down();
        release.wait();
        return build(2);
    });
    started.wait();
    EXPECT_FALSE(worker.take(2, false, failure));
    EXPECT_EQ(live.Live().functions, "1");
    EXPECT_EQ(live.Live().words.front(), 1.f);
    worker.submit(3, [&] {
        ADD_FAILURE() << "queued edit was superseded";
        return build(3);
    });
    worker.submit(4, [&] { return build(4); });
    release.count_down();
    auto latest = worker.take(4, true, failure);
    ASSERT_TRUE(latest);
    live.Stage(4, std::move(latest->code));
    EXPECT_EQ(live.Live().functions, "1");
    ASSERT_TRUE(live.Publish(4));
    EXPECT_EQ(live.Live().functions, "4");
    EXPECT_EQ(live.Live().words.front(), 4.f);

    worker.submit(5, []() -> Product { throw std::runtime_error("broken edit"); });
    EXPECT_FALSE(worker.take(5, true, failure));
    EXPECT_TRUE(failure);
    EXPECT_EQ(live.Version(), 4u);
    EXPECT_EQ(live.Live().functions, "4");
    EXPECT_EQ(live.Live().words.front(), 4.f);
}

TEST(BodyOctreeRecipeGeneration, ParameterRangesPreserveBinary32IncludingSignedZero) {
    using namespace Vixen::SVO::Recipe;
    std::vector<float> old{1,2,3,0,4};
    auto next = old;
    EXPECT_TRUE(ChangedRecipeWords(old, next).empty());
    next[3] = -0.0f;
    auto range = ChangedRecipeWords(old, next);
    ASSERT_EQ(range.size(), 1u);
    EXPECT_EQ(range.data(), next.data() + 3);
    next.push_back(1);
    EXPECT_EQ(ChangedRecipeWords(old, next).size(), next.size());
}

// ---------------------------------------------------------------------------
// Lifetime-test harness fixture
// ---------------------------------------------------------------------------
class BodyOctreeLifetimeTest : public ::testing::Test {
protected:
    VkInstance               instance_       = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger_      = VK_NULL_HANDLE;
    VkPhysicalDevice         physicalDevice_ = VK_NULL_HANDLE;
    VkDevice                 logicalDevice_  = VK_NULL_HANDLE;
    VkQueue                  queue_          = VK_NULL_HANDLE;
    VkCommandPool            commandPool_    = VK_NULL_HANDLE;
    uint32_t                 queueFamily_    = 0;
    std::string              selectedDeviceName_;
    bool                     deviceConfirmed_ = false;
    // Set by a fixture that knows the layer takes settings: it then also checks synchronization,
    // reads by shaders included, whatever the environment says.
    bool                     checkSynchronization_ = false;

    // The VulkanDevice shell the node consumes. The node only reads ->device and *->gpu
    // and calls vkGetPhysicalDeviceMemoryProperties(*gpu); it never calls CreateDevice.
    // This mirrors the existing mock pattern (test_per_frame_resources.cpp:40-43).
    std::unique_ptr<VulkanDevice> deviceShell_;

    PFN_vkCreateDebugUtilsMessengerEXT  pfnCreateMessenger_  = nullptr;
    PFN_vkDestroyDebugUtilsMessengerEXT pfnDestroyMessenger_ = nullptr;

    static bool LayerHasSettings(const char* layer) {
        uint32_t count = 0;
        vkEnumerateInstanceExtensionProperties(layer, &count, nullptr);
        std::vector<VkExtensionProperties> offered(count);
        vkEnumerateInstanceExtensionProperties(layer, &count, offered.data());
        return std::any_of(offered.begin(), offered.end(), [](const VkExtensionProperties& extension) {
            return std::strcmp(extension.extensionName, VK_EXT_LAYER_SETTINGS_EXTENSION_NAME) == 0;
        });
    }

    static bool IsRealGpu(const VkPhysicalDeviceProperties& props) {
        return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
               props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    }

    // Device creation validates fallback candidates against the caller’s debug flag.
    static bool IsAcceptableDevice(const VkPhysicalDeviceProperties& props) {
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
        g_sink.Reset();

        // Same call every VIXEN executable makes before any Vulkan instance: auto-selects
        // Dozen on WSL2 when provisioned and no ICD was already chosen (falls back to
        // whatever the loader finds otherwise, typically lavapipe).
        VixenSelectWslGpuIcd();

        // ---- Instance: enable validation layer + debug-utils -------------------
        VkApplicationInfo appInfo{};
        appInfo.sType            = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "test_body_octree_lifetime";
        appInfo.apiVersion       = VK_API_VERSION_1_3;

        // ponytail: validation is a debug aid — only enabled when the SDK layer is installed
        const auto  enabledLayers = EnabledValidationLayers();
        std::vector<const char*> extensions{VK_EXT_DEBUG_UTILS_EXTENSION_NAME};

        // Wire the messenger into instance creation so create/destroy-instance messages
        // are also captured (no-op when the layer is absent — messages simply don't arrive).
        VkDebugUtilsMessengerCreateInfoEXT msgInfo{};
        msgInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        msgInfo.messageSeverity =
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        msgInfo.messageType =
            VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        msgInfo.pfnUserCallback = DebugCallback;

        VkInstanceCreateInfo instInfo{};
        instInfo.sType                   = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instInfo.pNext                   = &msgInfo;  // capture instance-scope messages too
        instInfo.pApplicationInfo        = &appInfo;
        instInfo.enabledLayerCount       = static_cast<uint32_t>(enabledLayers.size());
        instInfo.ppEnabledLayerNames     = enabledLayers.empty() ? nullptr : enabledLayers.data();

        const VkBool32 on = VK_TRUE;
        const VkLayerSettingEXT syncSettings[] = {
            {"VK_LAYER_KHRONOS_validation", "validate_sync", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &on},
            {"VK_LAYER_KHRONOS_validation", "syncval_shader_accesses_heuristic",
             VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &on}};
        VkLayerSettingsCreateInfoEXT layerSettings{VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT};
        layerSettings.settingCount = static_cast<uint32_t>(std::size(syncSettings));
        layerSettings.pSettings = syncSettings;
        if (checkSynchronization_) {
            extensions.push_back(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
            msgInfo.pNext = &layerSettings;
        }
        instInfo.enabledExtensionCount   = static_cast<uint32_t>(extensions.size());
        instInfo.ppEnabledExtensionNames = extensions.data();

        VkResult res = vkCreateInstance(&instInfo, nullptr, &instance_);
        msgInfo.pNext = nullptr;  // the messenger below takes this struct without the layer settings
        ASSERT_EQ(res, VK_SUCCESS)
            << "vkCreateInstance failed (rc=" << res << ") — is a Vulkan device available?";

        // Messenger requires the layer to deliver messages; skip wiring if layer is absent.
        if (!enabledLayers.empty()) {
            pfnCreateMessenger_ = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"));
            pfnDestroyMessenger_ = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT"));
            ASSERT_NE(pfnCreateMessenger_, nullptr) << "vkCreateDebugUtilsMessengerEXT not found";
            ASSERT_NE(pfnDestroyMessenger_, nullptr);
            ASSERT_EQ(pfnCreateMessenger_(instance_, &msgInfo, nullptr, &messenger_), VK_SUCCESS);
        }

        // ---- Physical device: prefer a real GPU, fall back to software/Dozen ---
        ASSERT_NO_FATAL_FAILURE(PickPhysicalDevice());
        ASSERT_TRUE(deviceConfirmed_)
            << "Refusing to run: no usable Vulkan device found (real GPU, software "
               "rasterizer, or Dozen); nearest was '" << selectedDeviceName_ << "'. "
               "Aborting before any vkQueueSubmit.";

        // ---- Logical device + queue + command pool -----------------------------
        ASSERT_NO_FATAL_FAILURE(CreateLogicalDevice());
        ASSERT_NO_FATAL_FAILURE(CreateCommandPool());

        // ---- VulkanDevice shell the node consumes ------------------------------
        deviceShell_ = std::make_unique<VulkanDevice>(&physicalDevice_);
        deviceShell_->device = logicalDevice_;
        // gpu already points at physicalDevice_ via the ctor.

        // No validation messages may have fired during harness bring-up.
        ExpectNoValidationErrors("harness setup");
    }

    void TearDown() override {
        // Idempotent: the test body normally destroys the device explicitly (so the
        // leak-at-vkDestroyDevice check can be ASSERTED in-body). Whatever is left we
        // clean up here so a failed/early-returning test still tears down cleanly.
        ReleaseDeviceShell();          // non-owning view: do NOT let it vkDestroyDevice
        DestroyDeviceAndCommandPool();
        if (messenger_ != VK_NULL_HANDLE && pfnDestroyMessenger_) {
            pfnDestroyMessenger_(instance_, messenger_, nullptr);
            messenger_ = VK_NULL_HANDLE;
        }
        if (instance_ != VK_NULL_HANDLE) {
            vkDestroyInstance(instance_, nullptr);
            instance_ = VK_NULL_HANDLE;
        }
    }

    // The VulkanDevice shell is a NON-OWNING view over our VkDevice: its destructor calls
    // vkDestroyDevice on whatever ->device holds. We own logicalDevice_ in the harness, so
    // null the shell's handle BEFORE dropping it (destructor then no-ops) — otherwise the
    // shell would destroy our device out from under DestroyDeviceAndCommandPool(). Mirrors
    // the existing mock pattern (test_per_frame_resources.cpp: mockDevice->device = NULL).
    void ReleaseDeviceShell() {
        if (deviceShell_) {
            deviceShell_->device = VK_NULL_HANDLE;
            deviceShell_.reset();
        }
    }

    // Destroy the command pool + logical device (idempotent). vkDestroyDevice is where the
    // validation layer reports any leaked device-child objects ("...has not been destroyed").
    void DestroyDeviceAndCommandPool() {
        if (commandPool_ != VK_NULL_HANDLE && logicalDevice_ != VK_NULL_HANDLE) {
            vkDestroyCommandPool(logicalDevice_, commandPool_, nullptr);
            commandPool_ = VK_NULL_HANDLE;
        }
        if (logicalDevice_ != VK_NULL_HANDLE) {
            vkDestroyDevice(logicalDevice_, nullptr);
            logicalDevice_ = VK_NULL_HANDLE;
        }
    }

    void PickPhysicalDevice() {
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
                deviceConfirmed_    = true;
                return;
            }
        }
        for (VkPhysicalDevice dev : devices) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(dev, &props);
            if (IsAcceptableDevice(props)) {
                physicalDevice_     = dev;
                selectedDeviceName_ = props.deviceName;
                deviceConfirmed_    = true;
                return;
            }
        }
        // None matched: record the first device's name for the failure message, leave
        // deviceConfirmed_ == false so SetUp aborts before any GPU work.
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(devices[0], &props);
        selectedDeviceName_ = props.deviceName;
        deviceConfirmed_    = false;
    }

    void CreateLogicalDevice() {
        uint32_t qfCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &qfCount, nullptr);
        ASSERT_GT(qfCount, 0u);
        std::vector<VkQueueFamilyProperties> qfs(qfCount);
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &qfCount, qfs.data());

        bool found = false;
        for (uint32_t i = 0; i < qfCount; ++i) {
            if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                queueFamily_ = i;
                found = true;
                break;
            }
        }
        ASSERT_TRUE(found) << "No graphics queue family on the selected device";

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

        ASSERT_TRUE(VixenCheckAdapter(physicalDevice_));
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

    // ---- Validation assertions ------------------------------------------------
    void ExpectNoValidationErrors(const char* phase) {
        std::lock_guard<std::mutex> lock(g_sink.mu);
        std::string distinct;  // every different message once, in the order in which they came
        for (auto error = g_sink.errors.begin(); error != g_sink.errors.end(); ++error) {
            if (std::find(g_sink.errors.begin(), error, *error) != error) continue;
            distinct += "\n" + std::to_string(std::count(error, g_sink.errors.end(), *error)) + "x " + *error;
        }
        EXPECT_TRUE(g_sink.errors.empty())
            << "[" << phase << "] " << g_sink.errors.size() << " validation ERROR(s):" << distinct;
        for (const std::string& w : g_sink.warnings) {
            EXPECT_FALSE(IsLifetimeMessage(w))
                << "[" << phase << "] lifetime-relevant validation WARNING: " << w;
        }
    }

    // Resource::SetHandle(T&&) is a forwarding-reference sink: with an explicit <T> it
    // only binds an rvalue. Store trivially-copyable handles/scalars by VALUE (the node
    // reads them back with GetHandle<T>()), passing a prvalue. (Idiom mirrors
    // test_passthroughstorage_handles.cpp: SetHandle<uint32_t>(42u).)
    template<typename T>
    static void SetHandleVal(Resource& res, T value) {
        res.SetHandle<T>(std::move(value));
    }

    // Build an N-element instance list (varying contents, fixed size unless n changes).
    static std::vector<Vixen::SVO::BodyInstanceGpu> MakeInstances(uint32_t n, float salt) {
        std::vector<Vixen::SVO::BodyInstanceGpu> v(n);
        for (uint32_t i = 0; i < n; ++i) {
            Vixen::SVO::SetInstanceTranslationComponent(v[i], 0, static_cast<float>(i) + salt);
            Vixen::SVO::SetInstanceTranslationComponent(v[i], 1, salt);
            Vixen::SVO::SetInstanceTranslationComponent(v[i], 2, -static_cast<float>(i));
            Vixen::SVO::SetInstanceUniformScale(v[i], 1.0f + 0.01f * static_cast<float>(i));
            v[i].material.color[0]    = 0.5f;
            v[i].material.color[1]    = 0.25f;
            v[i].material.color[2]    = 0.75f;
            v[i].material.octreeIndex = i % 3u;  // valid octree selector (3 shells built)
        }
        return v;
    }
};

// ---------------------------------------------------------------------------
// THE TEST: drive the real node lifecycle on a real device under validation.
// ---------------------------------------------------------------------------
TEST_F(BodyOctreeLifetimeTest, RealNodeRingLifecycleHasNoValidationErrors) {
    std::cout << "[ device ] selected physical device: '" << selectedDeviceName_ << "'\n";

    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_octree_lifetime");
    ASSERT_NE(nodeBase, nullptr);
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr) << "CreateInstance did not return a BodyOctreeSceneNode";

    // ---- Inject inputs as Resources -----------------------------------------
    // These Resources must outlive every Compile()/Execute() call below; they live on
    // this stack frame and are wired into the node's input bundle at array index 0.
    using C = BodyOctreeSceneNodeConfig;

    Resource deviceRes;
    SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());

    Resource poolRes;
    SetHandleVal<VkCommandPool>(poolRes, commandPool_);

    Resource frameRes;
    uint32_t frameIndex = 0;
    SetHandleVal<uint32_t>(frameRes, frameIndex);

    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,   0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,       0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    const uint32_t kRingSize = FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;
    ASSERT_GE(kRingSize, 1u);

    // =========================================================================
    // STEP 1 — Compile: build <=3 shell octrees + the instance ring.
    // =========================================================================
    const uint32_t kSmallCount = 4;
    node->SetInstances(MakeInstances(kSmallCount, 0.0f));
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    ExpectNoValidationErrors("compile");

    // Capture the instance buffer the ring published at compile time (slot index 4).
    VkBuffer compileInstanceBuf =
        node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)
            ? node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>()
            : VK_NULL_HANDLE;
    EXPECT_NE(compileInstanceBuf, VK_NULL_HANDLE) << "Compile did not publish an instance buffer";

    // The octree buffers must be valid after compile.
    EXPECT_NE(node->GetOutput(C::OCTREE_NODES_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>(),
              VK_NULL_HANDLE);
    EXPECT_NE(node->GetOutput(C::OCTREE_CONFIG_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>(),
              VK_NULL_HANDLE);

    // =========================================================================
    // STEP 2 — Execute >= 2*kRingSize frames, advancing CURRENT_FRAME_INDEX
    //          0,1,..,kRingSize-1,0,1,... and calling SetInstances (same size,
    //          varying data) each frame. Assert: the ring slot written each frame
    //          IS the emitted INSTANCE_BUFFER, and no validation errors.
    // (Exercises Critical 1: per-frame ring, NO per-frame destroy/recompile.)
    // =========================================================================
    const uint32_t kFrames = 2u * kRingSize + 1u;  // at least two full ring cycles
    std::vector<VkBuffer> slotBuffers(kRingSize, VK_NULL_HANDLE);

    for (uint32_t f = 0; f < kFrames; ++f) {
        const uint32_t ringSlot = f % kRingSize;

        // New (same-size) data for this frame.
        node->SetInstances(MakeInstances(kSmallCount, static_cast<float>(f + 1)));

        // Advance the frame index input the node reads in ExecuteImpl.
        frameIndex = f;  // raw, unclamped — the node does (% kRingSize) itself
        SetHandleVal<uint32_t>(frameRes, frameIndex);

        ASSERT_NO_THROW(node->Execute()) << "Execute threw on frame " << f;

        // The buffer the node emitted this frame must be THIS ring slot's buffer.
        Resource* outRes = node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0);
        ASSERT_NE(outRes, nullptr);
        VkBuffer emitted = outRes->GetHandle<VkBuffer>();
        EXPECT_NE(emitted, VK_NULL_HANDLE) << "frame " << f << " emitted a null instance buffer";

        if (slotBuffers[ringSlot] == VK_NULL_HANDLE) {
            slotBuffers[ringSlot] = emitted;  // first time we see this slot
        } else {
            // The ring is persistent: the same slot must re-emit the SAME buffer handle
            // every cycle (no per-frame destroy/recreate).
            EXPECT_EQ(emitted, slotBuffers[ringSlot])
                << "ring slot " << ringSlot << " changed buffer handle on frame " << f
                << " — a per-frame destroy/recreate regressed";
        }
    }
    ExpectNoValidationErrors("execute (ring cycling)");

    // All ring slots should be distinct buffers (a true ring, not one shared buffer).
    if (kRingSize >= 2) {
        EXPECT_NE(slotBuffers[0], slotBuffers[1])
            << "ring slots 0 and 1 share a buffer — not a real per-frame ring";
    }

    // =========================================================================
    // STEP 3 — Grow path: SetInstances with a LARGER count, then Compile again.
    //          Execute grows each slot after its fence. Assert:
    //          no validation error (no destroy-while-bound) and capacity grew.
    // (Exercises Critical 2.)
    // =========================================================================
    const uint32_t kLargeCount = kSmallCount * 8;  // forces ring capacity overflow
    node->SetInstances(MakeInstances(kLargeCount, 100.0f));
    ASSERT_NO_THROW(node->Compile()) << "re-Compile (grow path) threw";
    ExpectNoValidationErrors("compile (grow path)");

    // After growth, the published buffer is valid and the slot handles are refreshed.
    VkBuffer grownBuf =
        node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
    EXPECT_NE(grownBuf, VK_NULL_HANDLE);

    // =========================================================================
    // STEP 4 — Execute more frames at the NEW (larger) size.
    // =========================================================================
    std::vector<VkBuffer> grownSlots(kRingSize, VK_NULL_HANDLE);
    for (uint32_t f = 0; f < kRingSize + 1u; ++f) {
        const uint32_t ringSlot = f % kRingSize;
        node->SetInstances(MakeInstances(kLargeCount, static_cast<float>(200 + f)));
        frameIndex = f;
        SetHandleVal<uint32_t>(frameRes, frameIndex);
        ASSERT_NO_THROW(node->Execute()) << "Execute (post-grow) threw on frame " << f;

        VkBuffer emitted =
            node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        EXPECT_NE(emitted, VK_NULL_HANDLE);
        if (grownSlots[ringSlot] == VK_NULL_HANDLE) {
            grownSlots[ringSlot] = emitted;
        } else {
            EXPECT_EQ(emitted, grownSlots[ringSlot])
                << "post-grow ring slot " << ringSlot << " changed handle on frame " << f;
        }
    }
    ExpectNoValidationErrors("execute (post-grow)");

    // =========================================================================
    // STEP 5 — A full RECOMPILE cycle, mirroring the engine exactly
    //          (RenderGraph.cpp RecompileDirtyNodes / RecoverFromDeviceLoss):
    //              Cleanup(Recompile) -> Setup() -> Compile() ->
    //              ClearNeedsRecompile() -> ResetCleanupFlag().
    //          Cleanup(Recompile) must NOT destroy the buffers (the node keeps
    //          persistent GPU objects across recompile); the re-Compile must REUSE
    //          them (no destroy-while-bound). Then an Execute still works on the SAME
    //          ring-slot handles recorded before the recompile.
    // =========================================================================
    node->Cleanup(CleanupReason::Recompile);
    ExpectNoValidationErrors("cleanup (recompile)");

    // Engine rebuild bookkeeping (RenderGraph.cpp:655-660). ResetCleanupFlag() is the
    // operative call that re-arms a later Cleanup(FinalTeardown) — without it the base
    // class's cleanedUp guard would suppress the teardown and leak the buffers (this is
    // the engine's contract, not a node bug; verified against RenderGraph.cpp:659).
    node->Setup();
    node->ResetInputsUsedInCompile();
    ASSERT_NO_THROW(node->Compile()) << "re-Compile across recompile threw";
    node->ClearNeedsRecompile();
    node->ResetCleanupFlag();
    ExpectNoValidationErrors("recompile rebuild (Setup+Compile)");

    // Prove the buffers survived the recompile: Execute and confirm the emitted handle
    // matches the ring slot recorded BEFORE the recompile cycle (buffers were REUSED,
    // not recreated).
    {
        const uint32_t f = 0;
        node->SetInstances(MakeInstances(kLargeCount, 999.0f));
        frameIndex = f;
        SetHandleVal<uint32_t>(frameRes, frameIndex);
        ASSERT_NO_THROW(node->Execute()) << "Execute after recompile cycle threw";
        VkBuffer emitted =
            node->GetOutput(C::INSTANCE_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();
        EXPECT_NE(emitted, VK_NULL_HANDLE)
            << "instance buffer was destroyed by the recompile cycle — regression";
        EXPECT_EQ(emitted, grownSlots[f % kRingSize])
            << "ring slot handle changed across recompile — buffers were recreated, "
               "not kept (Critical: octree+ring persist across recompile)";
    }
    ExpectNoValidationErrors("execute (after recompile cycle)");

    // =========================================================================
    // STEP 6 — Cleanup(FinalTeardown): destroy all node buffers. Then destroy the
    //          device (in TearDown). Validation must report NO leaked objects and
    //          NO double-free. We wait-idle first (no in-flight work to alias).
    // =========================================================================
    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    ExpectNoValidationErrors("cleanup (final teardown)");

    // Destroy the node object itself (its dtor calls Cleanup() again — must be a safe
    // no-op now, NOT a double-free).
    nodeBase.reset();
    ExpectNoValidationErrors("node destruction");

    // Destroy the device HERE (not in TearDown) so the leak check is asserted in-body:
    // if the node leaked any VkBuffer/VkDeviceMemory, the validation layer fires
    // "...has not been destroyed" at vkDestroyDevice and the assertion below catches it.
    ReleaseDeviceShell();              // drop the non-owning shell (no vkDestroyDevice)
    DestroyDeviceAndCommandPool();     // vkDestroyDevice — leak/double-free report point
    ExpectNoValidationErrors("device destroy (leaked-object check)");
}

// ---------------------------------------------------------------------------
TEST_F(BodyOctreeLifetimeTest, EveryRecipePublicationFailurePreservesTheLastCompleteGeneration) {
    using namespace Vixen::SVO::Recipe;
    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType type("BodyOctreeScene");
    auto base = type.CreateInstance("atomic_recipe");
    auto& scene = dynamic_cast<BodyOctreeSceneNode&>(*base);
    Resource device, pool, frame;
    SetHandleVal<VulkanDevice*>(device, deviceShell_.get());
    SetHandleVal<VkCommandPool>(pool, commandPool_);
    SetHandleVal<uint32_t>(frame, 0);
    scene.SetInput(C::VULKAN_DEVICE_IN_Slot::index, 0, &device);
    scene.SetInput(C::COMMAND_POOL_Slot::index, 0, &pool);
    scene.SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frame);
    auto instances = MakeInstances(1, 0);
    instances.front().material.providerKind = 1;
    instances.front().material.recipeId = 7;
    scene.SetInstances(instances);
    scene.Setup();
    scene.Compile();

    RecipePublication programs;
    uint64_t request = 0;
    uint32_t shader = 0;
    const auto makeProduct = [](uint32_t value, size_t words, uint32_t inputs) {
        BodyOctreeSceneNode::Product product;
        auto& code = product.code;
        code.functions = std::to_string(value);
        code.words.assign(words, float(value));
        auto field = std::make_shared<CompiledRecipeField>();
        const glm::vec3 center(float(value), 0.f, 0.f);
        field->calls.assign(words, {0u, 1u, center - 0.5f, center + 0.5f, 1.f});
        code.fields[7] = field;
        auto& tables = product.tables;
        const std::vector<float> defaults(inputs, 100.f + value);
        EXPECT_FALSE(tables.values.SetRecipe(7, inputs, defaults));
        tables.bounds[7].field = field;
        tables.atlas.first.emplace(7,0);
        for (const auto& call : field->calls) {
            auto block=std::make_shared<DistanceBricks::Block>();
            block->low=call.low;
            block->high=call.high;
            tables.atlas.blocks.push_back(block);
            tables.atlas.selectors.push_back(0);
        }
        tables.glyphs.resize(1);
        tables.glyphs.front().SegmentCount = value;
        tables.bake.push_back(value);
        tables.emitters.surfaceCells.push_back(value);
        tables.bounds[7].radius = float(value);
        tables.bands.rows.assign(words * kLodBandsPerRecipe, {1.f, value});
        return product;
    };
    const auto publish = [&](uint32_t value, size_t words, std::string_view fault = {}, uint32_t inputs = 8u) {
        auto product = makeProduct(value, words, inputs);
        programs.Stage(++request, std::move(product.code));
        auto& tables = product.tables;
        const auto failAt = [&](std::string_view step) {
            if (fault == "superseded" && step == "retirement") programs.Stage(request + 1, {});
            if (fault == step) throw std::runtime_error("injected recipe failure");
        };
        const auto activate = [&] {
            failAt("shader");
            shader = value;
        };
        scene.PublishRecipes(programs, request, std::move(tables), activate, failAt);
    };

    publish(1, 2);
    publish(2, 2);
    // Exercise the frame's actual binning inputs and drain normal retirements
    // before checking that rejected generations retire nothing.
    const auto checkFrames = [&](uint32_t value) {
        for (uint32_t slot = 0; slot < FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT; ++slot) {
            SetHandleVal<uint32_t>(frame, slot);
            RecipeSceneProbe::CheckFrame(scene, slot, value);
        }
    };
    checkFrames(2);
    const auto stable = RecipeSceneProbe::Handles(scene);
    // The old frame fits. The new input list fits by itself, but the aligned
    // prefix plus the directory needs the next allocation size.
    const auto capacity = static_cast<uint32_t>(RecipeSceneProbe::CapacityWords(scene, 0));
    auto& limit = deviceShell_->gpuProperties.limits.maxStorageBufferRange;
    const auto originalLimit = limit;
    limit = 2u * capacity * sizeof(float) - 1u;
    EXPECT_THROW(publish(3, 2, {}, capacity / 2u), std::length_error);
    programs.Discard();
    EXPECT_EQ(shader, 2u);
    EXPECT_EQ(programs.Version(), 2u);
    EXPECT_EQ(programs.Live().functions, "2");
    EXPECT_EQ(RecipeSceneProbe::Handles(scene), stable);
    RecipeSceneProbe::Check(scene, logicalDevice_, 2, 2);
    checkFrames(2);
    limit = originalLimit;
    // Cover both the in-place range update and an allocation for a larger directory.
    for (const auto words : {2u, 4u}) {
        for (const auto fault : {"values", "parameters", "glyphs", "bake",
                                 "bands", "world bounds", "camera rings", "retirement", "shader"}) {
            SCOPED_TRACE(fault);
            SCOPED_TRACE(words);
            EXPECT_THROW(publish(3, words, fault), std::runtime_error);
            programs.Discard();
            EXPECT_EQ(programs.Version(), 2u);
            EXPECT_EQ(programs.Live().functions, "2");
            EXPECT_EQ(programs.Live().words, std::vector<float>(2, 2.f));
            EXPECT_EQ(shader, 2u);
            EXPECT_EQ(RecipeSceneProbe::Handles(scene), stable);
            RecipeSceneProbe::Check(scene, logicalDevice_, 2, 2);
            checkFrames(2);
        }
    }
    EXPECT_THROW(publish(3, 4, "superseded"), std::logic_error);
    EXPECT_EQ(RecipeSceneProbe::Handles(scene), stable);
    RecipeSceneProbe::Check(scene, logicalDevice_, 2, 2);
    EXPECT_EQ(shader, 2u);
    EXPECT_EQ(programs.Version(), 2u);
    ++request;
    publish(3, 4);
    EXPECT_EQ(programs.Version(), request);
    EXPECT_EQ(shader, 3u);
    RecipeSceneProbe::Check(scene, logicalDevice_, 3, 4);
    checkFrames(3);

    // Hold a worker at an event while every live ring slot is drawn.
    // Supersede both that job and the queued edit before releasing it.
    std::latch entered{1}, release{1};
    std::exception_ptr error;
    const auto obsolete = ++scene.changeJob;
    scene.changes.submit(obsolete, [&] {
        entered.count_down();
        release.wait();
        return makeProduct(4, 4, 8);
    });
    entered.wait();
    EXPECT_FALSE(scene.changes.take(obsolete, false, error));
    checkFrames(3);
    scene.changes.submit(++scene.changeJob, [&] {
        ADD_FAILURE() << "superseded queued edit ran";
        return makeProduct(5, 4, 8);
    });
    const auto submit = [&](uint32_t value) {
        ++request;
        scene.changes.submit(++scene.changeJob, [&, value, upload = scene.PrepareUpload(request)] {
            auto next = makeProduct(value, 4, 8);
            if (!upload(next)) next.error = "upload failed";
            return next;
        });
    };
    submit(6);
    release.count_down();
    const auto collect = [&] {
        scene.staged = scene.changes.take(scene.changeJob, true, error);
        ASSERT_FALSE(error);
        ASSERT_TRUE(scene.staged);
        ASSERT_TRUE(scene.staged->error.empty());
        programs.Stage(request, std::move(scene.staged->code));
    };
    ASSERT_NO_FATAL_FAILURE(collect());
    EXPECT_FALSE(scene.changes.take(obsolete, false, error));
    EXPECT_EQ(programs.Staged().functions, "6");
    checkFrames(3);
    scene.SetInstances(instances);
    ASSERT_TRUE(scene.RefreshStagedView(request));
    EXPECT_FALSE(scene.staged);
    checkFrames(3);
    scene.staged = scene.changes.take(scene.changeJob, true, error);
    ASSERT_FALSE(error);
    ASSERT_TRUE(scene.staged);
    ASSERT_TRUE(scene.staged->error.empty());
    EXPECT_EQ(scene.staged->tables.boundEpoch, scene.GetInstanceEpoch());
    ASSERT_TRUE(scene.staged->tables.layout);
    EXPECT_EQ(scene.staged->tables.layout->key.instances, scene.GetInstanceEpoch());
    EXPECT_FALSE(scene.RefreshStagedView(request));
    scene.PublishRecipes(programs, request, std::move(scene.staged->tables), [&] { shader = 6; });
    scene.staged.reset();
    EXPECT_EQ(programs.Version(), request);
    EXPECT_EQ(shader, 6u);
    RecipeSceneProbe::Check(scene, logicalDevice_, 6, 4);
    checkFrames(6);

    // Reject after the upload has completed but before changing any reader.
    const auto lastGood = request;
    submit(7);
    ASSERT_NO_FATAL_FAILURE(collect());
    const auto broken = [&] { throw std::runtime_error("injected reader failure"); };
    EXPECT_THROW(scene.PublishRecipes(programs, request, std::move(scene.staged->tables), broken),
                 std::runtime_error);
    programs.Discard();
    scene.staged.reset();
    EXPECT_EQ(programs.Version(), lastGood);
    EXPECT_EQ(shader, 6u);
    RecipeSceneProbe::Check(scene, logicalDevice_, 6, 4);
    checkFrames(6);
    vkDeviceWaitIdle(logicalDevice_);
    scene.Cleanup(CleanupReason::FinalTeardown);
    base.reset();
    ReleaseDeviceShell();
    DestroyDeviceAndCommandPool();
    ExpectNoValidationErrors("recipe publication including discarded buffers");
}

// The editor can submit bodies after the graph's recompile point and draw in the same frame.
// Every submitted body must be in that frame: a body that is left out is missing on screen.
// ---------------------------------------------------------------------------
TEST_F(BodyOctreeLifetimeTest, BodiesAddedAfterTheRecompilePointAreDrawnInTheSameFrame) {
    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_octree_same_frame_growth");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes;  SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;    SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;   SetHandleVal<uint32_t>(frameRes, 0u);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    constexpr uint32_t kBefore = 4u;
    node->SetInstances(MakeInstances(kBefore, 0.0f));
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    node->ClearNeedsRecompile();
    for (uint32_t frame = 0u; frame < FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT; ++frame) {
        SetHandleVal<uint32_t>(frameRes, frame);
        ASSERT_NO_THROW(node->Execute());
    }
    ASSERT_EQ(node->GetOutput(C::INSTANCE_COUNT_Slot::index, 0)->GetHandle<int32_t>(),
              static_cast<int32_t>(kBefore));

    // More bodies than any slot holds, the old ones unchanged; then every ring slot draws once without a Compile.
    constexpr uint32_t kAfter = 3u * kBefore;
    node->SetInstances(MakeInstances(kAfter, 0.0f));
    const auto bytesOf = [&](uint32_t slot) {
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(logicalDevice_, node->GetOutput(slot, 0)->GetHandle<VkBuffer>(), &requirements);
        return requirements.size;
    };
    for (uint32_t frame = 0u; frame < FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT; ++frame) {
        SetHandleVal<uint32_t>(frameRes, frame);
        ASSERT_NO_THROW(node->Execute());
        EXPECT_EQ(node->GetOutput(C::INSTANCE_COUNT_Slot::index, 0)->GetHandle<int32_t>(),
                  static_cast<int32_t>(kAfter)) << "frame " << frame << " left a submitted body out";
        EXPECT_GE(bytesOf(C::INSTANCE_BUFFER_Slot::index), kAfter * sizeof(Vixen::SVO::BodyInstanceMaterialGpu));
        EXPECT_GE(bytesOf(C::INSTANCE_TRANSFORM_BUFFER_Slot::index),
                  kAfter * sizeof(Vixen::SVO::BodyInstanceTransformGpu));
        const auto* rows = node->GetInstanceTransformRows(frame);
        ASSERT_NE(rows, nullptr);
        for (uint32_t row = 0; row < kAfter; ++row) {
            EXPECT_EQ(std::memcmp(&rows[row], &node->GetInstances()[row].transform, sizeof(rows[row])), 0)
                << "ring slot " << frame << " has a wrong transform for body " << row;
        }
    }
    EXPECT_FALSE(node->NeedsRecompile()) << "a new body must not rebuild the graph";
    ExpectNoValidationErrors("same-frame growth");

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
    ReleaseDeviceShell();
    DestroyDeviceAndCommandPool();
    ExpectNoValidationErrors("same-frame growth device destroy");
}

// ---------------------------------------------------------------------------
// Recipe input values (R770): each body reads its own values, in every ring slot, after every kind of change.
// ---------------------------------------------------------------------------
TEST_F(BodyOctreeLifetimeTest, EveryBodyKeepsItsRecipeValuesInEveryRingSlot) {
    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_octree_recipe_values");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);
    Resource deviceRes;  SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;    SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;   SetHandleVal<uint32_t>(frameRes, 0u);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    // Recipe 40 reads eight values, more than the six that the body record had room for; recipe 41 reads two.
    const std::vector<float> defaults{70, 71, 72, 73, 74, 75, 76, 77};
    ASSERT_FALSE(RecipeSceneProbe::Register(*node, 40u, 8u, defaults));
    ASSERT_FALSE(RecipeSceneProbe::Register(*node, 41u, 2u, std::vector<float>{50, 51}));
    EXPECT_TRUE(RecipeSceneProbe::Register(*node, 42u, 9u, defaults)) << "too few defaults must be refused";

    std::vector<float> host;
    std::vector<Vixen::SVO::BodyInstanceGpu> bodies = MakeInstances(12u, 0.0f);
    const auto give = [&](size_t body, uint32_t recipe, uint32_t count) {
        bodies[body].material.providerKind = 1u;
        bodies[body].material.recipeId = recipe;
        bodies[body].values = {static_cast<uint32_t>(host.size()), count};
        for (uint32_t i = 0; i < count; ++i) host.push_back(1000.0f * static_cast<float>(body + 1u) + static_cast<float>(i));
    };
    for (size_t body = 0; body < bodies.size(); ++body) give(body, body % 3u == 2u ? 41u : 40u, body % 3u == 2u ? 2u : 8u);
    give(4u, 40u, 3u);  // five values short

    // What the shader does: find the body's start index in its record and read from there.
    const auto check = [&](const char* when, uint32_t faulty, size_t expectedBytes = SIZE_MAX) {
        for (uint32_t slot = 0; slot < FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT; ++slot) {
            SetHandleVal<uint32_t>(frameRes, slot);
            ASSERT_NO_THROW(node->Execute()) << when;
            CameraData camera{};
            camera.cameraPos = {0,0,-10};
            camera.cameraDir = {0,0,1};
            camera.cameraRight = {1,0,0};
            camera.cameraUp = {0,1,0};
            camera.fov = 45;
            camera.aspect = 1;
            auto view = MakeTileBinView(camera, 64, 64, static_cast<int32_t>(node->GetInstances().size()));
            const auto capacity = RecipeSceneProbe::CapacityWords(*node, slot);
            ASSERT_NE(node->DistanceFrame(slot, view), VK_NULL_HANDLE);
            const bool replaced = RecipeSceneProbe::CapacityWords(*node, slot) > capacity;
            const float* values = RecipeSceneProbe::DistanceSlot(*node, slot);
            ASSERT_NE(values, nullptr) << when;
            const auto& rows = node->GetInstances();
            const auto* materials = RecipeSceneProbe::MaterialSlot(*node, slot);
            ASSERT_NE(materials, nullptr);
            const auto written = RecipeSceneProbe::InputBytes(*node, slot);
            std::printf("RECIPE_UPLOAD phase=%s bodies=%zu slot=%u bytes=%zu full=%zu\n",
                        when, rows.size(), slot, written, node->GetRecipeValues().size_bytes());
            if (replaced) {
                EXPECT_EQ(written, node->GetRecipeValues().size_bytes()) << when << " slot " << slot;
            } else if (expectedBytes != SIZE_MAX) {
                EXPECT_EQ(written, expectedBytes) << when << " slot " << slot;
            }
            for (size_t row = 0; row < rows.size(); ++row) {
                const uint32_t needed = rows[row].material.recipeId == 40u ? 8u : 2u;
                ASSERT_EQ(materials[row].recipeId, rows[row].material.recipeId);
                const uint32_t start = materials[row].parameterStart;
                ASSERT_EQ(start, RecipeSceneProbe::Materials(*node)[row].parameterStart);
                ASSERT_LE(start + needed, node->GetRecipeValues().size()) << when;
                for (uint32_t i = 0; i < needed; ++i) {
                    const float want = i < rows[row].values.count ? host[rows[row].values.first + i]
                                                                  : (needed == 8u ? 70.0f : 50.0f) + static_cast<float>(i);
                    EXPECT_EQ(values[start + i], want) << when << ": slot " << slot << " row " << row << " value " << i;
                }
            }
        }
        EXPECT_EQ(node->FaultyBodies(), faulty) << when;   // counted when the values are placed for a frame
    };

    EXPECT_EQ(node->SetInstances(bodies, host), 1u);
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    node->ClearNeedsRecompile();
    check("submitted", 1u, node->GetRecipeValues().size_bytes());

    host[bodies[7].values.first + 7u] = -1.0f;
    ASSERT_TRUE(node->UpdateValues(bodies[7].values.first + 7u, std::span(host).subspan(bodies[7].values.first + 7u, 1u)));
    host[bodies[4].values.first + 2u] = -2.0f;
    ASSERT_TRUE(node->UpdateValues(bodies[4].values.first + 2u, std::span(host).subspan(bodies[4].values.first + 2u, 1u)));
    EXPECT_FALSE(node->UpdateValues(static_cast<uint32_t>(host.size()), std::vector<float>{1.0f}));
    // Two host words change. One also feeds a block completed from defaults.
    check("values changed", 1u, 3 * sizeof(float));

    node->SortInstancesFrontToBack(glm::vec3(1000.0f, 0.0f, 0.0f));
    check("sorted from one side", 1u);
    node->SortInstancesFrontToBack(glm::vec3(-1000.0f, 0.0f, 0.0f));
    check("sorted from the other side", 1u);

    // One row takes the values of another; the short body becomes complete.
    std::vector<Vixen::SVO::BodyInstanceRowDelta> edits;
    for (uint32_t row = 0; row < node->GetInstances().size(); ++row) {
        const auto& body = node->GetInstances()[row];
        if (body.values.count != 3u) continue;
        edits.push_back({row, body});
        edits.back().instance.values = bodies[0].values;
    }
    ASSERT_EQ(edits.size(), 1u);
    ASSERT_TRUE(node->UpdateInstanceRows(edits));
    check("row edited", 0u);
    edits[0].instance.values.count = 5u;
    ASSERT_TRUE(node->UpdateInstanceRows(edits));
    check("row edited to too few values", 1u);

    // A recipe registered while bodies are shown moves every value; nothing is submitted again by the host.
    ASSERT_FALSE(RecipeSceneProbe::Register(*node, 3u, 4u, std::vector<float>{1, 2, 3, 4}));
    check("recipe registered", 1u);

    // The distance directory may leave room for these rows. With no reallocation
    // only the new inputs and the relocated eight-word fallback need copying.
    for (uint32_t extra = 0; extra < 200u; ++extra) {
        bodies.push_back(bodies[0]);
        give(bodies.size() - 1u, 40u, 8u);
    }
    EXPECT_EQ(node->SetInstances(bodies, host), 1u);
    check("grown", 1u, (200u * 8u + 8u) * sizeof(float));
    check("unchanged", 1u, 0);
    const auto last = bodies.back().values.first + 7u;
    host[last] = -3.f;
    ASSERT_TRUE(node->UpdateValues(last, std::span(host).subspan(last, 1u)));
    check("one of many", 1u, sizeof(float));

    // Put the last body's range beyond every slot's old capacity. This forces
    // actual buffer replacement even if the spatial directory has spare room.
    size_t capacity = 0;
    for (uint32_t slot = 0; slot < FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT; ++slot)
        capacity = std::max(capacity, RecipeSceneProbe::CapacityWords(*node, slot));
    host.resize(capacity);
    give(bodies.size() - 1u, 40u, 8u);
    EXPECT_EQ(node->SetInstances(bodies, host), 1u);
    check("reallocated", 1u, node->GetRecipeValues().size_bytes());
    for (uint32_t slot = 0; slot < FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT; ++slot)
        EXPECT_GT(RecipeSceneProbe::CapacityWords(*node, slot), capacity);
    EXPECT_FALSE(node->NeedsRecompile()) << "recipe values must not rebuild the graph";

    // A shown recipe registered again with too few defaults: its bodies are not drawn until it is repaired.
    const auto drawn = [&] {
        return std::ranges::count_if(RecipeSceneProbe::Materials(*node), [](const auto& material) {
            return material.recipeId == 40u;
        });
    };
    const auto before = drawn();
    EXPECT_GT(before, 200);
#if !VIXEN_LOG_OUTPUT
    testing::internal::CaptureStderr();
#endif
    EXPECT_TRUE(RecipeSceneProbe::Register(*node, 40u, 9u, defaults));
    EXPECT_NO_THROW(node->Execute());
#if !VIXEN_LOG_OUTPUT  // a Release build has no logger; the missing bodies must be reported all the same
    const std::string reported = testing::internal::GetCapturedStderr();
    EXPECT_NE(reported.find("bodies of recipe 40"), std::string::npos) << reported;
    EXPECT_NE(reported.find("needs 9 input values and declares defaults for 8"), std::string::npos) << reported;
#endif
    EXPECT_EQ(drawn(), 0);
    EXPECT_EQ(node->FaultyBodies(), static_cast<uint32_t>(before));
    ASSERT_FALSE(RecipeSceneProbe::Register(*node, 40u, 8u, defaults));
    check("repaired", 1u);
    EXPECT_EQ(drawn(), before);

    ExpectNoValidationErrors("recipe values");

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
    ReleaseDeviceShell();
    DestroyDeviceAndCommandPool();
    ExpectNoValidationErrors("recipe values device destroy");
}

// A host hands over its bodies before the graph is built, and the recipes' defaults come with the first build.
// A body is reported as missing when a frame does without it, not while its recipe is still on its way.
TEST_F(BodyOctreeLifetimeTest, OnlyAFrameThatLacksABodyReportsIt) {
    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_octree_early_bodies");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);
    Resource deviceRes;  SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;    SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;   SetHandleVal<uint32_t>(frameRes, 0u);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    // The logger writes to stdout; a build without one reports on stderr.
    const auto said = [](const std::function<void()>& work) {
        testing::internal::CaptureStdout();
        testing::internal::CaptureStderr();
        work();
        return testing::internal::GetCapturedStdout() + testing::internal::GetCapturedStderr();
    };
    const auto bodiesOf = [&](uint32_t recipe) {
        std::vector<Vixen::SVO::BodyInstanceGpu> bodies = MakeInstances(3u, 0.0f);
        for (auto& body : bodies) {
            body.material.providerKind = Vixen::SVO::PROVIDER_PROCEDURAL;
            body.material.recipeId = recipe;
        }
        return bodies;
    };

    const std::string early = said([&] {
        EXPECT_EQ(node->SetInstances(bodiesOf(43u)), 3u) << "the caller is told at once";
        EXPECT_FALSE(RecipeSceneProbe::Register(*node, 43u, 1u, std::vector<float>{7.0f}));
        node->Setup();
        EXPECT_NO_THROW(node->Compile());
        node->ClearNeedsRecompile();
        EXPECT_NO_THROW(node->Execute());
    });
    EXPECT_EQ(early.find("bodies of recipe 43"), std::string::npos) << early;
    EXPECT_EQ(node->FaultyBodies(), 0u);

    const std::string missing = said([&] {
        EXPECT_EQ(node->SetInstances(bodiesOf(44u)), 3u);
        EXPECT_NO_THROW(node->Execute());
    });
    EXPECT_NE(missing.find("3 bodies of recipe 44"), std::string::npos) << missing;
    const std::string again = said([&] { EXPECT_NO_THROW(node->Execute()); });
    EXPECT_EQ(again.find("bodies of recipe 44"), std::string::npos) << "reported once, not every frame: " << again;

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
    ReleaseDeviceShell();
    DestroyDeviceAndCommandPool();
    ExpectNoValidationErrors("early bodies device destroy");
}

// ---------------------------------------------------------------------------
// Recipe-Parameterization M3 Task 9 — THE MOST IMPORTANT CLAIM IN THIS PLAN:
// pure input value updates (same registered bytecode, same instance count) must
// NEVER trigger BodyOctreeSceneNode::SetInstances's recompile-avoidance logic to fire
// MarkNeedsRecompile(). This is the exact fragile/load-bearing logic SetInstances's own
// comment calls out ("Do NOT call MarkNeedsRecompile for a steady same-size update — the
// per-tick recompile cascade was the race root cause"). Directly instruments the real
// production path — NodeInstance::NeedsRecompile() — the same observable flag the engine's
// own RenderGraph::RecompileDirtyNodes() checks every tick, not a log-grep proxy for it.
// ---------------------------------------------------------------------------
TEST_F(BodyOctreeLifetimeTest, ReadParamValueSweepNeverMarksNodeNeedsRecompile) {
    std::cout << "[ device ] no-recompile-proof device: '" << selectedDeviceName_ << "'\n";
    using C = BodyOctreeSceneNodeConfig;

    // A genuine ReadParam-using program: sphere(center, baseRadius) - params[0] (MathSub is
    // non-commutative a-b; stack [sphereSD, readParam] => a=sphereSD, b=params[0]) — the SAME
    // construction BuildRenderGraph.cpp's VIXEN_PROCEDURAL_UBER_DEMO live gate uses (M3 Task 8),
    // registered here directly against RecipeRegistry (no VulkanGraphApplication needed — the
    // recompile-avoidance property under test lives entirely in BodyOctreeSceneNode::
    // SetInstances, independent of what the shader-splice/registry layer above it does).
    using Vixen::SVO::Recipe::SdfOpCode;
    using Vixen::SVO::Recipe::SdfInstruction;
    Vixen::SVO::RecipeRegistry registry;
    constexpr uint32_t kReadParamRecipeId = 7u;
    {
        SdfInstruction sph{}; sph.opCode = (uint8_t)SdfOpCode::Sphere;
        sph.data[0] = 0.0f; sph.data[1] = 0.0f; sph.data[2] = 0.0f; sph.data[3] = 6.0f;
        SdfInstruction rp{}; rp.opCode = (uint8_t)SdfOpCode::ReadParam; rp.paramMask = 1; rp.data[0] = 0.0f;
        SdfInstruction sub{}; sub.opCode = (uint8_t)SdfOpCode::MathSub;

        Vixen::SVO::RecipeRegistry::RecipeEntry entry{};
        entry.bytecode    = { sph, rp, sub };
        entry.boundCenter = glm::vec3(0.0f);
        entry.boundRadius = 12.0f;
        auto regResult = registry.Register(kReadParamRecipeId, entry);
        ASSERT_EQ(regResult, Vixen::SVO::RecipeRegistry::RegisterResult::Ok)
            << "ReadParam program failed to register, code " << static_cast<int>(regResult);
    }

    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_octree_no_recompile_proof");
    ASSERT_NE(nodeBase, nullptr);
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes;  SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;    SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;   uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    // One PROVIDER_PROCEDURAL instance carrying the ReadParam recipe id — mirrors
    // VIXEN_PROCEDURAL_UBER_DEMO's own instance shape (BuildRenderGraph.cpp M3 Task 8).
    std::vector<float> host;
    auto makeReadParamInstance = [&](float paramValue) {
        Vixen::SVO::BodyInstanceGpu inst{};
        Vixen::SVO::SetInstanceUniformScale(inst, 1.0f);
        inst.material.providerKind    = 1u;   // PROVIDER_PROCEDURAL
        inst.material.recipeId        = kReadParamRecipeId;
        inst.values = Vixen::SVO::AddRecipeValues(host, {paramValue});
        return inst;
    };
    ASSERT_FALSE(RecipeSceneProbe::Register(*node, kReadParamRecipeId, 1u, std::vector<float>{0.0f}));

    const uint32_t kInstanceCount = 3u;
    std::vector<Vixen::SVO::BodyInstanceGpu> initial(kInstanceCount, makeReadParamInstance(0.0f));
    // The very FIRST SetInstances (instanceRingCapacity_ starts at 0, before any Compile ever
    // allocated a ring) correctly/expectedly flags NeedsRecompile — there is no ring yet to fit
    // into, so this is the documented growth path, not the steady-state claim under test. The
    // real "pure param update never recompiles" claim only applies POST-compile (below), once a
    // ring actually exists to compare capacity against.
    node->SetInstances(initial, host);

    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    node->ClearNeedsRecompile();  // isolate the assertion below to POST-compile SetInstances calls
    ExpectNoValidationErrors("no-recompile-proof compile");
    ASSERT_FALSE(node->NeedsRecompile()) << "post-Compile baseline must start clean";

    // =========================================================================
    // THE ASSERTION: N frames of PURE input value updates — SAME bytecode
    // (registry never re-registers), SAME instance COUNT (kInstanceCount every frame,
    // matching SetInstances's own "steady same-size update" language) — must produce
    // ZERO recompile requests. A sine sweep mirrors the live demo's actual value shape
    // (BuildRenderGraph.cpp / VulkanGraphApplication::PreTick), not just a monotonic ramp.
    // =========================================================================
    constexpr uint32_t kFrames = 50u;
    uint32_t recompileFlagCount = 0;
    for (uint32_t f = 0; f < kFrames; ++f) {
        const float sweepValue = 3.0f * std::sin(static_cast<float>(f) * 0.13f);
        host.clear();
        std::vector<Vixen::SVO::BodyInstanceGpu> instances(kInstanceCount, makeReadParamInstance(sweepValue));
        // The same bodies with another input value: neither the count nor the recipe changes.
        EXPECT_EQ(node->SetInstances(std::move(instances), host), 0u);
        if (node->NeedsRecompile()) {
            ++recompileFlagCount;
            ADD_FAILURE() << "frame " << f << " (params[0]=" << sweepValue
                           << "): SetInstances raised NeedsRecompile on a pure "
                              "same-size param-value update — this is the recompile-per-"
                              "param-change regression this test exists to catch";
        }

        frameIndex = f;
        SetHandleVal<uint32_t>(frameRes, frameIndex);
        ASSERT_NO_THROW(node->Execute()) << "Execute threw on frame " << f;
    }
    EXPECT_EQ(recompileFlagCount, 0u)
        << "expected ZERO recompiles across " << kFrames
        << " frames of pure input value updates; got " << recompileFlagCount;
    ExpectNoValidationErrors("no-recompile-proof execute sweep");

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
    ReleaseDeviceShell();
    DestroyDeviceAndCommandPool();
    ExpectNoValidationErrors("no-recompile-proof device destroy");
}

// ---------------------------------------------------------------------------
// Recipe-Diversity-Stress-Scene Inc6 M3 — THE SCALED-UP VERSION OF THE ABOVE CLAIM:
// the exact same no-recompile invariant, but at the diversity-stress demo's own ceiling
// (min(N,192) instances, per M2's documented 192-instance tier-0 ceiling), with BOTH
// per-frame-updated parameters M3 introduces exercised together every frame — a scalar
// shape parameter (value 3) on EVERY instance, plus an animated declared position
// (values 0..2) on a quarter of them (index % 4 == 0, mirroring
// VulkanGraphApplication::PreTick's own subset choice). This is the single most important
// correctness bar for M3 per its own plan doc: a silent per-frame recompile at N=192 would
// be a severe, misleading performance artifact that would corrupt M4's entire measurement.
// ---------------------------------------------------------------------------
TEST_F(BodyOctreeLifetimeTest, DiversityStressParamSweepAtScaleNeverMarksNodeNeedsRecompile) {
    std::cout << "[ device ] no-recompile-at-scale-proof device: '" << selectedDeviceName_ << "'\n";
    using C = BodyOctreeSceneNodeConfig;
    using Vixen::SVO::Recipe::SdfOpCode;
    using Vixen::SVO::Recipe::SdfInstruction;

    constexpr uint32_t kInstanceCount = 192u;  // M2's documented tier-0 ceiling, this demo's own upper bound

    // Register kInstanceCount DISTINCT recipes — same meta-segment shape M2's
    // VIXEN_RECIPE_DIVERSITY_STRESS_DEMO uses: [ReadParamFloat3(0), DeclarePosition,
    // Sphere(origin, r), ReadParam(3), MathSub]. A bare sphere resolve segment is enough
    // here (this test is about SetInstances's recompile-avoidance bookkeeping, not
    // diversity-generation content — M2's own test/BuildRenderGraph.cpp already cover the
    // shape/CSG diversity itself); what matters is that EVERY recipe genuinely declares a
    // position AND reads a shape param, exactly like the real demo's programs.
    Vixen::SVO::RecipeRegistry registry;
    for (uint32_t i = 0; i < kInstanceCount; ++i) {
        const uint32_t recipeId = 100u + i;  // arbitrary id space, distinct from other tests' ids
        SdfInstruction readPos{}; readPos.opCode = (uint8_t)SdfOpCode::ReadParamFloat3;
        readPos.paramMask = 1; readPos.data[0] = 0.0f;
        SdfInstruction declarePos{}; declarePos.opCode = (uint8_t)SdfOpCode::DeclarePosition;
        SdfInstruction sphere{}; sphere.opCode = (uint8_t)SdfOpCode::Sphere;
        sphere.data[0] = 0.0f; sphere.data[1] = 0.0f; sphere.data[2] = 0.0f; sphere.data[3] = 6.0f;
        SdfInstruction readShapeParam{}; readShapeParam.opCode = (uint8_t)SdfOpCode::ReadParam;
        readShapeParam.paramMask = 1; readShapeParam.data[0] = 3.0f;
        SdfInstruction subShapeParam{}; subShapeParam.opCode = (uint8_t)SdfOpCode::MathSub;

        Vixen::SVO::RecipeRegistry::RecipeEntry entry{};
        entry.bytecode    = { readPos, declarePos, sphere, readShapeParam, subShapeParam };
        entry.boundCenter = glm::vec3(static_cast<float>(i) * 30.0f, 0.0f, 0.0f);
        entry.boundRadius = 6.0f + 3.0f + 6.0f;  // sphere radius + shape-param sweep + orbit margin
        auto regResult = registry.Register(recipeId, entry);
        ASSERT_EQ(regResult, Vixen::SVO::RecipeRegistry::RegisterResult::Ok)
            << "diversity-stress-shaped program " << i << " failed to register, code "
            << static_cast<int>(regResult);
    }

    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_octree_diversity_scale_proof");
    ASSERT_NE(nodeBase, nullptr);
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes;  SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;    SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;   uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    // Base declared positions (one per instance) — the orbit's fixed center, mirroring
    // VulkanGraphApplication::PreTick's own "cache the base, recompute absolute position from
    // base+phase every frame" approach (no drift/accumulation across frames).
    std::vector<glm::vec3> basePositions;
    basePositions.reserve(kInstanceCount);
    for (uint32_t i = 0; i < kInstanceCount; ++i) {
        basePositions.emplace_back(static_cast<float>(i) * 30.0f, 0.0f, 0.0f);
    }

    std::vector<float> host;
    auto makeDiversityInstance = [&](uint32_t i, float shapeParam, const glm::vec3& declaredPos) {
        Vixen::SVO::BodyInstanceGpu inst{};
        Vixen::SVO::SetInstanceUniformScale(inst, 1.0f);
        inst.material.providerKind    = 1u;  // PROVIDER_PROCEDURAL
        inst.material.recipeId        = 100u + i;
        inst.values = Vixen::SVO::AddRecipeValues(host, {declaredPos.x, declaredPos.y, declaredPos.z, shapeParam});
        return inst;
    };
    for (uint32_t i = 0; i < kInstanceCount; ++i)
        ASSERT_FALSE(RecipeSceneProbe::Register(*node, 100u + i, 4u, std::vector<float>(4u)));

    std::vector<Vixen::SVO::BodyInstanceGpu> initial(kInstanceCount);
    for (uint32_t i = 0; i < kInstanceCount; ++i) {
        initial[i] = makeDiversityInstance(i, 0.0f, basePositions[i]);
    }
    // The very FIRST SetInstances legitimately flags NeedsRecompile (no ring exists yet) --
    // same documented growth-path exemption ReadParamValueSweepNeverMarksNodeNeedsRecompile
    // above relies on; the claim under test only applies POST-compile.
    node->SetInstances(initial, host);

    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    node->ClearNeedsRecompile();
    ExpectNoValidationErrors("no-recompile-at-scale-proof compile");
    ASSERT_FALSE(node->NeedsRecompile()) << "post-Compile baseline must start clean";

    // =========================================================================
    // THE ASSERTION: many frames of pure input value updates across ALL
    // kInstanceCount instances (shape param every instance, declared position on a quarter of
    // them) — SAME bytecode (registry never re-registers), SAME instance COUNT every frame —
    // must produce ZERO recompile requests. More frames than the single-body test (120 vs 50)
    // since this is the scale this milestone's live-run gate and M4's later sweep actually
    // depend on being recompile-free.
    // =========================================================================
    constexpr uint32_t kFrames = 120u;
    constexpr int kAnimatedPositionStride = 4;  // mirrors BuildRenderGraph.cpp/PreTick's own stride
    uint32_t recompileFlagCount = 0;
    uint32_t observedInstanceCount = 0;
    CameraData camera{};
    camera.cameraPos = {0, 0, -10};
    camera.cameraDir = {0, 0, 1};
    camera.cameraRight = {1, 0, 0};
    camera.cameraUp = {0, 1, 0};
    camera.fov = 45;
    camera.aspect = 1;
    const auto view = MakeTileBinView(camera, 64, 64, kInstanceCount);
    std::vector<double> frameUs;
    frameUs.reserve(kFrames);
    size_t uploaded = 0;
    for (uint32_t f = 0; f < kFrames; ++f) {
        const float t = static_cast<float>(f);
        host.clear();
        std::vector<Vixen::SVO::BodyInstanceGpu> instances(kInstanceCount);
        for (uint32_t i = 0; i < kInstanceCount; ++i) {
            const float shapeParam = 3.0f * std::sin(t * 0.05f + static_cast<float>(i));
            glm::vec3 declaredPos = basePositions[i];
            if (i % kAnimatedPositionStride == 0) {
                const float phase = t * 0.03f + static_cast<float>(i);
                declaredPos = glm::vec3(basePositions[i].x + 6.0f * std::cos(phase),
                                        basePositions[i].y,
                                        basePositions[i].z + 6.0f * std::sin(phase));
            }
            instances[i] = makeDiversityInstance(i, shapeParam, declaredPos);
        }
        observedInstanceCount = static_cast<uint32_t>(instances.size());
        ASSERT_EQ(observedInstanceCount, kInstanceCount)
            << "frame " << f << ": instance count must stay constant across the whole test";

        const auto start = std::chrono::steady_clock::now();
        EXPECT_EQ(node->SetInstances(std::move(instances), host), 0u);
        if (node->NeedsRecompile()) {
            ++recompileFlagCount;
            ADD_FAILURE() << "frame " << f << ": SetInstances raised NeedsRecompile on a pure "
                              "same-size param-value update at N=" << kInstanceCount
                           << " — a per-frame recompile at this scale would silently corrupt "
                              "M4's later switch-cost measurement";
        }

        frameIndex = f;
        SetHandleVal<uint32_t>(frameRes, frameIndex);
        ASSERT_NO_THROW(node->Execute()) << "Execute threw on frame " << f;
        const auto slot = f % FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;
        ASSERT_NE(node->DistanceFrame(slot, view), VK_NULL_HANDLE);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        frameUs.push_back(std::chrono::duration<double, std::micro>(elapsed).count());
        uploaded += RecipeSceneProbe::InputBytes(*node, slot);
    }
    // Report host submission through mapped-slot publication. Drawing and GPU time are separate.
    std::sort(frameUs.begin(), frameUs.end());
    std::printf("RECIPE_SWEEP bodies=%u frames=%u input_bytes=%zu p50_us=%.2f p95_us=%.2f\n",
                kInstanceCount, kFrames, uploaded, frameUs[kFrames / 2], frameUs[kFrames * 95 / 100]);
    EXPECT_GT(uploaded, 0u);
    EXPECT_LT(uploaded, node->GetRecipeValues().size_bytes() * kFrames);
    EXPECT_EQ(recompileFlagCount, 0u)
        << "expected ZERO recompiles across " << kFrames << " frames of pure input "
           "value updates at N=" << kInstanceCount << " instances; got " << recompileFlagCount;
    EXPECT_EQ(observedInstanceCount, kInstanceCount)
        << "instance count must have stayed exactly " << kInstanceCount << " for the entire run";
    ExpectNoValidationErrors("no-recompile-at-scale-proof execute sweep");

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
    ReleaseDeviceShell();
    DestroyDeviceAndCommandPool();
    ExpectNoValidationErrors("no-recompile-at-scale-proof device destroy");
}

// A second test instance: a separate fixture lifecycle so the device-destroy leak check
// runs against a node that has been fully torn down. The body is intentionally identical
// in spirit but minimal — it verifies vkDestroyDevice (in TearDown) is clean after a
// compile + a few executes + final teardown.
TEST_F(BodyOctreeLifetimeTest, DeviceDestroyReportsNoLeakedObjects) {
    std::cout << "[ device ] (leak check) device: '" << selectedDeviceName_ << "'\n";

    using C = BodyOctreeSceneNodeConfig;
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_octree_leakcheck");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);

    Resource deviceRes;  SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;    SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;   uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    node->SetInstances(MakeInstances(3, 0.0f));
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    for (uint32_t f = 0; f < FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT; ++f) {
        frameIndex = f; SetHandleVal<uint32_t>(frameRes, frameIndex);
        ASSERT_NO_THROW(node->Execute());
    }
    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
    ExpectNoValidationErrors("leakcheck pre-teardown");

    // Destroy the device in-body so the leaked-object report (if any) is asserted here.
    ReleaseDeviceShell();
    DestroyDeviceAndCommandPool();
    ExpectNoValidationErrors("leakcheck device destroy");
}

// ---------------------------------------------------------------------------
// Surface-Shell ESVO cache — end-to-end through a live node Compile on a real
// device. Feeds a Stored-SDF sphere pool via SetRecipePool (the editor's path),
// compiles the mips-first generation, then waits for RunAsync to derive + publish shells, and
// asserts the published shell generation is populated, the compact pool is
// render-equivalent (<= source, valid), and the SHELL_DATA/
// SHELL_LOOKUP outputs are non-null (the render's binding-11/12 source). Then it
// concretely proves the render reads the COMPACT shell, not the full pool, by
// confirming the shell buffer size differs from the full pool for a large body.
// ---------------------------------------------------------------------------
/**
 * @test BodyOctreeLifetimeTest.ShellCachePopulatedThroughNodeCompile
 * @coverage BodyOctreeSceneNode::CompileImpl, BodyOctreeSceneNode::CreateShellBuffers
 * @category integration
 * @owner RenderGraph
 * @modified 2026-09-01
 */
TEST_F(BodyOctreeLifetimeTest, ShellCachePopulatedThroughNodeCompile) {
    std::cout << "[ device ] shell-cache device: '" << selectedDeviceName_ << "'\n";
    using C = BodyOctreeSceneNodeConfig;

    // A LARGE sphere so deep interior-solid bricks exist to drop (real bandwidth
    // win): r56 in a 128^3 grid, bpa=16 (see SVO DIAG sweep: ~7.7% brick drop).
    const int n = 128; const float r = 56.0f;
    const glm::vec3 center{64.0f, 64.0f, 64.0f};
    Vixen::SVO::RecipeParams rp{r, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    Vixen::SVO::SdfBakeResult baked =
        Vixen::SVO::BakeRecipeToSdfWorld(Vixen::SVO::RECIPE_SPHERE, center, rp, n, 2.0f);
    Vixen::SVO::SdfBodyOctree body = Vixen::SVO::BuildSdfBodyOctree(baked, 3);
    std::vector<const Vixen::SVO::SdfBodyOctree*> octs{ &body };
    Vixen::SVO::ConcatenatedOctrees pool = Vixen::SVO::ConcatenateSdf(octs);
    ASSERT_GT(pool.count, 0u);
    ASSERT_FALSE(pool.channelPool.empty()) << "sphere pool must have an SDF channel";
    const size_t fullPoolBytes = pool.channelPool.size();

    CashSystem::MainCacher mainCacher;
    NodeTypeRegistry registry;
    RenderGraph asyncGraph(&registry, nullptr, nullptr, &mainCacher);
    BodyOctreeSceneNodeType nodeType("BodyOctreeScene");
    auto nodeBase = nodeType.CreateInstance("body_octree_shellcache");
    auto* node = dynamic_cast<BodyOctreeSceneNode*>(nodeBase.get());
    ASSERT_NE(node, nullptr);
    node->SetOwningGraph(&asyncGraph);

    Resource deviceRes;  SetHandleVal<VulkanDevice*>(deviceRes, deviceShell_.get());
    Resource poolRes;    SetHandleVal<VkCommandPool>(poolRes, commandPool_);
    Resource frameRes;   uint32_t frameIndex = 0; SetHandleVal<uint32_t>(frameRes, frameIndex);
    node->SetInput(C::VULKAN_DEVICE_IN_Slot::index,    0, &deviceRes);
    node->SetInput(C::COMMAND_POOL_Slot::index,        0, &poolRes);
    node->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes);

    node->SetRecipePool(pool);
    // Lazy-Procedural-Delta-Baseline Inc0 M1: pin eager residency so this test's
    // pixel gates keep exercising the full brick march once mip-capable pools
    // default to lazy (a later milestone) — currently a no-op (default is eager).
    node->RequestBrickResidency(true);
    node->SetInstances(MakeInstances(1, 0.0f));
    node->Setup();
    ASSERT_NO_THROW(node->Compile());
    ExpectNoValidationErrors("shellcache compile");

    ASSERT_TRUE(node->HasPublishedShellGeneration())
        << "initial shell generation must be published before Compile exposes its buffers";
    ASSERT_EQ(node->ShellFullDeriveCount(), 1u);

    // The published shell generation includes octree 0 at perOctree[0].
    const auto& shellDerive = node->ShellCache();
    const uint32_t dilation1ShellBrickCount = shellDerive.shellBrickCount;
    EXPECT_GT(shellDerive.sourceBrickCount, 0u);
    EXPECT_GT(shellDerive.surfaceBrickCount, 0u) << "sphere must have surface bricks";
    EXPECT_GT(shellDerive.shellBrickCount, 0u)   << "shell must be non-empty for a Stored-SDF body";
    EXPECT_LT(shellDerive.shellBrickCount, shellDerive.sourceBrickCount)
        << "a large sphere must drop deep interior-solid bricks (the bandwidth win)";
    EXPECT_EQ(node->ShellDilation(), 1u);

    // The compact pool is the render's actual data source (binding 11) and is
    // STRICTLY SMALLER than the full pool → render never touches the full dataset.
    const auto& shellPool = node->ShellPool();
    const auto proxyCountFor = [](const Vixen::SVO::ShellPool& shellPool) {
        size_t count = 0;
        for (const auto& derived : shellPool.perOctree) {
            count += derived.proxyAabbs.size();
        }
        return static_cast<uint32_t>(count);
    };
    const size_t shellPoolBytes = shellPool.compact.channelPool.size();
    EXPECT_LT(shellPoolBytes, fullPoolBytes)
        << "compact shell pool must be smaller than the full pool "
        << "(shell=" << shellPoolBytes << "B full=" << fullPoolBytes << "B)";
    std::cout << "[ shell-cache ] source=" << shellDerive.sourceBrickCount
              << " surface=" << shellDerive.surfaceBrickCount
              << " shell=" << shellDerive.shellBrickCount
              << " | pool " << fullPoolBytes << " -> " << shellPoolBytes << " bytes ("
              << (100.0 * (double)shellPoolBytes / (double)fullPoolBytes) << "%)\n";

    // B2 binder seam: allocation capacity is grow-only, so the graph must publish
    // the exact live element count beside the proxy SSBO. Consumers must never infer
    // a draw count from VkBuffer capacity or they will process stale tail records after
    // a later, smaller re-derive.
    Resource* proxyBufferOut = node->GetOutput(C::PROXY_AABB_BUFFER_Slot::index, 0);
    Resource* proxyCountOut = node->GetOutput(C::PROXY_AABB_COUNT_Slot::index, 0);
    ASSERT_NE(proxyBufferOut, nullptr);
    ASSERT_NE(proxyCountOut, nullptr);
    EXPECT_NE(proxyBufferOut->GetHandle<VkBuffer>(), VK_NULL_HANDLE);
    const uint32_t dilation1ProxyCount = proxyCountFor(shellPool);
    EXPECT_GT(dilation1ProxyCount, 0u);
    EXPECT_EQ(proxyCountOut->GetHandle<uint32_t>(), dilation1ProxyCount);

    // Dilation 2 must re-derive a superset on the next compile.
    const uint64_t dilation1Generation = node->PublishedShellGeneration();
    node->SetShellThickness(2u);
    EXPECT_EQ(node->ShellDilation(), 2u);
    node->Cleanup(CleanupReason::Recompile);
    node->Setup();
    node->ResetInputsUsedInCompile();
    ASSERT_NO_THROW(node->Compile());
    node->ClearNeedsRecompile();
    node->ResetCleanupFlag();
    for (uint32_t frame = 0; frame < 1000u &&
         node->PublishedShellGeneration() == dilation1Generation; ++frame) {
        frameIndex = frame % 2u;
        SetHandleVal<uint32_t>(frameRes, frameIndex);
        ASSERT_NO_THROW(node->Execute());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_GT(node->PublishedShellGeneration(), dilation1Generation)
        << "dilation 2 generation timed out";
    ExpectNoValidationErrors("shellcache recompile (dilation 2)");
    EXPECT_GE(node->ShellCache().shellBrickCount, dilation1ShellBrickCount)
        << "dilation 2 must be a superset of dilation 1";
    const uint32_t dilation2ProxyCount = proxyCountFor(node->ShellPool());
    EXPECT_GE(dilation2ProxyCount, dilation1ProxyCount);
    proxyBufferOut = node->GetOutput(C::PROXY_AABB_BUFFER_Slot::index, 0);
    proxyCountOut = node->GetOutput(C::PROXY_AABB_COUNT_Slot::index, 0);
    ASSERT_NE(proxyBufferOut, nullptr);
    ASSERT_NE(proxyCountOut, nullptr);
    EXPECT_NE(proxyBufferOut->GetHandle<VkBuffer>(), VK_NULL_HANDLE);
    EXPECT_EQ(proxyCountOut->GetHandle<uint32_t>(), dilation2ProxyCount);

    vkDeviceWaitIdle(logicalDevice_);
    node->Cleanup(CleanupReason::FinalTeardown);
    nodeBase.reset();
    ReleaseDeviceShell();
    DestroyDeviceAndCommandPool();
    ExpectNoValidationErrors("shellcache device destroy");
}

// ---------------------------------------------------------------------------
// Ray-query structures: a changed instance list rebuilds only what changed.
// Requires ray queries on the selected adapter.
// ---------------------------------------------------------------------------
class BodyOctreeRayQueryTest : public BodyOctreeLifetimeTest {
protected:
    using C = BodyOctreeSceneNodeConfig;
    static constexpr uint32_t kFramesInFlight = FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;

    std::unique_ptr<CashSystem::MainCacher> cacher_;
    std::unique_ptr<NodeTypeRegistry> registry_;
    std::unique_ptr<RenderGraph> graph_;
    BodyOctreeSceneNodeType nodeType_{"BodyOctreeScene"};
    std::unique_ptr<NodeInstance> nodeBase_;
    BodyOctreeSceneNode* node_ = nullptr;
    Resource deviceRes_, poolRes_, frameRes_;
    uint32_t frame_ = 0;
    std::array<VkFence, kFramesInFlight> frameDone_{};

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(BodyOctreeLifetimeTest::SetUp());
        ReleaseDeviceShell();
        DestroyDeviceAndCommandPool();

        // The production device path: it enables the ray-query features and resolves their entry points.
        deviceShell_ = std::make_unique<VulkanDevice>(&physicalDevice_);
        vkGetPhysicalDeviceProperties(physicalDevice_, &deviceShell_->gpuProperties);
        vkGetPhysicalDeviceMemoryProperties(physicalDevice_, &deviceShell_->gpuMemoryProperties);
        deviceShell_->GetPhysicalDeviceQueuesAndProperties();
        deviceShell_->graphicsQueueIndex = queueFamily_;
        Vixen::CapabilityGraph probe;
        probe.BuildStandardCapabilities();
        probe.ObservePhysicalDevice(physicalDevice_);
        std::vector<const char*> layers;
        std::vector<const char*> extensions;
        for (const char* name : VulkanDevice::GetRayQueryLightingExtensions()) {
            if (!probe.IsDeviceExtensionAvailable(name)) {
                GTEST_SKIP() << selectedDeviceName_ << " has no ray queries (" << name << ")";
            }
            extensions.push_back(name);
        }
        ASSERT_TRUE(static_cast<bool>(deviceShell_->CreateDevice(layers, extensions)));
        logicalDevice_ = deviceShell_->device;
        deviceShell_->GetDeviceQueue();
        ASSERT_NO_FATAL_FAILURE(CreateCommandPool());
        deviceShell_->SetBudgetManager(std::make_shared<ResourceManagement::DeviceBudgetManager>(
            std::make_shared<ResourceManagement::DirectAllocator>(physicalDevice_, logicalDevice_),
            physicalDevice_, ResourceManagement::DeviceBudgetManager::Config{}));

        cacher_ = std::make_unique<CashSystem::MainCacher>();
        registry_ = std::make_unique<NodeTypeRegistry>();
        graph_ = std::make_unique<RenderGraph>(registry_.get(), nullptr, nullptr, cacher_.get());
        nodeBase_ = nodeType_.CreateInstance("ray_query_rebuild");
        node_ = dynamic_cast<BodyOctreeSceneNode*>(nodeBase_.get());
        ASSERT_NE(node_, nullptr);
        node_->SetOwningGraph(graph_.get());
        SetHandleVal<VulkanDevice*>(deviceRes_, deviceShell_.get());
        SetHandleVal<VkCommandPool>(poolRes_, commandPool_);
        SetHandleVal<uint32_t>(frameRes_, 0u);
        node_->SetInput(C::VULKAN_DEVICE_IN_Slot::index, 0, &deviceRes_);
        node_->SetInput(C::COMMAND_POOL_Slot::index, 0, &poolRes_);
        node_->SetInput(C::CURRENT_FRAME_INDEX_Slot::index, 0, &frameRes_);

        // Three stored shapes and four bodies. Keep identity transforms for the ID rays.
        std::vector<Vixen::SVO::SdfBodyOctree> shapes;
        for (const float radius : {8.0f, 10.0f, 12.0f}) {
            const Vixen::SVO::RecipeParams params{radius, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
            auto baked = Vixen::SVO::BakeRecipeToSdfWorld(
                Vixen::SVO::RECIPE_SPHERE, glm::vec3(16.0f), params, 32, 2.0f);
            shapes.push_back(Vixen::SVO::BuildSdfBodyOctree(baked, 3));
        }
        auto pool = Vixen::SVO::ConcatenateSdf({&shapes[0], &shapes[1], &shapes[2]});
        for (uint32_t i = 0; i < pool.count; ++i)
            pool.configs[i].localToWorld = pool.configs[i].worldToLocal = glm::mat4(1.0f);
        node_->SetRecipePool(std::move(pool));
        node_->SetInstances(MakeInstances(4, 0.0f));
        node_->Setup();
        ASSERT_NO_THROW(node_->Compile());
        node_->ClearNeedsRecompile();
        ASSERT_EQ(node_->GetRtQueryBuildCounts().blas, 3u);
        RecipeSceneProbe::SetProxyCount(*node_, 0, 1);
        RecipeSceneProbe::SetProxyCount(*node_, 1, 1);
        for (uint32_t i = 0; i < 2u * kFramesInFlight; ++i) ASSERT_NO_FATAL_FAILURE(Frame());
        ExpectNoValidationErrors("ray-query setup");
    }

    void TearDown() override {
        if (nodeBase_) {
            vkDeviceWaitIdle(logicalDevice_);
            node_->Cleanup(CleanupReason::FinalTeardown);
            nodeBase_.reset();
        }
        for (VkFence& done : frameDone_) {
            if (done != VK_NULL_HANDLE) vkDestroyFence(logicalDevice_, std::exchange(done, VK_NULL_HANDLE), nullptr);
        }
        graph_.reset();
        if (deviceShell_) deviceShell_->SetBudgetManager(nullptr);
        ReleaseDeviceShell();
        DestroyDeviceAndCommandPool();
        ExpectNoValidationErrors("ray-query device destroy");
        BodyOctreeLifetimeTest::TearDown();
    }

    // Like frame sync, a frame starts once the frame that last used its ring slot is done. Without that the node may
    // free or overwrite what the GPU still reads, and a slow machine decides whether the test passes.
    void Frame() {
        const uint32_t slot = frame_++ % kFramesInFlight;
        VkFence& done = frameDone_[slot];
        if (done == VK_NULL_HANDLE) {
            const VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            ASSERT_EQ(vkCreateFence(logicalDevice_, &info, nullptr, &done), VK_SUCCESS);
        } else {
            ASSERT_EQ(vkWaitForFences(logicalDevice_, 1, &done, VK_TRUE, UINT64_MAX), VK_SUCCESS);
            ASSERT_EQ(vkResetFences(logicalDevice_, 1, &done), VK_SUCCESS);
        }
        SetHandleVal<uint32_t>(frameRes_, slot);
        ASSERT_NO_THROW(node_->Execute());
        ASSERT_EQ(vkQueueSubmit(deviceShell_->queue, 0, nullptr, done), VK_SUCCESS);
        EXPECT_NE(node_->GetOutput(C::RTQUERY_TLAS_Slot::index, 0)->GetHandle<VkAccelerationStructureKHR>(),
                  VK_NULL_HANDLE);
    }

    // What a ray along +z from `origin` reads back from the current instance level.
    struct RayIds {
        uint32_t boxes = 0, instance = 0, box = 0;           // closest-hit walk
        uint32_t anyBoxes = 0, anyInstance = 0, anyBox = 0;  // any-hit walk
    };
    void TraceIds(const glm::vec3& origin, RayIds& ids);

    // Bodies of the second octree on a line, 100 apart, so a ray along +z through one meets only that one.
    static std::vector<Vixen::SVO::BodyInstanceGpu> ShellBodiesInARow(uint32_t n) {
        std::vector<Vixen::SVO::BodyInstanceGpu> bodies(n);
        for (uint32_t i = 0; i < n; ++i) {
            Vixen::SVO::SetInstanceTranslationComponent(bodies[i], 0, 100.0f * static_cast<float>(i));
            Vixen::SVO::SetInstanceUniformScale(bodies[i], 1.0f);
            bodies[i].material.octreeIndex = 1u;
        }
        return bodies;
    }

    void Publish(std::vector<Vixen::SVO::BodyInstanceGpu> bodies) {
        ASSERT_NO_THROW(node_->SetInstances(std::move(bodies)));
        if (node_->NeedsRecompile()) {
            ASSERT_NO_THROW(node_->Compile());
            node_->ClearNeedsRecompile();
        }
        ASSERT_NO_FATAL_FAILURE(Frame());
    }

    BodyOctreeSceneNode::RtQueryBuildCounts Since(const BodyOctreeSceneNode::RtQueryBuildCounts& before) const {
        const auto now = node_->GetRtQueryBuildCounts();
        return {now.blas - before.blas, now.tlas - before.tlas, now.deviceWaits - before.deviceWaits};
    }

};

TEST_F(BodyOctreeRayQueryTest, AMovedBodyRebuildsNoShapeAndDoesNotWaitForTheDevice) {
    const auto before = node_->GetRtQueryBuildCounts();
    constexpr uint32_t kFrames = 3u * kFramesInFlight;
    for (uint32_t i = 0; i < kFrames; ++i) {
        Vixen::SVO::BodyInstanceRowDelta delta{};
        delta.row = 1u;
        delta.instance = node_->GetInstances()[1];
        Vixen::SVO::SetInstanceTranslationComponent(delta.instance, 0, 10.0f + static_cast<float>(i));
        ASSERT_TRUE(node_->UpdateInstanceRows({&delta, 1u}));
        ASSERT_NO_FATAL_FAILURE(Frame());
    }
    const auto built = Since(before);
    EXPECT_EQ(built.blas, 0u) << "no shape changed";
    EXPECT_EQ(built.tlas, kFrames) << "one instance level per moved frame";
    EXPECT_EQ(built.deviceWaits, 0u);
    ExpectNoValidationErrors("moved body");
}

TEST_F(BodyOctreeRayQueryTest, AnAddedBodyRebuildsOnlyAShapeThatIsNew) {
    node_->SetInstances(MakeInstances(3, 0.0f));
    ASSERT_NO_FATAL_FAILURE(Frame());

    auto before = node_->GetRtQueryBuildCounts();
    node_->SetInstances(MakeInstances(4, 0.0f));
    ASSERT_NO_FATAL_FAILURE(Frame());
    auto built = Since(before);
    EXPECT_EQ(built.blas, 0u) << "the added body uses a shape that exists";
    EXPECT_EQ(built.tlas, 1u);
    EXPECT_EQ(built.deviceWaits, 0u);

    // Only the first shell changes shape. Every later proxy base moves.
    before = node_->GetRtQueryBuildCounts();
    RecipeSceneProbe::SetProxyCount(*node_, 0, 2);
    ASSERT_NO_FATAL_FAILURE(Frame());
    built = Since(before);
    EXPECT_EQ(built.blas, 1u) << "only the changed shell";
    EXPECT_EQ(built.deviceWaits, 0u);

    for (uint32_t i = 0; i < 2u * kFramesInFlight; ++i) ASSERT_NO_FATAL_FAILURE(Frame());
    ExpectNoValidationErrors("added body");
}

TEST_F(BodyOctreeRayQueryTest, TheSameListSentAgainRebuildsNothing) {
    const auto before = node_->GetRtQueryBuildCounts();
    for (uint32_t i = 0; i < 2u * kFramesInFlight; ++i) {
        node_->SetInstances(MakeInstances(4, 0.0f));
        ASSERT_NO_FATAL_FAILURE(Frame());
    }
    const auto built = Since(before);
    EXPECT_EQ(built.blas, 0u);
    EXPECT_EQ(built.tlas, 0u);
    EXPECT_EQ(built.deviceWaits, 0u);
    ExpectNoValidationErrors("same list");
}

// The instance index once had 8 of the 24 custom-index bits, so the 257th body threw.
TEST_F(BodyOctreeRayQueryTest, MoreThan256BodiesBuildTheInstanceLevel) {
    for (const uint32_t bodies : {256u, 257u, 637u}) {
        SCOPED_TRACE(bodies);
        const auto before = node_->GetRtQueryBuildCounts();
        ASSERT_NO_THROW(node_->SetInstances(MakeInstances(bodies, 0.0f)));
        if (node_->NeedsRecompile()) {
            ASSERT_NO_THROW(node_->Compile());
            node_->ClearNeedsRecompile();
        }
        ASSERT_NO_FATAL_FAILURE(Frame());
        EXPECT_GE(Since(before).tlas, 1u);
    }
    ExpectNoValidationErrors("more than 256 bodies");
}

// The first box of a shape once had 16 bits, so a shape behind 65,535 other boxes threw.
TEST_F(BodyOctreeRayQueryTest, AShapeBehindMoreThan65535BoxesBuildsTheInstanceLevel) {
    auto bodies = MakeInstances(4, 0.0f);
    bodies.back().material.octreeIndex = 1u;
    const auto before = node_->GetRtQueryBuildCounts();
    ASSERT_NO_THROW(RecipeSceneProbe::SetProxyCount(*node_, 0, 65'537u));
    ASSERT_NO_THROW(node_->SetInstances(std::move(bodies)));
    ASSERT_NO_FATAL_FAILURE(Frame());
    EXPECT_GE(Since(before).tlas, 1u);
    ExpectNoValidationErrors("a shape behind many boxes");
}

void BodyOctreeRayQueryTest::TraceIds(const glm::vec3& origin, RayIds& ids) {
    const VkDevice device = logicalDevice_;
    ASSERT_EQ(vkDeviceWaitIdle(device), VK_SUCCESS);  // the frame's structure build has finished

    std::ifstream file(RT_CANDIDATE_IDS_SPV, std::ios::binary);
    const std::string code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    ASSERT_FALSE(code.empty()) << "missing SPIR-V at " RT_CANDIDATE_IDS_SPV;
    std::vector<uint32_t> words(code.size() / 4u);
    std::memcpy(words.data(), code.data(), words.size() * 4u);

    VkBuffer buffer{};
    VkDeviceMemory memory{};
    VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufferInfo.size = sizeof(RayIds);
    bufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    ASSERT_EQ(vkCreateBuffer(device, &bufferInfo, nullptr, &buffer), VK_SUCCESS);
    VkMemoryRequirements needs{};
    vkGetBufferMemoryRequirements(device, buffer, &needs);
    constexpr VkMemoryPropertyFlags kHost =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const auto& types = deviceShell_->gpuMemoryProperties;
    uint32_t type = 0;
    while (type < types.memoryTypeCount && !((needs.memoryTypeBits >> type & 1u) != 0u &&
                                             (types.memoryTypes[type].propertyFlags & kHost) == kHost)) ++type;
    ASSERT_LT(type, types.memoryTypeCount);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = needs.size;
    allocation.memoryTypeIndex = type;
    ASSERT_EQ(vkAllocateMemory(device, &allocation, nullptr, &memory), VK_SUCCESS);
    ASSERT_EQ(vkBindBufferMemory(device, buffer, memory, 0), VK_SUCCESS);
    void* mapped = nullptr;
    ASSERT_EQ(vkMapMemory(device, memory, 0, sizeof(RayIds), 0, &mapped), VK_SUCCESS);
    std::memset(mapped, 0, sizeof(RayIds));

    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    setInfo.bindingCount = 2u;
    setInfo.pBindings = bindings;
    VkDescriptorSetLayout setLayout{};
    ASSERT_EQ(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &setLayout), VK_SUCCESS);
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(glm::vec4)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1u;
    layoutInfo.pSetLayouts = &setLayout;
    layoutInfo.pushConstantRangeCount = 1u;
    layoutInfo.pPushConstantRanges = &push;
    VkPipelineLayout layout{};
    ASSERT_EQ(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout), VK_SUCCESS);
    VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    moduleInfo.codeSize = words.size() * 4u;
    moduleInfo.pCode = words.data();
    VkShaderModule module{};
    ASSERT_EQ(vkCreateShaderModule(device, &moduleInfo, nullptr, &module), VK_SUCCESS);
    VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipelineInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipelineInfo.stage.module = module;
    pipelineInfo.stage.pName = "main";
    pipelineInfo.layout = layout;
    VkPipeline pipeline{};
    ASSERT_EQ(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1u, &pipelineInfo, nullptr, &pipeline), VK_SUCCESS);

    const VkDescriptorPoolSize sizes[2]{{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u}};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1u;
    poolInfo.poolSizeCount = 2u;
    poolInfo.pPoolSizes = sizes;
    VkDescriptorPool pool{};
    ASSERT_EQ(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool), VK_SUCCESS);
    VkDescriptorSetAllocateInfo setAllocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    setAllocation.descriptorPool = pool;
    setAllocation.descriptorSetCount = 1u;
    setAllocation.pSetLayouts = &setLayout;
    VkDescriptorSet set{};
    ASSERT_EQ(vkAllocateDescriptorSets(device, &setAllocation, &set), VK_SUCCESS);
    const VkAccelerationStructureKHR tlas =
        node_->GetOutput(C::RTQUERY_TLAS_Slot::index, 0)->GetHandle<VkAccelerationStructureKHR>();
    VkWriteDescriptorSetAccelerationStructureKHR tlasInfo{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    tlasInfo.accelerationStructureCount = 1u;
    tlasInfo.pAccelerationStructures = &tlas;
    const VkDescriptorBufferInfo resultInfo{buffer, 0u, sizeof(RayIds)};
    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2u; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1u;
        writes[i].descriptorType = bindings[i].descriptorType;
    }
    writes[0].pNext = &tlasInfo;
    writes[1].pBufferInfo = &resultInfo;
    vkUpdateDescriptorSets(device, 2u, writes, 0u, nullptr);

    VkCommandBufferAllocateInfo commandInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    commandInfo.commandPool = commandPool_;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1u;
    VkCommandBuffer commands{};
    ASSERT_EQ(vkAllocateCommandBuffers(device, &commandInfo, &commands), VK_SUCCESS);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    ASSERT_EQ(vkBeginCommandBuffer(commands, &begin), VK_SUCCESS);
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &barrier, 0u, nullptr, 0u, nullptr);
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0u, 1u, &set, 0u, nullptr);
    const glm::vec4 from(origin, 0.0f);
    vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(from), &from);
    vkCmdDispatch(commands, 1u, 1u, 1u);
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0u, 1u, &barrier, 0u, nullptr, 0u, nullptr);
    ASSERT_EQ(vkEndCommandBuffer(commands), VK_SUCCESS);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1u;
    submit.pCommandBuffers = &commands;
    ASSERT_EQ(vkQueueSubmit(deviceShell_->queue, 1u, &submit, VK_NULL_HANDLE), VK_SUCCESS);
    ASSERT_EQ(vkQueueWaitIdle(deviceShell_->queue), VK_SUCCESS);
    std::memcpy(&ids, mapped, sizeof(RayIds));

    vkFreeCommandBuffers(device, commandPool_, 1u, &commands);
    vkDestroyDescriptorPool(device, pool, nullptr);
    vkDestroyPipeline(device, pipeline, nullptr);
    vkDestroyShaderModule(device, module, nullptr);
    vkDestroyPipelineLayout(device, layout, nullptr);
    vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
    vkDestroyBuffer(device, buffer, nullptr);
    vkFreeMemory(device, memory, nullptr);
}

// The instance index once had 8 of the 24 custom-index bits: a ray that met body 256 read body 0.
TEST_F(BodyOctreeRayQueryTest, ARayReadsBackABodyPastIndex255) {
    ASSERT_NO_FATAL_FAILURE(Publish(ShellBodiesInARow(637u)));
    for (const uint32_t body : {0u, 255u, 256u, 636u}) {
        SCOPED_TRACE(body);
        RayIds ids;
        ASSERT_NO_FATAL_FAILURE(TraceIds({100.0f * static_cast<float>(body), 0.0f, -10.0f}, ids));
        EXPECT_GE(ids.boxes, 1u);
        EXPECT_EQ(ids.instance, body);
        EXPECT_EQ(ids.box, 1u) << "the second shell starts at box 1";
        EXPECT_GE(ids.anyBoxes, 1u);
        EXPECT_EQ(ids.anyInstance, body);
        EXPECT_EQ(ids.anyBox, 1u);
    }
    ExpectNoValidationErrors("rays at more than 256 bodies");
}

// The first box of a shape once had 16 bits: box 65,537 read box 1.
TEST_F(BodyOctreeRayQueryTest, ARayReadsBackABoxPast65535) {
    ASSERT_NO_THROW(RecipeSceneProbe::SetProxyCount(*node_, 0, 65'537u));
    ASSERT_NO_FATAL_FAILURE(Publish(ShellBodiesInARow(4u)));
    RayIds ids;
    ASSERT_NO_FATAL_FAILURE(TraceIds({300.0f, 0.0f, -10.0f}, ids));
    EXPECT_GE(ids.boxes, 1u);
    EXPECT_EQ(ids.instance, 3u);
    EXPECT_EQ(ids.box, 65'537u);
    EXPECT_GE(ids.anyBoxes, 1u);
    EXPECT_EQ(ids.anyInstance, 3u);
    EXPECT_EQ(ids.anyBox, 65'537u);
    ExpectNoValidationErrors("a ray at a box past 65535");
}

// The transform stream copies only the rows a ring slot misses; every slot must still hold the
// whole list on the frame that reads it, also after rows were removed and added back.
TEST_F(BodyOctreeRayQueryTest, EveryFrameReadsTheWholeListFromItsRingSlot) {
    const auto drawAndCompare = [&](uint32_t step) {
        const uint32_t slot = frame_ % kFramesInFlight;
        ASSERT_NO_FATAL_FAILURE(Frame());
        const auto* rows = node_->GetInstanceTransformRows(slot);
        ASSERT_NE(rows, nullptr);
        const auto& instances = node_->GetInstances();
        for (size_t row = 0; row < instances.size(); ++row) {
            EXPECT_EQ(std::memcmp(&rows[row], &instances[row].transform, sizeof(rows[row])), 0)
                << "step " << step << " slot " << slot << " row " << row;
        }
    };
    for (uint32_t step = 0; step < 6u * kFramesInFlight; ++step) {
        if (step % 7u == 0u) {
            node_->SetInstances(MakeInstances(step % 2u == 0u ? 2u : 4u, static_cast<float>(step)));
        } else if (step % 3u != 0u) {
            Vixen::SVO::BodyInstanceRowDelta delta{};
            delta.row = step % static_cast<uint32_t>(node_->GetInstances().size());
            delta.instance = node_->GetInstances()[delta.row];
            Vixen::SVO::SetInstanceTranslationComponent(delta.instance, 2, 0.5f * static_cast<float>(step));
            ASSERT_TRUE(node_->UpdateInstanceRows({&delta, 1u}));
        }
        ASSERT_NO_FATAL_FAILURE(drawAndCompare(step));
    }

    // The list outgrows every slot while the old rows keep their bytes: a grown slot needs all of them again.
    const auto before = node_->GetRtQueryBuildCounts();
    auto longer = node_->GetInstances();
    const auto added = MakeInstances(16, 0.0f);
    longer.insert(longer.end(), added.begin() + static_cast<std::ptrdiff_t>(longer.size()), added.end());
    node_->SetInstances(std::move(longer));
    for (uint32_t i = 0; i < kFramesInFlight; ++i) ASSERT_NO_FATAL_FAILURE(drawAndCompare(100u + i));
    EXPECT_EQ(Since(before).deviceWaits, 0u);
    EXPECT_FALSE(node_->NeedsRecompile());
    ExpectNoValidationErrors("ring rows");
}

// What orders the instance-level build and the shaders that read it in the renderer: both are
// submissions on one queue, and the build's command buffer ends in a barrier. No semaphore is waited
// on between them and the host does not wait. This test has the same. Its queue holds two more kinds of
// submission, both without commands: the gate before the build, and the frame's fence between the build and
// the trace. A fence makes nothing visible to a later submission, so a missing barrier is still an ERROR.
class BodyOctreeRayQuerySyncTest : public BodyOctreeRayQueryTest {
protected:
    void SetUp() override {
        g_sink.Reset();
        const auto layers = EnabledValidationLayers();
        if (layers.empty()) GTEST_SKIP() << "the Vulkan validation layer is not installed";
        if (!LayerHasSettings(layers.front())) GTEST_SKIP() << "the validation layer takes no settings";
        checkSynchronization_ = true;
        BodyOctreeRayQueryTest::SetUp();
    }

    static constexpr uint32_t kSteps = 3u * kFramesInFlight;

    // A body with a shell box of two units.
    static Vixen::SVO::BodyInstanceGpu BoxAt(float x) {
        Vixen::SVO::BodyInstanceGpu body{};
        Vixen::SVO::SetInstanceTransform(body, glm::mat4(1.0f));
        Vixen::SVO::SetInstanceTranslationComponent(body, 0, x);
        body.material.octreeIndex = 0u;
        return body;
    }

    // Where the test has put the first and the last body of the list.
    struct Placed {
        float first, last;
    };

    // Runs kSteps frames, each while the frame before it is still held back on the queue: `change` edits
    // the list, the node draws it, and a shader traces a ray at the last body and reads its row. `change`
    // returns the positions it asked for, never what the node holds; nothing when the node refused.
    void TraceWhileTheFrameBeforeIsHeld(const std::function<std::optional<Placed>(uint32_t step)>& change);
};

TEST_F(BodyOctreeRayQuerySyncTest, ATraceSubmittedAfterTheBuildReadsTheMovedBodyWithoutAHostWait) {
    node_->SetInstances({BoxAt(0.0f)});
    ASSERT_NO_FATAL_FAILURE(Frame());
    const auto moveTo = [&](float x) {
        Vixen::SVO::BodyInstanceRowDelta delta{0u, node_->GetInstances()[0]};
        Vixen::SVO::SetInstanceTranslationComponent(delta.instance, 0, x);
        return node_->UpdateInstanceRows({&delta, 1u});
    };
    // One moved row with the queue open: a build that waits for the device fails here, by its count.
    // Below, the queue is held back and such a wait could not return.
    const auto before = node_->GetRtQueryBuildCounts();
    ASSERT_TRUE(moveTo(-3.0f));
    ASSERT_NO_FATAL_FAILURE(Frame());
    ASSERT_EQ(Since(before).tlas, 1u);
    ASSERT_EQ(Since(before).deviceWaits, 0u) << "a moved body waited for the whole device";

    TraceWhileTheFrameBeforeIsHeld([&](uint32_t step) -> std::optional<Placed> {
        const float x = 3.0f * static_cast<float>(step + 1u);
        if (!moveTo(x)) return std::nullopt;
        return Placed{x, x};
    });
}

// Every frame needs a larger buffer in its own ring slot than that slot has, while the frame before it
// still has to read the buffer of another slot.
TEST_F(BodyOctreeRayQuerySyncTest, AListThatOutgrowsItsRingSlotLeavesTheHeldFramesTheirBuffers) {
    const auto rowsAt = [](uint32_t step) { return (16u << (step / kFramesInFlight)) + step % kFramesInFlight; };
    const auto xOfRow = [](uint32_t row) { return 3.0f * static_cast<float>(row + 1u); };
    const auto grow = [&](uint32_t rows) {
        auto bodies = node_->GetInstances();
        for (uint32_t row = static_cast<uint32_t>(bodies.size()); row < rows; ++row) {
            bodies.push_back(BoxAt(xOfRow(row)));
        }
        node_->SetInstances(std::move(bodies));
    };
    node_->SetInstances({BoxAt(xOfRow(0u))});
    for (uint32_t i = 0; i < kFramesInFlight; ++i) ASSERT_NO_FATAL_FAILURE(Frame());

    // The first growth with the queue open: a slot that waits for the device fails here, by its count.
    // The set-up has room for five transforms, so the sixth body makes every stream of the slot grow.
    const auto before = node_->GetRtQueryBuildCounts();
    grow(6u);
    ASSERT_NO_FATAL_FAILURE(Frame());
    ASSERT_EQ(Since(before).deviceWaits, 0u) << "a grown ring slot waited for the whole device";
    for (uint32_t i = 1; i < kFramesInFlight; ++i) ASSERT_NO_FATAL_FAILURE(Frame());

    TraceWhileTheFrameBeforeIsHeld([&](uint32_t step) -> std::optional<Placed> {
        grow(rowsAt(step));
        return Placed{xOfRow(0u), xOfRow(rowsAt(step) - 1u)};
    });
    EXPECT_FALSE(node_->NeedsRecompile());
}

void BodyOctreeRayQuerySyncTest::TraceWhileTheFrameBeforeIsHeld(
    const std::function<std::optional<Placed>(uint32_t step)>& change) {
    // What one trace reports: the x translation of the instance its ray meets, and of the first and the
    // last row in the instance buffer of the frame's ring slot.
    struct Seen {
        float hit, first, last;
    };
    constexpr Seen kUnread{-1.0f, -1.0f, -1.0f};
    struct Push {
        float x;
        uint32_t lastRow;
    };
    std::array<Seen, kSteps> expected{};

    constexpr const char* kTrace = R"(#version 460
#extension GL_EXT_ray_query : require
layout(local_size_x = 1) in;
layout(set = 0, binding = 0) uniform accelerationStructureEXT bodies;
layout(set = 0, binding = 1, std430) writeonly buffer Result { float hit; float first; float last; } result;
struct BodyInstanceTransform { vec4 localToWorldRows[3]; vec4 worldToLocalRows[3]; };
layout(set = 0, binding = 2, std430) readonly buffer Rows { BodyInstanceTransform rows[]; };
layout(push_constant) uniform Push { float x; uint lastRow; } push;
void main() {
    rayQueryEXT query;
    rayQueryInitializeEXT(query, bodies, gl_RayFlagsNoneEXT, 0xFF, vec3(push.x, 0.0, 10.0), 0.0, vec3(0.0, 0.0, -1.0), 100.0);
    float x = -1.0;
    while (rayQueryProceedEXT(query)) x = rayQueryGetIntersectionObjectToWorldEXT(query, false)[3].x;
    result.hit = x;
    result.first = rows[0].localToWorldRows[0].w;
    result.last = rows[push.lastRow].localToWorldRows[0].w;
})";
    ShaderManagement::ShaderCompiler compiler;
    ShaderManagement::CompilationOptions options;
    options.sourceLanguage = ShaderManagement::CompilationOptions::SourceLanguage::GLSL;
    options.targetSpirvVersion = 150;
    const auto compiled = compiler.Compile(ShaderManagement::ShaderStage::Compute, kTrace, "main", options);
    ASSERT_TRUE(compiled.success) << compiled.GetFullLog();

    const VkDevice device = logicalDevice_;
    VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    moduleInfo.codeSize = compiled.spirv.size() * sizeof(uint32_t);
    moduleInfo.pCode = compiled.spirv.data();
    VkShaderModule shader = VK_NULL_HANDLE;
    ASSERT_EQ(vkCreateShaderModule(device, &moduleInfo, nullptr, &shader), VK_SUCCESS);

    const std::array<VkDescriptorSetLayoutBinding, 3> bindings{{
        {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}}};
    VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    setInfo.bindingCount = static_cast<uint32_t>(bindings.size());
    setInfo.pBindings = bindings.data();
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    ASSERT_EQ(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &setLayout), VK_SUCCESS);
    const VkPushConstantRange pushRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &setLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushRange;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    ASSERT_EQ(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout), VK_SUCCESS);
    VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipelineInfo.stage.module = shader;
    pipelineInfo.stage.pName = "main";
    pipelineInfo.layout = layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    ASSERT_EQ(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline), VK_SUCCESS);

    // Every step writes its own part of the result buffer: two traces share no memory they write.
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physicalDevice_, &properties);
    const VkDeviceSize stride = std::max<VkDeviceSize>(properties.limits.minStorageBufferOffsetAlignment, sizeof(Seen));
    VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufferInfo.size = stride * kSteps;
    bufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VkBuffer results = VK_NULL_HANDLE;
    ASSERT_EQ(vkCreateBuffer(device, &bufferInfo, nullptr, &results), VK_SUCCESS);
    VkMemoryRequirements needs{};
    vkGetBufferMemoryRequirements(device, results, &needs);
    VkPhysicalDeviceMemoryProperties memories{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice_, &memories);
    constexpr VkMemoryPropertyFlags kHost =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkMemoryAllocateInfo memoryInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    memoryInfo.allocationSize = needs.size;
    memoryInfo.memoryTypeIndex = VK_MAX_MEMORY_TYPES;
    for (uint32_t i = 0; i < memories.memoryTypeCount; ++i) {
        if ((needs.memoryTypeBits & (1u << i)) && (memories.memoryTypes[i].propertyFlags & kHost) == kHost) {
            memoryInfo.memoryTypeIndex = i;
            break;
        }
    }
    ASSERT_NE(memoryInfo.memoryTypeIndex, VK_MAX_MEMORY_TYPES);
    VkDeviceMemory memory = VK_NULL_HANDLE;
    ASSERT_EQ(vkAllocateMemory(device, &memoryInfo, nullptr, &memory), VK_SUCCESS);
    ASSERT_EQ(vkBindBufferMemory(device, results, memory, 0), VK_SUCCESS);
    void* mapped = nullptr;
    ASSERT_EQ(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped), VK_SUCCESS);
    const auto resultAt = [&](uint32_t step) {
        return reinterpret_cast<Seen*>(static_cast<std::byte*>(mapped) + stride * step);
    };

    const std::array<VkDescriptorPoolSize, 2> sizes{{{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kSteps},
                                                     {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2u * kSteps}}};
    VkDescriptorPoolCreateInfo descriptorInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    descriptorInfo.maxSets = kSteps;
    descriptorInfo.poolSizeCount = static_cast<uint32_t>(sizes.size());
    descriptorInfo.pPoolSizes = sizes.data();
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    ASSERT_EQ(vkCreateDescriptorPool(device, &descriptorInfo, nullptr, &descriptors), VK_SUCCESS);
    std::array<VkFence, kSteps> traced{};

    // Step i starts on the GPU once the gate reaches i + 1. The host opens it only up to two steps
    // back, so the step before is always still pending when the next list is written: the frames
    // overlap by construction, not by speed. (Two is what the graph allows: it waits for the oldest
    // submission when two of its own are outstanding.) The gate is ahead of the build, so it orders
    // nothing between the build and the trace.
    VkSemaphoreTypeCreateInfo gateType{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    gateType.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo gateInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    gateInfo.pNext = &gateType;
    VkSemaphore gate = VK_NULL_HANDLE;
    ASSERT_EQ(vkCreateSemaphore(device, &gateInfo, nullptr, &gate), VK_SUCCESS);
    struct Gate {
        VkDevice device;
        VkSemaphore semaphore;
        uint64_t opened = 0;
        void Open(uint64_t steps) {
            if (steps <= opened) return;
            VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
            signal.semaphore = semaphore;
            signal.value = opened = steps;
            EXPECT_EQ(vkSignalSemaphore(device, &signal), VK_SUCCESS);
        }
        ~Gate() { Open(kSteps); }  // a failed step must not leave the queue held for the teardown
    } hold{device, gate};

    ASSERT_EQ(vkQueueWaitIdle(deviceShell_->queue), VK_SUCCESS);  // the frames of the set-up are done
    const auto before = node_->GetRtQueryBuildCounts();
    for (uint32_t step = 0; step < kSteps; ++step) {
        *resultAt(step) = kUnread;
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        ASSERT_EQ(vkCreateFence(device, &fenceInfo, nullptr, &traced[step]), VK_SUCCESS);
        if (step >= 2u) hold.Open(step - 1u);
        // What frame sync does: a frame starts once the frame that last used its ring slot is done.
        if (step >= kFramesInFlight) {
            ASSERT_EQ(vkWaitForFences(device, 1, &traced[step - kFramesInFlight], VK_TRUE, UINT64_MAX), VK_SUCCESS);
        }

        const uint64_t turn = step + 1u;
        const VkPipelineStageFlags everything = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkTimelineSemaphoreSubmitInfo turnInfo{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        turnInfo.waitSemaphoreValueCount = 1;
        turnInfo.pWaitSemaphoreValues = &turn;
        VkSubmitInfo held{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        held.pNext = &turnInfo;
        held.waitSemaphoreCount = 1;
        held.pWaitSemaphores = &gate;
        held.pWaitDstStageMask = &everything;
        ASSERT_EQ(vkQueueSubmit(deviceShell_->queue, 1, &held, VK_NULL_HANDLE), VK_SUCCESS);

        const auto placed = change(step);
        ASSERT_TRUE(placed.has_value()) << "step " << step << ": the node refused the change";
        const Push push{placed->last, static_cast<uint32_t>(node_->GetInstances().size()) - 1u};
        expected[step] = {placed->last, placed->first, placed->last};
        ASSERT_NO_FATAL_FAILURE(Frame());  // submits the build
        const VkAccelerationStructureKHR bodies =
            node_->GetOutput(C::RTQUERY_TLAS_Slot::index, 0)->GetHandle<VkAccelerationStructureKHR>();
        const VkBuffer rows = node_->GetOutput(C::INSTANCE_TRANSFORM_BUFFER_Slot::index, 0)->GetHandle<VkBuffer>();

        VkDescriptorSetAllocateInfo setAllocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        setAllocate.descriptorPool = descriptors;
        setAllocate.descriptorSetCount = 1;
        setAllocate.pSetLayouts = &setLayout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateDescriptorSets(device, &setAllocate, &set), VK_SUCCESS);
        VkWriteDescriptorSetAccelerationStructureKHR bodiesWrite{
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
        bodiesWrite.accelerationStructureCount = 1;
        bodiesWrite.pAccelerationStructures = &bodies;
        const VkDescriptorBufferInfo resultRange{results, stride * step, sizeof(Seen)};
        const VkDescriptorBufferInfo rowRange{rows, 0, VK_WHOLE_SIZE};
        std::array<VkWriteDescriptorSet, 3> writes{};
        for (uint32_t i = 0; i < writes.size(); ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = bindings[i].descriptorType;
        }
        writes[0].pNext = &bodiesWrite;
        writes[1].pBufferInfo = &resultRange;
        writes[2].pBufferInfo = &rowRange;
        vkUpdateDescriptorSets(device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

        VkCommandBufferAllocateInfo commandInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        commandInfo.commandPool = commandPool_;
        commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        commandInfo.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateCommandBuffers(device, &commandInfo, &cmd), VK_SUCCESS);
        VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        ASSERT_EQ(vkBeginCommandBuffer(cmd, &beginInfo), VK_SUCCESS);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vkCmdDispatch(cmd, 1, 1, 1);
        // Covers this step's result only, so it cannot order anything else.
        VkBufferMemoryBarrier toHost{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        toHost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toHost.buffer = results;
        toHost.offset = resultRange.offset;
        toHost.size = resultRange.range;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                             0, nullptr, 1, &toHost, 0, nullptr);
        ASSERT_EQ(vkEndCommandBuffer(cmd), VK_SUCCESS);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        ASSERT_EQ(vkQueueSubmit(deviceShell_->queue, 1, &submit, traced[step]), VK_SUCCESS);
    }
    hold.Open(kSteps);
    ASSERT_EQ(vkWaitForFences(device, kSteps, traced.data(), VK_TRUE, UINT64_MAX), VK_SUCCESS);

    for (uint32_t step = 0; step < kSteps; ++step) {
        const Seen& seen = *resultAt(step);
        EXPECT_FLOAT_EQ(seen.hit, expected[step].hit) << "step " << step << " did not hit the body at its own position";
        EXPECT_FLOAT_EQ(seen.first, expected[step].first) << "step " << step << " lost the first row of its ring slot";
        EXPECT_FLOAT_EQ(seen.last, expected[step].last) << "step " << step << " lost the last row of its ring slot";
    }
    const auto built = Since(before);
    EXPECT_EQ(built.tlas, kSteps);
    EXPECT_EQ(built.deviceWaits, 0u);

    vkDestroySemaphore(device, gate, nullptr);
    for (const VkFence fence : traced) vkDestroyFence(device, fence, nullptr);
    vkDestroyDescriptorPool(device, descriptors, nullptr);
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, results, nullptr);
    vkFreeMemory(device, memory, nullptr);
    vkDestroyPipeline(device, pipeline, nullptr);
    vkDestroyPipelineLayout(device, layout, nullptr);
    vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
    vkDestroyShaderModule(device, shader, nullptr);
    ExpectNoValidationErrors("trace after the build");
}

}  // namespace
