// R859 (QC2): the render AppFlow settings store. No GPU. Witnesses that no record means every declared
// default (the pre-settings renderer), that the fixture records reproduce the measured fl/fm/fh
// configurations, that the config accessors read the store, and that captures refuse a record they cannot
// fully resolve.
#include <gtest/gtest.h>

#include "Nodes/ProbeGridConfigNode.h"
#include "Nodes/ReservoirConfigNode.h"
#include "Settings/RenderSettings.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

using namespace Vixen::RenderGraph;

std::filesystem::path Fixture(const char* name) {
    return std::filesystem::path(RENDER_SETTINGS_FIXTURE_DIR) / (std::string(name) + ".json");
}

class RenderSettingsTest : public ::testing::Test {
protected:
    void SetUp() override { ResetRenderSettings(); }
    void TearDown() override { ResetRenderSettings(); }

    static void Apply(const char* fixture) {
        const auto loaded = ApplyRenderSettingsFile(Fixture(fixture), /*strict=*/true);
        ASSERT_TRUE(loaded.ok) << loaded.diagnostics;
        ASSERT_TRUE(loaded.diagnostics.empty()) << loaded.diagnostics;
    }
};

TEST_F(RenderSettingsTest, DefaultSessionSelectsTransportAndOnlyOffOptsOut) {
    EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.transport_enabled, 1u);
    for (const auto* preset : {"fl", "fm", "fh", "low", "medium", "high"}) {
        Apply(preset);
        EXPECT_FALSE(ResolveProbeGridEnabled()) << preset;
        EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.transport_enabled, 1u) << preset;
    }
    Apply("off");
    EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.transport_enabled, 0u);
    ResetRenderSettings();
    EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.transport_enabled, 1u);
}

TEST_F(RenderSettingsTest, QualityOverridesExplicitLegacyTransportFlags) {
    constexpr auto enabledPreset =
        R"({"formatVersion":1,"settings":{"render_path_settings":{"quality":"core:low"},"photon_gi_settings":{"transport_enabled":0}}})";
    constexpr auto disabledPreset =
        R"({"formatVersion":1,"settings":{"render_path_settings":{"quality":"core:off"},"photon_gi_settings":{"transport_enabled":1}}})";
    for (bool strict : {true, false}) {
        SCOPED_TRACE(strict ? "strict" : "lenient");
        ASSERT_TRUE(ApplyRenderSettingsRecord(enabledPreset, strict).ok);
        EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.transport_enabled, 1u);
        ASSERT_TRUE(ApplyRenderSettingsRecord(disabledPreset, strict).ok);
        EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.transport_enabled, 0u);
    }
}

