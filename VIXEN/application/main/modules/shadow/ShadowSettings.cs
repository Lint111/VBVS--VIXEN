using Undertow.Modding.Schema;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// R859 (QC2): the options of the shadow render module, declared beside its source (R675.1). The rows are the
// presets of RenderQuality (a preset names only the fields it varies); a field it leaves out takes the default written here, and the defaults are
// today's compiled values, so the `off` preset (no record) is the renderer as it was before settings existed.
public static class ShadowSettingsKinds
{
    public static readonly KindSchema ShadowSettings = Simple(
        F<Bool>("enabled").Default(1),
        // Hard shadows only today: no shader effect above 1 (soft shadows are not built).
        F<UInt>("rays_per_light").Range(1, 16).Default(1))
        .AttachTo<RenderQualityRef>();
}
