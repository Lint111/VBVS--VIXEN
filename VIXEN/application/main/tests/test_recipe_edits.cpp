#include "RecipeEdits.h"
#include <gtest/gtest.h>

namespace {
using Registry = Vixen::SVO::RecipeRegistry;
using Op = Vixen::SVO::Recipe::SdfOpCode;

Registry::RecipeEntry Row(float radius, unsigned callee = 0) {
    Registry::RecipeEntry row{};
    auto& instruction = row.bytecode.emplace_back();
    instruction.opCode = static_cast<uint8_t>(callee ? Op::InvokeRecipe : Op::Sphere);
    instruction.data[0] = static_cast<float>(callee);
    instruction.data[3] = radius;
    return row;
}

void CheckIsolation(bool analysis) {
    Registry live;
    RecipeEdits edits;
    for (unsigned id : {1,2,3})
        ASSERT_EQ(live.Register(id, Row(1, id == 3 ? 1 : 0)), Registry::RegisterResult::Ok);
    auto edit = [&](unsigned id, float radius, unsigned callee = 0) {
        ASSERT_EQ(edits.Submit(live, id, Row(radius, callee), true), Registry::RegisterResult::Ok);
    };
    int attempts = 0;
    auto publish = [&] {
        auto batch = edits.Begin(live);
        if (!batch.registry) return false;
        for (auto id : batch.ids) {
            auto row = *batch.registry->Get(id);
            if (id == 1) {
                ++attempts;
                if (analysis && row.bytecode.front().data[3] == 2) {
                    edits.Reject("analysis");
                    return false;
                }
            }
            row.boundRadius = 42;
            EXPECT_EQ(batch.registry->Replace(id,row), Registry::RegisterResult::Ok);
        }
        if (!analysis && batch.registry->Get(1)->bytecode.front().data[3] == 2) {
            edits.Reject("compile");
            return false;
        }
        edits.Accept(live, std::move(*batch.registry));
        return true;
    };
    edit(1,2);
    EXPECT_FALSE(publish());
    edit(2,3);
    EXPECT_TRUE(publish());
    EXPECT_EQ(live.Get(1)->bytecode.front().data[3],1);
    EXPECT_EQ(live.Get(2)->bytecode.front().data[3],3);
    EXPECT_EQ(live.Get(2)->boundRadius,42);
    EXPECT_EQ(edits.Error(1), analysis ? "analysis" : "compile");
    edit(3,4,1);
    EXPECT_FALSE(publish());
    EXPECT_EQ(live.Get(3)->bytecode.front().data[3],1);
    EXPECT_EQ(attempts,1);
    edit(1,5);
    EXPECT_TRUE(publish());
    EXPECT_EQ(live.Get(1)->bytecode.front().data[3],5);
    EXPECT_EQ(live.Get(3)->bytecode.front().data[3],4);
    EXPECT_EQ(live.Get(3)->boundRadius,42);
    EXPECT_TRUE(edits.Error(1).empty());
    EXPECT_TRUE(edits.Error(3).empty());
}
TEST(RecipeEdits, AnalysisFailureIsLocal) { CheckIsolation(true); }
TEST(RecipeEdits, CompileFailureIsLocal) { CheckIsolation(false); }
}

TEST(RecipeEdits, CoalescedFailureIsolatesNewRowsAndRetriesCallersThroughUnchangedRows) {
    Registry live;
    RecipeEdits edits;
    constexpr auto ok = Registry::RegisterResult::Ok;
    ASSERT_EQ(live.Register(1, Row(1)), ok);
    ASSERT_EQ(live.Register(2, Row(1,1)), ok);
    ASSERT_EQ(live.Register(3, Row(1,2)), ok);
    ASSERT_EQ(edits.Submit(live,3,Row(2,2),true), ok);
    ASSERT_EQ(edits.Submit(live,4,Row(3),false), ok);
    ASSERT_EQ(edits.Begin(live).ids.size(), 2u);
    edits.Reject("reader");
    ASSERT_EQ(edits.Begin(live).ids, std::vector<uint32_t>{3});
    edits.Reject("reader");
    auto good = edits.Begin(live);
    ASSERT_EQ(good.ids, std::vector<uint32_t>{4});
    EXPECT_EQ(good.registry->Get(3)->bytecode.front().data[3],1);
    edits.Accept(live, std::move(*good.registry));
    EXPECT_EQ(edits.Error(3),"reader");
    ASSERT_EQ(edits.Submit(live,1,Row(4),true), ok);
    auto retry = edits.Begin(live);
    EXPECT_EQ(retry.ids, (std::vector<uint32_t>{1,3}));
    EXPECT_EQ(retry.registry->Get(3)->bytecode.front().data[3],2);
    ASSERT_NE(retry.registry->Get(4),nullptr);
}