TEST_F(RenderSettingsTest, NoRecordIsEveryCompiledDefaultOfTheOldRenderer) {
    const auto& s = ActiveRenderSettings();
    EXPECT_EQ(s.shadow_settings.enabled, 1u);
    EXPECT_EQ(s.shadow_settings.rays_per_light, 1u);
    EXPECT_EQ(s.shading_sampling_settings.enabled, 0u);
    EXPECT_EQ(s.shading_sampling_settings.spatial_count, 4u);
    EXPECT_EQ(s.shading_sampling_settings.candidate_count, 8u);
    EXPECT_FLOAT_EQ(s.shading_sampling_settings.spatial_radius, 16.0f);
    EXPECT_EQ(s.shading_sampling_settings.temporal_cap, 32u);
    EXPECT_EQ(s.shading_sampling_settings.biased_mode, 0u);
    EXPECT_FLOAT_EQ(s.shading_sampling_settings.light_tree_cut_threshold, 0.01f);
    EXPECT_EQ(s.probe_gi_settings.enabled, 0u);
    EXPECT_EQ(s.probe_gi_settings.rays_per_probe, 64u);
    EXPECT_EQ(s.probe_gi_settings.amortization_factor, 8u);
    EXPECT_EQ(s.probe_gi_settings.count_x, 8u);
    EXPECT_EQ(s.probe_gi_settings.count_y, 8u);
    EXPECT_EQ(s.probe_gi_settings.count_z, 8u);
    EXPECT_FLOAT_EQ(s.probe_gi_settings.hysteresis_rate, 0.02f);
    EXPECT_EQ(s.accumulation_settings.enabled, 0u);
    EXPECT_EQ(s.accumulation_settings.reprojection, 0u);
    EXPECT_FLOAT_EQ(s.accumulation_settings.alpha, 0.0f);
    EXPECT_EQ(s.accumulation_settings.max_frames, 256u);
    EXPECT_EQ(s.accumulation_settings.reset_on_motion, 1u);
    EXPECT_EQ(s.photon_gi_settings.enabled, 0u);
    EXPECT_FLOAT_EQ(s.photon_gi_settings.cell_size, 0.5f);
    EXPECT_FLOAT_EQ(s.photon_gi_settings.temporal_alpha, 0.25f);
    EXPECT_FLOAT_EQ(s.photon_gi_settings.radiance_clamp, 256.0f);
    EXPECT_EQ(s.photon_gi_settings.max_age, 1024u);
    EXPECT_EQ(s.hit_accumulation_settings.enabled, 0u);
    EXPECT_EQ(s.hit_accumulation_settings.resolve, 0u);
    EXPECT_EQ(s.hit_accumulation_settings.lean, 0u);
    EXPECT_EQ(s.hit_accumulation_settings.premerge, 0u);
    EXPECT_FLOAT_EQ(s.hit_accumulation_settings.detail_size, 0.5f);
    EXPECT_FLOAT_EQ(s.hit_accumulation_settings.temporal_alpha, 0.25f);
    EXPECT_FLOAT_EQ(s.traversal_settings.secondary_ray_size_coef, 0.05f);
    EXPECT_FLOAT_EQ(s.render_path_settings.render_scale, 1.0f);
    EXPECT_EQ(s.render_path_settings.rt_lighting, 0u);
}

TEST_F(RenderSettingsTest, DeviceSharesAndRayTargetRoundTrip) {
    EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.frame_ray_cap, 0u);
    EXPECT_FLOAT_EQ(ActiveRenderSettings().device_budgets.staging_share, 0.0625f);
    const auto loaded = ApplyRenderSettingsRecord(
        R"({"formatVersion":1,"settings":{"device_budgets":{"lighting_share":0.75,"upload_share":0.125},"photon_gi_settings":{"frame_ray_cap":6000000}}})",
        true);
    ASSERT_TRUE(loaded.ok) << loaded.diagnostics;
    EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.frame_ray_cap, 6000000u);
    EXPECT_FLOAT_EQ(ActiveRenderSettings().device_budgets.lighting_share, 0.75f);
    EXPECT_FLOAT_EQ(ActiveRenderSettings().device_budgets.upload_share, 0.125f);
}

TEST_F(RenderSettingsTest, OffRecordDiffersFromNoRecordOnlyByTransport) {
    auto expected = ActiveRenderSettings();
    EXPECT_EQ(expected.photon_gi_settings.transport_enabled, 1u);
    expected.photon_gi_settings.transport_enabled = 0u;
    Apply("off");
    EXPECT_EQ(RenderSettingsHash(ActiveRenderSettings()), RenderSettingsHash(expected));
    EXPECT_EQ(RenderSettingsQualityProfile(), "core:off");
    EXPECT_FALSE(RenderSettingAssigned("probe_gi_settings", "enabled"));
}

TEST_F(RenderSettingsTest, RecordSelectsAndReportsItsQualityProfile) {
    const auto loaded = ApplyRenderSettingsRecord(
        R"({"formatVersion":1,"settings":{"probe_gi_settings":{"enabled":1},"render_path_settings":{"quality":"core:medium"}}})",
        /*strict=*/true);
    ASSERT_TRUE(loaded.ok) << loaded.diagnostics;
    EXPECT_EQ(RenderSettingsQualityProfile(), "core:medium");
    EXPECT_EQ(ActiveRenderSettings().render_path_settings.quality, 0u);
    EXPECT_EQ(ActiveRenderSettings().probe_gi_settings.enabled, 1u);

    ResetRenderSettings();
    EXPECT_TRUE(RenderSettingsQualityProfile().empty());
}

