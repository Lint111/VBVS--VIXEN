// Dispatches the shipped tile binning passes (Generated/TileBin*System.comp) the way the stage
// runner does, from the shipped manifest, and compares what they write with the CPU mirror. The
// mirror repeats the authored code, so it cannot show a defect they share; the first scene here
// states the answer: a body in open sky is listed in the tiles it covers.
//
// WholeExtentShadersWriteTheSameBytes additionally compares against other builds of the same two
// shaders, launched for every pixel: point VIXEN_WHOLE_EXTENT_SPV_DIR at a directory that holds
// TileBinPrepareSystem.spv and TileBinScatterSystem.spv made before the passes launched by count.
#include "ComputeDeviceTest.h"
#include "TestVulkanDeviceShell.h"
#include "TileBinningMirror.h"
#include "Core/GPUQueryManager.h"
#include "Core/NodeTypeRegistry.h"
#include "Core/RenderGraph.h"
#include "DeviceIdentifier.h"
#include "Generated/InstanceRecipe.g.h"
#include "GpuChunkCostCacher.h"
#include "MainCacher.h"
#include "Nodes/ComputeStageNode.h"
#include "Nodes/Common/CountedLaunch.h"
#include "Nodes/GeneratedSystemStage.h"
#include "Nodes/TileBinViewProjection.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <type_traits>
#include <vector>

namespace {

using Vixen::Codegen::Gpu::InstanceBand;
using Vixen::Codegen::Gpu::InstanceBound;
using Vixen::Codegen::Gpu::InstanceOrder;
using Vixen::Codegen::Gpu::InstanceRecipe;
using Vixen::Codegen::Gpu::RecipeLodBand;
using Vixen::Codegen::Gpu::TileBinStats;
using Vixen::Codegen::Gpu::TileBinView;
using Vixen::Codegen::Gpu::TileRankWord;
using Vixen::RenderGraph::CountedLaunch;
using Vixen::RenderGraph::CountedLaunchRow;
using Vixen::RenderGraph::CountedLaunchTile;
using Vixen::RenderGraph::GpuSystemWork;

constexpr float kSkyDepth = 1.0e30f;  // ReconstructionDepth.comp's miss value
constexpr uint32_t kLodSlots = 3;

struct Scene {
    uint32_t width = 0;
    uint32_t height = 0;
    TileBinView view{};
    std::vector<InstanceBound> bounds;
    bool hasLadders = true;
    std::vector<InstanceBound> calls{};
    bool probe = false;
    bool omitSecondPage = false;
};

/// Everything the two passes write, and how many invocations each of their parts asked for.
struct Outputs {
    std::vector<InstanceOrder> order;
    std::vector<std::array<uint32_t, 4>> visits;
    std::vector<TileRankWord> words;
    std::vector<InstanceBand> bands;
    std::vector<TileBinStats> stats;
    std::vector<CountedLaunchRow> prepareWork;
    std::vector<CountedLaunchRow> scatterWork;
    double prepareMicroseconds = 0.0;
    double scatterMicroseconds = 0.0;
};

template <typename T>
size_t DifferentBytes(const std::vector<T>& left, const std::vector<T>& right) {
    if (left.size() != right.size()) return SIZE_MAX;
    const auto* a = reinterpret_cast<const unsigned char*>(left.data());
    const auto* b = reinterpret_cast<const unsigned char*>(right.data());
    size_t different = 0;
    for (size_t at = 0; at < left.size() * sizeof(T); ++at) different += a[at] != b[at];
    return different;
}

Vixen::RenderGraph::CameraData ForwardCamera(uint32_t width, uint32_t height) {
    Vixen::RenderGraph::CameraData camera{};
    camera.cameraPos = glm::vec3(0.0f);
    camera.cameraDir = glm::vec3(0.0f, 0.0f, 1.0f);
    camera.cameraRight = glm::vec3(1.0f, 0.0f, 0.0f);
    camera.cameraUp = glm::vec3(0.0f, 1.0f, 0.0f);
    camera.fov = 45.0f;
    camera.aspect = static_cast<float>(width) / static_cast<float>(height);
    return camera;
}

/// A block of bodies in front of the camera, wider than the view, with its first layer behind it.
Scene BodyBlock(uint32_t bodies, uint32_t width = 1920, uint32_t height = 1080) {
    Scene scene{width, height};
    uint32_t side = 1;
    while (side * side * side < bodies) ++side;
    for (uint32_t i = 0; i < bodies; ++i) {
        const auto centred = [side](uint32_t at) { return (static_cast<float>(at) - 0.5f * static_cast<float>(side - 1)) * 6.25f; };
        const uint32_t layer = i / (side * side);
        scene.bounds.push_back({centred(i % side), centred((i / side) % side),
                                static_cast<float>(layer) * 11.5f - (bodies > 3 ? 8.0f : -30.0f),
                                1.0f + 0.25f * static_cast<float>(i % 5)});
    }
    scene.view = Vixen::RenderGraph::MakeTileBinView(ForwardCamera(scene.width, scene.height), scene.width,
                                                     scene.height, static_cast<int32_t>(bodies));
    return scene;
}

}  // namespace

