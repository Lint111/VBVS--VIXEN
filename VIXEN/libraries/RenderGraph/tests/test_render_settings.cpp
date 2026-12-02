// R859 (QC2): the render AppFlow settings store. No GPU. Witnesses that no record means every declared
// default (the pre-settings renderer), that the fixture records reproduce the measured fl/fm/fh
// configurations, that the config accessors read the store, and that captures refuse a record they cannot
// fully resolve.
#include <gtest/gtest.h>

#include "Nodes/PhotonCellParamsConfigNode.h"
#include "Nodes/ProbeGridConfigNode.h"
#include "Nodes/ReservoirConfigNode.h"
#include "Settings/RenderSettings.h"

#include <filesystem>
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

TEST_F(RenderSettingsTest, OffRecordEqualsNoRecord) {
    const std::string before = RenderSettingsHash(ActiveRenderSettings());
    Apply("off");
    EXPECT_EQ(RenderSettingsHash(ActiveRenderSettings()), before);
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
    EXPECT_FALSE(PhotonCellParamsConfigNode::FeatureEnabled());
    EXPECT_EQ(ResolveDdgiAmortizationFactor(), 8u);

    Apply("restir-gate");
    EXPECT_TRUE(ResolveReservoirEnabled());
    EXPECT_EQ(ActiveRenderSettings().accumulation_settings.reprojection, 1u);

    Apply("probe-gi");
    EXPECT_TRUE(ResolveProbeGridEnabled());
    EXPECT_FALSE(ResolveReservoirEnabled());

    Apply("photon-gi");
    EXPECT_TRUE(PhotonCellParamsConfigNode::FeatureEnabled());
    const PhotonCellConfiguration photon = PhotonCellParamsConfigNode::ReadConfiguration();
    EXPECT_FLOAT_EQ(photon.cellSize0, 0.5f);
    EXPECT_EQ(photon.maxAge, 1024u);

    Apply("fl");
    EXPECT_EQ(ResolveDdgiAmortizationFactor(), 16u);
    EXPECT_FLOAT_EQ(PhotonCellParamsConfigNode::ReadConfiguration().cellSize0, 1.0f);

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

}  // namespace
