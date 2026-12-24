// Dispatches the shipped Generated/TileBinScatterSystem.comp and compares its tile rank words with
// the CPU mirror. The mirror repeats the authored code, so it cannot show a defect they share;
// the scene here states the answer: a body in open sky is listed in the tiles it covers.
#include "ComputeDeviceTest.h"
#include "TileBinningMirror.h"
#include "Nodes/TileBinViewProjection.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

using Vixen::Codegen::Gpu::InstanceBound;
using Vixen::Codegen::Gpu::InstanceOrder;
using Vixen::Codegen::Gpu::TileBinStats;
using Vixen::Codegen::Gpu::TileBinView;
using Vixen::Codegen::Gpu::TileRankWord;

constexpr uint32_t kWidth = 512;
constexpr uint32_t kHeight = 256;
constexpr float kSkyDepth = 1.0e30f;  // ReconstructionDepth.comp's miss value

struct Extent {
    uint32_t x;
    uint32_t y;
};

}  // namespace

class TileBinningDeviceTest : public ComputeDeviceTest {
protected:
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
    };

    void TearDown() override {
        if (logicalDevice_ != VK_NULL_HANDLE) {
            vkDestroyPipeline(logicalDevice_, pipeline_, nullptr);
            vkDestroyPipelineLayout(logicalDevice_, pipelineLayout_, nullptr);
            vkDestroyDescriptorPool(logicalDevice_, pool_, nullptr);
            vkDestroyDescriptorSetLayout(logicalDevice_, setLayout_, nullptr);
            vkDestroyShaderModule(logicalDevice_, shader_, nullptr);
            vkDestroyImageView(logicalDevice_, depthView_, nullptr);
            vkDestroyImage(logicalDevice_, depthImage_, nullptr);
            vkFreeMemory(logicalDevice_, depthMemory_, nullptr);
            for (const Buffer& buffer : buffers_) {
                vkDestroyBuffer(logicalDevice_, buffer.buffer, nullptr);
                vkFreeMemory(logicalDevice_, buffer.memory, nullptr);
            }
        }
        ComputeDeviceTest::TearDown();
    }

    template <typename T>
    void CreateFilledBuffer(const std::vector<T>& values, VkBufferUsageFlags usage, Buffer& out) {
        const VkDeviceSize bytes = values.size() * sizeof(T);
        CreateHostBuffer(bytes, usage, out.buffer, out.memory, false);
        buffers_.push_back(out);
        UploadBuffer(out.memory, values.data(), bytes);
    }

    void CreateDepthImage() {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R32_SFLOAT;
        image.extent = {kWidth, kHeight, 1};
        image.mipLevels = 1;
        image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ASSERT_EQ(vkCreateImage(logicalDevice_, &image, nullptr, &depthImage_), VK_SUCCESS);
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(logicalDevice_, depthImage_, &requirements);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex =
            FindMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        ASSERT_NE(allocation.memoryTypeIndex, UINT32_MAX);
        ASSERT_EQ(vkAllocateMemory(logicalDevice_, &allocation, nullptr, &depthMemory_), VK_SUCCESS);
        ASSERT_EQ(vkBindImageMemory(logicalDevice_, depthImage_, depthMemory_, 0), VK_SUCCESS);
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = depthImage_;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = VK_FORMAT_R32_SFLOAT;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ASSERT_EQ(vkCreateImageView(logicalDevice_, &view, nullptr, &depthView_), VK_SUCCESS);
    }

    // Bindings of TileBinScatterSystem.comp: 0 bounds, 1 view, 2 view depth, 3 order, 4 words, 5 stats.
    void CreatePipeline(const Buffer& bounds, const Buffer& view, const Buffer& order, const Buffer& words,
                        const Buffer& stats) {
        const auto code = ReadSpirv(TILE_BIN_SCATTER_SPV);
        ASSERT_FALSE(code.empty()) << "missing SPIR-V at " TILE_BIN_SCATTER_SPV;
        VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module.codeSize = code.size() * sizeof(uint32_t);
        module.pCode = code.data();
        ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &module, nullptr, &shader_), VK_SUCCESS);

        VkDescriptorSetLayoutBinding bindings[6] = {};
        for (uint32_t i = 0; i < 6; ++i) {
            bindings[i] = {i, i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        VkDescriptorSetLayoutCreateInfo setLayout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        setLayout.bindingCount = 6;
        setLayout.pBindings = bindings;
        ASSERT_EQ(vkCreateDescriptorSetLayout(logicalDevice_, &setLayout, nullptr, &setLayout_), VK_SUCCESS);

        const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Extent)};
        VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &setLayout_;
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &push;
        ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &layout, nullptr, &pipelineLayout_), VK_SUCCESS);

        VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipeline.stage.module = shader_;
        pipeline.stage.pName = "main";
        pipeline.layout = pipelineLayout_;
        ASSERT_EQ(vkCreateComputePipelines(logicalDevice_, VK_NULL_HANDLE, 1, &pipeline, nullptr, &pipeline_),
                  VK_SUCCESS);

        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5},
                                              {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = 1;
        pool.poolSizeCount = 2;
        pool.pPoolSizes = sizes;
        ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &pool, nullptr, &pool_), VK_SUCCESS);
        VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocation.descriptorPool = pool_;
        allocation.descriptorSetCount = 1;
        allocation.pSetLayouts = &setLayout_;
        ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &allocation, &set_), VK_SUCCESS);

        const VkDescriptorImageInfo depth{VK_NULL_HANDLE, depthView_, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorBufferInfo infos[6] = {{bounds.buffer, 0, VK_WHOLE_SIZE}, {view.buffer, 0, VK_WHOLE_SIZE},
                                                 {},                                {order.buffer, 0, VK_WHOLE_SIZE},
                                                 {words.buffer, 0, VK_WHOLE_SIZE},  {stats.buffer, 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet writes[6] = {};
        for (uint32_t i = 0; i < 6; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set_;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = bindings[i].descriptorType;
            if (i == 2) writes[i].pImageInfo = &depth;
            else writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(logicalDevice_, 6, writes, 0, nullptr);
    }

    void UploadDepthAndDispatch(const Buffer& depthTexels) {
        VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocation.commandPool = commandPool_;
        allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocation.commandBufferCount = 1;
        VkCommandBuffer commands{};
        ASSERT_EQ(vkAllocateCommandBuffers(logicalDevice_, &allocation, &commands), VK_SUCCESS);
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        ASSERT_EQ(vkBeginCommandBuffer(commands, &begin), VK_SUCCESS);

        VkImageMemoryBarrier toCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toCopy.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toCopy.srcQueueFamilyIndex = toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toCopy.image = depthImage_;
        toCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        toCopy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &toCopy);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {kWidth, kHeight, 1};
        vkCmdCopyBufferToImage(commands, depthTexels.buffer, depthImage_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                               &copy);
        VkImageMemoryBarrier toRead = toCopy;
        toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toRead.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &toRead);

        const Extent extent{kWidth, kHeight};
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &set_, 0, nullptr);
        vkCmdPushConstants(commands, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(extent), &extent);
        vkCmdDispatch(commands, kWidth / 8, kHeight / 8, 1);

        VkMemoryBarrier toHost{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        toHost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                             &toHost, 0, nullptr, 0, nullptr);
        ASSERT_EQ(vkEndCommandBuffer(commands), VK_SUCCESS);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        ASSERT_EQ(vkQueueSubmit(queue_, 1, &submit, VK_NULL_HANDLE), VK_SUCCESS);
        ASSERT_EQ(vkQueueWaitIdle(queue_), VK_SUCCESS);
    }

    std::vector<Buffer> buffers_;
    VkImage depthImage_ = VK_NULL_HANDLE;
    VkDeviceMemory depthMemory_ = VK_NULL_HANDLE;
    VkImageView depthView_ = VK_NULL_HANDLE;
    VkShaderModule shader_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkDescriptorSet set_ = VK_NULL_HANDLE;
};