class TileBinningDeviceTest : public ComputeDeviceTest {
protected:
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize bytes = 0;
    };

    /// Device-local storage with its initial contents and its results in host memory.
    struct Storage {
        Buffer device;
        Buffer initial;
        Buffer result;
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
            for (const VkImageView view : views_) vkDestroyImageView(logicalDevice_, view, nullptr);
            for (const VkImage image : images_) vkDestroyImage(logicalDevice_, image, nullptr);
            for (const VkDeviceMemory memory : imageMemory_) vkFreeMemory(logicalDevice_, memory, nullptr);
            for (const Buffer& buffer : buffers_) {
                vkDestroyBuffer(logicalDevice_, buffer.buffer, nullptr);
                vkFreeMemory(logicalDevice_, buffer.memory, nullptr);
            }
        }
        ComputeDeviceTest::TearDown();
    }

    /// The shipped shader of a system and what the shipped manifest says about launching it.
    static std::string ShippedSpirv(const std::string& system) { return std::string(TILE_BIN_SPV_DIR "/") + system + ".spv"; }
    static GpuSystemWork ShippedWork(const std::string& system) {
        const auto manifest = Vixen::RenderGraph::GpuSystemManifest::Load({GPU_SYSTEM_MANIFEST});
        for (const auto& entry : manifest.systems)
            if (entry.className == system) return entry.work;
        ADD_FAILURE() << system << " is not in " GPU_SYSTEM_MANIFEST;
        return {};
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

    template <typename T>
    void CreateStorage(const std::vector<T>& values, Storage& out, VkBufferUsageFlags extraUsage = 0) {
        constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        const VkDeviceSize bytes = values.size() * sizeof(T);
        ASSERT_NO_FATAL_FAILURE(CreateBuffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                                        VK_BUFFER_USAGE_TRANSFER_DST_BIT | extraUsage,
                                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, out.device));
        ASSERT_NO_FATAL_FAILURE(CreateBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host, out.initial));
        ASSERT_NO_FATAL_FAILURE(CreateBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host, out.result));
        UploadBuffer(out.initial.memory, values.data(), bytes);
    }

    template <typename T>
    void ReadResult(const Storage& storage, std::vector<T>& out) {
        out.resize(static_cast<size_t>(storage.result.bytes) / sizeof(T));
        void* mapped = nullptr;
        ASSERT_EQ(vkMapMemory(logicalDevice_, storage.result.memory, 0, VK_WHOLE_SIZE, 0, &mapped), VK_SUCCESS);
        std::memcpy(out.data(), mapped, out.size() * sizeof(T));
        vkUnmapMemory(logicalDevice_, storage.result.memory);
    }

    void CreateDepthImage(uint32_t width, uint32_t height, VkImage& image, VkImageView& view) {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R32_SFLOAT;
        info.extent = {width, height, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ASSERT_EQ(vkCreateImage(logicalDevice_, &info, nullptr, &image), VK_SUCCESS);
        images_.push_back(image);
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(logicalDevice_, image, &requirements);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex =
            FindMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        ASSERT_NE(allocation.memoryTypeIndex, UINT32_MAX);
        VkDeviceMemory memory = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateMemory(logicalDevice_, &allocation, nullptr, &memory), VK_SUCCESS);
        imageMemory_.push_back(memory);
        ASSERT_EQ(vkBindImageMemory(logicalDevice_, image, memory, 0), VK_SUCCESS);
        VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = VK_FORMAT_R32_SFLOAT;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ASSERT_EQ(vkCreateImageView(logicalDevice_, &viewInfo, nullptr, &view), VK_SUCCESS);
        views_.push_back(view);
    }

    /// Binding N of the shader is `bound[N]`; the null one is the depth image.
    void CreatePass(const std::string& spirv, const GpuSystemWork& work, const std::vector<VkBuffer>& bound,
                    VkImageView depthView, Pass& out) {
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
            bindings[i] = {i, bound[i] ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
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

        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, count},
                                              {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = 1;
        pool.poolSizeCount = 2;
        pool.pPoolSizes = sizes;
        ASSERT_EQ(vkCreateDescriptorPool(logicalDevice_, &pool, nullptr, &out.pool), VK_SUCCESS);
        VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocation.descriptorPool = out.pool;
        allocation.descriptorSetCount = 1;
        allocation.pSetLayouts = &out.setLayout;
        ASSERT_EQ(vkAllocateDescriptorSets(logicalDevice_, &allocation, &out.set), VK_SUCCESS);

        const VkDescriptorImageInfo depth{VK_NULL_HANDLE, depthView, VK_IMAGE_LAYOUT_GENERAL};
        std::vector<VkDescriptorBufferInfo> infos(count);
        std::vector<VkWriteDescriptorSet> writes(count, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET});
        for (uint32_t i = 0; i < count; ++i) {
            infos[i] = {bound[i], 0, VK_WHOLE_SIZE};
            writes[i].dstSet = out.set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = bindings[i].descriptorType;
            if (bound[i]) writes[i].pBufferInfo = &infos[i];
            else writes[i].pImageInfo = &depth;
        }
        vkUpdateDescriptorSets(logicalDevice_, count, writes.data(), 0, nullptr);
        passes_.push_back(out);
    }

    /// `pieceEdge` > 0 launches a counted pass as the stage does when the pass is too long for one
    /// command: the full grid, cut into squares of that many workgroups, each with its own base.
    static void RecordPass(VkCommandBuffer commands, const Pass& pass, const Buffer& counts, uint32_t width,
                           uint32_t height, uint32_t pieceEdge) {
        const std::array<uint32_t, 2> extent{width, height};
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pass.pipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pass.layout, 0, 1, &pass.set, 0, nullptr);
        vkCmdPushConstants(commands, pass.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(extent), extent.data());
        if (pass.work.parts > 0) {
            const CountedLaunch launch{counts.buffer, pass.work.parts, pass.work.partPushOffset, pass.work.waits};
            RecordLaunchCounts(commands, pass.layout, launch);
            if (pieceEdge == 0) return RecordLaunchParts(commands, pass.layout, launch);
            const uint32_t columns = (width + 63) / 64;
            for (uint32_t y = 0; y < height; y += pieceEdge) {
                for (uint32_t x = 0; x < columns; x += pieceEdge) {
                    const CountedLaunchTile piece{x, y, std::min(pieceEdge, columns - x), std::min(pieceEdge, height - y), 1};
                    RecordLaunchParts(commands, pass.layout, launch, &piece);
                }
            }
        } else {
            vkCmdDispatch(commands, (width + 7) / 8, (height + 7) / 8, 1);
        }
    }

    /// Prepare then Scatter over `scene`, `repeats` times from the same starting contents; the
    /// reported times are the medians.
    void Run(const Scene& scene, const std::vector<float>& depth, const std::string& prepareSpirv,
             const GpuSystemWork& prepareWork, const std::string& scatterSpirv, const GpuSystemWork& scatterWork,
             uint32_t repeats, Outputs& out, uint32_t pieceEdge = 0) {
        const size_t bodies = scene.bounds.size();
        const size_t slab = static_cast<size_t>(scene.view.tilesX) * scene.view.tilesY * Vixen::RenderGraph::TileSlabCapacity(scene.view.wordCapacity);
        const size_t ranks = static_cast<size_t>(scene.view.callCount);
        auto rows = scene.bounds;
        if (scene.calls.empty()) {
            for (size_t i = 0; i < bodies; ++i) {
                auto call = scene.bounds[i];
                call.parent = static_cast<int32_t>(i);
                rows.push_back(call);
            }
        } else rows.insert(rows.end(), scene.calls.begin(), scene.calls.end());
        ASSERT_EQ(rows.size(), bodies + ranks);
        std::vector<InstanceRecipe> recipes(bodies);
        for (uint32_t i = 0; i < bodies; ++i)
            recipes[i] = {100u + i, scene.hasLadders ? i % kLodSlots : 0u, scene.hasLadders ? 0u : 1u};
        std::vector<RecipeLodBand> lodBands;
        for (uint32_t row = 0; row < kLodSlots * 4u; ++row)
            lodBands.push_back({0.004f * static_cast<float>(1u << (row % 4u)), !scene.hasLadders || row % 5u == 0u ? UINT32_MAX : 700u + row});

        // Leftovers of an earlier frame: a word, a rank or a band the passes fail to write shows.
        Storage bounds, view, recipe, lodBand, order, words, bands, stats, prepareCounts, scatterCounts;
        ASSERT_NO_FATAL_FAILURE(CreateStorage(rows, bounds));
        ASSERT_NO_FATAL_FAILURE(CreateStorage(std::vector<TileBinView>{scene.view}, view));
        ASSERT_NO_FATAL_FAILURE(CreateStorage(recipes, recipe));
        ASSERT_NO_FATAL_FAILURE(CreateStorage(lodBands, lodBand));
        ASSERT_NO_FATAL_FAILURE(CreateStorage(std::vector<InstanceOrder>(ranks, {UINT32_MAX, UINT32_MAX, 0.0f}), order));
        ASSERT_NO_FATAL_FAILURE(CreateStorage(std::vector<TileRankWord>(slab, {UINT32_MAX}), words));
        InstanceBand stale{};
        stale.variantRecipeId = stale.band = 77u;
        ASSERT_NO_FATAL_FAILURE(CreateStorage(std::vector<InstanceBand>(bodies, stale), bands));
        ASSERT_NO_FATAL_FAILURE(CreateStorage(std::vector<TileBinStats>(1), stats));
        const std::vector<CountedLaunchRow> noCounts(4);
        ASSERT_NO_FATAL_FAILURE(CreateStorage(noCounts, prepareCounts, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT));
        ASSERT_NO_FATAL_FAILURE(CreateStorage(noCounts, scatterCounts, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT));
        Storage depthTexels;
        ASSERT_NO_FATAL_FAILURE(CreateStorage(depth, depthTexels));
        VkImage depthImage = VK_NULL_HANDLE;
        VkImageView depthView = VK_NULL_HANDLE;
        ASSERT_NO_FATAL_FAILURE(CreateDepthImage(scene.width, scene.height, depthImage, depthView));

        std::vector<VkBuffer> prepareBindings{bounds.device.buffer, view.device.buffer,  VK_NULL_HANDLE,
                                              recipe.device.buffer, lodBand.device.buffer, order.device.buffer,
                                              words.device.buffer,  bands.device.buffer};
        std::vector<VkBuffer> scatterBindings{bounds.device.buffer, view.device.buffer,  VK_NULL_HANDLE,
                                              order.device.buffer,  words.device.buffer, stats.device.buffer};
        if (prepareWork.parts > 0) {
            ASSERT_EQ(prepareWork.binding, prepareBindings.size());
            prepareBindings.push_back(prepareCounts.device.buffer);
        }
        if (scatterWork.parts > 0) {
            ASSERT_EQ(scatterWork.binding, scatterBindings.size());
            scatterBindings.push_back(scatterCounts.device.buffer);
        }
        Pass prepare, scatter;
        ASSERT_NO_FATAL_FAILURE(CreatePass(prepareSpirv, prepareWork, prepareBindings, depthView, prepare));
        ASSERT_NO_FATAL_FAILURE(CreatePass(scatterSpirv, scatterWork, scatterBindings, depthView, scatter));

        Pass probe;
        Storage visits;
        if (scene.probe) {
            ASSERT_NO_FATAL_FAILURE(CreateStorage(std::vector<std::array<uint32_t, 4>>(64), visits));
            const std::vector<VkBuffer> bindings{view.device.buffer, words.device.buffer,
                                                 order.device.buffer, visits.device.buffer};
            ASSERT_NO_FATAL_FAILURE(CreatePass(ShippedSpirv("CameraCandidateProbe"), {}, bindings, depthView, probe));
        }

        // Exercise the same retirement and pass attribution as the application.
        auto shell = MakeTestDeviceShell(physicalDevice_, logicalDevice_, queue_, queueFamily_);
        struct DetachBorrowedDevice {
            VkDevice& device;
            ~DetachBorrowedDevice() { device = VK_NULL_HANDLE; }
        } detach{shell->device};
        Vixen::RenderGraph::GPUQueryManager queries(shell.get(), 1, 2);
        ASSERT_TRUE(queries.IsTimestampSupported());
        const auto scatterSlot = queries.AllocateQuerySlot("scatter");
        const auto prepareSlot = queries.AllocateQuerySlot("prepare");

        Storage* const written[] = {&order, &words, &bands, &stats, &prepareCounts, &scatterCounts};
        Storage* const all[] = {&bounds, &view, &recipe, &lodBand, &order, &words, &bands, &stats, &prepareCounts, &scatterCounts};
        VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocation.commandPool = commandPool_;
        allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocation.commandBufferCount = 1;
        VkCommandBuffer commands{};
        ASSERT_EQ(vkAllocateCommandBuffers(logicalDevice_, &allocation, &commands), VK_SUCCESS);
        std::vector<double> prepareTimes, scatterTimes;
        for (uint32_t repeat = 0; repeat < repeats; ++repeat) {
            const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            ASSERT_EQ(vkBeginCommandBuffer(commands, &begin), VK_SUCCESS);
            const uint64_t generation = repeat + 1;
            queries.SetTraceFrame(repeat, generation);
            const auto barrier = [&](VkPipelineStageFlags from, VkAccessFlags fromAccess, VkPipelineStageFlags to,
                                     VkAccessFlags toAccess) {
                const VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, fromAccess, toAccess};
                vkCmdPipelineBarrier(commands, from, to, 0, 1, &memory, 0, nullptr, 0, nullptr);
            };
            for (const Storage* storage : all) {
                const VkBufferCopy copy{0, 0, storage->device.bytes};
                vkCmdCopyBuffer(commands, storage->initial.buffer, storage->device.buffer, 1, &copy);
            }
            VkImageMemoryBarrier toCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            toCopy.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toCopy.srcQueueFamilyIndex = toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toCopy.image = depthImage;
            toCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            toCopy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &toCopy);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {scene.width, scene.height, 1};
            vkCmdCopyBufferToImage(commands, depthTexels.initial.buffer, depthImage,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            VkImageMemoryBarrier toRead = toCopy;
            toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toRead.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &toRead);
            barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

            const auto timed = [&](const Pass& pass, const Buffer& counts, uint32_t slot) {
                queries.BeginFrame(commands, 0, slot);
                queries.WriteTimestamp(commands, 0, slot, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                RecordPass(commands, pass, counts, scene.width, scene.height, pieceEdge);
                barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
                queries.WriteTimestamp(commands, 0, slot, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            };
            timed(prepare, prepareCounts.device, prepareSlot);
            timed(scatter, scatterCounts.device, scatterSlot);

            if (scene.probe) {
                if (scene.omitSecondPage) {
                    // Negative control. This fixture has a full first leaf in the
                    // central tile. Remove exactly one page after the real scatter.
                    const auto tile = scene.view.tilesY / 2 * scene.view.tilesX + scene.view.tilesX / 2;
                    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                    vkCmdFillBuffer(commands, words.device.buffer, tile * sizeof(TileRankWord),
                                    sizeof(TileRankWord), ~2u);
                    barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
                }
                RecordPass(commands, probe, {}, 8, 8, 0);
                barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                const VkBufferCopy back{0, 0, visits.device.bytes};
                vkCmdCopyBuffer(commands, visits.device.buffer, visits.result.buffer, 1, &back);
            }
            for (const Storage* storage : written) {
                const VkBufferCopy back{0, 0, storage->device.bytes};
                vkCmdCopyBuffer(commands, storage->device.buffer, storage->result.buffer, 1, &back);
            }
            barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                    VK_ACCESS_HOST_READ_BIT);
            ASSERT_EQ(vkEndCommandBuffer(commands), VK_SUCCESS);
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &commands;
            ASSERT_EQ(vkQueueSubmit(queue_, 1, &submit, VK_NULL_HANDLE), VK_SUCCESS);
            ASSERT_EQ(vkQueueWaitIdle(queue_), VK_SUCCESS);
            ASSERT_TRUE(queries.CollectFrameResults(0));
            const auto prepared = queries.ReadTrace(repeat, generation, "prepare", prepareSlot);
            const auto scattered = queries.ReadTrace(repeat, generation, "scatter", scatterSlot);
            ASSERT_TRUE(prepared);
            ASSERT_TRUE(scattered);
            EXPECT_FALSE(queries.ReadTrace(repeat, generation - 1, "prepare", prepareSlot));
            EXPECT_FALSE(queries.ReadTrace(repeat, generation, "prepare", scatterSlot));
            prepareTimes.push_back(prepared->elapsedNs / 1000.0);
            scatterTimes.push_back(scattered->elapsedNs / 1000.0);
        }
        const auto median = [](std::vector<double>& times) {
            std::sort(times.begin(), times.end());
            return times[times.size() / 2];
        };
        out.prepareMicroseconds = median(prepareTimes);
        out.scatterMicroseconds = median(scatterTimes);
        if (scene.probe) {
            ASSERT_NO_FATAL_FAILURE(ReadResult(visits, out.visits));
        }
        ASSERT_NO_FATAL_FAILURE(ReadResult(order, out.order));
        ASSERT_NO_FATAL_FAILURE(ReadResult(words, out.words));
        ASSERT_NO_FATAL_FAILURE(ReadResult(bands, out.bands));
        ASSERT_NO_FATAL_FAILURE(ReadResult(stats, out.stats));
        ASSERT_NO_FATAL_FAILURE(ReadResult(prepareCounts, out.prepareWork));
        ASSERT_NO_FATAL_FAILURE(ReadResult(scatterCounts, out.scatterWork));
    }

    void RunShipped(const Scene& scene, const std::vector<float>& depth, uint32_t repeats, Outputs& out,
                    uint32_t pieceEdge = 0) {
        Run(scene, depth, ShippedSpirv("TileBinPrepareSystem"), ShippedWork("TileBinPrepareSystem"),
            ShippedSpirv("TileBinScatterSystem"), ShippedWork("TileBinScatterSystem"), repeats, out, pieceEdge);
    }

    std::vector<Pass> passes_;
    std::vector<Buffer> buffers_;
    std::vector<VkImage> images_;
    std::vector<VkDeviceMemory> imageMemory_;
    std::vector<VkImageView> views_;
};

