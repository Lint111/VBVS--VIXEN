#include "PackRecipeSource.h"

#include "ToolProcess.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <sstream>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

namespace Vixen::Editor {
namespace {

constexpr const char* kRecipeKind = "render_recipe";
constexpr const char* kManifestFile = "manifest.utdl";
constexpr const char* kTextExtension = ".vxdt";

bool ReadText(const std::filesystem::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool IsIdChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-';
}

// Whether the recipe's document was compiled from the text as it is now: it has the time of that text.
bool IsCurrent(const PackRecipe& recipe) {
    if (!recipe.IsText()) return true;
    std::error_code ec;
    const auto compiled = std::filesystem::last_write_time(recipe.document, ec);
    if (ec) return false;
    const auto text = std::filesystem::last_write_time(recipe.path, ec);
    return !ec && compiled == text;
}

}  // namespace

bool PackRecipeSource::ParseAssetFacet(const std::string& schemaJson, std::string& directory,
                                       std::vector<std::string>& extensions, std::string& error) {
    const auto schema = nlohmann::json::parse(schemaJson, nullptr, /*allow_exceptions=*/false);
    if (schema.is_discarded() || !schema.is_object()) {
        error = "pack schema is not a JSON object";
        return false;
    }
    if (!schema.contains(kRecipeKind) || !schema.at(kRecipeKind).is_object()) {
        error = "pack schema declares no render_recipe kind";
        return false;
    }
    const auto& kind = schema.at(kRecipeKind);
    if (!kind.contains("assetFiles") || !kind.at("assetFiles").is_object()) {
        error = "render_recipe declares no asset files (AssetFilesAt)";
        return false;
    }
    const auto& facet = kind.at("assetFiles");
    if (!facet.contains("directory") || !facet.at("directory").is_string() ||
        !facet.contains("extension") || !facet.at("extension").is_string()) {
        error = "render_recipe asset facet needs string directory and extension";
        return false;
    }
    directory = facet.at("directory").get<std::string>();
    extensions = {facet.at("extension").get<std::string>()};
    if (facet.contains("alternateExtensions"))
        for (const auto& alternate : facet.at("alternateExtensions"))
            if (alternate.is_string()) extensions.push_back(alternate.get<std::string>());
    return true;
}

bool PackRecipeSource::ParseManifestId(const std::string& manifestText, std::string& packId,
                                       std::string& error) {
    // The manifest row is `{ type: manifest, id: <bare id>, ... }`; the bare id is the only colon-free id
    // in the language. Comment lines never start a key, so scan line starts for `id:`.
    if (manifestText.find("manifest") == std::string::npos) {
        error = "manifest.utdl declares no manifest row";
        return false;
    }
    std::istringstream lines(manifestText);
    std::string line;
    while (std::getline(lines, line)) {
        size_t at = line.find_first_not_of(" \t{");
        if (at == std::string::npos || line.compare(at, 3, "id:") != 0) continue;
        at = line.find_first_not_of(" \t", at + 3);
        if (at == std::string::npos) break;
        if (line[at] == '"') ++at;
        size_t end = at;
        while (end < line.size() && IsIdChar(line[end])) ++end;
        if (end == at) break;
        packId = line.substr(at, end - at);
        return true;
    }
    error = "manifest.utdl has no `id:` field";
    return false;
}

bool PackRecipeSource::Configure(const std::string& packRoot, const std::string& schemaPath,
                                 const std::string& authorTool, std::string& error) {
    configured_ = false;
    recipes_.clear();
    std::error_code ec;
    const auto root = std::filesystem::weakly_canonical(packRoot, ec);
    if (ec || !std::filesystem::is_directory(root)) {
        error = "pack root is not a directory: " + packRoot;
        return false;
    }
    std::string manifest;
    if (!ReadText(root / kManifestFile, manifest)) {
        error = "pack root has no manifest.utdl: " + root.string();
        return false;
    }
    std::string schema;
    if (!ReadText(schemaPath, schema)) {
        error = "cannot read pack schema: " + schemaPath;
        return false;
    }
    if (!ParseManifestId(manifest, packId_, error)) return false;
    if (!ParseAssetFacet(schema, assetDirectory_, assetExtensions_, error)) return false;
    packRoot_ = root.string();
    authorTool_ = authorTool;
    compiledDirectory_ = (std::filesystem::temp_directory_path(ec) / "vixen-editor" /
                          (packId_ + "-" + std::to_string(std::hash<std::string>{}(packRoot_)))).string();
    std::filesystem::create_directories(compiledDirectory_, ec);
    if (ec) {
        error = "cannot create " + compiledDirectory_ + ": " + ec.message();
        return false;
    }
    configured_ = true;
    Refresh();
    return true;
}

void PackRecipeSource::Refresh() {
    recipes_.clear();
    if (!configured_) return;
    const std::filesystem::path directory = std::filesystem::path(packRoot_) / assetDirectory_;
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) return;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        const std::string extension = entry.path().extension().string();
        if (!entry.is_regular_file() ||
            std::find(assetExtensions_.begin(), assetExtensions_.end(), extension) == assetExtensions_.end()) continue;
        const std::string stem = entry.path().stem().string();
        const std::string path = entry.path().string();
        recipes_.push_back({packId_ + ":" + stem, path,
                            extension == kTextExtension
                                ? (std::filesystem::path(compiledDirectory_) / (stem + ".vxd")).string() : path});
    }
    std::sort(recipes_.begin(), recipes_.end(),
              [](const PackRecipe& a, const PackRecipe& b) { return a.id < b.id; });
    if (std::all_of(recipes_.begin(), recipes_.end(), IsCurrent)) return;
    if (authorTool_.empty()) {
        compileOutput_ = "this pack stores its recipes as text, and no undertow-author program is set to compile them";
        return;
    }
    std::vector<std::pair<std::string, std::filesystem::file_time_type>> compiled;   // document, and the time of its text
    for (const auto& recipe : recipes_) {
        if (!recipe.IsText()) continue;
        compiled.emplace_back(recipe.document, std::filesystem::last_write_time(recipe.path, ec));
        // A stale document must not look like the result of this compile when its text does not compile.
        if (!IsCurrent(recipe)) std::filesystem::remove(recipe.document, ec);
    }
    compileOutput_ = RunTool(authorTool_, {"recipe", "import", directory.string(), "-o", compiledDirectory_}).output;
    for (const auto& [document, text] : compiled) std::filesystem::last_write_time(document, text, ec);
}

