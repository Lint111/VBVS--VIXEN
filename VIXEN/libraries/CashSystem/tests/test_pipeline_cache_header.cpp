// Pipeline-cache blob header/UUID validation (audit V-M8): PipelineCacheBlobMatchesDevice is a
// pure function over VkPipelineCacheHeaderVersionOne — no VkDevice needed, just hand-built
// 32-byte headers.

#include "ScopedEnvironment.h"
#include <gtest/gtest.h>
#include <ComputePipelineCacher.h>
#include <DescriptorSetLayoutCacher.h>
#include <PipelineCacher.h>
#include <SharedPipelineCacheStore.h>
#include <ShaderModuleCacher.h>
#include <RuntimeCachePaths.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#endif

namespace {

VkPhysicalDeviceProperties MakeProps(uint32_t vendorID, uint32_t deviceID, uint8_t uuidByte) {
    VkPhysicalDeviceProperties props{};
    props.vendorID = vendorID;
    props.deviceID = deviceID;
    std::memset(props.pipelineCacheUUID, uuidByte, VK_UUID_SIZE);
    return props;
}

std::vector<uint8_t> MakeHeader(uint32_t headerVersion, uint32_t vendorID, uint32_t deviceID, uint8_t uuidByte, size_t extraBytes = 0) {
    std::vector<uint8_t> blob(32 + extraBytes, 0);
    uint32_t headerSize = 32;
    std::memcpy(blob.data() + 0, &headerSize, sizeof(headerSize));
    std::memcpy(blob.data() + 4, &headerVersion, sizeof(headerVersion));
    std::memcpy(blob.data() + 8, &vendorID, sizeof(vendorID));
    std::memcpy(blob.data() + 12, &deviceID, sizeof(deviceID));
    std::memset(blob.data() + 16, uuidByte, VK_UUID_SIZE);
    return blob;
}

}  // namespace

TEST(PipelineCacheHeader, MatchingHeaderAndUUIDPasses) {
    const auto props = MakeProps(0x10DE, 0x2684, 0x42);
    const auto blob = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x10DE, 0x2684, 0x42);
    EXPECT_TRUE(CashSystem::PipelineCacheBlobMatchesDevice(blob, props));
}

TEST(PipelineCacheHeader, WrongUUIDFails) {
    const auto props = MakeProps(0x10DE, 0x2684, 0x42);
    const auto blob = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x10DE, 0x2684, 0x99);
    EXPECT_FALSE(CashSystem::PipelineCacheBlobMatchesDevice(blob, props));
}

TEST(PipelineCacheHeader, WrongVendorIdFails) {
    const auto props = MakeProps(0x10DE, 0x2684, 0x42);
    const auto blob = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x1002, 0x2684, 0x42);
    EXPECT_FALSE(CashSystem::PipelineCacheBlobMatchesDevice(blob, props));
}

TEST(PipelineCacheHeader, WrongDeviceIdFails) {
    const auto props = MakeProps(0x10DE, 0x2684, 0x42);
    const auto blob = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x10DE, 0x1234, 0x42);
    EXPECT_FALSE(CashSystem::PipelineCacheBlobMatchesDevice(blob, props));
}

TEST(PipelineCacheHeader, WrongHeaderVersionFails) {
    const auto props = MakeProps(0x10DE, 0x2684, 0x42);
    const auto blob = MakeHeader(999, 0x10DE, 0x2684, 0x42);
    EXPECT_FALSE(CashSystem::PipelineCacheBlobMatchesDevice(blob, props));
}

TEST(PipelineCacheHeader, TooShortBlobFails) {
    const auto props = MakeProps(0x10DE, 0x2684, 0x42);
    std::vector<uint8_t> blob(16, 0);  // shorter than the 32-byte header
    EXPECT_FALSE(CashSystem::PipelineCacheBlobMatchesDevice(blob, props));
}

TEST(PipelineCacheHeader, EmptyBlobFails) {
    const auto props = MakeProps(0x10DE, 0x2684, 0x42);
    EXPECT_FALSE(CashSystem::PipelineCacheBlobMatchesDevice({}, props));
}

TEST(PipelineCacheHeader, MatchingHeaderWithTrailingDataPasses) {
    const auto props = MakeProps(0x10DE, 0x2684, 0x42);
    const auto blob = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x10DE, 0x2684, 0x42, /*extraBytes=*/128);
    EXPECT_TRUE(CashSystem::PipelineCacheBlobMatchesDevice(blob, props));
}