TEST_F(TileBinningDeviceTest, CloseGeometryAtTheTopOfTheScreenHidesNothingElsewhere) {
    std::cout << "[ tile bin ] physical device: '" << selectedDeviceName_ << "'\n";
    Scene scene{512, 256};
    scene.bounds = {
        {0.0f, 0.0f, 50.0f, 2.0f},     // screen centre
        {-12.0f, -8.0f, 60.0f, 3.0f},  // lower left
        {15.0f, 2.0f, 40.0f, 1.0f},    // right
    };
    scene.view = Vixen::RenderGraph::MakeTileBinView(ForwardCamera(scene.width, scene.height), scene.width,
                                                     scene.height, static_cast<int32_t>(scene.bounds.size()));
    const size_t tileCount = static_cast<size_t>(scene.view.tilesX) * scene.view.tilesY;

    // Last frame: something one unit away along the top eight pixel rows, sky below it. None of
    // the bodies reaches the top row of tiles.
    std::vector<float> depth(static_cast<size_t>(scene.width) * scene.height, kSkyDepth);
    std::fill_n(depth.begin(), static_cast<size_t>(scene.width) * 8u, 1.0f);

    const auto mirror = Vixen::RenderGraph::Mirror::RunTileBinMirror(
        scene.view, scene.bounds, static_cast<int>(scene.width), static_cast<int>(scene.height));
    Outputs gpu;
    ASSERT_NO_FATAL_FAILURE(RunShipped(scene, depth, 1, gpu));

    const size_t centreTile = static_cast<size_t>(scene.view.tilesY / 2) * scene.view.tilesX + scene.view.tilesX / 2;
    const uint32_t centreBody = 1u << mirror.ranks[0];
    EXPECT_NE(gpu.words[centreTile].bits & centreBody, 0u)
        << "the body at the screen centre is missing from its tile; only sky lies in front of it";
    size_t different = 0;
    for (size_t tile = 0; tile < tileCount; ++tile) different += gpu.words[tile].bits != mirror.words[tile].bits;
    EXPECT_EQ(different, 0u) << "tiles whose candidates differ from the mirror, of " << tileCount;
}

