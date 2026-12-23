#pragma once
// R765: the editor opens and saves render-recipe assets through the pack. A pack stores each arbitrary
// render recipe as text (.vxdt) in the directory that the pack schema declares for the render_recipe kind
// (`AssetFilesAt`, projected into the generated schemas.json as "assetFiles"); the pack build flattens it to
// the runtime VRC1 blob. This source lists the recipes by content id (`<pack id>:<file stem>`, the id a
// render_recipe row's `blob:` names).
// The editor has no reader or writer of the text: it edits the layered document (VDC1 .vxd) that the author
// tool compiles from it, kept outside the pack, and saves by letting the tool write the text again. A pack
// that still stores a .vxd is edited in place. It never writes a flattened .vrc.

#include <cstdint>
#include <string>
#include <vector>

namespace Vixen::Editor {

struct PackRecipe {
    std::string id;         // "<pack id>:<stem>"
    std::string path;       // absolute path of the authored file inside the pack
    std::string document;   // the layered document to load: compiled from `path`, or `path` itself for a .vxd
    bool IsText() const { return document != path; }
};

class PackRecipeSource {
public:
    // Configure from a pack root (the directory holding manifest.utdl) and the generated pack schema
    // (schemas.json). Reads the pack id from the manifest and the render_recipe asset directory and
    // extensions from the schema, then lists the recipes. `authorTool` is the undertow-author program; a
    // pack without text recipes needs none. Returns false with a reason on failure.
    bool Configure(const std::string& packRoot, const std::string& schemaPath, const std::string& authorTool,
                   std::string& error);

    // Re-list the recipes (e.g. after a save created a new one) and compile the texts that changed since
    // the last time. Ordinal by id.
    void Refresh();

    // Whether the recipe's document can be loaded; if not, the author tool's reason (file, line, message).
    bool Ready(const PackRecipe& recipe, std::string& error) const;

    // Writes `bytes`, the edited document of a text recipe, back as text. Runs the author tool and waits
    // for it, uses nothing but its arguments, so it may run on any thread. The tool refuses when the text
    // changed after the document was compiled; the pack and `recipe.document` are then as before.
    static bool SaveText(const std::string& authorTool, const PackRecipe& recipe,
                         const std::vector<uint8_t>& bytes, std::string& error);

    bool Configured() const { return configured_; }
    const std::string& PackRoot() const { return packRoot_; }
    const std::string& PackId() const { return packId_; }
    const std::string& AssetDirectory() const { return assetDirectory_; }
    const std::vector<std::string>& AssetExtensions() const { return assetExtensions_; }
    const std::string& AuthorTool() const { return authorTool_; }
    const std::vector<PackRecipe>& Recipes() const { return recipes_; }

    // The listed recipe with this id, or null.
    const PackRecipe* Find(const std::string& id) const;

    // Replace a document atomically: write the bytes to a sibling temporary file, then rename it over
    // the target, so a failed write never leaves a half-written document in the pack.
    static bool WriteAtomically(const std::string& path, const std::vector<uint8_t>& bytes,
                                std::string& error);

    // The schema's render_recipe asset facet, parsed from schemas.json text.
    static bool ParseAssetFacet(const std::string& schemaJson, std::string& directory,
                                std::vector<std::string>& extensions, std::string& error);
    // The pack id a manifest.utdl declares (`id: <bare id>` in its `type: manifest` row).
    static bool ParseManifestId(const std::string& manifestText, std::string& packId, std::string& error);

private:
    bool configured_ = false;
    std::string packRoot_;
    std::string packId_;
    std::string assetDirectory_;
    std::vector<std::string> assetExtensions_;
    std::string authorTool_;
    std::string compiledDirectory_;
    std::string compileOutput_;
    std::vector<PackRecipe> recipes_;
};

}  // namespace Vixen::Editor
