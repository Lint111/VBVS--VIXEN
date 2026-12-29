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

uint g_recipeTraceExhaustedRays = 0u;

#ifdef VIXEN_UBER_RECIPE_SPLICED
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
    // Keep one central difference in the loop body. Each field call
    // can inline every registered recipe. Preserve tap order and signs.
    vec3 gradient;
    [[dont_unroll]] for (int axis = 0; axis < 3; ++axis) {
        vec3 offset = vec3(0.0);
        offset[axis] = h;
        gradient[axis] = evalRecipeField(recipeId, p + offset, params)
                       - evalRecipeField(recipeId, p - offset, params);
    }
    return gradient;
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

#endif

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

// These bindings link the generated query to the current compiled field.
// Only the distance overload is reachable while reducing candidates.
#include "Generated/Visibility.glsl"

// Comparing bits prevents reassociation of t + step <= t into step <= 0.
bool RayCannotMove(float t, float nextT) {
    uint at = floatBitsToUint(t);
    return at < 0x7F800000u && floatBitsToUint(nextT) <= at;
}

float SampleShell(FieldRay ray, float t) {
    return evalSdf(ray.recipe, ray.origin + ray.direction * t, ray.center, ray.arguments0);
}

float ShellDistance(FieldRay ray, float t) {
    return length((ray.origin + ray.direction * t) - ray.center) - ray.radius;
}

#ifdef VIXEN_SDF_TRACE_PROBE
float probeLastT, probeLastD, probeLastStep, probeLastBound;
#endif

float FieldClearance(FieldRay ray, float t, bool shadow) {
#ifdef VIXEN_UBER_RECIPE_SPLICED
    float bound = sampleRecipeOccupancy(ray.gridOffset, ray.gridDim, ray.gridMin, ray.cellSize,
                                         ray.origin + ray.direction * t);
#ifdef VIXEN_SDF_TRACE_PROBE
    probeLastBound = bound;
    probeLastStep = FieldAdvance(ray, probeLastD, bound, shadow);
#endif
    return bound;
#else
    return 1e30;
#endif
}

float FieldDistance(FieldRay ray, float t, bool shadow, bool refinement) {
    vec3 p = ray.origin + ray.direction * t;
#ifdef VIXEN_UBER_RECIPE_SPLICED
    float args[6] = float[6](ray.arguments0.x, ray.arguments0.y, ray.arguments0.z,
                             ray.arguments1.x, ray.arguments1.y, ray.arguments1.z);
    float d = evalRecipeField(ray.recipe, p, args);
    recordRecipeEval(refinement ? RECIPE_EVAL_REFINEMENT :
        (shadow ? RECIPE_EVAL_SHADOW_ANYHIT : RECIPE_EVAL_TRAVERSAL), 1u);
#ifdef VIXEN_RECIPE_EVAL_COUNTERS
    if (!shadow && !refinement) {
        float bound = sampleRecipeOccupancy(ray.gridOffset, ray.gridDim, ray.gridMin, ray.cellSize, p);
        recordRecipeNearSurface(d, t, ray.angle, bound < kNoGridSentinel && d > 0.0 &&
            min(bound, d * ray.relaxation * 8.0) > d * ray.relaxation);
    }
#endif
#ifdef VIXEN_SDF_TRACE_PROBE
    if (!refinement) {
        probeLastT = t;
        probeLastD = d;
    }
#endif
    return d;
#else
    // fieldVisibility rejects registry IDs in an unspliced shader.
    return 1e30;
#endif
}