TEST_F(TileBinningDeviceTest, IndependentCallsRetainParentAndNearPlaneTies) {
    Scene scene = BodyBlock(3, 64, 64);
    scene.hasLadders = false;
    scene.bounds = {{0, 0, 5, 2.5f}, {0, 0, 0, 1}, {0, 0, -2, 1}};
    scene.calls = {
        {-2, 0, 5, 0, .1f, .1f, .1f, 0},
        { 2, 0, 5, 0, .1f, .1f, .1f, 0},
        {0, 0, .0003f, 0, .0005f, .0005f, .0005f, 1},
        {0, 0, -2, 1, 0, 0, 0, 2}};
    Vixen::RenderGraph::SetCameraCallCount(scene.view, 4);
    Outputs gpu;
    ASSERT_NO_FATAL_FAILURE(RunShipped(scene, std::vector<float>(4096, kSkyDepth), 1, gpu));
    ASSERT_EQ(gpu.order[0].instance, 1u);
    EXPECT_EQ(gpu.order[0].depth, 0.f);
    EXPECT_EQ(gpu.order[0].source, 2u);
    EXPECT_EQ(gpu.order[1].source, 0u);
    EXPECT_EQ(gpu.order[2].source, 1u);
    EXPECT_EQ(gpu.order[1].instance, 0u);
    EXPECT_EQ(gpu.order[2].instance, 0u);
    EXPECT_EQ(gpu.stats[0].behindCamera, 1u);
    // The eye is inside call two. Independent child rectangles leave a gap.
    for (int tile = 0; tile < 64; ++tile) {
        const auto actual = Vixen::RenderGraph::Mirror::ReadTile(scene.view, gpu.order, gpu.words, tile);
        ASSERT_FALSE(actual.empty());
        EXPECT_EQ(actual.front(), 1u);
        EXPECT_EQ(actual.size(), (tile / 8 == 3 || tile / 8 == 4) &&
            (tile % 8 == 0 || tile % 8 == 7) ? 2u : 1u) << tile;
    }
}

