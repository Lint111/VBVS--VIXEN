#include <gtest/gtest.h>
#include <thread>

#include "Nodes/CameraNode.h"
#include "IRenderTarget.h"

using namespace Vixen::RenderGraph;

namespace {
// Exercise the production callbacks and reference-valued graph outputs without a GPU.
class CameraProbe final : public CameraNode {
public:
    explicit CameraProbe(NodeType* type) : CameraNode("camera_history_probe", type) {}

    void CompileCamera() {
        TypedSetupContext setup(this, 0);
        TypedSetupImpl(setup);
        TypedCompileContext compile(this, 0);
        TypedCompileImpl(compile);
    }
    void ExecuteCamera() {
        TypedExecuteContext execute(this, 0);
        TypedExecuteImpl(execute);
    }
    glm::mat4 Previous() const {
        return GetOutput(CameraNodeConfig::PREV_VIEW_PROJ.index)->GetHandle<const glm::mat4&>();
    }
};

void ExpectMatrixEqual(const glm::mat4& actual, const glm::mat4& expected) {
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            EXPECT_FLOAT_EQ(actual[column][row], expected[column][row]);
}
} // namespace

TEST(CameraHistory, PreviousOutputSurvivesCurrentCameraUpdate) {
    CameraNodeType type;
    CameraProbe camera(&type);
    Vixen::Vulkan::Resources::RenderTargetData target;
    target.extent = {500, 500};
    auto targetResource = Resource::Create<Vixen::Vulkan::Resources::IRenderTarget*>(
        HandleDescriptor{"IRenderTarget*"});
    targetResource.SetHandle<Vixen::Vulkan::Resources::IRenderTarget*>(&target);
    camera.SetInput(CameraNodeConfig::SWAPCHAIN_PUBLIC.index, 0, &targetResource);
    camera.CompileCamera();
    const glm::mat4 initial = camera.GetCurrentViewProj();
    ExpectMatrixEqual(camera.Previous(), initial);

    camera.SetPositionForTest({4.0f, 2.0f, 8.0f});
    camera.ExecuteCamera();
    const glm::mat4 translated = camera.GetCurrentViewProj();
    EXPECT_NE(translated, initial);
    // Read AFTER Execute, exactly when PrevCameraConfigNode consumes the reference.
    ExpectMatrixEqual(camera.Previous(), initial);

    camera.SetPositionForTest({-2.0f, 1.0f, 6.0f});
    camera.ExecuteCamera();
    ExpectMatrixEqual(camera.Previous(), translated);

    // A projection/extent recompile has no valid prior pose; seed both outputs together.
    target.extent = {640, 360};
    camera.CompileCamera();
    ExpectMatrixEqual(camera.Previous(), camera.GetCurrentViewProj());
}

// The editor places its camera while it builds the graph, before the node is set up.
TEST(CameraHistory, AnOrbitPlacedBeforeTheFirstCompileIsTheOneAfterIt) {
    CameraNodeType type;
    CameraProbe camera(&type);
    Vixen::Vulkan::Resources::RenderTargetData target;
    target.extent = {500, 500};
    auto resource = Resource::Create<Vixen::Vulkan::Resources::IRenderTarget*>(HandleDescriptor{"IRenderTarget*"});
    resource.SetHandle<Vixen::Vulkan::Resources::IRenderTarget*>(&target);
    camera.SetInput(CameraNodeConfig::SWAPCHAIN_PUBLIC.index, 0, &resource);
    camera.SetOrbitAngles(0.3f, 1.45f);
    camera.SetOrbit({1.0f, 2.0f, 3.0f}, 7.0f);
    EXPECT_FLOAT_EQ(camera.GetOrbitYaw(), 0.3f);
    EXPECT_FLOAT_EQ(camera.GetOrbitPitch(), 1.45f);
    camera.CompileCamera();
    EXPECT_FLOAT_EQ(camera.GetOrbitYaw(), 0.3f);
    EXPECT_FLOAT_EQ(camera.GetOrbitPitch(), 1.45f);
    EXPECT_EQ(camera.GetOrbitCenterForTest(), glm::vec3(1.0f, 2.0f, 3.0f));
}

