using Undertow.Modding.Schema;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// R859 (QC2): the options of the photon_gi render module, declared beside its source (R675.1). The rows are the
// presets of RenderQuality (a preset names only the fields it varies); a field it leaves out takes the default written here, and the defaults are
// today's compiled values, so the `off` preset (no record) is the renderer as it was before settings existed.
public static class PhotonGiSettingsKinds
{
    public static readonly KindSchema PhotonGiSettings = Simple(
        F<Bool>("enabled").Default(0),
        F<Float>("cell_size").Range(0.05, 8).Default(0.5),
        F<Float>("temporal_alpha").Range(0, 1).Default(0.25),
        F<Float>("radiance_clamp").Range(0, 65536).Default(256),
        // Half the generation range of PhotonCells.h (kHalfGenerationRange).
        F<UInt>("max_age").Range(1, 524288).Default(1024))
        .AttachTo<RenderQualityRef>();
}
