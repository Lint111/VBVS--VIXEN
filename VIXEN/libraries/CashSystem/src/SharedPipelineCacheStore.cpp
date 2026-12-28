#include "pch.h"
#include "SharedPipelineCacheStore.h"
#include "PipelineCacher.h"
#include "RuntimeCachePaths.h"

#include <cstdio>
#include <cstring>

namespace CashSystem {

namespace {

constexpr std::string_view kEnvelopeType = "shared-vk-pipeline-cache";

void SetReason(std::string* reason, std::string text) {
    if (reason) *reason = std::move(text);
}

} // namespace

uint64_t SharedPipelineCacheIdentity(const VkPhysicalDeviceProperties& props) noexcept {
    struct Identity {
        uint32_t vendorID;
        uint32_t deviceID;
        uint32_t driverVersion;
        uint8_t pipelineCacheUUID[VK_UUID_SIZE];
    } identity{};
    identity.vendorID = props.vendorID;
    identity.deviceID = props.deviceID;
    identity.driverVersion = props.driverVersion;
    std::memcpy(identity.pipelineCacheUUID, props.pipelineCacheUUID, VK_UUID_SIZE);
    return CacheChecksum64(&identity, sizeof(identity));
}

std::filesystem::path SharedPipelineCachePath(const VkPhysicalDeviceProperties& props, std::string_view kind) {
    char deviceDirectory[48];
    std::snprintf(deviceDirectory, sizeof(deviceDirectory), "Device_%08x_%08x", props.vendorID, props.deviceID);
    return ::Vixen::SharedDeviceCacheDirectory() / "pipeline-cache" / deviceDirectory / (std::string(kind) + ".bin");
}

CacheFileStatus LoadSharedPipelineCacheBlob(
    const std::filesystem::path& path,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    std::vector<uint8_t>& blob,
    std::string* reason
) {
    blob.clear();
    std::vector<char> payload;
    std::string error;
    const auto status = ReadCacheEnvelopeBytes(
        path, SharedPipelineCacheIdentity(props), std::string(kEnvelopeType) + ":" + std::string(kind), payload, &error);
    if (status != CacheFileStatus::Loaded) {
        SetReason(reason, error);
        return status;
    }

    std::vector<uint8_t> candidate(payload.begin(), payload.end());
    if (!PipelineCacheBlobMatchesDevice(candidate, props)) {
        SetReason(reason, "pipeline cache header does not match this device/driver");
        return CacheFileStatus::Rejected;
    }
    blob = std::move(candidate);
    return CacheFileStatus::Loaded;
}

bool SaveSharedPipelineCacheBlob(
    const std::filesystem::path& path,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    const std::vector<uint8_t>& blob,
    std::string* reason
) {
    if (!PipelineCacheBlobMatchesDevice(blob, props)) {
        SetReason(reason, "refusing to store a blob whose header does not match this device/driver");
        return false;
    }
    const std::vector<char> payload(blob.begin(), blob.end());
    std::string error;
    if (!WriteCacheEnvelopeBytesAtomically(
            path, SharedPipelineCacheIdentity(props), std::string(kEnvelopeType) + ":" + std::string(kind), payload, &error)) {
        SetReason(reason, error);
        return false;
    }
    return true;
}

bool PersistPipelineCacheToSharedStore(
    VkDevice device,
    VkPipelineCache cache,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    std::string* reason
) {
    if (device == VK_NULL_HANDLE || cache == VK_NULL_HANDLE) {
        SetReason(reason, "no pipeline cache to persist");
        return false;
    }
    size_t size = 0;
    if (vkGetPipelineCacheData(device, cache, &size, nullptr) != VK_SUCCESS || size == 0) {
        SetReason(reason, "pipeline cache has no data");
        return false;
    }
    std::vector<uint8_t> blob(size);
    if (vkGetPipelineCacheData(device, cache, &size, blob.data()) != VK_SUCCESS) {
        SetReason(reason, "vkGetPipelineCacheData failed");
        return false;
    }
    blob.resize(size);
    return SaveSharedPipelineCacheBlob(SharedPipelineCachePath(props, kind), props, kind, blob, reason);
}

std::filesystem::path SharedPipelineCacheEntryPath(
    const VkPhysicalDeviceProperties& props, std::string_view kind, uint64_t pipelineKey) {
    char entryName[24];
    std::snprintf(entryName, sizeof(entryName), "%016llx.bin", static_cast<unsigned long long>(pipelineKey));
    // <device directory>/<kind>.bin is the whole-device blob; the entries sit beside it in <kind>/.
    return SharedPipelineCachePath(props, kind).replace_extension() / entryName;
}

CacheFileStatus LoadPipelineCacheEntryOrTurn(
    const std::filesystem::path& path,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    uint64_t pipelineKey,
    std::vector<uint8_t>& blob,
    ::Vixen::FileKeyLock& turn,
    const std::function<void()>& onWait,
    std::string* reason
) {
    const auto status = LoadSharedPipelineCacheBlob(path, props, kind, blob, reason);
    if (status == CacheFileStatus::Loaded) return status;

    auto lockFile = path.parent_path();
    lockFile += ".lock";
    std::string lockError;
    bool waited = false;
    turn = ::Vixen::FileKeyLock::Acquire(lockFile, pipelineKey, [&] {
        waited = true;
        if (onWait) onWait();
    }, &lockError);
    if (!turn.Owned()) {
        SetReason(reason, "no turn: " + lockError);
        return status;
    }
    // Another owner may have stored the entry since the first look.
    std::string loadReason;
    const auto afterTurn = LoadSharedPipelineCacheBlob(path, props, kind, blob, &loadReason);
    if (afterTurn == CacheFileStatus::Loaded || waited) turn.Release();
    SetReason(reason, afterTurn != CacheFileStatus::Loaded && waited
        ? "the process that compiled it left no usable result " + loadReason : loadReason);
    return afterTurn;
}

PipelineCacheEntry OpenPipelineCacheEntry(
    VkDevice device,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    uint64_t pipelineKey,
    std::string* reason,
    const std::function<void()>& onWait
) {
    PipelineCacheEntry entry;
    entry.path = SharedPipelineCacheEntryPath(props, kind, pipelineKey);
    if (device == VK_NULL_HANDLE) {
        SetReason(reason, "no device");
        return entry;
    }

    std::vector<uint8_t> blob;
    std::string loadReason;
    const auto status = LoadPipelineCacheEntryOrTurn(
        entry.path, props, kind, pipelineKey, blob, entry.compileTurn, onWait, &loadReason);
    if (status == CacheFileStatus::Loaded) {
        VkPipelineCacheCreateInfo seeded{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        seeded.initialDataSize = blob.size();
        seeded.pInitialData = blob.data();
        if (vkCreatePipelineCache(device, &seeded, nullptr, &entry.cache) == VK_SUCCESS) {
            entry.seedSize = blob.size();
            entry.seedChecksum = CacheChecksum64(blob.data(), blob.size());
            return entry;
        }
        entry.cache = VK_NULL_HANDLE;
        SetReason(reason, "vkCreatePipelineCache rejected the stored entry " + entry.path.string());
    } else if (status != CacheFileStatus::Missing || !entry.compileTurn.Owned()) {
        SetReason(reason, "no usable entry " + entry.path.string() + ": " + loadReason);
    }

    VkPipelineCacheCreateInfo empty{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    if (vkCreatePipelineCache(device, &empty, nullptr, &entry.cache) != VK_SUCCESS) {
        entry.cache = VK_NULL_HANDLE;
        SetReason(reason, "vkCreatePipelineCache failed for an empty cache");
    }
    return entry;
}

PipelineCacheEntryPersist StorePipelineCacheEntryBlob(
    const std::filesystem::path& path,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    const std::vector<uint8_t>& blob,
    size_t seedSize,
    uint64_t seedChecksum,
    std::string* reason
) {
    if (blob.size() == seedSize && CacheChecksum64(blob.data(), blob.size()) == seedChecksum) {
        return PipelineCacheEntryPersist::Unchanged;
    }
    return SaveSharedPipelineCacheBlob(path, props, kind, blob, reason)
        ? PipelineCacheEntryPersist::Stored
        : PipelineCacheEntryPersist::Failed;
}

PipelineCacheEntryPersist PersistPipelineCacheEntry(
    VkDevice device,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    const PipelineCacheEntry& entry,
    std::string* reason
) {
    if (device == VK_NULL_HANDLE || entry.cache == VK_NULL_HANDLE) {
        SetReason(reason, "no pipeline cache to persist");
        return PipelineCacheEntryPersist::Failed;
    }
    size_t size = 0;
    if (vkGetPipelineCacheData(device, entry.cache, &size, nullptr) != VK_SUCCESS || size == 0) {
        SetReason(reason, "pipeline cache has no data");
        return PipelineCacheEntryPersist::Failed;
    }
    std::vector<uint8_t> blob(size);
    if (vkGetPipelineCacheData(device, entry.cache, &size, blob.data()) != VK_SUCCESS) {
        SetReason(reason, "vkGetPipelineCacheData failed");
        return PipelineCacheEntryPersist::Failed;
    }
    blob.resize(size);
    return StorePipelineCacheEntryBlob(entry.path, props, kind, blob, entry.seedSize, entry.seedChecksum, reason);
}

VkPipelineCache CreatePipelineCacheFromSharedStore(
    VkDevice device,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    std::string* reason
) {
    std::vector<uint8_t> blob;
    if (LoadSharedPipelineCacheBlob(SharedPipelineCachePath(props, kind), props, kind, blob, reason) !=
        CacheFileStatus::Loaded) {
        return VK_NULL_HANDLE;
    }
    VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    info.initialDataSize = blob.size();
    info.pInitialData = blob.data();
    VkPipelineCache cache = VK_NULL_HANDLE;
    if (vkCreatePipelineCache(device, &info, nullptr, &cache) != VK_SUCCESS) {
        SetReason(reason, "vkCreatePipelineCache rejected the stored blob");
        return VK_NULL_HANDLE;
    }
    return cache;
}

} // namespace CashSystem