TEST_F(RenderSettingsTest, FlFmFhRecordsReproduceTheMeasuredConfigurations) {
    Apply("fl");
    EXPECT_EQ(RenderSettingsQualityProfile(), "core:low");
    {
        const auto& s = ActiveRenderSettings();
        EXPECT_EQ(s.shading_sampling_settings.enabled, 1u);
        EXPECT_EQ(s.shading_sampling_settings.spatial_count, 2u);
        EXPECT_EQ(s.probe_gi_settings.enabled, 1u);
        EXPECT_EQ(s.probe_gi_settings.rays_per_probe, 16u);
        EXPECT_EQ(s.probe_gi_settings.amortization_factor, 16u);
        EXPECT_EQ(s.accumulation_settings.enabled, 1u);
        EXPECT_EQ(s.accumulation_settings.reprojection, 0u);
        EXPECT_EQ(s.photon_gi_settings.enabled, 1u);
        EXPECT_FLOAT_EQ(s.photon_gi_settings.cell_size, 1.0f);
        EXPECT_EQ(s.hit_accumulation_settings.enabled, 0u);
    }
    Apply("fm");
    EXPECT_EQ(RenderSettingsQualityProfile(), "core:medium");
    {
        const auto& s = ActiveRenderSettings();
        EXPECT_EQ(s.shading_sampling_settings.spatial_count, 4u);
        EXPECT_EQ(s.probe_gi_settings.rays_per_probe, 64u);
        EXPECT_EQ(s.probe_gi_settings.amortization_factor, 8u);
        EXPECT_EQ(s.accumulation_settings.reprojection, 1u);
        EXPECT_FLOAT_EQ(s.photon_gi_settings.cell_size, 0.5f);
        EXPECT_EQ(s.hit_accumulation_settings.enabled, 1u);
        EXPECT_EQ(s.hit_accumulation_settings.resolve, 1u);
    }
    Apply("fh");
    EXPECT_EQ(RenderSettingsQualityProfile(), "core:high");
    {
        const auto& s = ActiveRenderSettings();
        EXPECT_EQ(s.shading_sampling_settings.spatial_count, 8u);
        EXPECT_EQ(s.probe_gi_settings.rays_per_probe, 128u);
        EXPECT_EQ(s.probe_gi_settings.amortization_factor, 2u);
        EXPECT_FLOAT_EQ(s.photon_gi_settings.cell_size, 0.25f);
    }
}

TEST_F(RenderSettingsTest, EachFeatureTurnsOnThroughItsFixtureRecord) {
    EXPECT_FALSE(ResolveReservoirEnabled());
    EXPECT_FALSE(ResolveProbeGridEnabled());
    EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.enabled, 0u);
    EXPECT_EQ(ResolveDdgiAmortizationFactor(), 8u);

    Apply("restir-gate");
    EXPECT_TRUE(ResolveReservoirEnabled());
    EXPECT_EQ(ActiveRenderSettings().accumulation_settings.reprojection, 1u);

    Apply("probe-gi");
    EXPECT_EQ(ActiveRenderSettings().probe_gi_settings.enabled, 1u);
    EXPECT_FALSE(ResolveProbeGridEnabled());
    EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.transport_enabled, 1u);
    EXPECT_FALSE(ResolveReservoirEnabled());

    Apply("photon-gi");
    const auto& photon = ActiveRenderSettings().photon_gi_settings;
    EXPECT_EQ(photon.enabled, 1u);
    EXPECT_EQ(photon.transport_enabled, 1u);
    EXPECT_FLOAT_EQ(photon.cell_size, 0.5f);
    EXPECT_EQ(photon.max_age, 1024u);

    Apply("fl");
    EXPECT_EQ(ResolveDdgiAmortizationFactor(), 16u);
    EXPECT_FLOAT_EQ(ActiveRenderSettings().photon_gi_settings.cell_size, 1.0f);

    Apply("shadow-off");
    EXPECT_EQ(ActiveRenderSettings().shadow_settings.enabled, 0u);

    Apply("hit-accumulation");
    EXPECT_EQ(ActiveRenderSettings().hit_accumulation_settings.resolve, 1u);

    Apply("rt-off");
    EXPECT_EQ(ActiveRenderSettings().render_path_settings.rt_lighting, 1u);
}