// ---- Shared (device/driver-keyed) pipeline cache store ----------------------------------------

namespace {

struct SharedStoreSandbox {
    std::filesystem::path root;
    SharedStoreSandbox() {
        root = std::filesystem::temp_directory_path() /
               ("vixen_shared_store_test_" + std::to_string(Vixen::CurrentProcessId()));
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
    }
    ~SharedStoreSandbox() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

void SetEnvironment(const char* name, const char* value) {
    Vixen::Core::Env::Set(name, value);
}

}  // namespace

TEST(SharedPipelineCacheStore, RoundTripsABlobForTheSameDeviceAndDriver) {
    SharedStoreSandbox sandbox;
    auto props = MakeProps(0x1002, 0x744C, 0x42);
    props.driverVersion = 7;
    const auto blob = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x1002, 0x744C, 0x42, 64);
    const auto path = sandbox.root / "compute.bin";

    ASSERT_TRUE(CashSystem::SaveSharedPipelineCacheBlob(path, props, "compute", blob));

    std::vector<uint8_t> loaded;
    EXPECT_EQ(CashSystem::LoadSharedPipelineCacheBlob(path, props, "compute", loaded), CashSystem::CacheFileStatus::Loaded);
    EXPECT_EQ(loaded, blob);
}

TEST(SharedPipelineCacheStore, MissingFileIsMissingNotAnError) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    std::vector<uint8_t> loaded;
    EXPECT_EQ(CashSystem::LoadSharedPipelineCacheBlob(sandbox.root / "none.bin", props, "compute", loaded),
              CashSystem::CacheFileStatus::Missing);
    EXPECT_TRUE(loaded.empty());
}

TEST(SharedPipelineCacheStore, DriverVersionChangeIsRejected) {
    SharedStoreSandbox sandbox;
    auto props = MakeProps(0x1002, 0x744C, 0x42);
    props.driverVersion = 7;
    const auto blob = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x1002, 0x744C, 0x42, 64);
    const auto path = sandbox.root / "compute.bin";
    ASSERT_TRUE(CashSystem::SaveSharedPipelineCacheBlob(path, props, "compute", blob));

    props.driverVersion = 8;
    std::vector<uint8_t> loaded;
    EXPECT_EQ(CashSystem::LoadSharedPipelineCacheBlob(path, props, "compute", loaded), CashSystem::CacheFileStatus::Rejected);
    EXPECT_TRUE(loaded.empty());
}

TEST(SharedPipelineCacheStore, MismatchedVulkanHeaderIsRejectedOnSaveAndOnLoad) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    const auto otherUuid = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x1002, 0x744C, 0x99, 64);
    const auto path = sandbox.root / "compute.bin";
    EXPECT_FALSE(CashSystem::SaveSharedPipelineCacheBlob(path, props, "compute", otherUuid));
    EXPECT_FALSE(std::filesystem::exists(path));

    // A valid envelope (right identity and checksum) around a blob with another device UUID.
    const std::vector<char> payload(otherUuid.begin(), otherUuid.end());
    ASSERT_TRUE(CashSystem::WriteCacheEnvelopeBytesAtomically(
        path, CashSystem::SharedPipelineCacheIdentity(props), "shared-vk-pipeline-cache:compute", payload));
    std::vector<uint8_t> loaded;
    EXPECT_EQ(CashSystem::LoadSharedPipelineCacheBlob(path, props, "compute", loaded), CashSystem::CacheFileStatus::Rejected);
    EXPECT_TRUE(loaded.empty());
}

TEST(SharedPipelineCacheStore, CorruptedPayloadIsRejected) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    const auto blob = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x1002, 0x744C, 0x42, 64);
    const auto path = sandbox.root / "compute.bin";
    ASSERT_TRUE(CashSystem::SaveSharedPipelineCacheBlob(path, props, "compute", blob));
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(-1, std::ios::end);
        file.put('\x7f');
    }
    std::vector<uint8_t> loaded;
    EXPECT_EQ(CashSystem::LoadSharedPipelineCacheBlob(path, props, "compute", loaded), CashSystem::CacheFileStatus::Rejected);
    EXPECT_TRUE(loaded.empty());
}

