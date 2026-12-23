// R874: the UI kit, headless. The pure number rule, the override contract, and the real kit fragments instanced into
// an Rml context (structure from the fragment, behaviour from the element: nudge/reset/range/scrub/refusal).
#include <gtest/gtest.h>

#include <RmlUi/Core.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/RenderInterface.h>
#include <RmlUi/Core/SystemInterface.h>

#include "Text/RmlFontEngine.h"
#include "Ui/UiHitMask.h"
#include "Ui/UiIcon.h"
#include "Ui/UiKit.h"

#include <cstdint>
#include <string>
#include <fstream>
#include <iterator>
#include <vector>

using namespace Vixen::RenderGraph;

TEST(UiKitRule, NudgeStepsAndClampsInOnePlace) {
    EXPECT_FLOAT_EQ(UiKit::DefaultStep(true, 0.0f, 4.0f), 0.5f) << "an eighth of the range";
    EXPECT_FLOAT_EQ(UiKit::DefaultStep(false, 0.0f, 0.0f), 0.25f);
    EXPECT_FLOAT_EQ(UiKit::Nudge(1.0f, +1, 0.25f, 1.0f, false, 0, 0), 1.25f);
    EXPECT_FLOAT_EQ(UiKit::Nudge(3.9f, +1, 0.5f, 1.0f, true, 0.0f, 4.0f), 4.0f) << "clamped to the range";
    EXPECT_FLOAT_EQ(UiKit::Nudge(0.1f, -1, 0.5f, 1.0f, true, 0.0f, 4.0f), 0.0f);
    EXPECT_FLOAT_EQ(UiKit::Nudge(1.0f, +1, 0.25f, 10.0f, false, 0, 0), 3.5f) << "the multiplier scales the step";
}

TEST(UiKitRule, ParseFormatRangeScrub) {
    float v = 0;
    EXPECT_TRUE(UiKit::ParseNumber("-1.5", v)); EXPECT_FLOAT_EQ(v, -1.5f);
    EXPECT_FALSE(UiKit::ParseNumber("abc", v));
    EXPECT_FALSE(UiKit::ParseNumber("", v));
    EXPECT_FALSE(UiKit::ParseNumber("inf", v));
    EXPECT_EQ(UiKit::FormatNumber(0.25f), "0.25");
    EXPECT_EQ(UiKit::FormatNumber(3.0f), "3");
    EXPECT_EQ(UiKit::FormatRange(true, 0.0f, 1.0f), "range 0\xE2\x80\x93" "1");
    EXPECT_EQ(UiKit::FormatRange(false, 0.0f, 1.0f), "");
    EXPECT_FLOAT_EQ(UiKit::ScrubValue(1.0f, 100.0f, 0.5f, true, 0.0f, 4.0f), 3.0f) << "half a range per 100 px";
    EXPECT_FLOAT_EQ(UiKit::ScrubValue(1.0f, 1000.0f, 0.5f, true, 0.0f, 4.0f), 4.0f);
}

TEST(UiKitRule, MaterialChipTextContrastsAgainstMaterialTableAlbedos) {
    struct MaterialAlbedo {
        const char* id;
        std::uint32_t srgb;
        const char* expectedText;
    };
    // The two editor witness rows from the pack material table: dark hull and cream trim.
    constexpr MaterialAlbedo rows[] = {
        {"core:hull_metal_major", 0x2A3234u, "#F0F2FF"},
        {"core:emissive_trim", 0xF3D7ADu, "#101826"},
    };
    for (const auto& row : rows)
        EXPECT_EQ(UiKit::ContrastingTextHex(row.srgb), row.expectedText) << row.id;
}

TEST(UiKitRule, LayerOperationLabelsStayCompactAndKeepTheCatalogueNameForTitles) {
    EXPECT_EQ(UiKit::LayerOpShortLabel("SmoothUnion"), "Smooth");
    EXPECT_EQ(UiKit::LayerOpShortLabel("Subtract"), "Subtract");
    EXPECT_EQ(UiKit::LayerOpShortLabel("Intersect"), "Intersect");
    EXPECT_EQ(UiKit::LayerOpShortLabel("Union"), "Union");
    EXPECT_EQ(UiKit::LayerOpShortLabel("Provide"), "Provide");
    EXPECT_EQ(UiKit::LayerOpShortLabel("FutureCatalogueOp"), "FutureCatalogueOp");
}

