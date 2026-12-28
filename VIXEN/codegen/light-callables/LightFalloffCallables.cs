// How a light weakens with distance, authored once (R619.1): inlined into the built-in shade systems (BuiltinShadeSystems.cs),
// `--callable-glsl` for LightEvaluation.glsl. The tests call the C++ face that RenderSystems.g.h carries. Exemplar: codegen/lod-callables/LodBandCallables.cs.
using Yeroket.Util.KernelFramework;

namespace Vixen.Lighting
{
    public static class LightFalloffCallables
    {
        // The share of its light that a lamp (kind 1 = point, range >= 0) shows at a distance: it ends at its range, and without
        // one it is dark. 1 for every other light.
        [KernelCallable]
        public static float LightRangeFade(uint kind, float range, float distance)
        {
            if (kind != 1u || range < 0.0f) return 1.0f;
            if (distance >= range) return 0.0f;
            float fade = 1.0f - distance / range;
            return fade * fade;
        }

        // What arrives at a distance from a point light with a negative range, per unit of its radiant intensity. 1 for every other
        // light, whose strength is given where it arrives. It belongs to the light's strength and not to the fade: the cel
        // shading clamps the strength, and needs the fade between 0 and 1. The distance has a floor, so nothing is divided by 0.
        [KernelCallable]
        public static float LightArrivingShare(uint kind, float range, float distance)
        {
            if (kind != 1u || range >= 0.0f) return 1.0f;
            float squared = distance * distance;
            return 1.0f / (squared > MinSquaredDistance ? squared : MinSquaredDistance);
        }

        public const float MinSquaredDistance = 1e-6f;
    }
}
