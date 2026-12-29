#include "ComputeDeviceTest.h"
#include "TestVulkanDeviceShell.h"
#include "Core/GPUQueryManager.h"
#include "Core/NodeTypeRegistry.h"
#include "Core/RenderGraph.h"
#include "DeviceIdentifier.h"
#include "GpuChunkCostCacher.h"
#include "MainCacher.h"
#include "Nodes/ComputeStageNode.h"
#include "Nodes/Common/CountedLaunch.h"
#include "Nodes/GeneratedSystemStage.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <type_traits>
#include <vector>

namespace {

using Vixen::RenderGraph::CountedLaunchRow;
using Vixen::RenderGraph::GpuSystemWork;
class CountedLaunchDeviceTest : public ComputeDeviceTest {
protected:
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize bytes = 0;
    };

    struct Pass {
        VkShaderModule shader = VK_NULL_HANDLE;
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        GpuSystemWork work;
    };

    void TearDown() override {
        if (logicalDevice_ != VK_NULL_HANDLE) {
            for (const Pass& pass : passes_) {
                vkDestroyPipeline(logicalDevice_, pass.pipeline, nullptr);
                vkDestroyPipelineLayout(logicalDevice_, pass.layout, nullptr);
                vkDestroyDescriptorPool(logicalDevice_, pass.pool, nullptr);
                vkDestroyDescriptorSetLayout(logicalDevice_, pass.setLayout, nullptr);
                vkDestroyShaderModule(logicalDevice_, pass.shader, nullptr);
            }
            for (const Buffer& buffer : buffers_) {
                vkDestroyBuffer(logicalDevice_, buffer.buffer, nullptr);
                vkFreeMemory(logicalDevice_, buffer.memory, nullptr);
            }
        }
        ComputeDeviceTest::TearDown();
    }

    void CreateBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, Buffer& out) {
        out.bytes = bytes;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = bytes;
        info.usage = usage;
        ASSERT_EQ(vkCreateBuffer(logicalDevice_, &info, nullptr, &out.buffer), VK_SUCCESS);
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(logicalDevice_, out.buffer, &requirements);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = FindMemoryType(requirements.memoryTypeBits, properties);
        ASSERT_NE(allocation.memoryTypeIndex, UINT32_MAX);
        ASSERT_EQ(vkAllocateMemory(logicalDevice_, &allocation, nullptr, &out.memory), VK_SUCCESS);
        ASSERT_EQ(vkBindBufferMemory(logicalDevice_, out.buffer, out.memory, 0), VK_SUCCESS);
        buffers_.push_back(out);
    }

    void CreatePass(const std::string& spirv, const GpuSystemWork& work, const std::vector<VkBuffer>& bound,
                    Pass& out) {
        out.work = work;
        const auto code = ReadSpirv(spirv.c_str());
        ASSERT_FALSE(code.empty()) << "missing SPIR-V at " << spirv;
        VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module.codeSize = code.size() * sizeof(uint32_t);
        module.pCode = code.data();
        ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &module, nullptr, &out.shader), VK_SUCCESS);

        const auto count = static_cast<uint32_t>(bound.size());
        std::vector<VkDescriptorSetLayoutBinding> bindings(count);
        for (uint32_t i = 0; i < count; ++i) {
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        VkDescriptorSetLayoutCreateInfo setLayout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        setLayout.bindingCount = count;
        setLayout.pBindings = bindings.data();
        ASSERT_EQ(vkCreateDescriptorSetLayout(logicalDevice_, &setLayout, nullptr, &out.setLayout), VK_SUCCESS);

        const uint32_t pushBytes = work.parts > 0 ? work.partPushOffset + 4u : 8u;
        const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes};
        VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &out.setLayout;
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &push;
        ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &layout, nullptr, &out.layout), VK_SUCCESS);

        VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline.flags = VK_PIPELINE_CREATE_DISPATCH_BASE_BIT;
        pipeline.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipeline.stage.module = out.shader;
        pipeline.stage.pName = "main";
        pipeline.layout = out.layout;
        ASSERT_EQ(vkCreateComputePipelines(logicalDevice_, VK_NULL_HANDLE, 1, &pipeline, nullptr, &out.pipeline),
                  VK_SUCCESS);

        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, count};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = 1;
        pool.poolSizeCount = 1;
        pool.pPoolSizes = &size;
        ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &pool, nullptr, &out.pool), VK_SUCCESS);
        VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocation.descriptorPool = out.pool;
        allocation.descriptorSetCount = 1;
        allocation.pSetLayouts = &out.setLayout;
        ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &allocation, &out.set), VK_SUCCESS);

        std::vector<VkDescriptorBufferInfo> infos(count);
        std::vector<VkWriteDescriptorSet> writes(count, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET});
        for (uint32_t i = 0; i < count; ++i) {
            infos[i] = {bound[i], 0, VK_WHOLE_SIZE};
            writes[i].dstSet = out.set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = bindings[i].descriptorType;
            writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(logicalDevice_, count, writes.data(), 0, nullptr);
        passes_.push_back(out);
    }
    std::vector<Pass> passes_;
    std::vector<Buffer> buffers_;
};

