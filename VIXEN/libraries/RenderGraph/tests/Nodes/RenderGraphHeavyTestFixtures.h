#pragma once

#include "VulkanDevice.h"
#include "DescriptorLayoutSpec.h"

#include <gtest/gtest.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace Vixen::RenderGraph::Tests {

// A pending compile writes into this pass. Keep its address stable until joined.
struct ComputePass {
    ComputePass() = default;
    ComputePass(ComputePass&&) = delete;
    ComputePass& operator=(ComputePass&&) = delete;

    std::future<VkResult> compilation;
    ShaderManagement::DescriptorLayoutSpec bindings;
    VkDescriptorSetLayout descriptors{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};

    bool Started() const { return compilation.valid() || pipeline != VK_NULL_HANDLE; }

    void Release(VkDevice device) {
        if (compilation.valid()) { EXPECT_EQ(compilation.get(), VK_SUCCESS); }
        vkDestroyPipeline(device, pipeline, nullptr);
        vkDestroyPipelineLayout(device, layout, nullptr);
        vkDestroyDescriptorSetLayout(device, descriptors, nullptr);
    }
};

struct RenderGraphHeavyVulkanContext {
    VkInstance       instance_       = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    VkDevice         logicalDevice_  = VK_NULL_HANDLE;
    VkQueue          queue_          = VK_NULL_HANDLE;
    VkCommandPool    commandPool_    = VK_NULL_HANDLE;
    uint32_t         queueFamily_    = 0;
    std::string      selectedDeviceName_;
    bool             deviceConfirmed_ = false;
    bool             discreteGpuSelected_ = false;
    std::unique_ptr<::Vixen::Vulkan::Resources::VulkanDevice> deviceShell_;

    void BeginComputeSuite(const char* name, bool requireFloat64);
    void PickComputeDevice();
    void Prepare(ComputePass& pass, const std::vector<uint32_t>& code,
                 uint32_t pushBytes, VkPipelineCreateFlags flags);
    void BeginVulkanTest(const char* applicationName);
    void ReleaseCaseResources();
    void EndVulkanTest();
    void CreateTestLogicalDevice(bool enableSynchronization2,
                                 bool enableStorageImageWriteWithoutFormat,
                                 bool requireFloat64 = false);
    void CreateTestCommandPool();
};

// The suite owns the device and fixed pipelines. A fresh case borrows the
// handles and allocates its own command pool and device shell.
class RenderGraphComputeTest : public ::testing::Test {
protected:
    explicit RenderGraphComputeTest(RenderGraphHeavyVulkanContext& context) : device_(context) {}

    RenderGraphHeavyVulkanContext& device_;
    const VkDevice logicalDevice_ = device_.logicalDevice_;
    VkPhysicalDevice& physicalDevice_ = device_.physicalDevice_;
    const VkQueue queue_ = device_.queue_;
    const bool deviceConfirmed_ = device_.deviceConfirmed_;
    const std::string& selectedDeviceName_ = device_.selectedDeviceName_;
    VkCommandPool& commandPool_ = device_.commandPool_;
    std::unique_ptr<::Vixen::Vulkan::Resources::VulkanDevice>& deviceShell_ = device_.deviceShell_;

    void SetUp() override {
        ASSERT_TRUE(deviceConfirmed_);
        ASSERT_NE(logicalDevice_, VK_NULL_HANDLE);
        device_.CreateTestCommandPool();
    }

    void TearDown() override { device_.ReleaseCaseResources(); }
};

// Most fixtures own one context per case. Suites that reuse immutable pipelines
// can instead own the Vulkan context for exactly the lifetime of those pipelines.
class RenderGraphHeavyVulkanTest : public ::testing::Test, protected RenderGraphHeavyVulkanContext {};

}  // namespace Vixen::RenderGraph::Tests
