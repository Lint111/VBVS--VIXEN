// test_ui_composition_host.cpp — headless proof of the M-ui multi-document composition mechanics
// (relational vertical slice, step-6 M-ui). No GPU/Vulkan: a null RenderInterface over a bare
// Rml::Context exercises exactly the ops UIRenderNode::IUiCompositionHost::Mount/Unmount perform —
// the spike's proven mount/unmount/isolated-namespace/degenerate-layout checks, now as REAL tests.
//
// Testing UIRenderNode's methods directly is impractical headless (its context_ is created in the
// Vulkan-bound CompileImpl), so these tests drive the SAME Rml::Context ops the host runs, plus the
// real BuildingInspectorView binding + building_inspector.rml parse. Like test_ui_hud_smoke, this
// target links RmlUi but NOT gaia, so including BuildingInspectorView.h is ODR-safe.

#include <gtest/gtest.h>

#include <RmlUi/Core.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/RenderInterface.h>
#include <RmlUi/Core/SystemInterface.h>
#include <RmlUi/Core/Types.h>

#include "graph/BuildingInspectorView.h"
#include "graph/HudView.h"
#include "Ui/PanelLayoutView.h"
#include "Ui/UiDocumentMounts.h"
#include "Ui/UiElementRect.h"
#include "Ui/VixenRmlSystemInterface.h"
#include "Text/RmlFontEngine.h"
#include "UiTestAssets.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

// Draws nothing; it keeps the colour of each geometry in the order it is drawn.
class NullRenderInterface2 final : public Rml::RenderInterface {
public:
    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int>) override {
        colours_.push_back(vertices.empty() ? Rml::ColourbPremultiplied() : vertices[0].colour);
        return colours_.size();
    }
    void RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f, Rml::TextureHandle) override {
        drawn.push_back(colours_[geometry - 1]);
    }
    void ReleaseGeometry(Rml::CompiledGeometryHandle) override {}
    void EnableScissorRegion(bool) override {}
    void SetScissorRegion(Rml::Rectanglei) override {}
    Rml::TextureHandle LoadTexture(Rml::Vector2i&, const Rml::String&) override { return 0; }
    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte>, Rml::Vector2i) override { return 0; }
    void ReleaseTexture(Rml::TextureHandle) override {}

    std::vector<Rml::ColourbPremultiplied> drawn;

private:
    std::vector<Rml::ColourbPremultiplied> colours_;
};

class UiCompositionHostTest : public ::testing::Test {
protected:
    void SetUp() override {
        // assets/ui is staged beside the executable; do not depend on the caller's working directory.
        Vixen::TestSupport::EnterExecutableDirectory();
        Rml::SetSystemInterface(&sysIface_);
        Rml::SetRenderInterface(&renderIface_);
        Rml::SetFontEngineInterface(&fontEngine_);
        Rml::SetFileInterface(reloader_.FileInterface());
        ASSERT_TRUE(Rml::Initialise());
        Rml::LoadFontFace("assets/ui/LatoLatin-Regular.ttf");
        ctx_ = Rml::CreateContext("composition_host", Rml::Vector2i(1280, 720));
        ASSERT_NE(ctx_, nullptr);
    }
    void TearDown() override {
        if (ctx_) Rml::RemoveContext("composition_host");
        ctx_ = nullptr;
        Rml::Shutdown();
    }
    // A document file for a mount; `body` is the style of its body.
    std::string WriteDocument(const std::string& name, const std::string& body, const std::string& content = "<div>text</div>") {
        const auto path = std::filesystem::path(testing::TempDir()) / name;
        std::ofstream(path) << "<rml><head><style>body { " << body << " } div { position: absolute; left: 10px; top: 10px; }"
                               "</style></head><body>" << content << "</body></rml>";
        return path.string();
    }
    static constexpr const char* kStretched = "position: absolute; top: 0; left: 0; right: 0; bottom: 0;";

