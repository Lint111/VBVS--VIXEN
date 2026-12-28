// ============================================================================
// SdfRecipes.glsl - analytic SDF recipe library for the Procedural body provider.
// 1:1 MIRROR of libraries/SVO/include/SdfRecipes.h. Keep formulas, operation
// order, and constants identical (parity is unit-tested on the CPU mirror and
// visually gated by the live app run).
// ============================================================================
#ifndef SDF_RECIPES_GLSL
#define SDF_RECIPES_GLSL

// Opt-in per-pixel trace probe (compiles to nothing unless VIXEN_SDF_TRACE_PROBE is defined).
#include "SdfTraceProbe.glsl"

#define RECIPE_SPHERE           0u
#define RECIPE_DISPLACED_SPHERE 1u

// params = (radius, displaceAmp, displaceFreq)
float sdfDisplacement(vec3 d, float freq) {
    return sin(freq * d.x) * sin(freq * d.y) * sin(freq * d.z);
}

float evalSdf(uint recipeId, vec3 p, vec3 center, vec3 params) {
    vec3 d = p - center;
    float dist = length(d) - params.x;
    if (recipeId == RECIPE_DISPLACED_SPHERE) {
        dist += params.y * sdfDisplacement(d, params.z);
    }
    return dist;
}

vec3 sdfGradient(uint recipeId, vec3 p, vec3 center, vec3 params) {
    const float h = 1e-3;
    vec2 e = vec2(h, 0.0);
    float gx = evalSdf(recipeId, p + e.xyy, center, params) - evalSdf(recipeId, p - e.xyy, center, params);
    float gy = evalSdf(recipeId, p + e.yxy, center, params) - evalSdf(recipeId, p - e.yxy, center, params);
    float gz = evalSdf(recipeId, p + e.yyx, center, params) - evalSdf(recipeId, p - e.yyx, center, params);
    return normalize(vec3(gx, gy, gz));
}

// R716: the recipe's own bound on how far evalSdf can overstate the true distance.
// |grad(length(d) - r)| = 1 and |grad(amp * sin(fx)sin(fy)sin(fz))| <= amp * freq (the
// squared gradient over freq^2 is multilinear in the three sin^2 terms, so its maximum is
// at a vertex of [0,1]^3, where it is 1), so L = 1 + amp * freq. See SdfRecipes.h.
float recipeLipschitzBound(uint recipeId, vec3 params) {
    return recipeId == RECIPE_DISPLACED_SPHERE ? 1.0 + abs(params.y) * abs(params.z) : 1.0;
}

// R716: rays that stalled or ran out of steps in the latest traceProceduralBody calls. The caller
// clears it before a trace and reads it after; an exhausted ray is never a silent miss.
uint g_recipeTraceExhaustedRays = 0u;

// True when a step no longer changes the ray's distance t, which is zero or positive here. The bits are compared
// because a compiler may turn `t + step <= t` into `step <= 0`, which a stuck ray never fulfils. A NaN is not stuck.
bool rayCannotMove(float t, float nextT) {
    uint at = floatBitsToUint(t);
    return at < 0x7F800000u && floatBitsToUint(nextT) <= at;
}

