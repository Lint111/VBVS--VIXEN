#include "ScopedEnvironment.h"
#include "Nodes/Common/GpuChunkCost.h"
#include "Core/TiledDispatch.h"
#include "Nodes/Common/GpuDeviceClass.h"
#include <gtest/gtest.h>

#include "Core/GraphTaskLowering.h"
#include "Core/NodeType.h"
#include "Core/RenderGraph.h"
#include "KernelDispatch/TaskExecutor.h"
#include "Core/QueueOwnerTestFixture.h"
#include "QueueSubmitRequest.h"
#include "VulkanDevice.h"

#include <array>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace Vixen::RenderGraph;

namespace {

class LoweringNode final : public NodeInstance {
public:
    LoweringNode(const std::string& name, NodeType* type)
        : NodeInstance(name, type) {}

    void SetWork(std::function<void()> work) { work_ = std::move(work); }

protected:
    void ExecuteImpl() override {
        if (work_) work_();
    }

private:
    std::function<void()> work_;
};

class LoweringNodeType final : public NodeType {
public:
    LoweringNodeType(const std::string& name, GraphExecutionKind executionKind)
        : NodeType(name) {
        graphExecutionKind = executionKind;
        inputSchema.resize(1);
        inputSchema[0].nullable = true;
        outputSchema.resize(1);
    }

    std::unique_ptr<NodeInstance> CreateInstance(
        const std::string& instanceName) const override {
        return std::make_unique<LoweringNode>(
            instanceName, const_cast<LoweringNodeType*>(this));
    }
};

using Vixen::Core::Env::ScopedEnvironment;

class GraphTaskLoweringTest : public ::testing::Test {
protected:
    LoweringNode* AddNode(LoweringNodeType& type, const char* name) {
        auto node = type.CreateInstance(name);
        auto* result = static_cast<LoweringNode*>(node.get());
        nodes_.push_back(std::move(node));
        return result;
    }

    Resource* AddResource() {
        resources_.push_back(std::make_unique<Resource>());
        return resources_.back().get();
    }

    static void AddOutput(NodeInstance* node, Resource* resource) {
        auto& bundles = const_cast<std::vector<NodeInstance::Bundle>&>(node->GetBundles());
        if (bundles.empty()) bundles.emplace_back();
        if (bundles[0].outputs.empty()) bundles[0].outputs.resize(1, nullptr);
        bundles[0].outputs[0] = resource;
    }

    static void AddInput(NodeInstance* node, Resource* resource) {
        auto& bundles = const_cast<std::vector<NodeInstance::Bundle>&>(node->GetBundles());
        if (bundles.empty()) bundles.emplace_back();
        if (bundles[0].inputs.empty()) bundles[0].inputs.resize(1, nullptr);
        bundles[0].inputs[0] = resource;
    }

    static void ResetTasks(GraphTaskPlan& plan) {
        for (auto& task : plan.tasks) {
            task.state = Vixen::KernelDispatch::VirtualTaskState::Pending;
            task.errorMessage.clear();
        }
    }

    std::vector<std::unique_ptr<NodeInstance>> nodes_;
    std::vector<std::unique_ptr<Resource>> resources_;
};

TEST_F(GraphTaskLoweringTest, TopologyEdgesBecomeSharedDagEdgesAndWaves) {
    LoweringNodeType cpuType("Cpu", GraphExecutionKind::Cpu);
    auto* a = AddNode(cpuType, "A");
    auto* b = AddNode(cpuType, "B");
    auto* c = AddNode(cpuType, "C");

    GraphTopology topology;
    topology.AddNode(a);
    topology.AddNode(b);
    topology.AddNode(c);
    topology.AddEdge({a, 0, b, 0});
    topology.AddEdge({a, 0, c, 0});

    ResourceAccessTracker tracker;
    tracker.BuildFromTopology(topology);
    const std::vector<NodeInstance*> order{a, b, c};
    auto plan = GraphTaskLowering::Build(topology, order, tracker);

    ASSERT_EQ(plan.tasks.size(), 3u);
    EXPECT_EQ(plan.dependencyGraph.GetEdgeCount(), topology.GetEdgeCount());
    EXPECT_TRUE(plan.dependencyGraph.HasDependency(plan.FindTaskId(a), plan.FindTaskId(b)));
    EXPECT_TRUE(plan.dependencyGraph.HasDependency(plan.FindTaskId(a), plan.FindTaskId(c)));
    ASSERT_EQ(plan.waves.size(), 2u);
    EXPECT_EQ(plan.waves[0].size(), 1u);
    EXPECT_EQ(plan.waves[1].size(), 2u);
}

TEST_F(GraphTaskLoweringTest, AccessHazardAddsConservativeOrderWhenConnectionIsAbsent) {
    LoweringNodeType cpuType("Cpu", GraphExecutionKind::Cpu);
    auto* writer = AddNode(cpuType, "Writer");
    auto* reader = AddNode(cpuType, "Reader");
    Resource* resource = AddResource();
    AddOutput(writer, resource);
    AddInput(reader, resource);

    GraphTopology topology;
    topology.AddNode(writer);
    topology.AddNode(reader);
    ResourceAccessTracker tracker;
    tracker.BuildFromTopology(topology);

    auto plan = GraphTaskLowering::Build(
        topology, std::vector<NodeInstance*>{writer, reader}, tracker);

    EXPECT_EQ(plan.dependencyGraph.GetEdgeCount(), 1u);
    EXPECT_TRUE(plan.dependencyGraph.HasDependency(
        plan.FindTaskId(writer), plan.FindTaskId(reader)));
    ASSERT_EQ(plan.waves.size(), 2u);
}

TEST_F(GraphTaskLoweringTest, ProjectsGpuEdgesIntoTheSameTaskPlanAndRejectsStaleOrder) {
    LoweringNodeType type("Cpu", GraphExecutionKind::Cpu);
    const std::vector<NodeInstance*> nodes{AddNode(type, "A"), AddNode(type, "B"), AddNode(type, "C")};
    GraphTopology topology;
    for (auto* node : nodes) topology.AddNode(node);
    ResourceAccessTracker tracker;
    tracker.BuildFromTopology(topology);
    using enum AccessKind;
    auto sync = BuildScheduleFromTimelines({{AddResource(), false,
        {{0, ComputeStorageWrite}, {2, ComputeStorageRead}}}}, 3);
    for (size_t i = 0; i < nodes.size(); ++i) sync.groups[i].node = nodes[i];
    const auto plan = GraphTaskLowering::Build(topology, nodes, tracker, &sync);
    ASSERT_EQ(plan.waves.size(), 2u);
    EXPECT_EQ(plan.waves[0].size(), 2u);
    EXPECT_EQ(plan.waves[1].front(), plan.FindTaskId(nodes[2]));
    std::swap(sync.groups[0].node, sync.groups[1].node);
    EXPECT_THROW((void)GraphTaskLowering::Build(topology, nodes, tracker, &sync), std::invalid_argument);
}

TEST_F(GraphTaskLoweringTest, NonCpuNodesRemainOnOneOrderedLane) {
    LoweringNodeType cpuType("Cpu", GraphExecutionKind::Cpu);
    LoweringNodeType serialType("Serial", GraphExecutionKind::Serial);
    auto* firstCpu = AddNode(cpuType, "FirstCpu");
    auto* firstSerial = AddNode(serialType, "FirstSerial");
    auto* secondCpu = AddNode(cpuType, "SecondCpu");
    auto* secondSerial = AddNode(serialType, "SecondSerial");

    GraphTopology topology;
    topology.AddNode(firstCpu);
    topology.AddNode(firstSerial);
    topology.AddNode(secondCpu);
    topology.AddNode(secondSerial);
    ResourceAccessTracker tracker;
    tracker.BuildFromTopology(topology);
    const std::vector<NodeInstance*> order{
        firstCpu, firstSerial, secondCpu, secondSerial};
    auto plan = GraphTaskLowering::Build(topology, order, tracker);

    EXPECT_TRUE(plan.dependencyGraph.HasDependency(
        plan.FindTaskId(firstSerial), plan.FindTaskId(secondSerial)));
    ASSERT_EQ(plan.waves.size(), 2u);
    EXPECT_EQ(plan.waves[0].size(), 3u);
    EXPECT_EQ(plan.waves[1].size(), 1u);
}

TEST_F(GraphTaskLoweringTest, OutputIsInvariantAcrossWorkerCountsAndQueuedRuns) {
    LoweringNodeType cpuType("Cpu", GraphExecutionKind::Cpu);
    std::array<uint32_t, 3> output{};
    std::array<LoweringNode*, 3> nodePtrs{
        AddNode(cpuType, "A"), AddNode(cpuType, "B"), AddNode(cpuType, "C")};
    for (size_t index = 0; index < nodePtrs.size(); ++index) {
        nodePtrs[index]->SetWork([&output, index] {
            output[index] = static_cast<uint32_t>((index + 1) * 17);
        });
    }

    GraphTopology topology;
    for (LoweringNode* node : nodePtrs) topology.AddNode(node);
    ResourceAccessTracker tracker;
    tracker.BuildFromTopology(topology);
    auto plan = GraphTaskLowering::Build(
        topology,
        std::vector<NodeInstance*>{nodePtrs[0], nodePtrs[1], nodePtrs[2]},
        tracker);
    ASSERT_EQ(plan.waves.size(), 1u);

    const int nativeWorkerCount = static_cast<int>(
        std::max(3u, std::thread::hardware_concurrency()));
    std::array<uint32_t, 3> expected{};
    for (const int workerCount : {1, 2, nativeWorkerCount}) {
        for (int run = 0; run < 3; ++run) {
            output.fill(0);
            ResetTasks(plan);
            Vixen::KernelDispatch::TaskExecutor executor;
            ASSERT_TRUE(executor.Run(plan.tasks, plan.waves, workerCount));
            if (workerCount == 1 && run == 0) expected = output;
            EXPECT_EQ(output, expected);
        }
    }
}

TEST_F(GraphTaskLoweringTest, ErrorSelectionIsStableAcrossWorkerCounts) {
    LoweringNodeType cpuType("Cpu", GraphExecutionKind::Cpu);
    auto* first = AddNode(cpuType, "FirstFailure");
    auto* second = AddNode(cpuType, "SecondFailure");
    first->SetWork([] { throw std::runtime_error("first failure"); });
    second->SetWork([] { throw std::runtime_error("second failure"); });

    GraphTopology topology;
    topology.AddNode(first);
    topology.AddNode(second);
    ResourceAccessTracker tracker;
    tracker.BuildFromTopology(topology);
    auto plan = GraphTaskLowering::Build(
        topology, std::vector<NodeInstance*>{first, second}, tracker);
    ASSERT_EQ(plan.waves.size(), 1u);

    const int nativeWorkerCount = static_cast<int>(
        std::max(3u, std::thread::hardware_concurrency()));
    for (const int workerCount : {1, 2, nativeWorkerCount}) {
        ResetTasks(plan);
        Vixen::KernelDispatch::TaskExecutor executor;
        EXPECT_FALSE(executor.Run(plan.tasks, plan.waves, workerCount));
        ASSERT_FALSE(executor.GetErrors().empty());
        EXPECT_EQ(executor.GetErrors().front().task, plan.FindTaskId(first));
        EXPECT_EQ(executor.GetErrors().front().message, "first failure");
    }
}

TEST_F(GraphTaskLoweringTest, WaveCompletionRunsBetweenDependentWaves) {
    LoweringNodeType cpuType("Cpu", GraphExecutionKind::Cpu);
    auto* first = AddNode(cpuType, "First");
    auto* second = AddNode(cpuType, "Second");

    GraphTopology topology;
    topology.AddNode(first);
    topology.AddNode(second);
    topology.AddEdge({first, 0, second, 0});
    ResourceAccessTracker tracker;
    tracker.BuildFromTopology(topology);
    auto plan = GraphTaskLowering::Build(
        topology, std::vector<NodeInstance*>{first, second}, tracker);

    std::vector<Vixen::KernelDispatch::TaskId> committed;
    Vixen::KernelDispatch::TaskExecutor executor;
    ASSERT_TRUE(executor.Run(
        plan.tasks,
        plan.waves,
        2,
        {},
        [&committed](const std::vector<Vixen::KernelDispatch::TaskId>& wave) {
            committed.insert(committed.end(), wave.begin(), wave.end());
        }));

    ASSERT_EQ(committed.size(), 2u);
    EXPECT_EQ(committed[0], plan.FindTaskId(first));
    EXPECT_EQ(committed[1], plan.FindTaskId(second));
}

TEST_F(GraphTaskLoweringTest, EpochStopPreventsTheNextGraphWave) {
    LoweringNodeType cpuType("Cpu", GraphExecutionKind::Cpu);
    auto* first = AddNode(cpuType, "First");
    auto* second = AddNode(cpuType, "Second");
    NodeTypeRegistry registry;
    RenderGraph graph(&registry, nullptr, nullptr, nullptr);
    const uint64_t epoch = graph.GetExecutionEpoch();
    std::atomic<int> secondCalls{0};
    first->SetWork([&graph] { graph.AbortCurrentFrame(); });
    second->SetWork([&secondCalls] { ++secondCalls; });

    GraphTopology topology;
    topology.AddNode(first);
    topology.AddNode(second);
    topology.AddEdge({first, 0, second, 0});
    ResourceAccessTracker tracker;
    tracker.BuildFromTopology(topology);
    auto plan = GraphTaskLowering::Build(
        topology, std::vector<NodeInstance*>{first, second}, tracker);

    Vixen::KernelDispatch::TaskExecutor executor;
    EXPECT_FALSE(executor.Run(plan.tasks, plan.waves, 2, graph.GetExecutionStopToken()));
    EXPECT_GT(graph.GetExecutionEpoch(), epoch);
    EXPECT_EQ(secondCalls.load(), 0);
    EXPECT_EQ(plan.FindTask(plan.FindTaskId(first))->state,
              Vixen::KernelDispatch::VirtualTaskState::Completed);
    EXPECT_EQ(plan.FindTask(plan.FindTaskId(second))->state,
              Vixen::KernelDispatch::VirtualTaskState::Pending);
}

TEST_F(GraphTaskLoweringTest, RenderFrameUsesLoweredPlanAndHonorsEpochAbort) {
    NodeTypeRegistry registry;
    ASSERT_TRUE(registry.RegisterNodeType(
        std::make_unique<LoweringNodeType>("Cpu", GraphExecutionKind::Cpu)));
    RenderGraph graph(&registry);
    const auto firstHandle = graph.AddNode("Cpu", "GraphFirst");
    const auto secondHandle = graph.AddNode("Cpu", "GraphSecond");
    auto* first = dynamic_cast<LoweringNode*>(graph.GetInstance(firstHandle));
    auto* second = dynamic_cast<LoweringNode*>(graph.GetInstance(secondHandle));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);

