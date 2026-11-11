using Undertow.Modding.Schema;
using Yeroket.Util.KernelFramework;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// R859 (QC2): the options of the shading_sampling render module, declared beside its source (R675.1). The rows are the
// presets of RenderQuality (a preset names only the fields it varies); a field it leaves out takes the default written here, and the defaults are
// today's compiled values, so the `off` preset (no record) is the renderer as it was before settings existed.
public readonly struct ShadingSamplingSettings { }

[KernelSystem("vixen:shading-sampling-settings")]
[Declare(typeof(ShadingSamplingSettings))]
public sealed class ShadingSamplingSettingsSystem { }

public static class ShadingSamplingSettingsKinds
{
    public static readonly KindSchema ShadingSamplingSettings = Simple(
        F<Bool>("Enabled").Default(0),
        F<UInt>("SpatialCount").Range(0, 16).Default(4),
        F<UInt>("CandidateCount").Range(1, 64).Default(8),
        F<Float>("SpatialRadius").Range(1, 64).Default(16),
        F<UInt>("TemporalCap").Range(1, 255).Default(32),
        F<Bool>("BiasedMode").Default(0),
        F<Float>("LightTreeCutThreshold").Range(0, 1).Default(0.01))
        .AttachTo<RenderQualityRef>();
}
