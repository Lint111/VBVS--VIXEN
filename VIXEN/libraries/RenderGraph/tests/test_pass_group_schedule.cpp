// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
#include <gtest/gtest.h>
#include <cstdlib>
#include <string>
#include "Core/PassGroupSchedule.h"
#include "Data/PassStep.h"

using namespace Vixen::RenderGraph;

// BuildScheduleFromTimelines only pointer-compares Resource*, never dereferences it,
// so sentinel pointers are valid test fixtures.
static const Resource* kBufA = reinterpret_cast<const Resource*>(0x1);
static const Resource* kBufB = reinterpret_cast<const Resource*>(0x2);

static ComputePassStep Comp(std::vector<PassResourceAccess> a) {
    ComputePassStep s; s.accesses = std::move(a); return s;
}

TEST(PassGroupSchedule, ComputeWriteThenComputeReadEmitsOneBufferBarrier) {
    std::vector<PassStep> passes = {
        Comp({{kBufA, AccessKind::ComputeStorageWrite, false}}),
        Comp({{kBufA, AccessKind::ComputeStorageRead,  false}}),
    };
    FrameSyncSchedule s = BuildPassGroupSchedule(passes);
    ASSERT_TRUE(s.valid);
    ASSERT_EQ(s.groups.size(), 2u);
    EXPECT_TRUE(s.groups[0].entryBarriers.empty());
    ASSERT_EQ(s.groups[1].entryBarriers.size(), 1u);
    EXPECT_EQ(s.groups[1].entryBarriers[0].src.access, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    EXPECT_EQ(s.groups[1].entryBarriers[0].dst.access, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    EXPECT_FALSE(s.groups[1].entryBarriers[0].isImage);
}

TEST(PassGroupSchedule, ComputeToFragmentReadAcrossRenderStep) {
    RenderPassStep r; r.accesses = {{kBufA, AccessKind::FragmentStorageRead, false}};
    std::vector<PassStep> passes = {
        Comp({{kBufA, AccessKind::ComputeStorageWrite, false}}),
        r,
    };
    FrameSyncSchedule s = BuildPassGroupSchedule(passes);
    ASSERT_EQ(s.groups.size(), 2u);
    ASSERT_EQ(s.groups[1].entryBarriers.size(), 1u);
    EXPECT_EQ(s.groups[1].entryBarriers[0].dst.stage, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
}

TEST(PassGroupSchedule, IndependentResourcesNoBarrier) {
    std::vector<PassStep> passes = {
        Comp({{kBufA, AccessKind::ComputeStorageWrite, false}}),
        Comp({{kBufB, AccessKind::ComputeStorageWrite, false}}),
    };
    FrameSyncSchedule s = BuildPassGroupSchedule(passes);
    ASSERT_EQ(s.groups.size(), 2u);
    EXPECT_TRUE(s.groups[1].entryBarriers.empty());
}

// ---------------------------------------------------------------------------
// Surface-Shell ESVO cache — the double-buffer no-false-edge guarantee.
//
// Models the exact live scenario: the ray-march RENDER reads the CURRENT shell
// slot N (shellData[0], grid remap lookup[0]); the ShellRevalidate COMPUTE writes
// the NEXT slot N+1 (shellData[1]) while READING the shared full-interior SOURCE
// pool. Because slot N and slot N+1 are DISTINCT Resource objects, and the render
// never touches the source pool (it reads only the compact shell), there is ZERO
// barrier between the render pass and the revalidate pass — they schedule
// concurrently (no false hazard edge). This is the parallelism claim, proven.
// ---------------------------------------------------------------------------
TEST(PassGroupSchedule, ShellDoubleBufferRenderAndRevalidateNoBarrier) {
    static const Resource* kShellSlotN   = reinterpret_cast<const Resource*>(0x10); // read by render
    static const Resource* kShellLookupN = reinterpret_cast<const Resource*>(0x11); // read by render
    static const Resource* kShellSlotN1  = reinterpret_cast<const Resource*>(0x20); // written by revalidate
    static const Resource* kSourcePool   = reinterpret_cast<const Resource*>(0x30); // read by revalidate only

    RenderPassStep render;
    render.accesses = {
        { kShellSlotN,   AccessKind::ComputeStorageRead, false },
        { kShellLookupN, AccessKind::ComputeStorageRead, false },
    };
    ComputePassStep revalidate = Comp({
        { kSourcePool,  AccessKind::ComputeStorageRead,  false },
        { kShellSlotN1, AccessKind::ComputeStorageWrite, false },
    });

    // Order render-first then revalidate (as the live frame would record them).
    std::vector<PassStep> passes = { render, revalidate };
    FrameSyncSchedule s = BuildPassGroupSchedule(passes);
    ASSERT_TRUE(s.valid);
    ASSERT_EQ(s.groups.size(), 2u);

    // The revalidate group (index 1) must have NO entry barrier: it shares no
    // resource with the render (render's slot-N buffers are distinct objects from
    // the revalidate's slot-N+1 write and its source read).
    EXPECT_TRUE(s.groups[1].entryBarriers.empty())
        << "false barrier between render (slot N) and revalidate (slot N+1); "
           "double-buffer parallelism broken";
    EXPECT_TRUE(s.groups[0].entryBarriers.empty());

    // Reverse order (revalidate first) must ALSO produce zero barriers — the
    // guarantee is order-independent because the resource sets are disjoint.
    std::vector<PassStep> reversed = { revalidate, render };
    FrameSyncSchedule s2 = BuildPassGroupSchedule(reversed);
    ASSERT_EQ(s2.groups.size(), 2u);
    EXPECT_TRUE(s2.groups[1].entryBarriers.empty());
}

TEST(PassGroupSchedule, IndependentBranchesShareWavesAndMergeEntryBarriers) {
    using enum AccessKind;
    const auto waves = BuildPassWaves({
        Comp({{kBufA, ComputeStorageWrite}}), Comp({{kBufA, ComputeStorageRead}}),
        Comp({{kBufB, ComputeStorageWrite}}), Comp({{kBufB, ComputeStorageRead}}),
        Comp({{kBufA, ComputeStorageWrite}, {kBufB, ComputeStorageReadWrite}})});
    ASSERT_EQ(waves.size(), 3u);
    EXPECT_EQ(waves[0].passes, (std::vector<uint32_t>{0, 2}));
    EXPECT_EQ(waves[1].passes, (std::vector<uint32_t>{1, 3}));
    EXPECT_EQ(waves[2].passes, (std::vector<uint32_t>{4}));
    EXPECT_TRUE(waves[0].barriers.empty());
    EXPECT_EQ(waves[1].barriers.size(), 2u);
    EXPECT_EQ(waves[2].barriers.size(), 2u);
}

TEST(PassGroupSchedule, NeverCrossAnOpaqueRenderOrImageBoundary) {
    using enum AccessKind;
    const std::vector<PassStep> boundaries{Comp({}), Comp({{nullptr, ComputeStorageRead}}),
        Comp({{kBufA, None}}), Comp({{kBufA, ComputeStorageRead, true}}), RenderPassStep{}};
    for (const auto& barrier : boundaries) {
        const auto waves = BuildPassWaves({Comp({{kBufB, ComputeStorageRead}}), barrier,
                                           Comp({{kBufB, ComputeStorageRead}})});
        ASSERT_EQ(waves.size(), 3u);
        for (uint32_t i = 0; i < 3; ++i)
            EXPECT_EQ(waves[i].passes, std::vector<uint32_t>{i});
    }
}

TEST(PassGroupSchedule, RejectsMixedResourceClasses) {
    EXPECT_THROW((void)BuildPassWaves({Comp({{kBufA, AccessKind::ComputeStorageRead, true}}),
        Comp({{kBufA, AccessKind::ComputeStorageRead, false}})}), std::invalid_argument);
}

// ---------------------------------------------------------------------------
// R2: waves are opt-in (VIXEN_PASS_WAVES). The default path records as base did.
// ---------------------------------------------------------------------------
namespace {
struct ScopedPassWavesEnv {
    explicit ScopedPassWavesEnv(const char* value) {
        const char* old = std::getenv("VIXEN_PASS_WAVES");
        if (old) { had = true; saved = old; }
        if (value) setenv("VIXEN_PASS_WAVES", value, 1); else unsetenv("VIXEN_PASS_WAVES");
    }
    ~ScopedPassWavesEnv() {
        if (had) setenv("VIXEN_PASS_WAVES", saved.c_str(), 1); else unsetenv("VIXEN_PASS_WAVES");
    }
    bool had = false;
    std::string saved;
};

std::vector<PassStep> IndependentBranches() {
    using enum AccessKind;
    return {Comp({{kBufA, ComputeStorageWrite}}), Comp({{kBufA, ComputeStorageRead}}),
            Comp({{kBufB, ComputeStorageWrite}}), Comp({{kBufB, ComputeStorageRead}})};
}
} // namespace

TEST(PassRecordingPlan, DefaultKeepsBasePassOrderAndBarriers) {
    for (const char* value : {static_cast<const char*>(nullptr), "0", ""}) {
        ScopedPassWavesEnv env(value);
        const auto passes = IndependentBranches();
        const auto plan = BuildPassRecordingPlan(passes);
        EXPECT_FALSE(plan.useWaves) << (value ? value : "<unset>");
        EXPECT_TRUE(plan.waves.empty());
        const auto base = BuildPassGroupSchedule(passes);
        ASSERT_EQ(plan.schedule.groups.size(), base.groups.size());
        // Base order: group i is pass i, barrier at the consumer of each hazard.
        for (uint32_t i = 0; i < passes.size(); ++i) {
            EXPECT_EQ(plan.schedule.groups[i].groupId, i);
            EXPECT_EQ(plan.schedule.groups[i].entryBarriers.size(), base.groups[i].entryBarriers.size());
        }
        EXPECT_EQ(plan.schedule.groups[1].entryBarriers.size(), 1u);
        EXPECT_EQ(plan.schedule.groups[2].entryBarriers.size(), 0u);
        EXPECT_EQ(plan.schedule.groups[3].entryBarriers.size(), 1u);
    }
}

TEST(PassRecordingPlan, FlagOnUsesWaves) {
    ScopedPassWavesEnv env("1");
    const auto plan = BuildPassRecordingPlan(IndependentBranches());
    EXPECT_TRUE(plan.useWaves);
    ASSERT_EQ(plan.waves.size(), 2u);
    EXPECT_EQ(plan.waves[0].passes, (std::vector<uint32_t>{0, 2}));
    EXPECT_EQ(plan.waves[1].passes, (std::vector<uint32_t>{1, 3}));
    EXPECT_TRUE(plan.schedule.groups.empty());
}
