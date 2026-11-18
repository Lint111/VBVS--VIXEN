// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
// R859 (QC2): the render AppFlow settings in effect. One process-wide store, filled from the per-variant
// settings record (--render-settings <file>) and read by the config nodes and the graph builder. With no
// record every field is its declared default, which is the renderer as it was before settings existed
// (the `off` preset). Settings are AppFlow state, never world state (R859.16).
#pragma once

#include "Generated/RenderSettings.g.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace Vixen::RenderGraph {

using RenderSettingsStore = Vixen::Settings::SettingsStore;

struct RenderSettingsLoadResult {
    bool ok = false;
    std::string diagnostics;  // one located line per dropped or refused key
};

/// The effective settings. Read at graph build and by the config nodes at compile; never changes mid-frame.
const RenderSettingsStore& ActiveRenderSettings() noexcept;

/// Every declared default (the `off` preset).
RenderSettingsStore DefaultRenderSettings() noexcept;

/// Resolve `record` over the declared defaults and make it active. Strict (captures): a record that names an
/// unknown kind, field, enum value or profile is refused whole and the active settings stay as they were.
/// Lenient: unknown keys are dropped with a diagnostic. A malformed record is refused in both modes.
RenderSettingsLoadResult ApplyRenderSettingsRecord(std::string_view record, bool strict);
RenderSettingsLoadResult ApplyRenderSettingsFile(const std::filesystem::path& file, bool strict);

/// Command-line seam shared by the app, the capture tools and the scenario runners: removes
/// `--render-settings <file>` or `--render-settings=<file>` from argv and applies the file. Captures pass
/// `strict` so a record they cannot fully resolve fails the run instead of silently rendering something
/// else. Returns false and fills `error` on a refused or unreadable record. With no flag nothing changes
/// (the declared defaults stay in effect).
bool ConsumeRenderSettingsArgument(int& argc, char** argv, bool strict, std::string& error);

/// Back to the declared defaults.
void ResetRenderSettings() noexcept;

/// Bumps on every apply or override, so a host can tell at a frame boundary that a graph rebuild is due.
std::uint64_t RenderSettingsRevision() noexcept;

/// The profile id selected by the applied settings record, empty when no profile was selected.
std::string_view RenderSettingsQualityProfile() noexcept;

/// True when the applied record set `kind.field` itself (not a default).
bool RenderSettingAssigned(std::string_view kind, std::string_view field) noexcept;

/// In-process override of the active store for scripted demo scenes (replaces the old setenv forcing).
/// The mutation counts as a revision.
RenderSettingsStore& OverrideActiveRenderSettings() noexcept;

/// The effective values, one `kind.field=value` line per field in descriptor order. Printed by captures
/// and benches so a result names what it ran with.
std::string DescribeRenderSettings(const RenderSettingsStore& store);

/// FNV-1a 64 over DescribeRenderSettings, as 16 hex digits.
std::string RenderSettingsHash(const RenderSettingsStore& store);

}  // namespace Vixen::RenderGraph
