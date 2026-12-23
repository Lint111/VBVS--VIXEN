#include "VulkanGraphApplication.h"
#include "MainCacher.h"
#include "Recipe/RecipeServices.h"            // R841: kernel-owned recipe analysis/GPU services
#include "Recipe/RecipeChunkBounds.h"
#include "RecipeContentCacher.h"
#include "Nodes/BodyOctreeSceneNode.h"
#include "Nodes/CameraNode.h"
#include "Nodes/DeviceNode.h"
#include "Nodes/LightingConfigNode.h"
#include "Nodes/StorageBufferNode.h"
#include "Nodes/HitAccumParamsConfigNode.h"
#include "Nodes/PhotonCellParamsConfigNode.h"
#include "Nodes/PhotonCellTableNode.h"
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
        const auto buildResult = builder.Build();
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

bool HasRuntimeParameters(const Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    return std::any_of(entry.bytecode.begin(), entry.bytecode.end(), [](const auto& instruction) {
        const auto op = static_cast<Vixen::SVO::Recipe::SdfOpCode>(instruction.opCode);
        return op == Vixen::SVO::Recipe::SdfOpCode::ReadParam ||
               op == Vixen::SVO::Recipe::SdfOpCode::ReadParamFloat3;
    });
}

// A bound the kernel analysis derives replaces the authored one (R892.3: on by default, no
// switch). Runtime-parameter recipes remain on their authored/default bound because a
// zero-parameter derivation is not valid over their parameter range, and never receive an
// occupancy grid: the grid samples one parameter value, so its cells could incorrectly cull a
// changed field.
Vixen::SVO::Recipe::RecipeRegistrationOptions RegistrationOptionsFor(
    const Vixen::SVO::RecipeRegistry::RecipeEntry& entry, bool lodShells) {
    const bool hasRuntimeParameters = HasRuntimeParameters(entry);
    Vixen::SVO::Recipe::RecipeRegistrationOptions options;
    options.preferDerivedBound = entry.boundRadius > 0.0f && !hasRuntimeParameters;
    options.occupancy = !hasRuntimeParameters;
    // R892.23: a recipe with baked glyph rows gets its certified shells derived and stored with the
    // entry (the glyph rows leave the coarse shell). Other recipes keep today's registration cost
    // until a lane selects shells per instance (RL0).
    // R860 RL0: with a shell tolerance set, every recipe without runtime parameters gets its shells,
    // which the registry then registers and the binning pass selects per instance.
    options.shells = !hasRuntimeParameters && (lodShells ||
        std::any_of(entry.glyphBakedRows.begin(), entry.glyphBakedRows.end(),
                    [](const Vixen::SVO::Recipe::GlyphBakedRow& row) { return row.Baked(); }));
    return options;
}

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
    Vixen::SVO::Recipe::RecipeRegistrationOptions options = RegistrationOptionsFor(entry, lodShells);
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
        options.shells = false;
        analysis = Vixen::SVO::Recipe::AnalyzeRecipeRegistration(
            entry, kDefaultProceduralBoundRadius, /*defaultStepRelaxation=*/0.9f, 64u, 16u, options);
        entry.derivedShells = std::move(shells);
        entry.derivedShellBoundRadius = shellBoundRadius;
    }
    return analysis;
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
        std::vector<Vixen::SVO::Recipe::SdfInstruction> contentProgram = entry.bytecode;
        contentProgram.insert(contentProgram.end(), entry.planInstructions.begin(), entry.planInstructions.end());
        recipeCacher->RegisterRecipe(recipeId, contentProgram, entry.pathInstances);
    } else if (mainLogger) {
        VIXEN_LOG_WARNING(mainLogger, "[VulkanGraphApplication::RegisterRecipeContent] recipeId=" +
                            std::to_string(recipeId) + " failed to get RecipeContentCacher — cache not populated");
    }
}

