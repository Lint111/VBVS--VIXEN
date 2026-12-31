/**
 * @file test_gpu_query_manager.cpp
 * @brief Tests for Sprint 6.3 GPUQueryManager (Phase 0.1)
 *
 * Tests:
 * - Slot allocation and deallocation
 * - Multi-consumer coordination
 * - Per-frame query pool management
 * - Timestamp write tracking
 * - Result retrieval
 * - Edge cases and error handling
 *
 * NOTE: These tests use mock VulkanDevice with null handles.
 * Full integration tests with actual GPU queries are in integration test suite.
 */

#include <gtest/gtest.h>
#include "Core/GPUQueryManager.h"
#include "Core/GPUPerformanceLogger.h"
#include "VulkanDevice.h"
#include <memory>
#include <string>

using namespace Vixen::RenderGraph;
using namespace Vixen::Vulkan::Resources;

// ============================================================================
// TEST FIXTURE
// ============================================================================

class GPUQueryManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Create mock VulkanDevice for testing
        VkPhysicalDevice dummyGpu = VK_NULL_HANDLE;
        mockDevice = new VulkanDevice(&dummyGpu);
        mockDevice->device = VK_NULL_HANDLE;  // Null handle OK for structure tests
    }

    void TearDown() override {
        delete mockDevice;
        mockDevice = nullptr;
    }

    VulkanDevice* mockDevice = nullptr;

    static constexpr uint32_t kDefaultFramesInFlight = 3;
    static constexpr uint32_t kDefaultMaxConsumers = 8;
};

// ============================================================================
// CONSTRUCTION AND BASIC API TESTS
// ============================================================================

TEST_F(GPUQueryManagerTest, ConstructionSucceeds) {
    EXPECT_NO_THROW({
        GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    });
}

TEST_F(GPUQueryManagerTest, ConstructionWithNullDeviceThrows) {
    EXPECT_THROW({
        GPUQueryManager manager(nullptr, kDefaultFramesInFlight, kDefaultMaxConsumers);
    }, std::invalid_argument);
}

TEST_F(GPUQueryManagerTest, ConstructionWithZeroFramesThrows) {
    EXPECT_THROW({
        GPUQueryManager manager(mockDevice, 0, kDefaultMaxConsumers);
    }, std::invalid_argument);
}

TEST_F(GPUQueryManagerTest, ConstructionWithZeroMaxConsumersThrows) {
    EXPECT_THROW({
        GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, 0);
    }, std::invalid_argument);
}

TEST_F(GPUQueryManagerTest, GetFrameCountReturnsCorrectValue) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    EXPECT_EQ(manager.GetFrameCount(), kDefaultFramesInFlight);
}

TEST_F(GPUQueryManagerTest, GetMaxSlotCountReturnsCorrectValue) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    EXPECT_EQ(manager.GetMaxSlotCount(), kDefaultMaxConsumers);
}

// ============================================================================
// SLOT ALLOCATION TESTS
// ============================================================================

TEST_F(GPUQueryManagerTest, AllocateQuerySlotReturnsValidHandle) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    auto slot = manager.AllocateQuerySlot("TestConsumer");
    EXPECT_NE(slot, GPUQueryManager::INVALID_SLOT);
    EXPECT_EQ(manager.GetAllocatedSlotCount(), 1u);
}

TEST_F(GPUQueryManagerTest, AllocateMultipleSlotsSucceeds) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    auto slot1 = manager.AllocateQuerySlot("Consumer1");
    auto slot2 = manager.AllocateQuerySlot("Consumer2");
    auto slot3 = manager.AllocateQuerySlot("Consumer3");

    EXPECT_NE(slot1, GPUQueryManager::INVALID_SLOT);
    EXPECT_NE(slot2, GPUQueryManager::INVALID_SLOT);
    EXPECT_NE(slot3, GPUQueryManager::INVALID_SLOT);

    // Slots should be unique
    EXPECT_NE(slot1, slot2);
    EXPECT_NE(slot2, slot3);
    EXPECT_NE(slot1, slot3);

    EXPECT_EQ(manager.GetAllocatedSlotCount(), 3u);
}