TEST_F(TileBinningDeviceTest, CloseGeometryAtTheTopOfTheScreenHidesNothingElsewhere) {
    std::cout << "[ tile bin ] physical device: '" << selectedDeviceName_ << "'\n";

    Vixen::RenderGraph::CameraData camera{};
    camera.cameraPos = glm::vec3(0.0f);
    camera.cameraDir = glm::vec3(0.0f, 0.0f, 1.0f);
    camera.cameraRight = glm::vec3(1.0f, 0.0f, 0.0f);
    camera.cameraUp = glm::vec3(0.0f, 1.0f, 0.0f);
    camera.fov = 45.0f;
    camera.aspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
    const std::vector<InstanceBound> bounds = {
        {0.0f, 0.0f, 50.0f, 2.0f},     // screen centre
        {-12.0f, -8.0f, 60.0f, 3.0f},  // lower left
        {15.0f, 2.0f, 40.0f, 1.0f},    // right
    };
    const TileBinView view =
        Vixen::RenderGraph::MakeTileBinView(camera, kWidth, kHeight, static_cast<int32_t>(bounds.size()));
    const size_t tileCount = static_cast<size_t>(view.tilesX) * view.tilesY;

    // Last frame: something one unit away along the top eight pixel rows, sky below it. None of
    // the bodies reaches the top row of tiles.
    std::vector<float> depth(static_cast<size_t>(kWidth) * kHeight, kSkyDepth);
    std::fill_n(depth.begin(), static_cast<size_t>(kWidth) * 8u, 1.0f);

    const std::vector<float> skyOnly(depth.size(), kSkyDepth);
    const auto mirror = Vixen::RenderGraph::Mirror::RunTileBinMirror(view, bounds, skyOnly, kWidth, kHeight);

    Buffer boundsBuffer, viewBuffer, orderBuffer, wordsBuffer, statsBuffer, depthTexels;
    constexpr VkBufferUsageFlags storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    ASSERT_NO_FATAL_FAILURE(CreateFilledBuffer(bounds, storage, boundsBuffer));
    ASSERT_NO_FATAL_FAILURE(CreateFilledBuffer(std::vector<TileBinView>{view}, storage, viewBuffer));
    ASSERT_NO_FATAL_FAILURE(CreateFilledBuffer(mirror.order, storage, orderBuffer));
    ASSERT_NO_FATAL_FAILURE(CreateFilledBuffer(std::vector<TileRankWord>(tileCount), storage, wordsBuffer));
    ASSERT_NO_FATAL_FAILURE(CreateFilledBuffer(std::vector<TileBinStats>(1), storage, statsBuffer));
    ASSERT_NO_FATAL_FAILURE(CreateFilledBuffer(depth, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, depthTexels));
    ASSERT_NO_FATAL_FAILURE(CreateDepthImage());
    ASSERT_NO_FATAL_FAILURE(CreatePipeline(boundsBuffer, viewBuffer, orderBuffer, wordsBuffer, statsBuffer));
    ASSERT_NO_FATAL_FAILURE(UploadDepthAndDispatch(depthTexels));

    std::vector<TileRankWord> words(tileCount);
    void* mapped = nullptr;
    ASSERT_EQ(vkMapMemory(logicalDevice_, wordsBuffer.memory, 0, VK_WHOLE_SIZE, 0, &mapped), VK_SUCCESS);
    std::memcpy(words.data(), mapped, words.size() * sizeof(TileRankWord));
    vkUnmapMemory(logicalDevice_, wordsBuffer.memory);

    const size_t centreTile = static_cast<size_t>(view.tilesY / 2) * view.tilesX + view.tilesX / 2;
    const uint32_t centreBody = 1u << mirror.order[0].rank;
    EXPECT_NE(words[centreTile].bits & centreBody, 0u)
        << "the body at the screen centre is missing from its tile; only sky lies in front of it";
    size_t different = 0;
    for (size_t tile = 0; tile < tileCount; ++tile) different += words[tile].bits != mirror.words[tile].bits;
    EXPECT_EQ(different, 0u) << "tiles whose candidates differ from the mirror, of " << tileCount;
}
