#include "Nodes/BootCompiler.h"
#include "VulkanGraphApplication.h"
#include "Recipe/RecipeIngest.h"
#include "MainCacher.h"
#include "Recipe/RecipeServices.h"            // R841: kernel-owned recipe analysis/GPU services
#include "RecipeContentCacher.h"
#include "Nodes/BodyOctreeSceneNode.h"
#include "Nodes/CameraNode.h"
#include "Nodes/DeviceNode.h"
#include "Nodes/LightingConfigNode.h"
#include "Nodes/StorageBufferNode.h"
#include "Nodes/FrameSyncNode.h"
#include "Nodes/ReservoirConfigNode.h"
#include "Nodes/LightTreeBufferNode.h"
#include "Generated/ReservoirRecord.g.h"
#include "Generated/RenderSystemProviderTable.h"
#include "LightTree.h"
#include "Nodes/ShaderLibraryNode.h"
#include "Nodes/ComputePipelineNode.h"
#include "Nodes/CommandPoolNode.h"
#include "Recipe/UberShaderSplice.h"
#include "ShaderCompiler.h"
#include "Data/Nodes/RenderTargetNodeConfig.h"
#include "Data/Nodes/SceneRadianceNodeConfig.h"
#include "ShaderBundleBuilder.h"
#include "ComputePipelineCacher.h"
#include "DescriptorSetLayoutCacher.h"
#include "Hash.h"
#include "Core/ShaderSourceDir.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <sstream>
#include <typeindex>