TEST_F(GPUQueryManagerTest, AllocateAllSlotsSucceeds) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    std::vector<GPUQueryManager::QuerySlotHandle> slots;
    for (uint32_t i = 0; i < kDefaultMaxConsumers; ++i) {
        auto slot = manager.AllocateQuerySlot("Consumer" + std::to_string(i));
        EXPECT_NE(slot, GPUQueryManager::INVALID_SLOT);
        slots.push_back(slot);
    }

    EXPECT_EQ(manager.GetAllocatedSlotCount(), kDefaultMaxConsumers);
}

TEST_F(GPUQueryManagerTest, AllocateBeyondMaxReturnsInvalidSlot) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    // Allocate all slots
    for (uint32_t i = 0; i < kDefaultMaxConsumers; ++i) {
        manager.AllocateQuerySlot("Consumer" + std::to_string(i));
    }

    // Try to allocate one more - should fail
    auto slot = manager.AllocateQuerySlot("OverflowConsumer");
    EXPECT_EQ(slot, GPUQueryManager::INVALID_SLOT);
    EXPECT_EQ(manager.GetAllocatedSlotCount(), kDefaultMaxConsumers);
}

TEST_F(GPUQueryManagerTest, GetSlotConsumerNameReturnsCorrectName) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    auto slot = manager.AllocateQuerySlot("ProfilerSystem");
    EXPECT_EQ(manager.GetSlotConsumerName(slot), "ProfilerSystem");
}

TEST_F(GPUQueryManagerTest, GetSlotConsumerNameForInvalidSlotReturnsEmpty) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    EXPECT_EQ(manager.GetSlotConsumerName(GPUQueryManager::INVALID_SLOT), "");
    EXPECT_EQ(manager.GetSlotConsumerName(999), "");  // Out of range
}

// ============================================================================
// SLOT DEALLOCATION TESTS
// ============================================================================

TEST_F(GPUQueryManagerTest, FreeQuerySlotSucceeds) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    auto slot = manager.AllocateQuerySlot("TestConsumer");
    EXPECT_EQ(manager.GetAllocatedSlotCount(), 1u);

    manager.FreeQuerySlot(slot);
    EXPECT_EQ(manager.GetAllocatedSlotCount(), 0u);
}

TEST_F(GPUQueryManagerTest, FreeQuerySlotClearsConsumerName) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    auto slot = manager.AllocateQuerySlot("TestConsumer");
    EXPECT_EQ(manager.GetSlotConsumerName(slot), "TestConsumer");

    manager.FreeQuerySlot(slot);
    EXPECT_EQ(manager.GetSlotConsumerName(slot), "");
}

TEST_F(GPUQueryManagerTest, FreeQuerySlotAllowsReallocation) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    auto slot1 = manager.AllocateQuerySlot("Consumer1");
    manager.FreeQuerySlot(slot1);

    auto slot2 = manager.AllocateQuerySlot("Consumer2");
    EXPECT_NE(slot2, GPUQueryManager::INVALID_SLOT);
    EXPECT_EQ(manager.GetAllocatedSlotCount(), 1u);
}

TEST_F(GPUQueryManagerTest, FreeInvalidSlotDoesNothing) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    auto slot = manager.AllocateQuerySlot("TestConsumer");
    EXPECT_EQ(manager.GetAllocatedSlotCount(), 1u);

    manager.FreeQuerySlot(GPUQueryManager::INVALID_SLOT);  // Should not crash
    EXPECT_EQ(manager.GetAllocatedSlotCount(), 1u);  // Count unchanged

    manager.FreeQuerySlot(999);  // Out of range - should not crash
    EXPECT_EQ(manager.GetAllocatedSlotCount(), 1u);  // Count unchanged
}

// ============================================================================
// COMMAND BUFFER RECORDING TESTS (NULL DEVICE)
// ============================================================================

TEST_F(GPUQueryManagerTest, BeginFrameWithInvalidFrameIndexThrows) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    auto slot = manager.AllocateQuerySlot("TestConsumer");
    VkCommandBuffer dummyCmd = VK_NULL_HANDLE;

    EXPECT_THROW({
        manager.BeginFrame(dummyCmd, kDefaultFramesInFlight, slot);  // Index out of range
    }, std::out_of_range);
}

TEST_F(GPUQueryManagerTest, BeginFrameWithInvalidSlotThrows) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    VkCommandBuffer dummyCmd = VK_NULL_HANDLE;

    EXPECT_THROW({
        manager.BeginFrame(dummyCmd, 0, GPUQueryManager::INVALID_SLOT);
    }, std::invalid_argument);

    EXPECT_THROW({
        manager.BeginFrame(dummyCmd, 0, 5);  // Slot 5 not allocated
    }, std::invalid_argument);
}