TEST(SharedPipelineCacheStore, KindsAreIsolated) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    const auto blob = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x1002, 0x744C, 0x42, 64);
    const auto path = sandbox.root / "compute.bin";
    ASSERT_TRUE(CashSystem::SaveSharedPipelineCacheBlob(path, props, "compute", blob));
    std::vector<uint8_t> loaded;
    EXPECT_EQ(CashSystem::LoadSharedPipelineCacheBlob(path, props, "graphics", loaded), CashSystem::CacheFileStatus::Rejected);
}

TEST(SharedPipelineCacheStore, PathFollowsTheSharedCacheEnvironment) {
    SharedStoreSandbox sandbox;
    SetEnvironment("VIXEN_SHARED_CACHE_DIR", sandbox.root.string().c_str());
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    const auto path = CashSystem::SharedPipelineCachePath(props, "graphics");
    EXPECT_EQ(path.parent_path().parent_path().parent_path(), sandbox.root);
    EXPECT_EQ(path.filename().string(), "graphics.bin");
    SetEnvironment("VIXEN_SHARED_CACHE_DIR", "");
}

// ---- One blob per pipeline (entries) ------------------------------------------------------------

namespace {

std::vector<uint8_t> EntryBlob(uint8_t fill, size_t extraBytes = 64) {
    auto blob = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x1002, 0x744C, 0x42, extraBytes);
    std::fill(blob.begin() + 32, blob.end(), fill);
    return blob;
}

size_t FileCount(const std::filesystem::path& directory) {
    size_t count = 0;
    for (const auto& item : std::filesystem::directory_iterator(directory)) {
        (void)item;
        ++count;
    }
    return count;
}

}  // namespace

TEST(SharedPipelineCacheEntry, PathIsThePipelineKeyUnderTheDeviceAndKindAndNamesNoTree) {
    SharedStoreSandbox sandbox;
    SetEnvironment("VIXEN_SHARED_CACHE_DIR", sandbox.root.string().c_str());
    const auto props = MakeProps(0x1002, 0x744C, 0x42);

    const auto first = CashSystem::SharedPipelineCacheEntryPath(props, "compute", 0x0123456789abcdefull);
    EXPECT_EQ(first.filename().string(), "0123456789abcdef.bin");
    EXPECT_EQ(first.parent_path().filename().string(), "compute");
    EXPECT_EQ(first.parent_path().parent_path(), CashSystem::SharedPipelineCachePath(props, "compute").parent_path());
    EXPECT_NE(first, CashSystem::SharedPipelineCacheEntryPath(props, "compute", 0x0123456789abcdeeull));
    EXPECT_NE(first, CashSystem::SharedPipelineCacheEntryPath(props, "graphics", 0x0123456789abcdefull));

    // Another build tree (its own runtime cache directory) resolves the same entry.
    SetEnvironment("VIXEN_CACHE_DIR", (sandbox.root / "tree-b" / "runtime-cache").string().c_str());
    EXPECT_EQ(first, CashSystem::SharedPipelineCacheEntryPath(props, "compute", 0x0123456789abcdefull));
    SetEnvironment("VIXEN_CACHE_DIR", "");
    SetEnvironment("VIXEN_SHARED_CACHE_DIR", "");
}

TEST(SharedPipelineCacheEntry, StoresOnlyWhatTheDriverAdded) {
    SharedStoreSandbox sandbox;
    auto props = MakeProps(0x1002, 0x744C, 0x42);
    props.driverVersion = 7;
    const auto path = sandbox.root / "compute" / "00000000000000aa.bin";
    const auto compiled = EntryBlob(0x11);

    // Nothing was loaded (seed size 0): the driver compiled the pipeline, the entry is stored.
    EXPECT_EQ(CashSystem::StorePipelineCacheEntryBlob(path, props, "compute", compiled, 0, 0),
              CashSystem::PipelineCacheEntryPersist::Stored);
    std::vector<uint8_t> loaded;
    ASSERT_EQ(CashSystem::LoadSharedPipelineCacheBlob(path, props, "compute", loaded), CashSystem::CacheFileStatus::Loaded);
    EXPECT_EQ(loaded, compiled);

    // A warm run reads the entry and the driver returns the same bytes: the file is not touched.
    // An older write time would be replaced by a rewrite, so it proves there was none.
    const auto stamped = std::filesystem::last_write_time(path) - std::chrono::hours(48);
    std::filesystem::last_write_time(path, stamped);
    EXPECT_EQ(CashSystem::StorePipelineCacheEntryBlob(
                  path, props, "compute", loaded, loaded.size(), CashSystem::CacheChecksum64(loaded.data(), loaded.size())),
              CashSystem::PipelineCacheEntryPersist::Unchanged);
    EXPECT_EQ(std::filesystem::last_write_time(path), stamped);

    // Same size, different bytes (the driver recompiled): stored again.
    const auto recompiled = EntryBlob(0x22);
    ASSERT_EQ(recompiled.size(), loaded.size());
    EXPECT_EQ(CashSystem::StorePipelineCacheEntryBlob(
                  path, props, "compute", recompiled, loaded.size(), CashSystem::CacheChecksum64(loaded.data(), loaded.size())),
              CashSystem::PipelineCacheEntryPersist::Stored);
    ASSERT_EQ(CashSystem::LoadSharedPipelineCacheBlob(path, props, "compute", loaded), CashSystem::CacheFileStatus::Loaded);
    EXPECT_EQ(loaded, recompiled);
    EXPECT_EQ(FileCount(path.parent_path()), 1u) << "a write left a temporary file beside the entry";
}

