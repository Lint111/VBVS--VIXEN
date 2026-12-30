using Yeroket.Util.KernelFramework;

namespace Vixen.Gpu;

// Recipe-Load-Tier-Contract M2 (precision tier): the first [GpuStruct] schema for a recipe
// render-param block. It models the three input values of the built-in displaced sphere: radius,
// displaceAmp and displaceFreq. Bodies read their input values from the shared value buffer
// (RecipeValues.h); recipeId/providerKind stay outside this struct.
//
// Per-field precision-eligibility decision (direction doc's open question #1, resolved for this
// prototype): ALL THREE render-shape params (radius, displaceAmp, displaceFreq) are marked
// [PrecisionEligible] — they are geometric magnitudes, never used as an array index/lookup/enum
// discriminant, and half-float error on a shape radius/displacement is visually negligible at the
// far distances where the precision tier actually engages (same LOD-appropriate-degradation
// argument M1's gating tier already established for its own far-instance exclusion). There is no
// kind/index field on THIS struct to withhold — recipeId/providerKind live on the OUTER
// BodyInstanceGpu record, not here, so this schema has no "must stay full precision" field to
// demonstrate; the per-field (not blanket-struct) opt-in mechanism itself is what's being proven,
// and every field here happens to qualify.
[GpuStruct]
public struct RecipeParams
{
    [PrecisionEligible] public float radius;
    [PrecisionEligible] public float displaceAmp;
    [PrecisionEligible] public float displaceFreq;
}