Vixen::SVO::RecipeRegistry::RegisterResult VulkanGraphApplication::SubmitRecipeMutation(
    uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry, bool replace) {
    // Provisional entry: the previous analysis fields carry over (a replaced recipe keeps its old,
    // conservative bound and grid until the new analysis is published; a new id gets the engine
    // default bound and no grid). The shader sources are not rebuilt before the publish.
    Vixen::SVO::RecipeRegistry::RecipeEntry provisional = entry;
    const Vixen::SVO::RecipeRegistry::RecipeEntry* previous = proceduralRecipes_.Get(recipeId);
    if (previous != nullptr) {
        provisional.boundCenter = previous->boundCenter;
        provisional.boundRadius = previous->boundRadius;
        provisional.stepRelaxation = previous->stepRelaxation;
        provisional.occupancyGridValues = previous->occupancyGridValues;
        provisional.occupancyGridDim = previous->occupancyGridDim;
        provisional.occupancyGridAabbMin = previous->occupancyGridAabbMin;
        provisional.occupancyGridCellSize = previous->occupancyGridCellSize;
    } else {
        provisional.boundCenter = glm::vec3(0.0f);
        provisional.boundRadius = kDefaultProceduralBoundRadius;
        provisional.stepRelaxation = 0.9f;
        provisional.occupancyGridValues.clear();
        provisional.occupancyGridDim = 0u;
    }
    const auto result = replace ? proceduralRecipes_.Replace(recipeId, provisional)
                                : proceduralRecipes_.Register(recipeId, provisional);
    if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) return result;
    RegisterRecipeContent(recipeId, provisional);

    PendingRecipeAnalysis pending;
    pending.generation = ++recipeAnalysisGeneration_;
    pending.analysed = std::async(std::launch::async, [job = std::move(entry)]() mutable {
        VIXEN_FRAME_TRACE_SCOPE("recipe-edit", "analysis-worker");
        (void)AnalyzeEntry(job);
        return job;
    });
    // A newer edit of the same id supersedes the older analysis (its future still joins on destruction).
    pendingRecipeAnalyses_[recipeId] = std::move(pending);
    return result;
}

void VulkanGraphApplication::PublishReadyRecipeAnalyses(bool wait) {
    for (auto it = pendingRecipeAnalyses_.begin(); it != pendingRecipeAnalyses_.end();) {
        auto& pending = it->second;
        if (!wait && pending.analysed.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        Vixen::SVO::RecipeRegistry::RecipeEntry analysed = pending.analysed.get();
        const uint32_t recipeId = it->first;
        const auto result = proceduralRecipes_.Replace(recipeId, analysed);
        if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok && mainLogger) {
            VIXEN_LOG_WARNING(mainLogger, "[VulkanGraphApplication::PublishReadyRecipeAnalyses] recipeId=" +
                                std::to_string(recipeId) + " analysed entry rejected; provisional entry kept");
        } else if (mainLogger && mainLogger->IsEnabled()) {
            VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::PublishReadyRecipeAnalyses] recipeId=" +
                             std::to_string(recipeId) + " boundRadius=" + std::to_string(analysed.boundRadius) +
                             " occupancyGrid=" + std::to_string(analysed.occupancyGridDim) + "^3");
        }
        it = pendingRecipeAnalyses_.erase(it);
    }
    if (pendingRecipeAnalyses_.empty() && refreshRecipeTablesAfterAnalysis_) {
        refreshRecipeTablesAfterAnalysis_ = false;
        PublishProceduralRecipeTables();
    }
}

Vixen::SVO::RecipeRegistry::RegisterResult VulkanGraphApplication::RegisterProceduralRecipe(
    uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry) {
    // Before the graph compiles, the first Compile() reads the registry: derive in place.
    if (graphCompiled) {
        const auto result = SubmitRecipeMutation(recipeId, std::move(entry), /*replace=*/false);
        if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
            proceduralShapeDirty_ = true;
            AdvanceRecipeEditSerial();
        }
        return result;
    }

    const auto analysis = AnalyzeEntry(entry, renderPathConfig_.shellTolerancePx > 0.0f);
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
                         (HasRuntimeParameters(entry) ? " runtimeParameters=range-bound-required" : ""));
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

