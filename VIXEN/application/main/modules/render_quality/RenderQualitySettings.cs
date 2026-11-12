using Undertow.Modding.Schema;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// R859 (QC2): the render domain's AppFlow settings. The profile kind has no fields of its own: its rows are the
// quality presets (off, low, medium, high), and each render module's options kind attaches to it. The settings
// are AppFlow state persisted per variant, never world state (R859.16).

// The developer override of the ray-tracing lighting path. Not a quality level: `auto` is the capability gate,
// so the same value is used by every preset. The first member is the default (an enum has no Default facet).
public enum RtLightingMode : byte
{
    Auto = 0,
    Off = 1,
    Force = 2,
}

public static class RenderQualityKinds
{
    public static readonly KindSchema RenderQuality = Simple();

    public static readonly KindSchema RenderPathSettings = Simple(
        F<KindRef<RenderQualityRef>>("quality"),
        // Read at graph build. 1.0 in every preset until an upscaler stands behind a lower scale (GB5).
        F<Float>("render_scale").Range(0.25, 1).Default(1),
        F<EnumOf<RtLightingMode>>("rt_lighting"))
        .Singleton();
}
