// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
#include "Settings/RenderSettings.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

namespace Vixen::RenderGraph {

namespace {

namespace ys = ::yeroket::settings;

RenderSettingsStore g_active{};
std::uint64_t g_revision = 0;
bool g_initialised = false;
std::string g_qualityProfile;

void CollectLine(void* user, const char* line) {
    auto* out = static_cast<std::string*>(user);
    out->append(line);
    out->push_back('\n');
}

const RenderSettingsStore& EnsureActive() noexcept {
    if (!g_initialised) {
        g_active = DefaultRenderSettings();
        g_initialised = true;
    }
    return g_active;
}

std::size_t FindKind(std::string_view name) noexcept {
    for (std::size_t i = 0; i < Vixen::Settings::kSettingsKindCount; ++i) {
        if (name == Vixen::Settings::kSettingsKinds[i].name) return i;
    }
    return Vixen::Settings::kSettingsKindCount;
}

// A file-free session and pre-transport quality records use sampled lighting.
// Keep legacy fields readable for strict version-one records. No keys are dropped.
void ResolveSessionLighting(RenderSettingsStore& store, std::string_view profile) noexcept {
    store.photon_gi_settings.transport_enabled = profile != "core:off";
}

std::string SelectedQualityProfile(std::string_view record) {
    const auto json = nlohmann::json::parse(record.begin(), record.end(), nullptr, /*allow_exceptions=*/false);
    if (json.is_discarded() || !json.is_object()) return {};
    const auto settings = json.find("settings");
    if (settings == json.end() || !settings->is_object()) return {};
    const auto renderPath = settings->find("render_path_settings");
    if (renderPath == settings->end() || !renderPath->is_object()) return {};
    const auto quality = renderPath->find("quality");
    if (quality == renderPath->end() || !quality->is_string()) return {};
    return quality->get<std::string>();
}

}  // namespace

RenderSettingsStore DefaultRenderSettings() noexcept {
    RenderSettingsStore store{};
    std::memset(&store, 0, sizeof(store));
    static constexpr std::string_view kEmpty = R"({"formatVersion":1,"settings":{}})";
    (void)Vixen::Settings::ResolveSettings(store, kEmpty, nullptr, 0, ys::Mode::Lenient);
    ResolveSessionLighting(store, {});
    return store;
}

const RenderSettingsStore& ActiveRenderSettings() noexcept { return EnsureActive(); }

RenderSettingsLoadResult ApplyRenderSettingsRecord(std::string_view record, bool strict) {
    RenderSettingsLoadResult result;
    RenderSettingsStore candidate{};
    std::memset(&candidate, 0, sizeof(candidate));
    const std::string recordText(record);
    const std::string selectedProfile = SelectedQualityProfile(record);
    ::yeroket::settings::ProfileRow profile{
        "render_quality", selectedProfile.c_str(), recordText.c_str()};
    const ys::Result resolved = Vixen::Settings::ResolveSettings(
        candidate, record, selectedProfile.empty() ? nullptr : &profile, selectedProfile.empty() ? 0 : 1,
        strict ? ys::Mode::Strict : ys::Mode::Lenient, &CollectLine,
        &result.diagnostics);
    result.ok = resolved.ok;
    if (resolved.ok) {
        ResolveSessionLighting(candidate, selectedProfile);
        g_active = candidate;
        g_initialised = true;
        g_qualityProfile = selectedProfile;
        ++g_revision;
    }
    return result;
}

RenderSettingsLoadResult ApplyRenderSettingsFile(const std::filesystem::path& file, bool strict) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return {false, "render settings: cannot read '" + file.string() + "'\n"};
    }
    std::ostringstream text;
    text << in.rdbuf();
    return ApplyRenderSettingsRecord(text.str(), strict);
}

bool ConsumeRenderSettingsArgument(int& argc, char** argv, bool strict, std::string& error) {
    constexpr std::string_view kFlag = "--render-settings";
    std::string file;
    bool found = false;
    int kept = 1;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == kFlag && index + 1 < argc) {
            file = argv[++index];
            found = true;
        } else if (argument.starts_with("--render-settings=")) {
            file = std::string(argument.substr(kFlag.size() + 1));
            found = true;
        } else {
            argv[kept++] = argv[index];
        }
    }
    argc = kept;
    if (!found) return true;
    const RenderSettingsLoadResult loaded = ApplyRenderSettingsFile(file, strict);
    if (!loaded.ok) {
        error = "render settings '" + file + "' refused:\n" + loaded.diagnostics;
        return false;
    }
    return true;
}

void ResetRenderSettings() noexcept {
    g_active = DefaultRenderSettings();
    g_initialised = true;
    g_qualityProfile.clear();
    ++g_revision;
}

std::uint64_t RenderSettingsRevision() noexcept { return g_revision; }

std::string_view RenderSettingsQualityProfile() noexcept { return g_qualityProfile; }

bool RenderSettingAssigned(std::string_view kind, std::string_view field) noexcept {
    const RenderSettingsStore& store = EnsureActive();
    const std::size_t k = FindKind(kind);
    if (k == Vixen::Settings::kSettingsKindCount) return false;
    const ys::KindDesc& desc = Vixen::Settings::kSettingsKinds[k];
    for (std::uint16_t f = 0; f < desc.fieldCount && f < 64; ++f) {
        if (field == desc.fields[f].name) return ((store.assigned[desc.assignedIndex] >> f) & 1u) != 0;
    }
    return false;
}

RenderSettingsStore& OverrideActiveRenderSettings() noexcept {
    (void)EnsureActive();
    ++g_revision;
    return g_active;
}

std::string DescribeRenderSettings(const RenderSettingsStore& store) {
    std::ostringstream out;
    const auto* base = reinterpret_cast<const unsigned char*>(&store);
    for (std::size_t k = 0; k < Vixen::Settings::kSettingsKindCount; ++k) {
        const ys::KindDesc& kind = Vixen::Settings::kSettingsKinds[k];
        if (kind.profile) continue;
        for (std::uint16_t f = 0; f < kind.fieldCount; ++f) {
            const ys::FieldDesc& field = kind.fields[f];
            // The selected profile identifies the source record, not an effective renderer value.
            if (std::string_view{kind.name} == "render_path_settings" && std::string_view{field.name} == "quality") continue;
            const unsigned char* at = base + kind.storeOffset + field.offset;
            out << kind.name << '.' << field.name << '=';
            switch (field.type) {
                case ys::FieldType::F32: { float v; std::memcpy(&v, at, sizeof(v)); out << v; break; }
                case ys::FieldType::F64: { double v; std::memcpy(&v, at, sizeof(v)); out << v; break; }
                case ys::FieldType::I32: { std::int32_t v; std::memcpy(&v, at, sizeof(v)); out << v; break; }
                case ys::FieldType::I64: { std::int64_t v; std::memcpy(&v, at, sizeof(v)); out << v; break; }
                case ys::FieldType::U64: { std::uint64_t v; std::memcpy(&v, at, sizeof(v)); out << v; break; }
                default: { std::uint32_t v; std::memcpy(&v, at, sizeof(v)); out << v; break; }
            }
            out << '\n';
        }
    }
    return out.str();
}

std::string RenderSettingsHash(const RenderSettingsStore& store) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const char c : DescribeRenderSettings(store)) {
        hash ^= static_cast<unsigned char>(c);
        hash *= 1099511628211ull;
    }
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

}  // namespace Vixen::RenderGraph
