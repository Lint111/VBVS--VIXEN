#pragma once

#include "Headers.h"
#include "TypedCacher.h"
#include "MainCacher.h"
#include "PipelineLayoutCacher.h"
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include <memory>
#include <mutex>

namespace CashSystem {

// Forward declarations
namespace Vixen::Vulkan::Resources {
    class VulkanDevice;
}

/**
 * @brief Compute pipeline resource wrapper
 *
 * Stores VkPipeline (compute) and associated metadata.
 * Pipeline layout is shared via PipelineLayoutCacher.
 */
struct ComputePipelineWrapper {
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;

    // Shared pipeline layout (from PipelineLayoutCacher)
    std::shared_ptr<PipelineLayoutWrapper> pipelineLayoutWrapper;

    // Cache identification
    std::string shaderKey;
    std::string layoutKey;

    // Workgroup size (metadata for dispatch calculations)
    uint32_t workgroupSizeX = 8;
    uint32_t workgroupSizeY = 8;
    uint32_t workgroupSizeZ = 1;
};

/**
 * @brief Compute pipeline creation parameters
 *
 * Supports two modes:
 * 1. Explicit: Provide pipelineLayoutWrapper from PipelineLayoutCacher (transparent, efficient)
 * 2. Convenience: Provide descriptorSetLayout, ComputePipelineCacher creates layout internally
 */
struct ComputePipelineCreateParams {
    // ===== Sub-cacher Resources (Explicit Dependencies) =====
    // If provided, use directly (recommended for transparency)
    std::shared_ptr<PipelineLayoutWrapper> pipelineLayoutWrapper;

    // ===== Convenience Fallbacks =====
    // If pipelineLayoutWrapper not provided, create from these:
    VkDescriptorSetLayout descriptorSetLayout = VK_NULL_HANDLE;
    std::vector<VkPushConstantRange> pushConstantRanges;

    // ===== Direct Pipeline Resources =====
    VkShaderModule shaderModule = VK_NULL_HANDLE;
    const char* entryPoint = "main";

    // Keys for cache lookup
    std::string shaderKey;
    std::string layoutKey;

    // Workgroup size (for dispatch calculations)
    uint32_t workgroupSizeX = 8;
    uint32_t workgroupSizeY = 8;
    uint32_t workgroupSizeZ = 1;

    // Shader specialization constants (if needed)
    std::vector<VkSpecializationMapEntry> specMapEntries;
    std::vector<uint8_t> specData;
};

/**
 * @brief TypedCacher for compute pipeline resources
 *
 * Caches compiled compute pipelines based on:
 * - Shader module key
 * - Pipeline layout
 * - Workgroup size (metadata only)
 * - Specialization constants
 */
// E3-T1 probe (temporary, log-only): per-boot creation ordinals for the two timestamped compute
// programs. `ordinal` is the 1-based count of ACTUAL ComputePipelineCacher::Create calls at the
// moment that program's pipeline was created; 0 means no Vulkan pipeline was created for it (an
// in-process cache hit, or the program never appeared). `vkCacheNonNull` records whether the
// VkPipelineCache handed to vkCreateComputePipelines was non-null (1 since the persistent compute pipeline cache).
struct ComputePipelineCreationProbe {
    unsigned marchOrdinal = 0;
    unsigned waveOrdinal = 0;
    int marchVkCacheNonNull = 0;
    int waveVkCacheNonNull = 0;
};
const ComputePipelineCreationProbe& GetComputePipelineCreationProbe();

class ComputePipelineCacher : public TypedCacher<ComputePipelineWrapper, ComputePipelineCreateParams> {
public:
    ComputePipelineCacher() = default;
    ~ComputePipelineCacher() override = default;

    // Override to add cache hit/miss logging
    std::shared_ptr<ComputePipelineWrapper> GetOrCreate(const ComputePipelineCreateParams& ci);

    // The compute pipeline cache (created lazily or loaded from the persisted blob)
    VkPipelineCache GetPipelineCache() const { return m_globalCache.load(std::memory_order_acquire); }

    // The device-wide VkPipelineCache every compute pipeline uses, created on first use and seeded
    // from the device/driver-keyed shared store. Compute pipelines built outside this cacher pass it
    // too, so PersistWarmState() carries them across runs and build trees.
    VkPipelineCache SharedPipelineCache();

    // Serialization
    bool SerializePayloadToFile(const std::filesystem::path& path) const override;
    bool DeserializePayloadFromFile(const std::filesystem::path& path, void* device) override;
    std::string_view name() const noexcept override { return "ComputePipelineCacher"; }
    void PersistWarmState() const override;

protected:
    // TypedCacher implementation
    std::shared_ptr<ComputePipelineWrapper> Create(const ComputePipelineCreateParams& ci) override;
    std::uint64_t ComputeKey(const ComputePipelineCreateParams& ci) const override;

    // Resource cleanup
    void Cleanup() override;

private:
    // Helper methods
    void CreateComputePipeline(const ComputePipelineCreateParams& ci, ComputePipelineWrapper& wrapper);
    void CreatePipelineLayout(const ComputePipelineCreateParams& ci, ComputePipelineWrapper& wrapper);
    // VIXEN_PIPELINE_STATS: query + log register/spill/instruction stats for one created pipeline.
    void LogPipelineExecutableStatistics(const std::string& shaderKey, VkPipeline pipeline);

    // Global pipeline cache (shared with graphics pipelines)
    // Read unlocked on the pipeline-creation path, cleared by Cleanup(): an atomic handle, not a
    // lock (P4 removed TypedCacher's shared lock it used to borrow).
    std::atomic<VkPipelineCache> m_globalCache{VK_NULL_HANDLE};
    std::atomic<bool> m_warmCacheLoaded{false};

    // The driver's current blob, read with vkGetPipelineCacheData. Empty when there is no cache.
    std::vector<uint8_t> ReadPipelineCacheBlob() const;
    // Write `blob` to the shared store unless the store already holds exactly these bytes.
    void PersistBlobToSharedStore(const std::vector<uint8_t>& blob) const;

    // Skip-unchanged persistence (opus-gputest1). The AMD compute blob is ~300 MB; a warm run that
    // compiles nothing new used to rewrite it three times (mid-run shared store, exit tree file,
    // exit shared store), 4-6 s of every capture process. m_knownBlob is the last blob this
    // process loaded or wrote; the two flags say which destination holds exactly those bytes.
    // Persistence runs at compile end and teardown only, never on the frame path.
    mutable std::mutex m_persistMutex;
    mutable std::vector<uint8_t> m_knownBlob;
    mutable bool m_treeFileHoldsKnownBlob = false;
    mutable bool m_sharedStoreHoldsKnownBlob = false;
};

} // namespace CashSystem