TEST_F(TileBinningDeviceTest, ProductionCursorOwnsOverlapsOnceAndRejectsOnlyDisjointRays) {
    Scene scene = BodyBlock(2, 64, 64);
    scene.probe = true;
    scene.hasLadders = false;
    scene.bounds = {{0,0,5,4}, {0,0,0,1}};
    scene.calls = {{-1,0,5,0, .2f,.2f,.2f, 0}, {0,0,6,0, .2f,.2f,.2f, 0},
                   {0,0,5,0, .2f,.2f,.2f, 0}, {0,0,0,0, .1f,.1f,.1f, 1}};
    Vixen::RenderGraph::SetCameraCallCount(scene.view, 4);
    Outputs gpu;
    ASSERT_NO_FATAL_FAILURE(RunShipped(scene, std::vector<float>(4096, kSkyDepth), 1, gpu));
    // Parent 1 contains the eye. Parent 0's third call precedes its second.
    ASSERT_EQ(gpu.order.at(0).source, 3u);
    EXPECT_EQ(gpu.order.at(1).source, 0u);
    EXPECT_EQ(gpu.order.at(2).source, 2u);
    EXPECT_EQ(gpu.order.at(3).source, 1u);
    // Probe one ray every 8 pixels. An analytic slab oracle for these boxes:
    // x = -2 at z = 5 gives -1.04, x = -1 gives -0.52, missing both.
    for (int y = -4; y < 4; ++y) {
        for (int x = -4; x < 4; ++x) {
            const bool hit = y == 0 && (x == -2 || x == 0);
            const std::array<uint32_t, 4> expected{hit ? 2u : 1u, 1u, hit ? 0u : 1u, 1u};
            EXPECT_EQ(gpu.visits.at((y+4)*8 + x+4), expected) << x << ", " << y;
        }
    }
}