VisibilityRoot fieldVisibility(BodyInstance inst, uint recipe, vec3 center, vec3 ro, vec3 rd,
                               float scale, float worldScale, float bias, float angle,
                               float start, float limit, bool shadow) {
    FieldRay ray;
    ray.origin = ro;
    ray.direction = rd;
    ray.recipe = recipe;
    ray.center = center;
    ray.arguments0 = vec3(inst.recipeParams[0], inst.recipeParams[1], inst.recipeParams[2]);
    ray.arguments1 = vec3(inst.recipeParams[3], inst.recipeParams[4], inst.recipeParams[5]);
    ray.stepScale = scale;
    ray.worldScale = worldScale;
    ray.bias = bias;
    ray.angle = angle;
    ray.gridDim = 0u;
    ray.gridOffset = 0u;
    ray.gridMin = vec3(0.0);
    ray.cellSize = 0.0;
    float bound;
    if (recipe < 2u) {
        ray.radius = ray.arguments0.x + (recipe == RECIPE_DISPLACED_SPHERE ? abs(ray.arguments0.y) : 0.0);
        ray.relaxation = recipeLipschitzBound(recipe, ray.arguments0);
        bound = ray.radius + 0.01;
    } else {
#ifdef VIXEN_UBER_RECIPE_SPLICED
        getRecipeBoundSphere(recipe, ray.center, ray.radius, ray.relaxation);
        applyInstanceBound(inst, ray.center, ray.radius);
        getRecipeOccupancyGrid(recipe, ray.gridOffset, ray.gridDim, ray.gridMin, ray.cellSize);
        bound = ray.radius;
#else
        return VisibilityRoot(0.0, 0.0, 0u, 0u);
#endif
    }
    vec2 interval = recipeInterval(ro, rd, ray.center, bound);
    float entry = max(interval.x, recipe < 2u ? 0.0 : max(0.0, start / worldScale));
#ifdef VIXEN_LEAF_VARIANT_SEARCH
    const bool searchOnly = true;
#else
    const bool searchOnly = false;
#endif
#ifdef VIXEN_SDF_TRACE_PROBE
    probeLastBound = 0.0;
    probeLastStep = 0.0;
    if (recipe >= 2u && shadow && interval.y < 0.0)
        sdfTraceProbeRecord(ivec2(gl_GlobalInvocationID.xy), 0u, SDF_TRACE_TERM_BOUND_MISS, recipe, 0u,
            0.0, 1e30, ro, vec3(0.0), 0.0, entry, interval.y, 0.0);
#endif
    VisibilityRoot root = QueryVisibility(ray, entry, interval.y, limit, shadow, searchOnly);
    if (RanOutOfSteps(root)) ++g_recipeTraceExhaustedRays;
    if (recipe >= 2u && !shadow && root.steps != 0u && !IsProxy(root)) {
        incrLeafInstrBody();
        addLeafInstrSteps(root.steps);
        if (HasSurface(root)) { recordRecipeHitSteps(root.steps); }
    }
#ifdef VIXEN_SDF_TRACE_PROBE
#ifdef VIXEN_UBER_RECIPE_SPLICED
    if (recipe >= 2u && root.steps != 0u && !IsProxy(root)) {
        float t = HasSurface(root) ? root.t : probeLastT;
        vec3 p = ro + rd * t;
        float d = HasSurface(root) ? evalRecipeField(recipe, p, inst.recipeParams) : probeLastD;
        vec3 gradient = HasSurface(root) ? (shadow ? vec3(0.0) :
            normalize(recipeEntryFaceGradient(recipe, ro, rd, t, root.outsideT, inst.recipeParams))) :
            recipeFieldGradient(recipe, p, inst.recipeParams);
        uint term = HasSurface(root) ? SDF_TRACE_TERM_HIT :
            IsStalled(root) ? SDF_TRACE_TERM_STALLED :
            (RanOutOfSteps(root) ? SDF_TRACE_TERM_BUDGET : SDF_TRACE_TERM_EXIT);
        sdfTraceProbeRecord(ivec2(gl_GlobalInvocationID.xy), root.steps, term, recipe, ray.gridDim,
            t, d, p, gradient, probeLastBound, entry, interval.y, probeLastStep);
    }
#endif
#endif
    return root;
}

#endif // SDF_RECIPES_GLSL