    std::atomic<int> secondCalls{0};
    first->SetWork([&graph] { graph.AbortCurrentFrame(); });
    second->SetWork([&secondCalls] { ++secondCalls; });
    graph.GetTopology().AddEdge({first, 0, second, 0});

    ASSERT_NO_THROW(graph.Compile());
    ASSERT_EQ(graph.GetExecutionTaskPlan().waves.size(), 2u);
    {
        ScopedEnvironment lowered("VIXEN_GRAPH_LOWERED", "1");
        EXPECT_EQ(graph.RenderFrame(), VK_SUCCESS);
    }

    EXPECT_EQ(secondCalls.load(), 0);
    EXPECT_EQ(first->GetState(), NodeState::Complete);
    EXPECT_EQ(second->GetState(), NodeState::Compiled);
}

TEST_F(GraphTaskLoweringTest, CompletedFramesHonorConfiguredBudgetAndKeepTheirCount) {
    for (const char* loweredValue : {"0", "1"}) {
        ScopedEnvironment lowered("VIXEN_GRAPH_LOWERED", loweredValue);
        NodeTypeRegistry registry;
        ASSERT_TRUE(registry.RegisterNodeType(
            std::make_unique<LoweringNodeType>("Cpu", GraphExecutionKind::Cpu)));
        RenderGraph graph(&registry);
        const auto handle = graph.AddNode("Cpu", "PacedWork");
        auto* node = dynamic_cast<LoweringNode*>(graph.GetInstance(handle));
        ASSERT_NE(node, nullptr);
        unsigned calls = 0;
        node->SetWork([&calls] { ++calls; });
        TimelineCapacityTracker::Config config;
        config.gpuTimeBudgetNs = 8'000'000;
        graph.ConfigureCapacityTracking(config);
        ASSERT_NO_THROW(graph.Compile());
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < 3; ++i) EXPECT_EQ(graph.RenderFrame(), VK_SUCCESS);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        EXPECT_GE(elapsed, std::chrono::nanoseconds(config.gpuTimeBudgetNs * 3));
        EXPECT_EQ(calls, 3u);

        // An over-budget frame must not consume the following frame's pacing deadline.
        node->SetWork([&calls, &config] {
            ++calls;
            std::this_thread::sleep_for(std::chrono::nanoseconds(config.gpuTimeBudgetNs * 2));
        });
        EXPECT_EQ(graph.RenderFrame(), VK_SUCCESS);
        node->SetWork([&calls] { ++calls; });
        const auto nextStart = std::chrono::steady_clock::now();
        EXPECT_EQ(graph.RenderFrame(), VK_SUCCESS);
        EXPECT_GE(std::chrono::steady_clock::now() - nextStart,
                  std::chrono::nanoseconds(config.gpuTimeBudgetNs));
        EXPECT_EQ(calls, 5u);
    }
}

// VIXEN_FRAME_PACING: default on keeps the deadline wait; 0 skips it (no wait recorded).
TEST_F(GraphTaskLoweringTest, FramePacingWaitIsRecordedByDefaultAndSkippedWhenOff) {
    struct Case { const char* value; bool expectWait; };
    for (const Case c : {Case{nullptr, true}, Case{"1", true}, Case{"0", false}}) {
        std::optional<ScopedEnvironment> pacing;
        if (c.value) pacing.emplace("VIXEN_FRAME_PACING", c.value);
        NodeTypeRegistry registry;
        ASSERT_TRUE(registry.RegisterNodeType(
            std::make_unique<LoweringNodeType>("Cpu", GraphExecutionKind::Cpu)));
        Logger logger("pacing-test", true);
        RenderGraph graph(&registry, nullptr, &logger, nullptr);
        const auto handle = graph.AddNode("Cpu", "PacedWork");
        ASSERT_NE(dynamic_cast<LoweringNode*>(graph.GetInstance(handle)), nullptr);
        TimelineCapacityTracker::Config config;
        config.gpuTimeBudgetNs = 8'000'000;
        graph.ConfigureCapacityTracking(config);
        ASSERT_NO_THROW(graph.Compile());
        ASSERT_EQ(graph.RenderFrame(), VK_SUCCESS);
        const uint64_t waitNs = graph.GetLastFrameWaitLedger().framePaceWaitNs;
        if (c.expectWait) EXPECT_GT(waitNs, 0u) << "pacing value " << (c.value ? c.value : "unset");
        else EXPECT_EQ(waitNs, 0u) << "pacing value " << c.value;
#if VIXEN_LOG_OUTPUT
        // Measurement-mode notice: logged once at construction, only when pacing is off.
        const bool noticed = logger.ExtractLogs().find("frame pacing OFF (VIXEN_FRAME_PACING off): measurement mode")
                             != std::string::npos;
        std::fprintf(stderr, "[pacing-test] notice assertion ran: pacing value %s, notice %s\n", c.value ? c.value : "unset", noticed ? "logged" : "absent");
        EXPECT_EQ(noticed, !c.expectWait) << "pacing value " << (c.value ? c.value : "unset");
#endif
    }
}

struct NativeSubmitCall {
    uint32_t waits, commands, signals;
    VkFence fence;
    VkCommandBuffer command;
};
std::vector<NativeSubmitCall> nativeSubmitCalls;
int failNativeSubmit = -1;
// A fake GPU: the timeline counter only advances when the host waits on it (or a test sets it).
uint64_t fakeCounter = 0;
int fakeWaitCalls = 0;
int failFakeWait = -1;
std::vector<uint64_t> fakeWaitedValues;
int lateWaitCalls = 0;
VKAPI_ATTR VkResult VKAPI_CALL CaptureNativeSubmit(
    VkQueue, uint32_t count, const VkSubmitInfo2* infos, VkFence fence) {
    EXPECT_EQ(count, 1u);
    const auto& si = infos[0];
    nativeSubmitCalls.push_back({si.waitSemaphoreInfoCount, si.commandBufferInfoCount,
        si.signalSemaphoreInfoCount, fence,
        si.commandBufferInfoCount ? si.pCommandBufferInfos[0].commandBuffer : VK_NULL_HANDLE});
    if (static_cast<int>(nativeSubmitCalls.size()) == failNativeSubmit)
        return VK_ERROR_DEVICE_LOST;
    return VK_SUCCESS;
}
const SubmitRecord::IssueFn CaptureIssue = [](const VkSubmitInfo2& info, VkFence fence) {
    return CaptureNativeSubmit(VK_NULL_HANDLE, 1, &info, fence);
};
VkResult FakeCounter(VkDevice, VkSemaphore, uint64_t* value) {
    *value = fakeCounter;
    return VK_SUCCESS;
}
VkResult FakeWait(VkDevice, VkSemaphore, uint64_t value, uint64_t) {
    if (++fakeWaitCalls == failFakeWait) return VK_ERROR_DEVICE_LOST;
    fakeWaitedValues.push_back(value);
    fakeCounter = std::max(fakeCounter, value);
    return VK_SUCCESS;
}
VkResult LateWait(VkDevice, VkSemaphore, uint64_t, uint64_t) {
    ++lateWaitCalls;
    if (lateWaitCalls >= 2) fakeCounter = 1;
    return VK_SUCCESS;
}
QueueTimeline FakeTimeline() {
    nativeSubmitCalls.clear();
    failNativeSubmit = -1;
    fakeCounter = 0;
    fakeWaitCalls = 0;
    lateWaitCalls = 0;
    failFakeWait = -1;
    fakeWaitedValues.clear();
    QueueTimeline timeline;
    timeline.semaphore = reinterpret_cast<VkSemaphore>(uintptr_t(42));
    timeline.counterFn = FakeCounter;
    timeline.waitFn = FakeWait;
    return timeline;
}