void VulkanGraphApplication::RunGeneratedRenderSystemDispatchPreTick() {
    if (!renderGraph) {
        if (mainLogger) VIXEN_LOG_ERROR(mainLogger, "[R877] generated render-system PreTick skipped: render graph is null");
        return;
    }
    if (!renderSystemDispatch_.IsValid()) {
        if (mainLogger) VIXEN_LOG_ERROR(mainLogger, "[R877] generated render-system PreTick skipped: dispatch node handle is invalid");
        return;
    }

    auto* targetNode = renderGraph->GetInstanceByName("compute_render_target");
    auto* targetWidth = targetNode
        ? targetNode->GetOutput(RenderTargetNodeConfig::WIDTH_OUT_Slot::index, 0) : nullptr;
    auto* targetHeight = targetNode
        ? targetNode->GetOutput(RenderTargetNodeConfig::HEIGHT_OUT_Slot::index, 0) : nullptr;
    if (!targetWidth || !targetHeight) return;
    const uint32_t width = targetWidth->GetHandle<uint32_t>();
    const uint32_t height = targetHeight->GetHandle<uint32_t>();
    if (!width || !height) return;

    auto* bodyScene = static_cast<BodyOctreeSceneNode*>(
        renderGraph->GetInstanceByName("body_octree_scene"));
    auto* hitRecordNode = static_cast<StorageBufferNode*>(
        renderGraph->GetInstanceByName("hit_record_buffer"));
    auto* lightingNode = renderGraph->GetInstanceByName("lighting_config");
    auto* lightingConfig = static_cast<LightingConfigNode*>(lightingNode);
    auto* radianceNode = renderGraph->GetInstanceByName("scene_radiance");
    auto* dispatchNode = static_cast<ComputeStageNode*>(
        renderGraph->GetInstance(renderSystemDispatch_));
    auto* deviceInst = static_cast<DeviceNode*>(renderGraph->GetInstanceByName("main_device"));
    if (!bodyScene || !hitRecordNode || !lightingConfig || !radianceNode || !dispatchNode ||
        !deviceInst || !deviceInst->GetVulkanDevice()) {
        throw std::runtime_error("[R796] generated render-system provider resource is missing");
    }
    auto* device = deviceInst->GetVulkanDevice();

    const auto* frameSync = static_cast<FrameSyncNode*>(
        renderGraph->GetInstanceByName("frame_sync"));
    const uint32_t frameIndex = frameSync
        ? frameSync->GetCurrentFrameIndex() % FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT : 0u;

    if (!renderSystemPipelineReady_) {
        std::filesystem::path shaderPath;
#ifdef VIXEN_SHADER_SOURCE_DIR
        shaderPath = std::filesystem::path(Vixen::RenderGraph::ResolveShaderSourceDir(VIXEN_SHADER_SOURCE_DIR)) /
                     "Generated" / "RenderSystems.glsl";
#else
        for (const auto& candidate : {std::filesystem::path("shaders/Generated/RenderSystems.glsl"),
                                      std::filesystem::path("../shaders/Generated/RenderSystems.glsl")}) {
            if (std::filesystem::exists(candidate)) { shaderPath = candidate; break; }
        }
#endif
        std::ifstream shaderFile(shaderPath);
        std::ostringstream shaderText;
        shaderText << shaderFile.rdbuf();
        if (!shaderFile || shaderText.str().empty()) {
            throw std::runtime_error("[R796] generated render-system shader is unavailable: " + shaderPath.string());
        }
        std::string generatedShaderSource = shaderText.str();
        ShaderManagement::CompilationOptions options;
        options.validateSpirv = false;
        ShaderManagement::ShaderBundleBuilder builder;
        builder.SetProgramName("GeneratedRenderSystems")
               .SetPipelineType(ShaderManagement::PipelineTypeConstraint::Compute)
               .AddStage(ShaderManagement::ShaderStage::Compute, generatedShaderSource, "main", options);
        const auto buildResult = Vixen::RenderGraph::BootCompiler::run([&]{return builder.Build();});
        if (!buildResult.success || !buildResult.bundle) {
            throw std::runtime_error("[R796] generated render-system shader build failed: " +
                                     buildResult.errorMessage);
        }
        const auto& spirv = buildResult.bundle->GetSpirv(ShaderManagement::ShaderStage::Compute);
        if (spirv.empty()) {
            throw std::runtime_error("[R796] generated render-system shader produced empty SPIR-V");
        }
        VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        moduleInfo.codeSize = spirv.size() * sizeof(uint32_t);
        moduleInfo.pCode = spirv.data();
        VkShaderModule shaderModule = VK_NULL_HANDLE;
        if (vkCreateShaderModule(device->device, &moduleInfo, nullptr, &shaderModule) != VK_SUCCESS) {
            throw std::runtime_error("[R796] vkCreateShaderModule failed for generated render systems");
        }
        const VkDescriptorSetLayout setLayout =
            CashSystem::BuildDescriptorSetLayoutFromReflection(device, *buildResult.bundle, 0);
        const auto pushRanges = CashSystem::ExtractPushConstantsFromReflection(*buildResult.bundle);
        const uint32_t frameSetCount = FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;
        const auto poolSizes = CashSystem::CalculateDescriptorPoolSizes(*buildResult.bundle, 0, frameSetCount);
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = frameSetCount;
        poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
        poolInfo.pPoolSizes = poolSizes.data();
        VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
        if (vkCreateDescriptorPool(device->device, &poolInfo, nullptr, &descriptorPool) != VK_SUCCESS) {
            vkDestroyDescriptorSetLayout(device->device, setLayout, nullptr);
            vkDestroyShaderModule(device->device, shaderModule, nullptr);
            throw std::runtime_error("[R796] vkCreateDescriptorPool failed for generated render systems");
        }
        VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = frameSetCount;
        std::vector<VkDescriptorSetLayout> setLayouts(frameSetCount, setLayout);
        allocInfo.pSetLayouts = setLayouts.data();
        std::vector<VkDescriptorSet> descriptorSets(frameSetCount, VK_NULL_HANDLE);
        if (vkAllocateDescriptorSets(device->device, &allocInfo, descriptorSets.data()) != VK_SUCCESS) {
            vkDestroyDescriptorPool(device->device, descriptorPool, nullptr);
            vkDestroyDescriptorSetLayout(device->device, setLayout, nullptr);
            vkDestroyShaderModule(device->device, shaderModule, nullptr);
            throw std::runtime_error("[R796] vkAllocateDescriptorSets failed for generated render systems");
        }

        auto& mainCacher = renderGraph->GetMainCacher();
        if (!mainCacher.IsRegistered(typeid(CashSystem::ComputePipelineWrapper))) {
            mainCacher.RegisterCacher<CashSystem::ComputePipelineCacher,
                                      CashSystem::ComputePipelineWrapper,
                                      CashSystem::ComputePipelineCreateParams>(
                typeid(CashSystem::ComputePipelineWrapper), "ComputePipeline", true);
        }
        auto* computeCacher = mainCacher.GetCacher<CashSystem::ComputePipelineCacher,
                                                   CashSystem::ComputePipelineWrapper,
                                                   CashSystem::ComputePipelineCreateParams>(
            typeid(CashSystem::ComputePipelineWrapper), device);
        if (!computeCacher) {
            vkDestroyDescriptorPool(device->device, descriptorPool, nullptr);
            vkDestroyDescriptorSetLayout(device->device, setLayout, nullptr);
            vkDestroyShaderModule(device->device, shaderModule, nullptr);
            throw std::runtime_error("[R796] ComputePipelineCacher unavailable for generated render systems");
        }

        CashSystem::ComputePipelineCreateParams pipelineParams;
        pipelineParams.shaderModule = shaderModule;
        pipelineParams.entryPoint = "main";
        pipelineParams.descriptorSetLayout = setLayout;
        pipelineParams.pushConstantRanges = pushRanges;
        pipelineParams.shaderKey = "GeneratedRenderSystems:" +
            ShaderManagement::ComputeSHA256HexFromUint32Vec(spirv);
        pipelineParams.layoutKey = "GeneratedRenderSystemsLayout";
        pipelineParams.workgroupSizeX = 64;
        pipelineParams.workgroupSizeY = 1;
        pipelineParams.workgroupSizeZ = 1;
        const auto pipelineWrapper = computeCacher->GetOrCreate(pipelineParams);
        if (!pipelineWrapper || pipelineWrapper->pipeline == VK_NULL_HANDLE ||
            !pipelineWrapper->pipelineLayoutWrapper) {
            vkDestroyDescriptorPool(device->device, descriptorPool, nullptr);
            vkDestroyDescriptorSetLayout(device->device, setLayout, nullptr);
            vkDestroyShaderModule(device->device, shaderModule, nullptr);
            throw std::runtime_error("[R796] generated render-system pipeline creation failed");
        }

        const auto* hitProvider = yeroket::render::RenderSystemProviderTable::Find("HitRecords");
        const auto* profileProvider = yeroket::render::RenderSystemProviderTable::Find("CelProfile");
        const auto* lightProvider = yeroket::render::RenderSystemProviderTable::Find("Lights");
        const auto* uvProvider = yeroket::render::RenderSystemProviderTable::Find("Uv");
        const auto* radianceProvider = yeroket::render::RenderSystemProviderTable::Find("Radiance");
        if (!hitProvider || !profileProvider || !lightProvider || !uvProvider || !radianceProvider) {
            throw std::runtime_error("[R796] generated render-system provider table is incomplete");
        }
        std::vector<VkDescriptorBufferInfo> bufferInfos(frameSetCount * 4u);
        std::vector<VkDescriptorImageInfo> imageInfos(frameSetCount);
        std::vector<VkWriteDescriptorSet> writes(frameSetCount * 5u);
        for (uint32_t frameSlot = 0; frameSlot < frameSetCount; ++frameSlot) {
            const auto* imageResource = radianceNode->GetOutput(
                SceneRadianceNodeConfig::CURRENT_HISTORY_IMAGE_VIEW.index, 0);
            const VkBuffer lightingBuffer = lightingConfig->GetRenderSystemProviderBuffer(frameSlot);
            const VkImageView radianceView = imageResource
                ? imageResource->GetHandle<VkImageView>() : VK_NULL_HANDLE;
            const VkBuffer hitBuffer = hitRecordNode->GetBufferHandle(frameSlot);
            if (!lightingBuffer || !radianceView || !hitBuffer) {
                throw std::runtime_error("[R796] generated render-system provider resource handle is unavailable at frame slot " +
                                         std::to_string(frameSlot));
            }
            const VkBuffer buffers[4] = {hitBuffer, lightingBuffer, lightingBuffer, lightingBuffer};
            const VkDeviceSize offsets[4] = {
                0u, LightingConfigNode::RenderSystemProviderOffset(),
                LightingConfigNode::RenderSystemProviderLightsOffset(),
                LightingConfigNode::RenderSystemProviderUvOffset()};
            const VkDeviceSize ranges[4] = {
                VK_WHOLE_SIZE, sizeof(yeroket::render::CelProfile),
                sizeof(yeroket::render::LightGpuFacet) * yeroket::render::RENDER_LIGHTS_CAPACITY,
                sizeof(yeroket::render::Uv)};
            const uint32_t bindings[4] = {hitProvider->binding, profileProvider->binding,
                                          lightProvider->binding, uvProvider->binding};
            for (uint32_t row = 0; row < 4u; ++row) {
                const size_t writeIndex = static_cast<size_t>(frameSlot) * 5u + row;
                bufferInfos[static_cast<size_t>(frameSlot) * 4u + row] =
                    {buffers[row], offsets[row], ranges[row]};
                writes[writeIndex].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[writeIndex].dstSet = descriptorSets[frameSlot];
                writes[writeIndex].dstBinding = bindings[row];
                writes[writeIndex].descriptorCount = 1;
                writes[writeIndex].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                writes[writeIndex].pBufferInfo = &bufferInfos[static_cast<size_t>(frameSlot) * 4u + row];
            }
            imageInfos[frameSlot] = {VK_NULL_HANDLE, radianceView, VK_IMAGE_LAYOUT_GENERAL};
            const size_t imageWrite = static_cast<size_t>(frameSlot) * 5u + 4u;
            writes[imageWrite].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[imageWrite].dstSet = descriptorSets[frameSlot];
            writes[imageWrite].dstBinding = radianceProvider->binding;
            writes[imageWrite].descriptorCount = 1;
            writes[imageWrite].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[imageWrite].pImageInfo = &imageInfos[frameSlot];
        }
        vkUpdateDescriptorSets(device->device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

        renderSystemPipeline_.shaderModule = shaderModule;
        renderSystemPipeline_.descriptorSetLayout = setLayout;
        renderSystemPipeline_.descriptorPool = descriptorPool;
        renderSystemPipeline_.descriptorSet = descriptorSets[0];
        renderSystemPipeline_.descriptorSets = std::move(descriptorSets);
        renderSystemPipeline_.pipelineLayout = pipelineWrapper->pipelineLayoutWrapper->layout;
        renderSystemPipeline_.pipeline = pipelineWrapper->pipeline;
        renderSystemPipeline_.pushSize = 0;
        for (const auto& range : pushRanges) {
            renderSystemPipeline_.pushSize = std::max(renderSystemPipeline_.pushSize,
                                                       range.offset + range.size);
        }
        if (renderSystemPipeline_.pushSize < 48u) {
            throw std::runtime_error("[R796] generated render-system push contract has no systemIndex/extent");
        }
        renderSystemPipelineReady_ = true;
        if (mainLogger) {
            VIXEN_LOG_INFO(mainLogger, "[R877] generated render-system pipeline bound by plan fingerprint " +
                             std::string(yeroket::render::kRenderBindingPlanFingerprint));
        }
    }

    const auto* currentRadiance = radianceNode->GetOutput(
        SceneRadianceNodeConfig::CURRENT_HISTORY_IMAGE_VIEW.index, 0);
    const VkImageView currentRadianceView = currentRadiance
        ? currentRadiance->GetHandle<VkImageView>() : VK_NULL_HANDLE;
    const auto* radianceProvider = yeroket::render::RenderSystemProviderTable::Find("Radiance");
    if (!currentRadianceView || !radianceProvider) {
        throw std::runtime_error("[R796] generated render-system Radiance provider is not published");
    }
    VkDescriptorImageInfo currentRadianceInfo{VK_NULL_HANDLE, currentRadianceView, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet currentRadianceWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    currentRadianceWrite.dstSet = renderSystemPipeline_.DescriptorSetForFrame(frameIndex);
    currentRadianceWrite.dstBinding = radianceProvider->binding;
    currentRadianceWrite.descriptorCount = 1;
    currentRadianceWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    currentRadianceWrite.pImageInfo = &currentRadianceInfo;
    vkUpdateDescriptorSets(device->device, 1, &currentRadianceWrite, 0, nullptr);

    const uint32_t systemIndex = lightingNode->GetParameterValue<uint32_t>(
        LightingConfigNodeConfig::PARAM_DEFAULT_RENDER_JOB,
        static_cast<uint32_t>(yeroket::render::RenderSystemId::CORE_SHADE_CEL));
    if (systemIndex >= static_cast<uint32_t>(yeroket::render::RenderSystemId::Count)) {
        throw std::runtime_error("[R796] lighting profile selected an unknown render-system catalogue index: " +
                                 std::to_string(systemIndex));
    }
    std::vector<uint32_t> recipeIds;
    for (const auto& instance : bodyScene->GetInstances()) {
        if (std::find(recipeIds.begin(), recipeIds.end(), instance.material.recipeId) == recipeIds.end()) {
            recipeIds.push_back(instance.material.recipeId);
        }
    }
    std::sort(recipeIds.begin(), recipeIds.end());
    if (recipeIds.empty()) return;

    if (auto* cameraInst = static_cast<CameraNode*>(renderGraph->GetInstance(cameraNode_))) {
        const CameraData& camera = cameraInst->GetCurrentCameraData();
        generatedRenderSystemCameraPosition_ = camera.cameraPos;
        generatedRenderSystemCameraDirection_ = camera.cameraDir;
    }

    generatedRenderSystemRecipeIds_ = std::move(recipeIds);
    generatedRenderSystemIndex_ = systemIndex;
    generatedRenderSystemWidth_ = width;
    generatedRenderSystemHeight_ = height;
}

std::string VulkanGraphApplication::RecordGeneratedRenderSystemDispatch(
    VkCommandBuffer commandBuffer, uint32_t frameIndex,
    VkImageView outputView, VkImage outputImage) {
    if (!renderSystemPipelineReady_ || renderSystemPipeline_.pipeline == VK_NULL_HANDLE ||
        renderSystemPipeline_.pipelineLayout == VK_NULL_HANDLE) {
        // The editor can dirty the graph between Prepare and the first render. In that
        // frame PreTick has no published target extent yet, so it cannot initialize the
        // generated pipeline. Let the graph finish recompiling; the next PreTick publishes
        // the pipeline and this external recorder will dispatch normally.
        return {};
    }
    if (generatedRenderSystemRecipeIds_.empty() || generatedRenderSystemWidth_ == 0 ||
        generatedRenderSystemHeight_ == 0) {
        return {};
    }
    auto* deviceInst = static_cast<DeviceNode*>(renderGraph->GetInstanceByName("main_device"));
    auto* device = deviceInst ? deviceInst->GetVulkanDevice() : nullptr;
    const auto* radianceProvider = yeroket::render::RenderSystemProviderTable::Find("Radiance");
    if (!device || !outputView || !outputImage || !radianceProvider) {
        return "generated render-system output target is unavailable at record time";
    }
    auto* hitRecordNode = static_cast<StorageBufferNode*>(
        renderGraph->GetInstanceByName("hit_record_buffer"));
    const VkBuffer hitRecordBuffer = hitRecordNode
        ? hitRecordNode->GetBufferHandle(frameIndex) : VK_NULL_HANDLE;
    if (!hitRecordBuffer) return "generated render-system hit-record buffer is unavailable";
    VkDescriptorImageInfo outputInfo{VK_NULL_HANDLE, outputView, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet outputWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    outputWrite.dstSet = renderSystemPipeline_.DescriptorSetForFrame(frameIndex);
    outputWrite.dstBinding = radianceProvider->binding;
    outputWrite.descriptorCount = 1;
    outputWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    outputWrite.pImageInfo = &outputInfo;
    vkUpdateDescriptorSets(device->device, 1, &outputWrite, 0, nullptr);

    VkBufferMemoryBarrier2 hitRecordBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    hitRecordBarrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    hitRecordBarrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    hitRecordBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    hitRecordBarrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    hitRecordBarrier.buffer = hitRecordBuffer;
    hitRecordBarrier.offset = 0;
    hitRecordBarrier.size = VK_WHOLE_SIZE;
    VkDependencyInfo hitRecordDependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    hitRecordDependency.bufferMemoryBarrierCount = 1;
    hitRecordDependency.pBufferMemoryBarriers = &hitRecordBarrier;
    vkCmdPipelineBarrier2(commandBuffer, &hitRecordDependency);

    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, renderSystemPipeline_.pipeline);
    const VkDescriptorSet descriptorSet = renderSystemPipeline_.DescriptorSetForFrame(frameIndex);
    vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                            renderSystemPipeline_.pipelineLayout, 0, 1, &descriptorSet, 0, nullptr);
    struct RenderSystemPushCpu {
        uint32_t systemIndex;
        uint32_t _pad0;
        glm::uvec2 extent;
        uint32_t frame;
        uint32_t _pad1[3];
        yeroket::render::Camera camera;
    };
    static_assert(offsetof(RenderSystemPushCpu, systemIndex) == 0);
    static_assert(offsetof(RenderSystemPushCpu, extent) == 8);
    static_assert(offsetof(RenderSystemPushCpu, frame) == 16);
    static_assert(offsetof(RenderSystemPushCpu, camera) == 32);
    static_assert(sizeof(RenderSystemPushCpu) == 64, "generated render-system push layout");
    RenderSystemPushCpu push{};
    push.systemIndex = generatedRenderSystemIndex_;
    push.extent = {generatedRenderSystemWidth_, generatedRenderSystemHeight_};
    push.frame = frameIndex;
    push.camera.position = {generatedRenderSystemCameraPosition_.x,
                            generatedRenderSystemCameraPosition_.y,
                            generatedRenderSystemCameraPosition_.z};
    push.camera.direction = {generatedRenderSystemCameraDirection_.x,
                             generatedRenderSystemCameraDirection_.y,
                             generatedRenderSystemCameraDirection_.z};
    vkCmdPushConstants(commandBuffer, renderSystemPipeline_.pipelineLayout,
                       VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    // RenderSystems.glsl uses a 64x1 local size and derives the linear hit index
    // from both invocation coordinates.  Preserve the image's two-dimensional
    // dispatch shape so every row receives a generated shade invocation.
    const uint32_t groupsX = (generatedRenderSystemWidth_ + 63u) / 64u;
    for (size_t bucket = 0; bucket < generatedRenderSystemRecipeIds_.size(); ++bucket) {
        vkCmdDispatch(commandBuffer, groupsX, generatedRenderSystemHeight_, 1);
    }
    VkImageMemoryBarrier2 radianceBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    radianceBarrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    radianceBarrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    radianceBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    radianceBarrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                                    VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    radianceBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    radianceBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    radianceBarrier.image = outputImage;
    radianceBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo radianceDependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    radianceDependency.imageMemoryBarrierCount = 1;
    radianceDependency.pImageMemoryBarriers = &radianceBarrier;
    vkCmdPipelineBarrier2(commandBuffer, &radianceDependency);
    return {};
}



namespace {

// Mirrors this file's own kResidencyBoundingRadius (anonymous namespace further down); an
// authored-bound-free procedural recipe gets the same "reasonable default sphere" the Stored
// path uses. If that constant changes, update this one to match.
constexpr float kDefaultProceduralBoundRadius = 24.0f;

// Test switch (R892.23 witness; nothing selects a shell per instance yet): VIXEN_RECIPE_FORCE_SHELL_LEVEL=n
// renders every recipe that has at least n derived shells from its shell n (1 = finest) instead of
// its own tape. 0, unset or unparsable: off.
std::uint32_t ForcedShellLevel() {
    const char* text = std::getenv("VIXEN_RECIPE_FORCE_SHELL_LEVEL");
    if (text == nullptr) return 0u;
    char* end = nullptr;
    const unsigned long level = std::strtoul(text, &end, 10);
    return end != text && *end == '\0' && level <= 8ul ? static_cast<std::uint32_t>(level) : 0u;
}

// M6 Task 13: the kernel recipe analysis service finalizes the bound (authored, derived or engine
// default) and derives the coarse occupancy grid from that bound. A program the service cannot
// prove leaves occupancyGridDim==0 (the splice emits a gridDim=0u case; the shader skips the
// occupancy fast-path for it).
Vixen::SVO::Recipe::RecipeRegistrationAnalysis AnalyzeEntry(Vixen::SVO::RecipeRegistry::RecipeEntry& entry,
                                                             bool lodShells = false) {
    Vixen::SVO::Recipe::RecipeRegistrationOptions options = Vixen::SVO::Recipe::RegistrationOptionsFor(entry, lodShells);
    auto analysis = Vixen::SVO::Recipe::AnalyzeRecipeRegistration(
        entry, kDefaultProceduralBoundRadius, /*defaultStepRelaxation=*/0.9f, 64u, 16u, options);
    const std::uint32_t forced = ForcedShellLevel();
    if (forced != 0u) {
        for (std::size_t level = 0; level < entry.derivedShells.size(); ++level)
            std::printf("[RECIPE_SHELL] level=%zu records=%zu of %zu certified_error=%.9g bound_radius=%.9g rules=%u certificate=%u tolerance_scale=%.3g%s\n",
                        level + 1, entry.derivedShells[level].bytecode.size(), entry.bytecode.size(),
                        static_cast<double>(entry.derivedShells[level].certifiedError),
                        static_cast<double>(entry.derivedShellBoundRadius), entry.derivedShells[level].rules,
                        entry.derivedShells[level].certificate,
                        static_cast<double>(entry.derivedShells[level].toleranceScale), level + 1 == forced ? " FORCED" : "");
        if (entry.derivedShells.empty()) std::printf("[RECIPE_SHELL] none (records=%zu)\n", entry.bytecode.size());
        std::fflush(stdout);
    }
    if (forced != 0u && forced <= entry.derivedShells.size()) {
        // The shell is a recipe of its own: analyse it as one (bound and grid of the shell's tape),
        // and keep the derived data of the recipe it stands for.
        auto shells = std::move(entry.derivedShells);
        const float shellBoundRadius = entry.derivedShellBoundRadius;
        entry.bytecode = shells[forced - 1u].bytecode;
        entry.planProgram.clear();  // the shell already holds the copies
        options.shells = false;
        analysis = Vixen::SVO::Recipe::AnalyzeRecipeRegistration(
            entry, kDefaultProceduralBoundRadius, /*defaultStepRelaxation=*/0.9f, 64u, 16u, options);
        entry.derivedShells = std::move(shells);
        entry.derivedShellBoundRadius = shellBoundRadius;
    }
    return analysis;
}

// Keep recent immutable analysis outputs on the owning edit worker.
// Key only closed, ordinary geometry. Shells, paths and glyphs use the
// full registration service. Never carry material or placement state.
void AnalyzeEdit(Vixen::SVO::RecipeRegistry::RecipeEntry& row, bool lodShells) {
    using Entry=Vixen::SVO::RecipeRegistry::RecipeEntry;
    if (lodShells || !row.glyphBakedRows.empty() || !row.glyphInstances.empty() || !row.pathInstances.empty() ||
        !row.planProgram.empty() || !row.blocks.empty() || ForcedShellLevel()) {
        (void)AnalyzeEntry(row, lodShells);
        return;
    }
    std::string key;
    auto add=[&](auto values) {
        auto bytes=std::as_bytes(values);
        key.append(std::to_string(bytes.size())).push_back(':');
        if (!bytes.empty()) key.append(reinterpret_cast<const char*>(bytes.data()),bytes.size());
    };
    add(std::span(row.bytecode));
    add(std::span(row.parameterValues));
    add(std::span(&row.boundCenter,1));
    add(std::span(&row.boundRadius,1));
    add(std::span(&row.stepRelaxation,1));
    struct Analysis {
        std::string input;
        glm::vec3 center,low;
        float radius,relaxation,pitch;
        uint32_t dim;
        std::vector<float> values;
    };
    thread_local std::vector<Analysis> recent;
    for (auto& hit:recent) if (hit.input==key) {
        row.boundCenter=hit.center;
        row.boundRadius=hit.radius;
        row.stepRelaxation=hit.relaxation;
        row.occupancyGridAabbMin=hit.low;
        row.occupancyGridCellSize=hit.pitch;
        row.occupancyGridDim=hit.dim;
        row.occupancyGridValues=hit.values;
        row.derivedShells.clear();
        row.derivedShellBoundRadius=0;
        return;
    }
    auto result=AnalyzeEntry(row);
    if (result.status==YK_RECIPE_ANALYSIS_UNAVAILABLE || !row.derivedShells.empty()) return;
    if (recent.size()==8) recent.erase(recent.begin());
    recent.push_back({std::move(key),row.boundCenter,row.occupancyGridAabbMin,row.boundRadius,
        row.stepRelaxation,row.occupancyGridCellSize,row.occupancyGridDim,row.occupancyGridValues});
}

}  // namespace

void VulkanGraphApplication::RegisterRecipeContent(
    uint32_t recipeId, const Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    // Recipe Pipeline Cache Inc1 Task 4: RecipeRegistry (SVO) must not link CashSystem, so this is
    // the lowest layer that can populate the content-hash cache.
    auto& mainCacher = renderGraph->GetMainCacher();
    const auto cacherType = std::type_index(typeid(CashSystem::RecipeFamilyRecord));
    if (!mainCacher.IsRegistered(cacherType)) {
        mainCacher.RegisterCacher<
            CashSystem::RecipeContentCacher,
            CashSystem::RecipeFamilyRecord,
            CashSystem::RecipeContentCacheCreateInfo
        >(cacherType, "RecipeContent", /*isDeviceDependent=*/false);
    }
    auto* recipeCacher = mainCacher.GetCacher<
        CashSystem::RecipeContentCacher,
        CashSystem::RecipeFamilyRecord,
        CashSystem::RecipeContentCacheCreateInfo
    >(cacherType);
    if (recipeCacher) {
        const auto contentProgram = Vixen::SVO::Recipe::DrawnProgram(entry);
        recipeCacher->RegisterRecipe(recipeId, contentProgram, entry.pathInstances);
    } else if (mainLogger) {
        VIXEN_LOG_WARNING(mainLogger, "[VulkanGraphApplication::RegisterRecipeContent] recipeId=" +
                            std::to_string(recipeId) + " failed to get RecipeContentCacher — cache not populated");
    }
}

Vixen::SVO::RecipeRegistry::RegisterResult VulkanGraphApplication::SubmitRecipeMutation(
    uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry, bool replace) {
    // Track every dirty id until a complete product publishes. An edit
    // superseding an in-flight build carries forward the other dirty rows.
    auto result=recipeEdits_.Submit(proceduralRecipes_,recipeId,entry,replace);
    if (result==Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
        // A host can tick between submitting another row and requesting its
        // recompile. Do not let the previous snapshot consume newer drafts.
        if (proceduralSwapPending_ && !recompileAfterAnalysis_) {
            ++recipeRequest_;
            recipePrograms_.Discard();
            pendingRecipeRegistry_.reset();
            recompileAfterAnalysis_ = true;
        }
        RegisterRecipeContent(recipeId,entry);
    }
    return result;
}

Vixen::SVO::RecipeRegistry::RegisterResult VulkanGraphApplication::RegisterProceduralRecipe(
    uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry) {
    // Before the graph compiles, the first Compile() reads the registry: derive in place.
    if (graphCompiled) {
        const auto result = SubmitRecipeMutation(recipeId, std::move(entry), /*replace=*/false);
        if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
            AdvanceRecipeEditSerial();
        }
        return result;
    }

    const auto analysis=Vixen::RenderGraph::BootCompiler::run([&]{
        return AnalyzeEntry(entry,renderPathConfig_.shellTolerancePx>0.f);
    });
    if (mainLogger && mainLogger->IsEnabled()) {
        if (analysis.status == YK_RECIPE_ANALYSIS_UNAVAILABLE) {
            mainLogger->Warning("[VulkanGraphApplication::RegisterProceduralRecipe] " +
                                (analysis.diagnostic.empty()
                                     ? std::string("kernel analysis service unavailable: bounds/occupancy "
                                                   "fall back to the conservative hull/default; rebuild the pinned "
                                                   "kernel provider with this service and restart the editor")
                                     : analysis.diagnostic));
        }
        auto sourceName = [](Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource s) {
            switch (s) {
                case Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource::Authored: return "authored";
                case Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource::Derived: return "derived";
                case Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource::EngineDefault: return "engine-default";
            }
            return "?";
        };
        VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::RegisterProceduralRecipe] recipeId=" +
                         std::to_string(recipeId) + " boundRadius=" + std::to_string(entry.boundRadius) +
                         " (" + sourceName(analysis.boundSource) + ") stepRelaxation=" +
                         std::to_string(entry.stepRelaxation) + " (service-analysis)" +
                         (Vixen::SVO::Recipe::HasRuntimeParameters(entry) ? " runtimeParameters=range-bound-required" : ""));
        VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::RegisterProceduralRecipe] recipeId=" +
                         std::to_string(recipeId) + " occupancyGrid=" +
                         (analysis.occupancyAvailable ? (std::to_string(entry.occupancyGridDim) + "^3") :
                          std::string("none (unavailable from the kernel analysis service)")));
    }
    // A glyph or path leaf that the generated field cannot guard is walked at every field sample.
    // That is a cost the author can remove (intersect the leaf with a box that bounds it), so it is
    // reported with the recipe and the instruction, never silently paid.
    // This kernel query is diagnostic only: its result emits an author warning and is not read by
    // shader generation or runtime dispatch. Keep it out of synchronous registration unless the
    // developer explicitly asks for recipe tracing; a set consumer can require a bounded plan
    // expansion that this reporting-only query cannot provide.
    const char* recipeTrace = std::getenv("VIXEN_EDITOR_RECIPE_TRACE");
    if (recipeTrace != nullptr && recipeTrace[0] == '1' && recipeTrace[1] == '\0') {
        const auto rowLeaves = Vixen::SVO::Recipe::RecipeGpuRowWalkingLeaves(entry.bytecode, entry.pathInstances);
        if (rowLeaves.count != 0u && mainLogger && mainLogger->IsEnabled()) {
            VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::RegisterProceduralRecipe] recipeId=" +
                             std::to_string(recipeId) + " rowWalkingLeaves=" + std::to_string(rowLeaves.count) +
                             " exactSkip=" + std::to_string(rowLeaves.guarded));
            for (const std::uint32_t instruction : rowLeaves.unguardedInstructions)
                VIXEN_LOG_WARNING(mainLogger, "[VulkanGraphApplication::RegisterProceduralRecipe] recipeId=" +
                                    std::to_string(recipeId) + " instruction " + std::to_string(instruction) +
                                    ": this glyph/path leaf is evaluated at every field sample; intersect it with a " +
                                    "bounding box and merge it with Subtract or Union so the field can skip it exactly");
        }
    }
    const auto result = proceduralRecipes_.Register(recipeId, entry);
    if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
        RegisterRecipeContent(recipeId, entry);
        if (renderPathConfig_.shellTolerancePx > 0.0f) RegisterDerivedShells(recipeId, entry);
        AdvanceRecipeEditSerial();
    }
    return result;
}