TEST(UiKitContract, InstancesMayOnlyCarryTheOverrideContract) {
    EXPECT_TRUE(UiKit::AttributeAllowed("ut-number-field", "value-id"));
    EXPECT_TRUE(UiKit::AttributeAllowed("ut-number-field", "data-attr-value"));
    EXPECT_TRUE(UiKit::AttributeAllowed("ut-number-field", "data-if"));
    EXPECT_TRUE(UiKit::AttributeAllowed("ut-number-field", "id"));
    EXPECT_FALSE(UiKit::AttributeAllowed("ut-number-field", "hit-mask")) << "an instance cannot skip the hit rules";
    EXPECT_FALSE(UiKit::AttributeAllowed("ut-number-field", "data-attr-onclick"));
    EXPECT_FALSE(UiKit::AttributeAllowed("ut-button", "value"));
    EXPECT_FALSE(UiKit::AttributeAllowed("ut-icon", "part")) << "only the kit's own fragments name parts";
    EXPECT_TRUE(UiKit::AttributeAllowed("ut-button", "disabled"));
    EXPECT_TRUE(UiKit::AttributeAllowed("ut-button", "data-attr-disabled"));
    EXPECT_TRUE(UiKit::AttributeAllowed("div", "anything")) << "non-kit tags are not the kit's business";
    EXPECT_EQ(UiKit::RefusedAttributes("ut-button", {"label", "bogus", "id", "hit-mask"}),
              (std::vector<std::string>{"bogus", "hit-mask"}));
    EXPECT_TRUE(UiKit::AttributeAllowed("ut-disclosure", "reason"));
    EXPECT_TRUE(UiKit::AttributeAllowed("ut-disclosure", "tabindex"));
    EXPECT_EQ(UiKit::Tags().size(), 12u);
}

TEST(UiKitContract, EveryKitFragmentUsesFontSafeAsciiGlyphs) {
    constexpr const char* kFragments[] = {
        "button", "choice-group", "disclosure", "number-field", "status-line", "toggle", "tooltip"};
    for (const char* fragment : kFragments) {
        std::ifstream input(std::string("assets/ui/kit/") + fragment + ".rml");
        ASSERT_TRUE(input.good()) << fragment;
        const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        for (unsigned char glyph : text)
            EXPECT_LT(glyph, 0x80u) << fragment << " contains a non-ASCII UI glyph";
    }
}

namespace {

class NullRender final : public Rml::RenderInterface {
public:
    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex>, Rml::Span<const int>) override { return 0; }
    void RenderGeometry(Rml::CompiledGeometryHandle, Rml::Vector2f, Rml::TextureHandle) override {}
    void ReleaseGeometry(Rml::CompiledGeometryHandle) override {}
    void EnableScissorRegion(bool) override {}
    void SetScissorRegion(Rml::Rectanglei) override {}
    Rml::TextureHandle LoadTexture(Rml::Vector2i&, const Rml::String&) override { return 0; }
    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte>, Rml::Vector2i) override { return 0; }
    void ReleaseTexture(Rml::TextureHandle) override {}
};

class RecordingSystem final : public Rml::SystemInterface {
public:
    double GetElapsedTime() override { return 0.0; }
    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override {
        if (type == Rml::Log::LT_ERROR) errors.push_back(message);
        return true;
    }
    std::vector<std::string> errors;
};

struct CommitRecorder final : Rml::EventListener {
    struct Commit { std::string id, text; };
    std::vector<Commit> commits;
    void ProcessEvent(Rml::Event& e) override {
        commits.push_back({e.GetParameter<Rml::String>("id", ""), e.GetParameter<Rml::String>("text", "")});
    }
};

constexpr const char* kDoc = R"(<rml><head><style>
body { font-family: LatoLatin; font-size: 15px; position: absolute; left: 0; top: 0; width: 600px; height: 400px; }
ut-number-field { display: block; }
</style></head><body>
<ut-number-field id="nf" label="radius" unit="m" value="1" value-id="p-set-{value}" reset-id="p-reset" default="2" min="0" max="4"/>
<ut-button id="b" label="Add" variant="round"/>
<ut-toggle id="t" checked="true"/>
<ut-status-line id="s" doc="boulder.vxd" state="Editing" undo="1" redo="0" message=""/>
</body></rml>)";

