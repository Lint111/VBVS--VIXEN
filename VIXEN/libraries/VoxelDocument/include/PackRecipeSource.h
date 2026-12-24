#pragma once
// R765: the editor opens and saves render-recipe assets through the pack. A pack stores each arbitrary
// render recipe as text (.vxdt) in the directory that the pack schema declares for the render_recipe kind
// (`AssetFilesAt`, projected into the generated schemas.json as "assetFiles"); the pack build flattens it to
// the runtime VRC1 blob. This source lists the recipes by content id (`<pack id>:<file stem>`, the id a
// render_recipe row's `blob:` names).
// The editor has no reader or writer of the text: it edits the layered document (VDC1 .vxd) that the kernel's
// recipe program compiles from it, kept outside the pack, and saves by letting the program write the text
// again. It never writes a flattened .vrc.

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace Vixen::Editor {

struct PackRecipe {
    std::string id;         // "<pack id>:<stem>"
    std::string path;       // absolute path of the text inside the pack
    std::string document;   // the layered document to load, compiled from `path`
};

class PackRecipeSource {
public:
    // The recipe program that is built and installed with VIXEN's programs.
    static std::string InstalledTool();

    // Configure from a pack root (the directory holding manifest.utdl) and the generated pack schema
    // (schemas.json). Reads the pack id from the manifest and the render_recipe asset directory from the
    // schema, then lists the recipes and compiles them with `tool`. Returns false with a reason on failure.
    bool Configure(const std::string& packRoot, const std::string& schemaPath, const std::string& tool,
                   std::string& error);

    // Re-list the recipes (e.g. after a save created a new one) and compile the texts that changed since
    // the last time. Ordinal by id. Waits for the program.
    void Refresh();

    // One run of the recipe program: the texts it compiles, each with the time it had when the run was asked
    // for. It is a value, so that Run can work on another thread while this source stays in use.
    struct Compile {
        struct Text {
            PackRecipe recipe;
            std::filesystem::file_time_type time;
        };
        std::string tool;
        std::string directory;           // of the texts
        std::string compiledDirectory;   // of the documents
        std::vector<Text> texts;
        std::string output;              // what the program printed
    };

    // Refresh in three steps. Changed re-lists the recipes and returns the run they need; no texts means none. A
    // text that did not compile is not returned again until it changes. Finish takes the problems of a run.
    Compile Changed();
    static void Run(Compile& compile);
    void Finish(const Compile& compile);

    // The files of a recipe that the pack does not have yet, for a document to be saved under a new name. Refuses a
    // name that cannot be part of a content id and one whose text exists, also a text that is not listed yet.
    bool NewRecipe(const std::string& name, PackRecipe& recipe, std::string& error) const;

    // Whether the recipe's document can be loaded; if not, the program's reason (file, line, message).
    bool Ready(const PackRecipe& recipe, std::string& error) const;

    // Writes `bytes`, the edited document of a recipe, back as text. Runs the program and waits for it,
    // uses nothing but its arguments, so it may run on any thread. The program refuses when the text
    // changed after the document was compiled; the pack and `recipe.document` are then as before.
    static bool SaveText(const std::string& tool, const PackRecipe& recipe,
                         const std::vector<uint8_t>& bytes, std::string& error);

    bool Configured() const { return configured_; }
    const std::string& PackRoot() const { return packRoot_; }
    const std::string& PackId() const { return packId_; }
    const std::string& AssetDirectory() const { return assetDirectory_; }
    const std::string& Tool() const { return tool_; }
    const std::vector<PackRecipe>& Recipes() const { return recipes_; }

    // File names of compiled documents (.vxd) in the asset directory. A pack holds texts, so these are not listed.
    std::vector<std::string> IgnoredDocuments() const;

    // The listed recipe with this id, or null.
    const PackRecipe* Find(const std::string& id) const;

    // Replace a document atomically: write the bytes to a sibling temporary file, then rename it over
    // the target, so a failed write never leaves a half-written document in the pack.
    static bool WriteAtomically(const std::string& path, const std::vector<uint8_t>& bytes,
                                std::string& error);

    // The asset directory that the schema (schemas.json text) declares for the render_recipe kind.
    static bool ParseAssetDirectory(const std::string& schemaJson, std::string& directory, std::string& error);
    // The pack id a manifest.utdl declares (`id: <bare id>` in its `type: manifest` row).
    static bool ParseManifestId(const std::string& manifestText, std::string& packId, std::string& error);

private:
    PackRecipe FilesOf(const std::string& stem) const;

    bool configured_ = false;
    std::string packRoot_;
    std::string packId_;
    std::string assetDirectory_;
    std::string tool_;
    std::string compiledDirectory_;
    std::unordered_map<std::string, std::filesystem::file_time_type> tried_;   // by text: its time in the last run
    std::unordered_map<std::string, std::string> problems_;                    // by text: why it did not compile
    std::vector<PackRecipe> recipes_;
};

}  // namespace Vixen::Editor
