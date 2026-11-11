using Undertow.Modding.Schema;
using Yeroket.Util.KernelFramework;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// R859 (QC2): the options of the accumulation render module, declared beside its source (R675.1). The rows are the
// presets of RenderQuality (a preset names only the fields it varies); a field it leaves out takes the default written here, and the defaults are
// today's compiled values, so the `off` preset (no record) is the renderer as it was before settings existed.
public readonly struct AccumulationSettings { }

[KernelSystem("vixen:accumulation-settings")]
[Declare(typeof(AccumulationSettings))]
public sealed class AccumulationSettingsSystem { }

public static class AccumulationSettingsKinds
{
    public static readonly KindSchema AccumulationSettings = Simple(
        F<Bool>("Enabled").Default(0),
        F<Bool>("Reprojection").Default(0),
        // 0 is the converging 1/N mode.
        F<Float>("Alpha").Range(0, 1).Default(0),
        F<UInt>("MaxFrames").Range(1, 4096).Default(256),
        F<Bool>("ResetOnMotion").Default(1))
        .AttachTo<RenderQualityRef>();
}