class UiKitTest : public ::testing::Test {
protected:
    void SetUp() override {
        Rml::SetSystemInterface(&sys_);
        Rml::SetRenderInterface(&render_);
        Rml::SetFontEngineInterface(&fonts_);
        ASSERT_TRUE(Rml::Initialise());
        Rml::LoadFontFace("assets/ui/LatoLatin-Regular.ttf");
        kit_ = std::make_unique<UiKit::Registry>([](const std::string& a) { return a; });
        kit_->Register();
        ctx_ = Rml::CreateContext("ui_kit", Rml::Vector2i(800, 600));
        ASSERT_NE(ctx_, nullptr);
        ctx_->AddEventListener("ut-commit", &recorder_, true);
    }
    void TearDown() override {
        ctx_->RemoveEventListener("ut-commit", &recorder_, true);
        Rml::RemoveContext("ui_kit");
        kit_.reset();
        Rml::Shutdown();
    }
    Rml::ElementDocument* Load(const char* rml) {
        doc_ = ctx_->LoadDocumentFromMemory(rml);
        if (doc_) doc_->Show();
        ctx_->Update();
        return doc_;
    }
    Rml::Element* Part(Rml::Element* root, const std::string& part) {
        for (int i = 0; i < root->GetNumChildren(true); ++i) {
            Rml::Element* c = root->GetChild(i);
            if (c->GetAttribute<Rml::String>("part", "") == part) return c;
            if (auto* d = Part(c, part)) return d;
        }
        return nullptr;
    }
    void Click(Rml::Element* e) { e->DispatchEvent("click", {}); }

    RecordingSystem sys_;
    NullRender render_;
    Vixen::Text::RmlFontEngine fonts_;
    Rml::Context* ctx_ = nullptr;
    Rml::ElementDocument* doc_ = nullptr;
    std::unique_ptr<UiKit::Registry> kit_;
    CommitRecorder recorder_;
};

}  // namespace

TEST_F(UiKitTest, FragmentsBuildTheStructureAndAttributesFillIt) {
    ASSERT_NE(Load(kDoc), nullptr);
    EXPECT_TRUE(sys_.errors.empty()) << (sys_.errors.empty() ? "" : sys_.errors[0]);
    auto* nf = doc_->GetElementById("nf");
    ASSERT_NE(nf, nullptr);
    for (const char* part : {"label", "input", "down", "up", "reset", "range"}) EXPECT_NE(Part(nf, part), nullptr) << part;
    EXPECT_EQ(Part(nf, "input")->GetId(), "p-set-{value}") << "the typed field's id is the value-slot selector";
    EXPECT_EQ(Part(nf, "input")->GetAttribute<Rml::String>("value", ""), "1");
    EXPECT_NE(Part(nf, "label")->GetInnerRML().find("radius (m)"), std::string::npos);
    EXPECT_NE(Part(nf, "range")->GetInnerRML().find("range 0"), std::string::npos) << "the one range format";
    EXPECT_EQ(Part(nf, "reset")->GetId(), "p-reset");
    EXPECT_NE(Part(nf, "reset")->GetInnerRML().find("reset"), std::string::npos);
    EXPECT_EQ(Part(nf, "reset")->GetAttribute<Rml::String>("title", ""), "reset to 2");
    EXPECT_TRUE(doc_->GetElementById("t")->IsClassSet("checked"));
    auto* status = doc_->GetElementById("s");
    EXPECT_NE(Part(status, "history")->GetInnerRML().find("undo 1 / redo 0"), std::string::npos);
    EXPECT_EQ(Part(status, "message")->GetProperty("display")->ToString(), "none") << "no message: no separator, no text";
}

TEST_F(UiKitTest, ButtonVariantRoundForcesTheEllipseHitMask) {
    Load(kDoc);
    auto* b = doc_->GetElementById("b");
    EXPECT_TRUE(b->IsClassSet("round"));
    EXPECT_EQ(b->GetAttribute<Rml::String>("hit-mask", ""), "ellipse");
    EXPECT_EQ(ParseHitMask(b->GetAttribute<Rml::String>("hit-mask", "")).shape, HitMaskShape::Ellipse);
    EXPECT_EQ(doc_->GetElementById("t")->GetAttribute<Rml::String>("hit-mask", ""), "none");
}

