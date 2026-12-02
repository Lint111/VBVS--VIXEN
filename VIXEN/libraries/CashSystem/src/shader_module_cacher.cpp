#include "pch.h"
#include "ShaderModuleCacher.h"
#include "CacheKeyHasher.h"
#include "CacheCodec.h"
#include "VulkanDevice.h"
#include "PrepareCompileProbe.h"
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <cstring>
#include <vulkan/vulkan.h>
#include <shared_mutex>

// Namespace alias for nested namespace
namespace VH = Vixen::Hash;

// Helper function to compute checksum for file contents using project Hash library
static std::string ComputeSourceChecksum_Helper(const std::string& sourcePath) {
    try {
        std::ifstream file(sourcePath, std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            return "";
        }
        std::streamsize size = file.tellg();
        file.seekg(0, std::ios::beg);

        std::vector<uint8_t> buffer(size);
        if (!file.read(reinterpret_cast<char*>(buffer.data()), size)) {
            return "";
        }

        // Use project-wide hash function
        return VH::ComputeSHA256Hex(buffer.data(), buffer.size());
    } catch (const std::exception&) {
        return "";
    }
}

namespace CashSystem {

std::shared_ptr<ShaderModuleWrapper> ShaderModuleCacher::GetOrCreate(const ShaderModuleCreateParams& ci) {
    auto key = ComputeKey(ci);

    // Lock-free hit probe (logging only); the base handles the miss/pending path: one builder
    // per key, same-key callers wait on the key's slot holding nothing (P4).
    if (auto hit = Find(key)) {
        LOG_DEBUG("CACHE HIT for " + ci.shaderName + " (key=" + std::to_string(key) + ")");
        return hit;
    }

    LOG_DEBUG("CACHE MISS for " + ci.shaderName + " (key=" + std::to_string(key) + "), creating or joining the builder...");

    // Call parent implementation which will invoke Create()
    return TypedCacher<ShaderModuleWrapper, ShaderModuleCreateParams>::GetOrCreate(ci);
}

std::shared_ptr<ShaderModuleWrapper> ShaderModuleCacher::GetOrCreateShaderModule(
    const std::string& sourcePath,
    const std::string& entryPoint,
    const std::vector<std::string>& macros,
    VkShaderStageFlagBits stage,
    const std::string& shaderName)
{
    LOG_DEBUG("GetOrCreateShaderModule: " + shaderName + ", source=" + sourcePath + ", stage=" + std::to_string(stage));

    ShaderModuleCreateParams params;
    params.sourcePath = sourcePath;
    params.entryPoint = entryPoint;
    params.macroDefinitions = macros;
    params.stage = stage;
    params.shaderName = shaderName.empty() ? sourcePath : shaderName;
    params.sourceChecksum = ComputeSourceChecksum(sourcePath);

    uint64_t key = ComputeKey(params);
    LOG_DEBUG("cache_key=" + std::to_string(key) + ", checksum=" + params.sourceChecksum);

    auto result = GetOrCreate(params);

    LOG_DEBUG("GetOrCreateShaderModule complete: VkShaderModule=" + std::to_string(reinterpret_cast<uint64_t>(result->shaderModule)));

    return result;
}

std::shared_ptr<ShaderModuleWrapper> ShaderModuleCacher::GetOrCreateFromSpirv(
    const std::vector<uint32_t>& spirvCode,
    const std::string& entryPoint,
    const std::vector<std::string>& macros,
    VkShaderStageFlagBits stage,
    const std::string& shaderName)
{
    LOG_DEBUG("GetOrCreateFromSpirv: " + shaderName + ", SPIR-V size=" + std::to_string(spirvCode.size()) + " words, stage=" + std::to_string(stage));

    // Debug: Check SPIR-V header (first 5 words)
    if (spirvCode.size() < 5) {
        LOG_ERROR("SPIR-V too small (< 5 words)");
    }

    // Compute hash of SPIR-V code for cache key
    std::uint64_t spirvHash = 14695981039346656037ULL;
    for (uint32_t word : spirvCode) {
        spirvHash ^= word;
        spirvHash *= 1099511628211ULL;
    }
    std::ostringstream oss;
    oss << std::hex << spirvHash;
    std::string spirvChecksum = oss.str();

    // Create pseudo-source path from shader name and checksum (for cache key)
    std::string pseudoSourcePath = "spirv://" + shaderName + "/" + spirvChecksum;

    ShaderModuleCreateParams params;
    params.sourcePath = pseudoSourcePath;
    params.entryPoint = entryPoint;
    params.macroDefinitions = macros;
    params.stage = stage;
    params.shaderName = shaderName;
    params.sourceChecksum = spirvChecksum;

    uint64_t key = ComputeKey(params);
    LOG_DEBUG("cache_key=" + std::to_string(key));

    // Check cache first (lock-free probe of the published generation)
    if (auto hit = Find(key)) {
        ::Vixen::PrepareCompileProbe::RecordSpirvRequest(spirvCode.size() * sizeof(uint32_t), true);
        if (::Vixen::PrepareCompileProbe::Enabled()) {
            std::fprintf(stderr, "[PREP_SPIRV] node=%s shader=%s bytes=%zu module_cache=hit\n",
                ::Vixen::PrepareCompileProbe::ActiveNodeName(), shaderName.c_str(),
                spirvCode.size() * sizeof(uint32_t));
        }
        LOG_DEBUG("CACHE HIT for SPIR-V " + shaderName + " (key=" + std::to_string(key) + ")");
        return hit;
    }

    ::Vixen::PrepareCompileProbe::RecordSpirvRequest(spirvCode.size() * sizeof(uint32_t), false);
    if (::Vixen::PrepareCompileProbe::Enabled()) {
        std::fprintf(stderr, "[PREP_SPIRV] node=%s shader=%s bytes=%zu module_cache=miss\n",
            ::Vixen::PrepareCompileProbe::ActiveNodeName(), shaderName.c_str(),
            spirvCode.size() * sizeof(uint32_t));
    }
    LOG_DEBUG("CACHE MISS for SPIR-V " + shaderName + " (key=" + std::to_string(key) + "), creating new VkShaderModule...");

    // Create wrapper directly from SPIR-V
    auto wrapper = std::make_shared<ShaderModuleWrapper>();
    wrapper->shaderName = shaderName;
    wrapper->stage = stage;
    wrapper->sourcePath = pseudoSourcePath;
    wrapper->entryPoint = entryPoint;
    wrapper->macroDefinitions = macros;
    wrapper->spirvCode = spirvCode;

    // Create VkShaderModule from SPIR-V
    if (!wrapper->spirvCode.empty() && GetDevice()) {
        VkShaderModuleCreateInfo moduleCreateInfo{};
        moduleCreateInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        moduleCreateInfo.codeSize = wrapper->spirvCode.size() * sizeof(uint32_t);
        moduleCreateInfo.pCode = wrapper->spirvCode.data();

        VkResult result = vkCreateShaderModule(
            GetDevice()->device,
            &moduleCreateInfo,
            nullptr,
            &wrapper->shaderModule
        );

        if (result != VK_SUCCESS) {
            LOG_ERROR("FAILED to create VkShaderModule from SPIR-V (VkResult=" + std::to_string(result) + ")");
            throw std::runtime_error("Failed to create shader module from SPIR-V: " + shaderName);
        }

        LOG_DEBUG("VkShaderModule created from SPIR-V: " + std::to_string(reinterpret_cast<uint64_t>(wrapper->shaderModule)));
    }

    // Publish the result. If another thread published this key first, its module is canonical
    // (same key => interchangeable value) and ours is released.
    auto published = Publish(key, params, wrapper);
    if (published != wrapper && wrapper->shaderModule != VK_NULL_HANDLE && GetDevice()) {
        vkDestroyShaderModule(GetDevice()->device, wrapper->shaderModule, nullptr);
        wrapper->shaderModule = VK_NULL_HANDLE;
    }

    LOG_DEBUG("GetOrCreateFromSpirv complete: VkShaderModule=" + std::to_string(reinterpret_cast<uint64_t>(published->shaderModule)));

    return published;
}

std::shared_ptr<ShaderModuleWrapper> ShaderModuleCacher::Create(const ShaderModuleCreateParams& ci) {
    LOG_DEBUG("Creating new shader module: " + ci.shaderName);

    auto wrapper = std::make_shared<ShaderModuleWrapper>();
    wrapper->shaderName = ci.shaderName;
    wrapper->stage = ci.stage;
    wrapper->sourcePath = ci.sourcePath;
    wrapper->entryPoint = ci.entryPoint;
    wrapper->macroDefinitions = ci.macroDefinitions;

    // Load/compile SPIR-V bytecode
    LOG_DEBUG("Loading SPIR-V bytecode...");
    CompileShader(ci, *wrapper);
    LOG_DEBUG("SPIR-V loaded: " + std::to_string(wrapper->spirvCode.size()) + " uint32_t words");

    // Create VkShaderModule from SPIR-V
    if (!wrapper->spirvCode.empty() && GetDevice()) {
        VkShaderModuleCreateInfo moduleCreateInfo{};
        moduleCreateInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        moduleCreateInfo.codeSize = wrapper->spirvCode.size() * sizeof(uint32_t);
        moduleCreateInfo.pCode = wrapper->spirvCode.data();

        VkResult result = vkCreateShaderModule(
            GetDevice()->device,
            &moduleCreateInfo,
            nullptr,
            &wrapper->shaderModule
        );

        if (result != VK_SUCCESS) {
            LOG_ERROR("FAILED to create VkShaderModule (VkResult=" + std::to_string(result) + ")");
            throw std::runtime_error("Failed to create shader module: " + wrapper->shaderName);
        }

        LOG_DEBUG("VkShaderModule created: " + std::to_string(reinterpret_cast<uint64_t>(wrapper->shaderModule)));
    }

    LOG_DEBUG("Shader module creation complete");
    return wrapper;
}

std::uint64_t ShaderModuleCacher::ComputeKey(const ShaderModuleCreateParams& ci) const {
    // Use CacheKeyHasher for deterministic, binary hashing
    CacheKeyHasher hasher;
    hasher.Add(ci.sourcePath)
          .Add(ci.entryPoint)
          .Add(static_cast<uint32_t>(ci.stage))
          .Add(ci.sourceChecksum);

    hasher.Add(static_cast<uint32_t>(ci.macroDefinitions.size()));
    for (const auto& macro : ci.macroDefinitions) {
        hasher.Add(macro);
    }

    return hasher.Finalize();
}

std::string ShaderModuleCacher::ComputeSourceChecksum(const std::string& sourcePath) const {
    return ComputeSourceChecksum_Helper(sourcePath);
}

void ShaderModuleCacher::CompileShader(const ShaderModuleCreateParams& ci, ShaderModuleWrapper& wrapper) {
    // TODO: Integrate with ShaderManagement library for compilation
    // For now, load precompiled SPIR-V file

    // Try to load SPIR-V file
    std::string spirvPath = ci.sourcePath;

    // If source path doesn't end with .spv, assume it's source and look for .spv
    if (spirvPath.find(".spv") == std::string::npos) {
        size_t lastDot = spirvPath.find_last_of('.');
        if (lastDot != std::string::npos) {
            spirvPath = spirvPath.substr(0, lastDot) + ".spv";
        } else {
            spirvPath += ".spv";
        }
    }

    LOG_DEBUG("Resolved SPIR-V path: " + spirvPath);

    try {
        std::ifstream file(spirvPath, std::ios::binary | std::ios::ate);
        if (file.is_open()) {
            size_t fileSize = static_cast<size_t>(file.tellg());
            file.seekg(0);

            LOG_DEBUG("File opened, size: " + std::to_string(fileSize) + " bytes");

            // SPIR-V is a stream of uint32_t words; a size that isn't a multiple of 4 (or is
            // empty) cannot be valid SPIR-V and would previously overflow the destination
            // buffer by up to 3 bytes (V-M7: resize() rounded down, memcpy() copied fileSize).
            if (fileSize == 0 || fileSize % sizeof(uint32_t) != 0) {
                throw std::runtime_error("SPIR-V file size " + std::to_string(fileSize) +
                                          " is not a non-zero multiple of 4: " + spirvPath);
            }

            std::vector<char> buffer(fileSize);
            if (!file.read(buffer.data(), static_cast<std::streamsize>(fileSize))) {
                throw std::runtime_error("Failed to read SPIR-V file contents: " + spirvPath);
            }

            wrapper.spirvCode.resize(fileSize / sizeof(uint32_t));
            std::memcpy(wrapper.spirvCode.data(), buffer.data(), wrapper.spirvCode.size() * sizeof(uint32_t));

            // Reject anything that doesn't start with the SPIR-V magic number before it ever
            // reaches vkCreateShaderModule.
            constexpr uint32_t kSpirvMagic = 0x07230203u;
            if (wrapper.spirvCode.empty() || wrapper.spirvCode[0] != kSpirvMagic) {
                throw std::runtime_error("SPIR-V magic number mismatch: " + spirvPath);
            }

            LOG_DEBUG("SPIR-V loaded successfully");
        } else {
            LOG_ERROR("FAILED to open file: " + spirvPath);
            throw std::runtime_error("Failed to open SPIR-V file: " + spirvPath);
        }
    } catch (const std::exception& e) {
        LOG_ERROR("EXCEPTION: " + std::string(e.what()));
        throw std::runtime_error("Shader compilation failed for " + ci.shaderName + ": " + e.what());
    }
}

void ShaderModuleCacher::Cleanup() {
    LOG_INFO("Cleaning up " + std::to_string(EntryCount()) + " cached shader modules");

    // Destroy all cached VkShaderModule handles. Walks the published generation (teardown is
    // the quiescent point; the walk holds nothing), then Clear() retires it.
    if (GetDevice()) {
        ForEachEntry([&](const CacheEntry& entry) {
            if (entry.resource && entry.resource->shaderModule != VK_NULL_HANDLE) {
                LOG_DEBUG("Destroying VkShaderModule: " + std::to_string(reinterpret_cast<uint64_t>(entry.resource->shaderModule)));
                vkDestroyShaderModule(GetDevice()->device, entry.resource->shaderModule, nullptr);
                entry.resource->shaderModule = VK_NULL_HANDLE;
            }
        });
    }

    // Clear the cache entries after destroying resources
    Clear();

    LOG_INFO("Cleanup complete");
}

// No per-tree payload. Every production caller hands the SPIR-V in (GetOrCreateFromSpirv), so a
// stored copy saves nothing: the words come from ShaderManagement's own per-entry SPIR-V cache and
// creating the VkShaderModule from them is the whole cost either way. The file this cacher used to
// write held every SPIR-V variant the tree had ever seen (2.4 MB to 9.4 MB in one evening of
// captures on ws, 2026-11-22), was rewritten at every exit, and at every start a VkShaderModule
// was created for each stored entry whether or not the run used it.
bool ShaderModuleCacher::SerializePayloadToFile(const std::filesystem::path& /*path*/) const {
    // No payload: the codec publishes no file and removes the one an older build left.
    return true;
}

bool ShaderModuleCacher::DeserializePayloadFromFile(const std::filesystem::path& /*path*/, void* /*device*/) {
    // A file here was written by an older build. It is not used; the next save removes it.
    return true;
}

} // namespace CashSystem