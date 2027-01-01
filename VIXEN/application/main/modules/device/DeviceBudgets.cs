using Undertow.Modding.Schema;
using static Undertow.Modding.Schema.Schema;

namespace Vixen.Settings;

// Device policy contains shares only. The selected adapter, timeline and
// calibrated visibility pass supply the capacities at runtime.
public static class DeviceBudgetKinds
{
    public static readonly KindSchema DeviceBudgets = Simple(
        F<Float>("staging_share").Range(0.001, 0.25).Default(0.0625),
        F<Float>("lighting_share").Range(0.01, 1).Default(0.5),
        F<Float>("upload_share").Range(0.01, 1).Default(0.25))
        .AttachTo<RenderQualityRef>();
}
