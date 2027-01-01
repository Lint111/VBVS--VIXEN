// One real editor session per test, in this process and offscreen: the test owns the frame loop and drives the
// shipped AppFlow channel, so it covers what a person does with the running application (open, look, press a key,
// quit) including the process teardown. The run environment (document, channel descriptor) is set here, so the
// binary needs no arguments.
#include "EditorApplication.h"
#include "EditorVulkan.h"
#include "EditorChannelClient.h"

#include "Core/RenderGraph.h"
#include "Data/Nodes/ShaderLibraryNodeConfig.h"
#include "Message.h"
#include "MessageBus.h"
#include "graph/LookdevSceneDefinition.h"
#include "Nodes/CameraNode.h"
#include "Nodes/BodyOctreeSceneNode.h"
#include "Recipe/RecipeParityCorpus.h"
#include <algorithm>
#include "Nodes/UIRenderNode.h"

#include <gtest/gtest.h>
#include <stb_image_write.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace {

using namespace Vixen::Editor::Test;
using Vixen::Editor::DocumentDiagnostic;
using Vixen::Editor::EditorDocumentModel;

void SetEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

std::string DecodeBase64(const std::string& text) {
    static const std::string kDigits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string bytes;
    uint32_t bits = 0;
    int count = 0;
    for (const char c : text) {
        const size_t digit = kDigits.find(c);
        if (digit == std::string::npos) break;   // the padding at the end
        bits = (bits << 6) | static_cast<uint32_t>(digit);
        if ((count += 6) < 8) continue;
        count -= 8;
        bytes.push_back(static_cast<char>((bits >> count) & 0xffu));
    }
    return bytes;
}

// A PNG from its signature to its last chunk, with the size that the answer names.
void ExpectWholePng(const Json& picture) {
    ASSERT_EQ(picture.value("mimeType", "?"), "image/png");
    const std::string png = DecodeBase64(picture.at("pixelsBase64").get_ref<const std::string&>());
    ASSERT_GT(png.size(), 32u);
    EXPECT_EQ(png.substr(1, 3), "PNG");
    EXPECT_EQ(png.substr(png.size() - 8, 4), "IEND");
    const auto number = [&](size_t at) {
        uint32_t value = 0;
        for (size_t i = at; i < at + 4; ++i) value = value << 8 | static_cast<uint8_t>(png[i]);
        return value;
    };
    EXPECT_EQ(number(16), picture.at("width").get<uint32_t>());
    EXPECT_EQ(number(20), picture.at("height").get<uint32_t>());
}