TEST(SharedPipelineCacheEntry, ABlobForAnotherDriverIsNeverStored) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    const auto path = sandbox.root / "compute" / "00000000000000bb.bin";
    const auto otherUuid = MakeHeader(VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x1002, 0x744C, 0x99, 64);
    std::string reason;
    EXPECT_EQ(CashSystem::StorePipelineCacheEntryBlob(path, props, "compute", otherUuid, 0, 0, &reason),
              CashSystem::PipelineCacheEntryPersist::Failed);
    EXPECT_FALSE(reason.empty());
    EXPECT_FALSE(std::filesystem::exists(path));
}

TEST(SharedPipelineCacheEntry, ACorruptEntryIsRejectedAndReplacedByTheNextStore) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    const auto path = sandbox.root / "compute" / "00000000000000cc.bin";
    ASSERT_EQ(CashSystem::StorePipelineCacheEntryBlob(path, props, "compute", EntryBlob(0x33), 0, 0),
              CashSystem::PipelineCacheEntryPersist::Stored);
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(-1, std::ios::end);
        file.put('\x7f');
    }
    std::vector<uint8_t> loaded;
    EXPECT_EQ(CashSystem::LoadSharedPipelineCacheBlob(path, props, "compute", loaded), CashSystem::CacheFileStatus::Rejected);

    // Nothing usable was loaded, so the pipeline's fresh driver data replaces the entry.
    const auto fresh = EntryBlob(0x44);
    EXPECT_EQ(CashSystem::StorePipelineCacheEntryBlob(path, props, "compute", fresh, 0, 0),
              CashSystem::PipelineCacheEntryPersist::Stored);
    ASSERT_EQ(CashSystem::LoadSharedPipelineCacheBlob(path, props, "compute", loaded), CashSystem::CacheFileStatus::Loaded);
    EXPECT_EQ(loaded, fresh);
}

// Several GPU test processes create the same pipeline at once (ctest -j with a cold store).
TEST(SharedPipelineCacheEntry, ConcurrentWritersOfOneEntryPublishOneCompleteBlob) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    const auto path = sandbox.root / "compute" / "00000000000000dd.bin";
    constexpr int kWriters = 8;
    constexpr int kRounds = 20;
    std::vector<std::thread> writers;
    std::atomic<int> failed{0};
    for (int writer = 0; writer < kWriters; ++writer) {
        writers.emplace_back([&, writer] {
            const auto blob = EntryBlob(static_cast<uint8_t>(writer + 1), 64 * 1024);
            for (int round = 0; round < kRounds; ++round) {
                if (CashSystem::StorePipelineCacheEntryBlob(path, props, "compute", blob, 0, 0) !=
                    CashSystem::PipelineCacheEntryPersist::Stored) {
                    failed.fetch_add(1);
                }
            }
        });
    }
    for (auto& writer : writers) writer.join();

    // A writer may lose the publish to another writer (the file is replaced while open); what is
    // published must still be one writer's whole blob, with no temporary left behind.
    std::vector<uint8_t> loaded;
    ASSERT_EQ(CashSystem::LoadSharedPipelineCacheBlob(path, props, "compute", loaded), CashSystem::CacheFileStatus::Loaded);
    ASSERT_EQ(loaded.size(), 32u + 64u * 1024u);
    const uint8_t fill = loaded[32];
    EXPECT_GE(fill, 1);
    EXPECT_LE(fill, kWriters);
    EXPECT_EQ(loaded, EntryBlob(fill, 64 * 1024));
    EXPECT_EQ(FileCount(path.parent_path()), 1u) << "a writer left a temporary file beside the entry";
    EXPECT_LT(failed.load(), kWriters * kRounds) << "no writer ever published";
}

