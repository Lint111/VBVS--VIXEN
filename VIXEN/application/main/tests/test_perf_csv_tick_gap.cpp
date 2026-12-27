// Offline test (no GPU) for the between-tick columns of perf.csv (sn-tickgap1): the new columns are appended
// after every existing one, and the period equals the timed phases plus the reported untraced_ms.
#include <gtest/gtest.h>

#include "PerfCsvWriter.h"
#include "Core/GPUPerformanceLogger.h"
#include "VulkanDevice.h"
#include "ScopedEnvironment.h"
#include "VulkanApplicationBase.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if UNDERSET_NATIVE_BENCHMARK

namespace {

// Reads the first two lines and closes the stream before returning, so the file can be removed on Windows.
std::vector<std::string> ReadFirstTwoLines(const std::filesystem::path& path) {
    std::vector<std::string> lines;
    std::ifstream in(path);
    std::string line;
    while (lines.size() < 2 && std::getline(in, line)) lines.push_back(line);
    return lines;
}

// A temp file name unique to this process and call, so a file left by an earlier run cannot interfere.
std::filesystem::path UniqueTempCsv() {
    static unsigned counter = 0;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path() /
           ("vixen_perf_csv_tick_gap_" + std::to_string(stamp) + "_" + std::to_string(counter++) + ".csv");
}

// Removes the CSV and the writer's ".windows.csv" sibling when the test ends; never throws.
struct TempCsvCleanup {
    std::filesystem::path path;
    ~TempCsvCleanup() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        std::filesystem::remove(path.string() + ".windows.csv", ignored);
    }
};

std::vector<std::string> Split(const std::string& line) {
    std::vector<std::string> out;
    std::stringstream stream(line);
    std::string cell;
    while (std::getline(stream, cell, ',')) out.push_back(cell);
    return out;
}

// The header as it stood before sn-tickgap1, with no per-pass columns: positions 1..43 must never move.
const char* const kOldColumns[] = {
    "scene_leg", "frame", "cpu_frame_time_ms", "steady_state_fps", "boot_bytes_uploaded",
    "steady_state_bytes_uploaded", "whole_frame_gpu_span_ms", "wholesale_desired_mask",
    "wholesale_ready_mask", "wholesale_generation", "allocated_capacity_bytes",
    "populated_shader_readable_bytes", "reusable_populated_bytes", "boot_bytes_uploaded_ledger",
    "steady_state_bytes_uploaded_ledger", "whole_buffer_upload_bytes", "channel_pool_populated_bytes",
    "brick_lookup_populated_bytes", "mip_pool_populated_bytes", "tier_ref_populated_bytes",
    "occupancy_grid_populated_bytes", "resident_signature_fnv64", "gpu_wait_ms", "pace_wait_ms",
    "gpu_bound_share", "window_count", "window_predicted_ms", "window_actual_ms", "window_error_p95_ms",
    "window_error_p50_relative", "window_error_p95_relative", "window_error_p50_ms",
    "window_violation_count", "window_violation_ms", "window_unused_ms", "window_utilisation",
    "mapped_buffer_accesses", "mapped_buffer_bytes", "descriptor_updates", "command_recordings",
    "queue_submits", "gpu_retire_waits", "frame_pace_waits"};
constexpr size_t kOldColumnCount = sizeof(kOldColumns) / sizeof(kOldColumns[0]);

const char* const kNewColumns[] = {"tick_pre_ms",        "tick_update_ms",   "tick_render_ms", "tick_post_head_ms",
                                   "post_tail_prev_ms",  "between_ticks_ms", "frame_timer_ms", "untraced_ms"};
constexpr size_t kNewColumnCount = sizeof(kNewColumns) / sizeof(kNewColumns[0]);

// Appended by sn-recipecount1 after untraced_ms: the scene input hash, then the sub-pixel jitter that tells a
// scene-static frame from a fully static one. Keep their original positions.
const char* const kRecipeCountColumns[] = {"frame_input_hash", "jitter_x_px", "jitter_y_px"};
constexpr size_t kRecipeCountColumnCount = sizeof(kRecipeCountColumns) / sizeof(kRecipeCountColumns[0]);

