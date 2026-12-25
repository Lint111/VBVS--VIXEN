#include "Recipe/RecipeValues.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

using Vixen::SVO::RecipeValuePlaces;
using Vixen::SVO::RecipeValueRange;
using Vixen::SVO::RecipeValues;
using Vixen::SVO::RecipeValueWrite;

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

std::vector<float> Read(const RecipeValues& values, std::optional<uint32_t> start, uint32_t count) {
    const auto all = values.Values();
    if (!start || *start + count > all.size()) {
        ADD_FAILURE() << (start ? "the values end past the list" : "the body has no start index");
        return {};
    }
    return {all.begin() + *start, all.begin() + *start + count};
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
    EXPECT_EQ(fault.rangeFirst, 12u);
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
    EXPECT_FALSE(values.Bind(4u, 123u, {}).has_value()) << "no defaults exist: the body must not be drawn";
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
    const auto start = values.Bind(0u, 7u, {0u, 8u});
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
    const auto start = values.Bind(0u, 7u, {4u, 3u});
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

TEST(RecipeValues, BodiesMayShareARange) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(8), 2u);
    EXPECT_EQ(values.Bind(0u, 7u, {0u, 8u}), values.Bind(1u, 7u, {0u, 8u}));
}

TEST(RecipeValues, ARecipeRegisteredBetweenSubmissionsDoesNotLeadAnEditedRowToForeignValues) {
    RecipeValues values(kSlots);
    ASSERT_FALSE(values.SetRecipe(1u, 1u, std::vector<float>{10}));
    values.Submit({}, 1u);
    ASSERT_FALSE(values.SetRecipe(2u, 1u, std::vector<float>{20}));
    EXPECT_TRUE(values.NeedsSubmit());
    EXPECT_FALSE(values.Bind(0u, 2u, {}).has_value()) << "its defaults are not in the list yet";
    EXPECT_EQ(values.FaultyBodies(), 1u);
    values.Submit(values.HostValues(), 1u);
    EXPECT_FALSE(values.NeedsSubmit());
    EXPECT_EQ(Read(values, values.Bind(0u, 2u, {}), 1u), std::vector<float>{20});
}

TEST(RecipeValues, ARecipeRegisteredAgainWithMoreInputsIsReadWholeOnlyAfterTheNextSubmission) {
    RecipeValues values(kSlots);
    ASSERT_FALSE(values.SetRecipe(1u, 1u, std::vector<float>{10}));
    ASSERT_FALSE(values.SetRecipe(2u, 1u, std::vector<float>{20}));
    values.Submit(Numbers(1, 5.0f), 2u);
    ASSERT_FALSE(values.SetRecipe(1u, 2u, std::vector<float>{10, 11}));
    EXPECT_EQ(Read(values, values.Bind(0u, 1u, {0u, 1u}), 1u), std::vector<float>{5}) << "still the old recipe";
    EXPECT_EQ(values.FaultyBodies(), 0u);
    values.Submit(values.HostValues(), 2u);
    EXPECT_EQ(Read(values, values.Bind(0u, 1u, {0u, 1u}), 2u), (std::vector<float>{5, 11}));
    EXPECT_EQ(Read(values, values.Bind(1u, 1u, {}), 2u), (std::vector<float>{10, 11}));
}

TEST(RecipeValues, ManyEditsOfFaultyBodiesDoNotGrowTheList) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(1000), 3u);
    for (uint32_t body = 0; body < 3u; ++body) values.Bind(body, 7u, {body, 3u});
    const size_t size = values.Values().size();
    for (uint32_t edit = 0; edit < 990u; ++edit) {
        const uint32_t body = edit % 3u;
        const uint32_t recipe = edit % 7u == 0u ? 5u : 7u;
        const uint32_t count = recipe == 5u ? 1u : 1u + edit % 7u;
        const auto read = Read(values, values.Bind(body, recipe, {edit, count}), recipe == 5u ? 2u : 8u);
        EXPECT_EQ(read.front(), static_cast<float>(edit));
        EXPECT_EQ(read.back(), recipe == 5u ? 51.0f : 77.0f);
        if (edit % 11u == 0u) values.Bind(body, 7u, {});
    }
    EXPECT_EQ(values.Values().size(), size);
}

TEST(RecipeValues, ALongerListKeepsGoodBodiesInPlaceAndBindsFaultyOnesAgain) {
    RecipeValues values = WithRecipes();
    Slots slots;
    values.Submit(Numbers(12), 3u);
    const auto good = values.Bind(0u, 7u, {0u, 8u});
    values.Bind(1u, 7u, {8u, 4u});   // too few
    values.Bind(2u, 7u, {12u, 8u});  // past the end
    for (uint32_t slot = 0; slot < kSlots; ++slot) slots.Upload(values, slot);
    const std::vector<float> added = Numbers(8, 200.0f);
    const std::vector<RecipeValueWrite> writes{{12u, added}};
    ASSERT_TRUE(values.CanWrite(writes));
    EXPECT_EQ(values.Write(writes), (std::vector<uint32_t>{1u, 2u}));
    EXPECT_EQ(Read(values, good, 8u), Numbers(8));
    EXPECT_EQ(Read(values, values.Bind(1u, 7u, {8u, 4u}), 8u), (std::vector<float>{8, 9, 10, 11, 74, 75, 76, 77}));
    EXPECT_EQ(Read(values, values.Bind(2u, 7u, {12u, 8u}), 8u), added);
    EXPECT_EQ(values.FaultyBodies(), 1u) << "the range that lay past the end is complete now";
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        slots.Upload(values, slot);
        EXPECT_TRUE(slots.Holds(values, slot)) << "slot " << slot;
    }
}