class EditorSession : public ::testing::Test {
protected:
    void SetUp() override {
        directory_ = std::filesystem::temp_directory_path() /
            ("vixen-editor-session-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(directory_);
        const std::string descriptor = (directory_ / "session.json").string();
        // A save writes beside the document, so the session opens its own copy.
        const std::string document = (directory_ / "sample.vxd").string();
        std::filesystem::copy_file(VIXEN_EDITOR_DEFAULT_DOCUMENT, document);
        if (!std::getenv("VIXEN_EDITOR_OFFSCREEN_CAPTURE"))
            SetEnv("VIXEN_EDITOR_OFFSCREEN_CAPTURE", "1");
        SetEnv("VIXEN_APPFLOW_DESCRIPTOR", descriptor);
        SetEnv("APPDATA", directory_.string());  // the saved panel layout is this session's own
        SetEnv("XDG_CONFIG_HOME", directory_.string());

        ConfigureEditorVulkan();
        app_ = std::make_unique<EditorApplication>(document);
        ASSERT_TRUE(app_->LoadDocument(document)) << app_->LastEditorError();
        app_->Initialize();
        app_->Prepare();
        ASSERT_TRUE(app_->IsPrepared()) << app_->GetLastError();
        bool open = false;
        for (int i = 0; i < 200 && !open; ++i) {
            ASSERT_EQ(app_->Tick(), TickStatus::Running);
            open = client_.Open(descriptor);
        }
        ASSERT_TRUE(open) << "the editor did not publish its channel descriptor";
    }

    void TearDown() override {
        app_.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }

    // Sends a request that the editor answers within one frame, and returns the reply.
    Json Request(const std::string& method, const Json& params) {
        const Sock s = client_.Send(method, params);
        EXPECT_NE(s, kBadSock);
        app_->Tick();
        return client_.Receive(s);
    }

    TickStatus Ticks(int count) {
        TickStatus status = TickStatus::Running;
        for (int i = 0; i < count && status == TickStatus::Running; ++i) status = app_->Tick();
        return status;
    }

    // Dispatches an action that the editor has to accept (its handler may still refuse the request).
    void Dispatch(const std::string& actionId, const Json& params) {
        const Json reply = Request("appflow.dispatch", {{"actionId", actionId}, {"params", params}});
        ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
        ASSERT_EQ(reply["result"]["dispatchResult"].value("name", "?"), "Ok");
        ASSERT_EQ(Ticks(2), TickStatus::Running);
    }

    // A pack with two recipes that hold the same document, probe:first and probe:second. probe:boulder is a sphere of
    // radius 14 around (32, 32, 32) and, away from it, a small box at the origin with copies of itself on its surface;
    // in probe:boulder3 the copies are three times as large.
    void OpenPack() {
        const auto root = directory_ / "pack";
        std::filesystem::create_directories(root / "recipes");
        std::ofstream(root / "manifest.utdl") << "{\n  type: manifest,\n  id: probe,\n}\n";
        std::ofstream(root / "schemas.json")
            << R"({ "render_recipe": { "assetFiles": { "directory": "recipes", "extension": ".vxdt" } } })";
        for (const char* name : {"first.vxdt", "second.vxdt"})
            std::filesystem::copy_file(VIXEN_EDITOR_SAMPLE_TEXT, root / "recipes" / name);
        const std::string boulder = R"({
  format: 5,
  layer: { id: 1, name: body, kind: Graph, op: Union, enabled: true, blendRadius: 0,
    program: [ { Sphere: { center: [32, 32, 32], radius: 14 } } ] },
  layer: { id: 2, name: profile, kind: Graph, op: Provide, enabled: true, blendRadius: 0,
    program: [ { RoundedBox: { halfExtents: [2, 2, 2], roundRadius: 0.25 } } ] },
  layer: { id: 3, name: samples, kind: Graph, op: Provide, enabled: true, blendRadius: 0,
    program: [ { SampleSurface: { surface: profile.field, count: 12, seed: 0, spacing: 2, limit: 12 } } ] },
  layer: { id: 4, name: placed, kind: Graph, op: Union, enabled: true, blendRadius: 0,
    program: [ { Instance: { at: samples.points, element: profile.field, size: 1.0, align: 0, spin: 0 } } ] },
  wire: { reader: samples, input: surface, source: profile, output: field, type: 0 },
  wire: { reader: placed, input: at, source: samples, output: points, type: 4 },
  wire: { reader: placed, input: element, source: profile, output: field, type: 0 },
}
)";
        std::ofstream(root / "recipes" / "boulder.vxdt") << boulder;
        std::string larger = boulder;
        larger.replace(larger.find("size: 1.0"), 9, "size: 3.0");
        std::ofstream(root / "recipes" / "boulder3.vxdt") << larger;
        ASSERT_TRUE(app_->ConfigurePack(root.string(), (root / "schemas.json").string())) << app_->LastEditorError();
    }

    // Changes a text of the open pack as another program would, with a later time than it had.
    void ReplaceInText(const std::string& name, const std::string& from, const std::string& to) {
        const auto path = directory_ / "pack" / "recipes" / (name + ".vxdt");
        std::ifstream in(path, std::ios::binary);
        std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        in.close();
        const size_t at = text.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        const auto before = std::filesystem::last_write_time(path);
        std::ofstream(path, std::ios::binary) << text.replace(at, from.size(), to);
        std::filesystem::last_write_time(path, before + std::chrono::seconds(1));
    }

    // What a wait depends on. Work may take minutes on a loaded machine and still end well; when none of it has run
    // for many frames, what the test waits for will not come any more.
    struct Work {
        const char* name;
        std::function<bool()> running;
        std::function<bool()> failed;
    };
    Work ShaderBuilds() {
        return {"shader build", [this] { return app_->IsProceduralShaderBuildRunning(); }, [this] {
            const uint64_t edit = app_->RecipeEditSerial();
            return edit != 0 && app_->RecipePreviewSerial() == edit && !app_->RecipePreviewSucceeded(edit);
        }};
    }
    // The editor looks at the pack's texts every 15 frames in which none of this runs.
    Work PackTexts() {
        return {"save or compile of a text", [this] { return app_->IsTextSaveRunning() || app_->IsTextCompileRunning(); },
                [] { return false; }};
    }

    Work Pictures() {
        return {"picture", [this] { return app_->IsReadbackRunning(); }, [] { return false; }};
    }

    // Ticks until `done`, or until it is certain that it will not come.
    template<class Done>
    testing::AssertionResult TicksUntil(const Done& done, const Work& work) {
        constexpr int kFramesWithoutWork = 600;
        for (int idle = 0; !done(); idle = work.running() ? 0 : idle + 1) {
            if (work.failed())
                return testing::AssertionFailure() << "a " << work.name << " failed: " << app_->LastEditorError();
            if (idle >= kFramesWithoutWork)
                return testing::AssertionFailure() << "no " << work.name << " has run for " << idle
                    << " frames, and what the test waits for did not come: " << app_->LastEditorError();
            if (Ticks(1) != TickStatus::Running)
                return testing::AssertionFailure() << "the session ended: " << app_->GetLastError();
        }
        return testing::AssertionSuccess();
    }

    // Ticks until the answer to a sent request is here. It is read beside the frames, since a picture is larger than what
    // the connection holds.
    Json Answer(Sock s) {
        if (s == kBadSock) {
            ADD_FAILURE() << "the request was not sent";
            return {};
        }
        auto answer = std::async(std::launch::async, [this, s] { return client_.Receive(s); });
        const auto arrived = TicksUntil([&] { return answer.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }, Pictures());
        EXPECT_TRUE(arrived);
        if (!arrived) ::shutdown(s, 2);   // both directions: no frame answers any more, so the reader must not wait
        return answer.get();
    }

    // Ticks until the panels have their documents. The editor mounts them one after the other, between the frames.
    testing::AssertionResult PanelsAreMounted() {
        auto* ui = static_cast<Vixen::RenderGraph::UIRenderNode*>(app_->GetRenderGraph()->GetInstanceByName("ui_composite_render"));
        if (!ui) return testing::AssertionFailure() << "the session has no UI";
        return TicksUntil([ui] { return ui->PendingMountCount() == 0; },
            {"panel mount", [ui, before = ui->PendingMountCount()]() mutable { return std::exchange(before, ui->PendingMountCount()) != ui->PendingMountCount(); },
             [ui] { return !ui->DocumentRefusals().empty(); }});
    }

    Json EditorState() { return Request("appflow.read", Json::object()).at("result").at("editor"); }

    // Ticks until the picture of the latest edit is on the screen.
    testing::AssertionResult PictureIsLive() {
        return TicksUntil([this] {
            const Json state = EditorState();
            return state.at("previewRevisionPresented") == state.at("previewRevisionRequested");
        }, ShaderBuilds());
    }

    // Opens a recipe that needs a new shader. The view shows the previous picture until ShowNextPicture.
    void OpenRecipeBehindTheView(const std::string& recipe) {
        app_->HoldProceduralShaderSwapForTest(true);
        for (int i = 0; i < 2 && app_->OpenRecipeId() != recipe; ++i)   // the second request discards changes
            Request("appflow.dispatch", {{"actionId", "OpenRecipe"}, {"params", {{"recipeId", recipe}}}});
        ASSERT_EQ(app_->OpenRecipeId(), recipe) << app_->LastEditorError();
        ASSERT_TRUE(app_->IsProceduralShaderSwapPending()) << "opening " << recipe << " started no compile";
    }
    // Ticks up to the first frame that shows the recipe.
    testing::AssertionResult ShowNextPicture() {
        app_->HoldProceduralShaderSwapForTest(false);
        return TicksUntil([this] { return !app_->IsProceduralShaderSwapPending(); }, ShaderBuilds());
    }

    // Where the document's body is in the picture: x, y, width, height.
    Json BodyRectangle() {
        const Sock s = client_.Send("appflow.readback", {{"format", "raw"}, {"selection",
            {{"type", "sceneInstance"}, {"reference", {{"type", "bodyInstance"}, {"index", 0}}}}}});
        const Json reply = Answer(s);
        if (!reply.value("ok", false)) {
            ADD_FAILURE() << reply.dump().substr(0, 400);
            return {};
        }
        const Json& picture = reply.at("result");
        return {picture.at("x"), picture.at("y"), picture.at("width"), picture.at("height")};
    }

    // A readback allocates the channel's staging buffers and command pools on the graph's device.
    void ReadBackOneFrame() {
        const Sock s = client_.Send("appflow.readback", {{"selection", {{"type", "fullFrame"}}}, {"format", "raw"}});
        const Json reply = Answer(s);
        ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
    }

    Vixen::RenderGraph::CameraNode& Camera() {
        return *static_cast<Vixen::RenderGraph::CameraNode*>(app_->GetRenderGraph()->GetInstanceByName("raymarch_camera"));
    }
    glm::vec3 CameraPosition() { return Camera().GetCameraPositionForTest(); }
    float CameraDistance() { return glm::length(CameraPosition() - Camera().GetOrbitCenterForTest()); }

    // The view is 60 degrees high and 15% wider than what it frames.
    bool IsInView(const glm::vec3& center, float radius) {
        return glm::length(Camera().GetOrbitCenterForTest() - center) + radius <= 0.5f * CameraDistance() / 1.15f + 0.01f;
    }

    // A boulder is a body and the boxes of half extent 2 * size that its set places on a box of half extent 2.
    void ExpectTheBoulderInView(float size, const char* when) {
        const glm::vec3 origin = Vixen::App::Lookdev::kStageAnchor;
        EXPECT_TRUE(IsInView(origin + glm::vec3(32.0f), 14.0f)) << "the body, " << when;
        EXPECT_TRUE(IsInView(origin, 2.0f + 2.0f * size)) << "the placed boxes, " << when;
    }

    void ExpectFramingShowsTheBoulder(const std::string& recipe, float size) {
        ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", recipe}}));
        ASSERT_EQ(app_->OpenRecipeId(), recipe) << app_->LastEditorError();
        ASSERT_TRUE(PictureIsLive());   // the camera moves with the new picture
        ExpectTheBoulderInView(size, "after opening");
        ASSERT_NO_FATAL_FAILURE(Dispatch("FrameAsset", Json::object()));
        ExpectTheBoulderInView(size, "after F");
    }

    void CheckPublicationRollback(bool rebuildReaders);

    std::filesystem::path directory_;
    std::unique_ptr<EditorApplication> app_;
    ChannelClient client_;
};

// The window-close path tears down the graph's device before the application's DeInitialize runs. Everything the
// editor allocated on that device has to be released first: the channel's readback ring used to release its command
// buffers afterwards, which ended every session that had taken one picture with an abort.
TEST_F(EditorSession, QuitAfterAReadbackTearsDownCleanly) {
    ReadBackOneFrame();
    Request("appflow.quit", nullptr);
    EXPECT_EQ(Ticks(10), TickStatus::WindowClosed);
    app_->DeInitialize();
    app_.reset();
}