TEST(PerfCsvTickGap, NewColumnsAreAppendedAndPeriodAddsUp) {
    const auto path = UniqueTempCsv();
    TempCsvCleanup cleanup{path};  // declared first: runs after every stream below is closed
    {
        Vixen::Core::Env::ScopedEnvironment perfCsv("VIXEN_PERF_CSV", path.string().c_str());
        PerfCsvWriter writer;
        ASSERT_TRUE(writer.IsEnabled());
        PerfCsvWriter::WindowMetrics window;
        window.paceWaitMs = 3.5;
        PerfCsvWriter::TickGapMs gap;
        gap.preTick = 0.5;
        gap.update = 2.0;
        gap.render = 12.0;  // holds the 3.5 ms pace wait
        gap.postHead = 1.5;
        gap.postTailPrev = 4.0;
        gap.betweenTicks = 30.0;
        gap.frameTimer = 6.0;  // part of betweenTicks
        PerfCsvWriter::FrameCounters counters;
        counters.frameInputHash = 0x0123456789abcdefull;
        counters.jitterXPx = -0.25f;
        counters.jitterYPx = 0.5f;
        writer.RecordFrame(0, 9, 61.5, {}, 0, 0, window, {}, counters, gap);
        writer.Flush();
    }

    const auto lines = ReadFirstTwoLines(path);
    ASSERT_EQ(lines.size(), 2u);
    const auto header = Split(lines[0]);
    const auto row = Split(lines[1]);
    ASSERT_EQ(header.size(), kOldColumnCount + kNewColumnCount + kRecipeCountColumnCount + 2);
    ASSERT_EQ(row.size(), header.size());

    for (size_t i = 0; i < kOldColumnCount; ++i) EXPECT_EQ(header[i], kOldColumns[i]) << "column " << (i + 1);
    for (size_t i = 0; i < kNewColumnCount; ++i) {
        EXPECT_EQ(header[kOldColumnCount + i], kNewColumns[i]) << "appended column " << (kOldColumnCount + i + 1);
    }
    for (size_t i = 0; i < kRecipeCountColumnCount; ++i) {
        const size_t position = kOldColumnCount + kNewColumnCount + i;
        EXPECT_EQ(header[position], kRecipeCountColumns[i]) << "appended column " << (position + 1);
    }
    // The three recipe cells carry the values in the pinned order (hash exact, jitter exact in binary).
    const size_t hashAt = kOldColumnCount + kNewColumnCount;
    EXPECT_EQ(std::stoull(row[hashAt]), 0x0123456789abcdefull);
    EXPECT_EQ(std::stod(row[hashAt + 1]), -0.25);
    EXPECT_EQ(std::stod(row[hashAt + 2]), 0.5);

    const auto cell = [&](const char* name) {
        for (size_t i = 0; i < header.size(); ++i) {
            if (header[i] == name) return std::stod(row[i]);
        }
        ADD_FAILURE() << "missing column " << name;
        return 0.0;
    };
    const double period = cell("cpu_frame_time_ms");
    const double pace = cell("pace_wait_ms");
    const double timed = cell("tick_pre_ms") + cell("tick_update_ms") + (cell("tick_render_ms") - pace) + pace +
                         cell("tick_post_head_ms") + cell("post_tail_prev_ms") + cell("between_ticks_ms");
    EXPECT_NEAR(period - timed, cell("untraced_ms"), 1e-6);
    EXPECT_NEAR(cell("untraced_ms"), 61.5 - 50.0, 1e-6);
    EXPECT_NEAR(cell("frame_timer_ms"), 6.0, 1e-9);  // reported, but not summed a second time
}


TEST(PerfCsvTickGap, MissingTraceKeepsCpuFrameAndDoesNotShiftLaterPasses) {
    const auto path = UniqueTempCsv();
    TempCsvCleanup cleanup{path};
    {
        Vixen::Core::Env::ScopedEnvironment perfCsv("VIXEN_PERF_CSV", path.string().c_str());
        PerfCsvWriter writer;
        writer.RecordFrame(0, 9, 13.25, {{"march"}, {"shadow"}}, 0, 0, {}, {}, {}, {});
        writer.RecordFrame(41, 12, 18.5, {{"shadow"}}, 0, 0, {}, {}, {}, {});
        writer.Flush();
    }
    std::ifstream stream(path);
    std::string line;
    ASSERT_TRUE(std::getline(stream, line));
    const auto header = Split(line);
    for (const auto frame : {0, 41}) {
        ASSERT_TRUE(std::getline(stream, line));
        const auto row = Split(line);
        ASSERT_EQ(row.size(), header.size());
        auto cell = [&](std::string name) {
            return row.at(std::find(header.begin(), header.end(), name) - header.begin());
        };
        EXPECT_EQ(cell("frame"), std::to_string(frame));
        EXPECT_EQ(cell("generation"), frame == 0 ? "9" : "12");
        EXPECT_EQ(cell("cpu_frame_time_ms"), frame == 0 ? "13.25" : "18.5");
        EXPECT_TRUE(cell("march_ms").empty());
        EXPECT_TRUE(cell("shadow_ms").empty());
        EXPECT_TRUE(cell("whole_frame_gpu_span_ms").empty());
        EXPECT_EQ(cell("gpu_valid"), "0");
    }
}

