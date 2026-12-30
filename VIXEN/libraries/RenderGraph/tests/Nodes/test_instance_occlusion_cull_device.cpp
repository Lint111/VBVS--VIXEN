/**
 * @file test_instance_occlusion_cull_device.cpp
 * @brief Raster-proxy B1 M3 device gate: dispatch the SHIPPED
 * shaders/InstanceOcclusionCull.comp against synthetic buffers and assert the
 * skip-mask words — both against hand-expected bits AND against the CPU
 * mirror's CullMaskWord on the identical inputs (the gpu-shader-debug parity
 * proof; the mirror's own 15 unit tests carry the math coverage).
 *
 * Scene = the mirror suite's canonical trio on a uniform distance-4 wall
 * (16x16 tile image cleared to 4.0):
 *   inst0: box at z in [5, 5.5], nearest 5.0  -> occluded (bit 0)
 *   inst1: same box at z in [2, 2.5], nearest 2.0 -> in FRONT of the wall (clear)
 *   inst2: inst0 shifted +x one tile           -> occluded (bit 2)
 * skipMask word 0 pre-seeded with bit 5 (the pre-existing ownership writer's
 * bit). B1 writes its camera-visibility result to the separate high region;
 * the low ownership bit must survive untouched.
 *
 * DEVICE SELECTION: same contract as test_recipe_instance_bucketing.cpp — real
 * GPU preferred, lavapipe/Dozen fallback, some usable device hard-asserted.
 */

#include <gtest/gtest.h>

#include "Headers.h"
#include "Generated/OctreeConfig.g.h"            // Vixen::Gpu::OctreeConfig (432 B, static_asserted)
#include "Nodes/InstanceOcclusionCullMirror.h"   // the CPU mirror under parity test
#include "ShellOctreeGpu.h"                      // Vixen::SVO::BodyInstanceGpu
#include "ComputeDeviceTest.h"
#include "VulkanDevice.h"

#include <vulkan/vulkan.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using Vixen::RenderGraph::Mirror::CullInstance;
using Vixen::RenderGraph::Mirror::CullMaskWord;
using Vixen::RenderGraph::Mirror::CullOctreeConfig;
using Vixen::RenderGraph::Mirror::CullParams;

namespace {

// Byte-identical to the shader's push_constant block.
struct CullPush {
    glm::mat4 prevViewProj;
    glm::vec4 prevCamPos;
    uint32_t dims[4];  // srcWidth, srcHeight, instanceCount, pad
};
static_assert(sizeof(CullPush) == 96, "CullPush must match the shader's 96-byte block");

constexpr uint32_t kSrcW = 256, kSrcH = 256;  // depth extent the tile grid derives from
constexpr uint32_t kTiles = 16;               // HiZTileCount(256)
constexpr uint32_t kWords = 2 * Vixen::RenderGraph::Mirror::kInstanceMaskWordCount;
constexpr uint32_t kCameraWordBase = Vixen::RenderGraph::Mirror::kCameraVisibilityMaskWordBase;

}  // namespace

class InstanceOcclusionCullDeviceTest : public ComputeDeviceTest {
protected:
    // Runs the shader once over a uniform wall at distance `wallDistance`. `mask` is the skip mask before and after;
    // only its first `boundWords` words are bound to the shader.
    void RunCull(const std::vector<Vixen::SVO::BodyInstanceGpu>& instances, const Vixen::Gpu::OctreeConfig& config,
                 const CullPush& push, std::vector<uint32_t>& mask, uint32_t boundWords,
                 float wallDistance = 4.0f);
};