// R860 RL0: each derived shell is a recipe of its own (its bound and grid analysed from its tape),
// registered once per content digest under a key the registry allocates (R841.2). The recipe's
// ladder then names those keys, finest first. A shell the registry refuses ends the ladder there:
// a coarser shell is only reached through the finer ones.
void VulkanGraphApplication::RegisterDerivedShells(uint32_t recipeId,
                                                   const Vixen::SVO::RecipeRegistry::RecipeEntry& recipe) {
    std::vector<uint32_t> keys;
    for (const auto& shell : recipe.derivedShells) {
        Vixen::SVO::RecipeRegistry::RecipeEntry shellEntry{};
        shellEntry.bytecode = shell.bytecode;
        shellEntry.parameterValues = recipe.parameterValues;
        // A registered recipe must lower to a complete GPU tape: the operand refresh after a live edit
        // concatenates every registered tape, and one that does not lower record for record makes it
        // refuse the whole refresh (the march then reads stale operands). Such a shell ends the ladder.
        const auto lowered = Vixen::SVO::Recipe::RecipeGpuTape(shellEntry.bytecode);
        if (lowered.status != YK_RECIPE_GPU_OK || lowered.instructions.size() != shellEntry.bytecode.size()) {
            std::printf("[LOD_SHELLS] recipe=%u shell %zu does not lower to a complete GPU tape (%zu of %zu): %s\n",
                        recipeId, keys.size() + 1, lowered.instructions.size(), shellEntry.bytecode.size(),
                        lowered.diagnostic.c_str());
            break;
        }
        const std::string digest = Vixen::SVO::Recipe::RecipeContentDigest(shellEntry.bytecode);
        (void)AnalyzeEntry(shellEntry, /*lodShells=*/false);
        uint32_t key = 0u;
        const std::size_t registeredBefore = proceduralRecipes_.Ids().size();
        const auto result = proceduralRecipes_.RegisterDerivedShell(digest, shellEntry, key);
        if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
            if (mainLogger)
                VIXEN_LOG_WARNING(mainLogger, "[VulkanGraphApplication::RegisterDerivedShells] recipeId=" +
                                    std::to_string(recipeId) + " shell " + std::to_string(keys.size() + 1) +
                                    " was refused (status " + std::to_string(static_cast<int>(result)) +
                                    "); the ladder stops at the finer shells");
            break;
        }
        if (proceduralRecipes_.Ids().size() > registeredBefore)  // a new digest, not a shared shell
            RegisterRecipeContent(key, *proceduralRecipes_.Get(key));
        keys.push_back(key);
    }
    std::printf("[LOD_SHELLS] recipe=%u shells=%zu keys=", recipeId, keys.size());
    for (const uint32_t key : keys) std::printf("%08x ", key);
    std::printf("\n");
    std::fflush(stdout);
    proceduralRecipes_.SetShellVariants(recipeId, std::move(keys));
}

Vixen::SVO::RecipeRegistry::RegisterResult VulkanGraphApplication::ReplaceProceduralRecipe(
    uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry) {
    if (graphCompiled) {
        const bool editing = EditorRecipeTapeRoute() && proceduralEditMode_.count(recipeId) != 0;
        const auto* previous = proceduralRecipes_.Get(recipeId);
        const bool materialVariant = ForceProceduralMaterialVariant() ||
            Vixen::SVO::Recipe::RegistryRequiresMaterialVariant(proceduralRecipes_) ||
            Vixen::SVO::Recipe::RecipeRequiresChannelVariant(&entry);
        const std::string previousShape = editing && previous
            ? Vixen::SVO::Recipe::RecipeUberField(*previous, recipeId, true, materialVariant, materialVariant)
            : std::string{};
        const std::string nextShape = editing
            ? Vixen::SVO::Recipe::RecipeUberField(entry, recipeId, true, materialVariant, materialVariant)
            : std::string{};
        const auto result = SubmitRecipeMutation(recipeId, std::move(entry), /*replace=*/true);
        if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
            if (!editing) {
                if (EditorRecipeTapeRoute()) proceduralEditMode_.insert(recipeId);
                proceduralShapeDirty_ = true;
            } else if (previousShape.empty() || nextShape.empty() || previousShape != nextShape) {
                proceduralShapeDirty_ = true;
            }
            proceduralLastEdit_[recipeId] = std::chrono::steady_clock::now();
            AdvanceRecipeEditSerial();
        }
        return result;
    }

    (void)AnalyzeEntry(entry);
    const auto result = proceduralRecipes_.Replace(recipeId, entry);
    if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
        RegisterRecipeContent(recipeId, entry);
        AdvanceRecipeEditSerial();
    }
    return result;
}

void VulkanGraphApplication::RefreshProceduralRecipeOperands() {
    PublishProceduralRecipeTables();
}