    Vixen::Ui::VixenRmlSystemInterface sysIface_;
    Vixen::RenderGraph::UiDocumentReloader reloader_{sysIface_};
    Vixen::RenderGraph::UiDocumentMounts mounts_{reloader_};
    NullRenderInterface2 renderIface_;
    Vixen::Text::RmlFontEngine fontEngine_;
    Rml::Context* ctx_ = nullptr;
};

// The building_inspector.rml fragment loads, its "building" model binds via BuildingInspectorView,
// and SetBuilding's pushed values resolve into the rendered document. This is the fragment + view
// half of the M-ui deliverable, exercised through the real production API path (Register/SetBuilding).
TEST_F(UiCompositionHostTest, BuildingInspectorFragmentLoadsAndBindsResolve) {
    Vixen::App::BuildingInspectorView view;
    Rml::DataModelConstructor c = ctx_->CreateDataModel(view.ModelName());
    ASSERT_TRUE(static_cast<bool>(c));
    view.Register(c);
    Rml::DataModelHandle model = c.GetModelHandle();
    ASSERT_TRUE(static_cast<bool>(model));

    Rml::ElementDocument* doc = ctx_->LoadDocument("assets/ui/building_inspector.rml");
    ASSERT_NE(doc, nullptr) << "building_inspector.rml failed to load";
    doc->Show();

    // Not degenerate: the body must stretch to the context (the host's own mount validation).
    EXPECT_GT(doc->GetOffsetWidth(), 0.0f);
    EXPECT_GT(doc->GetOffsetHeight(), 0.0f);

    Vixen::App::BuildingInspectorIn in;
    in.present = true;
    in.defId = "core:power_plant";
    in.ownerName = "faction:42";
    in.isOwnerViewer = true;
    in.powerGenerated = 4000.0f;
    in.powerImpact = 2;   // Halted
    in.laborSupply = 12.0f;
    view.SetBuilding(in);

    ctx_->Update();
    Rml::String inner = doc->GetInnerRML();
    EXPECT_NE(inner.find("core:power_plant"), Rml::String::npos) << inner;
    EXPECT_NE(inner.find("4000"), Rml::String::npos) << inner;
    EXPECT_NE(inner.find("Halted"), Rml::String::npos) << inner;
    EXPECT_NE(inner.find("You own this"), Rml::String::npos)
        << "IsOwnerViewer=true should show the ownership affordance: " << inner;
}

// isOwnerViewer=false hides the ownership affordance (the §5 visibility gate).
TEST_F(UiCompositionHostTest, NonOwnerHidesOwnershipAffordance) {
    Vixen::App::BuildingInspectorView view;
    Rml::DataModelConstructor c = ctx_->CreateDataModel(view.ModelName());
    ASSERT_TRUE(static_cast<bool>(c));
    view.Register(c);
    Rml::ElementDocument* doc = ctx_->LoadDocument("assets/ui/building_inspector.rml");
    ASSERT_NE(doc, nullptr);
    doc->Show();

    Vixen::App::BuildingInspectorIn in;
    in.present = true;
    in.defId = "core:smelter";
    in.isOwnerViewer = false;
    view.SetBuilding(in);
    ctx_->Update();

    // data-if keeps the element in the DOM but sets display:none when the condition is false, so the
    // affordance is HIDDEN, not removed. Assert the .owned element is not visible (the §5 gate) rather
    // than absence of its text, which RmlUi leaves in the (hidden) inner RML.
    Rml::Element* owned = doc->QuerySelector(".owned");
    ASSERT_NE(owned, nullptr);
    EXPECT_FALSE(owned->IsVisible())
        << "IsOwnerViewer=false must HIDE the ownership affordance (data-if display:none)";

    // And with the owner viewing, it becomes visible.
    in.isOwnerViewer = true;
    view.SetBuilding(in);
    ctx_->Update();
    EXPECT_TRUE(owned->IsVisible())
        << "IsOwnerViewer=true must SHOW the ownership affordance";
}

