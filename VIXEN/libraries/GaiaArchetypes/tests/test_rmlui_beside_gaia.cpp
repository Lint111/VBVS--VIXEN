// RmlUi must start correctly in a program that also holds Gaia (op-worldview2-20261215-055).
//
// Both bundle robin_hood under the same names: RmlUi 3.9.0, Gaia 3.11.5, whose hash_bytes leaves out the last two mixing
// steps. An optimised RmlUi has its own hash_bytes built in where it adds and finds a style parser, but calls the shared
// function when the table grows. If that is Gaia's, every parser added before the growth is lost, and RmlUi rejects
// nearly all style rules.
//
// The failure needs an optimised RmlUi: in a debug build all calls reach one function and this test cannot see the
// clash. ViewEditorLayersReconcile.TheProgramHoldsOneCopyOfRobinHood sees it in every Linux build.
#include <gtest/gtest.h>
#include <RmlUi/Core.h>
#include <RmlUi/Core/FontEngineInterface.h>
#include <RmlUi/Core/StyleSheetSpecification.h>

#include <string>
#include <vector>

namespace Vixen::Test { std::size_t GaiaHash(const std::string& text); }

namespace {
class NoRendering final : public Rml::RenderInterface {
    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex>, Rml::Span<const int>) override { return 0; }
    void RenderGeometry(Rml::CompiledGeometryHandle, Rml::Vector2f, Rml::TextureHandle) override {}
    void ReleaseGeometry(Rml::CompiledGeometryHandle) override {}
    void EnableScissorRegion(bool) override {}
    void SetScissorRegion(Rml::Rectanglei) override {}
    Rml::TextureHandle LoadTexture(Rml::Vector2i&, const Rml::String&) override { return 0; }
    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte>, Rml::Vector2i) override { return 0; }
    void ReleaseTexture(Rml::TextureHandle) override {}
};
class KeepErrors final : public Rml::SystemInterface {
public:
    double GetElapsedTime() override { return 0.0; }
    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override {
        if (type == Rml::Log::LT_ERROR || type == Rml::Log::LT_ASSERT) errors.push_back(message);
        return true;
    }
    std::vector<std::string> errors;
};
}  // namespace

TEST(RmlUiBesideGaia, FindsEveryStyleParserItRegistered) {
    EXPECT_NE(Vixen::Test::GaiaHash("keyword"), 0u);
    KeepErrors system;
    NoRendering rendering;
    Rml::FontEngineInterface fonts;
    Rml::SetSystemInterface(&system);
    Rml::SetRenderInterface(&rendering);
    Rml::SetFontEngineInterface(&fonts);
    ASSERT_TRUE(Rml::Initialise());
    for (const char* parser : {"number", "length", "length_percent", "number_percent", "number_length_percent", "angle",
             "keyword", "string", "animation", "transition", "color", "color_stop_list", "decorator", "filter",
             "font_effect", "transform", "ratio", "resolution", "box_shadow"}) {
        EXPECT_NE(Rml::StyleSheetSpecification::GetParser(parser), nullptr) << parser;
    }
    EXPECT_TRUE(system.errors.empty()) << system.errors.size() << " errors, first: " << system.errors.front();
    Rml::Shutdown();
}