TEST_F(RenderSettingsTest, AStrictCaptureRefusesWhatItCannotResolveAndKeepsTheActiveSettings) {
    Apply("fm");
    const std::string before = RenderSettingsHash(ActiveRenderSettings());
    const auto refused = ApplyRenderSettingsRecord(
        R"({"formatVersion":1,"settings":{"probe_gi_settings":{"no_such_field":1}}})", /*strict=*/true);
    EXPECT_FALSE(refused.ok);
    EXPECT_NE(refused.diagnostics.find("no_such_field"), std::string::npos) << refused.diagnostics;
    EXPECT_EQ(RenderSettingsHash(ActiveRenderSettings()), before);

    const auto lenient = ApplyRenderSettingsRecord(
        R"({"formatVersion":1,"settings":{"probe_gi_settings":{"no_such_field":1,"enabled":1}}})", /*strict=*/false);
    EXPECT_TRUE(lenient.ok);
    EXPECT_NE(lenient.diagnostics.find("no_such_field"), std::string::npos);
    EXPECT_EQ(ActiveRenderSettings().probe_gi_settings.enabled, 1u);
}

TEST_F(RenderSettingsTest, ValuesAreClampedToTheDeclaredRange) {
    const auto loaded = ApplyRenderSettingsRecord(
        R"({"formatVersion":1,"settings":{"probe_gi_settings":{"rays_per_probe":9999}}})", /*strict=*/true);
    ASSERT_TRUE(loaded.ok) << loaded.diagnostics;
    EXPECT_EQ(ActiveRenderSettings().probe_gi_settings.rays_per_probe, 256u);
}

TEST_F(RenderSettingsTest, RevisionAndHashTrackChanges) {
    const auto revision = RenderSettingsRevision();
    const std::string off = RenderSettingsHash(ActiveRenderSettings());
    Apply("fm");
    EXPECT_GT(RenderSettingsRevision(), revision);
    const std::string fm = RenderSettingsHash(ActiveRenderSettings());
    EXPECT_NE(off, fm);
    EXPECT_EQ(fm.size(), 16u);
    Apply("fm");
    EXPECT_EQ(RenderSettingsHash(ActiveRenderSettings()), fm);
    const auto beforeOverride = RenderSettingsRevision();
    OverrideActiveRenderSettings().probe_gi_settings.enabled = 1u;
    EXPECT_GT(RenderSettingsRevision(), beforeOverride);
}

TEST_F(RenderSettingsTest, EditorDocumentStaysPositionalWhenSelectingQuality) {
    for (const auto* preset : {"off", "medium"}) {
        std::string program = "vixen_editor", flag = "--render-settings";
        std::string file = Fixture(preset).string(), document = "sample_tri_layer.vxd";
        char* argv[] = {program.data(), flag.data(), file.data(), document.data(), nullptr};
        int argc = 4;
        std::string error;
        ASSERT_TRUE(ConsumeRenderSettingsArgument(argc, argv, false, error)) << error;
        ASSERT_EQ(argc, 2);
        EXPECT_STREQ(argv[1], document.c_str());
        EXPECT_EQ(RenderSettingsQualityProfile(), std::string("core:") + preset);
        EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.transport_enabled,
                  std::string_view(preset) == "off" ? 0u : 1u);
    }
}