// Sphere-trace within the bounding sphere. Writes hitNormal/hitT on success.
// footprintBase + t * footprintPerT is the ray's footprint width at t, in the units of
// ro/rd (the pixel cone, RayFootprint.glsl). Where the bounded step falls below the
// footprint, the estimate can no longer conclude at pixel scale and the march samples at
// footprint spacing; the first sign change is a known-outside/known-inside bracket that
// bisection resolves exactly. A zero footprint keeps the plain bounded sphere-trace.
bool traceProceduralBody(uint recipeId, vec3 center, vec3 params, vec3 ro, vec3 rd,
                         float conservativeStepScale, float footprintBase, float footprintPerT,
                         out vec3 hitNormal, out float hitT) {
    hitNormal = vec3(0.0, 1.0, 0.0);
    hitT      = 0.0;

    float maxDisp = (recipeId == RECIPE_DISPLACED_SPHERE) ? abs(params.y) : 0.0;
    float shellR  = params.x + maxDisp;
    float boundR  = shellR + 0.01;

    vec3  oc   = ro - center;
    float b    = dot(oc, rd);
    float c    = dot(oc, oc) - boundR * boundR;
    float disc = b * b - c;
    if (disc < 0.0) return false;
    float sq    = sqrt(disc);
    float tNear = max(-b - sq, 0.0);
    float tFar  = -b + sq;
    if (tFar < 0.0) return false;

    float t = tNear;
    // Every step advances at least the footprint, which only grows with t, so a positive
    // entry footprint bounds the steps the interval can take. A zero footprint (LOD-free
    // harnesses) keeps the plain march's budget, and its exhaustion is counted below.
    const int MAX_STEPS = 128;
    const int MAX_BOUNDED_STEPS = 2048;  // traceUberRecipeBody's march ceiling; past it, counted
    float entryFootprint = footprintBase + tNear * footprintPerT;
    int stepBudget = entryFootprint > 0.0
        ? int(min(ceil((tFar - tNear) / entryFootprint), float(MAX_BOUNDED_STEPS))) + 1
        : MAX_STEPS;
    float stepScale = clamp(conservativeStepScale, 0.0, 1.0) /
                      recipeLipschitzBound(recipeId, params);
    bool  haveOutside = false;
    float outsideT = tNear;
    float closestT = tNear;
    float closestGap = 1e30;
    for (int i = 0; i < stepBudget; ++i) {
        vec3  p = ro + rd * t;
        float d = evalSdf(recipeId, p, center, params);
        if (d <= 0.0) {
            if (haveOutside) {
                float insideT = t;
                for (int refine = 0; refine < 32; ++refine) {
                    float midT = 0.5 * (outsideT + insideT);
                    if (midT <= outsideT || midT >= insideT) break;
                    if (evalSdf(recipeId, ro + rd * midT, center, params) > 0.0) {
                        outsideT = midT;
                    } else {
                        insideT = midT;
                    }
                }
                t = outsideT;
                p = ro + rd * t;
            }
            hitNormal = sdfGradient(recipeId, p, center, params);
            hitT      = t;
            return true;
        }
        float footprint = max(footprintBase + t * footprintPerT, 0.0);
        if (d - footprint < closestGap) {
            closestGap = d - footprint;
            closestT = t;
        }
        haveOutside = true;
        outsideT = t;
        // Outside the displacement shell the surface is at least |d| - shellR away (1-Lipschitz).
        float shellGap = length(p - center) - shellR;
        float step = max(max(d * stepScale, shellGap), footprint);
        float nextT = t + step;
        if (rayCannotMove(t, nextT)) {
            // The bounded estimate converged to float resolution at t: the surface is here.
            hitNormal = sdfGradient(recipeId, p, center, params);
            hitT      = t;
            return true;
        }
        if (t >= tFar) return false;
        t = min(nextT, tFar);
    }
    g_recipeTraceExhaustedRays += 1u;
    if (closestGap <= 0.0) {
        // The ray passed within its own footprint of the surface: the pixel holds surface.
        hitNormal = sdfGradient(recipeId, ro + rd * closestT, center, params);
        hitT      = closestT;
        return true;
    }
    return false;
}