TEST_F(UiKitTest, AnIconButtonShowsItsIconInsteadOfItsLabel) {
    ASSERT_NE(Load(R"(<rml><head><link type="text/rcss" href="assets/ui/kit/kit.rcss"/></head><body>
        <ut-button id="up" label="move up" icon="up"/>
        <ut-button id="add" label="Add"/>
    </body></rml>)"), nullptr);
    auto* up = doc_->GetElementById("up");
    EXPECT_EQ(Part(up, "icon")->GetAttribute<Rml::String>("name", ""), "up");
    EXPECT_TRUE(Part(up, "icon")->IsVisible());
    EXPECT_FALSE(Part(up, "label")->IsVisible());
    EXPECT_EQ(Part(up, "label")->GetInnerRML(), "move up");
    auto* add = doc_->GetElementById("add");
    EXPECT_FALSE(Part(add, "icon")->IsVisible());
    EXPECT_TRUE(Part(add, "label")->IsVisible());
    EXPECT_TRUE(sys_.errors.empty()) << sys_.errors[0];
}

TEST_F(UiKitTest, EveryIconIsDrawnInsideItsBox) {
    for (const std::string& name : UiKit::IconNames()) {
        const Rml::Mesh mesh = UiKit::IconMesh(name, 12.0f, Rml::ColourbPremultiplied(255, 255, 255, 255));
        EXPECT_FALSE(mesh.indices.empty()) << name;
        for (const auto& vertex : mesh.vertices) {
            EXPECT_GE(std::min(vertex.position.x, vertex.position.y), 0.0f) << name;
            EXPECT_LE(std::max(vertex.position.x, vertex.position.y), 12.0f) << name;
        }
    }
    EXPECT_TRUE(UiKit::IconMesh("nothing", 12.0f, {}).indices.empty());
    Load(R"(<rml><body><ut-button label="x" icon="nothing"/></body></rml>)");
    ASSERT_FALSE(sys_.errors.empty());
    EXPECT_NE(sys_.errors[0].find("no icon 'nothing'"), std::string::npos);
}

TEST_F(UiKitTest, ATitleIsShownOnceThePointerRestsOnTheElement) {
    ASSERT_NE(Load(R"(<rml><head><link type="text/rcss" href="assets/ui/kit/kit.rcss"/><style>
        body { font-family: LatoLatin; font-size: 15px; position: absolute; left: 0; top: 0; width: 800px; height: 600px; }
        #low { position: absolute; left: 780px; top: 580px; width: 15px; height: 15px; }
    </style></head><body><ut-button id="up" icon="up" title="move bands up"/><div id="low" title="a longer explanation"/></body></rml>)"), nullptr);
    const auto hover = [&](const char* id) {
        auto* element = doc_->GetElementById(id);
        const auto at = element->GetAbsoluteOffset(Rml::BoxArea::Border) + Rml::Vector2f(3.0f, 3.0f);
        ctx_->ProcessMouseMove(static_cast<int>(at.x), static_cast<int>(at.y), 0);
    };
    const auto shown = [&]() -> Rml::ElementDocument* {
        for (int i = 0; i < ctx_->GetNumDocuments(); ++i)
            if (ctx_->GetDocument(i)->IsClassSet("ut-tooltip") && ctx_->GetDocument(i)->IsVisible()) return ctx_->GetDocument(i);
        return nullptr;
    };
    hover("up");
    kit_->UpdateTooltip(*ctx_, 10.0);
    kit_->UpdateTooltip(*ctx_, 10.2);
    EXPECT_EQ(shown(), nullptr) << "not while the pointer only passes";
    kit_->UpdateTooltip(*ctx_, 10.6);
    ctx_->Update();
    ASSERT_NE(shown(), nullptr);
    EXPECT_NE(shown()->GetInnerRML().find("move bands up"), std::string::npos);

    hover("low");
    kit_->UpdateTooltip(*ctx_, 11.0);
    EXPECT_EQ(shown(), nullptr);
    kit_->UpdateTooltip(*ctx_, 11.6);
    ctx_->Update();
    ASSERT_NE(shown(), nullptr);
    const auto at = shown()->GetAbsoluteOffset(Rml::BoxArea::Border);
    const auto size = shown()->GetBox().GetSize(Rml::BoxArea::Border);
    EXPECT_GT(size.x, 20.0f);
    EXPECT_LE(at.x + size.x, 800.5f) << "kept inside the window";
    EXPECT_LE(at.y + size.y, 580.5f) << "above an element at the bottom edge";
    EXPECT_TRUE(sys_.errors.empty()) << sys_.errors[0];
}

TEST_F(UiKitTest, DisabledButtonIsVisibleButDoesNotTakePointerInput) {
    Load(R"(<rml><body><ut-button id="disabled" label="Remove" disabled="true"/></body></rml>)");
    auto* button = doc_->GetElementById("disabled");
    ASSERT_NE(button, nullptr);
    EXPECT_TRUE(button->IsClassSet("disabled"));
    EXPECT_EQ(button->GetProperty("pointer-events")->ToString(), "none");

    button->SetAttribute("disabled", "false");
    ctx_->Update();
    EXPECT_FALSE(button->IsClassSet("disabled"));
    EXPECT_EQ(button->GetProperty("pointer-events")->ToString(), "auto");
}

TEST_F(UiKitTest, DisabledReasonIsVisibleAndDisclosurePublishesOpenState) {
    Load(R"(<rml><body>
<ut-button id="disabled" label="Remove" disabled="true" reason="dangling socket"/>
<ut-disclosure id="node" label="0 Sphere" open="true"/>
</body></rml>)");
    auto* button = doc_->GetElementById("disabled");
    ASSERT_NE(button, nullptr);
    EXPECT_EQ(Part(button, "reason")->GetInnerRML(), "dangling socket");
    EXPECT_EQ(button->GetAttribute<Rml::String>("title", ""), "dangling socket");
    auto* disclosure = doc_->GetElementById("node");
    ASSERT_NE(disclosure, nullptr);
    EXPECT_TRUE(disclosure->IsClassSet("open"));
    ASSERT_NE(Part(disclosure, "marker"), nullptr);
    EXPECT_EQ(Part(disclosure, "marker")->GetAttribute<Rml::String>("name", ""), "down");
    Rml::Dictionary key;
    key["key_identifier"] = static_cast<int>(Rml::Input::KI_RETURN);
    disclosure->DispatchEvent("keydown", key);
}

TEST_F(UiKitTest, NudgeCommitsThroughTheValueSlotWithTheOneRule) {
    Load(kDoc);
    auto* nf = doc_->GetElementById("nf");
    Click(Part(nf, "up"));
    ASSERT_EQ(recorder_.commits.size(), 1u);
    EXPECT_EQ(recorder_.commits[0].id, "p-set-{value}");
    EXPECT_EQ(recorder_.commits[0].text, "1.5") << "value 1 + an eighth of the 0..4 range";
    Click(Part(nf, "down"));
    EXPECT_EQ(recorder_.commits[1].text, "0.5");
    nf->SetAttribute("value", "4");
    ctx_->Update();
    Click(Part(nf, "up"));
    EXPECT_EQ(recorder_.commits.size(), 2u) << "clamped at the maximum: nothing to commit";
}

TEST_F(UiKitTest, ShiftNudgeStepsTenTimesAsFarOnEveryNumberField) {
    Load(R"(<rml><body>
<ut-number-field id="a" value="1" value-id="a-set-{value}" min="0" max="100"/>
<ut-number-field id="b" value="1" value-id="b-set-{value}" step="0.25"/>
</body></rml>)");
    const auto shiftClick = [&](Rml::Element* e) { Rml::Dictionary p; p["shift_key"] = true; e->DispatchEvent("click", p); };
    shiftClick(Part(doc_->GetElementById("a"), "up"));
    shiftClick(Part(doc_->GetElementById("b"), "up"));
    ASSERT_EQ(recorder_.commits.size(), 2u);
    EXPECT_EQ(recorder_.commits[0].text, "100") << "1 + 10 x (100/8) = 126, clamped to the range";
    EXPECT_EQ(recorder_.commits[1].text, "3.5") << "1 + 10 x 0.25";
    Click(Part(doc_->GetElementById("b"), "up"));
    EXPECT_EQ(recorder_.commits[2].text, "1.25") << "without Shift the step is unchanged";
}

TEST_F(UiKitTest, ResetIsHiddenAtTheDefaultAndShownOtherwise) {
    Load(kDoc);
    auto* nf = doc_->GetElementById("nf");
    auto* reset = Part(nf, "reset");
    EXPECT_NE(reset->GetProperty("display")->ToString(), "none");
    nf->SetAttribute("value", "2");
    ctx_->Update();
    EXPECT_EQ(reset->GetProperty("display")->ToString(), "none");
}

TEST_F(UiKitTest, TypedTextIsMirroredSoARefusedValueCanSnapBack) {
    Load(kDoc);
    auto* nf = doc_->GetElementById("nf");
    Part(nf, "input")->SetAttribute("value", "-5");
    Part(nf, "input")->DispatchEvent("change", {});
    EXPECT_EQ(nf->GetAttribute<Rml::String>("value", ""), "-5");
    nf->SetAttribute("value", "1");  // what the data binding does after the model refused the value
    ctx_->Update();
    EXPECT_EQ(Part(nf, "input")->GetAttribute<Rml::String>("value", ""), "1");
}

TEST_F(UiKitTest, AnAttributeOutsideTheContractIsRefusedWithALocatedDiagnostic) {
    ASSERT_NE(Load(R"(<rml><body>
<ut-button label="ok"/>
<ut-button label="x" bogus="1"/>
</body></rml>)"), nullptr);
    ASSERT_FALSE(sys_.errors.empty());
    EXPECT_NE(sys_.errors[0].find("attribute 'bogus' is not part of the kit override contract"), std::string::npos) << sys_.errors[0];
}
