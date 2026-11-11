using Undertow.Modding.Schema;
using Yeroket.Util.KernelFramework;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// R859 (QC2): the options of the probe_gi render module, declared beside its source (R675.1). The rows are the
// presets of RenderQuality (a preset names only the fields it varies); a field it leaves out takes the default written here, and the defaults are
// today's compiled values, so the `off` preset (no record) is the renderer as it was before settings existed.
public readonly struct ProbeGiSettings { }

[KernelSystem("vixen:probe-gi-settings")]
[Declare(typeof(ProbeGiSettings))]
public sealed class ProbeGiSettingsSystem { }

public static class ProbeGiSettingsKinds
{
    public static readonly KindSchema ProbeGiSettings = Simple(
        F<Bool>("Enabled").Default(0),
        // 256 is the probe-update workgroup width (ProbeUpdate.comp local_size_x).
        F<UInt>("RaysPerProbe").Range(1, 256).Default(64),
        F<UInt>("AmortizationFactor").Range(1, 64).Default(8),
        F<UInt>("CountX").Range(1, 64).Default(8),
        F<UInt>("CountY").Range(1, 64).Default(8),
        F<UInt>("CountZ").Range(1, 64).Default(8),
        F<Float>("HysteresisRate").Range(0, 1).Default(0.02))
        .AttachTo<RenderQualityRef>();
}
