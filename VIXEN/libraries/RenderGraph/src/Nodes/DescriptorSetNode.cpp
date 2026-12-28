#include "error/VulkanError.h"

#include "Nodes/DescriptorSetNode.h"
#include "FrameTrace.h"
#include "Core/NodeRegistration.h"
#include "Core/RenderGraph.h"
#include "VulkanDevice.h"
#include "VulkanSwapChain.h"  // Phase 0.1: SwapChainPublicVariables definition
#include "Core/NodeLogging.h"
#include "MainCacher.h"
#include "DescriptorCacher.h"
#include "DescriptorSetLayoutCacher.h"  // Phase 5: Helper functions
#include "NodeHelpers/CacherHelpers.h"
#include "Debug/DescriptorResourceTracker.h"  // Debug tracking
#include <algorithm>
#include <cstdio>
#include <ShaderDataBundle.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <cstring> // for memcpy
#include <unordered_map>

// Event subscription
#include "EventTypes/RenderGraphEvents.h"

namespace Vixen::RenderGraph {

// Descriptor SET OBJECTS (and their per-frame scratch info arrays) are frame-indexed at the
// flight-ring depth, NOT image-indexed. FrameSyncNode waits the per-flight completion timeline
// before reusing a slot, so matching the set ring to the flight count keeps each set out of use
// while a previous frame is pending (VUID-vkUpdateDescriptorSets-None-03047). Flight depth (4) >=
// swapchain image count (3), so the imageIndex fallback (when CURRENT_FRAME_INDEX is unwired) is
// also in-bounds. Mirrors CameraNodeConfig::MAX_FRAMES_IN_FLIGHT (= 4).
static constexpr uint32_t DESCRIPTOR_SET_RING_DEPTH = 4;

// ===== NODE TYPE =====


// ===== NODE INSTANCE =====

DescriptorSetNode::DescriptorSetNode(
    const std::string& instanceName,
    NodeType* nodeType
)
    : TypedNode<DescriptorSetNodeConfig>(instanceName, nodeType)
{
}

void DescriptorSetNode::TypedSetupImpl(TypedSetupContext& ctx) {
    // Graph-scope initialization only (no input access)
    NODE_LOG_DEBUG("DescriptorSetNode: Setup (graph-scope initialization)");

    // Subscribe to RenderPauseEvent to track swapchain recreation
    // Use NodeInstance::SubscribeToMessage for automatic cleanup (avoids subscription leaks)
    if (GetMessageBus()) {
        SubscribeToMessage(EventTypes::RenderPauseEvent::TYPE,
            [this](const EventBus::BaseEventMessage& msg) {
                const auto& event = static_cast<const EventTypes::RenderPauseEvent&>(msg);
                if (event.pauseReason == EventTypes::RenderPauseEvent::Reason::SwapChainRecreation) {
                    if (event.pauseAction == EventTypes::RenderPauseEvent::Action::PAUSE_START) {
                        SetFlag(NodeFlags::Paused);
                        NODE_LOG_DEBUG("DescriptorSetNode: Rendering paused (swapchain recreation)");
                    } else {
                        ClearFlag(NodeFlags::Paused);
                        NODE_LOG_DEBUG("DescriptorSetNode: Rendering resumed");
                    }
                }
                return false;  // Don't consume message
            }
        );
    }
}

void DescriptorSetNode::SetupDeviceAndShaderBundle(TypedCompileContext& ctx, std::shared_ptr<ShaderManagement::ShaderDataBundle>& outShaderBundle) {
    // Access device input (compile-time dependency)
    VulkanDevice* devicePtr = ctx.In(DescriptorSetNodeConfig::VULKAN_DEVICE_IN);
    if (devicePtr == nullptr) {
        throw std::runtime_error("DescriptorSetNode: VulkanDevice input is null");
    }

    // Set base class device member for cleanup tracking
    SetDevice(devicePtr);

    // Phase 2: Read ShaderDataBundle from input (now shared_ptr)
    outShaderBundle = ctx.In(DescriptorSetNodeConfig::SHADER_DATA_BUNDLE);
    if (!outShaderBundle) {
        throw std::runtime_error("DescriptorSetNode: ShaderDataBundle input is null");
    }

    NODE_LOG_INFO("[DescriptorSetNode::Compile] Received ShaderDataBundle: " + outShaderBundle->GetProgramName());
}

void DescriptorSetNode::RegisterDescriptorCacher() {
    // Get MainCacher from owning graph
    auto& mainCacher = GetOwningGraph()->GetMainCacher();

    // Register DescriptorCacher (idempotent - safe to call multiple times)
    if (!mainCacher.IsRegistered(typeid(CashSystem::DescriptorWrapper))) {
        mainCacher.RegisterCacher<
            CashSystem::DescriptorCacher,
            CashSystem::DescriptorWrapper,
            CashSystem::DescriptorCreateParams
        >(
            typeid(CashSystem::DescriptorWrapper),
            "Descriptor",
            true  // device-dependent
        );
        NODE_LOG_DEBUG("DescriptorSetNode: Registered DescriptorCacher");
    }

    // Cache the cacher reference for use throughout node lifetime
    descriptorCacher = mainCacher.GetCacher<
        CashSystem::DescriptorCacher,
        CashSystem::DescriptorWrapper,
        CashSystem::DescriptorCreateParams
    >(typeid(CashSystem::DescriptorWrapper), device);

    if (descriptorCacher) {
        NODE_LOG_INFO("DescriptorSetNode: Descriptor cache ready");
        // TODO: Implement descriptor caching
    }
}

void DescriptorSetNode::CreateDescriptorSetLayout(const ShaderManagement::ShaderDataBundle& shaderBundle) {
    const auto layoutParams = CashSystem::ReflectedSetLayoutParams(shaderBundle, device);
    for (const auto& binding : layoutParams.manualBindings) {
        NODE_LOG_DEBUG("[DescriptorSetNode::CreateLayout] Binding " + std::to_string(binding.binding) +
                      ": type=" + std::to_string(binding.descriptorType) +
                      ", count=" + std::to_string(binding.descriptorCount) +
                      ", stages=0x" + std::to_string(binding.stageFlags));
    }

    auto* setLayoutCacher = ::RenderGraph::NodeHelpers::RegisterCacherIfNeeded<
        CashSystem::DescriptorSetLayoutCacher,
        CashSystem::DescriptorSetLayoutWrapper,
        CashSystem::DescriptorSetLayoutCreateParams
    >(GetOwningGraph(), device, "DescriptorSetLayout");
    setLayoutWrapper = setLayoutCacher->GetOrCreate(layoutParams);
    if (!setLayoutWrapper || setLayoutWrapper->layout == VK_NULL_HANDLE) {
        throw std::runtime_error("DescriptorSetNode: Failed to create descriptor set layout from reflection");
    }
    descriptorSetLayout = setLayoutWrapper->layout;

    NODE_LOG_INFO("[DescriptorSetNode::CreateLayout] Created descriptor set layout from reflection");
    NODE_LOG_DEBUG("[DescriptorSetNode::CreateLayout] Layout handle: " + std::to_string(reinterpret_cast<uint64_t>(descriptorSetLayout)));
}

void DescriptorSetNode::CreateDescriptorPool(const ShaderManagement::ShaderDataBundle& shaderBundle, uint32_t imageCount) {
    // Phase 5: Use helper function to calculate descriptor pool sizes from reflection
    // Phase 0.4: Multiply maxSets by imageCount for per-image descriptor sets
    std::vector<VkDescriptorPoolSize> poolSizes = CashSystem::CalculateDescriptorPoolSizes(
        shaderBundle,
        0,  // setIndex
        imageCount   // maxSets (per-image)
    );

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
    poolInfo.pPoolSizes = poolSizes.data();
    poolInfo.maxSets = imageCount; // Phase 0.4: Per-image descriptor sets

    VkResult result = vkCreateDescriptorPool(
        device->device,
        &poolInfo,
        nullptr,
        &descriptorPool
    );

    VK_CHECK_THROW(result, "DescriptorSetNode: Failed to create descriptor pool");

    NODE_LOG_DEBUG("[DescriptorSetNode::CreatePool] Created descriptor pool: " + std::to_string(reinterpret_cast<uint64_t>(descriptorPool)));
}

void DescriptorSetNode::AllocateDescriptorSets(uint32_t imageCount) {
    // Phase 0.4: Allocate per-swapchain-image descriptor sets to prevent invalidation
    // This avoids the validation error: "vkUpdateDescriptorSets invalidates command buffers"
    descriptorSets.resize(imageCount);

    std::vector<VkDescriptorSetLayout> layouts(imageCount, descriptorSetLayout);
    VkDescriptorSetAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocInfo.descriptorPool = descriptorPool;
    allocInfo.descriptorSetCount = imageCount;
    allocInfo.pSetLayouts = layouts.data();

    VkResult result = vkAllocateDescriptorSets(
        device->device,
        &allocInfo,
        descriptorSets.data()
    );

    VK_CHECK_THROW(result, "DescriptorSetNode: Failed to allocate descriptor sets");

    NODE_LOG_INFO("[DescriptorSetNode::AllocateSets] Allocated " + std::to_string(imageCount) + " descriptor sets (per-image)");
}

void DescriptorSetNode::TypedCompileImpl(TypedCompileContext& ctx) {
    NODE_LOG_INFO("Compile: DescriptorSetNode (Phase 2: using reflection data from ShaderDataBundle)");

    // Setup device and get shader bundle
    std::shared_ptr<ShaderManagement::ShaderDataBundle> shaderBundle;
    SetupDeviceAndShaderBundle(ctx, shaderBundle);

    // Register descriptor cacher
    RegisterDescriptorCacher();

    // Phase 2: Extract descriptor sets from reflection (we'll use set 0 for now)
    auto descriptorBindings = shaderBundle->GetDescriptorSet(0);

    if (descriptorBindings.empty()) {
        throw std::runtime_error("DescriptorSetNode: No descriptor bindings found in ShaderDataBundle set 0");
    }

    NODE_LOG_INFO("[DescriptorSetNode::Compile] Found " + std::to_string(descriptorBindings.size()) + " descriptor bindings in set 0");

    // Create descriptor set layout from shader reflection
    CreateDescriptorSetLayout(*shaderBundle);

    // Get swapchain image count for per-image resource allocation.
    // Read swapChainImageCount from the SwapChainPublicVariables pointer (canonical pattern,
    // matching ComputeDispatchNode / GeometryRenderNode) instead of a field-extracted scalar.
    Vixen::Vulkan::Resources::IRenderTarget* swapchainInfo = ctx.In(DescriptorSetNodeConfig::SWAPCHAIN_INFO);
    if (!swapchainInfo) {
        throw std::runtime_error("DescriptorSetNode: SwapChain info is null");
    }
    uint32_t imageCount = swapchainInfo->GetImageCount();

    if (imageCount == 0) {
        throw std::runtime_error("DescriptorSetNode: swapChainImageCount is 0");
    }

    // Descriptor SET OBJECTS + their per-frame scratch info arrays are allocated at the flight-ring
    // depth (see DESCRIPTOR_SET_RING_DEPTH note above), NOT imageCount. imageCount is still read
    // above (validated non-zero) as the swapchain-image count for the imageIndex fallback; the set
    // ring is sized to the flight count so FrameSyncNode's completion timeline guards the same slots.
    const uint32_t setRingDepth = DESCRIPTOR_SET_RING_DEPTH;
    NODE_LOG_INFO("[DescriptorSetNode::Compile] Creating " + std::to_string(setRingDepth) +
                  " per-frame descriptor sets (flight-ring depth; swapchain imageCount=" +
                  std::to_string(imageCount) + ")");

    // Create descriptor pool
    CreateDescriptorPool(*shaderBundle, setRingDepth);

    // Allocate descriptor sets
    AllocateDescriptorSets(setRingDepth);

    // Phase H: Bind Dependency (static) descriptors in Compile
    // Execute (transient) descriptors bound per-frame in Execute
    // DescriptorResourceEntry contains: handle + slotRole + debugCapture
    auto descriptorResources = ctx.In(DescriptorSetNodeConfig::DESCRIPTOR_RESOURCES);

    // Debug: Log received slot roles (now embedded in entries)
    NODE_LOG_DEBUG("[DescriptorSetNode::Compile] Received " + std::to_string(descriptorResources.size()) + " resource entries:");
    for (size_t i = 0; i < descriptorResources.size(); ++i) {
        uint8_t roleVal = static_cast<uint8_t>(descriptorResources[i].slotRole);
        NODE_LOG_DEBUG("  Binding " + std::to_string(i) + ": role=" + std::to_string(roleVal) +
                      " (Dependency=" + std::to_string(roleVal & static_cast<uint8_t>(SlotRole::Dependency)) +
                      ", Execute=" + std::to_string(roleVal & static_cast<uint8_t>(SlotRole::Execute)) + ")");
    }

    // Initialize persistent descriptor info storage (node scope for lifetime). Sized to the set
    // ring depth so each set object has its own scratch info sub-vector (indexed by setIndex).
    perFrameImageInfos.resize(setRingDepth);
    perFrameBufferInfos.resize(setRingDepth);

    // Defer ALL descriptor binding to Execute phase
    // PostCompile hooks populate resources AFTER CompileImpl completes,
    // so resources aren't available yet during Compile phase
    // First Execute will bind both Dependency and Execute descriptors together
    NODE_LOG_DEBUG("[DescriptorSetNode::Compile] Deferring ALL descriptor binding to Execute phase (resources populated by PostCompile hooks)");

    // Mark that we need to bind Dependency descriptors on first Execute
    SetFlag(NodeFlags::NeedsInitialBind);

    NODE_LOG_INFO("[DescriptorSetNode::Compile] Descriptor sets created (binding deferred to Execute)");

    // Set outputs
    ctx.Out(DescriptorSetNodeConfig::DESCRIPTOR_SET_LAYOUT, descriptorSetLayout);
    ctx.Out(DescriptorSetNodeConfig::DESCRIPTOR_POOL, descriptorPool);
    ctx.Out(DescriptorSetNodeConfig::DESCRIPTOR_SETS, descriptorSets); 
    ctx.Out(DescriptorSetNodeConfig::VULKAN_DEVICE_OUT, device);

    NODE_LOG_DEBUG("[DescriptorSetNode::Compile] Outputs set successfully");
}

void DescriptorSetNode::TypedExecuteImpl(TypedExecuteContext& ctx) {
    // Skip execution during swapchain recreation to prevent descriptor access violations
    if (IsPaused()) {
        NODE_LOG_DEBUG("[DescriptorSetNode::Execute] Skipping frame (rendering paused)");
        return;
    }

    // Get current image index (selects the swapchain-image-derived VIEWS to write) and the
    // frame-in-flight index (selects the SET OBJECT to write into).
    uint32_t imageIndex = ctx.In(DescriptorSetNodeConfig::IMAGE_INDEX);
    uint32_t currentFrameIndex = ctx.In(DescriptorSetNodeConfig::CURRENT_FRAME_INDEX);

    // The descriptor SET OBJECTS are now frame-indexed at flight-ring depth. Select the set to
    // update by frameIndex when CURRENT_FRAME_INDEX is wired (main graph), else fall back to
    // imageIndex (demo graphs that leave the optional slot unconnected). Consumers binding these
    // sets use the SAME fallback (their own CURRENT_FRAME_INDEX connectivity), so the index matches.
    const bool frameIndexWired =
        NodeInstance::GetInput(DescriptorSetNodeConfig::CURRENT_FRAME_INDEX_Slot::index, 0) != nullptr;
    const uint32_t setIndex = frameIndexWired ? currentFrameIndex : imageIndex;

    // Honor the out-of-date skip sentinel from SwapChainNode (UINT32_MAX = no image this frame).
    // Guard the imageIndex (swapchain views) AND the setIndex (set-object ring) separately.
    if (imageIndex == UINT32_MAX || setIndex >= descriptorSets.size()) {
        NODE_LOG_WARNING("DescriptorSetNode: Invalid image/frame index - skipping frame");
        return;
    }

    // Get descriptor inputs
    // DescriptorResourceEntry contains: handle + slotRole + debugCapture
    auto shaderBundle = ctx.In(DescriptorSetNodeConfig::SHADER_DATA_BUNDLE);
    auto descriptorResources = ctx.In(DescriptorSetNodeConfig::DESCRIPTOR_RESOURCES);
    // Required input (see CompileImpl); pass through so HandleStorageImage can check
    // IRenderTarget::SupportsStorageImage() before binding a swapchain-derived VkImageView as
    // VK_DESCRIPTOR_TYPE_STORAGE_IMAGE (VUID-VkWriteDescriptorSet-descriptorType-00339).
    Vixen::Vulkan::Resources::IRenderTarget* swapchainInfo = ctx.In(DescriptorSetNodeConfig::SWAPCHAIN_INFO);

    NODE_LOG_DEBUG("[DescriptorSetNode::Execute] Frame " + std::to_string(imageIndex) +
                  " - Received DESCRIPTOR_RESOURCES with " + std::to_string(descriptorResources.size()) + " entries:");
    for (size_t i = 0; i < descriptorResources.size(); ++i) {
        const auto& entry = descriptorResources[i];
        const auto variant = entry.GetHandle();  // Lazy extraction
        NODE_LOG_DEBUG("  Binding " + std::to_string(i) + ": " +
                      (std::holds_alternative<std::monostate>(variant) ? "monostate" :
                       std::holds_alternative<VkImageView>(variant) ? "VkImageView" :
                       std::holds_alternative<VkBuffer>(variant) ? "VkBuffer" :
                       std::holds_alternative<VkSampler>(variant) ? "VkSampler" : "unknown") +
                      ", role=" + std::to_string(static_cast<uint8_t>(entry.slotRole)));
    }

    if (!shaderBundle || descriptorResources.empty()) {
        return;
    }

    auto descriptorBindings = shaderBundle->GetDescriptorSet(0);
    if (descriptorBindings.empty()) {
        return;
    }

    // On first execute after Compile, bind all Dependency descriptors for all frames
    if (HasFlag(NodeFlags::NeedsInitialBind)) {
        NODE_LOG_DEBUG("[DescriptorSetNode::Execute] First execute - binding Dependency descriptors for all frames");

        for (uint32_t i = 0; i < static_cast<uint32_t>(descriptorSets.size()); i++) {
            // Dependency descriptors are static (not swapchain-image-derived), so setIndex and the
            // view index are both i here — this pre-binds every set object in the ring once.
            auto dependencyWrites = BuildDescriptorWrites(i, i, descriptorResources, descriptorBindings,
                                                         perFrameImageInfos[i], perFrameBufferInfos[i],
                                                         SlotRole::Dependency, swapchainInfo);
            if (!dependencyWrites.empty()) {
#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
                for (const auto& dw : dependencyWrites) {
                    uint64_t infoPtr = dw.pBufferInfo ? reinterpret_cast<uint64_t>(dw.pBufferInfo)
                                                       : reinterpret_cast<uint64_t>(dw.pImageInfo);
                    ::Vixen::RenderGraph::Debug::DescriptorResourceRegistry::GetRegistry().RecordEvent(
                        ::Vixen::RenderGraph::Debug::ResourceEventType::BoundToDescriptor,
                        Debug::InvalidTrackingId, dw.dstBinding, infoPtr,
                        dw.pBufferInfo ? "VkWriteDescriptorSet(buffer)" : "VkWriteDescriptorSet(image)",
                        GetInstanceName(),
                        "vkUpdateDescriptorSets-Dependency frame=" + std::to_string(i));
                }
#endif
                VIXEN_FRAME_COUNT(DescriptorUpdates, 1);
                vkUpdateDescriptorSets(GetDevice()->device, static_cast<uint32_t>(dependencyWrites.size()), dependencyWrites.data(), 0, nullptr);
                NODE_LOG_DEBUG("[DescriptorSetNode::Execute] Bound " + std::to_string(dependencyWrites.size()) + " Dependency descriptor(s) for frame " + std::to_string(i));
            }
        }
        ClearFlag(NodeFlags::NeedsInitialBind);
    }

    // Build writes for Execute (transient) bindings for the current frame. setIndex selects the SET
    // OBJECT + its scratch info sub-vectors (frame-indexed); imageIndex selects the swapchain-image-
    // derived VIEW values written into that set (image-indexed) — passed as the separate view index.
    NODE_LOG_DEBUG("[DescriptorSetNode::Execute] Building Execute writes for set " + std::to_string(setIndex) +
                  " (image " + std::to_string(imageIndex) + ")");
    auto writes = BuildDescriptorWrites(setIndex, imageIndex, descriptorResources, descriptorBindings,
                                       perFrameImageInfos[setIndex], perFrameBufferInfos[setIndex],
                                       SlotRole::Execute, swapchainInfo);

    // DEBUG: Use INFO level to see in console
    static int debugFrameCount = 0;
    if (debugFrameCount++ < 10) {
        NODE_LOG_INFO("[DescriptorSetNode::Execute] Frame " + std::to_string(imageIndex) +
                      ": BuildDescriptorWrites returned " + std::to_string(writes.size()) + " Execute writes");
        // Show binding 0 (outputImage) status
        if (!descriptorResources.empty()) {
            const auto& entry0 = descriptorResources[0];
            const auto variant0 = entry0.GetHandle();  // Lazy extraction
            NODE_LOG_INFO("  Binding 0 (outputImage): " +
                std::string(std::holds_alternative<std::monostate>(variant0) ? "monostate" :
                std::holds_alternative<VkImageView>(variant0) ? "VkImageView" :
                std::holds_alternative<VkBuffer>(variant0) ? "VkBuffer" : "other") +
                ", role=" + std::to_string(static_cast<uint8_t>(entry0.slotRole)));
        }
    }

    if (!writes.empty()) {
        VIXEN_FRAME_COUNT(DescriptorUpdates, 1);
        vkUpdateDescriptorSets(GetDevice()->device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
        NODE_LOG_DEBUG("[DescriptorSetNode::Execute] Updated " + std::to_string(writes.size()) +
                      " Execute descriptor(s) for frame " + std::to_string(imageIndex));
    } else {
        NODE_LOG_DEBUG("[DescriptorSetNode::Execute] No Execute writes for frame " + std::to_string(imageIndex));
    }
}

VkSampler DescriptorSetNode::FindSamplerResource(
    const std::vector<DescriptorResourceEntry>& descriptorResources,
    uint32_t targetBinding
) {
    // First check the binding index itself
    if (targetBinding < descriptorResources.size()) {
        const auto handle = descriptorResources[targetBinding].GetHandle();  // Lazy extraction
        if (std::holds_alternative<VkSampler>(handle)) {
            return std::get<VkSampler>(handle);
        }
    }

    // Search all resources for a sampler (for combined image samplers)
    // The gatherer may have placed it elsewhere due to overwriting
    for (size_t i = 0; i < descriptorResources.size(); ++i) {
        const auto handle = descriptorResources[i].GetHandle();  // Lazy extraction
        if (std::holds_alternative<VkSampler>(handle)) {
            // Found a sampler - assume it's for this combined sampler binding
            // TODO: Better tracking of which sampler belongs to which binding
            return std::get<VkSampler>(handle);
        }
    }

    return VK_NULL_HANDLE;
}

bool DescriptorSetNode::ValidateAndFilterBinding(
    const ShaderManagement::SpirvDescriptorBinding& binding,
    const std::vector<DescriptorResourceEntry>& descriptorResources,
    SlotRole roleFilter
) {
    // Use binding.binding (shader binding number) to index into resources, not loop index
    if (binding.binding >= descriptorResources.size()) {
        NODE_LOG_DEBUG("[DescriptorSetNode::ValidateAndFilterBinding] WARNING: Binding " +
                      std::to_string(binding.binding) + " (" + binding.name + ") exceeds resource array size " +
                      std::to_string(descriptorResources.size()));
        return false;
    }

    // Get the entry (contains handle + slotRole + debugCapture)
    const auto& entry = descriptorResources[binding.binding];

    // Filter by slot role FIRST - this determines which descriptors to bind in this pass
    // Support combined roles (e.g., Dependency | Execute)
    // A binding matches the filter if it has ANY of the filter's flags set
    SlotRole bindingRole = entry.slotRole;
    uint8_t bindingFlags = static_cast<uint8_t>(bindingRole);
    uint8_t filterFlags = static_cast<uint8_t>(roleFilter);

    // Check if binding has any of the filter flags
    // For Dependency filter (1): matches roles 1 (Dependency) or 3 (Dependency|Execute)
    // For Execute filter (2): matches roles 2 (Execute) or 3 (Dependency|Execute)
    bool matchesFilter = (bindingFlags & filterFlags) != 0;

    NODE_LOG_DEBUG("[ValidateAndFilterBinding] Binding " + std::to_string(binding.binding) +
                  " (" + binding.name + "): role=" + std::to_string(bindingFlags) +
                  ", filter=" + std::to_string(filterFlags) +
                  ", matches=" + (matchesFilter ? "YES" : "NO"));

    if (!matchesFilter) {
        return false;  // Skip this binding - doesn't match filter
    }

    // THEN check resource variant - only after role filtering
    const auto resourceVariant = entry.GetHandle();  // Lazy extraction

    NODE_LOG_DEBUG("[ValidateAndFilterBinding] Binding " + std::to_string(binding.binding) +
                  " (" + binding.name + ") resource type: " +
                  (std::holds_alternative<std::monostate>(resourceVariant) ? "monostate" :
                   std::holds_alternative<VkImageView>(resourceVariant) ? "VkImageView" :
                   std::holds_alternative<VkBuffer>(resourceVariant) ? "VkBuffer" :
                   std::holds_alternative<VkSampler>(resourceVariant) ? "VkSampler" : "unknown"));

    // Only Execute-only slots should be monostate during Dependency binding
    // If we reach here, the binding passed the role filter, so monostate indicates a real missing resource
    if (std::holds_alternative<std::monostate>(resourceVariant)) {
        NODE_LOG_DEBUG("[ValidateAndFilterBinding] Skipping binding " + std::to_string(binding.binding) +
                      " - placeholder not yet populated (Execute-only resource not set)");
        return false;
    }

    return true;
}

void DescriptorSetNode::HandleStorageImage(
    const ShaderManagement::SpirvDescriptorBinding& binding,
    const DescriptorHandleVariant& resourceVariant,
    uint32_t imageIndex,
    VkWriteDescriptorSet& write,
    std::vector<VkDescriptorImageInfo>& imageInfos,
    std::vector<VkWriteDescriptorSet>& writes,
    const DescriptorResourceEntry* entry,
    Vixen::Vulkan::Resources::IRenderTarget* swapchainInfo
) {
    NODE_LOG_DEBUG("[HandleStorageImage] Binding " + std::to_string(binding.binding) + " (" + binding.name + ")");

    // Both branches below can end up binding an image that ultimately came from swapchainInfo
    // (the SWAPCHAIN_INFO input) as VK_DESCRIPTOR_TYPE_STORAGE_IMAGE. swapchainInfo's negotiated
    // usage flags may be a strict subset of what was requested -- e.g. the swapchain silently
    // drops VK_IMAGE_USAGE_STORAGE_BIT when the negotiated surface format lacks
    // VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT (common on software rasterizers / some layered
    // drivers). Binding such an image as STORAGE_IMAGE anyway is
    // VUID-VkWriteDescriptorSet-descriptorType-00339 -- some drivers (lavapipe, Dozen) segfault
    // inside vkUpdateDescriptorSets/vkQueueSubmit rather than erroring cleanly, so this MUST be
    // caught here (an "easy check" helper -- IRenderTarget::SupportsStorageImage() -- exists
    // specifically so every STORAGE_IMAGE-binding call site can guard itself the same way).
    // swapchainInfo is null only when this node genuinely has no swapchain input (offscreen-only
    // graphs) -- skip the check in that case rather than block a legitimately swapchain-free path.
    if (swapchainInfo && !swapchainInfo->SupportsStorageImage()) {
        NODE_LOG_ERROR("[HandleStorageImage] Binding " + std::to_string(binding.binding) +
                      " (" + binding.name + ") wants to bind an image as STORAGE_IMAGE, but this "
                      "graph's swapchain images were created WITHOUT VK_IMAGE_USAGE_STORAGE_BIT "
                      "(negotiated surface format lacks VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT -- "
                      "typical on software rasterizers). Skipping this write to avoid "
                      "VUID-VkWriteDescriptorSet-descriptorType-00339. The compute pipeline cannot "
                      "write directly to this swapchain on this device/format; render to an "
                      "intermediate storage-capable image and blit/copy to the swapchain instead.");
        return;
    }

    // Storage images don't need samplers
    // Check for SwapChainPublicInfo (per-frame image views)
    if (auto* swapchainPtr = std::get_if<SwapChainPublicVariables*>(&resourceVariant)) {
        SwapChainPublicVariables* sc = *swapchainPtr;
        if (sc && imageIndex < sc->colorBuffers.size()) {
            VkDescriptorImageInfo imageInfo{};
            imageInfo.imageView = sc->colorBuffers[imageIndex].view;
            imageInfo.sampler = VK_NULL_HANDLE;
            imageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            imageInfos.push_back(imageInfo);
            write.pImageInfo = &imageInfos.back();
            writes.push_back(write);
            NODE_LOG_DEBUG("[HandleStorageImage] Created write for SwapChainPublicVariables, imageView=" +
                          std::to_string(reinterpret_cast<uint64_t>(imageInfo.imageView)));
#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
            Debug::TrackingId trackingId = entry ? entry->debugMetadata.trackingId : Debug::InvalidTrackingId;
            TRACK_HANDLE_BOUND(trackingId, binding.binding,
                             reinterpret_cast<uint64_t>(imageInfo.imageView),
                             "VkImageView(swapchain)",
                             GetInstanceName() + "::HandleStorageImage");
#endif
        } else {
            NODE_LOG_DEBUG("[HandleStorageImage] WARNING: SwapChainPublicVariables null or imageIndex out of range");
        }
    }
    // Direct VkImageView (single image, same for all frames)
    else if (std::holds_alternative<VkImageView>(resourceVariant)) {
        VkImageView imageView = std::get<VkImageView>(resourceVariant);
        VkDescriptorImageInfo imageInfo{};
        imageInfo.imageView = imageView;
        imageInfo.sampler = VK_NULL_HANDLE;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        imageInfos.push_back(imageInfo);
        write.pImageInfo = &imageInfos.back();
        writes.push_back(write);
        NODE_LOG_DEBUG("[HandleStorageImage] Created write for VkImageView=" +
                      std::to_string(reinterpret_cast<uint64_t>(imageView)));
#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
        Debug::TrackingId trackingId = entry ? entry->debugMetadata.trackingId : Debug::InvalidTrackingId;
        TRACK_HANDLE_BOUND(trackingId, binding.binding,
                         reinterpret_cast<uint64_t>(imageView),
                         "VkImageView",
                         GetInstanceName() + "::HandleStorageImage");
#endif
    }
}

void DescriptorSetNode::HandleSampledImage(
    const ShaderManagement::SpirvDescriptorBinding& binding,
    const DescriptorHandleVariant& resourceVariant,
    uint32_t imageIndex,
    VkWriteDescriptorSet& write,
    std::vector<VkDescriptorImageInfo>& imageInfos,
    std::vector<VkWriteDescriptorSet>& writes,
    const DescriptorResourceEntry* entry
) {
    // Sampled images are used with separate samplers
    // Samplers should be in the same descriptor set (validated by ShaderDataBundle)
    VkImageView imageView = VK_NULL_HANDLE;

    // Check for SwapChainPublicInfo (per-frame image views)
    if (auto* swapchainPtr = std::get_if<SwapChainPublicVariables*>(&resourceVariant)) {
        SwapChainPublicVariables* sc = *swapchainPtr;
        if (sc && imageIndex < sc->colorBuffers.size()) {
            imageView = sc->colorBuffers[imageIndex].view;
        }
    }
    // Direct VkImageView (single image, same for all frames)
    else if (std::holds_alternative<VkImageView>(resourceVariant)) {
        imageView = std::get<VkImageView>(resourceVariant);
    }

    if (imageView != VK_NULL_HANDLE) {
        VkDescriptorImageInfo imageInfo{};
        imageInfo.imageView = imageView;
        imageInfo.sampler = VK_NULL_HANDLE;  // Sampled images don't include sampler
        // The graph's images stay in GENERAL (storage writers, one-time transitions); a sampled
        // view of one is read in GENERAL too, as the generated-system manifest declares.
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        imageInfos.push_back(imageInfo);
        write.pImageInfo = &imageInfos.back();
        writes.push_back(write);

        NODE_LOG_DEBUG("[DescriptorSetNode::HandleSampledImage] Bound SAMPLED_IMAGE '" +
                      binding.name + "' at binding " + std::to_string(binding.binding) +
                      " (sampler should be separate)");
#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
        Debug::TrackingId trackingId = entry ? entry->debugMetadata.trackingId : Debug::InvalidTrackingId;
        TRACK_HANDLE_BOUND(trackingId, binding.binding,
                         reinterpret_cast<uint64_t>(imageView),
                         "VkImageView(sampled)",
                         GetInstanceName() + "::HandleSampledImage");
#endif
    }
}

void DescriptorSetNode::HandleSampler(
    const ShaderManagement::SpirvDescriptorBinding& binding,
    const DescriptorHandleVariant& resourceVariant,
    VkWriteDescriptorSet& write,
    std::vector<VkDescriptorImageInfo>& imageInfos,
    std::vector<VkWriteDescriptorSet>& writes,
    const DescriptorResourceEntry* entry
) {
    // Standalone sampler descriptor (no image)
    if (std::holds_alternative<VkSampler>(resourceVariant)) {
        VkSampler sampler = std::get<VkSampler>(resourceVariant);
        if (sampler == VK_NULL_HANDLE) return;
        VkDescriptorImageInfo imageInfo{};
        imageInfo.sampler = sampler;
        imageInfo.imageView = VK_NULL_HANDLE;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imageInfos.push_back(imageInfo);
        write.pImageInfo = &imageInfos.back();
        writes.push_back(write);
#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
        Debug::TrackingId trackingId = entry ? entry->debugMetadata.trackingId : Debug::InvalidTrackingId;
        TRACK_HANDLE_BOUND(trackingId, binding.binding,
                         reinterpret_cast<uint64_t>(sampler),
                         "VkSampler",
                         GetInstanceName() + "::HandleSampler");
#endif
    }
    // Handle vector of samplers (for array bindings)
    else if (std::holds_alternative<std::vector<VkSampler>>(resourceVariant)) {
        const auto& samplerArray = std::get<std::vector<VkSampler>>(resourceVariant);
        const bool complete = std::find(samplerArray.begin(), samplerArray.end(), VkSampler{VK_NULL_HANDLE}) ==
                              samplerArray.end();
        if (!samplerArray.empty() && complete) {
            // For array bindings, create one write with multiple samplers
            size_t startIdx = imageInfos.size();
            for (const auto& sampler : samplerArray) {
                VkDescriptorImageInfo imageInfo{};
                imageInfo.sampler = sampler;
                imageInfo.imageView = VK_NULL_HANDLE;
                imageInfo.imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                imageInfos.push_back(imageInfo);
            }
            write.pImageInfo = &imageInfos[startIdx];
            write.descriptorCount = static_cast<uint32_t>(samplerArray.size());
            writes.push_back(write);
#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
            Debug::TrackingId trackingId = entry ? entry->debugMetadata.trackingId : Debug::InvalidTrackingId;
            TRACK_HANDLE_BOUND(trackingId, binding.binding,
                             samplerArray.size(),
                             "std::vector<VkSampler>",
                             GetInstanceName() + "::HandleSampler");
#endif
        }
    }
}

void DescriptorSetNode::HandleCombinedImageSampler(
    const ShaderManagement::SpirvDescriptorBinding& binding,
    const DescriptorHandleVariant& resourceVariant,
    const std::vector<DescriptorResourceEntry>& descriptorResources,
    uint32_t imageIndex,
    size_t bindingIdx,
    VkWriteDescriptorSet& write,
    std::vector<VkDescriptorImageInfo>& imageInfos,
    std::vector<VkWriteDescriptorSet>& writes,
    const DescriptorResourceEntry* entry
) {
    // Handle combined image sampler (image + sampler)
    // Check for ImageSamplerPair first (new type-safe approach)
    NODE_LOG_DEBUG("[DescriptorSetNode::HandleCombinedImageSampler] COMBINED_IMAGE_SAMPLER binding " +
                  std::to_string(binding.binding) + " (" + binding.name + "), variant index=" +
                  std::to_string(resourceVariant.index()));

    if (std::holds_alternative<ImageSamplerPair>(resourceVariant)) {
        const ImageSamplerPair& pair = std::get<ImageSamplerPair>(resourceVariant);

        NODE_LOG_DEBUG("[DescriptorSetNode::HandleCombinedImageSampler] Extracted ImageSamplerPair: imageView=" +
                      std::to_string(reinterpret_cast<uint64_t>(pair.imageView)) + ", sampler=" +
                      std::to_string(reinterpret_cast<uint64_t>(pair.sampler)));

        VkDescriptorImageInfo imageInfo{};
        imageInfo.imageView = pair.imageView;
        imageInfo.sampler = pair.sampler;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        imageInfos.push_back(imageInfo);
        write.pImageInfo = &imageInfos.back();
        writes.push_back(write);

        NODE_LOG_DEBUG("[DescriptorSetNode::HandleCombinedImageSampler] Bound COMBINED_IMAGE_SAMPLER '" +
                      binding.name + "' at binding " + std::to_string(binding.binding) +
                      " (imageView=" + std::to_string(reinterpret_cast<uint64_t>(pair.imageView)) +
                      ", sampler=" + std::to_string(reinterpret_cast<uint64_t>(pair.sampler)) + ")");
#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
        Debug::TrackingId trackingId = entry ? entry->debugMetadata.trackingId : Debug::InvalidTrackingId;
        TRACK_HANDLE_BOUND(trackingId, binding.binding,
                         reinterpret_cast<uint64_t>(pair.imageView),
                         "ImageSamplerPair",
                         GetInstanceName() + "::HandleCombinedImageSampler");
#endif
    }
    // Fallback: Legacy approach with separate ImageView and Sampler resources
    else if (std::holds_alternative<VkImageView>(resourceVariant)) {
        VkImageView imageView = std::get<VkImageView>(resourceVariant);

        // Find paired sampler resource using helper
        VkSampler sampler = FindSamplerResource(descriptorResources, binding.binding);

        VkDescriptorImageInfo imageInfo{};
        imageInfo.imageView = imageView;
        imageInfo.sampler = sampler;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        imageInfos.push_back(imageInfo);
        write.pImageInfo = &imageInfos.back();
        writes.push_back(write);

        NODE_LOG_DEBUG("[DescriptorSetNode::HandleCombinedImageSampler] Bound COMBINED_IMAGE_SAMPLER '" +
                      binding.name + "' at binding " + std::to_string(binding.binding) +
                      " (imageView=" + std::to_string(reinterpret_cast<uint64_t>(imageView)) +
                      ", sampler=" + std::to_string(reinterpret_cast<uint64_t>(sampler)) + ") [legacy]");
#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
        Debug::TrackingId trackingId = entry ? entry->debugMetadata.trackingId : Debug::InvalidTrackingId;
        TRACK_HANDLE_BOUND(trackingId, binding.binding,
                         reinterpret_cast<uint64_t>(imageView),
                         "VkImageView(legacy_combined)",
                         GetInstanceName() + "::HandleCombinedImageSampler");
#endif

        if (sampler == VK_NULL_HANDLE) {
            NODE_LOG_WARNING("[DescriptorSetNode::HandleCombinedImageSampler] Combined image sampler at binding " +
                          std::to_string(binding.binding) + " has no sampler (VK_NULL_HANDLE)");
        }
    }
    // Handle array of combined image samplers
    // Expect vector<VkImageView> followed by vector<VkSampler>
    else if (std::holds_alternative<std::vector<VkImageView>>(resourceVariant)) {
        const auto& imageViewArray = std::get<std::vector<VkImageView>>(resourceVariant);
        std::vector<VkSampler> samplerArray;

        // Try to get sampler array from next slot
        if (bindingIdx + 1 < descriptorResources.size()) {
            const auto nextHandle = descriptorResources[bindingIdx + 1].GetHandle();  // Lazy extraction
            if (std::holds_alternative<std::vector<VkSampler>>(nextHandle)) {
                samplerArray = std::get<std::vector<VkSampler>>(nextHandle);
            }
        }

        if (!imageViewArray.empty()) {
            size_t startIdx = imageInfos.size();
            for (size_t i = 0; i < imageViewArray.size(); i++) {
                VkDescriptorImageInfo imageInfo{};
                imageInfo.imageView = imageViewArray[i];
                imageInfo.sampler = (i < samplerArray.size()) ? samplerArray[i] : VK_NULL_HANDLE;
                imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                imageInfos.push_back(imageInfo);
            }
            write.pImageInfo = &imageInfos[startIdx];
            write.descriptorCount = static_cast<uint32_t>(imageViewArray.size());
            writes.push_back(write);
#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
            Debug::TrackingId trackingId = entry ? entry->debugMetadata.trackingId : Debug::InvalidTrackingId;
            TRACK_HANDLE_BOUND(trackingId, binding.binding,
                             imageViewArray.size(),
                             "std::vector<VkImageView>(combined)",
                             GetInstanceName() + "::HandleCombinedImageSampler");
#endif
        }
    }
}

void DescriptorSetNode::HandleBuffer(
    const ShaderManagement::SpirvDescriptorBinding& binding,
    const DescriptorHandleVariant& resourceVariant,
    VkWriteDescriptorSet& write,
    std::vector<VkDescriptorBufferInfo>& bufferInfos,
    std::vector<VkWriteDescriptorSet>& writes,
    const DescriptorResourceEntry* entry  // Optional: for tracking
) {
    if (std::holds_alternative<VkBuffer>(resourceVariant)) {
        VkBuffer buffer = std::get<VkBuffer>(resourceVariant);
        VkDescriptorBufferInfo bufferInfo{};
        bufferInfo.buffer = buffer;
        bufferInfo.offset = 0;
        bufferInfo.range = VK_WHOLE_SIZE;
        size_t oldCap = bufferInfos.capacity();
        bufferInfos.push_back(bufferInfo);
        write.pBufferInfo = &bufferInfos.back();
        if (bufferInfos.capacity() != oldCap) {
            NODE_LOG_WARNING("[HandleBuffer] bufferInfos reallocated during write construction (binding " +
                          std::to_string(binding.binding) + "): " + std::to_string(oldCap) + " -> " +
                          std::to_string(bufferInfos.capacity()) +
                          " - earlier writes' pBufferInfo pointers in this call may now be dangling");
        }
        writes.push_back(write);

#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
        // Track the binding event with full context
        Debug::TrackingId trackingId = entry ? entry->debugMetadata.trackingId : 0;
        TRACK_HANDLE_BOUND(trackingId, binding.binding,
                         reinterpret_cast<uint64_t>(buffer),
                         "VkBuffer",
                         GetInstanceName() + "::HandleBuffer");
#endif
    }
}

void DescriptorSetNode::HandleAccelerationStructure(
    const ShaderManagement::SpirvDescriptorBinding& binding,
    const DescriptorHandleVariant& resourceVariant,
    VkWriteDescriptorSet& write,
    std::vector<VkWriteDescriptorSetAccelerationStructureKHR>& accelInfos,
    std::vector<VkAccelerationStructureKHR>& accelHandles,
    std::vector<VkWriteDescriptorSet>& writes,
    const DescriptorResourceEntry* entry
) {
    if (std::holds_alternative<VkAccelerationStructureKHR>(resourceVariant)) {
        VkAccelerationStructureKHR accel = std::get<VkAccelerationStructureKHR>(resourceVariant);

        // Store the handle in a persistent vector (pointer must remain valid until vkUpdateDescriptorSets)
        accelHandles.push_back(accel);

        // Create acceleration structure write info
        VkWriteDescriptorSetAccelerationStructureKHR accelWriteInfo{};
        accelWriteInfo.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
        accelWriteInfo.accelerationStructureCount = 1;
        accelWriteInfo.pAccelerationStructures = &accelHandles.back();
        accelInfos.push_back(accelWriteInfo);

        // Chain the acceleration structure write info to the main write
        write.pNext = &accelInfos.back();
        write.descriptorCount = 1;
        writes.push_back(write);

        NODE_LOG_DEBUG("[HandleAccelerationStructure] Bound ACCELERATION_STRUCTURE '" +
                      binding.name + "' at binding " + std::to_string(binding.binding));
#if VIXEN_DEBUG_DESCRIPTOR_TRACKING
        Debug::TrackingId trackingId = entry ? entry->debugMetadata.trackingId : Debug::InvalidTrackingId;
        TRACK_HANDLE_BOUND(trackingId, binding.binding,
                         reinterpret_cast<uint64_t>(accel),
                         "VkAccelerationStructureKHR",
                         GetInstanceName() + "::HandleAccelerationStructure");
#endif
    }
}

std::vector<VkWriteDescriptorSet> DescriptorSetNode::BuildDescriptorWrites(
    uint32_t setIndex,
    uint32_t viewImageIndex,
    const std::vector<DescriptorResourceEntry>& descriptorResources,
    const std::vector<ShaderManagement::SpirvDescriptorBinding>& descriptorBindings,
    std::vector<VkDescriptorImageInfo>& imageInfos,
    std::vector<VkDescriptorBufferInfo>& bufferInfos,
    SlotRole roleFilter,
    Vixen::Vulkan::Resources::IRenderTarget* swapchainInfo
) {
    std::vector<VkWriteDescriptorSet> writes;
    writes.reserve(descriptorBindings.size());

    NODE_LOG_DEBUG("[BuildDescriptorWrites] Building writes for roleFilter=" + std::to_string(static_cast<uint8_t>(roleFilter)) +
                  " (Dependency=" + std::to_string(static_cast<uint8_t>(roleFilter) & static_cast<uint8_t>(SlotRole::Dependency)) +
                  ", Execute=" + std::to_string(static_cast<uint8_t>(roleFilter) & static_cast<uint8_t>(SlotRole::Execute)) +
                  "), " + std::to_string(descriptorBindings.size()) + " shader bindings");

    // CRITICAL: Reserve space to prevent reallocation during iteration
    // When vectors reallocate, all pointers (write.pImageInfo, write.pBufferInfo, pNext) become invalid
    // Reserve enough space for worst-case: all bindings could be image descriptors.
    // M5.2: imageInfos/bufferInfos are the caller's persistent perFrameImageInfos[i]/
    // perFrameBufferInfos[i] sub-vectors (one per swapchain image, reused every Execute). They must
    // be cleared here FIRST -- capacity is retained by clear(), so this call's reserve() below only
    // grows the buffer, it never shrinks it or invalidates already-empty storage. Without this, every
    // frame's Handle*() calls push_back() on top of every PRIOR frame's entries for that image index,
    // so the vectors (and vkUpdateDescriptorSets' pImageInfo/pBufferInfo working set) grow unbounded
    // for the life of the process. Mirrors the perFrameAccelInfos/perFrameAccelHandles clear() below,
    // which already got this right.
    imageInfos.clear();
    bufferInfos.clear();
    const size_t bufCapBeforeReserve = bufferInfos.capacity();
    imageInfos.reserve(descriptorBindings.size());
    bufferInfos.reserve(descriptorBindings.size());
    NODE_LOG_DEBUG("[BuildDescriptorWrites] bufferInfos reserve: size=" + std::to_string(bufferInfos.size()) +
                  ", capacity=" + std::to_string(bufCapBeforeReserve) + "->" + std::to_string(bufferInfos.capacity()));
    // Also clear and reserve acceleration structure storage (uses member vectors)
    perFrameAccelInfos.clear();
    perFrameAccelHandles.clear();
    perFrameAccelInfos.reserve(descriptorBindings.size());
    perFrameAccelHandles.reserve(descriptorBindings.size());

    for (size_t bindingIdx = 0; bindingIdx < descriptorBindings.size(); bindingIdx++) {
        const auto& binding = descriptorBindings[bindingIdx];

        NODE_LOG_DEBUG("[BuildDescriptorWrites] Processing binding " + std::to_string(binding.binding) + " (" + binding.name + ")");

        // Validate and filter binding (slotRole is now embedded in DescriptorResourceEntry)
        if (!ValidateAndFilterBinding(binding, descriptorResources, roleFilter)) {
            NODE_LOG_DEBUG("[BuildDescriptorWrites] Binding " + std::to_string(binding.binding) + " filtered out");
            continue;
        }

        NODE_LOG_DEBUG("[BuildDescriptorWrites] Binding " + std::to_string(binding.binding) + " passed filter, processing...");

        // Extract handle lazily from entry (GetHandle() queries current Resource state).
        // GetHandle() already records a TRACK_HANDLE_EXTRACTED event under
        // VIXEN_DEBUG_DESCRIPTOR_TRACKING (see DescriptorResourceEntry::GetHandle in
        // CompileTimeResourceSystem.h) - no separate print needed here.
        const auto& resourceEntry = descriptorResources[binding.binding];
        const auto resourceVariant = resourceEntry.GetHandle();

        // Initialize write descriptor. dstSet is the frame-indexed SET OBJECT (setIndex); the image
        // VALUES the handlers write into it are selected by viewImageIndex (image-indexed).
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = descriptorSets[setIndex];
        write.dstBinding = binding.binding;
        write.dstArrayElement = 0;
        write.descriptorType = binding.descriptorType;
        write.descriptorCount = 1;

        const size_t writtenBefore = writes.size();

        // Dispatch to type-specific handlers. The image handlers select the swapchain-image-derived
        // VIEW by viewImageIndex (image-indexed) — unchanged from before; only the SET OBJECT the
        // write targets (write.dstSet above) moved to setIndex.
        switch (binding.descriptorType) {
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                HandleStorageImage(binding, resourceVariant, viewImageIndex, write, imageInfos, writes, &resourceEntry, swapchainInfo);
                break;

            case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
                HandleSampledImage(binding, resourceVariant, viewImageIndex, write, imageInfos, writes, &resourceEntry);
                break;

            case VK_DESCRIPTOR_TYPE_SAMPLER:
                HandleSampler(binding, resourceVariant, write, imageInfos, writes, &resourceEntry);
                break;

            case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
                HandleCombinedImageSampler(binding, resourceVariant, descriptorResources, viewImageIndex, bindingIdx, write, imageInfos, writes, &resourceEntry);
                break;

            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                HandleBuffer(binding, resourceVariant, write, bufferInfos, writes, &resourceEntry);
                break;

            case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
                HandleAccelerationStructure(binding, resourceVariant, write, perFrameAccelInfos, perFrameAccelHandles, writes, &resourceEntry);
                break;

            default:
                // Unsupported or constant descriptor type - skip
                NODE_LOG_DEBUG("[BuildDescriptorWrites] Unsupported descriptor type " +
                              std::to_string(static_cast<int>(binding.descriptorType)) +
                              " for binding " + std::to_string(binding.binding));
                break;
        }
        if (writes.size() == writtenBefore) ReportUnwritten(binding, resourceVariant, swapchainInfo);
        else unwrittenBindings_.erase(binding.binding);
    }

    // An array binding adds several infos, so the storage may have moved since a write took its
    // pointer. Infos are in write order: set every pointer now that nothing is added any more.
    size_t nextImage = 0;
    size_t nextBuffer = 0;
    for (VkWriteDescriptorSet& write : writes) {
        if (write.pImageInfo) {
            write.pImageInfo = &imageInfos[nextImage];
            nextImage += write.descriptorCount;
        } else if (write.pBufferInfo) {
            write.pBufferInfo = &bufferInfos[nextBuffer];
            nextBuffer += write.descriptorCount;
        }
    }
    return writes;
}

void DescriptorSetNode::ReportUnwritten(const ShaderManagement::SpirvDescriptorBinding& binding,
                                        const DescriptorHandleVariant& handle,
                                        const Vixen::Vulkan::Resources::IRenderTarget* swapchainInfo) {
    const auto expected = [&]() -> std::string {
        switch (binding.descriptorType) {
            case VK_DESCRIPTOR_TYPE_SAMPLER: return "sampler";
            case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: return "combined image sampler";
            case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: return "sampled image";
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: return "storage image";
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return "uniform buffer";
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: return "storage buffer";
            case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: return "acceleration structure";
            default: return "descriptor type " + std::to_string(static_cast<int>(binding.descriptorType));
        }
    };
    const std::string actual = std::visit([&](const auto& held) -> std::string {
        using HeldT = std::decay_t<decltype(held)>;
        const std::string kind{Debug::GetHandleTypeNameForTracking(handle)};
        if constexpr (std::is_pointer_v<HeldT>) {
            return held == nullptr ? "null " + kind : kind;
        } else if constexpr (requires { held.size(); held.begin(); }) {
            using ElementT = typename HeldT::value_type;
            const auto nulls = std::count(held.begin(), held.end(), ElementT{});
            return "array of " + std::to_string(held.size()) + " " +
                   std::string(Debug::GetHandleTypeNameForTracking(DescriptorHandleVariant{ElementT{}})) + " (" +
                   std::to_string(nulls) + " null)";
        } else {
            return kind;
        }
    }, handle);

    // HandleStorageImage leaves the write out before it looks at the handle.
    const bool swapchainForbidsStorage = binding.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
                                         swapchainInfo && !swapchainInfo->SupportsStorageImage();
    const std::string reason = swapchainForbidsStorage
        ? "the graph's swapchain images were created without VK_IMAGE_USAGE_STORAGE_BIT, so no storage image is written"
        : "the shader declares a " + expected() + ", the resource holds " + actual;

    std::string& reported = unwrittenBindings_[binding.binding];
    if (reported == reason) return;
    reported = reason;
    // The logger is compiled out of Release; a binding the shader reads unwritten must still be visible.
    std::fprintf(stderr, "[DescriptorSetNode] ERROR: node '%s' did not write binding %u '%s': %s\n",
                 GetInstanceName().c_str(), binding.binding, binding.name.c_str(), reason.c_str());
}

void DescriptorSetNode::TypedCleanupImpl(TypedCleanupContext& ctx) {
    NODE_LOG_DEBUG("Cleanup: DescriptorSetNode");

    // Destroy descriptor pool (this also frees descriptor sets)
    if (descriptorPool != VK_NULL_HANDLE && device) {
        vkDestroyDescriptorPool(
            device->device,
            descriptorPool,
            nullptr
        );
        descriptorPool = VK_NULL_HANDLE;
        descriptorSets.clear();
        NODE_LOG_DEBUG("Cleanup: Descriptor pool destroyed");
    }

    // The descriptor set layout belongs to DescriptorSetLayoutCacher.
    setLayoutWrapper.reset();
    descriptorSetLayout = VK_NULL_HANDLE;
}

} // namespace Vixen::RenderGraph

// Self-registration (M3): registrar kept in this TU; RenderGraphNodes is whole-archived so it is not stripped.
VIXEN_REGISTER_NODE(Vixen::RenderGraph::DescriptorSetNodeType);