void VulkanGraphApplication::PublishProceduralRecipeTables() {
    if (!EditorRecipeTapeRoute()) return;  // R894: no GPU tape/meta tables outside the editor preview
    if (!renderGraph || !bodyOctreeSceneNode_.IsValid()) return;
    auto* bodyScene = static_cast<Vixen::RenderGraph::BodyOctreeSceneNode*>(
        renderGraph->GetInstance(bodyOctreeSceneNode_));
    if (!bodyScene) return;

    const bool materialVariant = ForceProceduralMaterialVariant() ||
        Vixen::SVO::Recipe::RegistryRequiresMaterialVariant(proceduralRecipes_);
    auto buffered = proceduralEditMode_;
    if (materialVariant) {
        for (const uint32_t id : proceduralRecipes_.Ids()) buffered.insert(id);
    }
    auto tables = Vixen::SVO::Recipe::BuildRecipeGpuTables(proceduralRecipes_, buffered);
    if (!buffered.empty()) {
        std::vector<YkRecipeGpuTapeInstruction> loweredTape;
        for (const uint32_t id : proceduralRecipes_.Ids()) {
            if (!materialVariant && proceduralEditMode_.count(id) == 0) continue;
            const auto* entry = proceduralRecipes_.Get(id);
            if (!entry) continue;
            const auto appendTape = [&](const Vixen::SVO::Recipe::RecipeGpuTapeResult& lowered,
                                        const char* stage) {
                if (lowered.status != YK_RECIPE_GPU_OK || lowered.instructions.empty()) {
                    if (mainLogger) {
                        mainLogger->Error("[VulkanGraphApplication::PublishProceduralRecipeTables] recipe " +
                            std::to_string(id) + " " + stage + " refused: " +
                            (lowered.diagnostic.empty() ? "GPU tape lowering failed" : lowered.diagnostic));
                    }
                    return false;
                }
                loweredTape.insert(loweredTape.end(), lowered.instructions.begin(), lowered.instructions.end());
                return true;
            };
            if (!appendTape(Vixen::SVO::Recipe::RecipeGpuTape(
                    std::span<const Vixen::SVO::Recipe::SdfInstruction>(entry->bytecode)), "field tape"))
                return;
            if (entry->planContextAvailable && !appendTape(
                    Vixen::SVO::Recipe::RecipeGpuTape(*entry), "plan tape"))
                return;
        }
        static_assert(sizeof(Vixen::SVO::Recipe::SdfInstruction) == sizeof(YkRecipeGpuTapeInstruction));
        tables.operands.resize(loweredTape.size());
        std::memcpy(tables.operands.data(), loweredTape.data(),
                    loweredTape.size() * sizeof(YkRecipeGpuTapeInstruction));
    }
    if (deferProceduralRecipeTables_ || proceduralSwapPending_) {
        // The BodyOctreeSceneNode is the sole owner of the staged generation. Keeping the
        // complete tape/meta/occupancy table together prevents an earlier application-level
        // snapshot from overwriting the generation produced by the shader precompile.
        bodyScene->StageRecipeGpuTables(std::move(tables));
        return;
    }
    bodyScene->SetRecipeGpuTables(std::move(tables));
}

void VulkanGraphApplication::StageProceduralRecipeOperands() {
    // The BodyOctreeSceneNode is the sole owner of the staged generation. The transient app
    // flag only selects the node's staging entry point; commit still happens at the device-idle
    // shader swap boundary below.
    const bool wasDeferred = deferProceduralRecipeTables_;
    deferProceduralRecipeTables_ = true;
    PublishProceduralRecipeTables();
    deferProceduralRecipeTables_ = wasDeferred;
}

void VulkanGraphApplication::ExpireProceduralRecipeEdits() {
    if (proceduralEditMode_.empty()) return;
    // The settled compile replaces a compile in flight. Expiring now would drop the edit's own shader before it was
    // ever shown, and a recipe whose pipeline takes longer than the idle time would never reach the screen.
    if (proceduralSwapPending_) return;
    const auto now = std::chrono::steady_clock::now();
    const auto idle = std::chrono::duration<double>(proceduralEditIdleSeconds_);
    bool leftEditMode = false;
    for (auto it = proceduralEditMode_.begin(); it != proceduralEditMode_.end();) {
        const auto last = proceduralLastEdit_.find(*it);
        if (last == proceduralLastEdit_.end() || now - last->second >= idle) {
            if (last != proceduralLastEdit_.end()) proceduralLastEdit_.erase(last);
            it = proceduralEditMode_.erase(it);
            leftEditMode = true;
        } else {
            ++it;
        }
    }
    if (leftEditMode) {
        proceduralShapeDirty_ = true;
        RecompileProceduralShader();
    }
}

void VulkanGraphApplication::EndProceduralRecipeEdits() {
    if (proceduralEditMode_.empty()) return;
    proceduralEditMode_.clear();
    proceduralLastEdit_.clear();
    proceduralShapeDirty_ = true;
    RecompileProceduralShader();
}