// The inspector fragment mounts BESIDE a separate "hud" model in the same context, in an isolated
// data-model namespace — both documents live simultaneously, neither model's variables collide.
// This is the load-bearing composition finding (spike §2): N documents / N models per context.
TEST_F(UiCompositionHostTest, TwoDocumentsCoexistInIsolatedNamespaces) {
    // Primary "hud" document + model.
    Vixen::App::HudView hud;
    Rml::DataModelConstructor hc = ctx_->CreateDataModel(hud.ModelName());
    ASSERT_TRUE(static_cast<bool>(hc));
    hud.Register(hc);
    Rml::ElementDocument* hudDoc = ctx_->LoadDocument("assets/ui/hud.rml");
    ASSERT_NE(hudDoc, nullptr);
    hudDoc->Show();

    // Second "building" document + model — the mount.
    Vixen::App::BuildingInspectorView bview;
    Rml::DataModelConstructor bc = ctx_->CreateDataModel(bview.ModelName());
    ASSERT_TRUE(static_cast<bool>(bc)) << "the 'building' model must construct alongside 'hud'";
    bview.Register(bc);
    Rml::ElementDocument* bDoc = ctx_->LoadDocument("assets/ui/building_inspector.rml");
    ASSERT_NE(bDoc, nullptr);
    bDoc->Show();

    // Both documents are in the context and alive (the spike's hudDocAlive-style check for both).
    EXPECT_EQ(ctx_->GetNumDocuments(), 2);
    EXPECT_GT(hudDoc->GetOffsetWidth(), 0.0f);
    EXPECT_GT(bDoc->GetOffsetWidth(), 0.0f);

    // Drive each independently — the isolated namespaces don't interfere.
    hud.SetHudView(99, 7, 0, 0, {}, {});
    Vixen::App::BuildingInspectorIn in; in.present = true; in.defId = "core:battery";
    bview.SetBuilding(in);
    ctx_->Update();

    EXPECT_NE(hudDoc->GetInnerRML().find("99"), Rml::String::npos);
    EXPECT_NE(bDoc->GetInnerRML().find("core:battery"), Rml::String::npos);
}

// A duplicate data-model name is rejected by RmlUi (CreateDataModel returns a falsy constructor) —
// exactly the namespace-collision the host's Mount validates up front rather than half-mounting.
TEST_F(UiCompositionHostTest, DuplicateModelNameIsRejected) {
    Rml::DataModelConstructor first = ctx_->CreateDataModel("building");
    ASSERT_TRUE(static_cast<bool>(first));
    Rml::DataModelConstructor dup = ctx_->CreateDataModel("building");
    EXPECT_FALSE(static_cast<bool>(dup))
        << "a second CreateDataModel with a live name must fail (the host rejects the mount)";
}

// A degenerate document (body with only an out-of-flow child, no stretch) collapses to 0×0 and
// renders nothing — the exact case the host's Mount rejects (spike §4: RmlUi does not warn).
TEST_F(UiCompositionHostTest, DegenerateLayoutIsDetectable) {
    const Rml::String degenerate = R"(
<rml><head><title>bad</title></head>
<body><div style="position:absolute; right:0; bottom:0; width:10px; height:10px;">x</div></body>
</rml>)";
    Rml::ElementDocument* doc = ctx_->LoadDocumentFromMemory(degenerate);
    ASSERT_NE(doc, nullptr);
    doc->Show();
    ctx_->Update();
    // The un-stretched body collapses; the host's offset-size check catches this.
    EXPECT_TRUE(doc->GetOffsetWidth() <= 0.0f || doc->GetOffsetHeight() <= 0.0f)
        << "a body with only out-of-flow children should collapse (host rejects such a mount)";
}