TEST(PerfCsvTickGap, RetiredPassValuesFollowNamesThroughSlotReuseAndReordering) {
    using namespace Vixen::RenderGraph;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    Vixen::Vulkan::Resources::VulkanDevice device(&physical);
    auto manager = std::make_shared<GPUQueryManager>(&device, 1, 2);
    manager->SetPoolReaderForTesting([](uint32_t) { return true; });
    manager->SetSlotReaderForTesting([](auto, auto slot, auto& start, auto& end, auto& ns) {
        start = 100;
        ns = 1'000'000 * (slot + 1);
        end = start + ns;
    });
    auto record = [&](GPUPerformanceLogger& logger) {
        const auto slot = logger.GetQuerySlot();
        manager->BeginFrame(VK_NULL_HANDLE, 0, slot);
        manager->WriteTimestamp(VK_NULL_HANDLE, 0, slot, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
        manager->WriteTimestamp(VK_NULL_HANDLE, 0, slot, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    };
    const auto path = UniqueTempCsv();
    TempCsvCleanup cleanup{path};
    Vixen::Core::Env::ScopedEnvironment perfCsv("VIXEN_PERF_CSV", path.string().c_str());
    PerfCsvWriter writer;
    GPUPerformanceLogger march("march", manager);
    {
        GPUPerformanceLogger shadow("shadow", manager);
        manager->SetTraceFrame(10, 7);
        record(march);
        record(shadow);
        ASSERT_TRUE(manager->CollectFrameResults(0));
        writer.RecordFrame(10, 7, 15, {{"march", &march}, {"shadow", &shadow}}, 0, 0, {}, {}, {}, {});
    }
    GPUPerformanceLogger next("shadow", manager);
    manager->SetTraceFrame(11, 8);
    record(next);
    ASSERT_TRUE(manager->CollectFrameResults(0));
    writer.RecordFrame(11, 8, 16, {{"shadow", &next}, {"march", &march}}, 0, 0, {}, {}, {}, {});
    writer.Flush();
    std::ifstream stream(path);
    std::string line;
    ASSERT_TRUE(std::getline(stream, line));
    const auto header = Split(line);
    for (const auto frame : {10, 11}) {
        ASSERT_TRUE(std::getline(stream, line));
        const auto row = Split(line);
        ASSERT_EQ(row.size(), header.size());
        auto cell = [&](std::string name) {
            return row.at(std::find(header.begin(), header.end(), name) - header.begin());
        };
        EXPECT_EQ(cell("frame"), std::to_string(frame));
        EXPECT_EQ(cell("march_ms"), frame == 10 ? "1" : "");
        EXPECT_EQ(cell("march_slot"), frame == 10 ? "0" : "");
        EXPECT_EQ(cell("shadow_ms"), "2");
        EXPECT_EQ(cell("shadow_slot"), "1");
    }
}

// The loop itself must time the gap between two ticks, not just the ticks.
class SleepingApp : public VulkanApplicationBase {
public:
    void Prepare() override {}
    void Update() override {}
    bool Render() override {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        return true;
    }
    using VulkanApplicationBase::Tick;
};

TEST(PerfCsvTickGap, TickLoopMeasuresTheGapBetweenTicks) {
    SleepingApp app;
    app.Tick();
    EXPECT_EQ(app.TickPhases().betweenTicks, 0u) << "no previous tick to measure a gap from";
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    app.Tick();
    const TickPhaseNs& phases = app.TickPhases();
    EXPECT_GE(phases.betweenTicks, 25'000'000u);
    EXPECT_LT(phases.betweenTicks, 1'000'000'000u);  // only catches a unit error; the lower bounds are the assertions
    EXPECT_GE(phases.render, 15'000'000u);
    EXPECT_LT(phases.preTick + phases.update, 100'000'000u);  // likewise: unit-error guard, not a timing claim
}

}  // namespace

#else

TEST(PerfCsvTickGap, RequiresNativeBenchmarkBuild) { GTEST_SKIP() << "perf CSV is a benchmark-build feature"; }

#endif