// Escape means "cancel" in an editor. With no panel to dismiss and no edit to cancel it used to close the
// application on the spot, unsaved work included.
// The same frame as raw pixels and as a PNG: encoding those pixels here gives the same bytes.
TEST_F(EditorSession, APngHasTheBytesOfItsFrame) {
    const Json now = Request("appflow.read", Json::object());
    const uint64_t frame = now.at("result").at("frame").get<uint64_t>() + 4;
    const auto ask = [&](const char* format) {
        return client_.Send("appflow.readback", {{"selection", {{"type", "fullFrame"}}}, {"format", format}, {"frame", frame}});
    };
    const Sock rawRequest = ask("raw"), pngRequest = ask("png");
    const Json raw = Answer(rawRequest), png = Answer(pngRequest);
    ASSERT_TRUE(raw.value("ok", false)) << raw.dump().substr(0, 400);
    ASSERT_TRUE(png.value("ok", false)) << png.dump().substr(0, 400);
    ASSERT_EQ(raw.at("result").at("frame"), frame);
    ASSERT_EQ(png.at("result").at("frame"), frame);
    EXPECT_EQ(raw.at("result").at("hash"), png.at("result").at("hash"));

    auto pixels = DecodeBase64(raw.at("result").at("pixelsBase64").get_ref<const std::string&>());
    const int width = raw.at("result").at("width"), height = raw.at("result").at("height");
    ASSERT_EQ(pixels.size(), static_cast<size_t>(width) * height * 4);
    if (raw.at("result").at("pixelFormat") == "BGRA8")
        for (size_t p = 0; p < pixels.size(); p += 4) std::swap(pixels[p], pixels[p + 2]);
    std::string expected;
    ASSERT_NE(stbi_write_png_to_func([](void* out, void* data, int size) {
        static_cast<std::string*>(out)->append(static_cast<const char*>(data), static_cast<size_t>(size));
    }, &expected, width, height, 4, pixels.data(), width * 4), 0);
    EXPECT_TRUE(DecodeBase64(png.at("result").at("pixelsBase64").get_ref<const std::string&>()) == expected)
        << "the PNG differs from its frame's pixels";
}

// A picture takes some frames to arrive and is larger than what the connection holds.
TEST_F(EditorSession, QuittingWaitsForThePicturesAskedBefore) {
    const Sock picture = client_.Send("appflow.readback", {{"selection", {{"type", "fullFrame"}}}, {"format", "png"}});
    const Sock quit = client_.Send("appflow.quit", nullptr);
    ASSERT_NE(picture, kBadSock);
    ASSERT_NE(quit, kBadSock);
    auto answer = std::async(std::launch::async, [&] { return client_.Receive(picture); });
    EXPECT_FALSE(TicksUntil([] { return false; }, Pictures()));
    EXPECT_EQ(app_->Tick(), TickStatus::WindowClosed);
    app_->DeInitialize();
    app_.reset();   // closes the connections, so a picture that was not sent does not keep the reader waiting

    const Json reply = answer.get();
    ASSERT_TRUE(reply.is_object()) << "the picture did not arrive completely";
    ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
    ExpectWholePng(reply.at("result"));
}

// An action can ask for the picture of the first frame that shows it. The answer is the action's own, with the picture in it.
TEST_F(EditorSession, AnActionIsAnsweredWithItsPicture) {
    const Json reply = Answer(client_.Send("appflow.dispatch", {{"actionId", "ZoomCamera"}, {"params", {{"delta", 3.0}}},
        {"readback", {{"selection", {{"type", "fullFrame"}}}, {"format", "png"}}}}));
    ASSERT_TRUE(reply.is_object()) << "the answer is not valid JSON";
    ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
    const Json& result = reply.at("result");
    EXPECT_EQ(result.size(), 7u) << "the action's six members and the picture";
    EXPECT_EQ(result.at("dispatchResult").at("name"), "Ok");
    EXPECT_EQ(result.at("actionId"), reply.at("id"));
    for (const char* member : {"frame", "flowState", "undoDepth", "redoDepth"}) EXPECT_TRUE(result.contains(member)) << member;
    ExpectWholePng(result.at("readback"));
}

TEST_F(EditorSession, AReloadIsAnsweredWithItsPicture) {
    ASSERT_TRUE(PanelsAreMounted());
    const Json reply = Answer(client_.Send("ui.reload",
        {{"readback", {{"selection", {{"type", "fullFrame"}}}, {"format", "png"}}}}));
    ASSERT_TRUE(reply.is_object()) << "the answer is not valid JSON";
    ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
    const Json& result = reply.at("result");
    EXPECT_EQ(result.size(), 4u) << "the reload's three members and the picture";
    EXPECT_TRUE(result.at("ok").get<bool>());
    EXPECT_FALSE(result.at("files").empty()) << "no panel was mounted";
    EXPECT_TRUE(result.contains("frame"));
    ExpectWholePng(result.at("readback"));
}

// When the picture cannot be taken, the whole request fails with the reason.
TEST_F(EditorSession, ARequestWhosePictureFailsIsAnsweredWithTheReason) {
    const Json picture{{"selection", {{"type", "selector"}, {"selector", "no-such-element"}}}, {"format", "png"}};
    const Sock action = client_.Send("appflow.dispatch",
        {{"actionId", "ZoomCamera"}, {"params", {{"delta", 3.0}}}, {"readback", picture}});
    for (const Json& reply : {Answer(action), Answer(client_.Send("ui.reload", {{"readback", picture}}))}) {
        ASSERT_TRUE(reply.is_object()) << "the answer is not valid JSON";
        EXPECT_FALSE(reply.value("ok", true));
        EXPECT_FALSE(reply.contains("result"));
        EXPECT_NE(reply.value("error", "").find("UI selector did not resolve"), std::string::npos) << reply.dump().substr(0, 400);
    }
}

TEST_F(EditorSession, EscapeWithNothingToCancelKeepsTheSessionOpen) {
    Request("appflow.input", {{"kind", "key"}, {"key", "Escape"}, {"action", "press"}});
    ASSERT_EQ(Ticks(3), TickStatus::Running);
    Request("appflow.input", {{"kind", "key"}, {"key", "Escape"}, {"action", "release"}});
    EXPECT_EQ(Ticks(10), TickStatus::Running);
}

// Opening a panel changes the dock layout. The camera a person has just placed has to stay where it is.
TEST_F(EditorSession, OpeningAPanelKeepsTheCameraWhereTheUserPutIt) {
    Request("appflow.dispatch", {{"actionId", "ZoomCamera"}, {"params", {{"delta", 3.0}}}});
    ASSERT_EQ(Ticks(5), TickStatus::Running);
    const glm::vec3 placed = CameraPosition();
    const Json reply = Request("appflow.dispatch", {{"actionId", "OpenPanel"}, {"params", {{"panelId", "picker"}}}});
    ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
    ASSERT_EQ(reply["result"]["dispatchResult"].value("name", "?"), "Ok");
    ASSERT_EQ(Ticks(5), TickStatus::Running);
    EXPECT_LT(glm::length(CameraPosition() - placed), 1e-3f);
}

// A document opens in the three-quarter view. Another recipe is shown from the direction that is there then.
TEST_F(EditorSession, ARecipeOpensInTheThreeQuarterViewAndTheNextOneKeepsTheDirection) {
    ASSERT_TRUE(PictureIsLive());
    EXPECT_FLOAT_EQ(Camera().GetOrbitYaw(), 0.65f);
    EXPECT_FLOAT_EQ(Camera().GetOrbitPitch(), Vixen::App::Lookdev::kReviewPitchRadians);

    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_TRUE(PictureIsLive());
    EXPECT_FLOAT_EQ(Camera().GetOrbitYaw(), 0.65f);
    EXPECT_FLOAT_EQ(Camera().GetOrbitPitch(), Vixen::App::Lookdev::kReviewPitchRadians);

    ASSERT_NO_FATAL_FAILURE(Dispatch("OrbitCamera", {{"dYaw", 1.0}, {"dPitch", 0.1}}));
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:boulder"}}));
    ASSERT_TRUE(PictureIsLive());
    EXPECT_FLOAT_EQ(Camera().GetOrbitYaw(), 1.65f);
    EXPECT_FLOAT_EQ(Camera().GetOrbitPitch(), Vixen::App::Lookdev::kReviewPitchRadians + 0.1f);
    ExpectTheBoulderInView(1.0f, "after the change of recipe");
}