VulkanGraphApplication::PackRecipeRegistrationResult VulkanGraphApplication::RegisterPackRecipe(
    uint32_t runtimeRecipeId, uint8_t provider, uint8_t recipe,
    std::span<const uint8_t> vrc1Blob) {
    // Pack enum values are the authored provider vocabulary: stored=0, procedural=1.
    // A stored row is intentionally promoted to the procedural GPU provider here; the
    // distinction only describes where its bytes came from in the pack.
    if (provider > 1u)
        return PackRecipeRegistrationResult::InvalidProvider;

    if (provider == 1u) {
        // The only built-in programs are the legacy analytic sphere pair. Their ids are
        // stable shader contracts and do not need a RecipeRegistry entry.
        if (recipe > 1u || !vrc1Blob.empty())
            return PackRecipeRegistrationResult::InvalidBuiltInRecipe;
        return PackRecipeRegistrationResult::Ok;
    }

    if (vrc1Blob.empty())
        return PackRecipeRegistrationResult::MissingBlob;

    Vixen::SVO::RecipeRegistry parsed;
    const auto ingest = Vixen::SVO::IngestBlob(runtimeRecipeId, vrc1Blob.data(), vrc1Blob.size(), parsed);
    if (ingest == Vixen::SVO::IngestResult::BadContainer)
        return PackRecipeRegistrationResult::BadContainer;
    if (ingest != Vixen::SVO::IngestResult::Ok)
        return PackRecipeRegistrationResult::RegistryRejected;

    const auto* entry = parsed.Get(runtimeRecipeId);
    if (entry == nullptr)
        return PackRecipeRegistrationResult::RegistryRejected;
    return RegisterProceduralRecipe(runtimeRecipeId, *entry) ==
            Vixen::SVO::RecipeRegistry::RegisterResult::Ok
        ? PackRecipeRegistrationResult::Ok
        : PackRecipeRegistrationResult::RegistryRejected;
}