// ============================================================================
// Uber-shader recipe path (Lazy-Procedural-Delta-Baseline Inc0 M5 Task 11).
// ============================================================================
// evalRecipeField(uint recipeId, vec3 p, float params[6]) and getRecipeBoundSphere(...) are
// GENERATED
// functions, spliced into BodyInstanceRayMarch.comp at the VIXEN_UBER_RECIPE_SPLICE_MARKER
// (see that file) by UberShaderSplice.h — NOT defined in this vendored file. This sphere-
// march is the one hand-written piece both the splice and the two legacy analytic recipes
// (RECIPE_SPHERE/RECIPE_DISPLACED_SPHERE, still served by traceProceduralBody above) sit
// beside; it never runs unless at least one recipe was registered (the splice appends
// evalRecipeField only then — see BodyInstanceRayMarch.comp's marker comment), so its
// undeclared-identifier risk when unspliced is real and is exactly why callers must guard
// with the same registration count the splice itself is keyed on.
//
// Generic Lipschitz-bound-free sphere-march: unlike traceProceduralBody's stepScale (derived
// analytically from RECIPE_DISPLACED_SPHERE's known Lipschitz constant), an arbitrary spliced
// recipe program has no closed-form Lipschitz bound — CSG/modifier composition can amplify
// distance-field slope in ways this v1 doesn't attempt to bound. stepRelaxation (registered
// per-recipe, Task 10; ≤1 by construction) is the conservative substitute: each step advances
// by `d * relaxation` rather than the full field-distance `d`, trading march-step count for
// safety against overshoot. A relaxation of 1.0 is the fastest/least-safe setting; smaller
// values shrink the step and cost more iterations but overshoot less on a high-slope field.
//
// Guarded by VIXEN_UBER_RECIPE_SPLICED (defined by the splice itself, only when at least one
// recipe was registered — see BodyInstanceRayMarch.comp's marker comment): unlike main()'s own
// #ifdef-gated call site, this FUNCTION DEFINITION has no conditional call inside it to hide
// behind — it references evalRecipeField unconditionally in its body, so without this guard an
// unspliced build (zero registrations) would fail to compile on the undeclared identifier even
// though nothing ever calls this function in that case.
// stepsUsed (Task 12 evidence (c)): count of march iterations actually taken, written by the
// caller into instanceIterCount[instIdx] — the SAME per-instance debug buffer (binding 14)
// the ESVO path already populates (0u on an early-reject, a real iteration count on an actual
// traversal), so "instanceIterCount==0" means "rejected" uniformly across BOTH provider paths
// with no new instrumentation surface.
#ifdef VIXEN_UBER_RECIPE_SPLICED
// sampleRecipeOccupancy — Task 13: reads the conservative min-|sd| for the coarse cell
// containing world point p, given this recipe's grid metadata (already fetched by the
// caller via getRecipeOccupancyGrid). Returns +infinity (never skip) when gridDim==0
// (no grid derived for this recipe) or p falls outside the grid's own AABB (the march
// point can legitimately step past the AABB near tFar; the bound-sphere is generally
// larger than or equal to the AABB inscribed cube in the corners, so this is expected,
// not an error) — both cases fall back to the ordinary per-step field evaluation.
// kNoGridSentinel — a large-but-FINITE "never skip" value, deliberately NOT 1.0/0.0. GLSL's
// float-divide-by-zero behavior is driver/compiler dependent (unlike C++'s IEEE754-guaranteed
// double division): glslang/SPIR-V leaves it as an implementation-defined result, which risks
// NaN rather than +inf on some targets. A propagated NaN through the step formula's max/min
// below silently stalls the march (t never advances past a NaN comparison), producing the
// exact "0 iterations to a real hit" symptom this sentinel exists to avoid. 1e30 is far
// larger than any real bound-sphere diameter this engine ever uses, so min(1e30, x) always
// picks the real per-step distance x, functionally identical to +infinity for this formula.
const float kNoGridSentinel = 1.0e30;
float sampleRecipeOccupancy(uint gridOffset, uint gridDim, vec3 gridAabbMin, float gridCellSize,
                            vec3 p) {
    if (gridDim == 0u || gridCellSize <= 0.0) return kNoGridSentinel;
    vec3 local = (p - gridAabbMin) / gridCellSize;
    if (any(lessThan(local, vec3(0.0))) || any(greaterThanEqual(local, vec3(float(gridDim)))))
        return kNoGridSentinel;
    ivec3 cell = clamp(ivec3(floor(local)), ivec3(0), ivec3(int(gridDim) - 1));
    uint idx = gridOffset +
        (uint(cell.z) * gridDim + uint(cell.y)) * gridDim + uint(cell.x);
    if (idx >= occupancyGrid.length()) return kNoGridSentinel;  // bounds-check, mirrors mipPool/tierRefTable
    return occupancyGrid[idx];
}

