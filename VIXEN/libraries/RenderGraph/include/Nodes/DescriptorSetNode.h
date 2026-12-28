#pragma once
#include "Core/TypedNodeInstance.h"
#include "Core/NodeType.h"
#include "Core/PerFrameResources.h"
#include "Data/Nodes/DescriptorSetNodeConfig.h"
// TEMPORARILY REMOVED - MVP uses hardcoded descriptor layouts
// #include "DescriptorLayoutSpec.h"
#include <memory>
#include <unordered_map>

// Forward declarations
namespace CashSystem {
    class DescriptorCacher;
    struct DescriptorSetLayoutWrapper;
}

namespace ShaderManagement {
    struct SpirvDescriptorBinding;
}

namespace Vixen::Vulkan::Resources {
    struct IRenderTarget;
}

namespace Vixen::RenderGraph {

/**
 * @brief Node type for creating descriptor set layouts, pools, and descriptor sets
 *
 * DATA-DRIVEN descriptor set management using DescriptorLayoutSpec.
 * Supports manual layout specification or automatic extraction from SPIRV.
 *
 * Type ID: 107
 */
class DescriptorSetNode;

class DescriptorSetNodeType : public TypedNodeType<DescriptorSetNodeConfig, DescriptorSetNode> {
public:
    DescriptorSetNodeType(const std::string& typeName = "DescriptorSet")
        : TypedNodeType<DescriptorSetNodeConfig, DescriptorSetNode>(typeName) {}
    virtual ~DescriptorSetNodeType() = default;

};

/**
 * @brief Descriptor resource update specification
 * 
 * Used to update descriptor sets with actual Vulkan resources.
 */
struct DescriptorUpdate {
    uint32_t binding;
    VkDescriptorType type;
    std::vector<VkDescriptorBufferInfo> bufferInfos;
    std::vector<VkDescriptorImageInfo> imageInfos;
};

/**
 * @brief Typed node instance for data-driven descriptor set management
 *
 * Accepts DescriptorLayoutSpec defining all bindings (from shader reflection or manual).
 * Creates layout/pool/sets; CompileImpl/ExecuteImpl populate them with actual resources
 * via vkUpdateDescriptorSets, driven by the connected ShaderDataBundle.
 *
 * Outputs:
 * - DESCRIPTOR_SET_LAYOUT - For pipeline creation
 * - DESCRIPTOR_POOL - For management
 * - DESCRIPTOR_SETS - Allocated sets
 */
class DescriptorSetNode : public TypedNode<DescriptorSetNodeConfig> {
public:

    DescriptorSetNode(
        const std::string& instanceName,
        NodeType* nodeType
    );
    ~DescriptorSetNode() override = default;

    // Accessors
    VkDescriptorSetLayout GetDescriptorSetLayout() const { return descriptorSetLayout; }
    VkDescriptorPool GetDescriptorPool() const { return descriptorPool; }
    const std::vector<VkDescriptorSet>& GetDescriptorSets() const { return descriptorSets; }
    VkDescriptorSet GetDescriptorSet(uint32_t index) const {
        return (index < descriptorSets.size()) ? descriptorSets[index] : VK_NULL_HANDLE;
    }
    const ::ShaderManagement::DescriptorLayoutSpec* GetLayoutSpec() const { return layoutSpec; }

protected:
	// Template method pattern - override *Impl() methods
	void TypedSetupImpl(TypedSetupContext& ctx) override;
	void TypedCompileImpl(TypedCompileContext& ctx) override;
	void TypedExecuteImpl(TypedExecuteContext& ctx) override;
	void TypedCleanupImpl(TypedCleanupContext& ctx) override;

private:
    friend class DescriptorSetNodeTestAccess;

    // Node state flags (bitwise combinable)
    enum class NodeFlags : uint8_t {
        None                = 0,
        Paused              = 1 << 0,  // Rendering paused (swapchain recreation)
        NeedsInitialBind    = 1 << 1,  // Needs to bind Dependency descriptors on first Execute
        // Add more flags here as needed
    };