TEST(SubmitRecord, TilesConsumeWaitsOnceAndCompleteOnlyAfterFinalSubmit) {
    SubmitRecord record;
    record.waits.resize(2);
    record.signals.resize(3);
    record.fence = reinterpret_cast<VkFence>(uintptr_t(7));
    for (uintptr_t i = 1; i <= 3; ++i) {
        VkCommandBufferSubmitInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        info.commandBuffer = reinterpret_cast<VkCommandBuffer>(i);
        record.commandBuffers.push_back(info);
    }
    QueueTimeline timeline = FakeTimeline();
    EXPECT_EQ(record.Submit(CaptureIssue, timeline), VK_SUCCESS);
    ASSERT_EQ(nativeSubmitCalls.size(), 3u);
    // R503 on the timeline: the third batch waits for the OLDEST batch (value 1) only.
    ASSERT_EQ(fakeWaitedValues, std::vector<uint64_t>{1});
    EXPECT_LE(timeline.outstanding.size(), static_cast<std::size_t>(SubmitRecord::kOutstandingBatchCap));
    EXPECT_EQ(timeline.lastSignaled, 3u);

    for (size_t i = 0; i < nativeSubmitCalls.size(); ++i) {
        EXPECT_EQ(nativeSubmitCalls[i].commands, 1u);
        EXPECT_EQ(nativeSubmitCalls[i].command, record.commandBuffers[i].commandBuffer);
        EXPECT_EQ(nativeSubmitCalls[i].waits, i == 0 ? 2u : 0u);
        // Every batch signals the queue timeline; the final one also carries the record's signals.
        EXPECT_EQ(nativeSubmitCalls[i].signals, i == 2 ? 4u : 1u);
        EXPECT_EQ(nativeSubmitCalls[i].fence, i == 2 ? record.fence : VK_NULL_HANDLE);
    }
    timeline = FakeTimeline();
    failNativeSubmit = 2;
    EXPECT_EQ(record.Submit(CaptureIssue, timeline), VK_ERROR_DEVICE_LOST);
    EXPECT_EQ(nativeSubmitCalls.size(), 2u);
    EXPECT_EQ(timeline.lastSignaled, 1u);  // the failed batch's value is never recorded as issued
    failNativeSubmit = -1;
}

TEST(SubmitRecord, RetirementFailureStopsBeforeTheNextChunkAndFinalSignal) {
    SubmitRecord record;
    record.signals.resize(1);
    for (uintptr_t i = 1; i <= 3; ++i) {
        VkCommandBufferSubmitInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        command.commandBuffer = reinterpret_cast<VkCommandBuffer>(i);
        record.commandBuffers.push_back(command);
    }
    QueueTimeline timeline = FakeTimeline();
    failFakeWait = 1;
    EXPECT_EQ(record.Submit(CaptureIssue, timeline), VK_ERROR_DEVICE_LOST);
    // R503: two chunks were queued before the failing retirement; the final chunk never ran.
    ASSERT_EQ(nativeSubmitCalls.size(), 2u);
    for (const auto& call : nativeSubmitCalls) {
        EXPECT_EQ(call.signals, 1u);  // the queue timeline only, never the record's own signal
        EXPECT_EQ(call.fence, VK_NULL_HANDLE);
    }
}