// Unmount ops (UnloadDocument + RemoveDataModel) leave the context clean and let the same model
// name be remounted — the transactional lifecycle the host relies on (spike §3/§5).
TEST_F(UiCompositionHostTest, UnmountThenRemountSucceeds) {
    {
        Vixen::App::BuildingInspectorView v;
        Rml::DataModelConstructor c = ctx_->CreateDataModel(v.ModelName());
        ASSERT_TRUE(static_cast<bool>(c));
        v.Register(c);
        Rml::ElementDocument* doc = ctx_->LoadDocument("assets/ui/building_inspector.rml");
        ASSERT_NE(doc, nullptr);
        doc->Show();
        EXPECT_EQ(ctx_->GetNumDocuments(), 1);
        // Unmount.
        ctx_->UnloadDocument(doc);
        ctx_->RemoveDataModel(v.ModelName());
        ctx_->Update();   // deferred document destroy runs here
        EXPECT_EQ(ctx_->GetNumDocuments(), 0);
    }
    // Remount the same model name — succeeds because the prior mount was fully torn down.
    Vixen::App::BuildingInspectorView v2;
    Rml::DataModelConstructor c2 = ctx_->CreateDataModel(v2.ModelName());
    EXPECT_TRUE(static_cast<bool>(c2)) << "remount after a clean unmount must succeed";
    v2.Register(c2);
    Rml::ElementDocument* doc2 = ctx_->LoadDocument("assets/ui/building_inspector.rml");
    ASSERT_NE(doc2, nullptr);
    doc2->Show();
    EXPECT_EQ(ctx_->GetNumDocuments(), 1);
}

// The host removes a view's data model with its last document. The view is the consumer's and lives on: whatever it sets
// afterwards must not reach the removed model (run under AddressSanitizer).
TEST_F(UiCompositionHostTest, AViewCanBeSetAfterItsDocumentIsRefused) {
    Vixen::App::BuildingInspectorView view;
    ASSERT_FALSE(mounts_.Mount(*ctx_, 1, view, WriteDocument("not_stretched.rml", ""), nullptr));
    ctx_->Update();
    Vixen::App::BuildingInspectorIn in;
    in.present = true;
    view.SetBuilding(in);
}

// The same for the dock's own view, which the panel dock fills after every layout change.
TEST_F(UiCompositionHostTest, TheDockCanBePlacedAfterItsDocumentIsRefused) {
    Vixen::RenderGraph::PanelLayoutView view;
    ASSERT_FALSE(mounts_.Mount(*ctx_, 1, view, WriteDocument("dock_not_stretched.rml", ""), nullptr));
    ctx_->Update();
    Vixen::RenderGraph::PanelDock dock;
    view.Populate(dock, dock.Compute(1280.0f, 720.0f));
}

// Counts what the host tells a view.
class CountingView final : public Vixen::RenderGraph::IView {
public:
    explicit CountingView(std::string model) : model_(std::move(model)) {}
    const char* ModelName() const override { return model_.c_str(); }
    const char* DocumentPath() const override { return ""; }
    void Register(Rml::DataModelConstructor&) override { ++registered; }
    void ModelRemoved() override { ++removed; }
    int registered = 0;
    int removed = 0;

private:
    std::string model_;
};

TEST_F(UiCompositionHostTest, ARefusedDocumentIsNamedAndTheOtherOneStays) {
    CountingView good("good"), bad("bad");
    const auto shown = WriteDocument("shown.rml", kStretched);
    const auto refused = WriteDocument("refused.rml", "");
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, good, shown, nullptr));
    EXPECT_FALSE(mounts_.Mount(*ctx_, 2, bad, refused, nullptr));
    EXPECT_FALSE(mounts_.Mount(*ctx_, 3, bad, refused, nullptr));
    ctx_->Update();

    EXPECT_NE(mounts_.Find(1), nullptr);
    EXPECT_EQ(mounts_.Find(2), nullptr);
    EXPECT_EQ(good.removed, 0);
    EXPECT_EQ(bad.removed, bad.registered);
    ASSERT_EQ(mounts_.Refusals().size(), 1u) << "the same reason is kept once";
    EXPECT_EQ(mounts_.Refusals()[0].document, refused);
    EXPECT_EQ(mounts_.Refusals()[0].model, "bad");
    EXPECT_FALSE(mounts_.Refusals()[0].cause.empty());
    EXPECT_FALSE(mounts_.Refusals()[0].fix.empty());

    WriteDocument("refused.rml", kStretched);
    EXPECT_TRUE(mounts_.Mount(*ctx_, 4, bad, refused, nullptr));
    EXPECT_TRUE(mounts_.Refusals().empty()) << "a document that is shown now has no reason left";
}