TEST(RecipeValues, ABlockThatALongerListMovesBackToAnEarlierPlaceIsUploadedAgain) {
    RecipeValues values = WithRecipes();
    Slots slots;
    const auto submit = [&](uint32_t count) {
        values.Submit(Numbers(count), 1u);
        values.Bind(0u, 7u, {0u, 3u});
        for (uint32_t slot = 0; slot < kSlots; ++slot) slots.Upload(values, slot);
    };
    submit(8u);
    submit(7u);  // the block moves one place down
    const std::vector<float> eighth{7.0f};
    for (const uint32_t body : values.Write(std::vector<RecipeValueWrite>{{7u, eighth}})) values.Bind(body, 7u, {0u, 3u});
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        slots.Upload(values, slot);
        EXPECT_TRUE(slots.Holds(values, slot)) << "slot " << slot;
    }
}

TEST(RecipeValues, AWriteThatWouldLeaveAGapIsRefused) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(4), 0u);
    const std::vector<float> two = Numbers(2);
    EXPECT_FALSE(values.CanWrite(std::vector<RecipeValueWrite>{{5u, two}}));
    EXPECT_FALSE(values.CanWrite(std::vector<RecipeValueWrite>{{4u, two}, {7u, two}}));
    EXPECT_TRUE(values.CanWrite(std::vector<RecipeValueWrite>{{3u, two}, {5u, two}}));
}

TEST(RecipeValues, RemovedRowsAreNoLongerCounted) {
    RecipeValues values = WithRecipes();
    values.Submit(Numbers(4), 2u);
    values.Bind(0u, 7u, {});
    values.Bind(1u, 7u, {0u, 4u});
    EXPECT_EQ(values.FaultyBodies(), 1u);
    values.SetBodyCount(1u);
    EXPECT_EQ(values.FaultyBodies(), 0u);
    ASSERT_TRUE(values.Update(0u, Numbers(4, 9.0f)));
}

TEST(RecipeValuePlaces, RowsRemovedAndAddedEveryFrameKeepTheListLength) {
    RecipeValues values = WithRecipes();
    RecipeValuePlaces places;
    values.Submit({}, 0u);
    struct Row { uint32_t recipe; RecipeValueRange range; float first; };
    std::vector<Row> rows;
    float next = 1000.0f;
    size_t longest = 0;
    for (uint32_t frame = 0; frame < 300u; ++frame) {
        if (rows.size() == 40u) {
            for (uint32_t i = 0; i < 10u; ++i) {
                const uint32_t row = (frame * 7u + i * 3u) % static_cast<uint32_t>(rows.size());
                places.Release(rows[row].range);
                rows[row] = rows.back();
                rows.pop_back();
            }
        }
        std::vector<std::vector<float>> floats;
        std::vector<RecipeValueWrite> writes;
        for (uint32_t i = 0; i < 10u; ++i) {
            const bool small = i % 5u == 0u;  // each frame removes and adds the same mix only on average
            const uint32_t count = small ? 2u : 8u;
            rows.push_back({small ? 5u : 7u, places.Take(count), next});
            floats.push_back(Numbers(count, next));
            next += 10.0f;
        }
        for (uint32_t i = 0; i < 10u; ++i) writes.push_back({rows[rows.size() - 10u + i].range.first, floats[i]});
        ASSERT_TRUE(values.CanWrite(writes)) << "frame " << frame;
        values.Write(writes);
        EXPECT_EQ(values.HostValues().size(), places.End());
        values.SetBodyCount(static_cast<uint32_t>(rows.size()));
        for (uint32_t row = 0; row < rows.size(); ++row) {
            const uint32_t count = rows[row].range.count;
            ASSERT_EQ(Read(values, values.Bind(row, rows[row].recipe, rows[row].range), count),
                      Numbers(count, rows[row].first)) << "frame " << frame << ", row " << row;
        }
        ASSERT_EQ(values.FaultyBodies(), 0u);
        longest = std::max(longest, values.HostValues().size());
    }
    EXPECT_LE(longest, 2u * 40u * 8u) << "forty rows of at most eight values";
}

TEST(RecipeValuePlaces, ASharedPlaceIsFreeOnlyWhenItsLastRowIsGone) {
    RecipeValuePlaces places;
    const RecipeValueRange first = places.Take(8u);
    const RecipeValueRange second = places.Take(8u);
    EXPECT_EQ(second.first, 8u);
    places.Share(first);
    places.Release(first);
    EXPECT_EQ(places.Take(8u).first, 16u) << "one row still names it";
    places.Release(first);
    EXPECT_EQ(places.Take(8u).first, 0u);
}