    // State helper functions
    inline bool HasFlag(NodeFlags flag) const {
        return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
    }
    inline void SetFlag(NodeFlags flag) {
        flags = static_cast<NodeFlags>(static_cast<uint8_t>(flags) | static_cast<uint8_t>(flag));
    }
    inline void ClearFlag(NodeFlags flag) {
        flags = static_cast<NodeFlags>(static_cast<uint8_t>(flags) & ~static_cast<uint8_t>(flag));
    }
    inline bool IsPaused() const { return HasFlag(NodeFlags::Paused); }
    inline bool IsRendering() const { return !IsPaused(); }

    // Configuration
    const ::ShaderManagement::DescriptorLayoutSpec* layoutSpec = nullptr;

    // Vulkan resources
    VkDescriptorSetLayout descriptorSetLayout = VK_NULL_HANDLE;
    // Owns descriptorSetLayout: DescriptorSetLayoutCacher keys it by binding content, so the handle
    // is stable for PipelineLayoutCacher (which keys pipeline layouts by set-layout handle).
    std::shared_ptr<CashSystem::DescriptorSetLayoutWrapper> setLayoutWrapper;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> descriptorSets;

    // CashSystem integration - cached during Compile()
    CashSystem::DescriptorCacher* descriptorCacher = nullptr;

    // Pipeline layout for binding descriptor sets
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;

    // Phase H: Persistent storage for data-driven descriptor binding
    std::vector<std::vector<VkDescriptorImageInfo>> perFrameImageInfos;
    std::vector<std::vector<VkDescriptorBufferInfo>> perFrameBufferInfos;

    // Consolidated node flags (replaces individual bools)
    NodeFlags flags = NodeFlags::None;

    // Helpers for CompileImpl
    void SetupDeviceAndShaderBundle(TypedCompileContext& ctx, std::shared_ptr<::ShaderManagement::ShaderDataBundle>& outShaderBundle);
    void RegisterDescriptorCacher();
    void CreateDescriptorSetLayout(const ::ShaderManagement::ShaderDataBundle& shaderBundle);
    void CreateDescriptorPool(const ::ShaderManagement::ShaderDataBundle& shaderBundle, uint32_t imageCount);
    void AllocateDescriptorSets(uint32_t imageCount);

    /**
     * @brief Update descriptor sets from resource array using shader metadata
     * @param setIndex Frame-in-flight index of the SET OBJECT to write into (the set ring is
     *        allocated at flight depth; see DescriptorSetNode.cpp DESCRIPTOR_SET_RING_DEPTH). This
     *        also selects the perFrameImageInfos/perFrameBufferInfos scratch sub-vector passed below.
     * @param viewImageIndex Swapchain image index selecting the image-derived VIEW VALUES written
     *        into the set (e.g. SwapChainPublicVariables::colorBuffers[viewImageIndex].view). Kept
     *        separate from setIndex so a frame-indexed set still receives THIS frame's actual image
     *        view. Equals setIndex only when CURRENT_FRAME_INDEX is unwired (imageIndex fallback).
     * @param descriptorResources Resource array from DescriptorResourceGathererNode
     * @param descriptorBindings Shader bindings metadata
     * @param imageInfos Output vector for image infos (keep alive for vkUpdateDescriptorSets)
     * @param bufferInfos Output vector for buffer infos (keep alive for vkUpdateDescriptorSets)
     * @param roleFilter Filter to process (Dependency or Execute)
     * @param swapchainInfo Optional -- the SWAPCHAIN_INFO input (IRenderTarget*), used to check
     *        IRenderTarget::SupportsStorageImage() before binding a bare VkImageView as
     *        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE (see HandleStorageImage). Pass nullptr if this node
     *        has no swapchain input (e.g. an offscreen-only graph) -- the check is then skipped.
     * @return VkWriteDescriptorSet array ready for vkUpdateDescriptorSets
     */
    std::vector<VkWriteDescriptorSet> BuildDescriptorWrites(
        uint32_t setIndex,
        uint32_t viewImageIndex,
        const std::vector<DescriptorResourceEntry>& descriptorResources,
        const std::vector<::ShaderManagement::SpirvDescriptorBinding>& descriptorBindings,
        std::vector<VkDescriptorImageInfo>& imageInfos,
        std::vector<VkDescriptorBufferInfo>& bufferInfos,
        SlotRole roleFilter = SlotRole::Dependency,
        Vixen::Vulkan::Resources::IRenderTarget* swapchainInfo = nullptr
    );