TEST_F(UiCompositionHostTest, ASharedViewIsToldWithItsLastDocument) {
    CountingView view("shared");
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, view, WriteDocument("panel_a.rml", kStretched), nullptr));
    ASSERT_TRUE(mounts_.Mount(*ctx_, 2, view, WriteDocument("panel_b.rml", kStretched), nullptr));
    EXPECT_FALSE(mounts_.Mount(*ctx_, 3, view, WriteDocument("panel_c.rml", ""), nullptr));
    mounts_.Unmount(*ctx_, 1);
    EXPECT_EQ(view.registered, 1);
    EXPECT_EQ(view.removed, 0) << "a second document still shows the model";
    mounts_.Unmount(*ctx_, 2);
    EXPECT_EQ(view.removed, 1);
}

TEST_F(UiCompositionHostTest, EveryViewIsToldOnceWhenTheContextGoes) {
    CountingView shared("shared"), other("other");
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, shared, WriteDocument("panel_a.rml", kStretched), nullptr));
    ASSERT_TRUE(mounts_.Mount(*ctx_, 2, shared, WriteDocument("panel_b.rml", kStretched), nullptr));
    ASSERT_TRUE(mounts_.Mount(*ctx_, 3, other, WriteDocument("panel_c.rml", kStretched), nullptr));
    mounts_.ReleaseAll();
    EXPECT_EQ(shared.removed, 1);
    EXPECT_EQ(other.removed, 1);
    EXPECT_EQ(mounts_.Find(1), nullptr);
}

TEST_F(UiCompositionHostTest, ThePrimaryDocumentFollowsTheSameRule) {
    CountingView view("primary");
    Vixen::RenderGraph::UiDocumentWatch watch;
    Rml::DataModelHandle model;
    const auto path = WriteDocument("primary.rml", "");
    EXPECT_EQ(mounts_.LoadPrimary(*ctx_, &view, path, watch, model), nullptr);
    EXPECT_FALSE(static_cast<bool>(model));
    EXPECT_EQ(view.removed, 1);
    ASSERT_EQ(mounts_.Refusals().size(), 1u);
    EXPECT_EQ(mounts_.Refusals()[0].document, path);

    WriteDocument("primary.rml", kStretched);
    EXPECT_NE(mounts_.LoadPrimary(*ctx_, &view, path, watch, model), nullptr);
    EXPECT_TRUE(static_cast<bool>(model));
    EXPECT_EQ(view.removed, 1);
}

// A hot reload to a broken version keeps the old document, its model and its view; a good version replaces it.
TEST_F(UiCompositionHostTest, AReloadToABrokenDocumentAndBackKeepsTheModel) {
    CountingView view("edited");
    const auto path = WriteDocument("edited.rml", kStretched);
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, view, path, nullptr));
    auto* entry = mounts_.Find(1);
    ASSERT_NE(entry, nullptr);
    Rml::ElementDocument* const first = entry->doc;
    std::vector<Vixen::RenderGraph::UiReloadFileResult> results;
    Vixen::RenderGraph::UiDocumentState state;

    WriteDocument("edited.rml", "");
    EXPECT_FALSE(reloader_.Reload(*ctx_, entry->doc, entry->watch, results, state));
    ctx_->Update();
    EXPECT_EQ(entry->doc, first);
    ASSERT_FALSE(results.empty());
    EXPECT_NE(results[0].file.find("edited.rml"), std::string::npos) << results[0].file;

    WriteDocument("edited.rml", kStretched);
    EXPECT_TRUE(reloader_.Reload(*ctx_, entry->doc, entry->watch, results, state));
    ctx_->Update();
    EXPECT_NE(entry->doc, nullptr);
    EXPECT_EQ(view.registered, 1);
    EXPECT_EQ(view.removed, 0);
}