vec3 recipeFieldGradient(uint recipeId, vec3 p, float params[6]) {
    recordRecipeEval(RECIPE_EVAL_GRADIENT_TAP, 6u);
    const float h = 1e-3;
    vec2 e = vec2(h, 0.0);
    return vec3(
        evalRecipeField(recipeId, p + e.xyy, params) - evalRecipeField(recipeId, p - e.xyy, params),
        evalRecipeField(recipeId, p + e.yxy, params) - evalRecipeField(recipeId, p - e.yxy, params),
        evalRecipeField(recipeId, p + e.yyx, params) - evalRecipeField(recipeId, p - e.yyx, params));
}

// occlusionOnly (any-hit rays: shadow and visibility queries) marches the same step sequence
// and certifies the same first hit, so hitT and the hit/miss answer are those of the nearest-hit
// form; it skips the surface payload nobody reads on those rays (the six-evaluation gradient
// and the material evaluation, R892 B6).
// Entry-face normal (SPT 906733a50217). A first hit's normal faces the ray, and central
// differences over a smooth field of unit slope have length 2h. Two cases break that at a
// convex edge and showed as isolated lit/dark pixels along glyph and body edges:
//  - the refined hit lies inside the solid; where the ray clips the edge the chord is shorter
//    than that error, so the sample is nearer the face the ray LEAVES through and the
//    differences return that face's normal (it faces away from the ray);
//  - the sample is on the entry face but within one tap of the edge, the taps straddle it and
//    the result blends in the hidden face (a short difference vector).
// In both the ray came through the entry face, so a point a few taps back along the ray from
// the last sample known to be outside (outsideT) has that face as its nearest surface: the
// normal is taken there. Every other hit keeps the gradient at the hit point unchanged.
// One gradient call site, two passes at most.
vec3 recipeEntryFaceGradient(uint recipeId, vec3 ro, vec3 rd, float hitT, float outsideT,
                             float params[6]) {
    const float kTap = 1e-3;                       // recipeFieldGradient's h
    const float kCreaseLengthSquared = (0.9 * 2.0 * kTap) * (0.9 * 2.0 * kTap);
    const float kRetreat = 4.0 * kTap;
    vec3 samplePoint = ro + rd * hitT;
    vec3 gradient = vec3(0.0);
    [[dont_unroll]] for (int pass = 0; pass < 2; ++pass) {
        vec3 candidate = recipeFieldGradient(recipeId, samplePoint, params);
        if (pass == 0) {
            gradient = candidate;
            if (dot(candidate, rd) < 0.0 && dot(candidate, candidate) >= kCreaseLengthSquared) break;
            samplePoint = ro + rd * (min(outsideT, hitT) - kRetreat);
        } else if (dot(candidate, rd) < 0.0) {
            gradient = candidate;
        }
    }
    return gradient;
}

// The parent interval is the numerical start of the march, even when
// several independent call bounds admitted the ray. Solve it once.
vec2 recipeInterval(vec3 ro, vec3 rd, vec3 center, float radius) {
    vec3 oc = ro - center;
    float b = dot(oc, rd);
    float c = dot(oc, oc) - radius * radius;
    float disc = b * b - c;
    if (disc < 0.0) return vec2(0.0, -1.0);
    float sq = sqrt(disc);
    return vec2(-b - sq, -b + sq);
}

