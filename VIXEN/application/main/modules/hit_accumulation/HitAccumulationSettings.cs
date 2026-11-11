using Undertow.Modding.Schema;
using Yeroket.Util.KernelFramework;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// R859 (QC2): the options of the hit_accumulation render module, declared beside its source (R675.1). The rows are the
// presets of RenderQuality (a preset names only the fields it varies); a field it leaves out takes the default written here, and the defaults are
// today's compiled values, so the `off` preset (no record) is the renderer as it was before settings existed.
public readonly struct HitAccumulationSettings { }

[KernelSystem("vixen:hit-accumulation-settings")]
[Declare(typeof(HitAccumulationSettings))]
public sealed class HitAccumulationSettingsSystem { }

public static class HitAccumulationSettingsKinds
{
    public static readonly KindSchema HitAccumulationSettings = Simple(
        F<Bool>("Enabled").Default(0),
        // Resolve needs Enabled; Lean needs Resolve (the graph builder applies both rules).
        F<Bool>("Resolve").Default(0),
        F<Bool>("Lean").Default(0),
        F<Bool>("Premerge").Default(0),
        F<Float>("DetailSize").Range(0.001, 8).Default(0.5),
        F<Float>("TemporalAlpha").Range(0, 1).Default(0.25))
        .AttachTo<RenderQualityRef>();
}
