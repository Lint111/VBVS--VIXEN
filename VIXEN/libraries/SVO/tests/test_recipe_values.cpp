#include "Recipe/RecipeValues.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using Vixen::SVO::RecipeValueRange;
using Vixen::SVO::RecipeValues;

namespace {

constexpr uint32_t kSlots = 4;

// Recipe 5 reads two values, recipe 7 reads eight, recipe 9 reads none.
RecipeValues WithRecipes() {
    RecipeValues values(kSlots);
    EXPECT_FALSE(values.SetRecipe(7u, 8u, std::vector<float>{70, 71, 72, 73, 74, 75, 76, 77}));
    EXPECT_FALSE(values.SetRecipe(5u, 2u, std::vector<float>{50, 51}));
    EXPECT_FALSE(values.SetRecipe(9u, 0u, {}));
    return values;
}

std::vector<float> Read(const RecipeValues& values, uint32_t start, uint32_t count) {
    const auto all = values.Values();
    EXPECT_LE(start + count, all.size());
    return {all.begin() + start, all.begin() + start + count};
}

std::vector<float> Numbers(uint32_t count, float first = 0.0f) {
    std::vector<float> numbers(count);
    for (uint32_t i = 0; i < count; ++i) numbers[i] = first + static_cast<float>(i);
    return numbers;
}

// Copies of the list as each ring slot holds it, fed only with what TakeDirty names.
struct Slots {
    std::vector<std::vector<float>> data = std::vector<std::vector<float>>(kSlots);
    uint32_t Upload(RecipeValues& values, uint32_t slot) {
        uint32_t written = 0;
        data[slot].resize(std::max(data[slot].size(), values.Values().size()), -1.0f);
        for (const auto& [first, end] : values.TakeDirty(slot)) {
            std::copy(values.Values().begin() + first, values.Values().begin() + end, data[slot].begin() + first);
            written += end - first;
        }
        return written;
    }
    bool Holds(const RecipeValues& values, uint32_t slot) const {
        return std::equal(values.Values().begin(), values.Values().end(), data[slot].begin());
    }
};

}  // namespace

TEST(RecipeValues, ABodyReadsItsOwnValuesPastTheSixth) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(16), 2u);
    EXPECT_EQ(Read(values, values.Bind(0u, 7u, {0u, 8u}), 8u), Numbers(8));
    EXPECT_EQ(Read(values, values.Bind(1u, 7u, {8u, 8u}), 8u), Numbers(8, 8.0f));
    EXPECT_EQ(values.FaultyBodies(), 0u);
}

TEST(RecipeValues, NoValuesMeansDefaultsAndIsNoFault) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(3), 3u);
    EXPECT_EQ(Read(values, values.Bind(0u, 7u, {}), 8u), Numbers(8, 70.0f));
    EXPECT_EQ(Read(values, values.Bind(1u, 5u, {}), 2u), Numbers(2, 50.0f));
    values.Bind(2u, 9u, {});
    EXPECT_EQ(values.FaultyBodies(), 0u);
    EXPECT_TRUE(values.Faults().empty());
}

TEST(RecipeValues, AFaultyBodyAmongGoodOnesShowsDefaultsAndChangesNoOther) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(18), 3u);
    EXPECT_EQ(Read(values, values.Bind(0u, 7u, {0u, 8u}), 8u), Numbers(8));
    EXPECT_EQ(Read(values, values.Bind(1u, 7u, {12u, 8u}), 8u), Numbers(8, 70.0f)) << "ends past the list";
    EXPECT_EQ(Read(values, values.Bind(2u, 7u, {8u, 8u}), 8u), Numbers(8, 8.0f));
    EXPECT_EQ(values.FaultyBodies(), 1u);
    ASSERT_EQ(values.Faults().size(), 1u);
    const auto fault = values.Faults()[0];
    EXPECT_EQ(fault.recipeId, 7u);
    EXPECT_EQ(fault.firstBody, 1u);
    EXPECT_EQ(fault.needed, 8u);
    EXPECT_EQ(fault.range.first, 12u);
    EXPECT_EQ(fault.listSize, 18u);
    EXPECT_NE(fault.Text().find("recipe 7"), std::string::npos) << fault.Text();
}