TEST_F(UiCompositionHostTest, AViewCanBeSetAfterItsDocumentIsNotFound) {
    Vixen::App::BuildingInspectorView view;
    ASSERT_FALSE(mounts_.Mount(*ctx_, 1, view, "no_such_document.rml", nullptr));
    ctx_->Update();
    Vixen::App::BuildingInspectorIn in;
    in.present = true;
    view.SetBuilding(in);
}

TEST_F(UiCompositionHostTest, AViewCanBeSetAfterItsDocumentIsUnmounted) {
    Vixen::App::BuildingInspectorView view;
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, view, WriteDocument("stretched.rml", kStretched), nullptr));
    mounts_.Unmount(*ctx_, 1);
    ctx_->Update();
    Vixen::App::BuildingInspectorIn in;
    in.present = true;
    view.SetBuilding(in);
}

// Documents of equal z-index lie in the order they were loaded, for drawing and for the mouse. A document that is loaded
// again keeps its place: the HUD does not jump over the panels, nor a panel over the one mounted after it.
class UiDocumentOrderTest : public UiCompositionHostTest {
protected:
    // A document that covers the whole context in one colour.
    std::string Cover(const std::string& name, const std::string& colour) {
        return WriteDocument(name, std::string(kStretched) + " background-color: " + colour + ";");
    }
    // The covering colours as drawn, back to front, and the document under the mouse.
    std::string DrawnAndHit() {
        ctx_->Update();  // the mouse hits what is laid out
        ctx_->ProcessMouseMove(600, 300, 0);
        renderIface_.drawn.clear();
        ctx_->Render();
        std::string order;
        for (const auto& colour : renderIface_.drawn) {
            if (colour == Rml::ColourbPremultiplied(255, 0, 0)) order += "red ";
            if (colour == Rml::ColourbPremultiplied(0, 255, 0)) order += "green ";
            if (colour == Rml::ColourbPremultiplied(0, 0, 255)) order += "blue ";
        }
        Rml::Element* const hit = ctx_->GetHoverElement();
        Rml::ElementDocument* const document = hit ? hit->GetOwnerDocument() : nullptr;  // the context's root has none
        return order + "| " + (document ? std::filesystem::path(document->GetSourceURL()).filename().string() : "nothing");
    }
    // A document over the left part of the context; the document under it is still under the mouse of DrawnAndHit.
    std::string LeftPanel(const std::string& name, const std::string& colour, int width) {
        return WriteDocument(name, "position: absolute; top: 0; left: 0; bottom: 0; width: " + std::to_string(width) +
                                       "px; background-color: " + colour + ";");
    }
    void Click(int x, int y) {
        ctx_->ProcessMouseMove(x, y, 0);
        ctx_->ProcessMouseButtonDown(0, 0);
        ctx_->ProcessMouseButtonUp(0, 0);
    }
    std::vector<Vixen::RenderGraph::UiReloadFileResult> results_;
    Vixen::RenderGraph::UiDocumentState state_;
};

