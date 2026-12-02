#include "pch.h"
#include "error/VulkanError.h"
#include "PipelineCacher.h"
#include "PipelineLayoutCacher.h"
#include "MainCacher.h"
#include "VulkanDevice.h"
#include "VixenHash.h"
#include "CacheCodec.h"
#include "SharedPipelineCacheStore.h"
#include "PrepareCompileProbe.h"
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <vulkan/vulkan.h>
#include <fstream>
#include <filesystem>
#include <shared_mutex>

namespace CashSystem {

namespace {
constexpr std::string_view kSharedCacheKind = "graphics";
} // namespace

// Vulkan spec: a pipeline-cache blob must be validated against VkPipelineCacheHeaderVersionOne
// (size, header version, vendor/device ID, pipelineCacheUUID) before being trusted — a blob from
// another GPU/driver is meaningless (or worse) to this device (audit V-M8). Declared in
// PipelineCacher.h so it's directly unit-testable without a VkDevice.
bool PipelineCacheBlobMatchesDevice(const std::vector<uint8_t>& blob, const VkPhysicalDeviceProperties& props) {
    constexpr size_t kHeaderSize = 4 + 4 + 4 + 4 + VK_UUID_SIZE;  // 32 bytes
    static_assert(kHeaderSize == 32, "VkPipelineCacheHeaderVersionOne is 32 bytes");

    if (blob.size() < kHeaderSize) {
        return false;
    }

    uint32_t headerVersion = 0;
    uint32_t vendorID = 0;
    uint32_t deviceID = 0;
    std::memcpy(&headerVersion, blob.data() + 4, sizeof(headerVersion));
    std::memcpy(&vendorID, blob.data() + 8, sizeof(vendorID));
    std::memcpy(&deviceID, blob.data() + 12, sizeof(deviceID));

    if (headerVersion != static_cast<uint32_t>(VK_PIPELINE_CACHE_HEADER_VERSION_ONE)) {
        return false;
    }
    if (vendorID != props.vendorID || deviceID != props.deviceID) {
        return false;
    }
    if (std::memcmp(blob.data() + 16, props.pipelineCacheUUID, VK_UUID_SIZE) != 0) {
        return false;
    }
    return true;
}

void PipelineCacher::Cleanup() {
    LOG_INFO("Cleaning up " + std::to_string(EntryCount()) + " cached pipelines");

    // Destroy all cached Vulkan resources. Walks the published generation (teardown is the
    // quiescent point; the walk holds nothing), then Clear() retires it.
    if (GetDevice()) {
        const VkPipelineCache globalCache = m_globalCache.load(std::memory_order_acquire);
        ForEachEntry([&](const CacheEntry& entry) {
            if (entry.resource) {
                if (entry.resource->pipeline != VK_NULL_HANDLE) {
                    LOG_DEBUG("Destroying VkPipeline: " + std::to_string(reinterpret_cast<uint64_t>(entry.resource->pipeline)));
                    vkDestroyPipeline(GetDevice()->device, entry.resource->pipeline, nullptr);
                    entry.resource->pipeline = VK_NULL_HANDLE;
                }
                // Pipeline layout is owned by PipelineLayoutCacher (shared resource)
                if (entry.resource->pipelineLayoutWrapper) {
                    LOG_DEBUG("Releasing shared pipeline layout wrapper");
                    entry.resource->pipelineLayoutWrapper.reset();
                }
                // Don't destroy individual caches if they're pointing to m_globalCache
                if (entry.resource->cache != VK_NULL_HANDLE && entry.resource->cache != globalCache) {
                    LOG_DEBUG("Destroying VkPipelineCache: " + std::to_string(reinterpret_cast<uint64_t>(entry.resource->cache)));
                    vkDestroyPipelineCache(GetDevice()->device, entry.resource->cache, nullptr);
                    entry.resource->cache = VK_NULL_HANDLE;
                }
            }
        });

        // Destroy global cache
        if (globalCache != VK_NULL_HANDLE) {
            LOG_DEBUG("Destroying global pipeline cache");
            vkDestroyPipelineCache(GetDevice()->device, globalCache, nullptr);
            m_globalCache.store(VK_NULL_HANDLE, std::memory_order_release);
        }
    }

    // Clear the cache entries after destroying resources
    Clear();

    LOG_INFO("Cleanup complete");
}

std::shared_ptr<PipelineWrapper> PipelineCacher::GetOrCreate(const PipelineCreateParams& ci) {
    auto key = ComputeKey(ci);
    std::string pipelineName = ci.vertexShaderKey + "+" + ci.fragmentShaderKey;

    // Lock-free hit probe (logging only); the base handles the miss/pending path: one builder
    // per key, same-key callers wait on the key's slot holding nothing (P4).
    if (auto hit = Find(key)) {
        ::Vixen::PrepareCompileProbe::RecordPipelineRequest(
            ::Vixen::PrepareCompileProbe::PipelineKind::Graphics, true);
        LOG_DEBUG("CACHE HIT for pipeline " + pipelineName + " (key=" + std::to_string(key) + ")");
        return hit;
    }

    ::Vixen::PrepareCompileProbe::RecordPipelineRequest(
        ::Vixen::PrepareCompileProbe::PipelineKind::Graphics, false);
    LOG_DEBUG("CACHE MISS for pipeline " + pipelineName + " (key=" + std::to_string(key) + "), creating or joining the builder...");

    // Call parent implementation which will invoke Create()
    return TypedCacher<PipelineWrapper, PipelineCreateParams>::GetOrCreate(ci);
}

std::shared_ptr<PipelineWrapper> PipelineCacher::GetOrCreatePipeline(
    const std::string& vertexShaderKey,
    const std::string& fragmentShaderKey,
    const std::string& layoutKey,
    const std::string& renderPassKey,
    bool enableDepthTest,
    VkCullModeFlags cullMode,
    VkPolygonMode polygonMode)
{
    LOG_DEBUG("GetOrCreatePipeline: " + vertexShaderKey + " + " + fragmentShaderKey);

    PipelineCreateParams params;
    params.vertexShaderKey = vertexShaderKey;
    params.fragmentShaderKey = fragmentShaderKey;
    params.layoutKey = layoutKey;
    params.renderPassKey = renderPassKey;
    params.enableDepthTest = enableDepthTest;
    params.cullMode = cullMode;
    params.polygonMode = polygonMode;

    return GetOrCreate(params);
}

std::shared_ptr<PipelineWrapper> PipelineCacher::Create(const PipelineCreateParams& ci) {
    ::Vixen::PrepareCompileProbe::RecordPipelineCreated(::Vixen::PrepareCompileProbe::PipelineKind::Graphics);
    LOG_DEBUG("Creating new pipeline: " + ci.vertexShaderKey + " + " + ci.fragmentShaderKey);

    auto wrapper = std::make_shared<PipelineWrapper>();
    wrapper->vertexShaderKey = ci.vertexShaderKey;
    wrapper->fragmentShaderKey = ci.fragmentShaderKey;
    wrapper->layoutKey = ci.layoutKey;
    wrapper->renderPassKey = ci.renderPassKey;
    wrapper->enableDepthTest = ci.enableDepthTest;
    wrapper->enableDepthWrite = ci.enableDepthWrite;
    wrapper->cullMode = ci.cullMode;
    wrapper->polygonMode = ci.polygonMode;
    wrapper->topology = ci.topology;
    wrapper->colorBlendAttachment = ci.colorBlendAttachment;

    // Create pipeline components
    LOG_DEBUG("Creating pipeline cache...");
    CreatePipelineCache(ci, *wrapper);
    LOG_DEBUG("Creating pipeline layout...");
    CreatePipelineLayout(ci, *wrapper);
    LOG_DEBUG("Creating VkPipeline...");
    CreatePipeline(ci, *wrapper);

    LOG_DEBUG("VkPipeline created: " + std::to_string(reinterpret_cast<uint64_t>(wrapper->pipeline)));

    return wrapper;
}

std::uint64_t PipelineCacher::ComputeKey(const PipelineCreateParams& ci) const {
    // Combine all parameters into a unique key
    std::ostringstream keyStream;
    const VkPipelineColorBlendAttachmentState& blend = ci.colorBlendAttachment;
    keyStream << ci.vertexShaderKey << "|"
              << ci.fragmentShaderKey << "|"
              << ci.layoutKey << "|"
              << ci.renderPassKey << "|"
              << ci.enableDepthTest << "|"
              << ci.enableDepthWrite << "|"
              << ci.cullMode << "|"
              << ci.polygonMode << "|"
              << ci.topology << "|"
              // Blend state (AR#32) — distinct blend modes must not collide on one cached pipeline.
              << blend.blendEnable << ","
              << blend.srcColorBlendFactor << "," << blend.dstColorBlendFactor << "," << blend.colorBlendOp << ","
              << blend.srcAlphaBlendFactor << "," << blend.dstAlphaBlendFactor << "," << blend.alphaBlendOp << ","
              << blend.colorWriteMask;

    // Use hash function to create 64-bit key
    const std::string keyString = keyStream.str();
    std::uint64_t hash = std::hash<std::string>{}(keyString);

    LOG_DEBUG("ComputeKey: hash=" + std::to_string(hash));

    return hash;
}

void PipelineCacher::CreatePipeline(const PipelineCreateParams& ci, PipelineWrapper& wrapper) {
    if (!GetDevice()) {
        throw std::runtime_error("PipelineCacher: No device available for pipeline creation");
    }

    // Use dynamic shader stages (supports all 14 stage types)
    std::vector<VkPipelineShaderStageCreateInfo> shaderStages = ci.shaderStages;

    if (shaderStages.empty()) {
        throw std::runtime_error("PipelineCacher::CreatePipeline: No shader stages provided");
    }

    LOG_DEBUG("CreatePipeline: Using " + std::to_string(shaderStages.size()) + " shader stages");

    // Vertex input state
    VkPipelineVertexInputStateCreateInfo vertexInputInfo{};
    vertexInputInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInputInfo.vertexBindingDescriptionCount = static_cast<uint32_t>(ci.vertexBindings.size());
    vertexInputInfo.pVertexBindingDescriptions = ci.vertexBindings.data();
    vertexInputInfo.vertexAttributeDescriptionCount = static_cast<uint32_t>(ci.vertexAttributes.size());
    vertexInputInfo.pVertexAttributeDescriptions = ci.vertexAttributes.data();

    // Input assembly
    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = ci.topology;
    inputAssembly.primitiveRestartEnable = VK_FALSE;

    // Viewport/scissor state (dynamic)
    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    // Rasterization
    VkPipelineRasterizationStateCreateInfo rasterizer{};
    rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizer.depthClampEnable = VK_FALSE;
    rasterizer.rasterizerDiscardEnable = VK_FALSE;
    rasterizer.polygonMode = ci.polygonMode;
    rasterizer.lineWidth = 1.0f;
    rasterizer.cullMode = ci.cullMode;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.depthBiasEnable = VK_FALSE;

    // Multisampling
    VkPipelineMultisampleStateCreateInfo multisampling{};
    multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampling.sampleShadingEnable = VK_FALSE;
    multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    // Depth/stencil
    VkPipelineDepthStencilStateCreateInfo depthStencil{};
    depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depthStencil.depthTestEnable = ci.enableDepthTest ? VK_TRUE : VK_FALSE;
    depthStencil.depthWriteEnable = ci.enableDepthWrite ? VK_TRUE : VK_FALSE;
    depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
    depthStencil.depthBoundsTestEnable = VK_FALSE;
    depthStencil.stencilTestEnable = VK_FALSE;

    // Color blending (AR#32) — driven by ci.colorBlendAttachment (BLEND_MODE param).
    // Defaults to opaque/write-RGBA, so callers that don't set it are unchanged.
    VkPipelineColorBlendAttachmentState colorBlendAttachment = ci.colorBlendAttachment;

    VkPipelineColorBlendStateCreateInfo colorBlending{};
    colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlending.logicOpEnable = VK_FALSE;
    colorBlending.attachmentCount = 1;
    colorBlending.pAttachments = &colorBlendAttachment;

    // Dynamic state
    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{};
    dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates = dynamicStates;

    // Pipeline create info
    VkGraphicsPipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.stageCount = static_cast<uint32_t>(shaderStages.size());
    pipelineInfo.pStages = shaderStages.data();
    pipelineInfo.pVertexInputState = &vertexInputInfo;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pColorBlendState = &colorBlending;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = wrapper.pipelineLayoutWrapper->layout;  // Use shared layout
    pipelineInfo.renderPass = ci.renderPass;
    pipelineInfo.subpass = 0;

    VkResult result = vkCreateGraphicsPipelines(
        GetDevice()->device,
        wrapper.cache,
        1,
        &pipelineInfo,
        nullptr,
        &wrapper.pipeline
    );

    VK_CHECK_THROW(result, "Failed to create graphics pipeline");
}

void PipelineCacher::CreatePipelineLayout(const PipelineCreateParams& ci, PipelineWrapper& wrapper) {
    if (!GetDevice()) {
        throw std::runtime_error("PipelineCacher: No device available for pipeline layout creation");
    }

    // ===== Explicit Path: Use provided wrapper (transparent) =====
    if (ci.pipelineLayoutWrapper) {
        LOG_DEBUG("Using explicitly provided VkPipelineLayout: " + std::to_string(reinterpret_cast<uint64_t>(ci.pipelineLayoutWrapper->layout)));
        wrapper.pipelineLayoutWrapper = ci.pipelineLayoutWrapper;
        return;
    }

    // ===== Convenience Path: Create from descriptor set layout =====
    LOG_DEBUG("No layout wrapper provided, using convenience path (PipelineLayoutCacher)");

    // Get PipelineLayoutCacher from our owning MainCacher (AR#8: was MainCacher::Instance()), register if needed
    MainCacher* owner = GetMainCacher();
    if (!owner) {
        throw std::runtime_error("PipelineCacher: no owning MainCacher");
    }
    auto& mainCacher = *owner;

    if (!mainCacher.IsRegistered(typeid(PipelineLayoutWrapper))) {
        LOG_DEBUG("Registering PipelineLayoutCacher");
        mainCacher.RegisterCacher<
            PipelineLayoutCacher,
            PipelineLayoutWrapper,
            PipelineLayoutCreateParams
        >(
            typeid(PipelineLayoutWrapper),
            "PipelineLayout",
            true  // device-dependent
        );
    }

    auto* layoutCacher = mainCacher.GetCacher<
        PipelineLayoutCacher,
        PipelineLayoutWrapper,
        PipelineLayoutCreateParams
    >(typeid(PipelineLayoutWrapper), GetDevice());

    if (!layoutCacher) {
        throw std::runtime_error("PipelineCacher: Failed to get PipelineLayoutCacher");
    }

    // Get or create shared pipeline layout
    PipelineLayoutCreateParams layoutParams;
    layoutParams.descriptorSetLayout = ci.descriptorSetLayout;
    layoutParams.pushConstantRanges = ci.pushConstantRanges;  // Phase 5: Use push constants from reflection
    layoutParams.layoutKey = ci.layoutKey;

    wrapper.pipelineLayoutWrapper = layoutCacher->GetOrCreate(layoutParams);

    if (!wrapper.pipelineLayoutWrapper || wrapper.pipelineLayoutWrapper->layout == VK_NULL_HANDLE) {
        throw std::runtime_error("PipelineCacher: Failed to create/get pipeline layout");
    }

    LOG_DEBUG("Using shared VkPipelineLayout: " + std::to_string(reinterpret_cast<uint64_t>(wrapper.pipelineLayoutWrapper->layout)));
}

void PipelineCacher::CreatePipelineCache(const PipelineCreateParams& /*ci*/, PipelineWrapper& wrapper) {
    wrapper.cache = SharedPipelineCache();
}

VkPipelineCache PipelineCacher::SharedPipelineCache() {
    if (!GetDevice()) {
        return VK_NULL_HANDLE;
    }

    // Atomic read: m_globalCache can be set concurrently by DeserializeFromFile() via the
    // blocking lane (audit V-M9).
    if (const VkPipelineCache globalCache = m_globalCache.load(std::memory_order_acquire);
        globalCache != VK_NULL_HANDLE) {
        return globalCache;
    }

    // One shared cache for every graphics pipeline, seeded from the device/driver-keyed store so
    // pipelines compiled by an earlier build or run are reused by this one.
    std::string seedReason;
    VkPipelineCache created = CreatePipelineCacheFromSharedStore(
        GetDevice()->device, GetDevice()->gpuProperties, kSharedCacheKind, &seedReason);
    const bool seeded = created != VK_NULL_HANDLE;
    if (!seeded) {
        LOG_INFO("[PipelineCacher] Shared pipeline cache not used: " + seedReason);
        VkPipelineCacheCreateInfo cacheInfo{};
        cacheInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        if (vkCreatePipelineCache(GetDevice()->device, &cacheInfo, nullptr, &created) != VK_SUCCESS) {
            // Non-fatal - can still create pipelines without cache
            return VK_NULL_HANDLE;
        }
    }

    VkPipelineCache expected = VK_NULL_HANDLE;
    if (m_globalCache.compare_exchange_strong(expected, created, std::memory_order_acq_rel)) {
        if (seeded) LOG_INFO("[PipelineCacher] Seeded graphics pipeline cache from the shared store");
        return created;
    }
    vkDestroyPipelineCache(GetDevice()->device, created, nullptr);
    return expected;
}

bool PipelineCacher::MergeCachesToBlob(std::vector<uint8_t>& cacheData, size_t& mergedCacheCount) const {
    // Collect all valid pipeline caches from the published entries (lock-free generation walk).
    std::vector<VkPipelineCache> caches;
    ForEachEntry([&](const CacheEntry& entry) {
        if (entry.resource && entry.resource->cache != VK_NULL_HANDLE) {
            caches.push_back(entry.resource->cache);
        }
    });

    mergedCacheCount = caches.size();
    if (caches.empty()) {
        return false;
    }

    // Merge all caches into a single cache for serialization
    VkPipelineCacheCreateInfo mergedCacheInfo{};
    mergedCacheInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;

    VkPipelineCache mergedCache = VK_NULL_HANDLE;
    VkResult result = vkCreatePipelineCache(GetDevice()->device, &mergedCacheInfo, nullptr, &mergedCache);
    if (result != VK_SUCCESS) {
        LOG_ERROR("Failed to create merged cache: " + std::to_string(result));
        throw std::runtime_error("pipeline cache merge failed");
    }

    // Merge all individual caches into the merged cache
    result = vkMergePipelineCaches(GetDevice()->device, mergedCache,
                                   static_cast<uint32_t>(caches.size()), caches.data());
    if (result != VK_SUCCESS) {
        LOG_ERROR("Failed to merge pipeline caches: " + std::to_string(result));
        vkDestroyPipelineCache(GetDevice()->device, mergedCache, nullptr);
        throw std::runtime_error("pipeline cache merge failed");
    }

    size_t cacheSize = 0;
    result = vkGetPipelineCacheData(GetDevice()->device, mergedCache, &cacheSize, nullptr);
    if (result != VK_SUCCESS || cacheSize == 0) {
        LOG_ERROR("Failed to get cache size: " + std::to_string(result));
        vkDestroyPipelineCache(GetDevice()->device, mergedCache, nullptr);
        throw std::runtime_error("pipeline cache merge failed");
    }

    cacheData.assign(cacheSize, 0);
    result = vkGetPipelineCacheData(GetDevice()->device, mergedCache, &cacheSize, cacheData.data());
    vkDestroyPipelineCache(GetDevice()->device, mergedCache, nullptr);
    if (result != VK_SUCCESS) {
        LOG_ERROR("Failed to get cache data: " + std::to_string(result));
        throw std::runtime_error("pipeline cache merge failed");
    }
    cacheData.resize(cacheSize);
    return true;
}

void PipelineCacher::PersistWarmState() const {
    if (!GetDevice()) return;
    // The shared cache also holds the pipelines created outside this cacher's entries
    // (SharedPipelineCache() callers), so it is persisted whole.
    if (const VkPipelineCache globalCache = m_globalCache.load(std::memory_order_acquire);
        globalCache != VK_NULL_HANDLE) {
        std::string reason;
        if (PersistPipelineCacheToSharedStore(GetDevice()->device, globalCache, GetDevice()->gpuProperties,
                                              kSharedCacheKind, &reason)) {
            LOG_INFO("[PipelineCacher] Persisted graphics pipeline cache to the shared store");
        } else {
            LOG_INFO("[PipelineCacher] Shared pipeline cache not persisted: " + reason);
        }
        return;
    }
    std::vector<uint8_t> blob;
    size_t count = 0;
    try {
        if (!MergeCachesToBlob(blob, count)) return;
    } catch (const std::exception&) {
        return;
    }
    std::string reason;
    if (SaveSharedPipelineCacheBlob(
            SharedPipelineCachePath(GetDevice()->gpuProperties, kSharedCacheKind),
            GetDevice()->gpuProperties, kSharedCacheKind, blob, &reason)) {
        LOG_INFO("[PipelineCacher] Persisted graphics pipeline cache to the shared store");
    } else {
        LOG_INFO("[PipelineCacher] Shared pipeline cache not persisted: " + reason);
    }
}

bool PipelineCacher::SerializePayloadToFile(const std::filesystem::path& path) const {
    if (!GetDevice()) {
        LOG_ERROR("Cannot serialize: no device available");
        return false;
    }

    std::vector<uint8_t> cacheData;
    size_t mergedCount = 0;
    try {
        if (!MergeCachesToBlob(cacheData, mergedCount)) {
            LOG_INFO("No pipeline caches to serialize");
            return true;
        }
    } catch (const std::exception&) {
        return false;
    }
    const size_t cacheSize = cacheData.size();

    // Write cache data to file
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        LOG_ERROR("Failed to open file for writing: " + path.string());
        return false;
    }

