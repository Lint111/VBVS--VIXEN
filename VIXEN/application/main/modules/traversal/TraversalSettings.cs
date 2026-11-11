using Undertow.Modding.Schema;
using Yeroket.Util.KernelFramework;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// R859 (QC2): the options of the traversal render module, declared beside its source (R675.1). The rows are the
// presets of RenderQuality (a preset names only the fields it varies); a field it leaves out takes the default written here, and the defaults are
// today's compiled values, so the `off` preset (no record) is the renderer as it was before settings existed.
public readonly struct TraversalSettings { }

[KernelSystem("vixen:traversal-settings")]
[Declare(typeof(TraversalSettings))]
public sealed class TraversalSettingsSystem { }

public static class TraversalSettingsKinds
{
    public static readonly KindSchema TraversalSettings = Simple(
        // Shadow and probe rays: the node-size coefficient of the mip-shade early-out (M4b).
        F<Float>("SecondaryRaySizeCoef").Range(0, 1).Default(0.05))
        .AttachTo<RenderQualityRef>();
}
