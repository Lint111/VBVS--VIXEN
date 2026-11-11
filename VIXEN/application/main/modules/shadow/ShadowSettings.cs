using Undertow.Modding.Schema;
using Yeroket.Util.KernelFramework;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// R859 (QC2): the options of the shadow render module, declared beside its source (R675.1). The rows are the
// presets of RenderQuality (a preset names only the fields it varies); a field it leaves out takes the default written here, and the defaults are
// today's compiled values, so the `off` preset (no record) is the renderer as it was before settings existed.
public readonly struct ShadowSettings { }

[KernelSystem("vixen:shadow-settings")]
[Declare(typeof(ShadowSettings))]
public sealed class ShadowSettingsSystem { }

public static class ShadowSettingsKinds
{
    public static readonly KindSchema ShadowSettings = Simple(
        F<Bool>("Enabled").Default(1),
        // Hard shadows only today: no shader effect above 1 (soft shadows are not built).
        F<UInt>("RaysPerLight").Range(1, 16).Default(1))
        .AttachTo<RenderQualityRef>();
}