// The capture tests ask for a view from above, where switching a layer changes the most pixels.
TEST_F(EditorSession, TheCaptureViewLooksFromAbove) {
    TearDown();
    SetEnv("VIXEN_EDITOR_TEST_CAMERA", "top-down");
    SetUp();
    SetEnv("VIXEN_EDITOR_TEST_CAMERA", "");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(PictureIsLive());
    EXPECT_FLOAT_EQ(Camera().GetOrbitYaw(), 0.0f);
    EXPECT_FLOAT_EQ(Camera().GetOrbitPitch(), 1.45f);
}

// Opening a document frames it. After an edit made it larger, F has to frame what is there now.
TEST_F(EditorSession, FramingShowsTheWholeDocumentAfterAnEdit) {
    ASSERT_NO_FATAL_FAILURE(Dispatch("FrameAsset", Json::object()));
    const float opened = CameraDistance();
    ASSERT_NO_FATAL_FAILURE(Dispatch("SetLayerTransform", {{"layerIndex", 0}, {"px", 0}, {"py", 0}, {"pz", 0},
                                                           {"rx", 0}, {"ry", 0}, {"rz", 0},
                                                           {"sx", 4}, {"sy", 4}, {"sz", 4}}));
    ASSERT_NO_FATAL_FAILURE(Dispatch("FrameAsset", Json::object()));
    ASSERT_TRUE(PictureIsLive());   // the camera moves with the new picture
    EXPECT_GT(CameraDistance(), 2.0f * opened);
}

// A document with a set has two parts to frame: its own layers and the elements that the set places.
TEST_F(EditorSession, FramingShowsTheLayersAndTheElementsOfASet) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(ExpectFramingShowsTheBoulder("probe:boulder", 1.0f));
    const auto builds = app_->RecipeShaderBuildCount();
    ASSERT_NO_FATAL_FAILURE(ExpectFramingShowsTheBoulder("probe:boulder3", 3.0f));
    EXPECT_EQ(app_->RecipeShaderBuildCount(), builds) << "resizing the same placed set changed shader code";
}

TEST_F(EditorSession, FramingShowsTheLayersAndTheLargerElementsOfASet) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ExpectFramingShowsTheBoulder("probe:boulder3", 3.0f);
}

// An edit compiles its pipelines on workers. Closing the editor must stop them before the device they use is gone.
TEST_F(EditorSession, ClosingWhileAnEditCompilesTearsDownCleanly) {
    const Json reply = Request("appflow.dispatch",
                               {{"actionId", "CreatePrimitiveLayer"}, {"params", {{"primitive", "Sphere"}}}});
    ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
    for (int i = 0; i < 500 && !app_->IsProceduralShaderSwapPending(); ++i) ASSERT_EQ(Ticks(1), TickStatus::Running);
    ASSERT_TRUE(app_->IsProceduralShaderSwapPending()) << "the edit started no compile";
    Request("appflow.quit", nullptr);
    EXPECT_EQ(Ticks(10), TickStatus::WindowClosed);
    app_->DeInitialize();
    app_.reset();
}

// Work of an edit still runs on workers and reads the editor. A session that ends without DeInitialize, as after an
// exception in a frame, has to stop them while the editor is whole: its channel's descriptor is one of its parts.
TEST_F(EditorSession, DestroyingTheEditorShutsTheGraphDownFirst) {
    using Vixen::EventBus::ApplicationShuttingDownEvent;
    int shutdowns = 0;  // the application and its graph each announce it
    int whole = 0;
    app_->GetRenderGraph()->GetMessageBus()->Subscribe(ApplicationShuttingDownEvent::TYPE,
        [&](const Vixen::EventBus::BaseEventMessage&) {
            ++shutdowns;
            whole += std::filesystem::exists(directory_ / "session.json") ? 1 : 0;
            return false;
        });
    app_.reset();
    EXPECT_GE(shutdowns, 1);
    EXPECT_EQ(whole, shutdowns) << "the editor's own parts were gone before its workers were stopped";
}

// The graph's device cleanup releases the editor's readback ring, so the ring must still be there.
TEST_F(EditorSession, DestroyingTheEditorAfterAReadbackIsClean) {
    ReadBackOneFrame();
    app_.reset();
}

// A start that fails leaves an editor without a graph, or with one that was never built.
TEST_F(EditorSession, AnEditorThatNeverRanIsDestroyedCleanly) {
    const std::string document = (directory_ / "sample.vxd").string();
    app_.reset();
    app_ = std::make_unique<EditorApplication>(document);
    app_.reset();
    app_ = std::make_unique<EditorApplication>(document);
    ASSERT_TRUE(app_->LoadDocument(document)) << app_->LastEditorError();
    app_->Initialize();
    EXPECT_FALSE(app_->IsPrepared());
    app_->DeInitialize();
    app_->DeInitialize();
    app_.reset();
}

TEST_F(EditorSession, StructuralEditPublishesOnceWithoutAnExpiryCompile) {
    const auto before = app_->RecipeProgramVersion();
    ASSERT_NO_FATAL_FAILURE(Dispatch("CreatePrimitiveLayer", {{"primitive", "Sphere"}}));
    ASSERT_TRUE(PictureIsLive());
    const auto after = app_->RecipeProgramVersion();
    ASSERT_GT(after, before);
    ASSERT_EQ(Ticks(5), TickStatus::Running);
    EXPECT_EQ(app_->RecipeProgramVersion(), after);
    EXPECT_FALSE(app_->IsProceduralShaderSwapPending());
}

// A new layer changes the generated shader and, with it, the shader's descriptor interface. The workers used to
// leave every pipeline of such an edit to the swap, which then held the window for the whole driver compile.
TEST_F(EditorSession, AddingALayerLeavesNothingForTheFrameThreadToCompile) {
    const Json reply = Request("appflow.dispatch",
                               {{"actionId", "CreatePrimitiveLayer"}, {"params", {{"primitive", "Sphere"}}}});
    ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
    ASSERT_EQ(reply["result"]["dispatchResult"].value("name", "?"), "Ok");
    ASSERT_EQ(Ticks(2), TickStatus::Running);
    ASSERT_TRUE(app_->IsProceduralShaderSwapPending()) << "the edit started no compile";
    ASSERT_TRUE(TicksUntil([this] { return !app_->IsProceduralShaderSwapPending(); }, ShaderBuilds()));
    std::string blockers;
    for (const std::string& blocker : app_->RecipeSwapBlockers()) blockers += "\n  " + blocker;
    EXPECT_TRUE(blockers.empty()) << blockers;
}

TEST_F(EditorSession, DuplicatingALayerSelectsTheCopyAndUndoTakesItOut) {
    const uint32_t before = app_->DocumentModel().LayerCount();
    ASSERT_NO_FATAL_FAILURE(Dispatch("SelectLayer", {{"layerIndex", 0}}));
    ASSERT_NO_FATAL_FAILURE(Dispatch("DuplicateSelectedLayer", Json::object()));
    ASSERT_EQ(app_->DocumentModel().LayerCount(), before + 1u) << app_->LastEditorError();
    ASSERT_NO_FATAL_FAILURE(Dispatch("RenameLayer", {{"layerIndex", 1}, {"name", "copy"}}));
    ASSERT_NO_FATAL_FAILURE(Dispatch("DuplicateLayer", {{"layerIndex", 1}}));
    ASSERT_EQ(app_->DocumentModel().LayerCount(), before + 2u) << app_->LastEditorError();
    EXPECT_EQ(app_->DocumentModel().LayerName(2u), "copy 2");
    for (int step = 0; step < 3; ++step) ASSERT_NO_FATAL_FAILURE(Dispatch("Undo", Json::object()));
    EXPECT_EQ(app_->DocumentModel().LayerCount(), before);
    EXPECT_TRUE(app_->MayCloseWindow()) << "nothing is left to save";
}