TEST_F(UiDocumentOrderTest, AReloadedPanelKeepsItsPlace) {
    CountingView below("below"), middle("middle"), above("above");
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, below, Cover("below.rml", "#ff0000"), nullptr));
    ASSERT_TRUE(mounts_.Mount(*ctx_, 2, middle, Cover("middle.rml", "#00ff00"), nullptr));
    ASSERT_TRUE(mounts_.Mount(*ctx_, 3, above, Cover("above.rml", "#0000ff"), nullptr));
    ASSERT_EQ(DrawnAndHit(), "red green blue | above.rml");

    auto* entry = mounts_.Find(1);
    ASSERT_TRUE(reloader_.Reload(*ctx_, entry->doc, entry->watch, results_, state_));
    EXPECT_EQ(DrawnAndHit(), "red green blue | above.rml");
    entry = mounts_.Find(2);
    ASSERT_TRUE(reloader_.Reload(*ctx_, entry->doc, entry->watch, results_, state_));
    EXPECT_EQ(DrawnAndHit(), "red green blue | above.rml");
    entry = mounts_.Find(3);
    ASSERT_TRUE(reloader_.Reload(*ctx_, entry->doc, entry->watch, results_, state_));
    EXPECT_EQ(DrawnAndHit(), "red green blue | above.rml");
}

TEST_F(UiDocumentOrderTest, ARefusedReloadLeavesTheOrder) {
    CountingView below("below"), above("above");
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, below, Cover("below.rml", "#ff0000"), nullptr));
    ASSERT_TRUE(mounts_.Mount(*ctx_, 2, above, Cover("above.rml", "#0000ff"), nullptr));
    WriteDocument("below.rml", "");
    auto* entry = mounts_.Find(1);
    ASSERT_FALSE(reloader_.Reload(*ctx_, entry->doc, entry->watch, results_, state_));
    EXPECT_EQ(DrawnAndHit(), "red blue | above.rml");
}

TEST_F(UiDocumentOrderTest, ThePrimaryDocumentLiesBehindTheOthersWheneverItIsLoaded) {
    CountingView hud("hud"), panel("panel");
    Vixen::RenderGraph::UiDocumentWatch watch;
    Rml::DataModelHandle model;
    const auto path = Cover("hud.rml", "#ff0000");
    Rml::ElementDocument* document = mounts_.LoadPrimary(*ctx_, &hud, path, watch, model);
    ASSERT_NE(document, nullptr);
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, panel, Cover("panel.rml", "#0000ff"), &hud));
    ASSERT_EQ(DrawnAndHit(), "red blue | panel.rml");

    // What the host does when the view's blob is loaded again.
    ctx_->UnloadDocument(document);
    Vixen::RenderGraph::UiDocumentMounts::RemoveModel(*ctx_, hud);
    ASSERT_NE(mounts_.LoadPrimary(*ctx_, &hud, path, watch, model), nullptr);
    EXPECT_EQ(DrawnAndHit(), "red blue | panel.rml");
}

// RmlUi keeps the last box of a document that is hidden. A place on the screen (a flyout's anchor, a click) must come
// from an element that is shown.
TEST_F(UiCompositionHostTest, HiddenElementHasNoRect) {
    const auto load = [&](const char* left) {
        Rml::ElementDocument* doc = ctx_->LoadDocumentFromMemory(Rml::String(R"(
<rml><head><title>menu</title><style>body { position: absolute; left: 0; top: 0; width: 100%; height: 100%; }
div { display: block; } #go { position: absolute; left: )") + left + R"(; top: 20px; width: 80px; height: 30px; }</style></head>
<body><div id="group"><div id="go">Go</div></div></body></rml>)");
        if (doc) doc->Show();
        return doc;
    };
    Rml::ElementDocument* menu = load("10px");
    ASSERT_NE(menu, nullptr);
    ctx_->Update();
    Vixen::RenderGraph::PanelRect at{};
    ASSERT_TRUE(Vixen::RenderGraph::FindElementRect(*ctx_, "go", at));
    EXPECT_FLOAT_EQ(at.x, 10.0f);

    menu->Hide();
    ctx_->Update();
    EXPECT_FALSE(Vixen::RenderGraph::FindElementRect(*ctx_, "go", at)) << "its document is hidden";

    Rml::ElementDocument* other = load("300px");
    ASSERT_NE(other, nullptr);
    ctx_->Update();
    ASSERT_TRUE(Vixen::RenderGraph::FindElementRect(*ctx_, "go", at));
    EXPECT_FLOAT_EQ(at.x, 300.0f) << "the shown document's element, not the hidden one's";

    other->GetElementById("group")->SetProperty("display", "none");
    ctx_->Update();
    EXPECT_FALSE(Vixen::RenderGraph::FindElementRect(*ctx_, "go", at)) << "a parent is not displayed";
}

// RmlUi raises a document that gets the focus. The primary document stays behind the others all the same.
TEST_F(UiDocumentOrderTest, AClickBesideAPanelLeavesThePrimaryDocumentBehind) {
    CountingView hud("hud"), panel("panel");
    Vixen::RenderGraph::UiDocumentWatch watch;
    Rml::DataModelHandle model;
    ASSERT_NE(mounts_.LoadPrimary(*ctx_, &hud, Cover("hud.rml", "#ff0000"), watch, model), nullptr);
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, panel, LeftPanel("panel.rml", "#0000ff", 700), &hud));
    ASSERT_EQ(DrawnAndHit(), "red blue | panel.rml");
    Click(1000, 300);
    EXPECT_EQ(DrawnAndHit(), "red blue | panel.rml");
}