const PackRecipe* PackRecipeSource::Find(const std::string& id) const {
    const auto found = std::find_if(recipes_.begin(), recipes_.end(),
                                    [&](const PackRecipe& recipe) { return recipe.id == id; });
    return found == recipes_.end() ? nullptr : &*found;
}

bool PackRecipeSource::Ready(const PackRecipe& recipe, std::string& error) const {
    if (IsCurrent(recipe)) return true;
    // The tool prints one line per problem, `<file>:<line>:<column>: error: ...`; keep this recipe's.
    error.clear();
    std::istringstream lines(compileOutput_);
    for (std::string line; std::getline(lines, line);)
        if (line.starts_with(recipe.path + ":")) error += (error.empty() ? "" : "\n") + line;
    if (error.empty()) error = "cannot compile " + recipe.path + ": " + compileOutput_;
    return false;
}

bool PackRecipeSource::SaveText(const std::string& authorTool, const PackRecipe& recipe,
                                const std::vector<uint8_t>& bytes, std::string& error) {
    const std::string edited = recipe.document + ".edited";
    if (!WriteAtomically(edited, bytes, error)) return false;
    // The tool also brings the edited document up to date with the text it wrote.
    const auto result = RunTool(authorTool, {"recipe", "export", edited, "-o", recipe.path});
    if (result.exitCode != 0) {
        error = "cannot save " + recipe.path + ": " + result.output;
        return false;
    }
    std::error_code ec;
    std::filesystem::last_write_time(edited, std::filesystem::last_write_time(recipe.path, ec), ec);
    std::filesystem::rename(edited, recipe.document, ec);
    if (ec) error = "cannot replace " + recipe.document + ": " + ec.message();
    return !ec;
}

bool PackRecipeSource::WriteAtomically(const std::string& path, const std::vector<uint8_t>& bytes,
                                       std::string& error) {
    const std::filesystem::path target(path);
    const std::filesystem::path temporary = target.string() + ".saving";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot open " + temporary.string();
            return false;
        }
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out) {
            error = "write failed: " + temporary.string();
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(temporary, target, ec);
    if (ec) {
        std::filesystem::remove(temporary, ec);
        error = "cannot replace " + target.string();
        return false;
    }
    return true;
}

}  // namespace Vixen::Editor
