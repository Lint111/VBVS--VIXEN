#include <gtest/gtest.h>

#include "EditorDocumentModel.h"
#include "PackRecipeSource.h"
#include "ToolProcess.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#ifndef RECIPE_TOOL_PATH
#error "RECIPE_TOOL_PATH (the kernel's recipe program) must be defined by CMake"
#endif
#ifndef RECIPE_TEXT_PATH
#error "RECIPE_TEXT_PATH (a .vxdt with layers and a parameter) must be defined by CMake"
#endif
#ifndef CMAKE_PROGRAM_PATH
#error "CMAKE_PROGRAM_PATH must be defined by CMake"
#endif
#ifndef VXD_TEST_TEMP_DIR
#error "VXD_TEST_TEMP_DIR must be defined by CMake"
#endif

namespace {

using Vixen::Editor::DocumentDiagnostic;
using Vixen::Editor::EditorDocumentModel;
using Vixen::Editor::PackRecipe;
using Vixen::Editor::PackRecipeSource;

constexpr const char* kSchema = R"({
  "//": "test projection of the generated schemas.json",
  "render_recipe": { "fields": [], "assetFiles": { "directory": "recipes", "extension": ".vxdt" } }
})";

constexpr const char* kManifest = "UTDL\n// a comment that mentions id: wrong\n{\n  type: manifest,\n  id: probe,\n  version: \"1.0.0\",\n}\n";

