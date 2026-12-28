#pragma once

#include "CacheCodec.h"
#include "RuntimeCachePaths.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string_view>
#include <vector>
#include <vulkan/vulkan.h>

namespace CashSystem {

// Driver-compiled VkPipelineCache blobs outlive a build tree: a fresh build, worktree or exe path
// starts with an empty per-tree cache, yet the blob is valid for the same device and driver. This
// store keeps one blob per (device, driver, kind) under Vixen::SharedDeviceCacheDirectory().
// Every load is rejected, not trusted, unless the envelope identity (vendor, device, driver
// version, pipelineCacheUUID), checksum and the Vulkan header all match this device.

uint64_t SharedPipelineCacheIdentity(const VkPhysicalDeviceProperties& props) noexcept;

std::filesystem::path SharedPipelineCachePath(const VkPhysicalDeviceProperties& props, std::string_view kind);

CacheFileStatus LoadSharedPipelineCacheBlob(
    const std::filesystem::path& path,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    std::vector<uint8_t>& blob,
    std::string* reason = nullptr);

bool SaveSharedPipelineCacheBlob(
    const std::filesystem::path& path,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    const std::vector<uint8_t>& blob,
    std::string* reason = nullptr);

// Reads the cache's current data and stores it. False when the cache is empty or the write fails.
bool PersistPipelineCacheToSharedStore(
    VkDevice device,
    VkPipelineCache cache,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    std::string* reason = nullptr);

// ---- One blob per pipeline ----------------------------------------------------------------------
// A whole-device blob holds every pipeline any run ever compiled, and each process pays for all of
// it: read at start, written back at shutdown (405 MB per process for the compute kind on ws,
// 2026-11-22). An entry holds the driver data of one pipeline, named by that pipeline's content
// key, so a process reads only the pipelines it creates and writes only the ones the driver
// compiled. The key carries no path, tree or process identity: every build tree shares the entries.
// The driver still validates an entry against the real pipeline, so a wrong entry is a miss.
//   <SharedDeviceCacheDirectory>/pipeline-cache/Device_<vendor>_<device>/<kind>/<key>.bin

std::filesystem::path SharedPipelineCacheEntryPath(
    const VkPhysicalDeviceProperties& props, std::string_view kind, uint64_t pipelineKey);

// Loads the entry at `path`. Without a usable entry it takes the pipeline's turn, which all processes share:
// when another owner has it, `onWait` is called, and after the wait the entry of that owner is loaded. So a
// pipeline that several processes need is compiled once. When the result is not Loaded, the caller compiles and
// stores, and then gives `turn` back if it owns it. Nobody waits twice for one pipeline: when the other owner
// failed, was killed or could not store its result, everybody who waited compiles at once, without the turn. A
// store that cannot be locked costs duplicate work only.
CacheFileStatus LoadPipelineCacheEntryOrTurn(
    const std::filesystem::path& path,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    uint64_t pipelineKey,
    std::vector<uint8_t>& blob,
    ::Vixen::FileKeyLock& turn,
    const std::function<void()>& onWait = {},
    std::string* reason = nullptr);

struct PipelineCacheEntry {
    VkPipelineCache cache = VK_NULL_HANDLE;  // owned by the caller: vkDestroyPipelineCache when done
    std::filesystem::path path;
    size_t seedSize = 0;        // bytes loaded from the store; 0 = the cache started empty
    uint64_t seedChecksum = 0;  // CacheChecksum64 of those bytes
    ::Vixen::FileKeyLock compileTurn;  // owned while this process compiles the pipeline; release it after the persist
    bool Seeded() const noexcept { return seedSize != 0; }
};

// A VkPipelineCache for one pipeline, seeded from its entry when a valid one exists and empty
// otherwise. `cache` stays VK_NULL_HANDLE only when the driver cannot create a pipeline cache.
// A present but invalid entry is reported in `reason` and replaced by the next persist.
PipelineCacheEntry OpenPipelineCacheEntry(
    VkDevice device,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    uint64_t pipelineKey,
    std::string* reason = nullptr,
    const std::function<void()>& onWait = {});

enum class PipelineCacheEntryPersist : uint8_t { Unchanged, Stored, Failed };

// Stores `blob` at `path` unless it is byte-equal (size and checksum) to the seed it was loaded
// from. No device needed: the decision and the write are the whole function.
PipelineCacheEntryPersist StorePipelineCacheEntryBlob(
    const std::filesystem::path& path,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    const std::vector<uint8_t>& blob,
    size_t seedSize,
    uint64_t seedChecksum,
    std::string* reason = nullptr);

// Reads the entry's cache after the pipeline was created and stores it when the driver added to it.
PipelineCacheEntryPersist PersistPipelineCacheEntry(
    VkDevice device,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    const PipelineCacheEntry& entry,
    std::string* reason = nullptr);

// A cache seeded from the shared store, or VK_NULL_HANDLE when there is no valid blob.
VkPipelineCache CreatePipelineCacheFromSharedStore(
    VkDevice device,
    const VkPhysicalDeviceProperties& props,
    std::string_view kind,
    std::string* reason = nullptr);

} // namespace CashSystem