TEST_F(InstanceOcclusionCullDeviceTest, MaskWordsMatchMirrorOnSyntheticScene) {
    std::cout << "[ cull ] selected physical device: '" << selectedDeviceName_ << "'\n";

    // --- Synthetic scene (the mirror suite's canonical trio) ---------------
    const glm::mat4 prevViewProj = glm::ortho(-1.0f, 1.0f, -1.0f, 1.0f, -1.0f, 100.0f);

    Vixen::SVO::BodyInstanceGpu instances[3] = {};
    for (auto& inst : instances) {
        Vixen::SVO::SetInstanceTranslationComponent(inst, 0, 0.0f); Vixen::SVO::SetInstanceTranslationComponent(inst, 1, 0.0f); Vixen::SVO::SetInstanceTranslationComponent(inst, 2, 5.0f);
        Vixen::SVO::SetInstanceUniformScale(inst, 1.0f);
        inst.material.octreeIndex = 0u;
        inst.material.providerKind = 0u;
    }
    Vixen::SVO::SetInstanceTranslationComponent(instances[1], 2, 2.0f);   // in front of the wall -> visible
    Vixen::SVO::SetInstanceTranslationComponent(instances[2], 0, 0.125f); // one tile right -> still occluded

    Vixen::Gpu::OctreeConfig config{};
    config.traceBoundsMinX = 0.0f;   config.traceBoundsMinY = 0.0f;  config.traceBoundsMinZ = 0.0f;
    config.traceBoundsMaxX = 0.125f; config.traceBoundsMaxY = 0.125f; config.traceBoundsMaxZ = 0.5f;
    config.localToWorld = glm::mat4(1.0f);
    config.worldToLocal = glm::mat4(1.0f);

    uint32_t seededMask[kWords] = {};
    seededMask[0] = 1u << 5;  // the pre-existing ownership writer's bit — must survive

    CullPush push{};
    push.prevViewProj = prevViewProj;
    push.prevCamPos   = glm::vec4(0.0f);
    push.dims[0] = kSrcW; push.dims[1] = kSrcH; push.dims[2] = 3u; push.dims[3] = 0u;

    // --- Mirror expectation on the IDENTICAL inputs ------------------------
    CullInstance mInsts[3] = {};
    for (int i = 0; i < 3; ++i) {
        mInsts[i].localToWorld = Vixen::SVO::ToMat4(instances[i].transform.localToWorld);
        mInsts[i].octreeIndex = instances[i].material.octreeIndex;
        mInsts[i].providerKind = instances[i].material.providerKind;
    }
    CullOctreeConfig mCfg{};
    mCfg.traceBoundsMin = glm::vec3(0.0f);
    mCfg.traceBoundsMax = glm::vec3(0.125f, 0.125f, 0.5f);
    mCfg.localToWorld = glm::mat4(1.0f);
    CullParams mParams{};
    mParams.prevViewProj = prevViewProj;
    mParams.prevCamPos = glm::vec3(0.0f);
    mParams.srcWidth = kSrcW; mParams.srcHeight = kSrcH;
    mParams.instanceCount = 3u;
    std::vector<float> mTiles(kTiles * kTiles, 4.0f);
    const uint32_t mirrorCameraWord0 =
        CullMaskWord(0u, mInsts, &mCfg, mTiles.data(), mParams);
    ASSERT_EQ(mirrorCameraWord0, (1u << 0) | (1u << 2))
        << "mirror precondition drifted — fix the mirror suite first";

    std::vector<uint32_t> result(std::begin(seededMask), std::end(seededMask));
    ASSERT_NO_FATAL_FAILURE(RunCull({std::begin(instances), std::end(instances)}, config, push, result, kWords));

    // The parity proof: shader == mirror on identical inputs in the camera region;
    // the independent low ownership region is preserved byte-for-byte.
    EXPECT_EQ(result[0], seededMask[0]);
    EXPECT_EQ(result[kCameraWordBase], mirrorCameraWord0);
    for (uint32_t w = 1; w < kWords; ++w) {
        if (w == kCameraWordBase) continue;
        EXPECT_EQ(result[w], 0u) << "word " << w << " must stay untouched";
    }
}

