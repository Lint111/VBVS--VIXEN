// The descriptor writes DescriptorSetNode builds from its resources. CPU only: no Vulkan call is made.
#include <gtest/gtest.h>

#include "Nodes/DescriptorSetNode.h"
#include "SpirvReflectionData.h"
#include "VulkanSwapChain.h"

#include <memory>
#include <string>
#include <vector>

namespace Vixen::RenderGraph {

class DescriptorSetNodeTestAccess {
public:
    static std::vector<VkWriteDescriptorSet> Build(DescriptorSetNode& node,
                                                   const std::vector<DescriptorHandleVariant>& handles,
                                                   const std::vector<ShaderManagement::SpirvDescriptorBinding>& bindings,
                                                   std::vector<VkDescriptorImageInfo>& images,
                                                   std::vector<VkDescriptorBufferInfo>& buffers,
                                                   Vixen::Vulkan::Resources::IRenderTarget* swapchain) {
        node.descriptorSets.assign(1, VK_NULL_HANDLE);
        std::vector<DescriptorResourceEntry> entries;
        for (const auto& handle : handles) entries.emplace_back(handle, nullptr, SlotRole::Execute);
        return node.BuildDescriptorWrites(0, 0, entries, bindings, images, buffers, SlotRole::Execute, swapchain);
    }
};

}  // namespace Vixen::RenderGraph

using namespace Vixen::RenderGraph;

namespace {

template<typename HandleT>
HandleT Fake(uintptr_t value) { return reinterpret_cast<HandleT>(value); }

class DescriptorSetWrites : public ::testing::Test {
protected:
    DescriptorSetNodeType type_{"DescriptorSet"};
    std::unique_ptr<NodeInstance> instance_ = type_.CreateInstance("writes_under_test");
    std::vector<VkDescriptorImageInfo> images_;
    std::vector<VkDescriptorBufferInfo> buffers_;