// ---- Cachers with nothing to persist ------------------------------------------------------------

// "Some caches failed to save" was logged by every shutdown: DescriptorSetLayoutCacher answered
// "failed" where it meant "nothing to persist".
TEST(CacherWithoutPayload, DescriptorSetLayoutCacherSaveSucceedsAndPublishesNoFile) {
    SharedStoreSandbox sandbox;
    const auto path = sandbox.root / "DescriptorSetLayoutCacher.cache";
    CashSystem::DescriptorSetLayoutCacher cacher;
    EXPECT_TRUE(cacher.SerializeToFile(path));
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_EQ(FileCount(sandbox.root), 0u);
}

// The compute cacher used to write the whole device pipeline cache into the tree at every shutdown
// and read it back at every start. It has no per-tree payload now, and the save removes the blob an
// older build left behind so no later start reads it.
TEST(CacherWithoutPayload, ComputePipelineCacherSaveRemovesTheWholeDeviceBlobOfAnOlderBuild) {
    SharedStoreSandbox sandbox;
    const auto path = sandbox.root / "ComputePipelineCacher.cache";
    {
        std::ofstream stale(path, std::ios::binary);
        stale << "whole-device pipeline cache blob written by an older build";
    }
    ASSERT_TRUE(std::filesystem::exists(path));
    CashSystem::ComputePipelineCacher cacher;
    EXPECT_TRUE(cacher.SerializeToFile(path));
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_EQ(FileCount(sandbox.root), 0u);
}

// Same for the shader module cacher: its callers hand the SPIR-V in, so the per-tree copy of every
// variant ever seen is not written any more and the old file is removed.
TEST(CacherWithoutPayload, ShaderModuleCacherSaveRemovesTheFileOfAnOlderBuild) {
    SharedStoreSandbox sandbox;
    const auto path = sandbox.root / "ShaderModuleCacher.cache";
    {
        std::ofstream stale(path, std::ios::binary);
        stale << "every SPIR-V variant an older build had seen";
    }
    CashSystem::ShaderModuleCacher cacher;
    EXPECT_TRUE(cacher.SerializeToFile(path));
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_EQ(FileCount(sandbox.root), 0u);
}

// ---- Temporaries of dead writers ----------------------------------------------------------------

// A writer killed between "write temporary" and "rename" leaves <name>.tmp.<pid>.<stamp>.<seq>.
// Seven such files of 120 MB each sat in the ws store. The sweep removes them only when the
// process that owned them is gone.
TEST(SharedPipelineCacheEntry, SweepRemovesOnlyTheTemporariesOfDeadWriters) {
    SharedStoreSandbox sandbox;
    const auto directory = sandbox.root / "compute";
    std::filesystem::create_directories(directory);
    const auto touch = [](const std::filesystem::path& path) { std::ofstream(path, std::ios::binary) << "x"; };

    // No process has this identifier: Windows identifiers are multiples of 4, Linux ones stay below 2^22.
    const std::string deadWriter = "4294967293";
    const auto ownWriter = std::to_string(Vixen::CurrentProcessId());
    const auto dead = directory / ("00000000000000aa.bin.tmp." + deadWriter + ".123456.0");
    const auto deadLegacy = directory / ("compute.bin.tmp." + deadWriter + ".2773253401243900.119");
    const auto live = directory / ("00000000000000aa.bin.tmp." + ownWriter + ".123456.1");
    const auto entry = directory / "00000000000000aa.bin";
    const auto notATemporary = directory / "notes.tmp.txt";
    const auto shortName = directory / ("x.tmp." + deadWriter + ".5");
    for (const auto& path : {dead, deadLegacy, live, entry, notATemporary, shortName}) touch(path);

    EXPECT_EQ(Vixen::SweepDeadAtomicWriteTemporaries(directory), 2u);
    EXPECT_FALSE(std::filesystem::exists(dead));
    EXPECT_FALSE(std::filesystem::exists(deadLegacy));
    EXPECT_TRUE(std::filesystem::exists(live)) << "a temporary of a running process was removed";
    EXPECT_TRUE(std::filesystem::exists(entry));
    EXPECT_TRUE(std::filesystem::exists(notATemporary));
    EXPECT_TRUE(std::filesystem::exists(shortName));
    EXPECT_EQ(Vixen::SweepDeadAtomicWriteTemporaries(directory), 0u);
    EXPECT_EQ(Vixen::SweepDeadAtomicWriteTemporaries(sandbox.root / "missing"), 0u);
}