// R860 RL0: each derived shell is a recipe of its own (its bound and grid analysed from its tape),
// registered once per content digest under a key the registry allocates (R841.2). The recipe's
// ladder then names those keys, finest first. A shell the registry refuses ends the ladder there:
// a coarser shell is only reached through the finer ones.
static void InstallShells(Vixen::SVO::RecipeRegistry& registry, uint32_t recipeId,
                          const Vixen::SVO::RecipeRegistry::RecipeEntry& recipe) {
    std::vector<uint32_t> keys;
    for (const auto& shell : recipe.derivedShells) {
        Vixen::SVO::RecipeRegistry::RecipeEntry shellEntry{};
        shellEntry.bytecode = shell.bytecode;
        shellEntry.parameterValues = recipe.parameterValues;
        std::string required;
        if (Vixen::SVO::Recipe::RecipeGpuField(shellEntry.bytecode, 0, false, {}, 0, true,
                                               false, false, 0, false, &required).empty()) {
            std::printf("[LOD_SHELLS] recipe=%u shell %zu is not a closed field\n", recipeId, keys.size() + 1);
            break;
        }
        const std::string digest = Vixen::SVO::Recipe::RecipeContentDigest(shellEntry.bytecode);
        (void)AnalyzeEntry(shellEntry, /*lodShells=*/false);
        uint32_t key = 0u;
        const auto result = registry.RegisterDerivedShell(digest, shellEntry, key);
        if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
            std::printf("[LOD_SHELLS] recipe=%u shell %zu refused (status %d)\n",
                        recipeId, keys.size() + 1, static_cast<int>(result));
            break;
        }
        keys.push_back(key);
    }
    std::printf("[LOD_SHELLS] recipe=%u shells=%zu keys=", recipeId, keys.size());
    for (const uint32_t key : keys) std::printf("%08x ", key);
    std::printf("\n");
    std::fflush(stdout);
    registry.SetShellVariants(recipeId, std::move(keys));
}