bool traceUberRecipeBodyImpl(uint recipeId, vec2 interval, float relaxation,
                             vec3 ro, vec3 rd, float conservativeStepScale, float pixelAngle,
                             float params[6], float tMinWorld, float tMaxWorld, bool occlusionOnly,
                             out vec3 hitNormal, out float hitT, out uint stepsUsed) {
    hitNormal = vec3(0.0, 1.0, 0.0);
    hitT      = 0.0;
    stepsUsed = 0u;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
    g_lastRecipeMaterialId = 0u;
    g_lastRecipeEmission = 0.0;
#endif

    float tNear = max(interval.x, max(0.0, tMinWorld));
    float tFar = interval.y;
    if (tFar < 0.0) {
#ifdef VIXEN_SDF_TRACE_PROBE
        sdfTraceProbeRecord(ivec2(gl_GlobalInvocationID.xy), 0u, SDF_TRACE_TERM_BOUND_MISS, recipeId, 0u,
                              0.0, 1e30, ro, vec3(0.0), 0.0, tNear, tFar, 0.0);
#endif
        return false;
    }
    // R716/8a: the caller's current best hit is part of the march interval.  Keep the
    // legacy sequence byte-exact when tMaxWorld is the old effectively-infinite value by
    // deriving one endpoint and using it for every interval exit below.
    float tEnd = min(tFar, tMaxWorld);
    if (tEnd < tNear) return false;

    // Task 13: fetch this recipe's occupancy grid metadata once (constant per call, not
    // per march step) — a gridDim==0 recipe pays only this one switch dispatch and then
    // sampleRecipeOccupancy always returns +infinity (dead-cheap no-op fast path).
    uint  gridOffset; uint gridDim; vec3 gridAabbMin; float gridCellSize;
    getRecipeOccupancyGrid(recipeId, gridOffset, gridDim, gridAabbMin, gridCellSize);

    float t = tNear;
    const float EPS_MIN = 5e-6;
    const float CONE_EPSILON_SCALE = 0.25;
    const float CONE_PROBE_SCALE = 1.0;
    float raySpan = max(tEnd - tNear, 0.0);
    // Scale the cap with the actual ray/bound interval. Ordinary editor rays stay well
    // below 1024 iterations; unusually long bounds receive a proportionally larger cap.
    int stepBudget = clamp(32 + int(ceil(raySpan * 160.0)), 32, 2048);
    float lastRefinementT = -1e30;
    bool leftStartSurface = !occlusionOnly;
    bool converged = false;
    float closestT = tNear;
    float closestGap = 1e30;  // distance to the surface beyond the cone's quarter pixel, at closestT
#ifdef VIXEN_SDF_TRACE_PROBE
    float traceLastD = 1e30;
    float traceLastT = tNear;
    vec3  traceLastP = ro + rd * tNear;
    float traceLastGridBound = 0.0;
    float traceLastStep = 0.0;
#endif
    for (int i = 0; i < stepBudget; ++i) {
        stepsUsed = uint(i + 1);
        vec3  p = ro + rd * t;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
        uint sampleMaterial;
        float sampleEmission;
        float d = evalRecipeField(recipeId, p, params, sampleMaterial, sampleEmission);
#else
        float d = evalRecipeField(recipeId, p, params);
#endif
        recordRecipeEval(occlusionOnly ? RECIPE_EVAL_SHADOW_ANYHIT : RECIPE_EVAL_TRAVERSAL, 1u);
#ifdef VIXEN_SDF_TRACE_PROBE
        traceLastD = d;
        traceLastT = t;
        traceLastP = p;
#endif
        float hitEpsilon = max(EPS_MIN, max(t, 0.0) * max(pixelAngle, 0.0) *
                                          CONE_EPSILON_SCALE);
        if (!leftStartSurface) {
            // A visibility ray starts on the surface it leaves. Until one sample is outside
            // (d > EPS_MIN) the field it reads is that surface, not an occluder: march out of
            // it (|d| is the distance back to the surface; the t term doubles the step so a
            // tangent start exits in a bounded number of steps) instead of certifying a hit
            // at the origin, which the caller rejects and which hid every occluder of the same
            // recipe further along the ray (R892.8 shadow speckle).
            if (d > EPS_MIN) {
                leftStartSurface = true;
            } else {
                t += max(-d, max(4.0 * EPS_MIN, t));
                if (t > tEnd) return false;
                continue;
            }
        }
#ifdef VIXEN_RECIPE_EVAL_COUNTERS
        {
            // Near-surface census: the step this iteration would take, and whether the occupancy grid
            // lengthened it beyond d * relaxation (counters variant only; the extra grid read is not in
            // the default shader).
            const float censusBound = sampleRecipeOccupancy(gridOffset, gridDim, gridAabbMin, gridCellSize, p);
            const bool censusRaised = censusBound < kNoGridSentinel &&
                d > 0.0 && min(censusBound, d * relaxation * 8.0) > d * relaxation;
            if (!occlusionOnly) recordRecipeNearSurface(d, t, pixelAngle, censusRaised);  // primary rays only (retrace L1)
        }
#endif
        if (d <= EPS_MIN || converged) {
            vec3 gradient = vec3(0.0);
            if (!occlusionOnly) {
                gradient = recipeEntryFaceGradient(recipeId, ro, rd, t, t, params);
                hitNormal = normalize(gradient);
            }
            hitT      = t;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
            if (!occlusionOnly) {
                g_lastRecipeMaterialId = sampleMaterial;
                g_lastRecipeEmission = sampleEmission;
            }
#endif
#ifdef VIXEN_SDF_TRACE_PROBE
            sdfTraceProbeRecord(ivec2(gl_GlobalInvocationID.xy), stepsUsed, SDF_TRACE_TERM_HIT, recipeId,
                                  gridDim, t, d, p, gradient, traceLastGridBound,
                                  tNear, tFar, traceLastStep);
#endif
            if (!occlusionOnly) recordRecipeHitSteps(stepsUsed);
            return true;
        }
        if (d - hitEpsilon < closestGap) {
            closestGap = d - hitEpsilon;
            closestT = t;
        }
        if (d <= hitEpsilon) {
            // The cone starts refinement but does not certify a hit. Fit the field along
            // the ray over one pixel footprint; for a grazing ray, the quadratic gives
            // a useful forward root estimate where a first-order Newton step is ill-conditioned.
            float probeSpan = max(max(t, 0.0) * max(pixelAngle, 0.0) *
                                  CONE_PROBE_SCALE, 1e-3);
            if (t - lastRefinementT >= probeSpan) {
                lastRefinementT = t;
                float loT = t;
                float loD = d;
                float hiT = t;
                float hiD = d;
                bool bracketFound = false;
                float beforeT = t - probeSpan;
                float afterT = t + probeSpan;
                if (beforeT >= tNear && afterT <= tEnd) {
                    recordRecipeEval(RECIPE_EVAL_REFINEMENT, 2u);
                    float beforeD = evalRecipeField(recipeId, ro + rd * beforeT, params);
                    float afterD = evalRecipeField(recipeId, ro + rd * afterT, params);
                    float rootOffset = RecipeRootProbe(beforeD, d, afterD, probeSpan);
                    if (rootOffset > 0.0 && rootOffset <= 2.0 * probeSpan) {
                        recordRecipeEval(RECIPE_EVAL_REFINEMENT, 1u);
                        hiT = t + rootOffset;
                        hiD = evalRecipeField(recipeId, ro + rd * hiT, params);
                        bracketFound = hiD <= 0.0;
                    }
                }
                if (!bracketFound) {
                    // Domain modifiers can depart from the quadratic model. Scan a bounded
                    // two-pixel interval for a real sign change before falling back to the
                    // conservative march; this catches a narrow grazing chord without
                    // turning a nearby escape ray into a hit.
                    for (int scan = 1; scan <= 4; ++scan) {
                        float sampleT = t + probeSpan * (0.5 * float(scan));
                        if (sampleT > tEnd) break;
                        recordRecipeEval(RECIPE_EVAL_REFINEMENT, 1u);
                        float sampleD = evalRecipeField(recipeId, ro + rd * sampleT, params);
                        if (sampleD <= 0.0) {
                            hiT = sampleT;
                            hiD = sampleD;
                            bracketFound = true;
                            break;
                        }
                        loT = sampleT;
                        loD = sampleD;
                    }
                }
                if (bracketFound) {
                    // Tighten the verified sign bracket before the final secant estimate;
                    // recipe gradients can change quickly at a CSG rim, so a coarse bracket
                    // would make guarded and unguarded paths report different normals.
                    for (int refine = 0; refine < 1; ++refine) {
                        float midT = 0.5 * (loT + hiT);
                        recordRecipeEval(RECIPE_EVAL_REFINEMENT, 1u);
                        float midD = evalRecipeField(recipeId, ro + rd * midT, params);
                        if (midD > 0.0) {
                            loT = midT;
                            loD = midD;
                        } else {
                            hiT = midT;
                            hiD = midD;
                        }
                    }
                    t = RecipeBracketRoot(loT, hiT, loD, hiD);
                    p = ro + rd * t;
                    vec3 gradient = vec3(0.0);
                    if (!occlusionOnly) {
                        gradient = recipeEntryFaceGradient(recipeId, ro, rd, t, loT, params);
                        hitNormal = normalize(gradient);
                    }
                    hitT = t;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
                    if (!occlusionOnly) {
                        recordRecipeEval(RECIPE_EVAL_MATERIAL, 1u);
                        d = evalRecipeField(recipeId, p, params, g_lastRecipeMaterialId, g_lastRecipeEmission);
                    }
#endif
#ifdef VIXEN_SDF_TRACE_PROBE
                    traceLastT = t;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
                    traceLastD = occlusionOnly ? evalRecipeField(recipeId, p, params) : d;
#else
                    traceLastD = evalRecipeField(recipeId, p, params);
#endif
                    traceLastP = p;
                    sdfTraceProbeRecord(ivec2(gl_GlobalInvocationID.xy), stepsUsed, SDF_TRACE_TERM_HIT,
                        recipeId, gridDim, t, traceLastD, p, gradient, traceLastGridBound,
                        tNear, tFar, traceLastStep);
#endif
                    if (!occlusionOnly) recordRecipeHitSteps(stepsUsed);
                    return true;
                }
            }
        }
        // Task 13 empty-space skip: the coarse grid's stored value at p is a conservative
        // LOWER bound on the true field magnitude anywhere in that cell (RecipeOccupancy.h's
        // proof) — taking the step-length as max(evalRecipeField's own d, the grid bound)
        // never advances further than the field itself already guarantees is safe (the grid
        // bound can only make the step LARGER when it exceeds |d|, and only when |d| itself
        // underestimated the true nearest-surface distance — the grid never claims a SMALLER
        // safe distance than the true field, by construction). deltaScale of a coarse cell
        // occasionally taking one extra fine step near its own boundary is an efficiency
        // trade, not a correctness one; the EPS hit-test above still fires on |d|, not on
        // the grid bound, so a real surface crossing can never be skipped over.
        //
        // KI-LPD-001: the "up to 8x the relaxed step" skip-boost above is sound ONLY when
        // gridBound is a REAL per-cell distance guarantee (gridDim != 0u) — that's the case
        // the proof above is about. When this recipe has no grid at all (gridDim==0u,
        // sampleRecipeOccupancy returns kNoGridSentinel = "never skip, no information"), the
        // unconditional min(gridBound, d*relaxation*8.0) still evaluates to d*relaxation*8.0
        // (the sentinel is always larger), which SILENTLY multiplies the step by 8x with no
        // proof backing it — for a non-Lipschitz domain-warped field (Twist/Bend/Mirror*/
        // Repeat*/Elongate, RecipeBounds.h's whitelist-bail class) that's exactly the
        // overshoot that made twist_sphere march past its own thin shell for all 128 steps
        // (virtualHits==0) regardless of how small `relaxation` was tuned — the *8.0 factor
        // downstream of it dominated. The same holds for a point outside the grid of a gridded recipe:
        // the bounding ball touches the sides of the grid, so a ray can start there. Without a real
        // per-cell bound the march takes the plain relaxed step.
        float gridBound = sampleRecipeOccupancy(gridOffset, gridDim, gridAabbMin, gridCellSize, p);
        float step = gridBound < kNoGridSentinel
            ? max(d * relaxation, min(gridBound, d * relaxation * 8.0))
            : d * relaxation;
        // Preserve the identity-scale stepping sequence used by legacy instances.
        float stepScale = clamp(conservativeStepScale, 0.0, 1.0);
        if (stepScale < 1.0) step *= stepScale;
#ifdef VIXEN_SDF_TRACE_PROBE
        traceLastGridBound = gridBound;
        traceLastStep = step;
#endif
        float nextT = t + step;
        if (rayCannotMove(t, nextT)) {
            // A stalled step can conservatively block light. Camera depth needs a surface:
            // refinement found no crossing, and repeating this sample gives no further evidence.
            if (!occlusionOnly) {
                g_recipeTraceExhaustedRays += 1u;
#ifdef VIXEN_SDF_TRACE_PROBE
                vec3 gradient = recipeFieldGradient(recipeId, p, params);
                sdfTraceProbeRecord(ivec2(gl_GlobalInvocationID.xy), stepsUsed, SDF_TRACE_TERM_STALLED, recipeId,
                                      gridDim, t, d, p, gradient, gridBound, tNear, tFar, step);
#endif
                return false;
            }
            converged = true;
            continue;
        }
        t = nextT;
        if (t > tEnd) {
#ifdef VIXEN_SDF_TRACE_PROBE
            vec3 gradient = recipeFieldGradient(recipeId, traceLastP, params);
            sdfTraceProbeRecord(ivec2(gl_GlobalInvocationID.xy), stepsUsed, SDF_TRACE_TERM_EXIT, recipeId,
                                  gridDim, traceLastT, traceLastD, traceLastP, gradient,
                                  traceLastGridBound, tNear, tFar, traceLastStep);
#endif
            return false;
        }
    }
    g_recipeTraceExhaustedRays += 1u;  // R716: exhausted before min(tFar,tMaxWorld), never silent
    if (!occlusionOnly && pixelAngle > 0.0 && closestGap <= 0.0) {
        // The ray crawled along a surface a small part of a pixel away: the pixel holds that surface. A shadow ray
        // stays a miss, because it could have passed the surface into the light.
        hitNormal = normalize(recipeEntryFaceGradient(recipeId, ro, rd, closestT, closestT, params));
        hitT = closestT;
#if defined(VIXEN_UBER_RECIPE_MATERIAL) || defined(VIXEN_SDF_TRACE_PROBE)
        vec3 closestP = ro + rd * closestT;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
        recordRecipeEval(RECIPE_EVAL_MATERIAL, 1u);
        float closestD = evalRecipeField(recipeId, closestP, params, g_lastRecipeMaterialId, g_lastRecipeEmission);
#else
        float closestD = evalRecipeField(recipeId, closestP, params);
#endif
#ifdef VIXEN_SDF_TRACE_PROBE
        sdfTraceProbeRecord(ivec2(gl_GlobalInvocationID.xy), stepsUsed, SDF_TRACE_TERM_HIT, recipeId, gridDim,
                              closestT, closestD, closestP, hitNormal,
                              traceLastGridBound, tNear, tFar, traceLastStep);
#endif
#endif
        recordRecipeHitSteps(stepsUsed);
        return true;
    }
#ifdef VIXEN_SDF_TRACE_PROBE
    vec3 gradient = recipeFieldGradient(recipeId, traceLastP, params);
    sdfTraceProbeRecord(ivec2(gl_GlobalInvocationID.xy), stepsUsed, SDF_TRACE_TERM_BUDGET, recipeId, gridDim,
                          traceLastT, traceLastD, traceLastP, gradient, traceLastGridBound,
                          tNear, tFar, traceLastStep);
#endif
    return false;
}

// Any-hit form: visibility rays only ask whether, and where, the first certified hit is.
bool traceUberRecipeBodyAnyHit(uint recipeId, vec3 boundCenter, float boundRadius, float relaxation,
                               vec3 ro, vec3 rd, float conservativeStepScale, float pixelAngle,
                               float params[6], float tMinWorld, float tMaxWorld,
                               out float hitT, out uint stepsUsed) {
    vec3 unreadNormal;
    return traceUberRecipeBodyImpl(recipeId, recipeInterval(ro, rd, boundCenter, boundRadius), relaxation, ro, rd,
                                   conservativeStepScale, pixelAngle, params, tMinWorld, tMaxWorld,
                                   true, unreadNormal, hitT, stepsUsed);
}
#endif // VIXEN_UBER_RECIPE_SPLICED

#endif // SDF_RECIPES_GLSL