TEST(SubmitRecord, TimelineKeepsTwoBatchesOutstandingAcrossRecords) {
    // R503 + R715: the queue-wide timeline lets the second record's first batch follow the first
    // record's batch without a host round trip; the third batch waits for the oldest value only.
    SubmitRecord first, second;
    for (uintptr_t i = 1; i <= 2; ++i) {
        VkCommandBufferSubmitInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        command.commandBuffer = reinterpret_cast<VkCommandBuffer>(i);
        (i == 1 ? first : second).commandBuffers.push_back(command);
    }
    VkCommandBufferSubmitInfo third{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    third.commandBuffer = reinterpret_cast<VkCommandBuffer>(uintptr_t(3));
    second.commandBuffers.push_back(third);
    second.commandCostUpperBoundsNs = {2'000'000, 2'000'000};  // two batches
    QueueTimeline timeline = FakeTimeline();
    ASSERT_EQ(first.Submit(CaptureIssue, timeline), VK_SUCCESS);
    EXPECT_EQ(fakeWaitCalls, 0);
    EXPECT_EQ(timeline.outstanding.size(), 1u);
    ASSERT_EQ(second.Submit(CaptureIssue, timeline), VK_SUCCESS);
    ASSERT_EQ(nativeSubmitCalls.size(), 3u);
    ASSERT_EQ(fakeWaitedValues, std::vector<uint64_t>{1});  // only before the third batch
    EXPECT_EQ(timeline.outstanding.size(), 2u);              // the queue is never drained to zero
}

TEST(SubmitRecord, ExpensiveBatchConsumesTheQueueWindowAcrossRecords) {
    auto timeline = FakeTimeline();
    SubmitRecord record;
    VkCommandBufferSubmitInfo cmd{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cmd.commandBuffer = reinterpret_cast<VkCommandBuffer>(uintptr_t(1));
    record.commandBuffers.push_back(cmd);
    record.submissionBudgetNs = 100;
    for (uint64_t ns : {100,101,100,100}) {
        record.commandCostUpperBoundsNs = {ns};
        ASSERT_EQ(record.Submit(CaptureIssue,timeline),VK_SUCCESS);
    }
    EXPECT_EQ(fakeWaitedValues,(std::vector<uint64_t>{1,2}));
    EXPECT_EQ(timeline.outstanding.size(),2u);
}

TEST(SubmitRecord, ReachedOldestBatchIsPolledNotWaited) {
    // R715 pattern 5: when the GPU keeps up, reaching the cap costs one counter read and no wait.
    SubmitRecord record;
    for (uintptr_t i = 1; i <= 3; ++i) {
        VkCommandBufferSubmitInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        command.commandBuffer = reinterpret_cast<VkCommandBuffer>(i);
        record.commandBuffers.push_back(command);
    }
    QueueTimeline timeline = FakeTimeline();
    fakeCounter = 1;  // the first batch has already completed when the third is issued
    ASSERT_EQ(record.Submit(CaptureIssue, timeline), VK_SUCCESS);
    EXPECT_EQ(nativeSubmitCalls.size(), 3u);
    EXPECT_EQ(fakeWaitCalls, 0);
    EXPECT_EQ(timeline.blockingWaits, 0u);
    EXPECT_EQ(timeline.outstanding.size(), 2u);
}

TEST(QueueTimeline, NoFillerKeepsOneBoundedWaitPerCapHit) {
    QueueTimeline timeline = FakeTimeline();
    timeline.Issued(1, 10'000'000, 10'000'000);
    timeline.Issued(2, 10'000'000, 10'000'000);

    ASSERT_EQ(timeline.ReserveBatch(2), VK_SUCCESS);
    EXPECT_EQ(fakeWaitCalls, 1);
    EXPECT_EQ(timeline.blockingWaits, 1u);
}

// Fill command `key`'s history so its window is no longer warm-up. Raw predictions equal the
// actual waits, so the derived bounds do not shrink the window.
void WarmMargin(QueueTimeline& timeline, uint64_t key, uint64_t waitNs = 100'000'000) {
    for (std::size_t i = 0; i < QueueTimeline::kPredictionWarmup; ++i)
        timeline.ObservePredictionError(key, false, waitNs, waitNs);
}

TEST(QueueTimeline, FillerReceivesCostMinusDerivedMarginAndClosesOnReach) {
    QueueTimeline timeline = FakeTimeline();
    WarmMargin(timeline, 1);
    timeline.Issued(1, 100'000'000, 70'000'000);
    timeline.Issued(2, 100'000'000, 70'000'000);
    FrameWaitLedger ledger;
    timeline.frameLedger = &ledger;
    uint64_t predicted = 0;
    std::stop_token closed;
    int fillerCalls = 0;
    IdleWindowFiller filler = [&](const IdleWindow& window) {
        ++fillerCalls;
        EXPECT_EQ(window.kind, IdleWindow::Kind::GpuRetire);
        EXPECT_EQ(window.waitValue, 1u);
        predicted = window.predictedNs;
        closed = window.closed;
        fakeCounter = 1;
    };
    timeline.idleWindowFiller = &filler;

    ASSERT_EQ(timeline.ReserveBatch(2), VK_SUCCESS);
    EXPECT_EQ(fillerCalls, 1);
    EXPECT_GT(predicted, 0u);
    EXPECT_LE(predicted, 70'000'000u);
    EXPECT_TRUE(closed.stop_requested());
    ASSERT_EQ(ledger.gpuRetireWaitCount, 1u);
    ASSERT_EQ(ledger.waitSampleCount, 1u);
    EXPECT_EQ(ledger.waits[0].kind, IdleWindow::Kind::GpuRetire);
}

TEST(FrameCommandTimingLedger, RotatesRowsAndRejectsReshapedCommands) {
    FrameCommandTimingLedger ledger;
    ledger.Record(0, 0, 49, 1'200'000);
    EXPECT_EQ(ledger.Last(0, 0, 49), 1'200'000u);
    EXPECT_EQ(ledger.Last(0, 0, 64), 0u);
    ledger.Begin(0);
    EXPECT_EQ(ledger.Last(0, 0, 49), 0u);
    ledger.Record(0, 0, 49, 1'300'000);
    ledger.Record(1, 0, 49, 2'000'000);
    EXPECT_EQ(ledger.Last(0, 0, 49), 1'300'000u);
    EXPECT_EQ(ledger.Last(1, 0, 49), 2'000'000u);
}

TEST(FrameWaitLedger, ReportsErrorViolationsUnusedAndUtilisationPerWindow) {
    FrameWaitLedger ledger;
    ledger.RecordWait(IdleWindow::Kind::GpuRetire, 100, 125, 7);  // safe: 25 unused
    ledger.RecordWait(IdleWindow::Kind::GpuRetire, 100, 75, 8);   // violation: window outlives GPU by 25
    EXPECT_DOUBLE_EQ(ledger.ErrorP50Relative(), 0.25);
    EXPECT_DOUBLE_EQ(ledger.ErrorP95Relative(), 0.25);
    EXPECT_DOUBLE_EQ(ledger.ErrorP50Ms(), 0.000025);
    EXPECT_EQ(ledger.violationCount, 1u);
    EXPECT_EQ(ledger.violationNs, 25u);
    EXPECT_EQ(ledger.unusedNs, 25u);
    EXPECT_EQ(ledger.usedNs, 175u);
    EXPECT_DOUBLE_EQ(ledger.Utilisation(), 175.0 / 200.0);
    EXPECT_EQ(ledger.waits[0].errorNs, 25);
    EXPECT_FALSE(ledger.waits[0].violation);
    EXPECT_EQ(ledger.waits[1].errorNs, -25);
    EXPECT_TRUE(ledger.waits[1].violation);
    EXPECT_EQ(ledger.waits[1].commandKey, 8u);
}

TEST(QueueTimeline, WindowIsWarmUpThenBoundedByWorstEarlyRetireAndShrink) {
    QueueTimeline timeline = FakeTimeline();
    const auto now = QueueTimeline::Clock::now();
    timeline.Issued(1, 100, 100, now + std::chrono::seconds(1));
    EXPECT_EQ(timeline.PredictRetireNs(1, now), 0u);  // no history: no window
    for (std::size_t i = 0; i + 1 < QueueTimeline::kPredictionWarmup; ++i)
        timeline.ObservePredictionError(1, false, 1'000'000'000, 1'000'000'000);
    EXPECT_EQ(timeline.PredictRetireNs(1, now), 0u);  // warm-up not yet complete
    timeline.ObservePredictionError(1, true, 1'000'000'000, 1);  // cold: ignored
    EXPECT_EQ(timeline.PredictRetireNs(1, now), 0u);
    timeline.ObservePredictionError(1, false, 1'000'000'000, 1'000'000'000);
    const uint64_t raw = timeline.PredictRetireRawNs(1, now);
    // Exact history: nothing to cover beyond the last observed wait (1 s) bounding the raw value.
    EXPECT_EQ(timeline.PredictRetireNs(1, now), 1'000'000'000u);

    // One window retired at 80% of its prediction: q ranges over [0.8, 1], so the window ends one
    // observed range (0.2) times kPredictionRangeFactor below the lowest q: raw * (0.8 - 2.4 * 0.2) = 0.32 raw.
    timeline.ObservePredictionError(1, false, 1'000'000'000, 800'000'000);
    const uint64_t covered = timeline.PredictRetireNs(1, now);
    EXPECT_LE(covered, static_cast<uint64_t>(0.32 * static_cast<double>(raw)) + 1);
    EXPECT_GT(covered, 0u);

    // The large error leaves the ring and the window recovers (decay).
    for (std::size_t i = 0; i < QueueTimeline::kPredictionHistory; ++i)
        timeline.ObservePredictionError(1, false, 1'000'000'000, 1'000'000'000);
    EXPECT_EQ(timeline.PredictRetireNs(1, now), 1'000'000'000u);

    // A falling wait (4 -> 1 s) bounds the window by the last wait times the shrink ratio.
    timeline.ObservePredictionError(1, false, 1'000'000'000, 1'000'000'000);
    timeline.ObservePredictionError(1, false, 1'000'000'000, 250'000'000);
    EXPECT_LE(timeline.PredictRetireNs(1, now), 62'500'001u);
    timeline.ResetPredictionHistory();
    EXPECT_EQ(timeline.PredictRetireNs(1, now), 0u);
}

TEST(QueueTimeline, SpreadWidensTheMarginWhetherTheOutlierIsEarlyOrLate) {
    QueueTimeline timeline = FakeTimeline();
    const auto now = QueueTimeline::Clock::now();
    timeline.Issued(1, 100, 100, now + std::chrono::seconds(1));
    for (std::size_t i = 0; i < QueueTimeline::kPredictionWarmup; ++i)
        timeline.ObservePredictionError(1, false, 1'000'000'000, 1'000'000'000);
    const uint64_t steady = timeline.PredictRetireNs(1, now);
    EXPECT_GT(steady, 0u);
    // A wait three times the raw prediction (q = 3) never retired early, but the spread of q is 2:
    // the factor times that range below the lowest q (1) is negative, so no window opens until the outlier leaves.
    timeline.ObservePredictionError(1, false, 1'000'000'000, 3'000'000'000);
    EXPECT_EQ(timeline.PredictRetireNs(1, now), 0u);
    for (std::size_t i = 0; i < QueueTimeline::kPredictionHistory; ++i)
        timeline.ObservePredictionError(1, false, 1'000'000'000, 1'000'000'000);
    EXPECT_EQ(timeline.PredictRetireNs(1, now), steady);
}

TEST(QueueTimeline, EarlyGpuReturnsAfterFirstPollWithoutAnotherWait) {
    QueueTimeline timeline = FakeTimeline();
    WarmMargin(timeline, 1);
    timeline.Issued(1, 10'000'000, 10'000'000);
    timeline.Issued(2, 10'000'000, 10'000'000);
    int fillerCalls = 0;
    IdleWindowFiller filler = [&](const IdleWindow&) {
        ++fillerCalls;
        fakeCounter = 1;
    };
    timeline.idleWindowFiller = &filler;

    ASSERT_EQ(timeline.ReserveBatch(2), VK_SUCCESS);
    EXPECT_EQ(fillerCalls, 1);
    EXPECT_EQ(fakeWaitCalls, 0);
}

TEST(QueueTimeline, LateGpuGetsARePredictedRemainder) {
    QueueTimeline timeline = FakeTimeline();
    WarmMargin(timeline, 1);
    timeline.waitFn = LateWait;
    timeline.Issued(1, 100'000'000, 100'000'000);
    timeline.Issued(2, 100'000'000, 100'000'000);
    std::vector<uint64_t> predictions;
    IdleWindowFiller filler = [&](const IdleWindow& window) {
        predictions.push_back(window.predictedNs);
    };
    timeline.idleWindowFiller = &filler;

    ASSERT_EQ(timeline.ReserveBatch(2), VK_SUCCESS);
    ASSERT_EQ(predictions.size(), 2u);
    EXPECT_LE(predictions[1], predictions[0]);
    EXPECT_EQ(lateWaitCalls, 2);
}

TEST(QueueTimeline, PredictorChainsTwoOutstandingBatches) {
    QueueTimeline timeline = FakeTimeline();
    const auto now = QueueTimeline::Clock::now();
    timeline.Issued(1, 100, 100, now + std::chrono::seconds(1));
    timeline.Issued(2, 200, 200, now + std::chrono::seconds(1));

    const uint64_t predicted = timeline.PredictRetireRawNs(2, now);
    EXPECT_GE(predicted, 1'000'000'299u);
    EXPECT_LE(predicted, 1'000'000'301u);
}

TEST(SubmitRecord, ReleaseRunsOnlyOnceItsValueIsReached) {
    QueueTimeline timeline = FakeTimeline();
    int released = 0;
    timeline.lastSignaled = 2;
    timeline.Issued(1);
    timeline.Issued(2);
    timeline.Defer(2, [&released] { ++released; });
    fakeCounter = 1;
    ASSERT_EQ(timeline.Poll(), VK_SUCCESS);
    EXPECT_TRUE(timeline.TakeCompleted().empty());
    fakeCounter = 2;
    ASSERT_EQ(timeline.Poll(), VK_SUCCESS);
    for (auto& release : timeline.TakeCompleted()) release();
    EXPECT_EQ(released, 1);
    EXPECT_TRUE(timeline.outstanding.empty());
    timeline.Defer(1, [&released] { ++released; });  // already reached: runs at once
    EXPECT_EQ(released, 2);
    timeline.Defer(5, [&released] { ++released; });
    for (auto& release : timeline.TakeAll()) release();  // teardown releases everything
    EXPECT_EQ(released, 3);
}

TEST(SubmitRecord, CalibratedChunksBatchWithinBudgetAndKeepFinalOwnership) {
    SubmitRecord record;
    record.waits.resize(2);
    record.signals.resize(3);
    record.fence = reinterpret_cast<VkFence>(uintptr_t(9));
    for (uintptr_t i = 1; i <= 4; ++i) {
        VkCommandBufferSubmitInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        command.commandBuffer = reinterpret_cast<VkCommandBuffer>(i);
        record.commandBuffers.push_back(command);
    }
    record.commandCostUpperBoundsNs = {600'000, 500'000, 800'000, 100'001};
    const auto batches = record.SubmissionBatches();
    ASSERT_EQ(batches.size(), 2u);
    EXPECT_EQ(batches[0].first, 0u);
    EXPECT_EQ(batches[0].count, 3u);
    EXPECT_EQ(batches[1].first, 3u);
    EXPECT_EQ(batches[1].count, 1u);
    QueueTimeline timeline = FakeTimeline();
    ASSERT_EQ(record.Submit(CaptureIssue, timeline), VK_SUCCESS);
    ASSERT_EQ(nativeSubmitCalls.size(), 2u);
    EXPECT_EQ(nativeSubmitCalls[0].commands, 3u);
    EXPECT_EQ(nativeSubmitCalls[0].waits, 2u);
    EXPECT_EQ(nativeSubmitCalls[0].signals, 1u);
    EXPECT_EQ(nativeSubmitCalls[1].waits, 0u);
    EXPECT_EQ(nativeSubmitCalls[1].signals, 4u);
    EXPECT_EQ(nativeSubmitCalls[1].fence, record.fence);
    EXPECT_EQ(timeline.outstanding.size(), 2u);  // R503: both batches queued with no host wait
    EXPECT_EQ(fakeWaitCalls, 0);
}

TEST(SubmitRecord, UnknownOrMissingCostReservesAWholeSubmission) {
    SubmitRecord record;
    record.commandBuffers.resize(4);
    record.commandCostUpperBoundsNs = {500'000, 0, 500'000};
    const auto batches = record.SubmissionBatches();
    ASSERT_EQ(batches.size(), 4u);
    for (const auto& batch : batches) EXPECT_EQ(batch.count, 1u);
    record.commandCostUpperBoundsNs = {1'000'000, 1'000'000, 0, 3'000'000};
    const auto exact = record.SubmissionBatches();
    ASSERT_EQ(exact.size(), 3u);
    EXPECT_EQ(exact[0].count, 2u);
    EXPECT_EQ(exact[1].count, 1u);
    EXPECT_EQ(exact[2].count, 1u);
}

TEST(SubmitRecord, SemaphoreOnlyCompletionStillSubmitsItsFence) {
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    info.signalSemaphoreInfoCount = 1;
    info.pSignalSemaphoreInfos = &signal;
    const auto fence = reinterpret_cast<VkFence>(uintptr_t(7));
    const auto record = SubmitRecord::FromSubmitInfo2(info, fence);
    QueueTimeline timeline = FakeTimeline();
    EXPECT_EQ(record.Submit(CaptureIssue, timeline), VK_SUCCESS);
    ASSERT_EQ(nativeSubmitCalls.size(), 1u);
    EXPECT_EQ(nativeSubmitCalls[0].commands, 0u);
    EXPECT_EQ(nativeSubmitCalls[0].waits, 0u);
    EXPECT_EQ(nativeSubmitCalls[0].signals, 2u);
    EXPECT_EQ(nativeSubmitCalls[0].fence, fence);
}

TEST(SubmitRecord, LegacySubmitInfoKeepsStagesAndTimelineValues) {
    VkSemaphore wait = reinterpret_cast<VkSemaphore>(uintptr_t(3));
    VkSemaphore signal = reinterpret_cast<VkSemaphore>(uintptr_t(4));
    VkCommandBuffer command = reinterpret_cast<VkCommandBuffer>(uintptr_t(5));
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const uint64_t waitValue = 11, signalValue = 12;
    VkTimelineSemaphoreSubmitInfo values{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    values.waitSemaphoreValueCount = 1;
    values.pWaitSemaphoreValues = &waitValue;
    values.signalSemaphoreValueCount = 1;
    values.pSignalSemaphoreValues = &signalValue;
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    info.pNext = &values;
    info.waitSemaphoreCount = 1;
    info.pWaitSemaphores = &wait;
    info.pWaitDstStageMask = &stage;
    info.commandBufferCount = 1;
    info.pCommandBuffers = &command;
    info.signalSemaphoreCount = 1;
    info.pSignalSemaphores = &signal;
    const auto record = SubmitRecord::FromSubmitInfo(info, VK_NULL_HANDLE);
    ASSERT_EQ(record.waits.size(), 1u);
    EXPECT_EQ(record.waits[0].semaphore, wait);
    EXPECT_EQ(record.waits[0].value, waitValue);
    EXPECT_EQ(record.waits[0].stageMask, static_cast<VkPipelineStageFlags2>(stage));
    ASSERT_EQ(record.commandBuffers.size(), 1u);
    EXPECT_EQ(record.commandBuffers[0].commandBuffer, command);
    ASSERT_EQ(record.signals.size(), 1u);
    EXPECT_EQ(record.signals[0].semaphore, signal);
    EXPECT_EQ(record.signals[0].value, signalValue);
}


TEST(SubmitRecord, IndependentCommandsForkAfterEntryAndJoinBeforeSignalling) {
    SubmitRecord record;
    record.independentInterior = true;
    record.fence = reinterpret_cast<VkFence>(uintptr_t{12});
    record.waits.resize(1);
    record.signals.resize(1);
    record.commandBuffers.resize(6);
    record.commandCostMeanNs = {0, 20, 6, 10, 7, 0};
    for (size_t i = 0; i < 6; ++i)
        record.commandBuffers[i].commandBuffer = reinterpret_cast<VkCommandBuffer>(i+1);
    auto owner = FakeTimeline();
    auto other = FakeTimeline();
    other.semaphore = reinterpret_cast<VkSemaphore>(uintptr_t{43});
    uint32_t calls = 0;
    const auto capture = [&](bool sibling) {
        return [&, sibling](const VkSubmitInfo2& info, VkFence fence) {
            const auto i = calls++;
            EXPECT_LT(i, 6u);
            EXPECT_EQ(info.commandBufferInfoCount, 1u);
            EXPECT_EQ(info.pCommandBufferInfos->commandBuffer, record.commandBuffers[i].commandBuffer);
            EXPECT_EQ(sibling, i == 1);
            EXPECT_EQ(info.waitSemaphoreInfoCount, (i <= 1 || i == 5) ? 1u : 0u);
            if (i == 1 || i == 5) {
                EXPECT_EQ(info.pWaitSemaphoreInfos->semaphore, sibling ? owner.semaphore : other.semaphore);
                EXPECT_EQ(info.pWaitSemaphoreInfos->value, 1u);
                EXPECT_EQ(info.pWaitSemaphoreInfos->stageMask, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
            }
            EXPECT_EQ(fence, i == 5 ? record.fence : VK_NULL_HANDLE);
            EXPECT_EQ(info.signalSemaphoreInfoCount, i == 5 ? 2u : 1u);
            const auto& signal = info.pSignalSemaphoreInfos[info.signalSemaphoreInfoCount-1];
            EXPECT_EQ(signal.semaphore, sibling ? other.semaphore : owner.semaphore);
            EXPECT_EQ(signal.value, (sibling ? other : owner).lastSignaled+1);
            return VK_SUCCESS;
        };
    };
    SubmitRecord::Sibling remote{capture(true), other};
    ASSERT_EQ(record.Submit(capture(false), owner, &remote), VK_SUCCESS);
    EXPECT_EQ(calls, 6u);
    EXPECT_EQ(owner.lastSignaled, 5u);
    EXPECT_EQ(other.lastSignaled, 1u);
}

TEST(SubmitRecord, FailedRemoteSubmitNeverPublishesCompletionOrReplaysWork) {
    SubmitRecord record;
    record.independentInterior = true;
    record.commandBuffers.resize(4);
    record.fence = reinterpret_cast<VkFence>(uintptr_t{7});
    auto owner = FakeTimeline();
    auto other = FakeTimeline();
    other.semaphore = reinterpret_cast<VkSemaphore>(uintptr_t{43});
    SubmitRecord::Sibling remote{CaptureIssue, other};
    failNativeSubmit = 2;
    EXPECT_EQ(record.Submit(CaptureIssue, owner, &remote), VK_ERROR_DEVICE_LOST);
    ASSERT_EQ(nativeSubmitCalls.size(), 2u);
    EXPECT_EQ(nativeSubmitCalls.back().fence, VK_NULL_HANDLE);
    EXPECT_EQ(owner.lastSignaled, 1u);
    EXPECT_EQ(other.lastSignaled, 0u);
}

TEST(SubmitRecord, OpaqueSingleQueueShortAndAliasedTimelinesRemainOrdered) {
    for (int mode = 0; mode < 4; ++mode) {
        auto owner = FakeTimeline();
        auto other = FakeTimeline();
        if (mode != 3) other.semaphore = reinterpret_cast<VkSemaphore>(uintptr_t{43});
        SubmitRecord record;
        record.independentInterior = mode != 0;
        record.commandBuffers.resize(mode == 1 ? 3 : 6);
        SubmitRecord::Sibling remote{CaptureIssue, other};
        ASSERT_EQ(record.Submit(CaptureIssue, owner, mode == 2 ? nullptr : &remote), VK_SUCCESS);
        EXPECT_EQ(owner.lastSignaled, record.commandBuffers.size());
        EXPECT_EQ(other.lastSignaled, 0u);
    }
}

} // namespace

TEST(GpuChunkCost, ClippedLatencyDoesNotAmplifyThroughputCost) {
    GpuChunkCost cost;
    cost.Observe(49, 49, 1'200'000);
    cost.Observe(1, 49, 800'000);
    EXPECT_GE(cost.Edge(2'000'000, 63, 7), 5u);
    EXPECT_GE(cost.Estimate(1), 880'000u);
    EXPECT_GE(cost.Estimate(49), 1'320'000u);
}

TEST(GpuChunkCost, MeanEstimateKeepsExpectedTimeUnbiased) {
    GpuChunkCost cost;
    cost.Observe(100, 100, 1'000'000);
    EXPECT_EQ(cost.MeanEstimate(100), 1'000'000u);
    EXPECT_EQ(cost.Estimate(100), 1'100'000u);
}
TEST(GpuChunkCost, LargerLaunchRetainsEveryEarlierSampleBound) {
    GpuChunkCost cost;
    cost.Observe(49, 49, 20'000);
    cost.Observe(4, 49, 8'000);
    cost.Observe(1024, 1024, 100'000);
    EXPECT_GE(cost.Estimate(49), 22'000u);
    EXPECT_GE(cost.Estimate(4), 8'800u);
    EXPECT_GE(cost.Estimate(1024), 110'000u);
}
TEST(GpuChunkCost, FixedLatencyFloorRetainsLaunchScaleAndUnknownReservesBudget) {
    GpuChunkCost cost;
    EXPECT_EQ(cost.Estimate(49), 0u);
    cost.Observe(49, 49, 1'000'000);
    cost.Observe(1, 49, 3'000'000);
    EXPECT_EQ(cost.Edge(2'000'000, 63, 7), 7u);
    EXPECT_GT(cost.Estimate(1), 2'000'000u);
}

TEST(GpuChunkCost, NearBudgetFixedLatencyDoesNotCollapseIntoThousandsOfCommands) {
    GpuChunkCost cost;
    cost.Observe(49, 49, 1'200'000);
    cost.Observe(1, 49, 1'700'000);
    EXPECT_GE(cost.Edge(2'000'000, 63, 7), 7u);
}

TEST(GpuChunkCost, FixedLatencyDoesNotHideAnOverBudgetFullTile) {
    GpuChunkCost cost;
    cost.Observe(49, 49, 1'000'000);
    cost.Observe(1, 49, 3'000'000);
    cost.Observe(49, 49, 4'000'000);
    EXPECT_LT(cost.Edge(2'000'000, 63, 3), 7u);
    EXPECT_GE(cost.Edge(2'000'000, 63, 3), 4u);
    EXPECT_GE(cost.Estimate(49), 4'400'000u);
}

TEST(GpuChunkCost, SmallerFullTilesUpdateThroughputAfterLargerCalibration) {
    // Native 1080p: the anchor was set by a 134-edge tile; later 121-edge full
    // tiles ran 2.6 ms and were filed as latency, so the launch never shrank.
    GpuChunkCost cost;
    cost.Observe(64, 64, 1'500'000);
    cost.Observe(49, 49, 4'000'000);
    EXPECT_GE(cost.Estimate(49), 4'400'000u);
    // Tiles are sized from the mean of the two samples (5x5 projects ~1.4 ms), not the slower one (4x4).
    EXPECT_LE(cost.Edge(2'000'000, 63, 3), 5u);
    cost.Observe(16, 16, 1'000'000);
    EXPECT_LE(cost.Edge(2'000'000, 63, 3), 5u);
}

TEST(GpuChunkCost, MeasuredLaunchLatencyRaisesAnUnattainableBudgetOnly) {
    // Dozen: cost(w) = 5.4 ms + 0.32 ms * w. A 49-workgroup tile costs 21 ms against a 2 ms budget, so
    // splitting to the cold launch pays 5.4 ms of latency per command for nothing.
    GpuChunkCost dozen;
    dozen.Observe(49, 49, 21'000'000);
    EXPECT_EQ(dozen.LaunchLatencyNs(), 0.0);
    EXPECT_EQ(dozen.Edge(2'000'000, 63, 7), 14u);                 // probe a second scale
    dozen.ObserveScale(49, 21'000'000);
    dozen.ObserveScale(196, 68'000'000);                          // 5.4 + 0.32 * 196 ~= 68 ms
    EXPECT_NEAR(dozen.LaunchLatencyNs(), 5.4e6, 0.6e6);
    EXPECT_GT(dozen.SubmissionBudgetNs(2'000'000), 80'000'000u);
    EXPECT_LE(dozen.SubmissionBudgetNs(2'000'000), 200'000'000u);
    dozen.Observe(196, 196, 68'000'000);
    EXPECT_GT(dozen.Edge(2'000'000, 63, 7), 9u);
    // Native: 30 us of latency is nowhere near the budget; nothing moves.
    GpuChunkCost native;
    native.Observe(49, 49, 900'000);
    native.ObserveScale(49, 900'000);
    native.ObserveScale(196, 3'520'000);
    EXPECT_LT(native.LaunchLatencyNs(), 100'000.0);
    EXPECT_EQ(native.SubmissionBudgetNs(2'000'000), 2'000'000u);
    // A stalled measurement cannot request an unbounded submission.
    GpuChunkCost stalled;
    stalled.ObserveScale(49, 1.0e9);
    stalled.ObserveScale(196, 1.5e9);
    EXPECT_EQ(stalled.SubmissionBudgetNs(2'000'000), 200'000'000u);
    // Two scales closer than 2x are not enough to separate latency from throughput.
    GpuChunkCost close;
    close.ObserveScale(49, 20e6);
    close.ObserveScale(64, 25e6);
    EXPECT_EQ(close.LaunchLatencyNs(), 0.0);
}

TEST(GpuChunkCost, ImportedEnvelopeStartsWarmAndRejectsEmptyState) {
    // R503: a persisted envelope reproduces the learned launch; an empty or invalid
    // record leaves the model cold.
    GpuChunkCost learned;
    learned.Observe(14400, 14400, 1'680'000);
    learned.Observe(1800, 14400, 900'000);
    GpuChunkCost warm;
    warm.Import(learned.AnchorUnits(), learned.UnitNs(), learned.FixedNs());
    EXPECT_TRUE(warm.Calibrated());
    EXPECT_EQ(warm.Edge(2'000'000, 240, 7), learned.Edge(2'000'000, 240, 7));
    EXPECT_EQ(warm.Estimate(14400), learned.Estimate(14400));
    GpuChunkCost cold;
    cold.Import(0, 0.0, 0.0);
    EXPECT_FALSE(cold.Calibrated());
    cold.Import(49, -1.0, 0.0);
    EXPECT_FALSE(cold.Calibrated());
    EXPECT_EQ(cold.Edge(2'000'000, 63, 7), 7u);
}

TEST(GpuChunkCost, EdgeNeverSubdividesBelowTheColdLaunch) {
    GpuChunkCost cost;
    EXPECT_EQ(cost.Edge(2'000'000, 63, 7), 7u);
    cost.Observe(49, 49, 1'000'000);
    cost.Observe(49, 49, 50'000'000);
    // Over budget at the cold launch with no latency measured: one probe scale up, never below the launch.
    EXPECT_EQ(cost.Edge(2'000'000, 63, 7), 14u);
    EXPECT_EQ(cost.Edge(2'000'000, 5, 7), 5u);
    EXPECT_GE(cost.Estimate(49), 55'000'000u);
}

TEST(QueueOwnerFixture, DrainsPublishedRequestIntoOwnerRecord) {
    Vixen::Vulkan::Resources::VulkanDevice device(nullptr);
    Vixen::RenderGraph::Test::QueueOwnerTestFixture owner;
    owner.Attach(device);

    auto request = Vixen::Vulkan::Resources::QueueSubmitRequest::FromSubmitInfo(
        &device, VK_NULL_HANDLE, VkSubmitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO});
    const auto completion = device.PublishSubmitRequest(std::move(request));
    ASSERT_NE(completion, nullptr);
    EXPECT_EQ(completion->Result(), VK_NOT_READY);

    owner.Drain();
    ASSERT_EQ(owner.Records().size(), 1u);
    EXPECT_EQ(owner.Records().front().device, &device);
    EXPECT_EQ(owner.Records().front().completion, completion);
    EXPECT_EQ(owner.Records().front().commandBuffers.size(), 0u);
}

TEST(GpuChunkCost, NativeUntilesWhenWholePassFitsAndUsesMeanNotMax) {
    // look-dev 63x63: one dense 7x7 tile (1.69 ms) among 0.6 ms tiles pinned the edge at 7.
    constexpr uint64_t whole = 63 * 63;
    GpuChunkCost cost;
    cost.Observe(49, 49, 1'690'000);
    for (int i = 0; i < 80; ++i) cost.Observe(49, 49, 550'000);
    // One rule for both device classes: the tile is sized from the mean cost, so a translated device
    // (no WholePass) grows past the cold floor but still tiles.
    const uint32_t translatedEdge = cost.Edge(2'000'000, 63, 7);
    EXPECT_GT(translatedEdge, 7u);
    EXPECT_LT(translatedEdge, 63u);
    const uint64_t window = NativeWholePassWindowNs(2'000'000, 16'666'666);
    EXPECT_GE(window, 239'000'000u);
    EXPECT_LE(window, 241'000'000u);
    const GpuChunkCost::WholePass fits{whole, window};
    EXPECT_EQ(cost.Edge(2'000'000, 63, 7, &fits), 63u);  // one dispatch
    const GpuChunkCost::WholePass tooLong{whole, 20'000'000};  // projected ~45 ms
    const uint32_t grown = cost.Edge(2'000'000, 63, 7, &tooLong);
    EXPECT_GT(grown, 7u);  // genuine long pass still tiles, by the mean cost
    EXPECT_LT(grown, 63u);
}

TEST(GpuChunkCost, TranslatedAndOverWindowNativeShareLatencyDerivedTiling) {
    // Dozen-like: 5.4 ms launch latency + 0.32 ms/workgroup. Both classes raise the budget from the
    // measured latency; only the native class with a fitting window collapses to one dispatch.
    const auto dozen = [] {
        GpuChunkCost cost;
        cost.Observe(49, 49, 21'000'000);
        cost.ObserveScale(49, 21'000'000);
        cost.ObserveScale(196, 68'000'000);
        cost.Observe(196, 196, 68'000'000);
        return cost;
    };
    const GpuChunkCost translated = dozen();
    const uint32_t translatedEdge = translated.Edge(2'000'000, 63, 7);
    EXPECT_GT(translatedEdge, 9u);
    EXPECT_LT(translatedEdge, 63u);  // still tiles
    const GpuChunkCost::WholePass tooLong{3969, 240'000'000};  // ~1.3 s projected
    EXPECT_EQ(translated.Edge(2'000'000, 63, 7, &tooLong), translatedEdge);  // same sizing on a long native pass
    const GpuChunkCost::WholePass fits{3969, 2'000'000'000};
    EXPECT_EQ(translated.Edge(2'000'000, 63, 7, &fits), 63u);
}

TEST(GpuChunkCost, ColdFrameSeedFromAnotherExtentUntilesAtFirstFrame) {
    // A known device at a new resolution: the envelope learned at 63x63 seeds 135x240 so the first
    // frame (before any ring readback) is already one dispatch.
    GpuChunkCost learned;
    learned.Observe(3969, 3969, 12'000'000);
    GpuChunkCost seeded;
    seeded.Import(learned.AnchorUnits(), learned.UnitNs(), learned.FixedNs());
    const GpuChunkCost::WholePass window{135ull * 240, NativeWholePassWindowNs(2'000'000, 16'666'666)};
    EXPECT_EQ(seeded.Edge(2'000'000, 240, 7, &window), 240u);
    GpuChunkCost cold;
    EXPECT_EQ(cold.Edge(2'000'000, 240, 7, &window), 7u);
}

TEST(GpuChunkCost, UnmeasuredPassLaunchesAtItsColdSplitThenFollowsItsMeasuredCost) {
    // R861: a stage pass at 1080p (240x135 workgroups) with the default budgets.
    const TiledDispatch::Capacity capacity{16'666'666, 2'000'000};
    const uint32_t launch = TiledDispatch::ColdSplitEdge({240, 135, 1}, capacity, true);
    EXPECT_EQ(launch, 20u);                                                        // 81 cuts by area: 12 x 7 tiles
    EXPECT_EQ(TiledDispatch::ColdSplitEdge({480, 270, 1}, capacity, true), 40u);   // 4K: the same tile count
    EXPECT_EQ(TiledDispatch::ColdSplitEdge({32400, 1, 1}, capacity, true), 400u);  // a list: 81 tiles too
    EXPECT_EQ(TiledDispatch::ColdSplitEdge({20, 20, 1}, capacity, true), TiledDispatch::kLaunchFloor);
    EXPECT_EQ(TiledDispatch::ColdSplitEdge({240, 135, 1}, capacity, false), 240u);  // translated: one dispatch

    const GpuChunkCost::WholePass window{135ull * 240, NativeWholePassWindowNs(2'000'000, 16'666'666)};
    GpuChunkCost cold;
    EXPECT_EQ(cold.Edge(2'000'000, 240, 7, &window, launch), 20u);
    EXPECT_EQ(cold.Edge(2'000'000, 240, 7, &window, 3), 7u);      // never below the floor
    EXPECT_EQ(cold.Edge(2'000'000, 240, 7, &window, 999), 240u);  // never above the pass
    EXPECT_EQ(cold.Edge(2'000'000, 240, 7, &window), 7u);         // no launch: the floor, as before

    // Measured cheap (20 us per cold tile, under 2 ms whole): one dispatch from the next plan on.
    GpuChunkCost cheap;
    cheap.Observe(20 * 20, 20 * 20, 20'000);
    EXPECT_EQ(cheap.Edge(2'000'000, 240, 7, &window, launch), 240u);

    // Measured far over the window (row 106 before its fix: about 2.2 s whole): tiles shrink
    // below the launch, bounded by the floor.
    GpuChunkCost heavy;
    heavy.Observe(20 * 20, 20 * 20, 27'200'000);
    const uint32_t edge = heavy.Edge(2'000'000, 240, 7, &window, launch);
    EXPECT_LT(edge, launch);
    EXPECT_GE(edge, 7u);
}

TEST(GpuChunkCost, StripsAndListsGetTheSameWorkPerTile) {
    // A 1080p screen pass: a square tile below the short side is a square.
    EXPECT_EQ(TiledDispatch::TileEdge({240, 135, 1}, 14 * 14), 14u);
    // Above the short side the tile is a full-height strip holding the same workgroups.
    EXPECT_EQ(TiledDispatch::TileEdge({240, 135, 1}, 180 * 180), 240u);
    EXPECT_EQ(TiledDispatch::TileEdge({240, 135, 1}, 150 * 150), 167u);  // 22,500 groups in 135-high strips
    // A list dispatched along one axis (the shadow wave: 32,400 x 1): the rule's edge 14 means
    // 196 groups a tile, not 14 (which cut one 0.3 s pass into 2,700 commands).
    EXPECT_EQ(TiledDispatch::TileEdge({32400, 1, 1}, 14 * 14), 196u);
    EXPECT_EQ(TiledDispatch::TileEdge({32400, 1, 1}, 7 * 7), 49u);          // the floor, in workgroups
    EXPECT_EQ(TiledDispatch::TileEdge({32400, 1, 1}, 240 * 240), 32400u);   // whole stays whole
}

TEST(GpuChunkCost, RefinementStepsUntilTheLaunchLatencyIsMeasured) {
    // Latency unknown: a refinement is at most 4x and at least 2x the tiles just read back.
    EXPECT_EQ(TiledDispatch::RefinedTileGroups(196, 3600, false), 900u);
    EXPECT_EQ(TiledDispatch::RefinedTileGroups(196, 400, false), 196u);
    EXPECT_EQ(TiledDispatch::RefinedTileGroups(300, 400, false), 200u);
    // Coarsening, a first plan and a known latency are not constrained.
    EXPECT_EQ(TiledDispatch::RefinedTileGroups(32400, 400, false), 32400u);
    EXPECT_EQ(TiledDispatch::RefinedTileGroups(196, 0, false), 196u);
    EXPECT_EQ(TiledDispatch::RefinedTileGroups(196, 3600, true), 196u);

    // The shadow wave as measured on ws (RTL scene, 1080p): 81 launch tiles of 400 groups took
    // 4.34 ms each, 166 tiles of 196 groups took 3.0 ms each. Keeping the larger point gives the
    // per-command latency (about 1.7 ms) after one refinement, and the budget follows it.
    GpuChunkCost descending;
    descending.ObserveScale(400, 4'340'000);
    EXPECT_EQ(descending.LaunchLatencyNs(), 0.0);
    descending.ObserveScale(196, 3'000'000);
    EXPECT_GT(descending.LaunchLatencyNs(), 1'500'000.0);
    EXPECT_LT(descending.LaunchLatencyNs(), 1'900'000.0);
    EXPECT_GT(descending.SubmissionBudgetNs(2'000'000), 20'000'000u);
}

// R892.2: the march learns its launch latency as stages do. Its numbers are the RTL scene's at 1080p
// (stock shaders, ws 8060S, fable-rtlrt1 H3): one dispatch 340 ms; 180 tiles of 196 workgroups
// averaged 6.4 ms with the slowest 110 ms.
TEST(GpuChunkCost, MarchKeepsTheOnePassPointWhenItRefines) {
    // Before: a smaller scale replaced the only point, so the march probed edge 14 for ever.
    GpuChunkCost warm;
    warm.Observe(32400, 32400, 340'000'000);
    warm.ObserveScale(32400, 340'000'000);
    EXPECT_FALSE(warm.ScalesMeasured());
    const uint32_t refined = warm.Edge(2'000'000, 240, 7);  // the 2 ms rule refines to about edge 12
    EXPECT_GT(refined, 7u);
    EXPECT_LE(refined, 14u);
    const uint64_t tile = uint64_t{refined} * refined;
    warm.Observe(tile, tile, 110'000'000);
    warm.ObserveScale(tile, 6'400'000.0 * double(tile) / 196.0, 110'000'000);
    ASSERT_TRUE(warm.ScalesMeasured());
    EXPECT_GT(warm.LaunchLatencyNs(), 12'500'000.0);              // 16x is over the cap
    EXPECT_EQ(warm.SubmissionBudgetNs(2'000'000), 200'000'000u);
    EXPECT_GT(warm.Edge(2'000'000, 240, 7), 14u);
}

TEST(GpuChunkCost, MarchProbesUpFromTheFloorThenGrowsByMeasuredSteps) {
    // Cold (R888.1 cache miss): the floor launch, then one probe up gives the pair.
    GpuChunkCost cold;
    EXPECT_EQ(cold.Edge(2'000'000, 240, 7), 7u);
    cold.Observe(49, 49, 86'000'000);
    cold.Observe(49, 49, 2'600'000);
    cold.ObserveScale(49, 2'600'000, 86'000'000);
    EXPECT_EQ(cold.Edge(2'000'000, 240, 7), 14u);
    cold.Observe(196, 196, 110'000'000);
    cold.Observe(196, 196, 6'400'000);
    cold.ObserveScale(196, 6'400'000, 110'000'000);
    ASSERT_TRUE(cold.ScalesMeasured());
    // The slowest tile barely shrinks with its size: that is latency, not throughput.
    EXPECT_GT(cold.LaunchLatencyNs(), 70'000'000.0);
    EXPECT_EQ(cold.SubmissionBudgetNs(2'000'000), 200'000'000u);
    // Growth toward the raised budget is bounded by 4x the largest edge measured.
    const uint32_t step = cold.Edge(2'000'000, 240, 7);
    EXPECT_GT(step, 14u);
    EXPECT_LE(step, 56u);
    // The mean latency alone (6.4 ms tiles against 2.6 ms ones) would keep a 22 ms budget.
    GpuChunkCost meanOnly;
    meanOnly.ObserveScale(49, 2'600'000);
    meanOnly.ObserveScale(196, 6'400'000);
    EXPECT_LT(meanOnly.SubmissionBudgetNs(2'000'000), 30'000'000u);
}

TEST(GpuChunkCost, ScalePairFollowsThePassAndIgnoresNearbyNoise) {
    GpuChunkCost cost;
    cost.ObserveScale(49, 2'600'000, 86'000'000);
    cost.ObserveScale(196, 6'400'000, 110'000'000);
    cost.ObserveScale(3136, 60'000'000, 150'000'000);  // 56x56, >= 2x from 196: 196 becomes the reference
    EXPECT_EQ(cost.CurrentScale().units, 3136u);
    EXPECT_EQ(cost.ReferenceScale().units, 196u);
    cost.ObserveScale(3600, 66'000'000, 160'000'000);  // within 2x of the last: replaces it, keeps 196
    EXPECT_EQ(cost.CurrentScale().units, 3600u);
    EXPECT_EQ(cost.ReferenceScale().units, 196u);
    cost.ObserveScale(3600, 70'000'000, 170'000'000);  // the same scale again: blended
    EXPECT_NEAR(cost.CurrentScale().meanNs, 67'200'000.0, 1.0);
    EXPECT_TRUE(cost.ScalesMeasured());
}

TEST(GpuChunkCost, OneDispatchProjectionCountsTheLatencyOnce) {
    const GpuChunkCost::WholePass window{32400, NativeWholePassWindowNs(2'000'000, 16'666'666)};
    GpuChunkCost cost;
    // 180 tiles of 196 at 6.4 ms sum to 1.15 s; the line through two scales projects one dispatch.
    for (int i = 0; i < 180; ++i) cost.Observe(196, 196, 6'400'000);
    cost.ObserveScale(196, 6'400'000, 6'600'000);
    EXPECT_GT(cost.WholePassNs(32400), 1.0e9);  // the old projection: the sum of tile times
    cost.ObserveScale(784, 9'000'000, 9'500'000);
    const double projected = cost.OneDispatchNs(32400);
    EXPECT_GT(projected, 100'000'000.0);
    EXPECT_LT(projected, 160'000'000.0);
    EXPECT_TRUE(cost.FitsWindow(window));
    // A measured one dispatch is its own projection.
    cost.ObserveScale(32400, 230'000'000);
    EXPECT_DOUBLE_EQ(cost.OneDispatchNs(32400), 230'000'000.0);
}

TEST(GpuChunkCost, WindowHysteresisKeepsAPassNearTheWindowInOneShape) {
    // RTL at 4K after the glyph-walk skip (fable-rtlrt1 r6): about 200 to 280 ms as one dispatch
    // against the 240 ms window, which flipped 1, 1, 700, 1, 60, 60, 1 submissions frame to frame.
    using Shape = GpuChunkCost::WholePass::Shape;
    const uint64_t units = 480ull * 270;
    const uint64_t windowNs = NativeWholePassWindowNs(2'000'000, 16'666'666);
    const auto measuredWhole = [&](double ns) {
        GpuChunkCost cost;
        cost.Observe(units, units, ns);
        cost.ObserveScale(units, ns);
        return cost;
    };
    // One dispatch stays one dispatch until it measures over the window by 25%.
    EXPECT_TRUE(measuredWhole(280e6).FitsWindow({units, windowNs, Shape::Whole}));
    EXPECT_FALSE(measuredWhole(310e6).FitsWindow({units, windowNs, Shape::Whole}));
    const GpuChunkCost::WholePass stays{units, windowNs, Shape::Whole};
    EXPECT_EQ(measuredWhole(280e6).Edge(2'000'000, 480, 7, &stays), 480u);
    const GpuChunkCost::WholePass plain{units, windowNs};
    EXPECT_LT(measuredWhole(280e6).Edge(2'000'000, 480, 7, &plain), 480u);
    // A tiled pass returns only when its projection is under the window by 25%.
    EXPECT_FALSE(measuredWhole(200e6).FitsWindow({units, windowNs, Shape::Tiled}));
    EXPECT_TRUE(measuredWhole(170e6).FitsWindow({units, windowNs, Shape::Tiled}));
    // With no previous shape (a cold launch, or a caller without state): the plain window.
    EXPECT_TRUE(measuredWhole(235e6).FitsWindow({units, windowNs}));
    EXPECT_FALSE(measuredWhole(245e6).FitsWindow({units, windowNs}));
}

TEST(GpuChunkCost, SlowestTileStaysWithinTheOneDispatchAllowance) {
    // RTL at 4K, stock shaders, mean-sized tiles (opus-marchrule1 dev run): 45 tiles of 3,136
    // workgroups had a 214 ms slowest tile; 15 tiles of about 9,600 had 350 to 460 ms, and the shadow
    // wave's slowest crossed the 500 ms guard. On a native device the slowest tile is bounded by the
    // window plus its margin (300 ms with the default budgets).
    const GpuChunkCost::WholePass window{480ull * 270, NativeWholePassWindowNs(2'000'000, 16'666'666)};
    GpuChunkCost cost;
    for (int i = 0; i < 64; ++i) cost.Observe(9600, 9600, 116'000'000);
    cost.ObserveScale(3136, 51'000'000, 214'000'000);
    cost.ObserveScale(9600, 116'000'000, 350'000'000);
    ASSERT_TRUE(cost.ScalesMeasured());
    const uint32_t bounded = cost.Edge(2'000'000, 480, 7, &window);
    const uint32_t unbounded = cost.Edge(2'000'000, 480, 7);
    EXPECT_LT(bounded, unbounded);
    const double slope = (350e6 - 214e6) / (9600.0 - 3136.0);
    EXPECT_LE(cost.LaunchLatencyNs() + slope * double(bounded) * bounded, 300e6);
    EXPECT_GT(bounded, 56u);  // still well above the 45-tile scale it measured at
}

TEST(GpuChunkCost, MeasuredTiledPlanHoldsItsEdgeWithinTheMargin) {
    EXPECT_EQ(TiledDispatch::HeldEdge(108, 113), 108u);  // 9% more area: held
    EXPECT_EQ(TiledDispatch::HeldEdge(108, 100), 108u);  // 14% less area: held
    EXPECT_EQ(TiledDispatch::HeldEdge(108, 125), 125u);  // 34% more: the rule's edge
    EXPECT_EQ(TiledDispatch::HeldEdge(108, 90), 90u);
    EXPECT_EQ(TiledDispatch::HeldEdge(0, 90), 90u);       // no previous plan
}

TEST(GpuChunkCost, PersistedScalesStartWarmWithTheLearnedTile) {
    GpuChunkCost learned;
    learned.Observe(196, 196, 110'000'000);
    learned.Observe(196, 196, 6'400'000);
    learned.ObserveScale(49, 2'600'000, 86'000'000);
    learned.ObserveScale(196, 6'400'000, 110'000'000);
    GpuChunkCost warm;
    warm.Import(learned.AnchorUnits(), learned.UnitNs(), learned.FixedNs(), learned.MeanUnitNs(),
                learned.MeanFixedNs());
    EXPECT_FALSE(warm.ScalesMeasured());
    warm.ImportScales(learned.CurrentScale(), learned.ReferenceScale());
    EXPECT_TRUE(warm.ScalesMeasured());
    EXPECT_EQ(warm.SubmissionBudgetNs(2'000'000), learned.SubmissionBudgetNs(2'000'000));
    EXPECT_EQ(warm.Edge(2'000'000, 240, 7), learned.Edge(2'000'000, 240, 7));
    // A partial or inconsistent record is not a pair.
    GpuChunkCost partial;
    partial.ImportScales({196, 6'400'000, 110'000'000}, {});
    EXPECT_FALSE(partial.ScalesMeasured());
    partial.ImportScales({196, 6'400'000, 110'000'000}, {300, 7'000'000, 120'000'000});
    EXPECT_FALSE(partial.ScalesMeasured());
}

TEST(GpuChunkCost, PersistedMeanLetsAKnownDeviceUntileFromFrameOne) {
    // The previous run ended tiled: one dense tile set a 77 us/unit max, but tiles averaged 3 us/unit.
    // Persisting the mean means the next start projects the whole pass from it.
    const GpuChunkCost::WholePass window{14400, NativeWholePassWindowNs(2'000'000, 16'666'666)};
    GpuChunkCost maxOnly;
    maxOnly.Import(14400, 77'000.0, 770'000.0);
    EXPECT_LT(maxOnly.Edge(2'000'000, 160, 7, &window), 160u);
    GpuChunkCost withMean;
    withMean.Import(14400, 77'000.0, 770'000.0, 3'000.0);
    EXPECT_EQ(withMean.Edge(2'000'000, 160, 7, &window), 160u);
    EXPECT_EQ(withMean.MeanUnitNs(), 3'000.0);
}

TEST(GpuChunkCost, DeviceClassDecidesWhichDevicesUntile) {
    EXPECT_TRUE(GpuDeviceClassIsNative("integrated"));
    EXPECT_TRUE(GpuDeviceClassIsNative("discrete"));
    EXPECT_FALSE(GpuDeviceClassIsNative("translated"));
    EXPECT_FALSE(GpuDeviceClassIsNative("cpu"));
    GpuChunkCost cold;
    const GpuChunkCost::WholePass any{3969, 240'000'000};
    EXPECT_EQ(cold.Edge(2'000'000, 63, 7, &any), 7u);  // uncalibrated stays at the cold floor
}

TEST(QueueTimelineAdmission, NativeFrameWaitsOnceForFinalSignalEvenWithNoCostHistory) {
    QueueTimeline stream = FakeTimeline();
    FrameWaitLedger ledger;
    stream.frameLedger = &ledger;
    SubmitRecord pass;
    pass.commandBuffers.resize(4);
    ASSERT_EQ(stream.WaitForFrame(), VK_SUCCESS);
    for (int i = 0; i < 2; ++i)
        ASSERT_EQ(pass.Submit(CaptureIssue, stream, nullptr, SubmitRecord::Pacing::NativeFrame), VK_SUCCESS);
    EXPECT_EQ(nativeSubmitCalls.size(), 8u);  // cold commands still yield individually
    EXPECT_EQ(fakeWaitCalls, 0);
    stream.predecessor = stream.lastSignaled;
    fakeCounter = stream.predecessor - 1;
    ASSERT_EQ(stream.WaitForFrame(), VK_SUCCESS);
    EXPECT_EQ(fakeWaitedValues, std::vector<uint64_t>{8});
    EXPECT_EQ(stream.completed, stream.lastSignaled);
    EXPECT_TRUE(stream.outstanding.empty());
    EXPECT_TRUE(stream.issuedBatches.empty());
    EXPECT_EQ(ledger.gpuRetireWaitCount, 1u);
    ASSERT_EQ(stream.WaitForFrame(), VK_SUCCESS);
    EXPECT_EQ(fakeWaitCalls, 1);
}

TEST(QueueTimelineAdmission, PredictionCannotAdmitUnfinishedWorkOrDelayReachedWork) {
    auto stream = FakeTimeline();
    const auto past = QueueTimeline::Clock::now() - std::chrono::seconds(1);
    stream.Issued(stream.NextValue(), 500, 300, past);
    stream.Issued(stream.NextValue(), 500, 100, past);
    stream.predecessor = stream.lastSignaled;
    ASSERT_EQ(stream.PredictRetireRawNs(stream.predecessor, QueueTimeline::Clock::now()), 0u);
    EXPECT_EQ(stream.WaitForFrame(), VK_SUCCESS);
    EXPECT_EQ(fakeWaitedValues, std::vector<uint64_t>{2});
    stream.Issued(stream.NextValue(), 100'000'000, 70'000'000);
    stream.predecessor = fakeCounter = stream.lastSignaled;
    EXPECT_EQ(stream.WaitForFrame(), VK_SUCCESS);
    EXPECT_EQ(fakeWaitCalls, 1);
    EXPECT_EQ(stream.completed, 3u);
}

TEST(QueueTimelineAdmission, FailedGateDoesNotRetireAnUnfinishedFrame) {
    auto stream = FakeTimeline();
    stream.Issued(stream.NextValue());
    stream.predecessor = stream.lastSignaled;
    failFakeWait = 1;
    EXPECT_EQ(stream.WaitForFrame(), VK_ERROR_DEVICE_LOST);
    EXPECT_EQ(stream.completed, 0u);
    ASSERT_EQ(stream.outstanding.size(), 1u);
    EXPECT_EQ(stream.outstanding.front(), stream.predecessor);
}

TEST_F(GraphTaskLoweringTest, OwnerSamplesOnceBeforeInputAndAfterSequentialPreparation) {
    for (const char* mode : {"0", "1"}) {
        ScopedEnvironment lowered("VIXEN_GRAPH_LOWERED", mode);
        ScopedEnvironment unpaced("VIXEN_FRAME_PACING", "0");
        NodeTypeRegistry registry;
        ASSERT_TRUE(registry.RegisterNodeType(
            std::make_unique<LoweringNodeType>("Cpu", GraphExecutionKind::Cpu)));
        RenderGraph graph(&registry);
        auto* prepare = dynamic_cast<LoweringNode*>(graph.GetInstance(graph.AddNode("Cpu", "Prepare")));
        auto* input = dynamic_cast<LoweringNode*>(graph.GetInstance(graph.AddNode("Cpu", "Input")));
        ASSERT_NE(prepare, nullptr);
        ASSERT_NE(input, nullptr);
        graph.GetTopology().AddEdge({prepare, 0, input, 0});
        int prepared = 0, sampled = 0, consumed = 0;
        prepare->SetWork([&] { ++prepared; });
        input->SetWork([&] {
            ++consumed;
            EXPECT_EQ(prepared, consumed);
            EXPECT_EQ(sampled, consumed);
        });
        graph.Compile();
        const auto owner = std::this_thread::get_id();
        for (int i = 1; i <= 3; ++i) {
            ASSERT_EQ(graph.RenderFrame(input, [&] {
                EXPECT_EQ(owner, std::this_thread::get_id());
                EXPECT_EQ(prepared, *mode == '0' ? i : i - 1);
                ++sampled;
            }), VK_SUCCESS);
            EXPECT_EQ(consumed, i);
            EXPECT_EQ(sampled, i);
        }
    }
}

TEST(QueueTimelineAdmission, ScheduleReservesMeasuredPreparationAndContraction) {
    using Stream = Vixen::RenderGraph::QueueTimeline;
    using namespace std::chrono_literals;
    Stream stream;
    auto& frames = stream.frames;
    frames.issued = Stream::Clock::now();
    frames.started = frames.issued + 10ms;
    EXPECT_EQ(frames.StartTime(), Stream::Clock::time_point{});
    for (size_t i = 0; i < Stream::kPredictionWarmup; ++i)
        frames.Observe(frames.started + 2ms, frames.issued + 30ms);
    EXPECT_EQ(frames.StartTime(), frames.issued + 28ms);
    frames.Observe(frames.started + 4ms, frames.issued + 24ms);
    EXPECT_EQ(frames.StartTime(), frames.issued + 14ms);
    stream.ResetPredictionHistory();
    EXPECT_EQ(frames.StartTime(), Stream::Clock::time_point{});
}

TEST(QueueTimelineAdmission, JoinedWindowExcludesInProgressAndDisappearingPass) {
    using Stream = Vixen::RenderGraph::QueueTimeline;
    Stream stream;
    const auto now = Stream::Clock::now();
    stream.native = true;
    stream.predecessor = 3;
    stream.Issued(1, 90, 90, now);
    stream.Issued(2, 45, 45, now);
    stream.Issued(3, 10, 10, now);
    for (size_t i = 0; i < Stream::kPredictionWarmup; ++i)
        stream.ObservePredictionError(3, false, 145, 145);
    EXPECT_EQ(stream.PredictRetireNs(3, now), 10u);
    EXPECT_EQ(stream.PredictRetireNs(3, now + std::chrono::nanoseconds(4), now), 6u);
    stream.ObservePredictionError(3, false, 290, 145);
    EXPECT_EQ(stream.PredictRetireNs(3, now), 5u);
    stream.ObservePredictionError(3, false, 160, 80);
    EXPECT_EQ(stream.PredictRetireNs(3, now), 2u);
    stream.issuedBatches.pop_front();
    EXPECT_EQ(stream.PredictRetireNs(3, now), 0u);
}