TEST_F(GPUQueryManagerTest, WriteTimestampWithInvalidFrameIndexThrows) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    auto slot = manager.AllocateQuerySlot("TestConsumer");
    VkCommandBuffer dummyCmd = VK_NULL_HANDLE;

    EXPECT_THROW({
        manager.WriteTimestamp(dummyCmd, kDefaultFramesInFlight, slot, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    }, std::out_of_range);
}

TEST_F(GPUQueryManagerTest, WriteTimestampWithInvalidSlotThrows) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    VkCommandBuffer dummyCmd = VK_NULL_HANDLE;

    EXPECT_THROW({
        manager.WriteTimestamp(dummyCmd, 0, GPUQueryManager::INVALID_SLOT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    }, std::invalid_argument);
}

TEST_F(GPUQueryManagerTest, WriteTimestampWithUnallocatedSlotThrows) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    VkCommandBuffer dummyCmd = VK_NULL_HANDLE;

    EXPECT_THROW({
        manager.WriteTimestamp(dummyCmd, 0, 5, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);  // Slot 5 not allocated
    }, std::invalid_argument);
}

// ============================================================================
// RESULT RETRIEVAL TESTS (NULL DEVICE)
// ============================================================================

TEST_F(GPUQueryManagerTest, ReadAllResultsWithInvalidFrameIndexThrows) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    EXPECT_THROW({
        manager.ReadAllResults(kDefaultFramesInFlight);
    }, std::out_of_range);
}

TEST_F(GPUQueryManagerTest, TryReadTimestampsWithInvalidFrameIndexReturnsFalse) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    auto slot = manager.AllocateQuerySlot("TestConsumer");

    EXPECT_FALSE(manager.TryReadTimestamps(kDefaultFramesInFlight, slot));
}

TEST_F(GPUQueryManagerTest, TryReadTimestampsWithInvalidSlotReturnsFalse) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    EXPECT_FALSE(manager.TryReadTimestamps(0, GPUQueryManager::INVALID_SLOT));
    EXPECT_FALSE(manager.TryReadTimestamps(0, 999));  // Out of range
}

TEST_F(GPUQueryManagerTest, TryReadTimestampsWithUnallocatedSlotReturnsFalse) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    EXPECT_FALSE(manager.TryReadTimestamps(0, 5));  // Slot 5 not allocated
}

TEST_F(GPUQueryManagerTest, GetElapsedNsWithInvalidFrameIndexReturnsZero) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    auto slot = manager.AllocateQuerySlot("TestConsumer");

    EXPECT_EQ(manager.GetElapsedNs(kDefaultFramesInFlight, slot), 0u);
}

TEST_F(GPUQueryManagerTest, GetElapsedNsWithInvalidSlotReturnsZero) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    EXPECT_EQ(manager.GetElapsedNs(0, GPUQueryManager::INVALID_SLOT), 0u);
    EXPECT_EQ(manager.GetElapsedNs(0, 999), 0u);  // Out of range
}

TEST_F(GPUQueryManagerTest, GetElapsedMsWithInvalidFrameIndexReturnsZero) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    auto slot = manager.AllocateQuerySlot("TestConsumer");

    EXPECT_EQ(manager.GetElapsedMs(kDefaultFramesInFlight, slot), 0.0f);
}

TEST_F(GPUQueryManagerTest, GetElapsedMsWithInvalidSlotReturnsZero) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    EXPECT_EQ(manager.GetElapsedMs(0, GPUQueryManager::INVALID_SLOT), 0.0f);
    EXPECT_EQ(manager.GetElapsedMs(0, 999), 0.0f);  // Out of range
}

// ============================================================================
// RESOURCE RELEASE TESTS
// ============================================================================

TEST_F(GPUQueryManagerTest, ReleaseGPUResourcesSucceeds) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    EXPECT_NO_THROW({
        manager.ReleaseGPUResources();
    });
}

TEST_F(GPUQueryManagerTest, ReleaseGPUResourcesCanBeCalledMultipleTimes) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    manager.ReleaseGPUResources();
    EXPECT_NO_THROW({
        manager.ReleaseGPUResources();  // Second call should not crash
    });
}