// ---- One turn per key --------------------------------------------------------------------------

TEST(FileKeyLock, ASecondOwnerWaitsForTheSameKeyOnly) {
    SharedStoreSandbox sandbox;
    const auto file = sandbox.root / "new-directory" / "compute.lock";
    constexpr uint64_t kKey = 0x8123456789abcdefull;
    auto first = Vixen::FileKeyLock::Acquire(file, kKey);
    ASSERT_TRUE(first.Owned());

    bool otherKeyWaited = false;
    EXPECT_TRUE(Vixen::FileKeyLock::Acquire(file, kKey + 1, [&] { otherKeyWaited = true; }).Owned());
    EXPECT_FALSE(otherKeyWaited);

    std::promise<void> waitsOrDone;
    std::once_flag once;
    const auto signal = [&] { std::call_once(once, [&] { waitsOrDone.set_value(); }); };
    std::atomic<bool> released{false};
    auto second = std::async(std::launch::async, [&] {
        const auto lock = Vixen::FileKeyLock::Acquire(file, kKey, signal);
        const bool inTurn = lock.Owned() && released.load();
        signal();
        return inTurn;
    });
    waitsOrDone.get_future().wait();
    released = true;
    first.Release();
    EXPECT_TRUE(second.get()) << "the second owner got the turn before the first gave it back";
    EXPECT_FALSE(first.Owned());
}

TEST(FileKeyLock, AFileThatCannotBeOpenedIsReported) {
    SharedStoreSandbox sandbox;
    std::string error;
    EXPECT_FALSE(Vixen::FileKeyLock::Acquire(sandbox.root, 1, {}, &error).Owned());  // a directory
    EXPECT_FALSE(error.empty());
}

// Test processes that start together all miss the same entry. One compiles, the others wait for its result:
// on 2026-12-26 a cold run compiled 52 programs 110 times (finding editor1-20261226-003).
TEST(SharedPipelineCacheEntry, WhoeverMissesAnEntryThatIsBeingCompiledGetsItsResult) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    constexpr uint64_t kKey = 0xeeull;
    const auto path = sandbox.root / "compute" / "00000000000000ee.bin";
    const auto compiled = EntryBlob(0x55);

    std::vector<uint8_t> blob;
    Vixen::FileKeyLock compiling;
    ASSERT_EQ(CashSystem::LoadPipelineCacheEntryOrTurn(path, props, "compute", kKey, blob, compiling),
              CashSystem::CacheFileStatus::Missing);

    std::promise<void> waitsOrDone;
    std::once_flag once;
    const auto signal = [&] { std::call_once(once, [&] { waitsOrDone.set_value(); }); };
    std::vector<uint8_t> received;
    Vixen::FileKeyLock second;
    auto other = std::async(std::launch::async, [&] {
        const auto status = CashSystem::LoadPipelineCacheEntryOrTurn(path, props, "compute", kKey, received, second, signal);
        signal();
        return status;
    });
    waitsOrDone.get_future().wait();
    ASSERT_EQ(CashSystem::StorePipelineCacheEntryBlob(path, props, "compute", compiled, 0, 0),
              CashSystem::PipelineCacheEntryPersist::Stored);
    compiling.Release();

    EXPECT_EQ(other.get(), CashSystem::CacheFileStatus::Loaded) << "the second one compiles the same pipeline again";
    EXPECT_EQ(received, compiled);
    EXPECT_FALSE(second.Owned()) << "nothing is left to compile, so the turn must be free";
}

TEST(SharedPipelineCacheEntry, WhenTheOwnerStoresNothingTheNextOneCompiles) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    const auto path = sandbox.root / "compute" / "00000000000000ef.bin";
    std::vector<uint8_t> blob;
    {
        Vixen::FileKeyLock failed;
        ASSERT_EQ(CashSystem::LoadPipelineCacheEntryOrTurn(path, props, "compute", 0xef, blob, failed),
                  CashSystem::CacheFileStatus::Missing);
        EXPECT_TRUE(failed.Owned());
    }
    Vixen::FileKeyLock next;
    EXPECT_EQ(CashSystem::LoadPipelineCacheEntryOrTurn(path, props, "compute", 0xef, blob, next),
              CashSystem::CacheFileStatus::Missing);
    EXPECT_TRUE(next.Owned());
}