TEST_F(TileBinningDeviceTest, SubpixelProxyRetainsParentInTheGapBetweenChildren) {
    Scene scene = BodyBlock(1, 64, 64);
    scene.probe = true;
    scene.hasLadders = false;
    scene.bounds = {{0,0,1000,2}};
    scene.calls = {{-1,0,1000,0, .2f,.2f,.2f, 0}, {1,0,1000,0, .2f,.2f,.2f, 0}};
    Vixen::RenderGraph::SetCameraCallCount(scene.view, 2);
    Outputs gpu;
    ASSERT_NO_FATAL_FAILURE(RunShipped(scene, std::vector<float>(4096, kSkyDepth), 1, gpu));
    EXPECT_EQ(gpu.visits.at(36)[0], 1u);
    EXPECT_EQ(gpu.order[0].depth, 998.f);
    EXPECT_EQ(gpu.order[0].halfX, 0.f);
    EXPECT_NE(gpu.order[1].cull, 0);
}

TEST_F(TileBinningDeviceTest, PagesSurvivePixelAndMaskOverflowAndExposePlantedOmissions) {
    using Vixen::RenderGraph::Mirror::ReadTile;
    for (const uint32_t n : {33u, 4097u}) {
        SCOPED_TRACE(n);
        const uint32_t side = n == 33 ? 4 : 128;
        Scene scene = BodyBlock(n, side, side);
        scene.hasLadders = false;
        std::fill(scene.bounds.begin(), scene.bounds.end(), InstanceBound{0, 0, 5, 1});
        scene.probe = true;
        if (n == 33) scene.view.wordCapacity = 1;
        Vixen::RenderGraph::SetCameraCallCount(scene.view, static_cast<int32_t>(n));
        Outputs gpu;
        ASSERT_NO_FATAL_FAILURE(RunShipped(scene, std::vector<float>(side * side, kSkyDepth), 1, gpu));
        const int tiles = scene.view.tilesX * scene.view.tilesY;
        const int leaves = Vixen::RenderGraph::Mirror::MirrorTileWords(scene.view);
        const int last = leaves - 1;
        const int root = leaves + (leaves + 31) / 32;
        const int center = (scene.view.tilesY / 2) * scene.view.tilesX + scene.view.tilesX / 2;
        const auto complete = ReadTile(scene.view, gpu.order, gpu.words, center);
        ASSERT_EQ(complete.size(), n);
        const std::array<uint32_t, 4> expected{n, 0u, n - 1u, n * (n - 1u) / 2u};
        EXPECT_EQ(gpu.visits.at(36), expected);
        for (uint32_t i = 0; i < n; ++i) ASSERT_EQ(complete[i], i);
        EXPECT_EQ(gpu.stats[0].overflowed, 0u);
        EXPECT_EQ(gpu.bands.back().variantRecipeId, 100u + n - 1u);
        if (n == 4097u) {
            ASSERT_EQ(gpu.words.at(center).bits, UINT32_MAX);
            ASSERT_EQ(scene.view.pageSize, 2);
            scene.omitSecondPage = true;
            Outputs damaged;
            ASSERT_NO_FATAL_FAILURE(RunShipped(scene, std::vector<float>(side * side, kSkyDepth), 1, damaged));
            EXPECT_EQ(damaged.visits.at(36)[0], n - 2u);
            EXPECT_EQ(damaged.visits.at(36)[2], n - 1u);
            EXPECT_EQ(damaged.visits.at(36)[3], expected[3] - (2u + 3u));
        }
        for (int word : {last, leaves + last / 32, root}) {
            auto damaged = gpu.words;
            damaged.at(word * tiles + center).bits = 0;
            EXPECT_NE(ReadTile(scene.view, gpu.order, damaged, center), complete);
        }
    }
}