// Closing the window with unsaved changes used to discard them without a word.
TEST_F(EditorSession, ClosingWithUnsavedChangesAsksFirst) {
    EXPECT_TRUE(app_->MayCloseWindow());
    const Json reply = Request("appflow.dispatch", {{"actionId", "ToggleLayer"}, {"params", {{"layerIndex", 0}}}});
    ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
    EXPECT_FALSE(app_->MayCloseWindow());
    EXPECT_NE(app_->LastEditorError().find("Unsaved changes"), std::string::npos) << app_->LastEditorError();
    EXPECT_TRUE(app_->MayCloseWindow()) << "the second request discards the changes";
    Request("appflow.dispatch", {{"actionId", "Undo"}});
    EXPECT_TRUE(app_->MayCloseWindow());
}

// Save never overwrites a document that is not part of a pack: it writes a copy beside it. The refusal says "save
// them", so a saved copy has to be enough to close the window.
TEST_F(EditorSession, SavingALooseDocumentSavesItsChanges) {
    ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", 0}}));
    ASSERT_NO_FATAL_FAILURE(Dispatch("Save", Json::object()));
    EXPECT_TRUE(app_->MayCloseWindow()) << app_->LastEditorError();
    EditorDocumentModel saved;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(saved.Load((directory_ / "sample.edited.vxd").string(), diagnostic)) << diagnostic.message;
    EXPECT_EQ(saved.EnabledMask(), app_->DocumentModel().EnabledMask());
    ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", 0}}));
    EXPECT_FALSE(app_->MayCloseWindow()) << "the copy does not have this change";
}

TEST_F(EditorSession, SavingUnderANewNameOpensTheCopyAndLeavesTheOriginalAlone) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:first") << app_->LastEditorError();
    const uint32_t original = app_->DocumentModel().EnabledMask();
    ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", 0}}));

    ASSERT_NO_FATAL_FAILURE(Dispatch("SaveRecipeAs", {{"name", "second"}}));
    EXPECT_NE(app_->LastEditorError().find("already has a recipe"), std::string::npos) << app_->LastEditorError();
    EXPECT_EQ(app_->OpenRecipeId(), "probe:first");

    ASSERT_NO_FATAL_FAILURE(Dispatch("SaveRecipeAs", {{"name", "third"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:third") << app_->LastEditorError();
    EXPECT_NE(app_->DocumentModel().EnabledMask(), original);
    EXPECT_TRUE(app_->MayCloseWindow()) << app_->LastEditorError();
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:first") << app_->LastEditorError();
    EXPECT_EQ(app_->DocumentModel().EnabledMask(), original);
}

// The sample has one input, bulgeRadius, that its layer `bulge` reads. The value of an input is data for the live program.
TEST_F(EditorSession, OneInputDrivesTwoLayersAndItsValueCompilesNothingWhileEditing) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:first") << app_->LastEditorError();
    ASSERT_NO_FATAL_FAILURE(Dispatch("DeleteParameter", {{"parameterIndex", 0}}));
    EXPECT_NE(app_->LastEditorError().find("is read by layer 'bulge'"), std::string::npos) << app_->LastEditorError();
    EXPECT_EQ(app_->DocumentModel().ParameterCount(), 1u);

    ASSERT_NO_FATAL_FAILURE(Dispatch("CreateParameter", {{"name", "tank_radius"}}));
    ASSERT_EQ(app_->DocumentModel().ParameterCount(), 2u) << app_->LastEditorError();
    // What the panel's fields send for a typed maximum and a typed name.
    for (const char* selector : {"parameter-1-maximum-6", "parameter-1-name-radius"}) {
        const Json reply = Request("appflow.dispatch", {{"selector", selector}});
        ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
        ASSERT_EQ(Ticks(2), TickStatus::Running);
    }
    EXPECT_FLOAT_EQ(app_->DocumentModel().ParameterMin(1u), 0.0f) << "a typed maximum leaves the minimum alone";
    EXPECT_FLOAT_EQ(app_->DocumentModel().ParameterMax(1u), 6.0f) << app_->LastEditorError();
    EXPECT_EQ(app_->DocumentModel().ParameterName(1u), "radius") << app_->LastEditorError();
    for (const int layer : {0, 1})
        ASSERT_NO_FATAL_FAILURE(Dispatch("GrowNodeByInput", {{"layerIndex", layer}, {"afterNode", 0}, {"parameterIndex", 1}}));
    EXPECT_TRUE(app_->LastEditorError().empty()) << app_->LastEditorError();

    ASSERT_TRUE(TicksUntil([&] { return !app_->IsProceduralShaderSwapPending(); }, ShaderBuilds()));
    const uint64_t revision = app_->DocumentModel().Revision();
    app_->HoldProceduralShaderSwapForTest(true);   // a compile stays pending: one from the cache cannot come and go unseen
    ASSERT_NO_FATAL_FAILURE(Dispatch("SetParameter", {{"parameterIndex", 1}, {"value", 2.5}}));
    EXPECT_NE(app_->DocumentModel().Revision(), revision) << app_->LastEditorError();
    for (int i = 0; i < 30; ++i) {
        ASSERT_FALSE(app_->IsProceduralShaderSwapPending()) << "a value is data, not a new program (tick " << i << ")";
        ASSERT_EQ(Ticks(1), TickStatus::Running);
    }
    app_->HoldProceduralShaderSwapForTest(false);

    for (int i = 0; i < 6; ++i) ASSERT_NO_FATAL_FAILURE(Dispatch("Undo", Json::object()));
    EXPECT_EQ(app_->DocumentModel().ParameterCount(), 1u);
    EXPECT_FALSE(app_->DocumentModel().HasUnsavedChanges());
}

TEST_F(EditorSession, EighthDocumentInputReachesThePreviewAndTheBake) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    constexpr uint32_t index = 7u;
    for (uint32_t i = 1; i <= index; ++i)
        ASSERT_NO_FATAL_FAILURE(Dispatch("CreateParameter", {{"name", "input" + std::to_string(i)}}));
    ASSERT_EQ(app_->DocumentModel().ParameterCount(), index + 1u) << app_->LastEditorError();
    ASSERT_NO_FATAL_FAILURE(Dispatch("GrowNodeByInput", {{"layerIndex", 0}, {"afterNode", 0}, {"parameterIndex", index}}));
    ASSERT_NO_FATAL_FAILURE(Dispatch("SetParameter", {{"parameterIndex", index}, {"value", 2.5}}));
    ASSERT_TRUE(TicksUntil([&] { return !app_->IsRecipePicturePending(); }, ShaderBuilds())) << app_->LastEditorError();
    ASSERT_EQ(Ticks(2), TickStatus::Running);
    const auto& preview = app_->LastPreviewParameterValues();
    ASSERT_EQ(preview.size(), index + 1u);
    EXPECT_FLOAT_EQ(preview[index], 2.5f);
    EXPECT_EQ(preview, app_->LastBakeSnapshot().parameterValues);
    auto* scene = static_cast<Vixen::RenderGraph::BodyOctreeSceneNode*>(
        app_->GetRenderGraph()->GetInstanceByName("body_octree_scene"));
    ASSERT_NE(scene, nullptr);
    EXPECT_FALSE(std::ranges::search(scene->GetHostRecipeValues(), preview).empty());
}

TEST_F(EditorSession, InputValuesGoLiveTogetherWithTheProgramThatReadsThem) {
    using namespace Vixen::SVO::Recipe;
    constexpr uint32_t recipe = 0x50425546u;
    const auto reading = [](int input, std::vector<float> defaults) {   // reads the inputs up to this one
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        entry.bytecode = {ParityCorpus::readParamOp(input), ParityCorpus::sphere(glm::vec3(0.0f), 0.5f),
                          ParityCorpus::mathMaxOp()};
        entry.parameterValues = std::move(defaults);
        return entry;
    };
    const auto& scene = *static_cast<Vixen::RenderGraph::BodyOctreeSceneNode*>(
        app_->GetRenderGraph()->GetInstanceByName("body_octree_scene"));
    const auto inUse = [&](const std::vector<float>& defaults) {
        return !std::ranges::search(scene.GetRecipeValues(), defaults).empty();
    };
    constexpr auto Ok = Vixen::SVO::RecipeRegistry::RegisterResult::Ok;

    const std::vector<float> eight{8101, 8102, 8103, 8104, 8105, 8106, 8107, 8108};
    ASSERT_EQ(app_->RegisterProceduralRecipe(recipe, reading(7, eight)), Ok);
    app_->RecompileProceduralShader();
    ASSERT_TRUE(TicksUntil([&] { return !app_->IsRecipePicturePending(); }, ShaderBuilds()));
    ASSERT_EQ(Ticks(2), TickStatus::Running);
    ASSERT_TRUE(inUse(eight));

    const std::vector<float> two{8201, 8202};
    app_->HoldProceduralShaderSwapForTest(true);
    ASSERT_EQ(app_->ReplaceProceduralRecipe(recipe, reading(1, two)), Ok);
    app_->RecompileProceduralShader();
    ASSERT_TRUE(TicksUntil([&] { return scene.staged != nullptr; }, ShaderBuilds())) << "the new shader is not being built";
    ASSERT_EQ(Ticks(5), TickStatus::Running);
    EXPECT_TRUE(inUse(eight)) << "the shader in use reads eight values";
    EXPECT_FALSE(inUse(two));
    app_->HoldProceduralShaderSwapForTest(false);
    ASSERT_TRUE(TicksUntil([&] { return !app_->IsRecipePicturePending(); }, ShaderBuilds()));
    ASSERT_EQ(Ticks(2), TickStatus::Running);
    EXPECT_TRUE(inUse(two));
    EXPECT_FALSE(inUse(eight));

    const std::vector<float> others{8301, 8302};
    // A same-shape edit still publishes a new table. It reuses the reader.
    auto* reader = app_->GetRenderGraph()->GetInstanceByName("compute_shader_lib");
    ASSERT_NE(reader, nullptr);
    using C = Vixen::RenderGraph::ShaderLibraryNodeConfig;
    const auto bundle = [&] { return reader->GetOutput(C::SHADER_DATA_BUNDLE.index, 0)
        ->GetHandle<C::SHADER_DATA_BUNDLE_Slot::Type>(); };
    const auto before = bundle();
    ASSERT_NE(before, nullptr);
    ASSERT_EQ(app_->ReplaceProceduralRecipe(recipe, reading(1, others)), Ok);
    app_->RecompileProceduralShader();
    ASSERT_TRUE(TicksUntil([&] { return !app_->IsRecipePicturePending(); }, ShaderBuilds()));
    EXPECT_EQ(before, bundle());
    EXPECT_TRUE(inUse(others));
    EXPECT_FALSE(inUse(two));
}

TEST_F(EditorSession, AnIndexThatIsNoIndexDoesNotMeanTheFirstOne) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:first") << app_->LastEditorError();
    const uint32_t layers = app_->DocumentModel().LayerCount();
    const std::string input = app_->DocumentModel().ParameterName(0u);
    for (const int64_t index : {int64_t{-1}, int64_t{1} << 32}) {
        ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", index}}));
        ASSERT_NO_FATAL_FAILURE(Dispatch("DuplicateLayer", {{"layerIndex", index}}));
        EXPECT_EQ(app_->DocumentModel().LayerCount(), layers) << index;
        ASSERT_NO_FATAL_FAILURE(Dispatch("RenameParameter", {{"parameterIndex", index}, {"name", "other"}}));
        EXPECT_EQ(app_->DocumentModel().ParameterName(0u), input) << index;
        EXPECT_FALSE(app_->LastEditorError().empty()) << index;
    }
    EXPECT_FALSE(app_->DocumentModel().HasUnsavedChanges());
}