void VulkanGraphApplication::RegisterDerivedShells(uint32_t recipeId,
                                                   const Vixen::SVO::RecipeRegistry::RecipeEntry& recipe) {
    InstallShells(proceduralRecipes_, recipeId, recipe);
    for (auto key : *proceduralRecipes_.ShellVariants(recipeId))
        RegisterRecipeContent(key, *proceduralRecipes_.Get(key));
}

bool VulkanGraphApplication::PredictRecipe(uint32_t id,double pixels) {
    if (!graphCompiled || !std::isfinite(pixels) || pixels<0 || (pixels>0 && !proceduralRecipes_.Get(id))) return false;
    auto* scene=static_cast<BodyOctreeSceneNode*>(renderGraph->GetInstance(bodyOctreeSceneNode_));
    if (!scene) return false;
    scene->StreamRecipe(id,pixels);
    return true;
}

Vixen::SVO::RecipeRegistry::RegisterResult VulkanGraphApplication::ReplaceProceduralRecipe(
    uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry) {
    if (graphCompiled) {
        const auto result = SubmitRecipeMutation(recipeId, std::move(entry), /*replace=*/true);
        if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) AdvanceRecipeEditSerial();
        return result;
    }

    (void)AnalyzeEntry(entry, renderPathConfig_.shellTolerancePx > 0.f);
    const auto result = proceduralRecipes_.Replace(recipeId, entry);
    if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
        RegisterRecipeContent(recipeId, entry);
        if (renderPathConfig_.shellTolerancePx > 0.f) RegisterDerivedShells(recipeId, entry);
        proceduralRecipes_.PruneUnusedShells();
        AdvanceRecipeEditSerial();
    }
    return result;
}