void InstanceOcclusionCullDeviceTest::RunCull(const std::vector<Vixen::SVO::BodyInstanceGpu>& instances,
                                              const Vixen::Gpu::OctreeConfig& config, const CullPush& push,
                                              std::vector<uint32_t>& mask, uint32_t boundWords, float wallDistance) {
    // --- Device resources --------------------------------------------------
    const VkDeviceSize maskBytes = mask.size() * sizeof(uint32_t);
    const auto materialData = Vixen::SVO::PackInstanceMaterials(instances);
    const auto transformData = Vixen::SVO::PackInstanceTransforms(instances);
    VkBuffer instBuf{}, transformBuf{}, cfgBuf{}, maskBuf{};
    VkDeviceMemory instMem{}, transformMem{}, cfgMem{}, maskMem{};
    CreateHostBuffer(materialData.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, instBuf, instMem, false);
    CreateHostBuffer(transformData.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, transformBuf, transformMem, false);
    CreateHostBuffer(sizeof(config), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, cfgBuf, cfgMem, false);
    CreateHostBuffer(maskBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, maskBuf, maskMem, false);
    UploadBuffer(instMem, materialData.data(), materialData.size());
    UploadBuffer(transformMem, transformData.data(), transformData.size());
    UploadBuffer(cfgMem, &config, sizeof(config));
    UploadBuffer(maskMem, mask.data(), maskBytes);

    // Tile-max image: 16x16 R32_SFLOAT storage, cleared to the wall distance.
    VkImage tileImage{}; VkDeviceMemory tileMem{}; VkImageView tileView{};
    {
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R32_SFLOAT;
        ici.extent = {kTiles, kTiles, 1};
        ici.mipLevels = 1; ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ASSERT_EQ(vkCreateImage(logicalDevice_, &ici, nullptr, &tileImage), VK_SUCCESS);
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(logicalDevice_, tileImage, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        ASSERT_NE(ai.memoryTypeIndex, UINT32_MAX);
        ASSERT_EQ(vkAllocateMemory(logicalDevice_, &ai, nullptr, &tileMem), VK_SUCCESS);
        ASSERT_EQ(vkBindImageMemory(logicalDevice_, tileImage, tileMem, 0), VK_SUCCESS);

        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = tileImage;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R32_SFLOAT;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ASSERT_EQ(vkCreateImageView(logicalDevice_, &vci, nullptr, &tileView), VK_SUCCESS);
    }

    // --- Pipeline ----------------------------------------------------------
    auto code = ReadSpirv(INSTANCE_OCCLUSION_CULL_SPV);
    ASSERT_FALSE(code.empty()) << "missing SPIR-V at " INSTANCE_OCCLUSION_CULL_SPV;
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = code.size() * 4; smci.pCode = code.data();
    VkShaderModule shader{};
    ASSERT_EQ(vkCreateShaderModule(logicalDevice_, &smci, nullptr, &shader), VK_SUCCESS);

    VkDescriptorSetLayoutBinding bindings[5] = {};
    for (uint32_t i = 0; i < 5; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = (i == 2) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                              : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = 5; dslci.pBindings = bindings;
    VkDescriptorSetLayout dsl{};
    ASSERT_EQ(vkCreateDescriptorSetLayout(logicalDevice_, &dslci, nullptr, &dsl), VK_SUCCESS);

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT; pcr.offset = 0; pcr.size = sizeof(CullPush);
    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1; plci.pSetLayouts = &dsl;
    plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    VkPipelineLayout pipelineLayout{};
    ASSERT_EQ(vkCreatePipelineLayout(logicalDevice_, &plci, nullptr, &pipelineLayout), VK_SUCCESS);

    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = shader; cpci.stage.pName = "main";
    cpci.layout = pipelineLayout;
    VkPipeline pipeline{};
    ASSERT_EQ(vkCreateComputePipelines(logicalDevice_, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline), VK_SUCCESS);

    VkDescriptorPoolSize poolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
    };
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 1; dpci.poolSizeCount = 2; dpci.pPoolSizes = poolSizes;
    VkDescriptorPool pool{};
    ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &dpci, nullptr, &pool), VK_SUCCESS);

    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = pool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &dsl;
    VkDescriptorSet set{};
    ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &dsai, &set), VK_SUCCESS);

    VkDescriptorBufferInfo bufInfos[4] = {
        {instBuf, 0, VK_WHOLE_SIZE}, {cfgBuf, 0, VK_WHOLE_SIZE},
        {maskBuf, 0, boundWords * sizeof(uint32_t)}, {transformBuf, 0, VK_WHOLE_SIZE}};
    VkDescriptorImageInfo imgInfo{VK_NULL_HANDLE, tileView, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[5] = {};
    const uint32_t bufBindings[4] = {0u, 1u, 3u, 4u};
    for (int i = 0; i < 4; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set; writes[i].dstBinding = bufBindings[i];
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &bufInfos[i];
    }
    writes[4].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[4].dstSet = set; writes[4].dstBinding = 2u;
    writes[4].descriptorCount = 1;
    writes[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[4].pImageInfo = &imgInfo;
    vkUpdateDescriptorSets(logicalDevice_, 5, writes, 0, nullptr);

    // --- Record: clear tile image to the wall, dispatch, read back ---------
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = commandPool_; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    ASSERT_EQ(vkAllocateCommandBuffers(logicalDevice_, &cbai, &cmd), VK_SUCCESS);

    VkCommandBufferBeginInfo cbbi{};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    ASSERT_EQ(vkBeginCommandBuffer(cmd, &cbbi), VK_SUCCESS);

    VkImageMemoryBarrier toDst{};
    toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toDst.image = tileImage;
    toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    toDst.srcAccessMask = 0;
    toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &toDst);

    VkClearColorValue wall{};
    wall.float32[0] = wallDistance;  // the same in every tile
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, tileImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &wall, 1, &range);

    VkImageMemoryBarrier toGeneral = toDst;
    toGeneral.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toGeneral.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toGeneral.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &toGeneral);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout,
                            0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CullPush), &push);
    vkCmdDispatch(cmd, 1, 1, 1);  // 64 threads ≥ 6 words

    VkMemoryBarrier toHost{};
    toHost.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    toHost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &toHost, 0, nullptr, 0, nullptr);
    ASSERT_EQ(vkEndCommandBuffer(cmd), VK_SUCCESS);

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    ASSERT_EQ(vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE), VK_SUCCESS);
    ASSERT_EQ(vkQueueWaitIdle(queue_), VK_SUCCESS);

    {
        void* m = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, maskMem, 0, maskBytes, 0, &m), VK_SUCCESS);
        std::memcpy(mask.data(), m, static_cast<size_t>(maskBytes));
        vkUnmapMemory(logicalDevice_, maskMem);
    }

    // --- Cleanup -----------------------------------------------------------
    vkDestroyPipeline(logicalDevice_, pipeline, nullptr);
    vkDestroyPipelineLayout(logicalDevice_, pipelineLayout, nullptr);
    vkDestroyDescriptorPool(logicalDevice_, pool, nullptr);
    vkDestroyDescriptorSetLayout(logicalDevice_, dsl, nullptr);
    vkDestroyShaderModule(logicalDevice_, shader, nullptr);
    vkDestroyImageView(logicalDevice_, tileView, nullptr);
    vkDestroyImage(logicalDevice_, tileImage, nullptr);
    vkFreeMemory(logicalDevice_, tileMem, nullptr);
    vkDestroyBuffer(logicalDevice_, instBuf, nullptr);  vkFreeMemory(logicalDevice_, instMem, nullptr);
    vkDestroyBuffer(logicalDevice_, transformBuf, nullptr); vkFreeMemory(logicalDevice_, transformMem, nullptr);
    vkDestroyBuffer(logicalDevice_, cfgBuf, nullptr);   vkFreeMemory(logicalDevice_, cfgMem, nullptr);
    vkDestroyBuffer(logicalDevice_, maskBuf, nullptr);  vkFreeMemory(logicalDevice_, maskMem, nullptr);
}

