using Undertow.Modding.Schema;
using Yeroket.Util.KernelFramework;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// R859 (QC2): the options of the photon_gi render module, declared beside its source (R675.1). The rows are the
// presets of RenderQuality (a preset names only the fields it varies); a field it leaves out takes the default written here, and the defaults are
// today's compiled values, so the `off` preset (no record) is the renderer as it was before settings existed.
public readonly struct PhotonGiSettings { }

[KernelSystem("vixen:photon-gi-settings")]
[Declare(typeof(PhotonGiSettings))]
public sealed class PhotonGiSettingsSystem { }

public static class PhotonGiSettingsKinds
{
    public static readonly KindSchema PhotonGiSettings = Simple(
        F<Bool>("Enabled").Default(0),
        F<Float>("CellSize").Range(0.05, 8).Default(0.5),
        F<Float>("TemporalAlpha").Range(0, 1).Default(0.25),
        F<Float>("RadianceClamp").Range(0, 65536).Default(256),
        // Half the generation range of PhotonCells.h (kHalfGenerationRange).
        F<UInt>("MaxAge").Range(1, 524288).Default(1024))
        .AttachTo<RenderQualityRef>();
}