void VulkanGraphApplication::StartProceduralPrecompile() {
    // Compile off the frame thread: the builders run here (they read the live recipe table), their
    // Build() runs on workers and fills the shader cache; the swap happens in PollProceduralShaderSwap.
    VIXEN_FRAME_TRACE_SCOPE("update", "procedural-precompile-begin");
    // R864.4: the precompile workers also create every downstream compute pipeline through its
    // cacher key, so the swap's RecompileDirtyNodes finds them instead of compiling on the frame thread.
    const auto pipelineNodes = renderGraph->GetInstancesOfType<Vixen::RenderGraph::ComputePipelineNodeType>();
    proceduralShaderPrecompileBuilding_ = true;
    deferProceduralRecipeTables_ = true;
    pendingProceduralEditMode_ = proceduralEditMode_;
    for (const auto handle : proceduralShaderLibNodes_) {
        auto* lib = dynamic_cast<ShaderLibraryNode*>(renderGraph->GetInstance(handle));
        if (!lib) continue;
        std::vector<ShaderLibraryNode::PipelineWarmer> warmers;
        for (auto* node : pipelineNodes) {
            if (!node->DependsOn(lib)) continue;
            if (auto* pipelineNode = dynamic_cast<Vixen::RenderGraph::ComputePipelineNode*>(node)) {
                if (auto warm = pipelineNode->MakePipelineWarmer()) {
                    warmers.push_back(std::move(warm));
                } else if (mainLogger) {
                    VIXEN_LOG_WARNING(mainLogger, "[VulkanGraphApplication] " + node->GetInstanceName() +
                        " cannot be precompiled: it has not compiled yet");
                }
            }
        }
        lib->BeginPrecompile(std::move(warmers));
    }
    proceduralShaderPrecompileBuilding_ = false;
    deferProceduralRecipeTables_ = false;
    proceduralShapeDirty_ = false;
    proceduralSwapPending_ = true;
}

void VulkanGraphApplication::RecompileProceduralShader() {
    if (!graphCompiled) {
        // Nothing to mark dirty yet -- the first Compile() will read proceduralRecipes_'s
        // current contents when the shader builder lambda runs (BuildRenderGraph.cpp).
        return;
    }
    if (!computeShaderLibNode_.IsValid()) {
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
        recipeCompileFailureForced_ = true;
        if (mainLogger) {
            VIXEN_LOG_ERROR(mainLogger, "[VulkanGraphApplication::RecompileProceduralShader] forced recipe preview compile failure");
        }
        return;
    }
    if (!proceduralShapeDirty_ && EditorRecipeTapeRoute()) {
        // The generated field shape is unchanged: publish bounds, occupancy and operands as
        // data only. If analysis is still pending, wait for its authoritative metadata first.
        if (!pendingRecipeAnalyses_.empty()) {
            if (!lockstepProceduralRecompile_) {
                refreshRecipeTablesAfterAnalysis_ = true;
                return;
            }
            PublishReadyRecipeAnalyses(/*wait=*/true);
        }
        if (pendingRecipeAnalyses_.empty()) PublishProceduralRecipeTables();
        return;
    }
    if (!pendingRecipeAnalyses_.empty()) {
        if (!lockstepProceduralRecompile_) {
            // Analyses still run on workers: the precompile starts when the last one is published.
            recompileAfterAnalysis_ = true;
            proceduralSwapPending_ = true;
            return;
        }
        PublishReadyRecipeAnalyses(/*wait=*/true);
    }
    StartProceduralPrecompile();
    if (lockstepProceduralRecompile_) {
        for (const auto handle : proceduralShaderLibNodes_) {
            if (auto* lib = dynamic_cast<ShaderLibraryNode*>(renderGraph->GetInstance(handle))) lib->WaitPrecompile();
        }
        proceduralSwapPending_ = false;
        MarkProceduralShaderLibsDirty();  // recompiles at the next update tick, like the synchronous path did
        return;
    }
    if (mainLogger && mainLogger->IsEnabled()) {
        VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::RecompileProceduralShader] compiling " +
            std::to_string(proceduralShaderLibNodes_.size()) + " recipe source families off the frame thread");
    }
}