// The mask holds a fixed number of words. Bodies past it have no word, which the reader takes as
// "not skipped"; the cull must not write behind the range it was given for them.
TEST_F(InstanceOcclusionCullDeviceTest, BodiesPastTheMaskAreNotWritten) {
    std::cout << "[ cull ] selected physical device: '" << selectedDeviceName_ << "'\n";
    constexpr uint32_t kBodies = (kWords - kCameraWordBase + 1u) * 32u;  // one word more than the mask holds
    std::vector<Vixen::SVO::BodyInstanceGpu> instances(kBodies);
    for (auto& inst : instances) {
        Vixen::SVO::SetInstanceTranslationComponent(inst, 2, 5.0f);  // behind the wall: occluded
        Vixen::SVO::SetInstanceUniformScale(inst, 1.0f);
        inst.material.octreeIndex = 0u;
        inst.material.providerKind = 0u;
    }
    Vixen::Gpu::OctreeConfig config{};
    config.traceBoundsMaxX = 0.125f; config.traceBoundsMaxY = 0.125f; config.traceBoundsMaxZ = 0.5f;
    config.localToWorld = glm::mat4(1.0f);
    config.worldToLocal = glm::mat4(1.0f);
    CullPush push{};
    push.prevViewProj = glm::ortho(-1.0f, 1.0f, -1.0f, 1.0f, -1.0f, 100.0f);
    push.dims[0] = kSrcW; push.dims[1] = kSrcH; push.dims[2] = kBodies;

    std::vector<uint32_t> mask(4u * kWords, 0u);  // only the first kWords are bound
    ASSERT_NO_FATAL_FAILURE(RunCull(instances, config, push, mask, kWords));

    for (uint32_t w = kCameraWordBase; w < kWords; ++w)
        EXPECT_EQ(mask[w], ~0u) << "word " << w << ": every body it covers is occluded";
    for (uint32_t w = kWords; w < mask.size(); ++w)
        EXPECT_EQ(mask[w], 0u) << "word " << w << " lies behind the bound mask";
}

