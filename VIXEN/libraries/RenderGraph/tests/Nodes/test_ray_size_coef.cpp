#include <gtest/gtest.h>

#include "IRenderTarget.h"
#include "Nodes/CameraNode.h"
#include "Nodes/RaySizeCoefNode.h"

using namespace Vixen::RenderGraph;

namespace {
// The production nodes, driven without a graph or a GPU.
class CameraProbe final : public CameraNode {
public:
    explicit CameraProbe(NodeType* type) : CameraNode("camera", type) {}
    void RunCompile() {
        TypedSetupContext setup(this, 0);
        TypedSetupImpl(setup);
        TypedCompileContext compile(this, 0);
        TypedCompileImpl(compile);
    }
    void RunExecute() {
        TypedExecuteContext execute(this, 0);
        TypedExecuteImpl(execute);
    }
};
class RaySizeProbe final : public RaySizeCoefNode {
public:
    explicit RaySizeProbe(NodeType* type) : RaySizeCoefNode("ray_size_coef", type) {}
    void RunCompile() {
        TypedSetupContext setup(this, 0);
        TypedSetupImpl(setup);
        TypedCompileContext compile(this, 0);
        TypedCompileImpl(compile);
    }
    float RunExecute() {
        TypedExecuteContext execute(this, 0);
        TypedExecuteImpl(execute);
        return GetOutput(RaySizeCoefNodeConfig::RAY_SIZE_COEF.index)->GetHandle<float>();
    }
};
} // namespace

// A host camera zooms by passing another lens angle each frame, with no recompile.
TEST(RaySizeCoef, FollowsTheCameraLensWithoutARecompile) {
    CameraNodeType cameraType;
    CameraProbe camera(&cameraType);
    Vixen::Vulkan::Resources::RenderTargetData target;
    target.extent = {500, 500};
    auto targetResource = Resource::Create<Vixen::Vulkan::Resources::IRenderTarget*>(HandleDescriptor{"IRenderTarget*"});
    targetResource.SetHandle<Vixen::Vulkan::Resources::IRenderTarget*>(&target);
    camera.SetInput(CameraNodeConfig::SWAPCHAIN_PUBLIC.index, 0, &targetResource);
    camera.RunCompile();

    RaySizeCoefNodeType type;
    RaySizeProbe raySize(&type);
    auto height = Resource::Create<uint32_t>(HandleDescriptor{"uint32_t"});
    height.SetHandle<uint32_t>(500u);
    raySize.SetInput(RaySizeCoefNodeConfig::HEIGHT.index, 0, &height);
    raySize.SetInput(RaySizeCoefNodeConfig::CAMERA.index, 0, camera.GetOutput(CameraNodeConfig::CAMERA_DATA.index));
    raySize.RunCompile();

    // Radians of lens angle per pixel row.
    camera.SetExternalCamera({0, 0, 5}, {0, 0, 0}, {0, 1, 0}, 45.0f);
    camera.RunExecute();
    EXPECT_NEAR(raySize.RunExecute(), 0.00157080f, 1e-8f);
    camera.SetExternalCamera({0, 0, 5}, {0, 0, 0}, {0, 1, 0}, 10.0f);
    camera.RunExecute();
    EXPECT_NEAR(raySize.RunExecute(), 0.00034907f, 1e-8f);

    height.SetHandle<uint32_t>(1000u);
    raySize.RunCompile();
    EXPECT_NEAR(raySize.RunExecute(), 0.00017453f, 1e-8f);
}