TEST_F(GPUQueryManagerTest, IsTimestampSupportedReturnsFalseAfterRelease) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    manager.ReleaseGPUResources();
    EXPECT_FALSE(manager.IsTimestampSupported());
}

// ============================================================================
// MOVE SEMANTICS TESTS
// ============================================================================

TEST_F(GPUQueryManagerTest, MoveConstructionSucceeds) {
    GPUQueryManager manager1(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    auto slot = manager1.AllocateQuerySlot("TestConsumer");
    EXPECT_EQ(manager1.GetAllocatedSlotCount(), 1u);

    GPUQueryManager manager2(std::move(manager1));
    EXPECT_EQ(manager2.GetAllocatedSlotCount(), 1u);
    EXPECT_EQ(manager2.GetSlotConsumerName(slot), "TestConsumer");
}

TEST_F(GPUQueryManagerTest, MoveAssignmentSucceeds) {
    GPUQueryManager manager1(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    auto slot = manager1.AllocateQuerySlot("TestConsumer");
    EXPECT_EQ(manager1.GetAllocatedSlotCount(), 1u);

    GPUQueryManager manager2(mockDevice, 2, 4);  // Different config
    manager2 = std::move(manager1);

    EXPECT_EQ(manager2.GetAllocatedSlotCount(), 1u);
    EXPECT_EQ(manager2.GetSlotConsumerName(slot), "TestConsumer");
    EXPECT_EQ(manager2.GetFrameCount(), kDefaultFramesInFlight);  // Moved config
}

// ============================================================================
// MULTI-CONSUMER COORDINATION TESTS
// ============================================================================

TEST_F(GPUQueryManagerTest, MultipleConsumersCanAllocateSeparateSlots) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    auto profilerSlot = manager.AllocateQuerySlot("ProfilerSystem");
    auto trackerSlot = manager.AllocateQuerySlot("CapacityTracker");
    auto loggerSlot = manager.AllocateQuerySlot("PerformanceLogger");

    EXPECT_NE(profilerSlot, GPUQueryManager::INVALID_SLOT);
    EXPECT_NE(trackerSlot, GPUQueryManager::INVALID_SLOT);
    EXPECT_NE(loggerSlot, GPUQueryManager::INVALID_SLOT);

    // All slots should be unique
    EXPECT_NE(profilerSlot, trackerSlot);
    EXPECT_NE(trackerSlot, loggerSlot);
    EXPECT_NE(profilerSlot, loggerSlot);

    EXPECT_EQ(manager.GetAllocatedSlotCount(), 3u);
}

TEST_F(GPUQueryManagerTest, BeginFrameOnOneSlotDoesNotDisturbAnotherSlotsWrittenFlags) {
    // Regression test for the M5 shared-pool bug: a per-frame whole-pool reset in
    // BeginFrame let a second consumer (e.g. UIRenderNode) wipe a first consumer's
    // (e.g. ComputeDispatchNode) already-recorded timestamps in the same frame's
    // command buffer, since both called BeginFrame() on the one shared GPUQueryManager.
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    auto slotA = manager.AllocateQuerySlot("ConsumerA");
    auto slotB = manager.AllocateQuerySlot("ConsumerB");
    VkCommandBuffer dummyCmd = VK_NULL_HANDLE;
    constexpr uint32_t frameIndex = 0;

    // Consumer A begins its frame and writes both of its timestamps.
    manager.BeginFrame(dummyCmd, frameIndex, slotA);
    manager.WriteTimestamp(dummyCmd, frameIndex, slotA, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    manager.WriteTimestamp(dummyCmd, frameIndex, slotA, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

    // Consumer B begins its own frame later in the same command buffer/frame.
    manager.BeginFrame(dummyCmd, frameIndex, slotB);

    // Consumer A's written-flags must survive Consumer B's BeginFrame. WriteTimestamp()
    // throws once both start+end are already written for a slot, so a 3rd call on slot A
    // throwing proves its flags are still {true, true} — with the old whole-pool-reset bug,
    // Consumer B's BeginFrame would have cleared slot A back to {false, false} and this call
    // would silently succeed (re-arming as a fresh "start" write) instead of throwing.
    EXPECT_THROW({
        manager.WriteTimestamp(dummyCmd, frameIndex, slotA, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    }, std::logic_error);

    // Consumer B has not written anything yet, so its first write must succeed (not throw).
    EXPECT_NO_THROW({
        manager.WriteTimestamp(dummyCmd, frameIndex, slotB, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    });
}

TEST_F(GPUQueryManagerTest, ConsumerNamesAreMaintainedIndependently) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);

    auto slot1 = manager.AllocateQuerySlot("Consumer1");
    auto slot2 = manager.AllocateQuerySlot("Consumer2");
    auto slot3 = manager.AllocateQuerySlot("Consumer3");

    EXPECT_EQ(manager.GetSlotConsumerName(slot1), "Consumer1");
    EXPECT_EQ(manager.GetSlotConsumerName(slot2), "Consumer2");
    EXPECT_EQ(manager.GetSlotConsumerName(slot3), "Consumer3");

    // Free middle slot
    manager.FreeQuerySlot(slot2);

    // Other slots should remain unchanged
    EXPECT_EQ(manager.GetSlotConsumerName(slot1), "Consumer1");
    EXPECT_EQ(manager.GetSlotConsumerName(slot2), "");  // Freed
    EXPECT_EQ(manager.GetSlotConsumerName(slot3), "Consumer3");
}

// ============================================================================
// SLOT RELEASE ON RECOMPILE (sn-gpuquery1)
// ============================================================================

TEST_F(GPUQueryManagerTest, PerfLoggerDestructionFreesItsSlot) {
    auto manager = std::make_shared<GPUQueryManager>(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    {
        GPUPerformanceLogger logger("Pass", manager);
        EXPECT_EQ(manager->GetAllocatedSlotCount(), 1u);
    }
    EXPECT_EQ(manager->GetAllocatedSlotCount(), 0u);
}

TEST_F(GPUQueryManagerTest, RepeatedRecompilesKeepPerPassTimingAlive) {
    // Every recompile re-creates each pass's logger, attached to a parent logger that holds
    // it as a child. More recompiles than the slot cap must never exhaust the manager.
    auto manager = std::make_shared<GPUQueryManager>(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    Logger parent("NodeParent", false);
    constexpr uint32_t kPasses = 4;
    std::shared_ptr<GPUPerformanceLogger> loggers[kPasses];

    for (uint32_t recompile = 0; recompile < 10 * kDefaultMaxConsumers; ++recompile) {
        for (uint32_t p = 0; p < kPasses; ++p) {
            ReleaseGPUPerfLogger(&parent, loggers[p]);
            loggers[p] = std::make_shared<GPUPerformanceLogger>("Pass" + std::to_string(p), manager);
            parent.AddChild(loggers[p]);
            ASSERT_NE(loggers[p]->GetQuerySlot(), GPUQueryManager::INVALID_SLOT)
                << "pass " << p << " lost its query slot on recompile " << recompile;
        }
        EXPECT_EQ(manager->GetAllocatedSlotCount(), kPasses);
    }
}

// ============================================================================
// READ CADENCE (framepipe-readback): one batched pool read per frame
// ============================================================================

namespace {

// Simulates one graph frame the way the nodes drive the manager today: every timed node, inside its
// own Execute, reads the previous results for its slot and then records its own BeginFrame +
// start/end timestamps.
void RunTimedNodeFrame(GPUQueryManager& manager, uint32_t frameIndex,
                       const std::vector<GPUQueryManager::QuerySlotHandle>& slots) {
    for (auto slot : slots) {
        (void)manager.TryReadTimestamps(frameIndex, slot);
        manager.BeginFrame(VK_NULL_HANDLE, frameIndex, slot);
        manager.WriteTimestamp(VK_NULL_HANDLE, frameIndex, slot, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
        manager.WriteTimestamp(VK_NULL_HANDLE, frameIndex, slot, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
}

} // namespace

TEST_F(GPUQueryManagerTest, SteadyFrameIssuesExactlyOnePoolRead) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    manager.SetPoolReaderForTesting([](uint32_t) { return true; });

    constexpr uint32_t kNodes = 4;
    std::vector<GPUQueryManager::QuerySlotHandle> slots;
    for (uint32_t i = 0; i < kNodes; ++i) {
        slots.push_back(manager.AllocateQuerySlot("Node" + std::to_string(i)));
    }

    const uint32_t frameIndex = 1;
    // Warm-up cycle: every slot is reset once, so the whole-pool read is legal afterwards.
    RunTimedNodeFrame(manager, frameIndex, slots);

    // Steady cycle for the same frame-in-flight.
    const uint64_t before = manager.GetPoolReadCount();
    manager.CollectFrameResults(frameIndex);  // the one batched read, at the retire point
    RunTimedNodeFrame(manager, frameIndex, slots);
    EXPECT_EQ(manager.GetPoolReadCount() - before, 1u)
        << "a frame must issue one batched timestamp pool read, not one per timed node";
}

TEST_F(GPUQueryManagerTest, NodeReadsAreServedFromTheFrameCollect) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    manager.SetPoolReaderForTesting([](uint32_t) { return true; });
    manager.SetSlotReaderForTesting([](auto, auto, auto& start, auto& end, auto& ns) {
        start = 10;
        end = 20;
        ns = 10;
    });
    const auto slot = manager.AllocateQuerySlot("Node");
    const uint32_t frameIndex = 0;
    RunTimedNodeFrame(manager, frameIndex, {slot});  // warm-up: reset + both timestamps written

    // Without a collect, a node's read must not touch the pool and reports nothing.
    EXPECT_FALSE(manager.TryReadTimestamps(frameIndex, slot));
    EXPECT_EQ(manager.GetPoolReadCount(), 0u);

    // After the one collect the slot's flags (written last cycle) are served with no further read.
    ASSERT_TRUE(manager.CollectFrameResults(frameIndex));
    EXPECT_TRUE(manager.TryReadTimestamps(frameIndex, slot));
    EXPECT_TRUE(manager.TryReadTimestamps(frameIndex, slot));
    EXPECT_EQ(manager.GetPoolReadCount(), 1u);
}

TEST_F(GPUQueryManagerTest, SkippedCollectDoesNotServePreviousCycleData) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    manager.SetPoolReaderForTesting([](uint32_t) { return true; });
    manager.SetSlotReaderForTesting([](auto, auto, auto& start, auto& end, auto& ns) {
        start = 10;
        end = 20;
        ns = 10;
    });
    const auto slot = manager.AllocateQuerySlot("Node");
    const uint32_t frameIndex = 0;
    RunTimedNodeFrame(manager, frameIndex, {slot});  // warm-up

    // Cycle 1: the retire point collects, the node is served.
    manager.InvalidateFrameResults(frameIndex);
    ASSERT_TRUE(manager.CollectFrameResults(frameIndex));
    EXPECT_TRUE(manager.TryReadTimestamps(frameIndex, slot));
    RunTimedNodeFrame(manager, frameIndex, {slot});

    // Cycle 2: FrameSyncNode faults after the retire point starts but before it collects. The
    // previous cycle's collect must not be served as this frame's data.
    manager.InvalidateFrameResults(frameIndex);
    const uint64_t readsBefore = manager.GetPoolReadCount();
    EXPECT_FALSE(manager.TryReadTimestamps(frameIndex, slot))
        << "a skipped collect must not serve the previous cycle's results";
    EXPECT_EQ(manager.GetPoolReadCount(), readsBefore);

    // Cycle 3: collect resumes and serving resumes.
    manager.InvalidateFrameResults(frameIndex);
    ASSERT_TRUE(manager.CollectFrameResults(frameIndex));
    EXPECT_TRUE(manager.TryReadTimestamps(frameIndex, slot));
}

TEST_F(GPUQueryManagerTest, InvalidateFrameResultsToleratesBadIndex) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    EXPECT_NO_THROW(manager.InvalidateFrameResults(kDefaultFramesInFlight));
}

TEST_F(GPUQueryManagerTest, CollectFrameResultsNeverThrowsOnBadIndex) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    EXPECT_NO_THROW({ EXPECT_FALSE(manager.CollectFrameResults(kDefaultFramesInFlight)); });
}

// ============================================================================
// COLLECTED RESULTS SURVIVE THE FRAME (sn-framets1c)
// ============================================================================

// Real per-frame order for one flight: retire (invalidate, collect), then each timed node in turn
// reads its previous-cycle elapsed time, BeginFrame, and records its timestamps. A node that runs
// after another nodes BeginFrame must still read the collected data.

// ============================================================================
// COLLECTED RESULTS SURVIVE THE FRAME (sn-framets1c)
// ============================================================================

// Real per-frame order for one flight: retire (invalidate, collect), then each timed node in turn
// reads its previous-cycle elapsed time, BeginFrame, and records its timestamps. A node that runs
// after another node's BeginFrame must still read the collected data.
TEST_F(GPUQueryManagerTest, CollectedElapsedTimesSurviveEarlierNodesBeginFrame) {
    GPUQueryManager manager(mockDevice, kDefaultFramesInFlight, kDefaultMaxConsumers);
    manager.SetPoolReaderForTesting([](uint32_t) { return true; });
    manager.SetSlotReaderForTesting([](uint32_t, GPUQueryManager::QuerySlotHandle slot,
                                       uint64_t& start, uint64_t& end, uint64_t& elapsed) {
        start = 1000 + slot * 100;
        elapsed = 5000 + slot;
        end = start + elapsed;
    });

    constexpr uint32_t kNodes = 4;
    std::vector<GPUQueryManager::QuerySlotHandle> slots;
    for (uint32_t i = 0; i < kNodes; ++i) {
        slots.push_back(manager.AllocateQuerySlot("Node" + std::to_string(i)));
    }

    const uint32_t frameIndex = 1;
    RunTimedNodeFrame(manager, frameIndex, slots);  // cycle 0: write every slot

    // Cycle 1: retire point, then the nodes in graph order.
    manager.InvalidateFrameResults(frameIndex);
    ASSERT_TRUE(manager.CollectFrameResults(frameIndex));
    for (auto slot : slots) {
        EXPECT_TRUE(manager.TryReadTimestamps(frameIndex, slot)) << "slot " << slot;
        EXPECT_EQ(manager.GetElapsedNs(frameIndex, slot), 5000u + slot)
            << "slot " << slot << " lost its collected elapsed time after an earlier node's BeginFrame";
        EXPECT_EQ(manager.GetRawStartTicks(frameIndex, slot), 1000u + slot * 100u) << "slot " << slot;
        manager.BeginFrame(VK_NULL_HANDLE, frameIndex, slot);
        manager.WriteTimestamp(VK_NULL_HANDLE, frameIndex, slot, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
        manager.WriteTimestamp(VK_NULL_HANDLE, frameIndex, slot, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
    EXPECT_EQ(manager.GetPoolReadCount(), 1u);
}

TEST_F(GPUQueryManagerTest, AReusedSlotCannotResurrectThePreviousPass) {
    GPUQueryManager manager(mockDevice, 2, 1);
    manager.SetPoolReaderForTesting([](uint32_t) { return true; });
    manager.SetSlotReaderForTesting([](auto, auto, auto& start, auto& end, auto& ns) {
        start = 10;
        end = 30;
        ns = 20;
    });
    const auto old = manager.AllocateQuerySlot("march");
    for (uint32_t flight : {0u, 1u}) {
        RunTimedNodeFrame(manager, flight, {old});
        ASSERT_TRUE(manager.CollectFrameResults(flight));
        ASSERT_EQ(manager.GetRawEndTicks(flight, old), 30u);
    }
    manager.FreeQuerySlot(old);
    const auto replacement = manager.AllocateQuerySlot("shadow");
    ASSERT_EQ(replacement, old);
    for (uint32_t flight : {0u, 1u}) {
        EXPECT_EQ(manager.GetRawEndTicks(flight, replacement), 0u);
        RunTimedNodeFrame(manager, flight, {replacement});
        EXPECT_FALSE(manager.TryReadTimestamps(flight, replacement));
        EXPECT_EQ(manager.GetElapsedNs(flight, replacement), 0u);
    }
}

TEST_F(GPUQueryManagerTest, MissingOrSkippedPairsDoNotRepeat) {
    GPUQueryManager manager(mockDevice, 1, 2);
    manager.SetPoolReaderForTesting([](uint32_t) { return true; });
    const auto march = manager.AllocateQuerySlot("march");
    const auto shadow = manager.AllocateQuerySlot("shadow");
    manager.SetSlotReaderForTesting([=](auto, auto slot, auto& start, auto& end, auto& ns) {
        start = 100;
        if (slot == shadow) return;
        end = 125;
        ns = 25;
    });
    RunTimedNodeFrame(manager, 0, {march, shadow});
    ASSERT_TRUE(manager.CollectFrameResults(0));
    EXPECT_TRUE(manager.TryReadTimestamps(0, march));
    EXPECT_FALSE(manager.TryReadTimestamps(0, shadow));
    EXPECT_EQ(manager.GetRawStartTicks(0, shadow), 0u);
    RunTimedNodeFrame(manager, 0, {march});
    EXPECT_FALSE(manager.TryReadTimestamps(0, march));
    ASSERT_TRUE(manager.CollectFrameResults(0));
    RunTimedNodeFrame(manager, 0, {shadow});
    ASSERT_TRUE(manager.CollectFrameResults(0));
    EXPECT_FALSE(manager.TryReadTimestamps(0, march));
    EXPECT_EQ(manager.GetRawEndTicks(0, march), 0u);
}

TEST_F(GPUQueryManagerTest, TraceRequiresTheProducingFrameGenerationPassAndSlot) {
    GPUQueryManager manager(mockDevice, 2, 2);
    manager.SetPoolReaderForTesting([](uint32_t) { return true; });
    manager.SetSlotReaderForTesting([](auto, auto, auto& start, auto& end, auto& ns) {
        start = 30;
        end = 50;
        ns = 20;
    });
    const auto march = manager.AllocateQuerySlot("march");
    const auto shadow = manager.AllocateQuerySlot("shadow");
    manager.SetTraceFrame(42, 7);
    RunTimedNodeFrame(manager, 1, {march, shadow});
    ASSERT_TRUE(manager.CollectFrameResults(1));
    const auto sample = manager.ReadTrace(42, 7, "shadow", shadow);
    ASSERT_TRUE(sample);
    EXPECT_EQ(sample->startTicks, 30u);
    EXPECT_EQ(sample->endTicks, 50u);
    EXPECT_EQ(sample->flight, 1u);
    EXPECT_FALSE(manager.ReadTrace(41, 7, "shadow", shadow));
    EXPECT_FALSE(manager.ReadTrace(42, 6, "shadow", shadow));
    EXPECT_FALSE(manager.ReadTrace(42, 7, "march", shadow));
    EXPECT_FALSE(manager.ReadTrace(42, 7, "shadow", march));
    manager.SetTraceFrame(43, 8);
    EXPECT_FALSE(manager.ReadTrace(42, 7, "shadow", shadow));
    EXPECT_FALSE(manager.ReadTrace(43, 8, "shadow", shadow));
    RunTimedNodeFrame(manager, 1, {shadow});
    // Simulate a lost submit and a generation switch before the read.
    manager.SetTraceFrame(44, 9);
    manager.CollectFrameResults(1);
    EXPECT_FALSE(manager.ReadTrace(44, 9, "shadow", shadow));
    RunTimedNodeFrame(manager, 0, {march, shadow});
    ASSERT_TRUE(manager.CollectFrameResults(0));
    ASSERT_TRUE(manager.ReadTrace(44, 9, "shadow", shadow));
    manager.InvalidateFrameResults(0);
    EXPECT_FALSE(manager.ReadTrace(44, 9, "shadow", shadow));
}

TEST_F(GPUQueryManagerTest, DeferredCollectionPreservesBothEpochs) {
    GPUQueryManager manager(mockDevice, 2, 1);
    manager.SetPoolReaderForTesting([](uint32_t) { return true; });
    manager.SetSlotReaderForTesting([](auto flight, auto, auto& start, auto& end, auto& ns) {
        start = 10 + flight;
        end = start + 20;
        ns = 20;
    });
    const auto slot = manager.AllocateQuerySlot("camera");
    manager.SetTraceFrame(31, 6);
    const auto previous = manager.Recording();
    RunTimedNodeFrame(manager, 0, {slot});
    manager.SetTraceFrame(32, 7);
    RunTimedNodeFrame(manager, 1, {slot});
    int callbacks = 0;
    manager.Retire(0, previous, [&] {
        ++callbacks;
        EXPECT_TRUE(manager.ReadTrace(31, 6, "camera", slot));
        EXPECT_FALSE(manager.ReadTrace(32, 7, "camera", slot));
    });
    EXPECT_EQ(callbacks, 1);
    EXPECT_EQ(manager.Recording().frame, 32u);
    EXPECT_EQ(manager.Recording().generation, 7u);
    EXPECT_FALSE(manager.ReadTrace(31, 6, "camera", slot));
    ASSERT_TRUE(manager.CollectFrameResults(1));
    const auto next = manager.ReadTrace(32, 7, "camera", slot);
    ASSERT_TRUE(next);
    EXPECT_EQ(next->startTicks, 11u);
    EXPECT_EQ(manager.GetPoolReadCount(), 2u);
}