TEST_F(UiDocumentOrderTest, ARestoredFocusLeavesThePrimaryDocumentBehind) {
    CountingView hud("hud"), panel("panel");
    Vixen::RenderGraph::UiDocumentWatch watch;
    Rml::DataModelHandle model;
    const auto path = WriteDocument("hud.rml", std::string(kStretched) + " background-color: #ff0000;", "<div id=\"field\">text</div>");
    Rml::ElementDocument* document = mounts_.LoadPrimary(*ctx_, &hud, path, watch, model);
    ASSERT_NE(document, nullptr);
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, panel, LeftPanel("panel.rml", "#0000ff", 700), &hud));
    ASSERT_TRUE(document->GetElementById("field")->Focus());
    mounts_.Find(1)->doc->PullToFront();
    ASSERT_EQ(DrawnAndHit(), "red blue | panel.rml");

    ASSERT_TRUE(reloader_.Reload(*ctx_, document, watch, results_, state_));
    ctx_->Update();
    ASSERT_TRUE(Vixen::RenderGraph::UiDocumentReloader::Restore(*ctx_, *document, state_));
    EXPECT_EQ(ctx_->GetFocusElement(), document->GetElementById("field"));
    EXPECT_EQ(DrawnAndHit(), "red blue | panel.rml");
}

TEST_F(UiDocumentOrderTest, AClickOnAPanelRaisesIt) {
    CountingView lower("lower"), upper("upper");
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, lower, LeftPanel("lower.rml", "#ff0000", 1000), nullptr));
    ASSERT_TRUE(mounts_.Mount(*ctx_, 2, upper, LeftPanel("upper.rml", "#0000ff", 700), nullptr));
    ASSERT_EQ(DrawnAndHit(), "red blue | upper.rml");
    Click(900, 300);
    EXPECT_EQ(DrawnAndHit(), "blue red | lower.rml");
}

TEST_F(UiDocumentOrderTest, ThePrimaryDocumentKeepsTheZIndexOfItsAuthor) {
    CountingView hud("hud"), panel("panel");
    Vixen::RenderGraph::UiDocumentWatch watch;
    Rml::DataModelHandle model;
    const auto path = WriteDocument("hud.rml", std::string(kStretched) + " background-color: #ff0000; z-index: 5;");
    Rml::ElementDocument* document = mounts_.LoadPrimary(*ctx_, &hud, path, watch, model);
    ASSERT_NE(document, nullptr);
    ASSERT_TRUE(mounts_.Mount(*ctx_, 1, panel, Cover("panel.rml", "#0000ff"), &hud));
    EXPECT_EQ(DrawnAndHit(), "blue red | hud.rml");
    ASSERT_TRUE(reloader_.Reload(*ctx_, document, watch, results_, state_));
    EXPECT_EQ(DrawnAndHit(), "blue red | hud.rml");
}