    // Says on stderr which declared binding was not written and why, once per change of the reason.
    // Only a binding that holds a resource gets here. NOT reported: a binding nobody connected, one
    // whose slot is still empty, and one beyond the resource list; ValidateAndFilterBinding skips them.
    void ReportUnwritten(const ::ShaderManagement::SpirvDescriptorBinding& binding, const DescriptorHandleVariant& handle,
                         const Vixen::Vulkan::Resources::IRenderTarget* swapchainInfo);
    std::unordered_map<uint32_t, std::string> unwrittenBindings_;  // by binding: the reason last reported

    // Descriptor write helpers - extracted from BuildDescriptorWrites for readability
    // Uses DescriptorResourceEntry which contains handle + slotRole + debugCapture
    VkSampler FindSamplerResource(const std::vector<DescriptorResourceEntry>& descriptorResources, uint32_t targetBinding);
    bool ValidateAndFilterBinding(
        const ::ShaderManagement::SpirvDescriptorBinding& binding,
        const std::vector<DescriptorResourceEntry>& descriptorResources,
        SlotRole roleFilter
    );
    void HandleStorageImage(
        const ::ShaderManagement::SpirvDescriptorBinding& binding,
        const DescriptorHandleVariant& resourceVariant,
        uint32_t imageIndex,
        VkWriteDescriptorSet& write,
        std::vector<VkDescriptorImageInfo>& imageInfos,
        std::vector<VkWriteDescriptorSet>& writes,
        const DescriptorResourceEntry* entry = nullptr,  // Optional: for tracking
        Vixen::Vulkan::Resources::IRenderTarget* swapchainInfo = nullptr  // Optional: usage-flag check for bare VkImageView
    );
    void HandleSampledImage(
        const ::ShaderManagement::SpirvDescriptorBinding& binding,
        const DescriptorHandleVariant& resourceVariant,
        uint32_t imageIndex,
        VkWriteDescriptorSet& write,
        std::vector<VkDescriptorImageInfo>& imageInfos,
        std::vector<VkWriteDescriptorSet>& writes,
        const DescriptorResourceEntry* entry = nullptr  // Optional: for tracking
    );
    void HandleSampler(
        const ::ShaderManagement::SpirvDescriptorBinding& binding,
        const DescriptorHandleVariant& resourceVariant,
        VkWriteDescriptorSet& write,
        std::vector<VkDescriptorImageInfo>& imageInfos,
        std::vector<VkWriteDescriptorSet>& writes,
        const DescriptorResourceEntry* entry = nullptr  // Optional: for tracking
    );
    void HandleCombinedImageSampler(
        const ::ShaderManagement::SpirvDescriptorBinding& binding,
        const DescriptorHandleVariant& resourceVariant,
        const std::vector<DescriptorResourceEntry>& descriptorResources,
        uint32_t imageIndex,
        size_t bindingIdx,
        VkWriteDescriptorSet& write,
        std::vector<VkDescriptorImageInfo>& imageInfos,
        std::vector<VkWriteDescriptorSet>& writes,
        const DescriptorResourceEntry* entry = nullptr  // Optional: for tracking
    );
    void HandleBuffer(
        const ::ShaderManagement::SpirvDescriptorBinding& binding,
        const DescriptorHandleVariant& resourceVariant,
        VkWriteDescriptorSet& write,
        std::vector<VkDescriptorBufferInfo>& bufferInfos,
        std::vector<VkWriteDescriptorSet>& writes,
        const DescriptorResourceEntry* entry = nullptr  // Optional: for tracking
    );
    void HandleAccelerationStructure(
        const ::ShaderManagement::SpirvDescriptorBinding& binding,
        const DescriptorHandleVariant& resourceVariant,
        VkWriteDescriptorSet& write,
        std::vector<VkWriteDescriptorSetAccelerationStructureKHR>& accelInfos,
        std::vector<VkAccelerationStructureKHR>& accelHandles,
        std::vector<VkWriteDescriptorSet>& writes,
        const DescriptorResourceEntry* entry = nullptr  // Optional: for tracking
    );

    // Storage for acceleration structure write info (must persist until vkUpdateDescriptorSets completes)
    std::vector<VkWriteDescriptorSetAccelerationStructureKHR> perFrameAccelInfos;
    std::vector<VkAccelerationStructureKHR> perFrameAccelHandles;
};

} // namespace Vixen::RenderGraph
