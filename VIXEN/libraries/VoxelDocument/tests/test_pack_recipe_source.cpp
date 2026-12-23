#include <gtest/gtest.h>

#include "EditorDocumentModel.h"
#include "PackRecipeSource.h"
#include "ToolProcess.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifndef VXD_GOLDEN_PATH
#error "VXD_GOLDEN_PATH must be defined by CMake"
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
using Vixen::Editor::PackRecipeSource;

constexpr const char* kSchema = R"({
  "//": "test projection of the generated schemas.json",
  "render_recipe": { "fields": [], "assetFiles": { "directory": "recipes", "extension": ".vxd", "alternateExtensions": [".vxdt"] } }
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
        std::filesystem::copy_file(VXD_GOLDEN_PATH, root / "recipes" / "boulder.vxd");
        std::filesystem::copy_file(VXD_GOLDEN_PATH, root / "recipes" / "anvil.vxd");
        WriteText(root / "recipes" / "recipes.utdl", "// production recipes live beside the documents\n");
    }
    ~ScopedPack() {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
};

TEST(PackRecipeSource, ReadsTheAssetFacetFromTheSchemaAndThePackIdFromTheManifest) {
    std::string directory, packId, error;
    std::vector<std::string> extensions;
    ASSERT_TRUE(PackRecipeSource::ParseAssetFacet(kSchema, directory, extensions, error)) << error;
    EXPECT_EQ(directory, "recipes");
    EXPECT_EQ(extensions, (std::vector<std::string>{".vxd", ".vxdt"}));
    ASSERT_TRUE(PackRecipeSource::ParseManifestId(kManifest, packId, error)) << error;
    EXPECT_EQ(packId, "probe");

    EXPECT_FALSE(PackRecipeSource::ParseAssetFacet(R"({"render_recipe": {"fields": []}})", directory, extensions, error));
    EXPECT_FALSE(PackRecipeSource::ParseManifestId("{ type: manifest }", packId, error));
}

TEST(PackRecipeSource, ListsThePacksDocumentsByContentIdInOrdinalOrder) {
    ScopedPack pack;
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), "", error)) << error;

    ASSERT_EQ(source.Recipes().size(), 2u);
    EXPECT_EQ(source.Recipes()[0].id, "probe:anvil");
    EXPECT_EQ(source.Recipes()[1].id, "probe:boulder");
    ASSERT_NE(source.Find("probe:boulder"), nullptr);
    EXPECT_EQ(std::filesystem::path(source.Find("probe:boulder")->document).filename(), "boulder.vxd");
    EXPECT_EQ(source.Find("probe:recipes"), nullptr);
    EXPECT_EQ(source.Find("core:boulder"), nullptr);
}

// The R765 round trip at the document level: open a pack recipe, toggle a layer and change a parameter,
// save it back into the pack, reopen it -- every layer is still there with its edited state.
TEST(PackRecipeSource, SavedDocumentReopensWithItsLayersAndEdits) {
    ScopedPack pack;
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), "", error)) << error;
    ASSERT_NE(source.Find("probe:boulder"), nullptr);
    const std::string path = source.Find("probe:boulder")->document;

    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(path, diagnostic)) << diagnostic.message;
    const uint32_t layerCount = model.LayerCount();
    ASSERT_GE(layerCount, 2u);
    ASSERT_GE(model.ParameterCount(), 1u);
    const float edited = model.ParameterMax(0);
    ASSERT_TRUE(model.SetLayerEnabled(layerCount - 1u, false, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetParameterValue(0, edited, diagnostic)) << diagnostic.message;

    std::vector<uint8_t> bytes;
    ASSERT_TRUE(model.Serialize(bytes, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(PackRecipeSource::WriteAtomically(path, bytes, error)) << error;
    EXPECT_FALSE(std::filesystem::exists(path + ".saving"));

    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(path, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopened.LayerCount(), layerCount);
    EXPECT_EQ(reopened.EnabledMask(), model.EnabledMask());
    EXPECT_EQ(reopened.ParameterValue(0), edited);
    for (uint32_t i = 0; i < layerCount; ++i) EXPECT_EQ(reopened.LayerName(i), model.LayerName(i));

    // Saving never drops a flattened container into the pack.
    for (const auto& entry : std::filesystem::directory_iterator(pack.root / "recipes"))
        EXPECT_NE(entry.path().extension(), ".vrc");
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
TEST(PackRecipeSource, AToolGetsThePathsOfAPackInAFolderWithAnyName) {
    for (const std::u8string name : {u8"caf\u00e9", u8"\u65e5\u672c"}) {
        SCOPED_TRACE(std::string(name.begin(), name.end()));
        ScopedPack pack(name);
        PackRecipeSource source;
        std::string error;
        ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), "", error)) << error;
        const auto* recipe = source.Find("probe:boulder");
        ASSERT_NE(recipe, nullptr);
        const auto copied = Vixen::Editor::RunTool(
            CMAKE_PROGRAM_PATH, {"-E", "copy", recipe->path, (pack.root / "copy.vxd").string()});
        EXPECT_EQ(copied.exitCode, 0) << copied.output;
        EXPECT_TRUE(std::filesystem::exists(pack.root / "copy.vxd"));
    }
}

TEST(PackRecipeSource, ATextRecipeIsListedAndSaysWhyItCannotBeOpened) {
    ScopedPack pack;
    WriteText(pack.root / "recipes" / "crate.vxdt", "not compiled\n");
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), "", error)) << error;
    ASSERT_EQ(source.Recipes().size(), 3u);
    const auto* crate = source.Find("probe:crate");
    ASSERT_NE(crate, nullptr);
    EXPECT_TRUE(crate->IsText());
    EXPECT_EQ(std::filesystem::path(crate->path).filename(), "crate.vxdt");
    EXPECT_FALSE(source.Ready(*crate, error));
    EXPECT_NE(error.find("undertow-author"), std::string::npos) << error;
    EXPECT_TRUE(source.Ready(*source.Find("probe:boulder"), error));

    // A save that the tool does not carry out leaves the text as it was.
    EXPECT_FALSE(PackRecipeSource::SaveText(CMAKE_PROGRAM_PATH, *crate, {1, 2, 3}, error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(std::filesystem::exists(crate->document));
}

// A checkout or a restored copy can put an older file in the place of the text.
TEST(PackRecipeSource, ADocumentIsOnlyCurrentForTheTextItWasCompiledFrom) {
    ScopedPack pack;
    const auto text = pack.root / "recipes" / "crate.vxdt";
    WriteText(text, "compiled\n");
    PackRecipeSource source;
    std::string error;
    ASSERT_TRUE(source.Configure(pack.root.string(), (pack.root / "schemas.json").string(), "", error)) << error;
    const auto* crate = source.Find("probe:crate");
    ASSERT_NE(crate, nullptr);
    std::filesystem::copy_file(VXD_GOLDEN_PATH, crate->document);
    const auto written = std::filesystem::last_write_time(text);
    std::filesystem::last_write_time(crate->document, written);
    EXPECT_TRUE(source.Ready(*crate, error)) << error;
    for (const auto replaced : {written - std::chrono::hours(1), written + std::chrono::hours(1)}) {
        std::filesystem::last_write_time(text, replaced);
        EXPECT_FALSE(source.Ready(*crate, error));
    }
}

}  // namespace