TEST_F(TileBinningDeviceTest, ShadowRangesIncludeTheLastOffscreenBody) {
    // The last caster is behind the camera. Its shadow can still reach a receiver.
    for (uint32_t n : {1u, 13u, 31u, 32u, 191u, 192u, 193u, 255u, 256u, 257u, 2196u, 2197u}) {
        SCOPED_TRACE(n);
        Scene scene = BodyBlock(n, 128, 128);
        scene.hasLadders = false;
        std::fill(scene.bounds.begin(), scene.bounds.end(), InstanceBound{10.f, 1.f, 10.f, 1.f});
        scene.bounds.back() = {0.f, 0.f, -5.f, 2.f};
        Outputs gpu;
        ASSERT_NO_FATAL_FAILURE(RunShipped(scene, std::vector<float>(128 * 128, kSkyDepth), 1, gpu));
        ASSERT_EQ(gpu.bands.size(), n);
        for (const uint32_t span : {4u, 64u}) {
            if (n < 32 && span == 4) continue;
            const uint32_t first = n < 32 || span == 4 ? 0 : (n + 3) / 4;
            const auto& last = gpu.bands.at(first + (n - 1) / span);
            EXPECT_FLOAT_EQ(last.shadowMinX, -2.f);
            EXPECT_FLOAT_EQ(last.shadowMinY, -2.f);
            EXPECT_FLOAT_EQ(last.shadowMinZ, -7.f);
            EXPECT_FLOAT_EQ(last.shadowMaxX, (n - 1) % span == 0 ? 2.f : 11.f);
            EXPECT_FLOAT_EQ(last.shadowMaxY, 2.f);
            EXPECT_FLOAT_EQ(last.shadowMaxZ, (n - 1) % span == 0 ? -3.f : 11.f);
        }
    }
}

TEST_F(TileBinningDeviceTest, OnlyInvocationsWithWorkAreLaunched) {
    for (const uint32_t bodies : {3u, 192u, 2197u}) {
        SCOPED_TRACE(std::to_string(bodies) + " bodies");
        const Scene scene = BodyBlock(bodies);
        const uint32_t pixels = scene.width * scene.height;
        const std::vector<float> depth(pixels, kSkyDepth);
        const auto mirror = Vixen::RenderGraph::Mirror::RunTileBinMirror(
            scene.view, scene.bounds, static_cast<int>(scene.width), static_cast<int>(scene.height));
        Outputs gpu;
        ASSERT_NO_FATAL_FAILURE(RunShipped(scene, depth, 1, gpu));

        // The words Prepare clears, the bodies it ranks, and the lanes Scatter spreads them over.
        const uint32_t tiles = static_cast<uint32_t>(scene.view.tilesX * scene.view.tilesY);
        const uint32_t clearLanes = static_cast<uint32_t>((scene.view.tilesX - 1) * (scene.view.tilesY - 1)) * 64u;
        const uint32_t usedWords = tiles * Vixen::RenderGraph::TileSlabCapacity((bodies + 31u) / 32u);
        const uint32_t lanes = std::clamp(clearLanes / bodies, 1u, 256u);
        EXPECT_EQ(gpu.prepareWork[0].invocations, std::min(clearLanes, usedWords));
        EXPECT_EQ(gpu.prepareWork[1].invocations, bodies);
        EXPECT_EQ(gpu.scatterWork[0].invocations, bodies * lanes);

        size_t wrongRanks = 0;
        for (size_t i = 0; i < bodies; ++i)
            wrongRanks += gpu.order[i].source != mirror.order[i].source || gpu.order[i].instance != mirror.order[i].instance;
        EXPECT_EQ(wrongRanks, 0u) << "ranks that differ from the mirror";
        size_t wrongWords = 0;
        for (size_t word = 0; word < mirror.words.size(); ++word)
            wrongWords += gpu.words[word].bits != mirror.words[word].bits;
        EXPECT_EQ(wrongWords, 0u) << "tile words that differ from the mirror, of " << mirror.words.size();
    }
}