void VulkanGraphApplication::PollProceduralShaderSwap() {
    if (!renderGraph) return;
    if (!pendingRecipeAnalyses_.empty()) {
        PublishReadyRecipeAnalyses(/*wait=*/false);
        if (!pendingRecipeAnalyses_.empty()) return;
    }
    if (recompileAfterAnalysis_) {
        recompileAfterAnalysis_ = false;
        StartProceduralPrecompile();
    }
    if (!proceduralSwapPending_) return;
    for (const auto handle : proceduralShaderLibNodes_) {
        auto* lib = dynamic_cast<ShaderLibraryNode*>(renderGraph->GetInstance(handle));
        if (lib && !lib->IsPrecompileReady()) return;
    }
    proceduralSwapPending_ = false;
    MarkProceduralShaderLibsDirty();
}

void VulkanGraphApplication::FlushProceduralShaderSwap() {
    if (!renderGraph) return;
    PublishReadyRecipeAnalyses(/*wait=*/true);
    if (recompileAfterAnalysis_) {
        recompileAfterAnalysis_ = false;
        StartProceduralPrecompile();
    }
    if (!proceduralSwapPending_) return;
    for (const auto handle : proceduralShaderLibNodes_) {
        if (auto* lib = dynamic_cast<ShaderLibraryNode*>(renderGraph->GetInstance(handle))) lib->WaitPrecompile();
    }
    proceduralSwapPending_ = false;
    MarkProceduralShaderLibsDirty();
    renderGraph->RecompileDirtyNodes();
}

void VulkanGraphApplication::MarkProceduralShaderLibsDirty() {
    VIXEN_FRAME_TRACE_SCOPE("update", "procedural-swap-mark");
    // Each skip is a pipeline the swap below compiles on the frame thread.
    recipeSwapBlockers_.clear();
    for (const auto handle : proceduralShaderLibNodes_) {
        auto* lib = dynamic_cast<ShaderLibraryNode*>(renderGraph->GetInstance(handle));
        if (!lib) continue;
        for (const std::string& skip : lib->PrecompileSkips()) {
            recipeSwapBlockers_.push_back(lib->GetInstanceName() + " was not precompiled: " + skip);
            if (mainLogger) VIXEN_LOG_WARNING(mainLogger,
                "[VulkanGraphApplication] recipe swap blocks the frame thread, " + recipeSwapBlockers_.back());
        }
    }
    recipeCompilePendingSerial_ = recipeEditSerial_;
    // Replacing editor rule layers rebuilds the shader library and every dependent pipeline.
    // Drain prior frame submissions first: those pipelines may still be referenced by GPU work
    // even though the graph's ordinary recompile path does not wait device-wide.
    if (auto* deviceInst = static_cast<DeviceNode*>(renderGraph->GetInstanceByName("main_device"))) {
        if (auto* device = deviceInst->GetVulkanDevice()) {
            VIXEN_FRAME_TRACE_SCOPE("recipe-edit", "swap-device-wait-idle");
            const VkResult waitResult = vkDeviceWaitIdle(device->device);
            if (waitResult == VK_ERROR_DEVICE_LOST) {
                renderGraph->NotifyDeviceLost(
                    "VulkanGraphApplication::MarkProceduralShaderLibsDirty vkDeviceWaitIdle");
                return;
            }
        }
    }
    liveProceduralEditMode_ = pendingProceduralEditMode_;
    if (auto* bodyScene = static_cast<Vixen::RenderGraph::BodyOctreeSceneNode*>(
            renderGraph->GetInstance(bodyOctreeSceneNode_))) {
        // The node owns the complete staged tape/meta/occupancy generation. Commit only after
        // the existing device-idle boundary, before the matching shader graph is dirtied.
        bodyScene->CommitStagedRecipeGpuTables();
    }
    for (const auto handle : proceduralShaderLibNodes_)
        renderGraph->MarkNodeNeedsRecompile(handle);
    // The swapped-in march bakes the occupancy-grid offsets of the registry it was spliced from;
    // publish that splice's grid now, with the device idle, so the two never disagree. Without
    // this the grid stayed at the last scene compile's layout, and a live registration whose id
    // sorts before other recipes shifted their offsets onto another recipe's grid (opus-rl0: a
    // swapped-in hull marched against a shell's grid rendered as a white blob).
    if (bodyOctreeSceneNode_.IsValid()) {
        if (auto* bodyScene = static_cast<Vixen::RenderGraph::BodyOctreeSceneNode*>(
                renderGraph->GetInstance(bodyOctreeSceneNode_)))
            bodyScene->PublishOccupancyGrid();
    }
    if (mainLogger && mainLogger->IsEnabled()) {
        VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::MarkProceduralShaderLibsDirty] marked " +
            std::to_string(proceduralShaderLibNodes_.size()) + " recipe source families dirty");
    }
}