TEST(RecipeValues, ARangeWhoseEndOverflowsIsOutsideTheList) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(8), 1u);
    EXPECT_EQ(Read(values, values.Bind(0u, 7u, {0xFFFFFFFCu, 8u}), 8u), Numbers(8, 70.0f));
    EXPECT_EQ(values.FaultyBodies(), 1u);
}

TEST(RecipeValues, TooFewValuesAreFilledFromTheDefaultsNotFromTheNeighbour) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(16), 1u);
    const std::vector<float> expected{0, 1, 2, 73, 74, 75, 76, 77};
    EXPECT_EQ(Read(values, values.Bind(0u, 7u, {0u, 3u}), 8u), expected);
    EXPECT_EQ(values.FaultyBodies(), 1u);
}

TEST(RecipeValues, FaultsAreReportedOncePerRecipeWithTheNumberOfBodies) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(4), 5u);
    for (uint32_t body = 0; body < 3u; ++body) values.Bind(body, 7u, {0u, 4u});
    values.Bind(3u, 5u, {4u, 2u});
    values.Bind(4u, 123u, {});
    EXPECT_EQ(values.FaultyBodies(), 5u);
    const auto faults = values.Faults();
    ASSERT_EQ(faults.size(), 3u);
    EXPECT_EQ(faults[0].bodies, 3u);
    EXPECT_EQ(faults[1].recipeId, 5u);
    EXPECT_TRUE(faults[2].unknownRecipe);
}

TEST(RecipeValues, ARecipeWithTooFewDefaultsIsRefusedAndKeepsItsOldOnes) {
    RecipeValues values = WithRecipes();
    const auto refused = values.SetRecipe(7u, 9u, Numbers(8));
    ASSERT_TRUE(refused.has_value());
    EXPECT_NE(refused->find("recipe 7"), std::string::npos) << *refused;
    values.Submit({}, 1u);
    EXPECT_EQ(Read(values, values.Bind(0u, 7u, {}), 8u), Numbers(8, 70.0f));
}

TEST(RecipeValues, OneChangedValueUploadsOneValueIntoEveryRingSlot) {
    RecipeValues values = WithRecipes();
    Slots slots;
    values.Submit(Numbers(16), 2u);
    const uint32_t start = values.Bind(0u, 7u, {0u, 8u});
    values.Bind(1u, 7u, {8u, 8u});
    for (uint32_t slot = 0; slot < kSlots; ++slot) slots.Upload(values, slot);
    ASSERT_TRUE(values.Update(7u, std::vector<float>{99.0f}));
    EXPECT_EQ(Read(values, start, 8u)[7], 99.0f);
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        EXPECT_EQ(slots.Upload(values, slot), 1u) << "slot " << slot;
        EXPECT_TRUE(slots.Holds(values, slot)) << "slot " << slot;
    }
}

TEST(RecipeValues, AChangeReachesAPartlyFilledBodyInEveryRingSlot) {
    RecipeValues values = WithRecipes();
    Slots slots;
    values.Submit(Numbers(16), 1u);
    const uint32_t start = values.Bind(0u, 7u, {4u, 3u});
    for (uint32_t slot = 0; slot < kSlots; ++slot) slots.Upload(values, slot);
    // Covers index 3 to 8; the body names 4 to 6.
    ASSERT_TRUE(values.Update(3u, Numbers(6, 100.0f)));
    const std::vector<float> expected{101, 102, 103, 73, 74, 75, 76, 77};
    EXPECT_EQ(Read(values, start, 8u), expected);
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        slots.Upload(values, slot);
        EXPECT_TRUE(slots.Holds(values, slot)) << "slot " << slot;
    }
}

TEST(RecipeValues, AChangeOutsideTheListIsRefusedAndChangesNothing) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(8), 0u);
    const std::vector<float> before(values.Values().begin(), values.Values().end());
    for (uint32_t slot = 0; slot < kSlots; ++slot) values.TakeDirty(slot);
    EXPECT_FALSE(values.Update(7u, Numbers(2, 100.0f)));
    EXPECT_FALSE(values.Update(0xFFFFFFFFu, Numbers(2, 100.0f)));
    EXPECT_TRUE(std::equal(before.begin(), before.end(), values.Values().begin(), values.Values().end()));
    EXPECT_TRUE(values.TakeDirty(0u).empty());
}