    CacheWriter writer(file);

    // Write version header (for future compatibility)
    uint32_t version = 1;
    writer.WritePod(version);

    // Write cache data (u64 length prefix + bytes — same shape as the original hand-written
    // size64+write() pair).
    writer.WriteVector(cacheData);

    if (!writer.Ok()) {
        LOG_ERROR("Failed to write cache data to file");
        return false;
    }

    LOG_INFO("Serialized " + std::to_string(mergedCount) + " pipeline caches (" + std::to_string(cacheSize) + " bytes) to " + path.string());
    PersistWarmState();
    return true;
}

bool PipelineCacher::DeserializePayloadFromFile(const std::filesystem::path& path, void* device) {
    // Not an error if cache file doesn't exist yet
    if (!std::filesystem::exists(path)) {
        LOG_INFO("No cache file found at " + path.string() + " (first run)");
        return true;
    }

    if (!GetDevice()) {
        LOG_ERROR("Cannot deserialize: no device available");
        return false;
    }

    // Open cache file
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        LOG_ERROR("Failed to open cache file: " + path.string());
        return false;
    }

    CacheReader reader(file);

    // Read version header
    uint32_t version = 0;
    if (!reader.ReadPod(version) || version != 1) {
        LOG_ERROR("Unsupported cache version: " + std::to_string(version));
        return false;
    }

    // Read cache data (V-M8 size half): length-capped at 1 GiB — no real pipeline cache blob
    // approaches that, and a corrupt length can no longer drive an unbounded resize().
    constexpr size_t kMaxPipelineCacheBytes = 1u << 30;
    std::vector<uint8_t> cacheData;
    if (!reader.ReadVector(cacheData, kMaxPipelineCacheBytes) || cacheData.empty()) {
        LOG_ERROR("Invalid or oversized cache data in file");
        return false;
    }

    // V-M8 (UUID half): the Vulkan spec requires validating VkPipelineCacheHeaderVersionOne
    // (size, header version, vendor/device ID, UUID) before trusting a blob — a cache built for
    // another GPU/driver must be discarded, not handed to vkCreatePipelineCache.
    if (!PipelineCacheBlobMatchesDevice(cacheData, GetDevice()->gpuProperties)) {
        LOG_INFO("Pipeline cache is for another device — regenerating: " + path.string());
        return true;
    }

    // Create global pipeline cache from loaded data
    VkPipelineCacheCreateInfo cacheInfo{};
    cacheInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    cacheInfo.initialDataSize = cacheData.size();
    cacheInfo.pInitialData = cacheData.data();

    VkPipelineCache loadedCache = VK_NULL_HANDLE;
    VkResult result = vkCreatePipelineCache(GetDevice()->device, &cacheInfo, nullptr, &loadedCache);
    if (result != VK_SUCCESS) {
        LOG_ERROR("Failed to create pipeline cache from file: " + std::to_string(result));
        return false;
    }

    // m_globalCache is read by CreatePipelineCache() on the pipeline-creation hot path; the
    // handle is atomic so this publish cannot tear against that read (audit V-M9).
    m_globalCache.store(loadedCache, std::memory_order_release);

    LOG_INFO("Loaded pipeline cache from " + path.string() + " (" + std::to_string(cacheData.size()) + " bytes)");
    return true;
}

} // namespace CashSystem