// When the result cannot be stored (a full disk, a driver without cache data), those who waited for it compile side
// by side, as they would without a turn, and not one after the other.
TEST(SharedPipelineCacheEntry, NobodyWaitsTwiceForAResultThatIsNeverStored) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    constexpr uint64_t kKey = 0xf4ull;
    const auto path = sandbox.root / "compute" / "00000000000000f4.bin";
    std::vector<uint8_t> blob;
    Vixen::FileKeyLock owner;
    ASSERT_EQ(CashSystem::LoadPipelineCacheEntryOrTurn(path, props, "compute", kKey, blob, owner),
              CashSystem::CacheFileStatus::Missing);

    constexpr int kWaiters = 3;
    std::promise<void> allWaitOrDone;
    std::atomic<int> signalled{0};
    struct Outcome { CashSystem::CacheFileStatus status; bool waited; bool keptTurn; };
    std::vector<std::future<Outcome>> waiters;
    for (int i = 0; i < kWaiters; ++i) {
        waiters.push_back(std::async(std::launch::async, [&] {
            Outcome outcome{};
            bool said = false;
            const auto signal = [&] {
                if (!std::exchange(said, true) && signalled.fetch_add(1) + 1 == kWaiters) allWaitOrDone.set_value();
            };
            std::vector<uint8_t> mine;
            Vixen::FileKeyLock turn;
            outcome.status = CashSystem::LoadPipelineCacheEntryOrTurn(path, props, "compute", kKey, mine, turn,
                                                                      [&] { outcome.waited = true; signal(); });
            signal();
            outcome.keptTurn = turn.Owned();
            return outcome;
        }));
    }
    allWaitOrDone.get_future().wait();
    owner.Release();  // nothing was stored
    for (auto& waiter : waiters) {
        const Outcome outcome = waiter.get();
        EXPECT_EQ(outcome.status, CashSystem::CacheFileStatus::Missing);
        EXPECT_TRUE(outcome.waited);
        EXPECT_FALSE(outcome.keptTurn) << "the next one waits until this one has compiled";
    }
}

// ---- An owner that is killed --------------------------------------------------------------------

namespace {

constexpr uint64_t kKilledOwnerKey = 0xf0ull;

std::FILE* OpenProcessOutput(const std::string& command) {
#ifdef _WIN32
    return ::_popen(('"' + command + '"').c_str(), "r");  // cmd.exe removes the outer quotes
#else
    return ::popen(command.c_str(), "r");
#endif
}
void CloseProcessOutput(std::FILE* output) {
#ifdef _WIN32
    ::_pclose(output);
#else
    ::pclose(output);
#endif
}
bool KillProcess(uint64_t id) {
#ifdef _WIN32
    const HANDLE process = ::OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(id));
    if (!process) return false;
    const bool killed = ::TerminateProcess(process, 9) != FALSE;
    ::CloseHandle(process);
    return killed;
#else
    return ::kill(static_cast<pid_t>(id), SIGKILL) == 0;
#endif
}

// The other process of the test below is this program again, with the entry's path in the environment: before its
// first test it takes the turn, says so, and keeps it until it is killed.
class OwnerProcess : public testing::Environment {
    void SetUp() override {
        const char* path = std::getenv("VIXEN_TEST_PIPELINE_OWNER_OF");
        if (!path || !*path) return;
        std::vector<uint8_t> blob;
        Vixen::FileKeyLock turn;
        CashSystem::LoadPipelineCacheEntryOrTurn(path, MakeProps(0x1002, 0x744C, 0x42), "compute", kKilledOwnerKey, blob, turn);
        std::printf("%s %llu\n", turn.Owned() ? "OWNER" : "NO-TURN", static_cast<unsigned long long>(Vixen::CurrentProcessId()));
        std::fflush(stdout);
        if (!turn.Owned()) std::_Exit(1);
        std::this_thread::sleep_for(std::chrono::minutes(10));  // decides nothing: it ends an orphan if the test itself is killed
        std::_Exit(1);
    }
};
[[maybe_unused]] const auto* const g_ownerProcess = testing::AddGlobalTestEnvironment(new OwnerProcess);

}  // namespace

