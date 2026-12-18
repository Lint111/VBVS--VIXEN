#pragma once

// Semantic Shader Wiring — typed shader features (user direction, 2026-08-03:
// "the feature set should be a proper type instead of a string; if a feature
// requires a device or other kind of capabilities we can add an array of
// requirements referencing the requirement graph").
//
// A ShaderFeature's IDENTITY is its GLSL define — that string crosses the
// shader/codegen boundary and never goes away. The TYPE wraps it with an
// array of CapabilityGraph node names, so "can this feature be on, on this
// device" is answered by the same requirement graph everything else uses —
// not by scattered env checks. No-strings-for-types at the call sites; the
// define string survives only at the generated-header boundary.

#include "CapabilityGraph.h"

#include <cstdint>
#include <string>
#include <unordered_set>

namespace Vixen::RenderGraph {

/**
 * @brief A shader feature axis: one GLSL define + its capability requirements.
 */
struct ShaderFeature {
    const char* define;                                 // GLSL define (identity)
    const char* const* requiredCapabilities = nullptr;  // CapabilityGraph node names
    uint32_t requiredCapabilityCount = 0;
};

// ---------------------------------------------------------------------------
// Engine feature vocabulary — ONE declaration per axis define (the same axes
// shaders/sdi-variants.json enumerates for the merged-SDI variant compiles).
// A feature that gains a device requirement adds it HERE, and every
// EnableIfAvailable call site inherits the gate.
// ---------------------------------------------------------------------------

inline constexpr ShaderFeature kFeatureGpuTraceHooks{"VIXEN_GPU_TRACE_HOOKS"};
// E1-T1 stencil slice 0: image-inert composition histograms in the existing
// TraceBufferHeader terminal-pixel ring. Env-gated; no capability requirement.
inline constexpr ShaderFeature kFeatureCompositionCounters{"VIXEN_COMPOSITION_COUNTERS"};
// fl-leafinstr1: measurement-only march variants for the search/march/shade time split.
// Env-gated (VIXEN_LEAF_INSTR=search|march), default off, interface-invariant (no binding
// change). Output is NOT pixel-valid: the variants early-return before the HitRecord write.
inline constexpr ShaderFeature kFeatureLeafVariantSearch{"VIXEN_LEAF_VARIANT_SEARCH"};
inline constexpr ShaderFeature kFeatureLeafVariantMarch{"VIXEN_LEAF_VARIANT_MARCH"};
// cx-leafinstr2: capture-only per-ray leaf traversal histograms. This axis is
// intentionally separate from the non-pixel-valid search/march timing modes.
inline constexpr ShaderFeature kFeatureLeafInstrCounters{"VIXEN_LEAF_INSTR_COUNTERS"};
// sn-recipecount1: per-frame recipe march evaluation census (evaluations by class, steps-to-hit
// histogram, near-surface steps) appended to the existing RayTraceBuffer; no binding change.
// Diagnostic builds only (VIXEN_DIAGNOSTIC_ENABLED), image-inert.
inline constexpr ShaderFeature kFeatureRecipeEvalCounters{"VIXEN_RECIPE_EVAL_COUNTERS"};
// cx-leafinstr2 item 4: opt-in shader realtime-clock probes for the shadow wave
// and shade pass, stored in the existing binding-4 diagnostic ring.
inline constexpr ShaderFeature kFeatureLeafShaderClock{"VIXEN_LEAF_SHADER_CLOCK"};
// E7-T1: materialize the primary ray's policy stencil in HitRecord._pad0[2]
// bits 8..15 and preserve/read back that byte across both shadow writers.
// Env-gated; no capability or descriptor-interface requirement.
inline constexpr ShaderFeature kFeaturePolicyStencil{"VIXEN_POLICY_STENCIL"};
// E11-T1: reduce the per-pixel policy stencil (VIXEN_POLICY_STENCIL) into a
// per-8x8-tile word (one word per BodyInstanceRayMarch workgroup) and use it
// to skip ShadowVisibilityWave's evaluator work for source axes provably
// absent from the whole tile. Adds a new binding (PolicyStencilTileBuffer),
// so unlike kFeaturePolicyStencil this axis IS listed in sdi-variants.json.
// Requires kFeaturePolicyStencil; env-gated, no capability requirement.
inline constexpr ShaderFeature kFeaturePolicyStencilTiles{"VIXEN_POLICY_STENCIL_TILES"};
inline constexpr ShaderFeature kFeatureReconstructionInputs{"VIXEN_RECONSTRUCTION_INPUTS"};
// Interface-invariant: uses only the resources declared by reconstruction inputs.
inline constexpr ShaderFeature kFeaturePrimaryJitter{"VIXEN_PRIMARY_JITTER"};
inline constexpr ShaderFeature kFeatureB1OcclusionCull{"VIXEN_B1_OCCLUSION_CULL"};
// R896/R894: recipe tape variants (TAPE and EDIT are the EDITOR PREVIEW variant only; production and
// look-dev compile MATERIAL alone with literal operands). UberShaderSplice defines them at the top of the source and
// RecipeEditBindings.glsl declares the resources under them; sdi-variants.json lists the same
// axes, so the members are in the merged SDI and wire by name from the scene providers.
//   TAPE      RecipeTapeBuffer: some field reads its operands from the tape (MATERIAL or EDIT)
//   MATERIAL  material-capable fields (registry need, or the editor override on the march)
//   EDIT      RecipeMetaBuffer: the active R864 edit set reads bounds/grid rows (march only)
inline constexpr ShaderFeature kFeatureRecipeTape{"VIXEN_UBER_RECIPE_TAPE"};
inline constexpr ShaderFeature kFeatureRecipeMaterial{"VIXEN_UBER_RECIPE_MATERIAL"};
inline constexpr ShaderFeature kFeatureRecipeEdit{"VIXEN_UBER_RECIPE_EDIT"};
// Raster-proxy B2: same-frame graphics pre-pass emits a compact union interval
// plus ordered 192-bit candidate mask consumed only by the primary march.
inline constexpr ShaderFeature kFeatureB2ProxyPrepass{"VIXEN_B2_PROXY_PREPASS"};
// Surface-shell payload normals: compact bricks carry oct8x2 normals and the
// stored-SDF march samples them instead of estimating a runtime gradient.
// The analytic gradient remains the twin when this requirement-free feature
// is absent or a shell config has no baked-normal descriptor.
inline constexpr ShaderFeature kFeatureShellNormals{"VIXEN_SHELL_NORMALS"};
// Procedural recipe surface-shell chunks: binding 44 plus hardware/software
// candidate culling. Disabled by default to preserve the legacy image path.
inline constexpr ShaderFeature kFeatureRecipeChunkCull{"VIXEN_RECIPE_CHUNK_CULL"};
// Wavefront W2a: ShadowVisibilityWave's SECOND dispatch — the post-gather
// reservoir phase (answers HitRecord._pad0[2] bit 4 from the combined
// reservoir). Same program, own compiled variant; no device requirement.
inline constexpr ShaderFeature kFeatureWaveReservoirPhase{"VIXEN_WAVE_RESERVOIR_PHASE"};
// rtperf S0/e4: optional wave-slot swizzle. The shader derives the same linear
// HitRecord slot from an 8x8 Morton lane order; it adds no interface members so
// the default wave contract remains unchanged.
inline constexpr ShaderFeature kFeatureWaveSlotSwizzle{"VIXEN_WAVE_SLOT_SWIZZLE"};
// kFeatureHitAccumFused (VIXEN_HIT_ACCUM_FUSED) RETIRED at W-SPLIT: the
// accumulate tail moved back to its own HitAccumulate.comp dispatch — the
// fusion cost more (+7-8 ms structural) than the re-read it was meant to
// avoid (~2 ms). The wave is unconditionally plain again.

/** @brief B2 (docs/plans/2026-08-04-wavefront-recipe-shading.md): shared-
 *  memory same-key pre-merge inside HitAccumulate.comp's own 64-wide
 *  workgroup — one global atomic per distinct table slot per workgroup
 *  instead of one per thread. No device requirement (plain shared memory +
 *  barrier()). */
inline constexpr ShaderFeature kFeatureHitAccumPremerge{"HITACCUM_PREMERGE_VARIANT"};

/** @brief W-LEAN L3: SpatialReuseShade's cell-resolve fold (the retired
 *  standalone HitAccumResolve stage as a tail of the shade — bindings 36/37/38
 *  gated on this). */
inline constexpr ShaderFeature kFeatureSrsCellResolve{"VIXEN_SRS_CELL_RESOLVE"};

/** @brief Mining feedback beam composition and its instance endpoint inputs. */
inline constexpr ShaderFeature kFeatureMiningBeam{"VIXEN_MINING_BEAM"};

/** @brief Use the fixed stage-1 exposure value instead of the frame-wide meter result. */
inline constexpr ShaderFeature kFeatureHdrExposureFixed{"VIXEN_HDR_EXPOSURE_FIXED"};

/** @brief W-BRICKMAP Slice 2 / internal R505 fallback tier: coarse-grid DDA for the ESVO leaf march
 *  (traverseCoarseGridInstancedSdf[AnyHit] in SceneBindings.glsl, FORMAT_STORED_SDF
 *  only — FORMAT_BINARY bodies fall back to the ESVO path per-instance at
 *  runtime, since brickGridLookup/brickLookupBase are only populated by the
 *  SDF serialization path). BuildRenderGraph emits this define only when the
 *  composed traversal's CapabilityGraph cannot select ray query. It is not a
 *  standalone environment-controlled traversal mode. */
inline constexpr ShaderFeature kFeatureComposedDdaFallback{"VIXEN_COMPOSED_DDA_FALLBACK"};

/** @brief W-BRICKMAP Gate-B bisection: closest-hit-only diagnostic overwrite of
 *  hitColor for a hardcoded pixel rect around the two Gate-B divergent silhouette
 *  pixels (see traverseCoarseGridInstancedSdf's VIXEN_BRICKMAP_DEBUG block,
 *  SceneBindings.glsl). Env-gated separately so a non-debug boot is unaffected;
 *  requires the composed DDA fallback tier to be selected. */
inline constexpr ShaderFeature kFeatureBrickmapDebug{"VIXEN_BRICKMAP_DEBUG"};

/** @brief W-RTQUERY Slice A: VK_KHR_ray_query per-brick-AABB TLAS traversal backend
 *  (traverseRayQueryInstancedSdf[AnyHit] in RayQueryTraversal.glsl, FORMAT_STORED_SDF
 *  only -- same scope restriction as kFeatureComposedDdaFallback, since the TLAS is built
 *  from the identical brickGridLookup source). Env-gated at the BuildRenderGraph march
 *  registration site via VIXEN_RTQUERY_TRAVERSAL; flag-off never pushes this feature, so
 *  the source is byte-identical to pre-W-RTQUERY. In composed traversal this is selected
 *  by the CapabilityGraph; the environment flag remains a developer A/B override. The
 *  shader dispatch gives RTQUERY precedence if both internal tier defines are present.
 */
inline constexpr ShaderFeature kFeatureRtQueryTraversal{"VIXEN_RTQUERY_TRAVERSAL"};

// rtperf S1: the lighting capability is the graph-selected acceleration tier,
// not the broader RTXSupport composite (which also includes pipeline tracing
// and deferred-host-operation requirements).
inline constexpr const char* kRayQueryLightingCapabilities[] = {"RayQueryLighting"};
inline constexpr ShaderFeature kFeatureRayQueryLighting{
    "VIXEN_RTQUERY_TRAVERSAL", kRayQueryLightingCapabilities, 1};

/** @brief R505 default-on composed traversal: RT-query search, DDA software
 *  fallback, and ESVO data access are complementary tiers of one traversal.
 *  BuildRenderGraph selects the near-field tier through the CapabilityGraph:
 *  kFeatureRtQueryTraversal when RayQueryLighting is available, otherwise
 *  kFeatureComposedDdaFallback. VIXEN_COMPOSED_TRAVERSAL remains an explicit
 *  developer A/B override. The far-field (footprint > brick) tier mirrors the
 *  ESVO screen-space cutoff (pc.raySizeCoef) at the candidate-cell level in
 *  both traverseCoarseGridInstancedSdf (SceneBindings.glsl) and
 *  traverseRayQueryWorld (RayQueryTraversal.glsl). */
inline constexpr ShaderFeature kFeatureComposedTraversal{"VIXEN_COMPOSED_TRAVERSAL"};

/**
 * @brief The set of active shader features for a stage/frame.
 *
 * Typed at the call sites; generated merged-SDI headers speak defines, so
 * membership is queried by define at that boundary.
 */
class SdiFeatureSet {
public:
    SdiFeatureSet() = default;

    void Enable(const ShaderFeature& feature) { defines_.insert(feature.define); }

    /**
     * @brief Enable only when every required capability is available.
     * @return true if enabled (requirement-free features always enable).
     */
    bool EnableIfAvailable(const ShaderFeature& feature,
                           const Vixen::CapabilityGraph& capabilities) {
        for (uint32_t i = 0; i < feature.requiredCapabilityCount; ++i) {
            if (!capabilities.IsCapabilityAvailable(feature.requiredCapabilities[i])) {
                return false;
            }
        }
        Enable(feature);
        return true;
    }

    bool Contains(const char* define) const { return defines_.count(define) > 0; }
    bool Empty() const { return defines_.empty(); }

private:
    std::unordered_set<std::string> defines_;
};

} // namespace Vixen::RenderGraph