TEST(RecipeValuePlaces, NeighbouringFreePlacesJoinAndTheLastOneGrowsPastTheEnd) {
    RecipeValuePlaces places;
    const RecipeValueRange a = places.Take(2u);
    const RecipeValueRange b = places.Take(2u);
    const RecipeValueRange c = places.Take(2u);
    places.Release(a);
    places.Release(c);
    places.Release(b);
    EXPECT_EQ(places.Take(8u).first, 0u);
    EXPECT_EQ(places.End(), 8u);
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
            const auto start = values.Bind(row, rows[row].recipe, rows[row].range);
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

// Random submissions, registrations, edits, removals, updates, longer lists and replaced buffers, against a plain
// model: what each body must read, and what each ring slot must hold.
TEST(RecipeValues, EveryBodyReadsItsValuesInEverySlotThroughRandomChanges) {
    uint32_t seed = 12345u;
    const auto random = [&](uint32_t below) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 16) % below;
    };
    for (uint32_t run = 0; run < 200u; ++run) {
        RecipeValues values(kSlots);
        Slots slots;
        struct Row { uint32_t recipe; RecipeValueRange range; std::optional<uint32_t> start; };
        std::map<uint32_t, std::vector<float>> registered;
        std::map<uint32_t, std::vector<float>> recipes;
        std::vector<float> host;
        std::vector<Row> rows;
        const auto bind = [&](uint32_t row) {
            rows[row].start = values.Bind(row, rows[row].recipe, rows[row].range);
        };
        const auto anyRow = [&] { return Row{random(4u), {random(20u), random(9u)}, {}}; };
        for (uint32_t step = 0; step < 80u; ++step) {
            const uint32_t action = random(8u);
            if (action == 0u) {
                const uint32_t id = random(4u);
                registered[id] = Numbers(random(7u), 1000.0f * static_cast<float>(run + 1u) + static_cast<float>(random(900u)));
                ASSERT_FALSE(values.SetRecipe(id, static_cast<uint32_t>(registered[id].size()), registered[id]));
            } else if (action == 1u) {
                recipes = registered;
                if (random(2u) == 0u) host = Numbers(random(24u), static_cast<float>(random(5u)));
                rows.resize(random(6u), anyRow());
                values.Submit(host, static_cast<uint32_t>(rows.size()));
                if (random(2u) == 0u) slots.Upload(values, step % kSlots);  // before the bodies are bound
                for (uint32_t row = 0; row < rows.size(); ++row) bind(row);
            } else if (action <= 3u && !rows.empty()) {
                const uint32_t row = random(static_cast<uint32_t>(rows.size()));
                rows[row] = anyRow();
                bind(row);
            } else if (action == 4u) {
                const size_t before = rows.size();
                rows.resize(random(6u), anyRow());
                values.SetBodyCount(static_cast<uint32_t>(rows.size()));
                for (size_t row = before; row < rows.size(); ++row) bind(static_cast<uint32_t>(row));
            } else if (action == 5u) {
                const uint32_t first = random(24u);
                const auto next = Numbers(random(6u), static_cast<float>(random(90u)));
                const bool fits = first + next.size() <= host.size();
                ASSERT_EQ(values.Update(first, next), fits);
                if (fits) std::copy(next.begin(), next.end(), host.begin() + first);
            } else if (action == 6u) {
                const uint32_t first = random(28u);
                const auto next = Numbers(random(6u), static_cast<float>(random(90u)));
                const std::vector<RecipeValueWrite> writes{{first, next}};
                ASSERT_EQ(values.CanWrite(writes), first <= host.size());
                if (first <= host.size()) {
                    if (first + next.size() > host.size()) host.resize(first + next.size());
                    std::copy(next.begin(), next.end(), host.begin() + first);
                    for (const uint32_t row : values.Write(writes)) bind(row);
                }
            } else if (random(3u) == 0u) {
                slots.data[step % kSlots].clear();
                values.MarkAll(step % kSlots);
            }
            const uint32_t slot = random(kSlots);
            slots.Upload(values, slot);
            ASSERT_TRUE(slots.Holds(values, slot)) << "run " << run << ", step " << step;
            uint32_t faulty = 0;
            for (const Row& row : rows) {
                const auto recipe = recipes.find(row.recipe);
                ASSERT_EQ(row.start.has_value(), recipe != recipes.end()) << "run " << run << ", step " << step;
                if (recipe == recipes.end()) {
                    ++faulty;
                    continue;
                }
                std::vector<float> want = recipe->second;
                const bool inside = row.range.first + row.range.count <= host.size();
                if (row.range.count != 0u && (!inside || row.range.count < want.size())) ++faulty;
                for (uint32_t i = 0; inside && i < want.size() && i < row.range.count; ++i) want[i] = host[row.range.first + i];
                ASSERT_EQ(Read(values, row.start, static_cast<uint32_t>(want.size())), want) << "run " << run << ", step " << step;
            }
            ASSERT_EQ(values.FaultyBodies(), faulty) << "run " << run << ", step " << step;
        }
    }
}
