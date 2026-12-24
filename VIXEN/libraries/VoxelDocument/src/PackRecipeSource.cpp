#include "PackRecipeSource.h"

#include "RuntimeCachePaths.h"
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
    std::error_code ec;
    const auto compiled = std::filesystem::last_write_time(recipe.document, ec);
    if (ec) return false;
    const auto text = std::filesystem::last_write_time(recipe.path, ec);
    return !ec && compiled == text;
}

}  // namespace

std::string PackRecipeSource::InstalledTool() {
#ifdef _WIN32
    constexpr const char* kProgram = "yeroket-recipe.exe";
#else
    constexpr const char* kProgram = "yeroket-recipe";
#endif
    return (Vixen::ExecutableDirectory() / "recipe-tool" / kProgram).string();
}

bool PackRecipeSource::ParseAssetDirectory(const std::string& schemaJson, std::string& directory, std::string& error) {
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
    if (!facet.contains("directory") || !facet.at("directory").is_string()) {
        error = "render_recipe asset facet needs a string directory";
        return false;
    }
    directory = facet.at("directory").get<std::string>();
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
                                 const std::string& tool, std::string& error) {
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
    if (!ParseAssetDirectory(schema, assetDirectory_, error)) return false;
    packRoot_ = root.string();
    tool_ = tool;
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

PackRecipe PackRecipeSource::FilesOf(const std::string& stem) const {
    return {packId_ + ":" + stem,
            (std::filesystem::path(packRoot_) / assetDirectory_ / (stem + kTextExtension)).string(),
            (std::filesystem::path(compiledDirectory_) / (stem + ".vxd")).string()};
}

bool PackRecipeSource::NewRecipe(const std::string& name, PackRecipe& recipe, std::string& error) const {
    if (!configured_) {
        error = "no pack is open";
        return false;
    }
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    if (name.empty() || !lower(name.front()) || !std::all_of(name.begin(), name.end(), [&](char c) {
            return lower(c) || (c >= '0' && c <= '9') || c == '_';
        })) {
        error = "'" + name + "' is not a recipe name: use lower-case letters, digits and _, and start with a letter";
        return false;
    }
    recipe = FilesOf(name);
    std::error_code ec;
    if (std::filesystem::exists(recipe.path, ec) || ec) {
        error = "the pack already has a recipe '" + recipe.id + "'. Choose another name";
        return false;
    }
    return true;
}

void PackRecipeSource::Refresh() {
    tried_.clear();   // the program itself may have been the problem
    Compile compile = Changed();
    if (compile.texts.empty()) return;
    Run(compile);
    Finish(compile);
}

PackRecipeSource::Compile PackRecipeSource::Changed() {
    recipes_.clear();
    if (!configured_) return {};
    const std::filesystem::path directory = std::filesystem::path(packRoot_) / assetDirectory_;
    std::error_code ec;
    std::vector<Compile::Text> all;
    for (std::filesystem::directory_iterator entry(directory, ec), end; !ec && entry != end; entry.increment(ec)) {
        std::error_code gone;   // a text can be removed or replaced while it is listed
        if (!entry->is_regular_file(gone) || entry->path().extension() != kTextExtension) continue;
        const auto time = entry->last_write_time(gone);
        if (gone) continue;
        all.push_back({FilesOf(entry->path().stem().string()), time});
    }
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.recipe.id < b.recipe.id; });

    Compile compile{tool_, directory.string(), compiledDirectory_, {}, {}};
    for (const auto& text : all) {
        recipes_.push_back(text.recipe);
        const auto tried = tried_.find(text.recipe.path);
        if (tried != tried_.end() && tried->second == text.time) continue;
        if (IsCurrent(text.recipe)) tried_[text.recipe.path] = text.time;
        else compile.texts.push_back(text);
    }
    // The program compiles one text or the whole directory. The directory is one start of the program, but it
    // also writes the documents that were current.
    if (compile.texts.size() > 1) compile.texts = std::move(all);
    return compile;
}

void PackRecipeSource::Run(Compile& compile) {
    std::error_code ec;
    // A stale document must not look like the result of this compile when its text does not compile. One that cannot
    // be removed (another program has it open) stays stale unless the program writes it.
    std::unordered_map<std::string, std::filesystem::file_time_type> kept;
    for (const auto& text : compile.texts) {
        const auto time = std::filesystem::last_write_time(text.recipe.document, ec);
        if (ec || time == text.time) continue;
        std::filesystem::remove(text.recipe.document, ec);
        if (ec) kept.emplace(text.recipe.document, time);
    }
    const bool one = compile.texts.size() == 1;
    compile.output = RunTool(compile.tool, {"import", one ? compile.texts.front().recipe.path : compile.directory, "-o",
                                            one ? compile.texts.front().recipe.document : compile.compiledDirectory}).output;
    for (const auto& text : compile.texts) {
        const auto stale = kept.find(text.recipe.document);
        if (stale == kept.end() || std::filesystem::last_write_time(text.recipe.document, ec) != stale->second)
            std::filesystem::last_write_time(text.recipe.document, text.time, ec);
    }
}

void PackRecipeSource::Finish(const Compile& compile) {
    std::error_code ec;
    for (const auto& [recipe, time] : compile.texts) {
        tried_[recipe.path] = time;
        problems_.erase(recipe.path);
        if (std::filesystem::last_write_time(recipe.document, ec) == time && !ec) continue;
        // The tool prints one line per problem, `<file>:<line>:<column>: error: ...`; keep this recipe's.
        std::string problem;
        std::istringstream lines(compile.output);
        for (std::string line; std::getline(lines, line);)
            if (line.starts_with(recipe.path + ":")) problem += (problem.empty() ? "" : "\n") + line;
        problems_[recipe.path] = problem.empty() ? "cannot compile " + recipe.path + ": " + compile.output : problem;
    }
}

std::vector<std::string> PackRecipeSource::IgnoredDocuments() const {
    std::vector<std::string> names;
    std::error_code ec;
    const std::filesystem::path directory = std::filesystem::path(packRoot_) / assetDirectory_;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec))
        if (entry.path().extension() == ".vxd") names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

const PackRecipe* PackRecipeSource::Find(const std::string& id) const {
    const auto found = std::find_if(recipes_.begin(), recipes_.end(),
                                    [&](const PackRecipe& recipe) { return recipe.id == id; });
    return found == recipes_.end() ? nullptr : &*found;
}

bool PackRecipeSource::Ready(const PackRecipe& recipe, std::string& error) const {
    if (IsCurrent(recipe)) return true;
    const auto problem = problems_.find(recipe.path);
    error = problem != problems_.end() ? problem->second : recipe.path + " changed and is not compiled yet";
    return false;
}

bool PackRecipeSource::SaveText(const std::string& tool, const PackRecipe& recipe,
                                const std::vector<uint8_t>& bytes, std::string& error) {
    const std::string edited = recipe.document + ".edited";
    if (!WriteAtomically(edited, bytes, error)) return false;
    // The program also brings the edited document up to date with the text it wrote.
    const auto result = RunTool(tool, {"export", edited, "-o", recipe.path});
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