TEST_F(TileBinningDeviceTest, APassCutIntoPiecesWritesTheSameBytes) {
    for (const uint32_t bodies : {3u, 192u, 2197u}) {
        SCOPED_TRACE(std::to_string(bodies) + " bodies");
        // 1000 is not a multiple of the 64 invocations in a workgroup: 15.6 groups, so 16 a row.
        const Scene scene = BodyBlock(bodies, 1000, 600);
        const std::vector<float> depth(static_cast<size_t>(scene.width) * scene.height, kSkyDepth);
        Outputs whole, pieces;
        ASSERT_NO_FATAL_FAILURE(RunShipped(scene, depth, 1, whole));
        ASSERT_NO_FATAL_FAILURE(RunShipped(scene, depth, 1, pieces, 7));
        EXPECT_NE(whole.prepareWork[0].invocations % (16u * 64u), 0u) << "the count should end inside a row";
        EXPECT_EQ(DifferentBytes(whole.prepareWork, pieces.prepareWork), 0u) << "counts of Prepare";
        EXPECT_EQ(DifferentBytes(whole.scatterWork, pieces.scatterWork), 0u) << "counts of Scatter";
        EXPECT_GT(whole.stats[0].listed, 0u) << "an empty screen would compare nothing";
        EXPECT_EQ(DifferentBytes(whole.order, pieces.order), 0u) << "order";
        EXPECT_EQ(DifferentBytes(whole.words, pieces.words), 0u) << "words";
        EXPECT_EQ(DifferentBytes(whole.bands, pieces.bands), 0u) << "bands";
        EXPECT_EQ(DifferentBytes(whole.stats, pieces.stats), 0u) << "stats";
    }
}

// The stage itself chooses: launched by count while its measured cost fits one command, cut into tiles
// of the full grid when the cost is over the budget.
TEST_F(TileBinningDeviceTest, AStageOverItsTimeBudgetIsCutIntoTiles) {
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

        const std::string spirv = TILE_BIN_SPV_DIR "/CountedLaunchProbe.spv";
        GpuSystemWork work;
        work.parts = 1;
        work.partPushOffset = 8;
        Pass pass;
        ASSERT_NO_FATAL_FAILURE(CreatePass(spirv, work, {counts.buffer, ran.buffer, marks.buffer}, VK_NULL_HANDLE, pass));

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
        EXPECT_EQ(DifferentBytes(expected, read(marks)), 0u) << "each item is worked on once";
    }
}

TEST_F(TileBinningDeviceTest, WholeExtentShadersWriteTheSameBytes) {
    const char* directory = std::getenv("VIXEN_WHOLE_EXTENT_SPV_DIR");
    if (!directory || !*directory) GTEST_SKIP() << "VIXEN_WHOLE_EXTENT_SPV_DIR names no earlier build of the shaders";
    const std::string earlier(directory);
    std::cout << "[ tile bin ] physical device: '" << selectedDeviceName_ << "'\n";
    for (const uint32_t bodies : {3u, 192u, 2197u}) {
        SCOPED_TRACE(std::to_string(bodies) + " bodies");
        const Scene scene = BodyBlock(bodies);
        const std::vector<float> depth(static_cast<size_t>(scene.width) * scene.height, kSkyDepth);
        Outputs before, after;
        ASSERT_NO_FATAL_FAILURE(Run(scene, depth, earlier + "/TileBinPrepareSystem.spv", {},
                                    earlier + "/TileBinScatterSystem.spv", {}, 31, before));
        ASSERT_NO_FATAL_FAILURE(RunShipped(scene, depth, 31, after));
        EXPECT_EQ(DifferentBytes(before.order, after.order), 0u) << "order";
        EXPECT_EQ(DifferentBytes(before.words, after.words), 0u) << "words";
        EXPECT_EQ(DifferentBytes(before.bands, after.bands), 0u) << "bands";
        EXPECT_EQ(DifferentBytes(before.stats, after.stats), 0u) << "stats";
        const auto launched = [](const std::vector<CountedLaunchRow>& work) {
            uint64_t total = 0;
            for (const CountedLaunchRow& row : work) total += row.invocations;
            return total;
        };
        std::cout << "[ tile bin ] bodies=" << bodies << " listed=" << after.stats[0].listed
                  << " prepare: launches " << scene.width * scene.height << " -> " << launched(after.prepareWork)
                  << ", us " << before.prepareMicroseconds << " -> " << after.prepareMicroseconds
                  << " | scatter: launches " << scene.width * scene.height << " -> " << launched(after.scatterWork)
                  << ", us " << before.scatterMicroseconds << " -> " << after.scatterMicroseconds << "\n";
    }
}