// The frame owner keeps one set per candidate. Worker callbacks only
// capture result slots. After exchange the same set pins the old handles.
struct Vixen::RenderGraph::BodyOctreeSceneNode::Readers {
    struct Library {
        ShaderLibraryNode* node;
        std::shared_ptr<::ShaderManagement::ShaderDataBundle> bundle;
    };
    struct Pipeline {
        ComputePipelineNode* node;
        std::shared_ptr<ComputePipelineNode::Pipeline> result;
    };
    std::vector<Library> libraries;
    std::vector<Pipeline> pipelines;

    bool validate() {
        for (auto& lib : libraries) {
            lib.bundle = lib.node->PreparedRecipe();
            auto live = lib.node->RecipeBundle();
            if (!live || !lib.bundle || live->uuid != lib.bundle->uuid) return false;
        }
        return std::ranges::all_of(pipelines, [](const Pipeline& p) {
            return p.node->CompatibleRecipe(*p.result);
        });
    }
    void exchange() noexcept {
        for (auto& lib : libraries) lib.node->ExchangeRecipe(lib.bundle);
        for (auto& p : pipelines) p.node->ExchangeRecipe(*p.result);
    }
};

bool VulkanGraphApplication::StartProceduralPrecompile() {
    // Only collect immutable build callbacks and warmer descriptors here.
    auto* scene=static_cast<BodyOctreeSceneNode*>(renderGraph->GetInstance(bodyOctreeSceneNode_));
    auto& set = scene->staged->readers;
    set = std::make_shared<BodyOctreeSceneNode::Readers>();
    std::vector<std::function<void()>> readers;
    const auto pipelineNodes = renderGraph->GetInstancesOfType<Vixen::RenderGraph::ComputePipelineNodeType>();
    ++recipeShaderBuildCount_;
    proceduralShaderPrecompileBuilding_ = true;
    for (const auto handle : proceduralShaderLibNodes_) {
        auto* lib = dynamic_cast<ShaderLibraryNode*>(renderGraph->GetInstance(handle));
        if (!lib) return false;
        set->libraries.push_back({lib, {}});
        std::vector<ShaderLibraryNode::PipelineWarmer> warmers;
        for (auto* node : pipelineNodes) {
            if (!node->DependsOn(lib)) continue;
            auto* pipelineNode = dynamic_cast<ComputePipelineNode*>(node);
            if (!pipelineNode) return false;
            auto slot = std::make_shared<ComputePipelineNode::Pipeline>();
            set->pipelines.push_back({pipelineNode, slot});
            warmers.push_back(pipelineNode->MakePipelineWarmer(slot));
        }
        auto build = lib->DeferRecipeBuild(std::move(warmers));
        if (!build) return false;
        readers.push_back(std::move(build));
    }
    auto input=std::make_shared<const Vixen::SVO::Recipe::CompiledRecipes>(recipePrograms_.Staged());
    scene->pipelines.submit(recipeRequest_,[input,readers=std::move(readers)] {
        // The graph has already resolved each independent reader and its
        // device caches. Bind the immutable input on each compiler thread.
        // Join here, off the frame thread, before the next generation runs.
        std::vector<std::future<void>> builds;
        builds.reserve(readers.size());
        for (const auto& compile:readers) {
            builds.push_back(std::async(std::launch::async, [input,compile] {
                struct Reset {
                    ~Reset() { BodyOctreeSceneNode::recipeInput=nullptr; }
                } reset;
                BodyOctreeSceneNode::recipeInput=input.get();
                compile();
            }));
        }
        for (auto& build:builds) build.get();
        std::printf("[STITCH] readers=%zu\n",readers.size());
        return 1;
    });
    proceduralShaderPrecompileBuilding_ = false;
    return !set->libraries.empty();
}

