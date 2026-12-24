// The time rule of RayQueryFeasibilityTest.ProductionRayGenerationTilesMatchFullLaunchBytes, checked without a GPU
// with that test's own shape and limits: 81 tiles, 500 frames, 2 ms for a tile and 6 ms for a frame.

#include "RepeatedMaximum.h"

#include <gtest/gtest.h>

#include <numeric>
#include <vector>

namespace {

using Vixen::SVO::Tests::SlowestPosition;

constexpr std::size_t kTiles = 81, kFrames = 500;
constexpr double kTileLimitMs = 2.0, kFrameLimitMs = 6.0;

struct TileRun {
    std::vector<double> tiles = std::vector<double>(kTiles * kFrames, 0.015);

    double& At(std::size_t frame, std::size_t tile) { return tiles[frame * kTiles + tile]; }

    std::vector<double> Frames() const {
        std::vector<double> frames;
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            const auto first = tiles.begin() + static_cast<std::ptrdiff_t>(frame * kTiles);
            frames.push_back(std::accumulate(first, first + kTiles, 0.0));
        }
        return frames;
    }

    double SlowestTile() const { return SlowestPosition(tiles, kTiles).value; }
    double SlowestFrame() const { return SlowestPosition(Frames(), 1u).value; }
};

TEST(RepeatedMaximum, OneSlowSampleIsNotASlowTile) {
    TileRun run;
    run.At(250u, 40u) = 12.0;
    EXPECT_LE(run.SlowestTile(), kTileLimitMs);
    EXPECT_LE(run.SlowestFrame(), kFrameLimitMs);
}

TEST(RepeatedMaximum, ATileThatIsSlowInEveryFrameIsFound) {
    TileRun run;
    for (std::size_t frame = 0; frame < kFrames; ++frame) run.At(frame, 17u) = 3.0;
    EXPECT_GT(run.SlowestTile(), kTileLimitMs);
    EXPECT_EQ(SlowestPosition(run.tiles, kTiles).position, 17u);
}

// 10 of 40500 samples: a p99 over all samples together would not see them.
TEST(RepeatedMaximum, ATileThatIsSlowInTwoPercentOfTheFramesIsFound) {
    TileRun run;
    for (std::size_t frame = 0; frame < kFrames; frame += 50u) run.At(frame, 80u) = 3.0;
    EXPECT_GT(run.SlowestTile(), kTileLimitMs);
    EXPECT_EQ(SlowestPosition(run.tiles, kTiles).position, 80u);
}

TEST(RepeatedMaximum, FramesThatAreAllTooSlowAreFoundWhenNoTileIs) {
    TileRun run;
    for (double& tile : run.tiles) tile = 0.1;
    EXPECT_LE(run.SlowestTile(), kTileLimitMs);
    EXPECT_GT(run.SlowestFrame(), kFrameLimitMs);
}

// Too few rounds to say what repeats: the plain maximum counts.
TEST(RepeatedMaximum, AShortRunIsJudgedByItsMaximum) {
    const std::vector<double> samples{0.1, 0.2, 0.1, 5.0, 0.1, 0.2};
    EXPECT_EQ(SlowestPosition(samples, 2u).value, 5.0);
    EXPECT_EQ(SlowestPosition(samples, 2u).position, 1u);
}

}  // namespace