void WriteText(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

struct ScopedPack {
    std::filesystem::path root;
    explicit ScopedPack(const std::u8string& name = u8"pack") {
        static int sequence = 0;
        root = std::filesystem::path(VXD_TEST_TEMP_DIR) / name;
        root += "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                "-" + std::to_string(sequence++);
        WriteText(root / "manifest.utdl", kManifest);
        WriteText(root / "schemas.json", kSchema);
        std::filesystem::create_directories(root / "recipes");
        std::filesystem::copy_file(RECIPE_TEXT_PATH, root / "recipes" / "boulder.vxdt");
        std::filesystem::copy_file(RECIPE_TEXT_PATH, root / "recipes" / "anvil.vxdt");
        WriteText(root / "recipes" / "recipes.utdl", "// production recipes live beside the documents\n");
    }
    ~ScopedPack() {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
};

std::string ReadText(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

TEST(PackRecipeSource, ReadsTheAssetDirectoryFromTheSchemaAndThePackIdFromTheManifest) {
    std::string directory, packId, error;
    ASSERT_TRUE(PackRecipeSource::ParseAssetDirectory(kSchema, directory, error)) << error;
    EXPECT_EQ(directory, "recipes");
    ASSERT_TRUE(PackRecipeSource::ParseManifestId(kManifest, packId, error)) << error;
    EXPECT_EQ(packId, "probe");

    EXPECT_FALSE(PackRecipeSource::ParseAssetDirectory(R"({"render_recipe": {"fields": []}})", directory, error));
    EXPECT_FALSE(PackRecipeSource::ParseManifestId("{ type: manifest }", packId, error));
}

TEST(PackRecipeSource, ListsThePacksTextsByContentIdInOrdinalOrder) {
    ScopedPack pack;
    WriteText(pack.root / "recipes" / "compiled.vxd", "a compiled document is not a recipe of the pack");
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;

    ASSERT_EQ(source.Recipes().size(), 2u);
    EXPECT_EQ(source.Recipes()[0].id, "probe:anvil");
    EXPECT_EQ(source.Recipes()[1].id, "probe:boulder");
    ASSERT_NE(source.Find("probe:boulder"), nullptr);
    EXPECT_EQ(std::filesystem::path(source.Find("probe:boulder")->path).filename(), "boulder.vxdt");
    EXPECT_TRUE(source.Ready(*source.Find("probe:boulder"), error)) << error;
    EXPECT_EQ(source.IgnoredDocuments(), std::vector<std::string>{"compiled.vxd"});
    EXPECT_EQ(source.Find("probe:recipes"), nullptr);
    EXPECT_EQ(source.Find("core:boulder"), nullptr);
}

// The round trip through the pack's text: open a recipe, toggle a layer and change a parameter, save, and open the pack
// again. Every layer is still there with its edited state, and so are the comments.
TEST(PackRecipeSource, ASavedTextReopensWithItsLayersEditsAndComments) {
    ScopedPack pack;
    const auto text = pack.root / "recipes" / "boulder.vxdt";
    WriteText(text, "// why this boulder is here\n" + ReadText(text));
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    const auto* recipe = source.Find("probe:boulder");
    ASSERT_NE(recipe, nullptr);
    ASSERT_TRUE(source.Ready(*recipe, error)) << error;

    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(recipe->document, diagnostic)) << diagnostic.message;
    const uint32_t layerCount = model.LayerCount();
    ASSERT_GE(layerCount, 2u);
    ASSERT_GE(model.ParameterCount(), 1u);
    const float edited = model.ParameterMax(0);
    ASSERT_TRUE(model.SetLayerEnabled(layerCount - 1u, false, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetParameterValue(0, edited, diagnostic)) << diagnostic.message;
    for (uint32_t i = model.ParameterCount(); i < 8u; ++i) {
        Vixen::Editor::DocumentParameter input;
        ASSERT_TRUE(model.MakeParameter("radius" + std::to_string(i), input, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.InsertParameter(i, input, diagnostic)) << diagnostic.message;
    }
    ASSERT_TRUE(model.SetParameterValue(7u, 2.75f, diagnostic)) << diagnostic.message;
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(model.Serialize(bytes, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(PackRecipeSource::SaveText(RECIPE_TOOL_PATH, *recipe, bytes, error)) << error;
    EXPECT_EQ(ReadText(text).find("// why this boulder is here\n"), 0u) << ReadText(text);

    // Another editor instance starts from the text alone.
    std::filesystem::remove(recipe->document);
    PackRecipeSource again;
    ASSERT_TRUE(again.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    ASSERT_TRUE(again.Ready(*again.Find("probe:boulder"), error)) << error;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(again.Find("probe:boulder")->document, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopened.LayerCount(), layerCount);
    EXPECT_EQ(reopened.EnabledMask(), model.EnabledMask());
    EXPECT_EQ(reopened.ParameterValue(0), edited);
    EXPECT_EQ(reopened.EffectiveParameterValues(), model.EffectiveParameterValues());
    EXPECT_FLOAT_EQ(reopened.ParameterValue(7u), 2.75f);
    for (uint32_t i = 0; i < layerCount; ++i) EXPECT_EQ(reopened.LayerName(i), model.LayerName(i));

    // The pack holds texts only: no compiled document and no flattened container.
    for (const auto& entry : std::filesystem::directory_iterator(pack.root / "recipes"))
        EXPECT_TRUE(entry.path().extension() == ".vxdt" || entry.path().extension() == ".utdl") << entry.path();
}

// Saving under a new name writes a second text and leaves the first one alone.
TEST(PackRecipeSource, ADocumentSavedUnderANewNameIsASecondRecipe) {
    ScopedPack pack;
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    const PackRecipe boulder = *source.Find("probe:boulder");
    const std::string before = ReadText(boulder.path);
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(boulder.document, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerEnabled(model.LayerCount() - 1u, false, diagnostic)) << diagnostic.message;
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(model.Serialize(bytes, diagnostic)) << diagnostic.message;

    PackRecipe copy;
    ASSERT_TRUE(source.NewRecipe("pebble", copy, error)) << error;
    ASSERT_TRUE(PackRecipeSource::SaveText(RECIPE_TOOL_PATH, copy, bytes, error)) << error;
    EXPECT_TRUE(source.Changed().texts.empty()) << "the saved document is the compiled one";

    ASSERT_NE(source.Find("probe:pebble"), nullptr);
    EXPECT_EQ(source.Find("probe:pebble")->path, copy.path);
    ASSERT_TRUE(source.Ready(copy, error)) << error;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(copy.document, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopened.EnabledMask(), model.EnabledMask());
    EXPECT_EQ(ReadText(boulder.path), before);
}

TEST(PackRecipeSource, ANewRecipeNeedsAFreeNameThatFitsAContentId) {
    ScopedPack pack;
    PackRecipeSource source;
    PackRecipe recipe;
    std::string error;
    EXPECT_FALSE(source.NewRecipe("pebble", recipe, error)) << "no pack is open";
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    for (const char* name : {"", "Pebble", "2pebbles", "_pebble", "a pebble", "../pebble", "pebble.vxdt", "core:pebble"}) {
        error.clear();
        EXPECT_FALSE(source.NewRecipe(name, recipe, error)) << name;
        EXPECT_NE(error.find("is not a recipe name"), std::string::npos) << error;
    }
    EXPECT_FALSE(source.NewRecipe("boulder", recipe, error));
    EXPECT_NE(error.find("already has a recipe 'probe:boulder'"), std::string::npos) << error;
    WriteText(pack.root / "recipes" / "fresh.vxdt", "{}");
    EXPECT_FALSE(source.NewRecipe("fresh", recipe, error)) << "another program wrote it after the list was made";
    EXPECT_TRUE(source.NewRecipe("pebble_2", recipe, error)) << error;
}

// The text changes in another program between open and save.
TEST(PackRecipeSource, ASaveOverANewerTextIsRefusedAndTheTextStays) {
    ScopedPack pack;
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    const auto* recipe = source.Find("probe:boulder");
    ASSERT_NE(recipe, nullptr);
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(recipe->document, diagnostic)) << diagnostic.message;
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(model.Serialize(bytes, diagnostic)) << diagnostic.message;
    const std::string newer = ReadText(recipe->path) + "// another author\n";
    WriteText(recipe->path, newer);
    EXPECT_FALSE(PackRecipeSource::SaveText(RECIPE_TOOL_PATH, *recipe, bytes, error));
    EXPECT_NE(error.find("changed after it was opened"), std::string::npos) << error;
    EXPECT_EQ(ReadText(recipe->path), newer);
}

// A program that ends with an error, or is not there, has saved nothing: the caller hears why, a recipe that exists
// stays as it was and a new one does not appear.
TEST(PackRecipeSource, ASaveThatTheProgramDoesNotCarryOutChangesNothing) {
    ScopedPack pack;
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    const PackRecipe boulder = *source.Find("probe:boulder");
    ASSERT_TRUE(source.Ready(boulder, error)) << error;
    const std::string text = ReadText(boulder.path);
    const std::string document = ReadText(boulder.document);
    ASSERT_FALSE(document.empty());
    PackRecipe pebble;
    ASSERT_TRUE(source.NewRecipe("pebble", pebble, error)) << error;

    for (const char* program : {CMAKE_PROGRAM_PATH, "no-such-program-for-this-test"}) {
        for (const PackRecipe& recipe : {boulder, pebble}) {
            error.clear();
            EXPECT_FALSE(PackRecipeSource::SaveText(program, recipe, {1, 2, 3}, error)) << program << ", " << recipe.id;
            EXPECT_FALSE(error.empty()) << program << ", " << recipe.id;
        }
        EXPECT_EQ(ReadText(boulder.path), text) << program;
        EXPECT_EQ(ReadText(boulder.document), document) << program;
        EXPECT_FALSE(std::filesystem::exists(pebble.path)) << program;
        EXPECT_FALSE(std::filesystem::exists(pebble.document)) << program;
    }
}

TEST(ToolProcess, PassesArgumentsUnchangedAndReturnsOutputAndExitCode) {
    const auto echo = Vixen::Editor::RunTool(CMAKE_PROGRAM_PATH, {"-E", "echo", "a \"quoted\" word", "back\\slash\\", "$HOME %PATH%"});
    EXPECT_EQ(echo.exitCode, 0) << echo.output;
    EXPECT_EQ(echo.output.substr(0, echo.output.find_last_not_of("\r\n") + 1),
              "a \"quoted\" word back\\slash\\ $HOME %PATH%");
    EXPECT_NE(Vixen::Editor::RunTool(CMAKE_PROGRAM_PATH, {"-E", "false"}).exitCode, 0);

    const auto missing = Vixen::Editor::RunTool("no-such-program-for-this-test", {});
    EXPECT_EQ(missing.exitCode, -1);
    EXPECT_NE(missing.output.find("no-such-program-for-this-test"), std::string::npos);
}

// A folder can have any name: a user name with an accent already puts one in the path of the temporary folder.
TEST(PackRecipeSource, APackInAFolderWithAnyNameCompiles) {
    for (const std::u8string name : {u8"caf\u00e9", u8"\u65e5\u672c"}) {
        SCOPED_TRACE(std::string(name.begin(), name.end()));
        ScopedPack pack(name);
        PackRecipeSource source;
        std::string error;
        ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
        const auto* recipe = source.Find("probe:boulder");
        ASSERT_NE(recipe, nullptr);
        EXPECT_TRUE(source.Ready(*recipe, error)) << error;
    }
}

TEST(PackRecipeSource, ABrokenTextIsListedAndSaysWhereItIsBroken) {
    ScopedPack pack(u8"caf\u00e9");   // the program's message has to name the file the way the editor does
    WriteText(pack.root / "recipes" / "crate.vxdt", "not a recipe\n");
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    ASSERT_EQ(source.Recipes().size(), 3u);
    const auto* crate = source.Find("probe:crate");
    ASSERT_NE(crate, nullptr);
    EXPECT_FALSE(source.Ready(*crate, error));
    EXPECT_EQ(error.find(crate->path + ":1:"), 0u) << error;
    EXPECT_TRUE(source.Ready(*source.Find("probe:boulder"), error)) << error;
}

TEST(PackRecipeSource, AMissingProgramIsNamed) {
    ScopedPack pack;
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), "no-such-program", error)) << error;
    const auto* boulder = source.Find("probe:boulder");
    ASSERT_NE(boulder, nullptr);
    EXPECT_FALSE(source.Ready(*boulder, error));
    EXPECT_NE(error.find("no-such-program"), std::string::npos) << error;
}

// A checkout or a restored copy can put an older file in the place of the text.
TEST(PackRecipeSource, ADocumentIsOnlyCurrentForTheTextItWasCompiledFrom) {
    ScopedPack pack;
    const auto text = pack.root / "recipes" / "boulder.vxdt";
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    const auto written = std::filesystem::last_write_time(text);
    for (const auto replaced : {written - std::chrono::hours(1), written + std::chrono::hours(1)}) {
        ASSERT_TRUE(source.Ready(*source.Find("probe:boulder"), error)) << error;
        std::filesystem::last_write_time(text, replaced);
        EXPECT_FALSE(source.Ready(*source.Find("probe:boulder"), error));
        source.Refresh();
    }
    EXPECT_TRUE(source.Ready(*source.Find("probe:boulder"), error)) << error;
}

// Compiles what the source says has changed, as the editor does on another thread.
size_t CompileChanged(PackRecipeSource& source) {
    auto compile = source.Changed();
    if (!compile.texts.empty()) {
        PackRecipeSource::Run(compile);
        source.Finish(compile);
    }
    return compile.texts.size();
}

TEST(PackRecipeSource, OnlyAChangedTextIsCompiled) {
    ScopedPack pack;
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    EXPECT_EQ(CompileChanged(source), 0u);

    const auto before = ReadText(source.Find("probe:boulder")->document);
    const std::string anvil = source.Find("probe:anvil")->document;
    std::filesystem::remove(anvil);   // only a compile of the other text would bring it back
    const auto text = pack.root / "recipes" / "boulder.vxdt";
    const auto written = std::filesystem::last_write_time(text);
    WriteText(text, ReadText(text) + "// another author\n");
    std::filesystem::last_write_time(text, written + std::chrono::seconds(1));
    EXPECT_EQ(CompileChanged(source), 1u);
    EXPECT_TRUE(source.Ready(*source.Find("probe:boulder"), error)) << error;
    EXPECT_NE(ReadText(source.Find("probe:boulder")->document), before);
    EXPECT_FALSE(std::filesystem::exists(anvil));
    EXPECT_EQ(CompileChanged(source), 0u);
}

// Another program can keep the old document from being replaced: Windows refuses while a file is open, and here the
// folder is made read-only elsewhere.
TEST(PackRecipeSource, ADocumentThatCannotBeReplacedIsNotTakenForTheNewText) {
    ScopedPack pack;
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    const std::filesystem::path document = source.Find("probe:boulder")->document;
    const auto text = pack.root / "recipes" / "boulder.vxdt";
    const auto written = std::filesystem::last_write_time(text);
    WriteText(text, "not a recipe\n");
    std::filesystem::last_write_time(text, written + std::chrono::seconds(1));
    {
        std::ifstream open(document, std::ios::binary);
        const auto before = std::filesystem::status(document.parent_path()).permissions();
        std::filesystem::permissions(document.parent_path(), std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
        EXPECT_EQ(CompileChanged(source), 1u);
        std::filesystem::permissions(document.parent_path(), before);
    }
    ASSERT_TRUE(std::filesystem::exists(document)) << "the old document was removed, so this shows nothing";
    EXPECT_FALSE(source.Ready(*source.Find("probe:boulder"), error));
    EXPECT_NE(error.find("boulder.vxdt:1:"), std::string::npos) << error;
}

TEST(PackRecipeSource, ABrokenTextIsCompiledAgainOnlyWhenItChanges) {
    ScopedPack pack;
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), RECIPE_TOOL_PATH, error)) << error;
    const auto text = pack.root / "recipes" / "boulder.vxdt";
    const auto written = std::filesystem::last_write_time(text);
    const std::string good = ReadText(text);
    WriteText(text, "not a recipe\n");
    std::filesystem::last_write_time(text, written + std::chrono::seconds(1));
    EXPECT_EQ(CompileChanged(source), 1u);
    EXPECT_EQ(CompileChanged(source), 0u);
    EXPECT_FALSE(source.Ready(*source.Find("probe:boulder"), error));
    EXPECT_EQ(error.find(source.Find("probe:boulder")->path + ":1:"), 0u) << error;
    EXPECT_TRUE(source.Ready(*source.Find("probe:anvil"), error)) << error;

    WriteText(text, good);
    std::filesystem::last_write_time(text, written + std::chrono::seconds(2));
    EXPECT_EQ(CompileChanged(source), 1u);
    EXPECT_TRUE(source.Ready(*source.Find("probe:boulder"), error)) << error;
}

}  // namespace