// A refused close is an answer to that one request. It must not let the next action discard the changes unasked.
TEST_F(EditorSession, ARefusedRequestDoesNotAllowADifferentOne) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", 0}}));
    ASSERT_FALSE(app_->MayCloseWindow());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    EXPECT_EQ(app_->OpenRecipeId(), "") << "opening a recipe discarded the changes";
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:second"}}));
    EXPECT_EQ(app_->OpenRecipeId(), "") << "opening another recipe discarded the changes";
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:second"}}));
    EXPECT_EQ(app_->OpenRecipeId(), "probe:second") << app_->LastEditorError();
}

// Both recipes count their revisions from the same start, so an equal number must not stand for an equal edit.
TEST_F(EditorSession, AnAnswerForOneRecipeDoesNotCountForTheNext) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:first") << app_->LastEditorError();
    for (const char* next : {"probe:second", "probe:first"}) {
        ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", 0}}));
        const std::string open = app_->OpenRecipeId();
        ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", next}}));
        ASSERT_EQ(app_->OpenRecipeId(), open) << "the changes of " << open << " were discarded";
        ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", next}}));
        ASSERT_EQ(app_->OpenRecipeId(), next) << app_->LastEditorError();
    }
    ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", 0}}));
    EXPECT_FALSE(app_->MayCloseWindow());
}

// Another program saves the text of the open recipe: the editor shows it without being asked, and the camera stays.
TEST_F(EditorSession, ATextSavedByAnotherProgramIsShown) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:first") << app_->LastEditorError();
    const float distance = CameraDistance();
    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "name: bulge,", "name: knob,"));
    ASSERT_TRUE(TicksUntil([&] { return app_->DocumentModel().LayerName(1) == "knob"; }, PackTexts())) << app_->LastEditorError();
    EXPECT_FALSE(app_->DocumentModel().HasUnsavedChanges());
    EXPECT_FLOAT_EQ(CameraDistance(), distance);

    // A text that does not compile is reported, and the last good document stays.
    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "name: knob,", "name: ,"));
    ASSERT_TRUE(TicksUntil([&] { return app_->LastEditorError().find("first.vxdt:") != std::string::npos; }, PackTexts()));
    EXPECT_EQ(app_->DocumentModel().LayerName(1), "knob");
}

TEST_F(EditorSession, ATextSavedByAnotherProgramDoesNotDiscardChanges) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:first") << app_->LastEditorError();
    ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", 0}}));
    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "name: bulge,", "name: knob,"));
    ASSERT_TRUE(TicksUntil([&] { return app_->LastEditorError().find("changed outside the editor") != std::string::npos; }, PackTexts()));
    EXPECT_EQ(app_->DocumentModel().LayerName(1), "bulge");
    EXPECT_TRUE(app_->DocumentModel().HasUnsavedChanges());
}

// A save marks the document saved at once and is refused later, because the text changed. The changes have to
// survive the time between.
TEST_F(EditorSession, SavingWhileATextCompilesKeepsTheChanges) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:first") << app_->LastEditorError();
    ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", 0}}));
    const uint32_t mask = app_->DocumentModel().EnabledMask();
    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "name: bulge,", "name: knob,"));
    // A request takes a frame, and a compile can end within one. The frame after the look answers the save before it
    // looks for a finished compile.
    ASSERT_TRUE(TicksUntil([&] { return app_->IsTextCompileRunning(); }, PackTexts()));
    ASSERT_NO_FATAL_FAILURE(Dispatch("Save", Json::object()));
    ASSERT_TRUE(TicksUntil([&] { return !app_->IsTextSaveRunning(); }, PackTexts()));
    ASSERT_EQ(Ticks(2), TickStatus::Running);
    EXPECT_EQ(app_->DocumentModel().LayerName(1), "bulge");
    EXPECT_EQ(app_->DocumentModel().EnabledMask(), mask);
    EXPECT_TRUE(app_->DocumentModel().HasUnsavedChanges());
}