// The stage itself chooses: launched by count while its measured cost fits one command, cut into tiles
// of the full grid when the cost is over the budget.
TEST_F(CountedLaunchDeviceTest, AStageOverItsTimeBudgetIsCutIntoTiles) {
    using C = Vixen::RenderGraph::ComputeStageNodeConfig;
    using Vixen::RenderGraph::Resource;
    constexpr uint32_t kGroupsX = 16, kGroupsY = 40, kInvocations = kGroupsX * kGroupsY * 64;
    constexpr uint32_t kItems = 100;  // two workgroups
    constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    struct Case { const char* name; double nanosecondsPerGroup; uint32_t ran; };
    for (const Case& run : {Case{"cheap", 10.0, 2u * 64u}, Case{"over_budget", 1.0e6, kInvocations}}) {
        SCOPED_TRACE(run.name);
        Buffer counts, ran, marks;
        ASSERT_NO_FATAL_FAILURE(CreateBuffer(sizeof(CountedLaunchRow),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, kHost, counts));
        ASSERT_NO_FATAL_FAILURE(CreateBuffer(sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, kHost, ran));
        ASSERT_NO_FATAL_FAILURE(CreateBuffer(kInvocations * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, kHost, marks));
        const std::vector<uint32_t> zeros(kInvocations, 0u);
        UploadBuffer(ran.memory, zeros.data(), ran.bytes);
        UploadBuffer(marks.memory, zeros.data(), marks.bytes);

        const std::string spirv = COUNTED_LAUNCH_SPV_DIR "/CountedLaunchProbe.spv";
        GpuSystemWork work;
        work.parts = 1;
        work.partPushOffset = 8;
        Pass pass;
        ASSERT_NO_FATAL_FAILURE(CreatePass(spirv, work, {counts.buffer, ran.buffer, marks.buffer}, pass));

        auto shell = MakeTestDeviceShell(physicalDevice_, logicalDevice_, queue_, queueFamily_);
        shell->fpQueueSubmit2 = reinterpret_cast<PFN_vkQueueSubmit2KHR>(vkGetDeviceProcAddr(logicalDevice_, "vkQueueSubmit2KHR"));
        if (!shell->fpQueueSubmit2)
            shell->fpQueueSubmit2 = reinterpret_cast<PFN_vkQueueSubmit2KHR>(vkGetDeviceProcAddr(logicalDevice_, "vkQueueSubmit2"));
        ASSERT_NE(shell->fpQueueSubmit2, nullptr);
        {
            CashSystem::MainCacher cacher;
            Vixen::RenderGraph::NodeTypeRegistry registry;
            Vixen::RenderGraph::RenderGraph graph(&registry, nullptr, nullptr, &cacher);
            Vixen::RenderGraph::ComputeStageNodeType type;
            auto instance = type.CreateInstance(run.name);
            auto* stage = static_cast<Vixen::RenderGraph::ComputeStageNode*>(instance.get());
            stage->SetOwningGraph(&graph);
            stage->SetParameter(C::PARAM_DISPATCH_X, kGroupsX);
            stage->SetParameter(C::PARAM_DISPATCH_Y, kGroupsY);
            stage->SetParameter(C::PARAM_DISPATCH_Z, 1u);
            stage->SetParameter(C::PARAM_WORK_PARTS, work.parts);
            stage->SetParameter(C::PARAM_WORK_PART_OFFSET, work.partPushOffset);

            const std::shared_ptr<ShaderManagement::ShaderDataBundle> bundle =
                std::make_shared<ShaderManagement::ShaderDataBundle>();
            ShaderManagement::CompiledShaderStage compiled{};
            compiled.stage = ShaderManagement::ShaderStage::Compute;
            compiled.spirvCode = ReadSpirv(spirv.c_str());
            compiled.entryPoint = "main";
            bundle->program.stages.push_back(compiled);
            const uint32_t pushed[2] = {kItems, kGroupsX};
            const auto* pushBytes = reinterpret_cast<const uint8_t*>(pushed);

            std::vector<std::unique_ptr<Resource>> inputs;
            // A slot of reference type keeps the address of what it is given.
            const auto connect = [&]<typename Slot>(Slot, std::type_identity_t<typename Slot::Type> value) {
                inputs.push_back(std::make_unique<Resource>());
                inputs.back()->template SetHandle<typename Slot::Type>(std::forward<typename Slot::Type>(value));
                stage->SetInput(Slot::index, 0, inputs.back().get());
            };
            const std::vector<VkDescriptorSet> sets(1, pass.set);
            connect(C::VULKAN_DEVICE_IN, shell.get());
            connect(C::COMMAND_POOL, commandPool_);
            connect(C::COMPUTE_PIPELINE, pass.pipeline);
            connect(C::PIPELINE_LAYOUT, pass.layout);
            connect(C::DESCRIPTOR_SETS, sets);
            connect(C::IMAGE_INDEX, 0u);
            connect(C::CURRENT_FRAME_INDEX, 0u);
            connect(C::SHADER_DATA_BUNDLE, bundle);
            connect(C::PUSH_CONSTANT_DATA, std::vector<uint8_t>(pushBytes, pushBytes + sizeof(pushed)));
            connect(C::PUSH_CONSTANT_RANGES,
                    std::vector<VkPushConstantRange>{{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pushed)}});
            connect(C::WORK_COUNTS, counts.buffer);
            stage->Setup();
            stage->Compile();

            // The cost the stage starts from, as an earlier run of this pass would have stored it.
            auto* costs = cacher.GetDeviceDependentCacher<CashSystem::GpuChunkCostCacher, CashSystem::GpuChunkCostCalibration,
                                                          CashSystem::GpuChunkCostCacheCreateInfo>(
                typeid(CashSystem::GpuChunkCostCalibration), shell.get());
            ASSERT_NE(costs, nullptr);
            CashSystem::GpuChunkCostCacheCreateInfo key;
            key.sceneIdentity = graph.GetSceneCostConfiguration().sceneIdentity;
            key.qualityProfile = graph.GetSceneCostConfiguration().qualityProfile;
            key.passIdentity = run.name;
            key.extentX = kGroupsX;
            key.extentY = kGroupsY;
            key.extentZ = 1;
            key.deviceIdentity = CashSystem::DeviceIdentifier(shell.get()).GetHash();
            CashSystem::GpuChunkCostCalibration cost;
            cost.anchorUnits = 49;
            cost.unitNs = run.nanosecondsPerGroup;
            costs->Store(key, cost);

            stage->Execute();
            ASSERT_EQ(vkDeviceWaitIdle(logicalDevice_), VK_SUCCESS);
            stage->Cleanup(Vixen::RenderGraph::CleanupReason::FinalTeardown);
        }
        shell->device = VK_NULL_HANDLE;

        const auto read = [&](const Buffer& buffer) {
            std::vector<uint32_t> values(static_cast<size_t>(buffer.bytes) / sizeof(uint32_t));
            void* mapped = nullptr;
            EXPECT_EQ(vkMapMemory(logicalDevice_, buffer.memory, 0, VK_WHOLE_SIZE, 0, &mapped), VK_SUCCESS);
            if (!mapped) return values;
            std::memcpy(values.data(), mapped, static_cast<size_t>(buffer.bytes));
            vkUnmapMemory(logicalDevice_, buffer.memory);
            return values;
        };
        EXPECT_EQ(read(ran)[0], run.ran) << "invocations launched";
        std::vector<uint32_t> expected(kInvocations, 0u);
        std::fill_n(expected.begin(), kItems, 1u);
        EXPECT_EQ(expected, read(marks)) << "each item is worked on once";
    }
}

}