    struct Built {
        std::vector<VkWriteDescriptorSet> writes;
        std::string messages;
    };
    Built Build(const std::vector<DescriptorHandleVariant>& handles, const std::vector<VkDescriptorType>& types,
                Vixen::Vulkan::Resources::IRenderTarget* swapchain = nullptr) {
        std::vector<ShaderManagement::SpirvDescriptorBinding> bindings(types.size());
        for (uint32_t i = 0; i < types.size(); ++i) {
            bindings[i].binding = i;
            bindings[i].name = "binding_" + std::to_string(i);
            bindings[i].descriptorType = types[i];
        }
        testing::internal::CaptureStderr();
        Built built;
        built.writes = DescriptorSetNodeTestAccess::Build(
            dynamic_cast<DescriptorSetNode&>(*instance_), handles, bindings, images_, buffers_, swapchain);
        built.messages = testing::internal::GetCapturedStderr();
        return built;
    }
};

// The node passes these pointers to Vulkan after the last binding was added.
TEST_F(DescriptorSetWrites, EveryImageWritePointsIntoTheFinalArray) {
    const std::vector<VkSampler> samplers{Fake<VkSampler>(0x10), Fake<VkSampler>(0x20), Fake<VkSampler>(0x30),
                                          Fake<VkSampler>(0x40), Fake<VkSampler>(0x50)};
    const auto built = Build({Fake<VkImageView>(0x100), samplers, Fake<VkImageView>(0x200)},
                             {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLER,
                              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE});
    ASSERT_EQ(built.writes.size(), 3u);
    ASSERT_EQ(images_.size(), 7u);
    EXPECT_EQ(built.writes[0].pImageInfo, &images_[0]);
    EXPECT_EQ(built.writes[1].pImageInfo, &images_[1]);
    EXPECT_EQ(built.writes[1].descriptorCount, 5u);
    EXPECT_EQ(built.writes[2].pImageInfo, &images_[6]);
    EXPECT_EQ(images_[0].imageView, Fake<VkImageView>(0x100));
    for (size_t i = 0; i < samplers.size(); ++i) EXPECT_EQ(images_[1 + i].sampler, samplers[i]);
    EXPECT_EQ(images_[6].imageView, Fake<VkImageView>(0x200));
}

TEST_F(DescriptorSetWrites, ANullSamplerIsNotWritten) {
    const std::vector<VkSampler> oneIsNull{Fake<VkSampler>(0x10), VK_NULL_HANDLE};
    const auto built = Build({VkSampler{VK_NULL_HANDLE}, oneIsNull},
                             {VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLER});
    EXPECT_TRUE(built.writes.empty());
    EXPECT_NE(built.messages.find("binding 0 'binding_0'"), std::string::npos) << built.messages;
    EXPECT_NE(built.messages.find("binding 1 'binding_1'"), std::string::npos) << built.messages;
}

struct Misfit {
    const char* name;
    VkDescriptorType type;
    DescriptorHandleVariant handle;
    const char* expected;
    const char* actual;
};
class DescriptorSetMisfit : public DescriptorSetWrites, public ::testing::WithParamInterface<Misfit> {};

TEST_P(DescriptorSetMisfit, AHandleThatDoesNotFitIsReportedOnceWithNodeBindingAndKinds) {
    const Misfit& misfit = GetParam();
    const auto first = Build({misfit.handle}, {misfit.type});
    EXPECT_TRUE(first.writes.empty());
    for (const std::string part : {std::string("writes_under_test"), std::string("binding 0 'binding_0'"),
                                   std::string(misfit.expected), std::string(misfit.actual)}) {
        EXPECT_NE(first.messages.find(part), std::string::npos) << "missing: " << part << "\nin: " << first.messages;
    }
    EXPECT_EQ(Build({misfit.handle}, {misfit.type}).messages, "") << "the same misfit is reported once";
}

INSTANTIATE_TEST_SUITE_P(
    EveryWriter, DescriptorSetMisfit,
    ::testing::Values(
        Misfit{"StorageImage", VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, Fake<VkSampler>(0x10), "storage image", "VkSampler"},
        Misfit{"SampledImage", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, Fake<VkBuffer>(0x10), "sampled image", "VkBuffer"},
        Misfit{"Sampler", VK_DESCRIPTOR_TYPE_SAMPLER, Fake<VkImageView>(0x10), "sampler", "VkImageView"},
        Misfit{"CombinedImageSampler", VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, Fake<VkSampler>(0x10),
               "combined image sampler", "VkSampler"},
        Misfit{"StorageBuffer", VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
               std::vector<VkBuffer>{Fake<VkBuffer>(0x10), Fake<VkBuffer>(0x20)}, "storage buffer", "array of 2"},
        Misfit{"UniformBuffer", VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, Fake<VkBufferView>(0x10), "uniform buffer",
               "VkBufferView"},
        Misfit{"AccelerationStructure", VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, Fake<VkBuffer>(0x10),
               "acceleration structure", "VkBuffer"}),
    [](const ::testing::TestParamInfo<Misfit>& info) { return std::string(info.param.name); });

TEST_F(DescriptorSetWrites, AMisfitIsReportedAgainAfterItChangedOrWasRepaired) {
    const std::vector<VkDescriptorType> sampler{VK_DESCRIPTOR_TYPE_SAMPLER};
    EXPECT_NE(Build({Fake<VkImageView>(0x10)}, sampler).messages, "");
    EXPECT_NE(Build({Fake<VkBuffer>(0x10)}, sampler).messages, "") << "another kind";
    EXPECT_EQ(Build({Fake<VkSampler>(0x10)}, sampler).messages, "") << "fits";
    EXPECT_NE(Build({Fake<VkBuffer>(0x10)}, sampler).messages, "") << "broken again";
}

// The view fits; the write is left out because of the swapchain. The message must give that reason.
TEST_F(DescriptorSetWrites, AStorageImageLeftOutForTheSwapchainNamesTheMissingUsage) {
    SwapChainPublicVariables swapchain{};
    ASSERT_FALSE(swapchain.SupportsStorageImage());
    const std::vector<VkDescriptorType> storage{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    const auto built = Build({Fake<VkImageView>(0x10)}, storage, &swapchain);
    EXPECT_TRUE(built.writes.empty());
    EXPECT_NE(built.messages.find("binding 0 'binding_0'"), std::string::npos) << built.messages;
    EXPECT_NE(built.messages.find("VK_IMAGE_USAGE_STORAGE_BIT"), std::string::npos) << built.messages;
    EXPECT_EQ(built.messages.find("the resource holds"), std::string::npos) << built.messages;
    EXPECT_EQ(Build({Fake<VkImageView>(0x10)}, storage, &swapchain).messages, "") << "reported once";
}

}  // namespace