void VulkanGraphApplication::RecompileProceduralShader() {
    if (!graphCompiled) {
        // Nothing to mark dirty yet -- the first Compile() will read proceduralRecipes_'s
        // current contents when the shader builder lambda runs (BuildRenderGraph.cpp).
        return;
    }
    // Even a rejected request supersedes an older build.
    ++recipeRequest_;
    recipeEdits_.Retry();
    proceduralSwapPending_ = recompileAfterAnalysis_ = recipeCompileFailureForced_ = false;
    recipePrograms_.Discard();
    pendingRecipeRegistry_.reset();
    recipePublicationFailed_ = true;
    if (!computeShaderLibNode_.IsValid()) {
        recipeEdits_.RejectAll("missing compute shader library");
        if (mainLogger) VIXEN_LOG_WARNING(mainLogger, "[VulkanGraphApplication::RecompileProceduralShader] computeShaderLibNode_ not found — cannot re-apply");
        recipeCompilePendingSerial_ = recipeEditSerial_;
        PublishRecipeCompileFailure();
        return;
    }
    // The editor's failure witness must exercise the same serial/failure contract without
    // launching the expensive worker precompile first.  A real compiler exception is reported
    // through this same publication path; the hook only selects that outcome deterministically.
    if (const char* forcedFailure = std::getenv("VIXEN_EDITOR_FORCE_RECIPE_COMPILE_FAILURE");
        forcedFailure && std::strcmp(forcedFailure, "1") == 0) {
        recipeCompilePendingSerial_ = recipeEditSerial_;
        recipeEdits_.RejectAll("forced recipe preview compile failure");
        recipeCompileFailureForced_ = true;
        if (mainLogger) {
            VIXEN_LOG_ERROR(mainLogger, "[VulkanGraphApplication::RecompileProceduralShader] forced recipe preview compile failure");
        }
        return;
    }
    recipePublicationFailed_ = false;
    proceduralSwapPending_ = true;
    recompileAfterAnalysis_ = true;
    AdvanceRecipePublication(false);
}

bool VulkanGraphApplication::IsProceduralShaderBuildRunning() const {
    if (!proceduralSwapPending_) return false;
    auto* scene = static_cast<BodyOctreeSceneNode*>(renderGraph->GetInstance(bodyOctreeSceneNode_));
    if (!scene || !scene->staged || recompileAfterAnalysis_ || !recipePrograms_.CanPublish(recipeRequest_)) return true;
    if (recipePrograms_.Live().SameCode(recipePrograms_.Staged())) return false;
    return std::ranges::any_of(proceduralShaderLibNodes_, [this](const auto handle) {
        const auto* lib = dynamic_cast<const ShaderLibraryNode*>(renderGraph->GetInstance(handle));
        return lib && !lib->IsPrecompileReady();
    });
}