TEST_F(RenderSettingsTest, CommandLineFlagIsConsumedAndApplied) {
    const std::string path = Fixture("fl").string();
    std::string flag = "--render-settings=" + path;
    std::string other = "--gtest_filter=*";
    std::vector<char*> argv{const_cast<char*>("tool"), flag.data(), other.data(), nullptr};
    int argc = 3;
    std::string error;
    ASSERT_TRUE(ConsumeRenderSettingsArgument(argc, argv.data(), true, error)) << error;
    EXPECT_EQ(argc, 2);
    EXPECT_STREQ(argv[1], "--gtest_filter=*");
    EXPECT_EQ(ActiveRenderSettings().probe_gi_settings.amortization_factor, 16u);

    std::string missing = "--render-settings=" + (Fixture("no-such-fixture")).string();
    std::vector<char*> argv2{const_cast<char*>("tool"), missing.data(), nullptr};
    int argc2 = 2;
    EXPECT_FALSE(ConsumeRenderSettingsArgument(argc2, argv2.data(), true, error));
    EXPECT_NE(error.find("refused"), std::string::npos);
}

// Presets saved before sampled transport (fl/fm/fh) against the ones that replaced them.
constexpr std::array<std::array<const char*, 2>, 3> kLegacyPairs{{{"fl", "low"}, {"fm", "medium"}, {"fh", "high"}}};

// Everything that still decides the picture once a record resolves: all effective values, with the fields
// of the retired producers (photon cells, probe grid, hit-cell resolve) set back to their defaults.
std::string EffectiveLighting() {
    const auto defaults = DefaultRenderSettings();
    auto s = ActiveRenderSettings();
    s.probe_gi_settings = defaults.probe_gi_settings;
    s.hit_accumulation_settings = defaults.hit_accumulation_settings;
    s.photon_gi_settings.enabled = defaults.photon_gi_settings.enabled;
    s.photon_gi_settings.cell_size = defaults.photon_gi_settings.cell_size;
    return DescribeRenderSettings(s);
}

// The application and editor route: the command-line flag with lenient resolution.
void LoadFromCommandLine(const char* preset) {
    std::string program = "VIXEN", flag = "--render-settings", file = Fixture(preset).string();
    char* argv[] = {program.data(), flag.data(), file.data(), nullptr};
    int argc = 3;
    std::string error;
    ASSERT_TRUE(ConsumeRenderSettingsArgument(argc, argv, /*strict=*/false, error)) << preset << ": " << error;
    ASSERT_EQ(argc, 1) << preset;
}

// The preset's own text with `fields` added to its photon_gi_settings row.
std::string WithPhotonFields(const char* preset, const std::string& fields) {
    std::ifstream in(Fixture(preset), std::ios::binary);
    std::string text{std::istreambuf_iterator<char>(in), {}};
    const std::string row = R"("photon_gi_settings":{)", settings = R"("settings":{)";
    if (const auto at = text.find(row); at != std::string::npos) return text.insert(at + row.size(), fields + ",");
    const auto at = text.find(settings);
    if (at == std::string::npos) return {};
    return text.insert(at + settings.size(), row + fields + "},");
}

TEST_F(RenderSettingsTest, CaptureAndCommandLineResolveEveryPresetAlike) {
    for (const auto* preset : {"fl", "fm", "fh", "low", "medium", "high", "off"}) {
        SCOPED_TRACE(preset);
        Apply(preset);
        const std::string capture = DescribeRenderSettings(ActiveRenderSettings());
        const std::string profile(RenderSettingsQualityProfile());
        ResetRenderSettings();
        LoadFromCommandLine(preset);
        EXPECT_EQ(DescribeRenderSettings(ActiveRenderSettings()), capture);
        EXPECT_EQ(RenderSettingsQualityProfile(), profile);
    }
}