TEST(SharedPipelineCacheEntry, WhenTheOwnersProcessIsKilledTheWaitingOneCompiles) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    const auto path = sandbox.root / "compute" / "00000000000000f0.bin";
    SetEnvironment("VIXEN_TEST_PIPELINE_OWNER_OF", path.string().c_str());
    std::FILE* owner = OpenProcessOutput('"' + (Vixen::ExecutableDirectory() / "test_pipeline_cache_header").string() +
        "\" --gtest_filter=PipelineCacheHeader.EmptyBlobFails");
    ASSERT_NE(owner, nullptr);
    unsigned long long ownerProcess = 0;
    std::string output;
    for (char line[512]; ownerProcess == 0 && std::fgets(line, sizeof(line), owner) != nullptr; output += line) {
        if (std::sscanf(line, "OWNER %llu", &ownerProcess) != 1) ownerProcess = 0;
    }
    SetEnvironment("VIXEN_TEST_PIPELINE_OWNER_OF", "");
    ASSERT_NE(ownerProcess, 0u) << "the other process did not get the turn:\n" << output;

    // Killed only when this process is certainly waiting. Without a wait the promise would never be set, so the
    // load itself ends the wait too.
    std::promise<void> waitsOrDone;
    std::once_flag once;
    std::atomic<bool> waited{false};
    std::vector<uint8_t> blob;
    Vixen::FileKeyLock turn;
    auto next = std::async(std::launch::async, [&] {
        const auto status = CashSystem::LoadPipelineCacheEntryOrTurn(path, props, "compute", kKilledOwnerKey, blob, turn,
            [&] { waited = true; std::call_once(once, [&] { waitsOrDone.set_value(); }); });
        std::call_once(once, [&] { waitsOrDone.set_value(); });
        return status;
    });
    waitsOrDone.get_future().wait();
    EXPECT_TRUE(KillProcess(ownerProcess));
    EXPECT_EQ(next.get(), CashSystem::CacheFileStatus::Missing);
    EXPECT_TRUE(waited.load()) << "the turn of the other process kept nobody waiting";
    EXPECT_FALSE(turn.Owned()) << "the others would wait a second time";
    CloseProcessOutput(owner);
}

TEST(SharedPipelineCacheEntry, ADamagedResultIsNotLoadedAndTheWaitingOneCompiles) {
    SharedStoreSandbox sandbox;
    const auto props = MakeProps(0x1002, 0x744C, 0x42);
    constexpr uint64_t kKey = 0xf2ull;
    const auto path = sandbox.root / "compute" / "00000000000000f2.bin";
    std::vector<uint8_t> blob;
    Vixen::FileKeyLock first;
    ASSERT_EQ(CashSystem::LoadPipelineCacheEntryOrTurn(path, props, "compute", kKey, blob, first),
              CashSystem::CacheFileStatus::Missing);
    std::promise<void> waitsOrDone;
    std::once_flag once;
    const auto signal = [&] { std::call_once(once, [&] { waitsOrDone.set_value(); }); };
    Vixen::FileKeyLock second;
    std::string reason;
    auto next = std::async(std::launch::async, [&] {
        const auto status = CashSystem::LoadPipelineCacheEntryOrTurn(path, props, "compute", kKey, blob, second, signal, &reason);
        signal();
        return status;
    });
    waitsOrDone.get_future().wait();
    ASSERT_EQ(CashSystem::StorePipelineCacheEntryBlob(path, props, "compute", EntryBlob(0x66), 0, 0),
              CashSystem::PipelineCacheEntryPersist::Stored);
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(-1, std::ios::end);
        file.put('\x7f');
    }
    first.Release();
    EXPECT_EQ(next.get(), CashSystem::CacheFileStatus::Rejected);
    EXPECT_TRUE(blob.empty());
    EXPECT_FALSE(reason.empty());
    EXPECT_FALSE(second.Owned()) << "the others would wait a second time";

    const auto fresh = EntryBlob(0x77);
    ASSERT_EQ(CashSystem::StorePipelineCacheEntryBlob(path, props, "compute", fresh, 0, 0),
              CashSystem::PipelineCacheEntryPersist::Stored);
    Vixen::FileKeyLock third;
    EXPECT_EQ(CashSystem::LoadPipelineCacheEntryOrTurn(path, props, "compute", kKey, blob, third),
              CashSystem::CacheFileStatus::Loaded);
    EXPECT_EQ(blob, fresh);
    EXPECT_FALSE(third.Owned());
}
