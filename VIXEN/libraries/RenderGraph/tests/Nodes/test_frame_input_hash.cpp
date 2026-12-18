// sn-recipecount1: the per-frame input hash must be equal for identical inputs and differ for any
// one-ulp-scale change of the inputs it summarises.
#include <gtest/gtest.h>

#include "Debug/FrameInputHash.h"

#include <array>
#include <cmath>
#include <cstddef>

using Vixen::RenderGraph::CameraData;
using Vixen::RenderGraph::Debug::HashFrameInputs;

namespace {

CameraData MakeCamera() {
    CameraData camera{};
    camera.cameraPos = {1.0f, 2.0f, 3.0f};
    camera.cameraDir = {0.0f, 0.0f, -1.0f};
    camera.cameraUp = {0.0f, 1.0f, 0.0f};
    camera.cameraRight = {1.0f, 0.0f, 0.0f};
    camera.fov = 45.0f;
    camera.aspect = 1.5f;
    return camera;
}

const std::array<std::byte, 8> kLights = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
                                          std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};

}  // namespace

TEST(FrameInputHash, IdenticalFramesHashEqualEvenWhenTheClockAdvances) {
    CameraData a = MakeCamera();
    CameraData b = MakeCamera();
    b.time = 123.0f;  // the per-frame clock is not a pixel input
    EXPECT_EQ(HashFrameInputs(a, 7, kLights, 3), HashFrameInputs(b, 7, kLights, 3));
}

TEST(FrameInputHash, OneUlpCameraMoveChangesTheHash) {
    const CameraData base = MakeCamera();
    const uint64_t reference = HashFrameInputs(base, 7, kLights, 3);

    CameraData moved = base;
    moved.cameraPos.x = std::nextafter(moved.cameraPos.x, 10.0f);
    EXPECT_NE(moved.cameraPos.x, base.cameraPos.x);
    EXPECT_NE(HashFrameInputs(moved, 7, kLights, 3), reference);

    CameraData turned = base;
    turned.cameraDir.x = std::nextafter(turned.cameraDir.x, 1.0f);
    EXPECT_NE(HashFrameInputs(turned, 7, kLights, 3), reference);
}

TEST(FrameInputHash, EpochRecipeVersionAndLightRowsEachChangeTheHash) {
    const CameraData camera = MakeCamera();
    const uint64_t reference = HashFrameInputs(camera, 7, kLights, 3);
    EXPECT_NE(HashFrameInputs(camera, 8, kLights, 3), reference);
    EXPECT_NE(HashFrameInputs(camera, 7, kLights, 4), reference);
    auto lights = kLights;
    lights[5] = std::byte{9};
    EXPECT_NE(HashFrameInputs(camera, 7, lights, 3), reference);
}