// The mask buffer lives on from frame to frame. A body that was hidden must be drawn again as soon as
// nothing hides it, whether the wall went away or the body came forward.
TEST_F(InstanceOcclusionCullDeviceTest, HiddenBodyIsDrawnAgainWhenNothingHidesIt) {
    std::vector<Vixen::SVO::BodyInstanceGpu> instances(2);
    for (auto& inst : instances) {
        Vixen::SVO::SetInstanceTranslationComponent(inst, 2, 5.0f);  // behind the distance-4 wall
        Vixen::SVO::SetInstanceUniformScale(inst, 1.0f);
        inst.material.octreeIndex = 0u;
        inst.material.providerKind = 0u;
    }
    Vixen::Gpu::OctreeConfig config{};
    config.traceBoundsMaxX = 0.125f; config.traceBoundsMaxY = 0.125f; config.traceBoundsMaxZ = 0.5f;
    config.localToWorld = glm::mat4(1.0f);
    config.worldToLocal = glm::mat4(1.0f);
    CullPush push{};
    push.prevViewProj = glm::ortho(-1.0f, 1.0f, -1.0f, 1.0f, -1.0f, 100.0f);
    push.dims[0] = kSrcW; push.dims[1] = kSrcH; push.dims[2] = 2u;

    std::vector<uint32_t> mask(kWords, 0u);
    mask[0] = 1u << 5;  // the low region belongs to another writer
    ASSERT_NO_FATAL_FAILURE(RunCull(instances, config, push, mask, kWords));
    ASSERT_EQ(mask[kCameraWordBase], 3u) << "both bodies start hidden";

    Vixen::SVO::SetInstanceTranslationComponent(instances[1], 2, 2.0f);  // in front of the wall
    ASSERT_NO_FATAL_FAILURE(RunCull(instances, config, push, mask, kWords));
    EXPECT_EQ(mask[kCameraWordBase], 1u) << "the body in front of the wall is still hidden";

    ASSERT_NO_FATAL_FAILURE(RunCull(instances, config, push, mask, kWords, 50.0f));
    EXPECT_EQ(mask[kCameraWordBase], 0u) << "bodies stay hidden after the wall is gone";
    EXPECT_EQ(mask[0], 1u << 5);
}