void VulkanGraphApplication::PollProceduralShaderSwap() {
    AdvanceRecipePublication(false);
}

void VulkanGraphApplication::FlushProceduralShaderSwap() {
    if (!renderGraph || !proceduralSwapPending_) return;
    while (proceduralSwapPending_) AdvanceRecipePublication(true);
}

void VulkanGraphApplication::AdvanceRecipePublication(bool wait) {
    if (!renderGraph) return;
    if (!proceduralSwapPending_) return;
    auto* scene=static_cast<BodyOctreeSceneNode*>(renderGraph->GetInstance(bodyOctreeSceneNode_));
    if (!scene) return RejectRecipePublication("missing recipe scene");
    std::exception_ptr error;
    try {
        if (recompileAfterAnalysis_) {
            recompileAfterAnalysis_=false;
            scene->staged.reset();
            auto [registry,dirty]=recipeEdits_.Begin(proceduralRecipes_);
            if (!registry) return RejectRecipePublication("recipe dependency rejected");
            scene->changes.submit(++scene->changeJob,[registry,upload=scene->PrepareUpload(recipeRequest_),dirty=std::move(dirty),
                material=ForceProceduralMaterialVariant(),cache=recipePrograms_.Live().fields,
                atlas=scene->AtlasSnapshot(),tolerance=renderPathConfig_.shellTolerancePx]() mutable {
                BodyOctreeSceneNode::Product next;
                for (auto id:dirty) {
                    auto row=*registry->Get(id);
                    AnalyzeEdit(row, tolerance > 0.f);
                    if (registry->Replace(id,row)!=Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
                        next.error = "analysed row rejected";
                        return next;
                    }
                    if (tolerance > 0.f) InstallShells(*registry, id, row);
                }
                registry->PruneUnusedShells();
                next.registry=registry;
                next.code=Vixen::SVO::Recipe::CompileRecipes(*registry,material,cache);
                auto& t=next.tables;
                t=BodyOctreeSceneNode::PrepareTables(*registry,next.code,tolerance,atlas);
                if (!upload(next)) next.error = "recipe upload failed";
                return next;
            });
        }
        if (!scene->staged) {
            scene->staged = scene->changes.take(scene->changeJob, wait, error);
            if (error) return RejectRecipePublication("recipe analysis or upload failed");
            if (!scene->staged) return;
            if (!scene->staged->error.empty()) return RejectRecipePublication(scene->staged->error);
            if (!scene->staged->refreshed) {
                pendingRecipeRegistry_ = scene->staged->registry;
                // The worker only touches its candidate. Populate the content cache on the frame thread.
                for (const auto& dirty : pendingRecipeAnalyses_) {
                    if (const auto* keys = pendingRecipeRegistry_->ShellVariants(dirty.first))
                        for (auto key : *keys)
                            if (!proceduralRecipes_.Get(key))
                                RegisterRecipeContent(key, *pendingRecipeRegistry_->Get(key));
                }
                auto& code = scene->staged->code;
                const bool structural = !recipePrograms_.Live().SameCode(code);
                recipePrograms_.Stage(recipeRequest_, std::move(code));
                if (structural && !StartProceduralPrecompile())
                    return RejectRecipePublication("missing recipe reader");
            }
        }
        if (!wait && holdProceduralSwap_) return;
        if (scene->staged->readers) {
            if (!scene->staged->built) {
                auto done = scene->pipelines.take(recipeRequest_, wait, error);
                if (error) return RejectRecipePublication("reader build failed");
                if (!done) return;
                scene->staged->built = true;
            }
            while (!scene->QuiesceRecipeCompiler()) {
                if (!wait) return;
                std::this_thread::yield();
            }
        }
        if (scene->RefreshStagedView(recipeRequest_)) {
            return;
        }
        if (!CommitProceduralRecipes()) return RejectRecipePublication("incompatible recipe reader");
        auto result=std::move(scene->staged);
        recipeEdits_.Accept(proceduralRecipes_,std::move(*result->registry));
        pendingRecipeRegistry_.reset();
        proceduralSwapPending_ = recompileAfterAnalysis_ = !recipeEdits_.empty();
        if (proceduralSwapPending_) ++recipeRequest_;
    } catch (const std::exception& failure) {
        RejectRecipePublication(failure.what());
    } catch (...) {
        RejectRecipePublication("unexpected recipe build failure");
    }
}

void VulkanGraphApplication::RejectRecipePublication(std::string_view reason) {
    if (mainLogger) mainLogger->Error("Recipe version rejected: " + std::string(reason));
    if (renderGraph->GetInstance(bodyOctreeSceneNode_)) recipeEdits_.Reject(reason);
    else recipeEdits_.RejectAll(reason);
    proceduralShaderPrecompileBuilding_ = proceduralSwapPending_ = recompileAfterAnalysis_ = false;
    if (auto* scene = static_cast<BodyOctreeSceneNode*>(renderGraph->GetInstance(bodyOctreeSceneNode_)))
        scene->staged.reset();
    recipePublicationFailed_ = true;
    recipePrograms_.Discard();
    pendingRecipeRegistry_.reset();
    if (!recipeEdits_.empty()) {
        ++recipeRequest_;
        recipePublicationFailed_ = false;
        proceduralSwapPending_ = recompileAfterAnalysis_ = true;
        return;
    }
    recipeCompilePendingSerial_ = recipeEditSerial_;
    PublishRecipeCompileFailure();
}

void VulkanGraphApplication::CheckRecipePublication(std::string_view step) {
    if (recipeFaultForTest_ != step) return;
    recipeFaultForTest_.clear();
    throw std::runtime_error("Injected recipe publication failure at " + std::string(step));
}

bool VulkanGraphApplication::CommitProceduralRecipes() {
    VIXEN_FRAME_TRACE_SCOPE("update", "procedural-swap-mark");
    auto* scene = static_cast<BodyOctreeSceneNode*>(renderGraph->GetInstance(bodyOctreeSceneNode_));
    auto& readers = scene->staged->readers;
    recipeSwapBlockers_.clear();
    recipeCompilePendingSerial_ = recipeEditSerial_;
    if (readers) {
        CheckRecipePublication("readers");
        for (auto& lib : readers->libraries)
            for (const auto& skip : lib.node->PrecompileSkips())
                recipeSwapBlockers_.push_back(lib.node->GetInstanceName() + ": " + skip);
        if (!recipeSwapBlockers_.empty() || !readers->validate()) return false;
        CheckRecipePublication("acceptance");
    }
    // PublishRecipes has validated the serial and reserved retirement
    // storage before the first handle changes. No graph wave is needed.
    PublishProceduralRecipeTables(*pendingRecipeRegistry_, [&] {
        if (!readers) return;
        CheckRecipePublication("activation");
        readers->exchange();
    });
    return true;
}