// The pack build writes at most four calls, one inside another, into a recipe. The editor has to stop at the same number.
TEST_F(EditorSession, RecipesCanCallEachOtherFourDeepAndNotFive) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    const auto recipes = directory_ / "pack" / "recipes";
    for (int i = 0; i <= 5; ++i) {
        std::ofstream text(recipes / ("chain" + std::to_string(i) + ".vxdt"));
        text << "{\n  format: 5,\n  layer: { id: 1, name: body, kind: Graph, op: Union, enabled: true, blendRadius: 0,\n"
                "    program: [ { Sphere: { center: [" << i << ", 0, 0], radius: 1 } } ] },\n";
        if (i > 0)
            text << "  layer: { id: 2, name: called, kind: Graph, op: Union, enabled: true, blendRadius: 0,\n"
                    "    program: [ { InvokeRecipe: { callee: \"probe:chain" << i - 1 << "\" } } ] },\n";
        text << "}\n";
    }
    ASSERT_TRUE(app_->ConfigurePack((directory_ / "pack").string(), (directory_ / "pack" / "schemas.json").string()))
        << app_->LastEditorError();

    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:chain4"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:chain4");
    EXPECT_EQ(app_->LastEditorError(), "");

    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:chain5"}}));
    EXPECT_NE(app_->LastEditorError().find("5 calls, one inside another; at most 4"), std::string::npos)
        << app_->LastEditorError();
}

// first calls second. One save of both texts, where second does not compile, still shows the change of first.
TEST_F(EditorSession, ABrokenReferenceDoesNotHideTheOpenRecipesChange) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "format: 2,", "format: 4,"));
    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "{ Box: { b: [1, 1, 1] } }",
                                          "{ InvokeRecipe: { callee: \"probe:second\" } }"));
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_EQ(app_->OpenRecipeId(), "probe:first") << app_->LastEditorError();
    ASSERT_EQ(app_->LastEditorError(), "");

    ASSERT_NO_FATAL_FAILURE(ReplaceInText("second", "name: bulge,", "name: ,"));
    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "name: bulge,", "name: knob,"));
    ASSERT_TRUE(TicksUntil([&] { return app_->LastEditorError().find("second.vxdt:") != std::string::npos; }, PackTexts()));
    EXPECT_EQ(app_->DocumentModel().LayerName(1), "knob");

    ASSERT_NO_FATAL_FAILURE(ReplaceInText("second", "name: ,", "name: bulge,"));
    ASSERT_TRUE(TicksUntil([&] { return app_->LastEditorError().empty(); }, PackTexts())) << app_->LastEditorError();
    EXPECT_EQ(app_->DocumentModel().LayerName(1), "knob");
}

// Every document counts its revisions from the start. The picture of an edited recipe has a higher number than the
// recipe that is opened next, and must not pass for its picture.
TEST_F(EditorSession, ThePictureOfOneRecipeDoesNotCountForTheNext) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", 0}}));
    ASSERT_NO_FATAL_FAILURE(Dispatch("ToggleLayer", {{"layerIndex", 0}}));
    ASSERT_TRUE(PictureIsLive());
    ASSERT_NO_FATAL_FAILURE(OpenRecipeBehindTheView("probe:boulder"));
    const Json state = EditorState();
    ASSERT_LT(state.at("previewRevisionPresented").get<uint64_t>(), state.at("previewRevisionRequested").get<uint64_t>())
        << "the picture of probe:first is reported as the picture of probe:boulder";
    ASSERT_TRUE(ShowNextPicture());
    EXPECT_TRUE(PictureIsLive());
}

// The shader of a new recipe can compile for a long time. Until it is live the view shows the previous recipe, so the
// previous bounds and camera have to stay, and the status line says so.
TEST_F(EditorSession, ThePreviousRecipeKeepsItsBoundsAndCameraUntilTheNextIsLive) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_TRUE(PictureIsLive());
    const auto version = app_->RecipeProgramVersion();
    const uint64_t body = app_->BodyInstanceEpoch();
    const glm::vec3 camera = CameraPosition();

    ASSERT_NO_FATAL_FAILURE(OpenRecipeBehindTheView("probe:boulder"));
    // F asks for the new recipe, so it has to wait for the picture as well.
    ASSERT_NO_FATAL_FAILURE(Dispatch("FrameAsset", Json::object()));
    EXPECT_EQ(app_->RecipeProgramVersion(), version);
    EXPECT_EQ(app_->BodyInstanceEpoch(), body) << "the previous recipe is drawn in the bounds of the next one";
    EXPECT_LT(glm::length(CameraPosition() - camera), 1e-3f) << "the camera frames a recipe that is not shown";
    EXPECT_NE(EditorState().value("statusLine", "").find("previous picture"), std::string::npos)
        << "the status line does not say that the view shows the previous recipe";

    ASSERT_TRUE(ShowNextPicture());
    EXPECT_GT(app_->RecipeProgramVersion(), version);
    EXPECT_NE(app_->BodyInstanceEpoch(), body);
    EXPECT_GT(glm::length(CameraPosition() - camera), 1.0f);
    ASSERT_TRUE(PictureIsLive());
    EXPECT_EQ(EditorState().value("statusLine", "").find("previous picture"), std::string::npos);
}

