#include "VulkanAdapterPolicy.h"
#include "RenderGraphHeavyTestFixtures.h"

#include "TestVkValidation.h"
#include "TestReflectedLayout.h"
#include <cctype>
#include "VulkanGlobalNames.h"
#include "VulkanDevice.h"

#include <vector>

namespace Vixen::RenderGraph::Tests {

namespace {
static bool IsRealGpu(const VkPhysicalDeviceProperties& props) {
    return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
           props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
}

static bool IsFallbackCandidate(const VkPhysicalDeviceProperties& props) {
    std::string name(props.deviceName);
    for (char& c : name) c = static_cast<char>(::tolower(c));
    const bool isSoftware =
        (name.find("llvmpipe") != std::string::npos ||
         name.find("lavapipe") != std::string::npos) &&
        props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    const bool isDozen = name.find("direct3d12") != std::string::npos;
    return isSoftware || isDozen;
}

}  // namespace

void RenderGraphHeavyVulkanContext::PickComputeDevice() {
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
            deviceConfirmed_ = true; return;
        }
    }
    for (VkPhysicalDevice dev : devices) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(dev, &props);
        if (IsFallbackCandidate(props)) {
            physicalDevice_ = dev; selectedDeviceName_ = props.deviceName;
            deviceConfirmed_ = true; return;
        }
    }
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(devices[0], &props);
    selectedDeviceName_ = props.deviceName;
    deviceConfirmed_  = false;
}

void RenderGraphHeavyVulkanContext::BeginComputeSuite(const char* name, bool requireFloat64) {
    ASSERT_NO_FATAL_FAILURE(BeginVulkanTest(name));

    ASSERT_NO_FATAL_FAILURE(PickComputeDevice());
    ASSERT_TRUE(deviceConfirmed_)
        << "Refusing to run: no usable Vulkan device found (real GPU, software "
           "rasterizer, or Dozen); nearest was '" << selectedDeviceName_ << "'.";
    CreateTestLogicalDevice(false, true, requireFloat64);
}

void RenderGraphHeavyVulkanContext::Prepare(ComputePass& pass, const std::vector<uint32_t>& code,
                                            uint32_t pushBytes, VkPipelineCreateFlags flags) {
    ASSERT_FALSE(code.empty());
    pass.bindings = ReflectComputeLayout(code);
    ASSERT_TRUE(pass.bindings.IsValid());
    const auto bindings = pass.bindings.ToVulkanBindings();
    VkDescriptorSetLayoutCreateInfo dsl{};
    dsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dsl.bindingCount = static_cast<uint32_t>(bindings.size());
    dsl.pBindings = bindings.data();
    ASSERT_EQ(vkCreateDescriptorSetLayout(logicalDevice_, &dsl, nullptr, &pass.descriptors), VK_SUCCESS);

    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes};
    VkPipelineLayoutCreateInfo layout{};
    layout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &pass.descriptors;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &range;
    ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &layout, nullptr, &pass.layout), VK_SUCCESS);

    VkShaderModuleCreateInfo module{};
    module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    module.codeSize = code.size() * sizeof(uint32_t);
    module.pCode = code.data();
    VkShaderModule shader{};
    ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &module, nullptr, &shader), VK_SUCCESS);
    // The independent driver compilations share neither cache nor output.
    pass.compilation = std::async(std::launch::async, [device = logicalDevice_, shader, &pass, flags] {
        VkComputePipelineCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        info.flags = flags;
        info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = shader;
        info.stage.pName = "main";
        info.layout = pass.layout;
        auto result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pass.pipeline);
        vkDestroyShaderModule(device, shader, nullptr);
        return result;
    });
}