TEST_F(RenderSettingsTest, LegacyPresetsResolveToTheLightingOfTheirReplacements) {
    for (const auto& [legacy, current] : kLegacyPairs) {
        SCOPED_TRACE(legacy);
        Apply(current);
        const std::string expected = EffectiveLighting();
        const std::string profile(RenderSettingsQualityProfile());
        EXPECT_TRUE(ResolveReservoirEnabled());
        EXPECT_EQ(ActiveRenderSettings().accumulation_settings.enabled, 1u);
        for (const bool commandLine : {false, true}) {
            SCOPED_TRACE(commandLine ? "command line" : "capture");
            ResetRenderSettings();
            commandLine ? LoadFromCommandLine(legacy) : Apply(legacy);
            EXPECT_EQ(EffectiveLighting(), expected);
            EXPECT_EQ(RenderSettingsQualityProfile(), profile);
            EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.transport_enabled, 1u);
            EXPECT_FALSE(ResolveProbeGridEnabled());
        }
    }
}

TEST_F(RenderSettingsTest, FileFreeStartupMatchesACommandLineWithoutTheFlag) {
    const std::string fileFree = DescribeRenderSettings(ActiveRenderSettings());
    std::string program = "VIXEN";
    char* argv[] = {program.data(), nullptr};
    int argc = 1;
    std::string error;
    ASSERT_TRUE(ConsumeRenderSettingsArgument(argc, argv, /*strict=*/false, error)) << error;
    EXPECT_EQ(DescribeRenderSettings(ActiveRenderSettings()), fileFree);
    EXPECT_TRUE(RenderSettingsQualityProfile().empty());

    // Sampled transport is on without a file, while reservoir reuse and accumulation stay opt-in.
    const auto& s = ActiveRenderSettings();
    EXPECT_EQ(s.photon_gi_settings.transport_enabled, 1u);
    EXPECT_FALSE(ResolveReservoirEnabled());
    EXPECT_EQ(s.accumulation_settings.enabled, 0u);

    // Off removes transport and nothing else, by either route.
    auto off = DefaultRenderSettings();
    off.photon_gi_settings.transport_enabled = 0u;
    for (const bool commandLine : {false, true}) {
        ResetRenderSettings();
        commandLine ? LoadFromCommandLine("off") : Apply("off");
        EXPECT_EQ(DescribeRenderSettings(ActiveRenderSettings()), DescribeRenderSettings(off));
    }
}

TEST_F(RenderSettingsTest, HistoryBudgetViewAndLaunchShareSurviveEveryPreset) {
    const auto defaults = DefaultRenderSettings().photon_gi_settings;
    ASSERT_EQ(defaults.transport_history, 1u);
    ASSERT_EQ(defaults.budget_view, 0u);
    ASSERT_FLOAT_EQ(defaults.launch_share, 0.5f);
    for (const auto* preset : {"fl", "fm", "fh", "low", "medium", "high", "off"}) {
        SCOPED_TRACE(preset);
        Apply(preset);
        EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.transport_history, defaults.transport_history);
        EXPECT_EQ(ActiveRenderSettings().photon_gi_settings.budget_view, defaults.budget_view);
        EXPECT_FLOAT_EQ(ActiveRenderSettings().photon_gi_settings.launch_share, defaults.launch_share);

        const std::string record =
            WithPhotonFields(preset, R"("transport_history":0,"budget_view":2,"launch_share":0.25)");
        for (const bool strict : {true, false}) {
            SCOPED_TRACE(strict ? "strict" : "lenient");
            ResetRenderSettings();
            const auto loaded = ApplyRenderSettingsRecord(record, strict);
            ASSERT_TRUE(loaded.ok) << loaded.diagnostics;
            EXPECT_TRUE(loaded.diagnostics.empty()) << loaded.diagnostics;
            const auto& gi = ActiveRenderSettings().photon_gi_settings;
            EXPECT_EQ(gi.transport_history, 0u);
            EXPECT_EQ(gi.budget_view, 2u);
            EXPECT_FLOAT_EQ(gi.launch_share, 0.25f);
            EXPECT_EQ(gi.transport_enabled, std::string_view(preset) == "off" ? 0u : 1u);
        }
    }
}

}  // namespace