TEST_F(EditorSession, RecipeEditsSurviveAnUnrelatedRejection) {
    const auto capture = [&](const char* name) {
        const char* root = std::getenv("VIXEN_RECIPE_EDIT_PICTURES");
        if (!root) return;
        std::string error;
        const auto scene = std::filesystem::path(root) / (std::string("scene-") + name);
        ASSERT_TRUE(app_->CaptureFrameToPng(scene.string(), error)) << error;
        const auto reply = Answer(client_.Send("appflow.readback",
            {{"selection", {{"type", "fullFrame"}}}, {"format", "png"}}));
        ASSERT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 400);
        const auto bytes = DecodeBase64(reply.at("result").at("pixelsBase64").get_ref<const std::string&>());
        ASSERT_EQ(bytes.substr(1, 3), "PNG");
        std::ofstream out(std::filesystem::path(root) / name, std::ios::binary);
        ASSERT_TRUE(out.write(bytes.data(), bytes.size()));
    };

    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_TRUE(PictureIsLive());
    const auto original = app_->RecipeProgramVersion();
    ASSERT_NO_FATAL_FAILURE(capture("before.png"));
    app_->HoldProceduralShaderSwapForTest(true);
    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "b: [1, 1, 1]", "b: [2, 0.5, 1]"));
    ASSERT_TRUE(TicksUntil([&] { return app_->IsProceduralShaderSwapPending(); }, PackTexts()));
    ASSERT_NO_FATAL_FAILURE(capture("held.png"));
    EXPECT_EQ(app_->RecipeProgramVersion(), original);
    ASSERT_TRUE(ShowNextPicture());
    ASSERT_TRUE(PictureIsLive());
    const auto changed = app_->RecipeProgramVersion();
    ASSERT_GT(changed, original);
    ASSERT_NO_FATAL_FAILURE(capture("changed.png"));

    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "name: bulge,", "name: ,"));
    ASSERT_TRUE(TicksUntil([&] { return !app_->LastEditorError().empty(); }, PackTexts()));
    ASSERT_NO_FATAL_FAILURE(capture("broken.png"));
    EXPECT_EQ(app_->RecipeProgramVersion(), changed);

    // The editor maps open documents to one preview slot. Reject a distinct
    // renderer id too, so the next save cannot simply overwrite that draft.
    constexpr uint32_t other = 0x50425546u;
    Vixen::SVO::RecipeRegistry::RecipeEntry row;
    row.bytecode = {Vixen::SVO::Recipe::ParityCorpus::sphere(glm::vec3(0), 1)};
    ASSERT_EQ(app_->RegisterProceduralRecipe(other, row), Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
    SetEnv("VIXEN_EDITOR_FORCE_RECIPE_COMPILE_FAILURE", "1");
    app_->RecompileProceduralShader();
    SetEnv("VIXEN_EDITOR_FORCE_RECIPE_COMPILE_FAILURE", "0");
    ASSERT_EQ(app_->Tick(), TickStatus::Running);
    ASSERT_FALSE(app_->RecipeEditError(other).empty());
    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "name: ,", "name: bulge,"));
    ASSERT_NO_FATAL_FAILURE(ReplaceInText("first", "b: [2, 0.5, 1]", "b: [0.5, 2, 1]"));
    ASSERT_TRUE(TicksUntil([&] { return app_->LastEditorError().empty(); }, PackTexts()));
    ASSERT_TRUE(PictureIsLive());
    ASSERT_GT(app_->RecipeProgramVersion(), changed);
    EXPECT_FALSE(app_->RecipeEditError(other).empty());
    EXPECT_EQ(app_->ProceduralRecipes().Get(other), nullptr);
    ASSERT_NO_FATAL_FAILURE(capture("independent.png"));

    // Correct the rejected row, then supersede it between submission and
    // publication. Flush must analyse the latest radius before accepting it.
    constexpr auto ok = Vixen::SVO::RecipeRegistry::RegisterResult::Ok;
    app_->HoldProceduralShaderSwapForTest(true);
    ASSERT_EQ(app_->ReplaceProceduralRecipe(other, row), ok);
    app_->RecompileProceduralShader();
    row.bytecode = {Vixen::SVO::Recipe::ParityCorpus::sphere(glm::vec3(0), 3)};
    ASSERT_EQ(app_->ReplaceProceduralRecipe(other, row), ok);
    app_->HoldProceduralShaderSwapForTest(false);
    app_->FlushProceduralShaderSwap();
    ASSERT_TRUE(app_->RecipeEditError(other).empty());
    const auto* fixed = app_->ProceduralRecipes().Get(other);
    ASSERT_NE(fixed, nullptr);
    EXPECT_FLOAT_EQ(fixed->bytecode.front().data[3], 3.0f);
    EXPECT_GE(fixed->boundRadius, 3.0f);
}

TEST_F(EditorSession, FailedShaderActivationKeepsThePreviousPictureAndAllowsRetry) {
    CheckPublicationRollback(true);
}

TEST_F(EditorSession, FailedLivePublicationKeepsThePreviousPictureAndAllowsRetry) {
    CheckPublicationRollback(false);
}

void EditorSession::CheckPublicationRollback(bool rebuildReaders) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    // The original sphere now runs as data. Exercise every reader failure
    // with a cylinder, which still requires a whole shader replacement.
    if (rebuildReaders) {
        ASSERT_NO_FATAL_FAILURE(ReplaceInText("boulder", "Sphere: { center: [32, 32, 32], radius: 14 }",
                                              "Cylinder: { height: 14, radius: 7 }"));
    }
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_TRUE(PictureIsLive());
    const auto version = app_->RecipeProgramVersion();
    const auto epoch = app_->BodyInstanceEpoch();
    const auto shown = BodyRectangle();
    ASSERT_FALSE(shown.is_null());

    // The body rectangle alone would miss a shadow reader left on new code.
    using Bundle = std::shared_ptr<ShaderManagement::ShaderDataBundle>;
    const auto bundle = [&](const char* name) -> Bundle {
        using C = Vixen::RenderGraph::ShaderLibraryNodeConfig;
        auto* node = app_->GetRenderGraph()->GetInstanceByName(name);
        auto* output = node ? node->GetOutput(C::SHADER_DATA_BUNDLE.index, 0) : nullptr;
        return output && output->IsValid() ? output->GetHandle<C::SHADER_DATA_BUNDLE_Slot::Type>() : nullptr;
    };
    const auto shaders = [&] {
        return std::array{bundle("compute_shader_lib"), bundle("shadow_ray_trace_shader_lib"),
                          bundle("shadow_visibility_wave_shader_lib")};
    };
    const auto previous = shaders();
    const auto builds = app_->RecipeShaderBuildCount();
    for (const auto& reader : previous) ASSERT_NE(reader, nullptr);

    ASSERT_NO_FATAL_FAILURE(OpenRecipeBehindTheView("probe:boulder"));
    for (const auto step : {"bake stream", "outline rows", "readers", "emitters",
                            "bounds", "LOD rows", "acceptance", "activation"}) {
        const std::string_view stage(step);
        if (!rebuildReaders && (stage == "readers" || stage == "acceptance" || stage == "activation")) continue;
        SCOPED_TRACE(step);
        app_->FailNextRecipePublicationForTest(step);
        if (app_->IsProceduralShaderSwapPending()) {
            ASSERT_TRUE(ShowNextPicture());
        } else {
            // Retry this same edit. Its preview fence already records the
            // previous rejection, so wait for the new request itself.
            app_->RecompileProceduralShader();
            app_->FlushProceduralShaderSwap();
            ASSERT_FALSE(app_->IsProceduralShaderSwapPending());
        }
        ASSERT_TRUE(app_->RecipeFaultFiredForTest());
        EXPECT_EQ(app_->RecipeProgramVersion(), version);
        EXPECT_EQ(app_->BodyInstanceEpoch(), epoch);
        EXPECT_EQ(shaders(), previous);
        EXPECT_FALSE(app_->RecipePreviewSucceeded(app_->RecipeEditSerial()));
        EXPECT_EQ(BodyRectangle(), shown);
    }

    if (!rebuildReaders) {
        app_->RecompileProceduralShader();
        app_->FlushProceduralShaderSwap();
        ASSERT_TRUE(PictureIsLive());
        EXPECT_TRUE(app_->RecipePreviewSucceeded(app_->RecipeEditSerial()));
        EXPECT_GT(app_->RecipeProgramVersion(), version);
        EXPECT_NE(app_->BodyInstanceEpoch(), epoch);
        EXPECT_EQ(app_->RecipeShaderBuildCount(), builds);
        EXPECT_EQ(shaders(), previous);
        return;
    }
    ASSERT_NO_FATAL_FAILURE(Dispatch("CreatePrimitiveLayer", {{"primitive", "Sphere"}}));
    ASSERT_TRUE(PictureIsLive());
    EXPECT_GT(app_->RecipeProgramVersion(), version);
    EXPECT_GT(app_->RecipeShaderBuildCount(), builds);
    const auto current = shaders();
    for (size_t i = 0; i < current.size(); ++i) {
        EXPECT_NE(current[i], nullptr);
        EXPECT_NE(current[i], previous[i]);
    }
}

// A cut-out of the body has to fit the body in the picture, not the document that is still compiling.
TEST_F(EditorSession, ACutOutOfTheBodyFitsTheRecipeThatIsShown) {
    ASSERT_NO_FATAL_FAILURE(OpenPack());
    ASSERT_NO_FATAL_FAILURE(Dispatch("OpenRecipe", {{"recipeId", "probe:first"}}));
    ASSERT_TRUE(PictureIsLive());
    const Json shown = BodyRectangle();
    ASSERT_FALSE(shown.is_null());
    ASSERT_NO_FATAL_FAILURE(OpenRecipeBehindTheView("probe:boulder"));
    EXPECT_EQ(BodyRectangle(), shown);
    ASSERT_TRUE(ShowNextPicture());
}

}  // namespace
