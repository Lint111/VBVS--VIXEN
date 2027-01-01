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
        F<Bool>("transport_enabled").Default(0),
        // Zero selects the device estimate. Positive values pin the frame target.
        F<UInt>("frame_ray_cap").Range(0, 100000000).Default(0),
        // Fraction of funded walks spread across the view under overload.
        F<Float>("launch_share").Range(0.01, 1).Default(0.5),
        F<Float>("global_share").Range(0.0625, 1).Default(0.25),
        F<UInt>("bounce_min").Range(1, 4).Default(1),
        F<UInt>("bounce_max").Range(1, 4).Default(4),
        F<Float>("detail_weight").Range(0, 4).Default(0.35),
        F<Float>("enclosure_weight").Range(0, 4).Default(2),
        F<Float>("light_weight").Range(0, 4).Default(0.4),
        F<Float>("tail_floor").Range(0.01, 1).Default(0.1),
        // Retain indirect node flux across frames.
        F<Bool>("transport_history").Default(1),
        // Composite, shared lookup coverage, log sample weight, indirect only.
        F<UInt>("budget_view").Range(0, 3).Default(0),
        F<Float>("cell_size").Range(0.05, 8).Default(0.5),
        F<Float>("temporal_alpha").Range(0, 1).Default(0.25),
        F<Float>("radiance_clamp").Range(0, 65536).Default(256),
        // Retain the version-one age range for previously saved records.
        F<UInt>("max_age").Range(1, 524288).Default(1024))
        .AttachTo<RenderQualityRef>();
}
