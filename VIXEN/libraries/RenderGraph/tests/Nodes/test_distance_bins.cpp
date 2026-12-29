#include <gtest/gtest.h>

#include "Nodes/DistanceBricks.h"

namespace {
using namespace Vixen::RenderGraph::DistanceBricks;

constexpr Projection camera{{1,0,0}, {0,1,0}, {0,0,1}, {}, {1,1}, {1,1}, {2,2}, true};

Part Box(float z) {
    Part p{};
    p.low = {-1,-1,z};
    p.high = {1,1,z+1};
    return p;
}

TEST(DistanceBins, EyePlaneAndDenseOverlapsRemainOrdered) {
    std::vector<Part> parts{Box(-2.f)};
    for (int i = 511; i >= 0; --i) parts.push_back(Box(i - .5f));
    auto bins = Bin(parts, camera);
    ASSERT_EQ(bins.offsets.size(), 5u);
    for (size_t i = 0; i < 4; ++i) {
        ASSERT_EQ(bins.offsets[i+1] - bins.offsets[i], 512u);
        for (uint32_t j = 0; j < 512; ++j) {
            auto entry = bins.entries.at(bins.offsets[i]+j);
            EXPECT_EQ(entry.part & 0xffffu, 512u-j);
            EXPECT_NE(entry.part >> 16, 0u);
            if (j == 0) EXPECT_EQ(entry.part >> 16, 0xffffu);
        }
    }
}

TEST(DistanceBins, JitterCrossesTileBoundaryButNotDistantSubtiles) {
    Part p{};
    p.low = {.04f,.04f,1};
    p.high = {.06f,.06f,1.1f};
    auto bins = Bin({p}, camera);
    ASSERT_EQ(bins.entries.size(), 4u);
    EXPECT_EQ(bins.entries.front().part >> 16, 0x8000u);
    EXPECT_EQ(bins.entries.back().part >> 16, 1u);
}

TEST(DistanceBins, AdaptiveSunPartitionsKeepAllSubtiles) {
    auto sun = camera;
    sun.perspective = false;
    sun.scale = glm::vec2(.0001f);
    sun.size = glm::ivec2(Side);
    const std::vector<Part> parts{Box(-2.f)};
    SunCuts cuts(parts, sun);
    ASSERT_TRUE(cuts.active);
    auto bins = Bin(parts, sun, &cuts);
    ASSERT_EQ(bins.entries.size(), Side * Side);
    for (auto entry : bins.entries) ASSERT_EQ(entry.part >> 16, 0xffffu);
}
}