TEST(RecipeValues, BodiesMayShareARangeWholeOrPartlyFilled) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(8), 4u);
    EXPECT_EQ(values.Bind(0u, 7u, {0u, 8u}), values.Bind(1u, 7u, {0u, 8u}));
    const size_t before = values.Values().size();
    EXPECT_EQ(values.Bind(2u, 7u, {0u, 3u}), values.Bind(3u, 7u, {0u, 3u}));
    EXPECT_EQ(values.Values().size(), before + 8u) << "one block for both";
}

TEST(RecipeValues, ReorderedAndEditedRowsKeepTheirOwnValues) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(19), 3u);
    struct Row { uint32_t recipe; RecipeValueRange range; std::vector<float> want; };
    std::vector<Row> rows{{7u, {0u, 8u}, Numbers(8)},
                          {7u, {16u, 3u}, {16, 17, 18, 73, 74, 75, 76, 77}},
                          {5u, {8u, 2u}, Numbers(2, 8.0f)}};
    const auto check = [&](const char* when) {
        for (uint32_t row = 0; row < rows.size(); ++row) {
            const uint32_t start = values.Bind(row, rows[row].recipe, rows[row].range);
            EXPECT_EQ(Read(values, start, static_cast<uint32_t>(rows[row].want.size())), rows[row].want)
                << when << ", row " << row;
        }
        EXPECT_EQ(values.FaultyBodies(), 1u) << when;
    };
    check("submitted");
    std::reverse(rows.begin(), rows.end());
    check("reordered");
    rows[1] = {7u, {8u, 8u}, Numbers(8, 8.0f)};  // the faulty row gets a full range
    values.Bind(1u, rows[1].recipe, rows[1].range);
    EXPECT_EQ(values.FaultyBodies(), 0u) << "an edited row must not stay counted";
}

TEST(RecipeValues, TheSameSubmissionAgainUploadsNothing) {
    RecipeValues values = WithRecipes();
    Slots slots;
    const auto submit = [&] {
        values.Submit(Numbers(12), 2u);
        values.Bind(0u, 7u, {0u, 8u});
        values.Bind(1u, 7u, {8u, 4u});
    };
    submit();
    for (uint32_t slot = 0; slot < kSlots; ++slot) slots.Upload(values, slot);
    submit();
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        EXPECT_EQ(slots.Upload(values, slot), 0u) << "slot " << slot;
        EXPECT_TRUE(slots.Holds(values, slot)) << "slot " << slot;
    }
}

TEST(RecipeValues, ASlotUploadedBeforeTheBodiesAreBoundStillGetsAnUnchangedBlock) {
    RecipeValues values = WithRecipes();
    Slots slots;
    values.Submit(Numbers(8), 1u);
    values.Bind(0u, 7u, {0u, 3u});
    values.Submit(Numbers(8), 1u);
    slots.Upload(values, 2u);  // the list is shorter here: the filled block is not back yet
    values.Bind(0u, 7u, {0u, 3u});
    slots.Upload(values, 2u);
    EXPECT_TRUE(slots.Holds(values, 2u));
}

TEST(RecipeValues, EverySlotHoldsTheListWhileItGrowsShrinksAndChanges) {
    RecipeValues values = WithRecipes();
    Slots slots;
    uint32_t seed = 12345u;
    const auto random = [&](uint32_t below) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 16) % below;
    };
    for (uint32_t frame = 0; frame < 400u; ++frame) {
        const uint32_t size = random(24u);
        if (random(3u) == 0u) {
            const uint32_t bodies = random(6u);
            values.Submit(Numbers(size, static_cast<float>(random(3u))), bodies);
            // Also upload between Submit and Bind: the slot must still get the blocks that come later.
            if (random(2u) == 0u) slots.Upload(values, frame % kSlots);
            for (uint32_t body = 0; body < bodies; ++body)
                values.Bind(body, random(2u) == 0u ? 5u : 7u, {random(24u), random(9u)});
        } else {
            values.Update(random(24u), Numbers(random(5u), static_cast<float>(random(50u))));
        }
        if (random(40u) == 0u) {
            slots.data[frame % kSlots].clear();
            values.MarkAll(frame % kSlots);
        }
        slots.Upload(values, frame % kSlots);
        ASSERT_TRUE(slots.Holds(values, frame % kSlots)) << "frame " << frame;
    }
}