// The graph builder requests a pose for every scene; the editor then places the camera before the first compile.
TEST(CameraHistory, APlacedOrbitReplacesEarlierRequestsAndALaterRequestReplacesIt) {
    // The editor's three-quarter view and the view from above that its capture tests use.
    for (const glm::vec2 placed : {glm::vec2(0.65f, 0.55f), glm::vec2(0.0f, 1.45f)}) {
        CameraNodeType type;
        CameraProbe camera(&type);
        Vixen::Vulkan::Resources::RenderTargetData target;
        target.extent = {500, 500};
        auto resource = Resource::Create<Vixen::Vulkan::Resources::IRenderTarget*>(HandleDescriptor{"IRenderTarget*"});
        resource.SetHandle<Vixen::Vulkan::Resources::IRenderTarget*>(&target);
        camera.SetInput(CameraNodeConfig::SWAPCHAIN_PUBLIC.index, 0, &resource);
        camera.SetParameter(CameraNodeConfig::PARAM_YAW, 0.0f);
        camera.SetParameter(CameraNodeConfig::PARAM_PITCH, 0.0f);
        camera.SetParameter(CameraNodeConfig::PARAM_ORBIT_CENTER_X, 64.0f);
        camera.SetParameter(CameraNodeConfig::PARAM_ORBIT_CENTER_Y, 64.0f);
        camera.SetParameter(CameraNodeConfig::PARAM_ORBIT_CENTER_Z, 64.0f);
        camera.SetParameter(CameraNodeConfig::PARAM_ORBIT_DISTANCE, 50.0f);

        camera.SetOrbitAngles(placed.x, placed.y);
        camera.SetOrbit({1.0f, 2.0f, 3.0f}, 7.0f);
        for (int compile = 1; compile <= 2; ++compile) {
            camera.CompileCamera();
            EXPECT_FLOAT_EQ(camera.GetOrbitYaw(), placed.x) << "after compile " << compile;
            EXPECT_FLOAT_EQ(camera.GetOrbitPitch(), placed.y) << "after compile " << compile;
            EXPECT_EQ(camera.GetOrbitCenterForTest(), glm::vec3(1.0f, 2.0f, 3.0f)) << "after compile " << compile;
        }
        camera.ExecuteCamera();
        EXPECT_NEAR(glm::length(camera.GetCameraPositionForTest() - camera.GetOrbitCenterForTest()), 7.0f, 1e-4f);

        // Every recompile runs the setup again; what a person has turned to stays.
        camera.OrbitBy(1.0f, -0.1f);
        camera.CompileCamera();
        EXPECT_FLOAT_EQ(camera.GetOrbitYaw(), placed.x + 1.0f);
        EXPECT_FLOAT_EQ(camera.GetOrbitPitch(), placed.y - 0.1f);

        // A request made after that counts, also one for the value that the graph builder had asked for.
        camera.SetParameter(CameraNodeConfig::PARAM_PITCH, 0.0f);
        camera.CompileCamera();
        EXPECT_FLOAT_EQ(camera.GetOrbitPitch(), 0.0f);
        camera.SetParameter(CameraNodeConfig::PARAM_YAW, 1.5f);
        camera.SetParameter(CameraNodeConfig::PARAM_ORBIT_DISTANCE, 9.0f);
        camera.CompileCamera();
        EXPECT_FLOAT_EQ(camera.GetOrbitYaw(), 1.5f);
        EXPECT_FLOAT_EQ(camera.GetOrbitPitch(), 0.0f);
        camera.ExecuteCamera();
        EXPECT_NEAR(glm::length(camera.GetCameraPositionForTest() - camera.GetOrbitCenterForTest()), 9.0f, 1e-4f);
    }
}

TEST(CameraHistory, ContinuousPoseUpdatesKeepEpochAndExplicitCutsAdvanceIt) {
    CameraNodeType type;
    CameraProbe camera(&type);
    Vixen::Vulkan::Resources::RenderTargetData target;
    target.extent = {501, 333};
    auto resource = Resource::Create<Vixen::Vulkan::Resources::IRenderTarget*>(HandleDescriptor{"IRenderTarget*"});
    resource.SetHandle<Vixen::Vulkan::Resources::IRenderTarget*>(&target);
    camera.SetInput(CameraNodeConfig::SWAPCHAIN_PUBLIC.index, 0, &resource);
    camera.CompileCamera();
    auto epoch = [&] { return camera.GetOutput(CameraNodeConfig::HISTORY_EPOCH.index)->GetHandle<uint32_t>(); };
    const auto first = epoch();
    camera.SetPositionForTest({4, 2, 8});
    camera.ExecuteCamera();
    EXPECT_EQ(epoch(), first);
    camera.NotifyCameraCut();
    camera.ExecuteCamera();
    EXPECT_EQ(epoch(), first + 1u);
}