void RenderGraphHeavyVulkanContext::BeginVulkanTest(const char* applicationName) {
    VixenSelectWslGpuIcd();

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = applicationName;
    appInfo.apiVersion = VK_API_VERSION_1_3;

    const auto enabledLayers = EnabledValidationLayers();
    const char* extensions[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
    VkInstanceCreateInfo instanceInfo{};
    instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instanceInfo.pApplicationInfo = &appInfo;
    instanceInfo.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
    instanceInfo.ppEnabledLayerNames = enabledLayers.empty() ? nullptr : enabledLayers.data();
    instanceInfo.enabledExtensionCount = 1;
    instanceInfo.ppEnabledExtensionNames = extensions;

    ASSERT_EQ(vkCreateInstance(&instanceInfo, nullptr, &instance_), VK_SUCCESS)
        << "vkCreateInstance failed — is a Vulkan device available?";
}

void RenderGraphHeavyVulkanContext::CreateTestLogicalDevice(
    bool enableSynchronization2, bool enableStorageImageWriteWithoutFormat, bool requireFloat64) {
    uint32_t queueFamilyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &queueFamilyCount, nullptr);
    ASSERT_GT(queueFamilyCount, 0u);
    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(
        physicalDevice_, &queueFamilyCount, queueFamilies.data());

    bool foundComputeQueue = false;
    for (uint32_t index = 0; index < queueFamilyCount; ++index) {
        if ((queueFamilies[index].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0) {
            queueFamily_ = index;
            foundComputeQueue = true;
            break;
        }
    }
    ASSERT_TRUE(foundComputeQueue) << "No compute queue family on the selected device";

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo{};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = queueFamily_;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;

    VkPhysicalDeviceSynchronization2Features synchronization2{};
    synchronization2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
    synchronization2.synchronization2 = VK_TRUE;

    VkPhysicalDeviceFeatures features{};
    features.shaderStorageImageWriteWithoutFormat =
        enableStorageImageWriteWithoutFormat ? VK_TRUE : VK_FALSE;

    if (requireFloat64) {
        // The generated Light row carries the authored transform as f64.
        VkPhysicalDeviceFeatures supported{};
        vkGetPhysicalDeviceFeatures(physicalDevice_, &supported);
        ASSERT_TRUE(supported.shaderFloat64)
            << "generated Light rows require VkPhysicalDeviceFeatures::shaderFloat64";
        features.shaderFloat64 = VK_TRUE;
    }

    const char* extensions[] = {VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME};
    VkDeviceCreateInfo deviceInfo{};
    deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    deviceInfo.pNext = enableSynchronization2 ? &synchronization2 : nullptr;
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = &queueInfo;
    deviceInfo.pEnabledFeatures = (enableStorageImageWriteWithoutFormat || requireFloat64) ? &features : nullptr;
    deviceInfo.enabledExtensionCount = enableSynchronization2 ? 1u : 0u;
    deviceInfo.ppEnabledExtensionNames = enableSynchronization2 ? extensions : nullptr;

    ASSERT_TRUE(VixenCheckAdapter(physicalDevice_));
    ASSERT_EQ(vkCreateDevice(physicalDevice_, &deviceInfo, nullptr, &logicalDevice_), VK_SUCCESS);
    vkGetDeviceQueue(logicalDevice_, queueFamily_, 0, &queue_);
}

void RenderGraphHeavyVulkanContext::CreateTestCommandPool() {
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = queueFamily_;
    ASSERT_EQ(vkCreateCommandPool(logicalDevice_, &poolInfo, nullptr, &commandPool_), VK_SUCCESS);
}

void RenderGraphHeavyVulkanContext::ReleaseCaseResources() {
    if (deviceShell_) {
        deviceShell_->device = VK_NULL_HANDLE;
        deviceShell_.reset();
    }
    if (commandPool_ != VK_NULL_HANDLE && logicalDevice_ != VK_NULL_HANDLE) {
        vkDestroyCommandPool(logicalDevice_, commandPool_, nullptr);
        commandPool_ = VK_NULL_HANDLE;
    }
}

void RenderGraphHeavyVulkanContext::EndVulkanTest() {
    ReleaseCaseResources();
    if (logicalDevice_ != VK_NULL_HANDLE) {
        vkDestroyDevice(logicalDevice_, nullptr);
        logicalDevice_ = VK_NULL_HANDLE;
    }
    if (instance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }
}

}  // namespace Vixen::RenderGraph::Tests