TEST(CameraHistory, ACameraThatTheHostDrivesDoesNotFollowTheWheel) {
    for (const bool inputDriven : {true, false}) {
        CameraNodeType type;
        CameraProbe camera(&type);
        camera.SetParameter(CameraNodeConfig::PARAM_INPUT_DRIVEN, inputDriven);
        Vixen::Vulkan::Resources::RenderTargetData target;
        target.extent = {500, 500};
        auto targetResource = Resource::Create<Vixen::Vulkan::Resources::IRenderTarget*>(HandleDescriptor{"IRenderTarget*"});
        targetResource.SetHandle<Vixen::Vulkan::Resources::IRenderTarget*>(&target);
        camera.SetInput(CameraNodeConfig::SWAPCHAIN_PUBLIC.index, 0, &targetResource);
        InputState turned;
        turned.wheelDelta = {0.0f, -1.0f};
        auto input = Resource::Create<InputStatePtr>(HandleDescriptor{"InputState*"});
        input.SetHandle<InputStatePtr>(&turned);
        camera.SetInput(CameraNodeConfig::INPUT_STATE.index, 0, &input);
        camera.CompileCamera();
        const glm::mat4 before = camera.GetCurrentViewProj();
        camera.ExecuteCamera();
        EXPECT_EQ(camera.GetCurrentViewProj() != before, inputDriven);
    }
}

TEST(CameraHistory, OnlyTheLatestCompleteExternalPoseEntersHistory) {
    CameraNodeType type;
    CameraProbe camera(&type);
    Vixen::Vulkan::Resources::RenderTargetData target;
    target.extent = {500, 400};
    auto resource = Resource::Create<Vixen::Vulkan::Resources::IRenderTarget*>(HandleDescriptor{"IRenderTarget*"});
    resource.SetHandle<Vixen::Vulkan::Resources::IRenderTarget*>(&target);
    camera.SetInput(CameraNodeConfig::SWAPCHAIN_PUBLIC.index, 0, &resource);
    camera.SetExternalCamera({0, 0, 5}, {0, 0, 0}, {0, 1, 0}, 45);
    camera.CompileCamera();
    const auto old = camera.GetCurrentViewProj();
    camera.SetExternalCamera({2, 1, 5}, {0, 0, 1}, {0, 1, 0}, 50);
    auto preview = camera.PreviewExternalCamera();
    ASSERT_TRUE(preview);
    EXPECT_EQ(preview->cameraPos, glm::vec3(2, 1, 5));
    EXPECT_TRUE(camera.PreviewExternalCamera());
    camera.SetExternalCamera({3, 0, 7}, {0, 0, 0}, {0, 1, 0}, 60);
    ExpectMatrixEqual(camera.GetCurrentViewProj(), old);
    camera.ExecuteCamera();
    ExpectMatrixEqual(camera.Previous(), old);
    EXPECT_EQ(camera.GetCameraPositionForTest(), glm::vec3(3, 0, 7));
    EXPECT_FALSE(camera.PreviewExternalCamera());
    const auto latest = camera.GetCurrentViewProj();
    EXPECT_NE(latest, old);
    camera.ExecuteCamera();
    ExpectMatrixEqual(camera.Previous(), latest);
}

TEST(CameraHistory, ConcurrentReplacementsKeepPoseAndProjectionTogether) {
    CameraNodeType type;
    CameraProbe camera(&type);
    Vixen::Vulkan::Resources::RenderTargetData target;
    target.extent = {500, 400};
    auto resource = Resource::Create<Vixen::Vulkan::Resources::IRenderTarget*>(HandleDescriptor{"IRenderTarget*"});
    resource.SetHandle<Vixen::Vulkan::Resources::IRenderTarget*>(&target);
    camera.SetInput(CameraNodeConfig::SWAPCHAIN_PUBLIC.index, 0, &resource);
    camera.CompileCamera();
    const auto publish = [&](float x) {
        camera.SetExternalCamera({x, 0, 5}, {x, 0, 0}, {0, 1, 0}, 40 + x);
    };
    publish(1);
    std::jthread writer([&] {
        for (int i = 0; i < 1024; ++i) publish(1.0f + i % 16);
    });
    for (int i = 0; i < 256; ++i) {
        const auto preview = camera.PreviewExternalCamera();
        ASSERT_TRUE(preview);
        EXPECT_FLOAT_EQ(preview->fov, 40 + preview->cameraPos.x);
        EXPECT_EQ(preview->cameraDir, glm::vec3(0, 0, -1));
    }
    writer.join();
    camera.ExecuteCamera();
    EXPECT_EQ(camera.GetCameraPositionForTest(), glm::vec3(16, 0, 5));
    EXPECT_FLOAT_EQ(camera.GetCurrentCameraData().fov, 56);
    EXPECT_FALSE(camera.PreviewExternalCamera());
}
