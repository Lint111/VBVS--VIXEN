#include "RayFootprint.glsl"
// ============================================================================
// TraceWorld.glsl - The single traversal seam every lighting ray uses
// ============================================================================
// Sampled Lighting Inc1 M1: pure extraction of BodyInstanceRayMarch.comp's
// per-pixel instance loop (procedural SDF sphere-trace + ESVO tier-crossing
// traversal, nearest-hit accumulation across all body instances) into a
// single reusable function, TraceWorld(). VERBATIM move — same math, same
// LOD / tier-crossing / mip-fallback / stored-SDF paths, same instance-loop
// ordering and early-outs. main() now calls TraceWorld() then shades exactly
// as before with the existing computeLighting.
//
// Must be #included AFTER BodyInstanceRayMarch.comp's own includes (SVOTypes,
// Materials, VoxelChannelFormat, Generated/LightingConfig, Generated/OctreeConfig,
// ShaderCounters, CoordinateTransforms, RayGeneration, ESVOCoefficients,
// TraceRecording, ESVOTraversal, Lighting, SdfRecipes, StoredSdf, MipFallback)
// and after the BodyInstance struct / bodyInstances SSBO / instanceIterCount
// SSBO / octreeConfig macro / g_octreeIdx,g_brickArrayBase globals /
// traverseOctreeInstanced / traceProceduralBody / PROVIDER_* defines are all
// declared — exactly the point BodyInstanceRayMarch.comp already includes it
// from (immediately before main()), so no reordering of any shared include.
// ============================================================================

#ifndef TRACEWORLD_GLSL
#define TRACEWORLD_GLSL

// ============================================================================
// Deterministic nearest-hit ordering shared by every scene and traversal path:
// smaller distance wins; on an exact distance tie, the lower bodyInstances[]
// slot wins. That slot is also the TLAS custom instance index and the instance
// id written to hit records, so every path resolves the same key.
bool isCloserHit(float candidateT, uint candidateInstIdx, float bestT, uint bestInstIdx) {
    if (bestInstIdx == 0xFFFFFFFFu) return true;
    if (candidateT < bestT) return true;
    return candidateT == bestT && candidateInstIdx < bestInstIdx;
}

#ifdef VIXEN_UBER_RECIPE_SPLICED
bool recipeChunkInterval(vec3 ro, vec3 rd, vec3 bmin, vec3 bmax,
                         float tMin, float tMax, out float entry, out float exit) {
    vec3 lo = vec3(tMin);
    vec3 hi = vec3(tMax);
    if (abs(rd.x) < 1e-8) { if (ro.x < bmin.x || ro.x > bmax.x) return false; }
    else { float a = (bmin.x - ro.x) / rd.x; float b = (bmax.x - ro.x) / rd.x; lo.x = max(tMin, min(a, b)); hi.x = min(tMax, max(a, b)); }
    if (abs(rd.y) < 1e-8) { if (ro.y < bmin.y || ro.y > bmax.y) return false; }
    else { float a = (bmin.y - ro.y) / rd.y; float b = (bmax.y - ro.y) / rd.y; lo.y = max(tMin, min(a, b)); hi.y = min(tMax, max(a, b)); }
    if (abs(rd.z) < 1e-8) { if (ro.z < bmin.z || ro.z > bmax.z) return false; }
    else { float a = (bmin.z - ro.z) / rd.z; float b = (bmax.z - ro.z) / rd.z; lo.z = max(tMin, min(a, b)); hi.z = min(tMax, max(a, b)); }
    entry = max(max(lo.x, lo.y), lo.z);
    exit = min(min(hi.x, hi.y), hi.z);
    return exit >= entry;
}

// The same recipe chunk records drive hardware ray-query candidates and the
// software/DDA fallback. Each interval is marched independently, so a ray
// never pays for the gaps between surface-shell chunks. The kernel march is
// still the sole hit authority; chunk boxes only bound its [entry, exit].
bool traceRecipeChunks(uint recipeId, vec3 boundCenter, float boundRadius, float relaxation,
                       vec3 ro, vec3 rd, float conservativeStepScale, float pixelAngle,
                       float params[6], float tMinWorld, float tMaxWorld, bool occlusionOnly,
                       out vec3 hitNormal, out float hitT, out uint stepsUsed) {
#ifdef VIXEN_RECIPE_CHUNK_CULL
    bool found = false;
    recordRecipeMarch();
    float closest = tMaxWorld;
    uint totalSteps = 0u;
    for (uint i = 0u; i < recipeChunkAabbs.length(); ++i) {
        RecipeChunkAabb chunk = recipeChunkAabbs[i];
        if (chunk.recipeId != recipeId) continue;
        float entry; float exit;
        if (!recipeChunkInterval(ro, rd, chunk.minLocal, chunk.maxLocal, tMinWorld, closest, entry, exit)) continue;
        vec3 candidateNormal; float candidateT; uint candidateSteps;
        recordRecipeChunkMarch();
        bool candidateHit = traceUberRecipeBodyImpl(recipeId, boundCenter, boundRadius, relaxation,
                                ro, rd, conservativeStepScale, pixelAngle, params,
                                entry, min(exit, closest), occlusionOnly,
                                candidateNormal, candidateT, candidateSteps);
        recordRecipeSteps(candidateSteps);
        totalSteps += candidateSteps;
        if (candidateHit) {
#ifdef VIXEN_UBER_RECIPE_MATERIAL
            const uint candidateMaterial = g_lastRecipeMaterialId;
            const float candidateEmission = g_lastRecipeEmission;
#endif
            if (!found || candidateT < closest) {
                found = true;
                closest = candidateT;
                hitNormal = candidateNormal;
                hitT = candidateT;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
                g_lastRecipeMaterialId = candidateMaterial;
                g_lastRecipeEmission = candidateEmission;
#endif
            }
        }
    }
    stepsUsed = totalSteps;
    return found;
#else
    return traceUberRecipeBodyImpl(recipeId, boundCenter, boundRadius, relaxation,
                                   ro, rd, conservativeStepScale, pixelAngle, params,
                                   tMinWorld, tMaxWorld, occlusionOnly, hitNormal, hitT, stepsUsed);
#endif
}
#endif

// ============================================================================
// WorldHit - what the march produces at a hit
// ============================================================================
// Carries everything the shade path (computeLighting) reads: tinted color,
// normal, hit distance, roughness, plus the brick/voxel identity used by the
// pick/ID output image. Mirrors main()'s pre-extraction "best*" accumulator
// locals exactly.
struct WorldHit {
    vec3  color;
    vec3  normal;
    float t;
    float roughness;
    uint  brickIndex;
    uint  voxelIdx;
    // M3 round 3 (2026-07-14): which body instance produced the winning nearest-hit --
    // a Cornell-demo diagnostic aid (localizing a stray out-of-bounds hit found by a CPU
    // HitRecord readback) mirroring M1 round 4's own now-removed g_cornellDiagWinnerInstIdx
    // technique, but carried as a real WorldHit field this time instead of a separate
    // shader global, and left permanently available (cheap, always-written) rather than
    // scaffolded in/out per round. 0xFFFFFFFFu when anyHit is false (no winner).
    uint  instIdx;
    // M11.2 (2026-07-18): winning instance's emission intensity, carried straight off
    // BodyInstance.emission (or the recipe's own emission output, see TraceWorld's instance loop)
    // -- 0.0 for every non-emissive body. Lets the primary-hit shade pass add a
    // self-lit term for the Cornell ceiling light without a new SEM_* channel or any
    // change to the light-tree/GI path, which already samples emission independently.
    float emission;
    // Round 9: does the pixel's FINAL winning hit come off the far-field mip-resolve
    // path? NOT the same as "some far-field candidate won its own per-instance
    // isCloserHit compare" (the round-8-located [FarFieldWon] conflation) -- this
    // rides bestInstIdx's actual selection, so a later non-far-field instance
    // overwriting the winner also overwrites/clears this. false when anyHit is false.
    bool wasFarField;
    // Regime-3 compositing (VIXEN_REGIME3_COMPOSITE), part 2: residual transmittance
    // left over from a regime-3 accumulation-walk winner (g_lastRegime3ResidualT's
    // header comment, SceneBindings.glsl) -- 1.0 (no coverage contributed, blend is a
    // no-op) whenever the winner did NOT come from that walk, INCLUDING every flag-off
    // boot (the global is never written away from 1.0 there). behindColor is the
    // SAME-PASS second-nearest candidate's color (see the instance loop's secondBest
    // bookkeeping below) -- vec3(0.0) when no second candidate existed this frame.
    float residualT;
    vec3  behindColor;
    // E1-T1 probe-only terminal classification; not serialized into HitRecord.
    uint footprintRegime;
    uint sourceMask;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
    uint materialId;
#endif
};

// Set by BodyInstanceRayMarch immediately before its camera-ray call. Other
// TraceWorld users (probes and smoke tests) leave this disabled and continue
// to use their full instance stream.
ivec2 g_primaryTilePixel = ivec2(0);
ivec2 g_primaryTileImageSize = ivec2(0);
bool g_usePrimaryTileCandidates = false;

// R860 RL0: the registry recipe instance instIdx evaluates this frame: its LOD band's variant
// where the translation unit binds the band buffer (the march and the shadow wave), its own
// recipe elsewhere. Legacy analytic recipes 0/1 have no ladder.
uint instanceFieldRecipe(int instIdx, uint recipeId) {
#ifdef VIXEN_INSTANCE_LOD_BANDS
    if (recipeId >= 2u) return instanceBands[instIdx].variantRecipeId;
#endif
    return recipeId;
}

// ============================================================================
// getOctreeTraceBounds - conservative allocated-brick AABB, in local [0,1]^3 space
// ============================================================================
// Baked-Perf M5 Task 5.1/5.2: configs[octreeIdx].traceBoundsMin/Max (stamped by
// SerializeSdf, see ShellOctreeGpu.h) is the tight AABB over every brick this
// octree actually allocated, in the SAME normalized [0,1]^3 local grid space
// localRayOrigin/localRayDir already occupy after worldToLocal below — no extra
// transform needed at the call site. Old cached configs and the plain binary
// Serialize() path (no per-brick lookup loop to derive a tighter bound from)
// leave both fields at their memset(0) default (min==max==(0,0,0)); treat that
// as "no tighter bound than the full root" so the schema extension is
// backward-safe. Returns true when the bound is genuinely tighter than [0,1]^3
// (i.e. actually worth using in place of the full-cube cull).
bool getOctreeTraceBounds(uint octreeIdx, out vec3 boundsMin, out vec3 boundsMax) {
    boundsMin = configs[octreeIdx].traceBoundsMin;
    boundsMax = configs[octreeIdx].traceBoundsMax;
    bool valid = all(greaterThan(boundsMax, boundsMin)) &&
                 all(greaterThanEqual(boundsMin, vec3(0.0))) &&
                 all(lessThanEqual(boundsMax, vec3(1.0)));
    if (!valid) {
        boundsMin = vec3(0.0);
        boundsMax = vec3(1.0);
        return false;
    }
    return any(greaterThan(boundsMin, vec3(0.0))) ||
           any(lessThan(boundsMax, vec3(1.0)));
}

// ============================================================================
// TraceWorld - nearest-hit across all body instances (procedural + ESVO)
// ============================================================================
// origin/dir: world-space ray. With B2, tmin/tmax are the conservative
// proxy-union interval; without B2 they retain the caller's full ray range.
// Returns true if any instance was hit; B2 enforces the proxy-union tmax.
bool TraceWorld(vec3 origin, vec3 dir, float tmin, float tmax, out WorldHit hit) {
#ifdef VIXEN_RECIPE_CHUNK_CULL
    recordRecipeChunkRay();
#endif
    vec3 rayOrigin = origin;
    vec3 rayDir    = dir;

#ifdef VIXEN_LEAF_INSTR_COUNTERS
    g_leafInstrRaySteps = 0u;
    g_leafInstrBodies = 0u;
    g_leafInstrCandidates = 0u;
#endif

    bool  anyHit          = false;
    float bestT           = 1e30;
    vec3  bestColor       = vec3(0.0);
    vec3  bestNormal      = vec3(0.0, 1.0, 0.0);
    float bestRoughness   = 0.5;   // Inc3 M3: default for binary/procedural paths
    uint  bestBrickIndex  = 0u;
    uint  bestVoxelIdx    = 0u;
#ifdef VIXEN_REGIME3_COMPOSITE
    // Compositing slice part 2: same-pass second-nearest candidate, tracked
    // ALONGSIDE best* (never a re-trace). Use the same distance/instance-slot
    // ordering as the primary winner so equal-distance layers are deterministic.
    // Only meaningful when the eventual winner is a regime-3 partial-coverage
    // hit (WorldHit.residualT < 1.0); unused otherwise. #ifdef'd out entirely
    // on a flag-off build -- zero cost there.
    float secondT     = 1e30;
    uint  secondInstIdx = 0xFFFFFFFFu;
    vec3  secondColor = vec3(0.0);
    float bestResidualT = 1.0;  // 1.0 == no-op; overwritten only if the winner is a regime-3 hit
#ifdef VIXEN_COMPOSITION_COUNTERS
    // E2-T1: a ray may admit more than one behind candidate, but the census
    // classifies rays, not extra instance traversals. Record at most once.
    bool compositionRelaxedRayRecorded = false;
#endif
#endif
    uint  bestInstIdx     = 0xFFFFFFFFu;  // M3 round 3: winning instance, see WorldHit.instIdx
    float bestEmission    = 0.0;          // M11.2: winning instance's emission intensity
    bool  bestWasFarField = false;        // round 9: see WorldHit.wasFarField
    uint  bestFootprintRegime = 1u;
    uint  bestPathClass = 0u;             // 0=miss, 1=recipe, 2=stored, 3=far-field
    uint  sourceMask = 0u;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
    uint  bestMaterialId = 0u;
#endif

#ifdef VIXEN_RTQUERY_TRAVERSAL
    // W-RTQUERY Slice A round 3 -- THE HOIST REDESIGN: search every
    // FORMAT_STORED_SDF instance's per-brick-AABB TLAS in ONE rayQuery, with
    // the TRUE WORLD ray, before the per-instance loop below runs (see
    // traverseRayQueryWorld's header in RayQueryTraversal.glsl for the full
    // t-space contract -- the returned hitT is already world-space, no
    // *renderScale correction needed, unlike the ESVO/DDA per-instance calls
    // inside the loop). Seed bestT/bestInstIdx/best* from its result via the
    // SAME isCloserHit tie-break the instance loop itself uses, so a TLAS hit
    // competes fairly with a non-SDF instance's own march. The loop below then
    // SKIPS any instance this search already covered (FORMAT_STORED_SDF) --
    // non-SDF instances (FORMAT_BINARY / procedural) still run their normal
    // per-instance branch untouched.
    {
        vec3  rqColor, rqNormal; float rqT, rqRoughness, rqEmission;
        uint  rqBrick, rqVoxel, rqInstIdx;
        DebugRaySample rqDbg;
        rqDbg.pixel         = uvec2(ivec2(gl_GlobalInvocationID.xy));
        rqDbg.rayDir        = rayDir;
        rqDbg.octantMask    = 0u;
        rqDbg.hitFlag       = 0u;
        rqDbg.exitCode      = DEBUG_EXIT_NONE;
        rqDbg.lastStepMask  = 0u;
        rqDbg.iterationCount = 0u;
        rqDbg.scale         = 0;
        rqDbg.stateIdx      = 0u;
        rqDbg.tMin          = 0.0;
        rqDbg.tMax          = 0.0;
        rqDbg.scaleExp2     = 0.0;
        rqDbg.posMirrored   = vec3(0.0);
        rqDbg.localNorm     = vec3(0.0);
        g_lastHitWasFarField = false;  // round-7 blocker-1 probe #3: reset before the call
        g_lastFootprintRegime = 1u;
        bool rqHit = traverseRayQueryWorld(rayOrigin, normalize(rayDir),
                                            rqColor, rqNormal, rqT, rqRoughness, rqEmission,
                                            rqBrick, rqVoxel, rqInstIdx, rqDbg);
#ifdef VIXEN_UBER_RECIPE_MATERIAL
        const uint rqMaterialId = g_lastRecipeMaterialId;
#endif
        bool rqWasFarField = g_lastHitWasFarField;
        uint rqFootprintRegime = g_lastFootprintRegime;
        if (rqHit && isCloserHit(rqT, rqInstIdx, bestT, bestInstIdx)) {
            if (rqWasFarField) { incrFarFieldWon(); }  // round-7 blocker-1 probe #3
#ifdef VIXEN_REGIME3_COMPOSITE
            // The instance we're about to displace becomes the new second-nearest
            // candidate (same-pass bookkeeping, not a re-trace -- see secondT's
            // header comment). Applies whenever a current winner exists.
            if (anyHit) {
                secondT = bestT;
                secondInstIdx = bestInstIdx;
                secondColor = bestColor;
            }
#endif
            BodyInstance rqInst = bodyInstances[rqInstIdx];
            bestT          = rqT;
            bestColor      = rqColor * rqInst.color;
            bestNormal     = rqNormal;
            bestRoughness  = rqRoughness;
            bestBrickIndex = rqBrick;
            bestVoxelIdx   = rqVoxel;
            bestInstIdx    = rqInstIdx;
            // E15-T1: this RTQuery search only ever serves FORMAT_STORED_SDF instances
            // (see this block's header comment) -- BodyInstance.emission is never populated for
            // those (M11.2's convention is procedural/legacy-only), so the winning voxel's
            // own SEM_EMISSION reading (near march via sampleHitShadingChannels, or the
            // mip representative via shadeFromMipSample on the far-field arm) is the
            // correct emission source here, mirroring the ESVO stored-branch fix below.
            bestEmission   = rqEmission;
            bestWasFarField = rqWasFarField;  // round 9: rides the winner, not a sticky global
            bestFootprintRegime = rqFootprintRegime;
            bestPathClass = rqWasFarField ? 3u : 2u;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
            bestMaterialId = rqMaterialId;
#endif
            sourceMask |= 2u;
            anyHit         = true;
        }
    }
#endif

    // -----------------------------------------------------------------------
    // INSTANCE LOOP
    // -----------------------------------------------------------------------
    // R716: the camera ray's pixel-cone width at its origin, in world units.
    const float rayFootprintBase = pc.raySizeBias;
    const float rayFootprintPerT = VIXEN_QUERY_RAY_SIZE_COEF;
    int numInstances = max(pc.instanceCount, 0);
#ifndef VIXEN_PRIMARY_TILE_CANDIDATES
    // This is the nearest-hit path. The shadow any-hit domain is independent.
    numInstances = min(numInstances, 3 * 64);
#endif
    int candidateCount = numInstances;
    int primaryTileIndex = 0;
#ifdef VIXEN_PRIMARY_TILE_CANDIDATES
    bool useTileList = false;
    int rankWordEnd = 0;
    int rankWordStride = 0;
    // z-bin cursor: the tile's rank words are walked in order and each word's set bits
    // lowest first, so candidates arrive front to back (rank = near depth, then instance).
    int rankWord = 0;
    uint rankBits = 0u;
    if (g_usePrimaryTileCandidates) {
        ivec2 tileCoord = g_primaryTilePixel / 8;
        int tileWidth = (g_primaryTileImageSize.x + 7) / 8;
        primaryTileIndex = tileCoord.x + tileCoord.y * tileWidth;
        const TileBinView binView = tileBinView[0];
        // R861.1: ranks were dropped (more instances than the rank words hold); the
        // tile marches the bounded instance loop instead (the pre-GB1 contract).
        useTileList = binView.instanceCount <= binView.wordCapacity * 32;
        if (useTileList) {
            // Every candidate is one set bit, and a tile holds at most numInstances.
            candidateCount = numInstances;
            rankWordEnd = min((binView.instanceCount + 31) / 32, binView.wordCapacity);
            rankWordStride = binView.tilesX * binView.tilesY;
            if (rankWord < rankWordEnd)
                rankBits = tileRankWords[primaryTileIndex].bits;
        } else {
            candidateCount = min(numInstances, 3 * 64);
        }
    }
#endif
    for (int candidateOffset = 0; candidateOffset < candidateCount; ++candidateOffset) {
        int instIdx = candidateOffset;
#ifdef VIXEN_PRIMARY_TILE_CANDIDATES
        if (useTileList) {
            while (rankBits == 0u && ++rankWord < rankWordEnd)
                rankBits = tileRankWords[rankWord * rankWordStride + primaryTileIndex].bits;
            if (rankBits == 0u) break;
            const int rankBit = findLSB(rankBits);
            rankBits &= rankBits - 1u;
            const InstanceOrder ranked = instanceOrder[rankWord * 32 + rankBit];
            // Candidates arrive by near view depth, a lower bound on their hit distance along
            // this normalized camera ray: once it passes the nearest hit, nothing later can
            // win (strictly farther, so the lower-instance tie rule is unaffected; the margin
            // covers rounding of the key).
            if (ranked.depth > bestT * (1.0 + 1e-5)) break;
            instIdx = int(ranked.instance);
        }
#endif
        if (instIdx < 0 || instIdx >= numInstances) continue;

        // B1: skip instances hidden by the previous-frame camera visibility cull. The
        // camera-region mask is intentionally not consulted by shadow traversal below.
        if (isInstanceSkippedForPrimary(instIdx)) {
#ifdef VIXEN_GPU_TRACE_HOOKS
            instanceIterCount[instIdx] = 0u;
#endif
            continue;
        }

        // GB0: every instance the loop actually examines for this ray is a candidate.
        incrLeafInstrCandidate();
        BodyInstance inst = bodyInstances[instIdx];
        const uint instanceIndex = uint(instIdx);
        const bool axisAlignedUniform = instanceIsAxisAlignedUniformScale(instanceIndex);
        // Preserve world-space-authored procedural paths on their original ray
        // sequence: legacy recipes 0/1 carry their former worldPos as translation,
        // while identity Cornell recipes retain world-space bounds. Localizing
        // either path can move thresholded capture pixels through rounding alone.
        const bool preserveLegacyProcedural = inst.providerKind == PROVIDER_PROCEDURAL &&
            axisAlignedUniform &&
            instanceUniformAxisScale(instanceIndex) == 1.0 &&
            (inst.recipeId < 2u ||
             all(equal(instanceTranslation(instanceIndex), vec3(0.0))));
        const vec3 worldRayDirection = preserveLegacyProcedural ? rayDir : normalize(rayDir);
        const vec3 instOrigin = preserveLegacyProcedural
            ? rayOrigin
            : instanceWorldToLocalPoint(instanceIndex, rayOrigin);
        const vec3 instRayVector = axisAlignedUniform
            ? worldRayDirection
            : instanceWorldToLocalVector(instanceIndex, worldRayDirection);
        const float instRayScale = axisAlignedUniform ? 1.0 : length(instRayVector);
        if (instRayScale <= 1e-20) continue;  // singular/degenerate instance transform
        const vec3 instDir = axisAlignedUniform ? worldRayDirection : instRayVector / instRayScale;
        const float worldUnitsPerInstUnit = axisAlignedUniform
            ? instanceUniformAxisScale(instanceIndex)
            : 1.0 / instRayScale;
        const float conservativeSdfStepScale = axisAlignedUniform
            ? 1.0
            : min(instanceMinimumAxisScale(instanceIndex) * instRayScale, 1.0);

#ifdef VIXEN_B2_PROXY_PREPASS
        // Proxy AABBs exist for stored/octree bodies. Procedural providers keep
        // their analytic path unconditionally: proxies accelerate, geometry
        // decides visibility, and an absent proxy can never suppress a caster.
        // The candidate mask covers the first 192 instances only; with GB1 the
        // march can reach later instances, which have no proxy verdict and so
        // stay candidates (conservative) instead of being dropped.
        if (pc.proxyAabbCount > 0u && inst.providerKind != PROVIDER_PROCEDURAL) {
            const uint candidateIndex = uint(instIdx);
            const bool candidate = candidateIndex >= 192u ||
                (g_b2CandidateMask[candidateIndex >> 5u] &
                 (1u << (candidateIndex & 31u))) != 0u;
            if (!candidate) {
#ifdef VIXEN_GPU_TRACE_HOOKS
                instanceIterCount[instIdx] = 0u;
#endif
                continue;
            }
        }
#endif

        // --- Procedural provider: analytic SDF sphere-trace (no octree) ---
        // Lazy-Procedural-Delta-Baseline Inc0 M5/M6 Task 11/12/13: recipeId < 2 stays on
        // the hand-written legacy analytic path (byte-identical formula); recipeId >= 2 is
        // registry-driven (uber-shader splice) with a bound-sphere front-to-back early-reject
        // (Task 12) and a far-subpixel flat-shade early-out (Task 13) before paying for the
        // full traceUberRecipeBody march. See BodyInstanceRayMarch.comp's pre-extraction
        // main() (git history) for the original inline version this was ported from when
        // TraceWorld.glsl (Sampled Lighting Inc1 M1) was merged with this branch's Inc0 M5/M6.
        if (inst.providerKind == PROVIDER_PROCEDURAL) {
#if defined(VIXEN_RTQUERY_TRAVERSAL) && defined(VIXEN_RECIPE_CHUNK_CULL)
            if (inst.recipeId >= 2u) continue; // the TLAS ray query already owns this recipe
#endif
            vec3 pNormal;
            float pT;
            bool pHit = false;

            // recipeId 0/1 stay on the hand-written legacy analytic path (RECIPE_SPHERE /
            // RECIPE_DISPLACED_SPHERE) — byte-identical formula, unchanged by the M5 splice.
            // recipeId >= 2 is registry-driven: only reachable when at least one recipe was
            // registered (the ONLY way a BodyInstance can carry such an id), which is also
            // the only condition under which evalRecipeField/getRecipeBoundSphere exist in
            // this translation unit (see BodyInstanceRayMarch.comp's splice-marker comment) —
            // so this branch never references an undeclared identifier in an unspliced build.
            if (inst.recipeId < 2u) {
                vec3 pParams = vec3(inst.recipeParams[0], inst.recipeParams[1], inst.recipeParams[2]);
                if (preserveLegacyProcedural) {
                    pHit = traceProceduralBody(inst.recipeId, instanceTranslation(instanceIndex),
                                               pParams, rayOrigin, rayDir, 1.0,
                                               rayFootprintBase, rayFootprintPerT,
                                               pNormal, pT);
                } else {
                    pHit = traceProceduralBody(inst.recipeId, vec3(0.0), pParams,
                                               instOrigin, instDir, conservativeSdfStepScale,
                                               rayFootprintBase / worldUnitsPerInstUnit,
                                               rayFootprintPerT, pNormal, pT);
                }
            }
#ifdef VIXEN_UBER_RECIPE_SPLICED
            else {
                const uint fieldRecipe = instanceFieldRecipe(instIdx, inst.recipeId);
                vec3  boundCenter; float boundRadius; float relaxation;
                getRecipeBoundSphere(fieldRecipe, boundCenter, boundRadius, relaxation);

                // Front-to-back early-reject (Task 12): mirrors the ESVO branch's own
                // entryTWorld > bestT discipline below — skip the march entirely when this
                // instance's bound-sphere entry point is already farther than a hit some
                // OTHER instance already recorded this pixel. instanceIterCount stays 0u for
                // a rejected instance (same "zero traversal iterations, not just a discarded
                // result" proof the ESVO branch relies on for its own gate test).
                vec3  oc   = instOrigin - boundCenter;
                float b    = dot(oc, instDir);
                float c    = dot(oc, oc) - boundRadius * boundRadius;
                float disc = b * b - c;
                if (disc < 0.0) {
#ifdef VIXEN_GPU_TRACE_HOOKS
                    instanceIterCount[instIdx] = 0u;
#endif
                    continue;  // ray misses this instance's bound sphere entirely
                }
                float entryT = max(-b - sqrt(disc), 0.0);
                float entryTWorld = entryT * worldUnitsPerInstUnit;
                // The bound entry is a lower bound on this instance's hit distance.
                // Keep an exact tie eligible for the shared lower-instance-id rule.
                if (entryTWorld > bestT) {
#ifdef VIXEN_GPU_TRACE_HOOKS
                    instanceIterCount[instIdx] = 0u;
#endif
                    continue;  // nearest possible hit is already farther than bestT
                }

                // Task 13 far early-out: once the WHOLE bound sphere's projected footprint
                // at entryT has sub-resolved to under one screen pixel (same cone-spread
                // formula the ESVO branch's screen-space LOD cutoff uses — raySizeCoef is
                // 2*tan(halfFovPerPixel)), further marching can't resolve any more surface
                // detail than a flat shade already gives. Deliberately coarse: color/normal
                // fidelity at this distance is out of scope for Task 13 (plan's own note),
                // this only saves the march's per-step cost once it can no longer matter.
                // Gated on raySizeCoef>0.0 so LOD-disabled builds/tests (raySizeCoef==0,
                // e.g. the M4/M5 offscreen harnesses) never take this path.
                bool farSubPixel = false;
                if (VIXEN_QUERY_RAY_SIZE_COEF > 0.0) {
                    float footprint = entryTWorld * VIXEN_QUERY_RAY_SIZE_COEF + pc.raySizeBias;
                    // footprint is world metres; boundRadius is instance-local, so convert it.
                    farSubPixel = footprint >= 2.0 * boundRadius * worldUnitsPerInstUnit;
                }

                float uberParams[6] = float[6](
                    inst.recipeParams[0], inst.recipeParams[1], inst.recipeParams[2],
                    inst.recipeParams[3], inst.recipeParams[4], inst.recipeParams[5]);

#ifdef VIXEN_LEAF_VARIANT_SEARCH
                // fl-leafinstr1 measurement variant (not pixel-valid): search only, the bound
                // sphere test above is the whole per-body cost; take the flat-shade exit.
                farSubPixel = true;
#endif
                if (farSubPixel) {
#ifdef VIXEN_GPU_TRACE_HOOKS
                    instanceIterCount[instIdx] = 1u;  // flat-shaded, not a full march — nonzero proves it wasn't rejected
#endif
                    pHit    = true;
                    pT      = entryT;
                    pNormal = normalize(-instDir);  // local-space normal; transformed after the march
#ifdef VIXEN_UBER_RECIPE_MATERIAL
                    recipeChannelsAt(fieldRecipe, instOrigin + instDir * entryT, uberParams,
                                     g_lastRecipeMaterialId, g_lastRecipeEmission);
#endif
                } else {
                    uint pSteps;
                    incrLeafInstrBody();
                    // Recipe-Parameterization M2 Task 6: read inst.recipeParams[] out of the
                    // SSBO once here and pass it down as a plain argument — same convention
                    // the legacy recipeId<2 branch above already uses for pParams, not a
                    // re-index inside the emitted field-function bodies.
                    pHit = traceRecipeChunks(fieldRecipe, boundCenter, boundRadius, relaxation,
                                             instOrigin, instDir, conservativeSdfStepScale,
                                             VIXEN_QUERY_RAY_SIZE_COEF, uberParams,
                                             0.0, bestT / worldUnitsPerInstUnit, false,
                                             pNormal, pT, pSteps);
                    addLeafInstrSteps(pSteps);
                    // Task 12 evidence (c): a non-rejected instance always writes its real march
                    // step count (>=1, even on a miss that exhausted its ray-interval budget or exited
                    // min(tFar,tMaxWorld)) —
                    // only the two continue-above paths leave this 0u, so "0 here" means "the
                    // early-reject fired," matching the ESVO branch's own convention exactly.
#ifdef VIXEN_GPU_TRACE_HOOKS
                    instanceIterCount[instIdx] = pSteps;
#endif
                }
            }
#endif

            if (pHit) sourceMask |= 1u;
            if (pHit && !preserveLegacyProcedural) {
                pT *= worldUnitsPerInstUnit;
                pNormal = instanceLocalToWorldNormal(instanceIndex, pNormal);
            }
            if (pHit && isCloserHit(pT, instanceIndex, bestT, bestInstIdx)) {
#ifdef VIXEN_REGIME3_COMPOSITE
                if (anyHit) {
                    secondT = bestT;
                    secondInstIdx = bestInstIdx;
                    secondColor = bestColor;
                }
#endif
                bestT          = pT;
                bestColor      = inst.color;   // procedural base colour = instance tint
                bestNormal     = pNormal;      // inverse-transpose transformed SDF-gradient normal
                bestBrickIndex = 0u;
                bestVoxelIdx   = 0u;
                bestInstIdx    = uint(instIdx);
                // Recipe Emission is the winning surface's intensive output. Keep the existing
                // light strength of the instance for recipes without an emission output.
#ifdef VIXEN_UBER_RECIPE_MATERIAL
                bestEmission   = g_lastRecipeEmission > 0.0 ? g_lastRecipeEmission : inst.emission;
#else
                bestEmission   = inst.emission;
#endif
                bestFootprintRegime = 1u;
                bestPathClass = 1u;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
                bestMaterialId = g_lastRecipeMaterialId;
                if (bestMaterialId != 0u && bestMaterialId < materials.length()) {
                    bestColor = materials[bestMaterialId].albedo * inst.color;
                }
#endif
                anyHit         = true;
            }
            continue;  // procedural body fully handled; skip the ESVO path
        }

        uint oi = inst.octreeIndex;  // index into runtime-sized configs[] SSBO (I3.2)

        // Inc2 M6: Stored-SDF bodies are NO LONGER special-cased here. They flow
        // through the SAME ESVO path as binary bodies below; the leaf hit-test inside
        // traverseOctreeInstanced dispatches to the trilinear SDF march by formatId.
        // (The old standalone marchStoredSdf flat sphere-trace has been retired.)

        // Set globals used by fetchESVONode (via g_esvoNodeBase in ESVOTraversal.glsl)
        // and by marchBrickInstanced (via g_brickArrayBase below).
        g_octreeIdx      = int(oi);
        g_mipSampleLevel = 0u;
        g_esvoNodeBase   = configs[oi].nodeArrayBase;   // declared in ESVOTraversal.glsl
        g_brickArrayBase = configs[oi].brickArrayBase;

        // ------------------------------------------------------------------
        // World → instance-local ray transform (single consistent frame)
        //
        // The instance places the body at inst.worldPos, scaled by
        // worldUnitsPerInstUnit.  Serialize emits the BASE (un-instanced) octree
        // mapping in configs[oi]: worldToLocal maps the base octree's world
        // frame → its [0,1]^3 grid (it already folds in the gridMin/gridMax
        // centre — we must NOT re-apply a centre offset here).
        //
        // To render an INSTANCE we first de-instance the world ray into the
        // base octree's world frame by undoing the placement, then let
        // traverseOctreeInstanced apply configs[oi].worldToLocal exactly once:
        //
        //   p_base = (p_world - worldPos) / renderScale            (point)
        //   d_base =  normalize(d_world)  = d_world (already unit)  (direction)
        //
        // ORIGIN is de-instanced (÷renderScale) so the traversal runs in the
        // base octree's own shrunk frame; DIRECTION is kept UNIT-LENGTH. With a
        // unit direction and the de-instanced origin, the ESVO traversal's
        // returned hitT is a EUCLIDEAN DISTANCE in that shrunk frame — the SAME
        // kind of quantity as tEntryWorld (initRayCoefficients/rayStartWorld's
        // own length()-based entry distance, SceneBindings.glsl). hitT *=
        // renderScale (below) then converts that shrunk-frame distance to true
        // world distance for the cross-instance nearest-hit test.
        //
        // WHY UNIT, not rayDir/renderScale (M5b root-cause fix, 2026-07-17): the
        // ESVO leaf composes hitT = tBias + state.t_min + sHit/(dirLen*gridScale)
        // (SceneBindings.glsl handleLeafHitInstancedSdf). tBias (=tEntryWorld) is
        // a length()-distance, but state.t_min/sHit are t-PARAMETERS along the
        // direction fed to initRayCoefficients. Those two are only the same unit
        // when that direction is UNIT-length. Passing a non-unit rayDir/renderScale
        // made state.t_min come out renderScale× larger than tBias, so their sum
        // (then *renderScale) placed the hit renderScale× too far along the ray —
        // the backWall z≈−27 far-hit, seen ONLY at renderScale≠1 (every prior
        // scene used renderScale=1, where /renderScale is a no-op and the bug is
        // invisible). Verified byte-exact against the CPU mirror
        // (test_stored_sdf_march_mirror.cpp, which always normalizes): non-unit
        // dir reproduces z=−27; unit dir gives the correct z=6 surface hit.
        // Normalizing is a strict no-op for renderScale==1 (instDir already unit).
        // ------------------------------------------------------------------
        float proxyOriginOffset = 0.0;
#ifdef VIXEN_B2_PROXY_PREPASS
        if (pc.proxyAabbCount > 0u && g_b2HasCandidates) {
            proxyOriginOffset = tmin;
        }
#endif
        vec3 instanceRayOrigin = rayOrigin + rayDir * proxyOriginOffset;
        vec3 instOriginForTraversal = instanceWorldToLocalPoint(instanceIndex, instanceRayOrigin);

        // Quick AABB cull in the base octree's [0,1]^3 grid (same transform the
        // traversal uses internally), before paying for full ESVO descent.
        //
        // Baked-Perf M5 Task 5.2 (CORRECTED, see Task 5.6 round 2 finding): the cull
        // TEST uses the TIGHT allocated-brick bounds (configs[oi].traceBoundsMin/Max,
        // Task 5.1) — the prior [0,1]^3 cull was structurally dead (every octree's own
        // root spans the whole grid, so the test could never reject anything a
        // genuinely tighter bound wouldn't also pass). BUT the gridT actually PASSED
        // into traverseOctreeInstanced below is still the FULL [0,1]^3 span, NOT the
        // tight one — an earlier version of this fix passed the tight gridT straight
        // through and broke bodies whose tight bounds are genuinely interior to the
        // root cube (verified live: backWall/sphereObj vanished 100% in the Cornell
        // repro) -- the tight span substituted a WRONG entry face into the ESVO
        // t_min/t_max setup, which can invert/degenerate and silently miss the
        // instance. (M5b note, 2026-07-17: that live "vanished when tight-gridT was
        // substituted" observation stands, but do NOT read it as the cause of the
        // backWall z≈−27 FAR-HIT -- that was a SEPARATE bug, the non-unit instDir
        // fed into the ESVO ray setup at renderScale≠1, now fixed at instDir above;
        // the M5-era attribution of the far-hit to this interior-entry frame issue
        // was disproven by the CPU mirror, which reproduces the far-hit purely from
        // the direction magnitude.) The tight bounds are therefore used ONLY as a
        // strictly-conservative fast-reject (miss
        // the instance entirely if the tight AABB itself isn't hit -- correct, since
        // "outside every allocated brick's tight AABB" always implies "outside the
        // populated geometry" regardless of which cube's boundary the descent enters
        // at) and are NOT substituted for the full-cube gridT/entry-point math the
        // traversal actually needs. This still gets the fast-reject win (skip full ESVO
        // descent for rays that miss the tight box) without touching where the
        // traversal itself begins.
        vec3 localRayOrigin = (configs[oi].worldToLocal * vec4(instOriginForTraversal, 1.0)).xyz;
        vec3 localRayDir    = mat3(configs[oi].worldToLocal) * instDir;
        vec3 traceBoundsMin, traceBoundsMax;
        getOctreeTraceBounds(oi, traceBoundsMin, traceBoundsMax);
        vec2 tightRejectT = rayAABBIntersection(localRayOrigin, localRayDir, traceBoundsMin, traceBoundsMax);
        // Full slab-intersection validity: tNear>tFar (tightRejectT.x>tightRejectT.y) is
        // also a miss, not just tFar<0 -- a thin tight box can be missed this way from
        // many angles even while tFar>=0, unlike the full [0,1]^3 root which a converging
        // camera ray enters with tNear<=tFar almost trivially.
        if (tightRejectT.y < 0.0 || tightRejectT.x > tightRejectT.y) {
#ifdef VIXEN_GPU_TRACE_HOOKS
            instanceIterCount[instIdx] = 0u;  // proves zero traversal iterations (Inc1 M4b test)
#endif
            continue;  // ray misses this instance's allocated-brick AABB entirely
        }
#ifdef VIXEN_B2_PROXY_PREPASS
        // Reuse the in-register exact instance AABB interval. The raster union
        // bounds the useful segment after the origin shift; no traversal can
        // contribute once the intervals cease to overlap.
        if (pc.proxyAabbCount > 0u && g_b2HasCandidates) {
            const float segmentEnter = max(tightRejectT.x, 0.0) * worldUnitsPerInstUnit;
            const float segmentExit = tightRejectT.y * worldUnitsPerInstUnit;
            const float unionRemainingExit = tmax - proxyOriginOffset;
            if (segmentExit < 0.0 || segmentEnter > unionRemainingExit) {
#ifdef VIXEN_GPU_TRACE_HOOKS
                instanceIterCount[instIdx] = 0u;
#endif
                continue;
            }
        }
#endif
        vec2 gridT = rayAABBIntersection(localRayOrigin, localRayDir, vec3(0.0), vec3(1.0));

        if (gridT.y < 0.0) {
#ifdef VIXEN_GPU_TRACE_HOOKS
            instanceIterCount[instIdx] = 0u;  // proves zero traversal iterations (Inc1 M4b test)
#endif
            continue;  // ray misses this instance's AABB
        }

        g_lastFootprintRegime = 1u;
#ifdef VIXEN_COMPOSITION_COUNTERS
        // E6-T1: routed through the shared classifyCellFootprintRegime (SceneBindings.glsl)
        // instead of the former inline duplicate. Same formula, same inputs.
        float compositionDirLen = length(localRayDir);
        int compositionBpa = configs[oi].bricksPerAxis;
        if (compositionDirLen >= 1e-12 && compositionBpa > 0) {
            float compositionWorldDist =
                0.5 * (max(gridT.x, 0.0) + gridT.y) * worldUnitsPerInstUnit;
            float compositionCellWorldSize =
                ((1.0 / float(compositionBpa)) / compositionDirLen) * worldUnitsPerInstUnit;
            g_lastFootprintRegime = classifyCellFootprintRegime(
                compositionWorldDist, compositionCellWorldSize, VIXEN_QUERY_RAY_SIZE_COEF, pc.raySizeBias, pc.cosmicK);
        }
#endif

#ifdef VIXEN_RTQUERY_TRAVERSAL
        // Round-3 hoist redesign: this instance's FORMAT_STORED_SDF geometry was
        // already searched (or not) by the single traverseRayQueryWorld call above
        // the loop -- its TLAS covers every FORMAT_STORED_SDF instance in one pass.
        // Re-running the ESVO/DDA path here for the same instance would be
        // redundant work at best and a double-counted candidate at worst. Non-SDF
        // instances (FORMAT_BINARY) are NOT in the TLAS (BodyOctreeSceneNode::
        // EnsureRtQueryTlasBuilt only builds BLASes from FORMAT_STORED_SDF's
        // brickGridLookup) and fall through to the normal branch below.
        if (configs[oi].formatId == FORMAT_STORED_SDF) {
#ifdef VIXEN_GPU_TRACE_HOOKS
            instanceIterCount[instIdx] = 0u;  // covered by the hoisted TLAS search, not this loop
#endif
            continue;
        }
#endif

        // Inc1 M4b: instances are sorted front-to-back CPU-side (see
        // BodyOctreeSceneNode::SortInstancesFrontToBack), so bestT here already
        // reflects every CLOSER instance's hit. gridT.x is a LOCAL grid-space t
        // (after worldToLocal), not directly comparable to bestT (a world-space
        // distance) — convert the AABB entry point back to world space the SAME
        // way traverseOctreeInstanced does internally (its rayStartWorld/
        // tEntryWorld computation) before comparing, or this reject silently
        // compares mismatched units. Skipped when the ray already starts inside
        // this instance's AABB (gridT.x < 0.0): there is no meaningful "entry
        // point" to compare in that case, and the instance may still be the
        // nearest hit.
        //
        // RENDERSCALE CORRECTION (Cornell demo M1 round 4; instDir clarified by
        // the M5b fix above): entryPointWorldInstSpace and instOrigin both live
        // in the de-instanced (÷renderScale) frame, so length(entryPointWorldInstSpace
        // - instOrigin) is a Euclidean distance in that shrunk frame — the SAME
        // shrunk-frame-distance quantity the ESVO traversal's hitT now is (instDir
        // is UNIT, see above). Multiplying by worldUnitsPerInstUnit converts it to true
        // world distance, matching bestT (which accumulates real hitT values, also
        // *renderScale below). Verified numerically against a live GPU readback
        // (HitRecord.worldPos): without this factor, a renderScale=3.2 body reported
        // hitT=5.625 for a ray whose true entry distance was 18.0 (5.625*3.2==18.0).
        if (gridT.x >= 0.0) {
            vec3 entryPointLocal = localRayOrigin + localRayDir * (gridT.x + EPSILON);
            vec3 entryPointWorldInstSpace =
                (configs[oi].localToWorld * vec4(entryPointLocal, 1.0)).xyz;
            float entryTWorld = length(entryPointWorldInstSpace - instOriginForTraversal) *
                                worldUnitsPerInstUnit + proxyOriginOffset;
            // This entry point is a lower bound on the hit distance. Reject only
            // when it is strictly farther, so an exact tie can reach isCloserHit.
            bool entryBehindCurrentBest = entryTWorld > bestT;
#ifdef VIXEN_REGIME3_COMPOSITE
            // E2-T1: the nearest-hit cull is valid for opaque winners, but a
            // partial-coverage cosmic winner consumes one farther layer. Match
            // BodyInstanceRayMarch.comp's blend interval exactly so candidates
            // that cannot contribute retain the original cull.
            bool relaxForComposite =
                bestFootprintRegime == 3u &&
                bestResidualT > 1e-6 &&
                bestResidualT < 0.999999;
#ifdef VIXEN_COMPOSITION_COUNTERS
            if (entryBehindCurrentBest && relaxForComposite && !compositionRelaxedRayRecorded) {
                recordCompositionRelaxedRay();
                compositionRelaxedRayRecorded = true;
            }
#endif
            if (!relaxForComposite && entryBehindCurrentBest) {
#else
            if (entryBehindCurrentBest) {
#endif
                // This instance's nearest possible entry is already farther than
                // something already hit this ray — its full ESVO traversal
                // (below) cannot possibly produce the nearest hit. Skip it
                // entirely: zero traversal iterations, not just a discarded
                // result.
#ifdef VIXEN_GPU_TRACE_HOOKS
                instanceIterCount[instIdx] = 0u;  // proves zero traversal iterations (Inc1 M4b test)
#endif
                continue;
            }
        }

        // ------------------------------------------------------------------
        // Run ESVO traversal against this instance's octree
        // ------------------------------------------------------------------
        DebugRaySample dbg;
        dbg.pixel         = uvec2(ivec2(gl_GlobalInvocationID.xy));
        dbg.rayDir        = rayDir;
        dbg.octantMask    = 0u;
        dbg.hitFlag       = 0u;
        dbg.exitCode      = DEBUG_EXIT_NONE;
        dbg.lastStepMask  = 0u;
        dbg.iterationCount = 0u;
        dbg.scale         = configs[oi].esvoMaxScale;
        dbg.stateIdx      = 0u;
        dbg.tMin          = 0.0;
        dbg.tMax          = 0.0;
        dbg.scaleExp2     = 0.0;
        dbg.posMirrored   = vec3(0.0);
        dbg.localNorm     = vec3(0.0);

        vec3  hitColor;
        vec3  hitNormal;
        float hitT;
        float hitRoughness;
        float hitEmission;
        uint  hitBrick;
        uint  hitVoxel;

        // Pass the affine-transformed ray with a unit local direction. Traversal
        // returns distance in instance-local units; convert it back to world below.
        // before it's used for the cross-instance nearest-hit test or
        // HitRecord.worldPos reconstruction (BodyInstanceRayMarch.comp's
        // rayOrigin + rayDir*hitT). Every scene before backWall used renderScale=1,
        // which made the *renderScale a no-op and the non-unit-direction unit-mix
        // bug invisible -- see this file's other renderScale-correction (the
        // entryTWorld reject above) for the same factor on the early-reject math.
        //
        // Pass localRayOrigin/localRayDir/gridT (already computed above for the AABB cull)
        // straight through instead of letting traverseOctreeInstanced recompute the same
        // ray-vs-AABB math a second time — a single "beam test" pre-pass result shared by
        // both the cull check and the traversal, so they can never disagree at the AABB
        // silhouette (see traverseOctreeInstanced's own comment for why that mattered).
#ifdef VIXEN_LEAF_INSTR_COUNTERS
        incrLeafInstrBody();
#endif
#ifdef VIXEN_RTQUERY_TRAVERSAL
        // W-RTQUERY Slice A round 3 -- THE HOIST REDESIGN: FORMAT_STORED_SDF
        // instances never reach this call site anymore (skipped above, covered by
        // the hoisted traverseRayQueryWorld search before the loop) -- only
        // FORMAT_BINARY instances land here, same as the flag-off ESVO path.
        g_instanceSdfStepScale = conservativeSdfStepScale;
        bool instHit = traverseOctreeInstanced(instOriginForTraversal, instDir,
                                           localRayOrigin, localRayDir, gridT,
                                           hitColor, hitNormal, hitT,
                                           hitRoughness, hitEmission,
                                           hitBrick, hitVoxel, dbg);
#elif defined(VIXEN_COMPOSED_DDA_FALLBACK)
        // W-BRICKMAP Slice 2 round 3: coarse-grid DDA backend, FORMAT_STORED_SDF
        // only (RETARGETED -- round 2 had this inverted; brickGridLookup is only
        // populated for STORED_SDF octrees, see traverseCoarseGridInstanced's
        // header). FORMAT_BINARY falls back to the ESVO path at runtime per-
        // instance -- its brickLookup binding is a 1-byte placeholder.
        bool instHit = (configs[oi].formatId == FORMAT_STORED_SDF)
            ? traverseCoarseGridInstancedSdf(instOriginForTraversal, instDir,
                                           localRayOrigin, localRayDir, gridT,
                                           worldUnitsPerInstUnit,
                                           hitColor, hitNormal, hitT,
                                           hitRoughness, hitEmission,
                                           hitBrick, hitVoxel, dbg)
            : traverseOctreeInstanced(instOriginForTraversal, instDir,
                                           localRayOrigin, localRayDir, gridT,
                                           hitColor, hitNormal, hitT,
                                           hitRoughness, hitEmission,
                                           hitBrick, hitVoxel, dbg);
#else
        g_instanceSdfStepScale = conservativeSdfStepScale;
        bool instHit = traverseOctreeInstanced(instOriginForTraversal, instDir,
                                           localRayOrigin, localRayDir, gridT,
                                           hitColor, hitNormal, hitT,
                                           hitRoughness, hitEmission,
                                           hitBrick, hitVoxel, dbg);
#endif
        bool instWasFarField = g_lastHitWasFarField;  // round-7 blocker-1 probe #3
        uint instFootprintRegime = g_lastFootprintRegime;
        g_lastHitWasFarField = false;  // consume before the next instance's call
#ifdef VIXEN_REGIME3_COMPOSITE
        // Compositing slice part 2: consume+reset the SAME call-boundary-global
        // convention as g_lastHitWasFarField above (residualT's header comment,
        // SceneBindings.glsl). 1.0 (no-op) unless this instance's call was a
        // regime-3 accumulation-walk winner.
        float instResidualT = g_lastRegime3ResidualT;
        g_lastRegime3ResidualT = 1.0;
#endif
        hitT *= worldUnitsPerInstUnit;  // local ray distance -> true world distance
        hitT += proxyOriginOffset; // B2 shifts only stored-instance traversal origin; 0 otherwise
#ifdef VIXEN_B2_PROXY_PREPASS
        if (pc.proxyAabbCount > 0u && g_b2HasCandidates && hitT > tmax) {
            instHit = false;  // proxy union exit is a conservative hard bound
        }
#endif
        if (instHit) sourceMask |= 2u;
#ifdef VIXEN_GPU_TRACE_HOOKS
        instanceIterCount[instIdx] = dbg.iterationCount;  // Inc1 M4b occlusion-reject test hook
#endif

        if (instHit && isCloserHit(hitT, uint(instIdx), bestT, bestInstIdx)) {
            if (instWasFarField) { incrFarFieldWon(); }  // round-7 blocker-1 probe #3
#ifdef VIXEN_REGIME3_COMPOSITE
            if (anyHit) {
                secondT = bestT;
                secondInstIdx = bestInstIdx;
                secondColor = bestColor;
            }
            bestResidualT = instResidualT;
#endif
            bestT           = hitT;
            // Tint by instance colour (multiply LOD-grey or material colour)
            bestColor       = hitColor * inst.color;
            // Preserve the stored-SDF traversal normal in its established shading frame;
            // applying the instance conversion changes the editor's legacy cel bands.
            // Binary hits still need the affine inverse-transpose conversion.
            bestNormal      = configs[oi].formatId == FORMAT_STORED_SDF
                ? hitNormal
                : instanceLocalToWorldNormal(instanceIndex, hitNormal);
            bestRoughness   = hitRoughness;   // Inc3 M3: per-voxel roughness
            bestBrickIndex  = hitBrick;
            bestVoxelIdx    = hitVoxel;
            bestInstIdx     = uint(instIdx);
            // E15-T1 (supersedes the old M11.2 per-instance read): the per-voxel
            // SEM_EMISSION channel now reaches primary shading -- hitEmission carries the winning
            // brick/voxel's own emission (near march: sampleHitShadingChannels reading
            // SEM_EMISSION at the hit grid position; far-field: shadeFromMipSample's
            // mip representative of the same channel), 0.0 for every non-emissive
            // stored body and for FORMAT_BINARY instances (no SEM_EMISSION channel;
            // the dispatch above sets hitEmission = 0.0 explicitly on that branch) --
            // byte-identical to the old per-instance read (always 0.0 for STORED,
            // since providerKind==PROVIDER_STORED never sets an instance emission).
            bestEmission    = hitEmission;
            bestWasFarField = instWasFarField;  // round 9: rides the winner, not a sticky global
            bestFootprintRegime = instFootprintRegime;
            bestPathClass = instWasFarField ? 3u : 2u;
            anyHit          = true;
        }
#ifdef VIXEN_REGIME3_COMPOSITE
        else if (instHit) {
            // Lost isCloserHit against the current best, but still a real hit
            // this frame -- if its (distance, instance id) key precedes the
            // current second, it becomes the new second in this pass. The
            // candidate's own residualT does not gate this: the composite blend
            // only ever consults secondColor when the WINNER (bestResidualT)
            // was a regime-3 partial-coverage hit, so any nearer loser is a
            // valid "what's behind the winner" candidate regardless of its
            // own kind.
            if (isCloserHit(hitT, uint(instIdx), secondT, secondInstIdx)) {
                secondT = hitT;
                secondInstIdx = uint(instIdx);
                secondColor = hitColor * inst.color;
            }
        }
#endif
    }

    hit.color      = bestColor;
    hit.normal     = bestNormal;
    hit.t          = bestT;
    hit.roughness  = bestRoughness;
    hit.brickIndex = bestBrickIndex;
    hit.voxelIdx   = bestVoxelIdx;
    hit.instIdx    = bestInstIdx;
    hit.emission   = bestEmission;
    hit.wasFarField = anyHit && bestWasFarField;
    hit.footprintRegime = bestFootprintRegime;
    hit.sourceMask = sourceMask;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
    hit.materialId = anyHit ? bestMaterialId : 0u;
#endif
#ifdef VIXEN_LEAF_INSTR_COUNTERS
    recordLeafInstrRay(g_leafInstrRaySteps, g_leafInstrBodies, g_leafInstrCandidates, bestPathClass);
#endif
#ifdef VIXEN_REGIME3_COMPOSITE
    hit.residualT   = bestResidualT;
    hit.behindColor = secondColor;
#else
    hit.residualT   = 1.0;
    hit.behindColor = vec3(0.0);
#endif
    return anyHit;
}

// ============================================================================
// TraceWorldShadow - any-hit occlusion test across all body instances
// ============================================================================
// Sampled Lighting Inc1 M2: a cheap "is anything between A and B" trace for
// shadow rays. Reuses TraceWorld's instance loop / AABB-cull / world<->local
// transform skeleton VERBATIM, but stops the moment ANY instance reports an
// occluder within [tmin, tmax] -- no nearest-hit bookkeeping, no normal/color/
// roughness/brick-id extraction, no cross-instance comparison. This is
// strictly cheaper per invocation than TraceWorld: the early-out means an
// occluded shadow ray can terminate after the FIRST instance/traversal that
// proves occlusion, rather than visiting every instance to find the nearest.
//
// "Occluder" uses the exact same notion of solid/hit as TraceWorld: a
// procedural body's traceProceduralBody() sphere-trace hit, or an ESVO
// traverseOctreeInstanced() leaf hit (binary voxel OR stored-SDF leaf,
// whichever traverseOctreeInstanced's internal dispatch selects) -- i.e.
// "occluder" here is exactly "whatever TraceWorld would have accepted as a
// candidate hit," just without keeping the nearest one.
//
// SELF-INTERSECTION BIAS (shadow acne): a shadow ray traced from a surface
// point toward a light will, without care, immediately re-intersect the
// surface it just left (the entry face of the very voxel/triangle it's
// leaving), producing false self-shadowing ("shadow acne"). This function
// does NOT apply any bias itself -- tmin is taken as given and t=0 is a
// valid occluder distance like any other. The CALLER is responsible for
// one of:
//   (a) starting the ray off the surface: origin + normal * eps, with
//       tmin left at (or near) 0, or
//   (b) leaving origin exactly on the surface and instead choosing tmin
//       to skip the first epsilon of the ray (tmin = eps rather than 0).
// Either is sufficient; do not do both (double-biasing wastes tmin budget
// and can clip real nearby occluders). The DirectLighting consumer (M4)
// picks one of these two conventions when it becomes the actual caller.
//
// Returns true the moment a confirmed occluder is found within [tmin, tmax];
// false if every instance was checked and none occluded (ray is lit).
bool isPointLightSourceInstance(uint instanceIndex, BodyInstance inst, vec3 sourcePosition) {
    if (inst.emission <= 0.0) return false;
    vec3 instanceOrigin = instanceLocalToWorldPoint(instanceIndex, vec3(0.0));
    vec3 instanceCenter = instanceLocalToWorldPoint(instanceIndex, vec3(0.5));
    return all(lessThanEqual(abs(instanceOrigin - sourcePosition), vec3(1e-3))) ||
           all(lessThanEqual(abs(instanceCenter - sourcePosition), vec3(1e-3)));
}

#ifdef VIXEN_INSTANCE_LOD_BANDS
// Reject only at the start of a complete range. No reciprocal on parallel
// axes, including signed zero. The legacy marcher can set the exhaustion
// bit before its caller checks the light endpoint. Keep the whole forward
// ray eligible here and leave the exact [tmin,tmax] test unchanged below.
bool shadowRangeMiss(InstanceBand node, vec3 origin, vec3 dir) {
    float tmin = 0.0;
    float tmax = 3.402823e38;
    vec3 lo = vec3(node.shadowMinX, node.shadowMinY, node.shadowMinZ);
    vec3 hi = vec3(node.shadowMaxX, node.shadowMaxY, node.shadowMaxZ);
    if (lo.x > hi.x) return false;
    vec3 lower = lo - origin;
    vec3 upper = hi - origin;
    // Leave slack for cancellation in the sphere discriminant at long range.
    float pad = 0.002 * max(1.0, max(length(lower), length(upper)));
    for (int axis = 0; axis < 3; ++axis) {
        if (dir[axis] == 0.0) {
            if (lower[axis] > pad || upper[axis] < -pad) return true;
        } else {
            float a = (lower[axis] - pad) / dir[axis];
            float b = (upper[axis] + pad) / dir[axis];
            tmin = max(tmin, min(a, b));
            tmax = min(tmax, max(a, b));
        }
    }
    return tmin > tmax;
}
#endif

// footprintBase/footprintPerT: the shadow ray's pixel-cone width at its origin and its
// growth per unit t (world units), for the procedural march's R716 last step. Zero keeps
// the plain bounded march, whose budget exhaustion is counted.
bool TraceWorldShadowImpl(vec3 origin, vec3 dir, float tmin, float tmax,
                          bool skipPointLightSource, vec3 pointLightPosition,
                          float footprintBase, float footprintPerT) {
#ifdef VIXEN_RECIPE_CHUNK_CULL
    recordRecipeChunkRay();
#endif
    vec3 rayOrigin = origin;
    vec3 rayDir    = dir;
    g_lastShadowCompositionRegime = 1u;
    g_lastShadowCompositionSourceMask = 0u;

#ifdef VIXEN_RTQUERY_TRAVERSAL
    // W-RTQUERY Slice A round 3 -- THE HOIST REDESIGN: same hoist as TraceWorld's
    // own closest-hit search above -- ONE rayQuery against the TRUE WORLD ray and
    // [tmin,tmax] covers every FORMAT_STORED_SDF instance's occlusion test before
    // the per-instance loop below runs. See traverseRayQueryWorldAnyHit's header
    // (RayQueryTraversal.glsl) for the t-space contract; tmin/tmax are passed
    // straight through, WORLD-space, no per-instance renderScale division (unlike
    // the loop's own instTmin/instTmax below, which feed the ESVO/DDA de-instanced
    // frame).
    if (traverseRayQueryWorldAnyHit(rayOrigin, normalize(rayDir), tmin, tmax,
                                    skipPointLightSource, pointLightPosition)) {
        return true;
    }
#endif

    // The shadow domain is the entire resident stream, including bodies outside
    // the camera and beyond the primary skip mask. Keep first-blocker order.
    int numInstances = max(pc.instanceCount, 0);
#ifdef VIXEN_INSTANCE_LOD_BANDS
    // A short launch marks row zero even when later nodes are unwritten.
    int leaves = numInstances < 32 ? 0 : 1 + (numInstances - 1) / 4;
    bool canPrune = numInstances > 0 && instanceBands.length() >= numInstances &&
        !(instanceBands[0].shadowMinX == 2.0 && instanceBands[0].shadowMaxX == -1.0) &&
        abs(dot(dir, dir) - 1.0) <= 1e-6 && all(lessThan(abs(origin), vec3(1e15)));
#endif
    for (int instIdx = 0; instIdx < numInstances; ++instIdx) {
#ifdef VIXEN_INSTANCE_LOD_BANDS
        if (canPrune && (instIdx & 3) == 0) {
            if ((instIdx & 63) == 0 &&
                shadowRangeMiss(instanceBands[leaves + instIdx / 64], origin, dir)) {
                instIdx += min(64, numInstances - instIdx) - 1;
                continue;
            }
            if (leaves != 0 && shadowRangeMiss(instanceBands[instIdx / 4], origin, dir)) {
                instIdx += min(4, numInstances - instIdx) - 1;
                continue;
            }
        }
#endif
        BodyInstance inst = bodyInstances[instIdx];
        const uint instanceIndex = uint(instIdx);
        if (skipPointLightSource && isPointLightSourceInstance(instanceIndex, inst, pointLightPosition)) {
            continue;
        }
        const bool axisAlignedUniform = instanceIsAxisAlignedUniformScale(instanceIndex);
        // Match the primary trace's preserved world-space procedural sequences.
        const bool preserveLegacyProcedural = inst.providerKind == PROVIDER_PROCEDURAL &&
            axisAlignedUniform &&
            instanceUniformAxisScale(instanceIndex) == 1.0 &&
            (inst.recipeId < 2u ||
             all(equal(instanceTranslation(instanceIndex), vec3(0.0))));
        const vec3 worldRayDirection = preserveLegacyProcedural ? rayDir : normalize(rayDir);
        vec3 instOrigin = preserveLegacyProcedural
            ? rayOrigin
            : instanceWorldToLocalPoint(instanceIndex, rayOrigin);
        vec3 instRayVector = axisAlignedUniform
            ? worldRayDirection
            : instanceWorldToLocalVector(instanceIndex, worldRayDirection);
        float instRayScale = axisAlignedUniform ? 1.0 : length(instRayVector);
        if (instRayScale <= 1e-20) continue;
        vec3 instDir = axisAlignedUniform ? worldRayDirection : instRayVector / instRayScale;
        float worldUnitsPerInstUnit = axisAlignedUniform
            ? instanceUniformAxisScale(instanceIndex)
            : 1.0 / instRayScale;
        float conservativeSdfStepScale = axisAlignedUniform
            ? 1.0
            : min(instanceMinimumAxisScale(instanceIndex) * instRayScale, 1.0);

#ifdef VIXEN_SHADOW_DBG
        if (g_shadowDbgArm != 0) g_shadowDbgCurInst = instIdx;
#endif

        // --- Procedural provider: analytic SDF sphere-trace (no octree) ---
        // Mirrors TraceWorld's recipeId dispatch (Task 11/12/13): recipeId<2 stays on the
        // legacy analytic path; recipeId>=2 is registry-driven via the uber-shader splice.
        // Any-hit semantics mean no bound-sphere/far-subpixel early-outs are needed here —
        // this is already cheaper than TraceWorld's nearest-hit accumulation.
        if (inst.providerKind == PROVIDER_PROCEDURAL) {
#if defined(VIXEN_RTQUERY_TRAVERSAL) && defined(VIXEN_RECIPE_CHUNK_CULL)
            if (inst.recipeId >= 2u) continue; // the TLAS ray query already owns this recipe
#endif
            // The origin has already been offset by the surface bias. At very
            // large scales, float rounding can leave it just inside this same
            // procedural surface; the SDF marcher then reports that starting
            // sample at t=0. Do not treat the origin itself as an occluder. Applies to
            // the legacy analytic bodies; registry recipes use the any-hit march's
            // start-surface rule instead.
            const float kProceduralShadowTMin = 1e-3;  // world metres
            vec3 pNormal;
            float pT;
            bool pHit = false;

            if (inst.recipeId < 2u) {
                vec3 pParams = vec3(inst.recipeParams[0], inst.recipeParams[1], inst.recipeParams[2]);
                if (preserveLegacyProcedural) {
                    pHit = traceProceduralBody(inst.recipeId, instanceTranslation(instanceIndex),
                                               pParams, rayOrigin, rayDir, 1.0,
                                               footprintBase, footprintPerT,
                                               pNormal, pT);
                } else {
                    pHit = traceProceduralBody(inst.recipeId, vec3(0.0), pParams,
                                               instOrigin, instDir, conservativeSdfStepScale,
                                               footprintBase / worldUnitsPerInstUnit,
                                               footprintPerT, pNormal, pT);
                }
            }
#ifdef VIXEN_UBER_RECIPE_SPLICED
            else {
                const uint fieldRecipe = instanceFieldRecipe(instIdx, inst.recipeId);
                vec3  boundCenter; float boundRadius; float relaxation;
                getRecipeBoundSphere(fieldRecipe, boundCenter, boundRadius, relaxation);
                uint pSteps;
                // Recipe-Parameterization M2 Task 6: same inst.recipeParams[] threading as
                // TraceWorld's primary call site above.
                float uberParams[6] = float[6](
                    inst.recipeParams[0], inst.recipeParams[1], inst.recipeParams[2],
                    inst.recipeParams[3], inst.recipeParams[4], inst.recipeParams[5]);
                // Any-hit (R892 B6): the occlusion answer reads only pT. The any-hit march
                // steps out of the surface the ray starts on before it certifies a hit, so
                // a registry recipe needs no world-distance self-hit guard (R892.8): the
                // 1 mm guard below also rejected real occluders that close, such as the wall
                // of an embossed glyph beside the shaded plaque pixel, which read as isolated
                // lit pixels inside its cast shadow.
                pHit = traceRecipeChunks(fieldRecipe, boundCenter, boundRadius, relaxation,
                                         instOrigin, instDir, conservativeSdfStepScale,
                                         VIXEN_QUERY_RAY_SIZE_COEF, uberParams,
                                         tmin / worldUnitsPerInstUnit,
                                         tmax / worldUnitsPerInstUnit, true, pNormal, pT, pSteps);
            }
#endif

            if (pHit && !preserveLegacyProcedural) {
                pT *= worldUnitsPerInstUnit;
            }
            // A registry recipe's any-hit march already excludes its start surface; the
            // legacy analytic bodies still apply the guard to the hit.
            const float pTMin = inst.recipeId < 2u ? max(tmin, kProceduralShadowTMin) : tmin;
            if (pHit && pT >= pTMin && pT <= tmax) {
#ifdef VIXEN_COMPOSITION_COUNTERS
                g_lastShadowCompositionSourceMask |= 1u;
#endif
#ifdef VIXEN_SHADOW_DBG
                if (g_shadowDbgArm != 0) { g_shadowDbgInst = instIdx; g_shadowDbgSHitGrid = pT; g_shadowDbgLeafKind = 2; }
#endif
                return true;  // any-hit: no need to keep looking
            }
            continue;  // procedural body fully handled; skip the ESVO path
        }

        uint oi = inst.octreeIndex;  // index into runtime-sized configs[] SSBO (I3.2)

        // Set globals used by fetchESVONode (via g_esvoNodeBase in ESVOTraversal.glsl)
        // and by marchBrickInstanced (via g_brickArrayBase below). Same contract as
        // TraceWorld -- see that function's identical block for the full rationale.
        g_octreeIdx      = int(oi);
        g_mipSampleLevel = 0u;
        g_esvoNodeBase   = configs[oi].nodeArrayBase;
        g_brickArrayBase = configs[oi].brickArrayBase;

        // World -> instance-local ray transform (identical to TraceWorld; see
        // that function's block comment for the full derivation). ORIGIN is
        // de-instanced (÷renderScale); DIRECTION is UNIT (M5b root-cause fix,
        // 2026-07-17 — a non-unit rayDir/renderScale makes the ESVO state.t_min
        // renderScale× larger than tEntryWorld, mixing units in the hitT sum and
        // placing the occluder renderScale× too far; occlusion at renderScale≠1
        // was consequently wrong). hitT *= renderScale below converts the
        // shrunk-frame distance to true world. No-op for renderScale==1.
        // Quick AABB cull in the base octree's [0,1]^3 grid, before paying for
        // full ESVO descent. Tight-bounds fast-reject, same as TraceWorld's identical
        // block (see there for the full derivation).
        vec3 localRayOrigin = (configs[oi].worldToLocal * vec4(instOrigin, 1.0)).xyz;
        vec3 localRayDir    = mat3(configs[oi].worldToLocal) * instDir;
        vec3 traceBoundsMin, traceBoundsMax;
        getOctreeTraceBounds(oi, traceBoundsMin, traceBoundsMax);
        vec2 tightRejectT = rayAABBIntersection(localRayOrigin, localRayDir, traceBoundsMin, traceBoundsMax);
        if (tightRejectT.y < 0.0 || tightRejectT.x > tightRejectT.y) {
            continue;  // ray misses this instance's allocated-brick AABB entirely
        }
        vec2 gridT = rayAABBIntersection(localRayOrigin, localRayDir, vec3(0.0), vec3(1.0));
        if (gridT.y < 0.0) {
            continue;  // ray misses this instance's AABB entirely
        }

#ifdef VIXEN_COMPOSITION_COUNTERS
        uint instCompositionRegime = 1u;
        // E6-T1: routed through the shared classifyCellFootprintRegime (SceneBindings.glsl)
        // instead of the former inline duplicate. Same formula, same inputs.
        float compositionDirLen = length(localRayDir);
        int compositionBpa = configs[oi].bricksPerAxis;
        if (compositionDirLen >= 1e-12 && compositionBpa > 0) {
            float compositionWorldDist =
                0.5 * (max(gridT.x, 0.0) + gridT.y) * worldUnitsPerInstUnit;
            float compositionCellWorldSize =
                ((1.0 / float(compositionBpa)) / compositionDirLen) * worldUnitsPerInstUnit;
            instCompositionRegime = classifyCellFootprintRegime(
                compositionWorldDist, compositionCellWorldSize, VIXEN_QUERY_RAY_SIZE_COEF, pc.raySizeBias, pc.cosmicK);
        }
        // Slice 0 counts destination wave ENTRIES, not only occluders. Reaching
        // this AABB means the materialized evaluator participated in the entry;
        // preserve the most accumulative destination regime across candidates.
        g_lastShadowCompositionRegime =
            max(g_lastShadowCompositionRegime, instCompositionRegime);
        g_lastShadowCompositionSourceMask |= 2u;
#endif

#ifdef VIXEN_RTQUERY_TRAVERSAL
        // Round-3 hoist redesign: this instance's FORMAT_STORED_SDF geometry was
        // already occlusion-tested by the single traverseRayQueryWorldAnyHit call
        // above the loop -- see TraceWorld's identical skip for the full rationale.
        if (configs[oi].formatId == FORMAT_STORED_SDF) {
            continue;
        }
#endif

        // Baked-Perf M4 Task 4.2 (audit C1/C2 / Top #7): instance reject at entry-t > tmax --
        // this instance's AABB entry point cannot possibly hold an occluder within [tmin,tmax]
        // if the entry itself is already farther than tmax (the light). Same world-space
        // entry-distance reprojection TraceWorld's own entryTWorld reject uses (that function's
        // identical block has the full derivation); skipped when the ray already starts inside
        // this instance's AABB (gridT.x < 0.0), matching TraceWorld's own skip condition there.
        if (gridT.x >= 0.0) {
            vec3 entryPointLocal = localRayOrigin + localRayDir * (gridT.x + EPSILON);
            vec3 entryPointWorldInstSpace =
                (configs[oi].localToWorld * vec4(entryPointLocal, 1.0)).xyz;
            float entryTWorld = length(entryPointWorldInstSpace - instOrigin) * worldUnitsPerInstUnit;
            if (entryTWorld > tmax) {
                continue;  // no occluder in this instance can be nearer than the light itself
            }
        }

        // Any-hit occlusion march (Task 4.2): no gradient/color/roughness payload, no
        // DebugRaySample threading (TraceWorldShadow has no pixel/dbg concept to snapshot --
        // see traverseOctreeInstancedAnyHit's own header). tmin/tmax are converted into the
        // SAME de-instanced (÷renderScale) shrunk frame traverseOctreeInstanced's hitT lives
        // in before its own `*= worldUnitsPerInstUnit` conversion below -- i.e. divide, not
        // multiply, the world-space [tmin,tmax] by renderScale to match.
        float instTmin = tmin / worldUnitsPerInstUnit;
        float instTmax = tmax / worldUnitsPerInstUnit;
#ifdef VIXEN_RTQUERY_TRAVERSAL
        // W-RTQUERY Slice A round 3 -- THE HOIST REDESIGN: FORMAT_STORED_SDF
        // instances never reach this call site anymore (skipped above, covered by
        // the hoisted traverseRayQueryWorldAnyHit search before the loop) -- only
        // FORMAT_BINARY instances land here.
        bool instHit = traverseOctreeInstancedAnyHit(instOrigin, instDir,
                                           localRayOrigin, localRayDir, gridT,
                                           instTmin, instTmax);
#elif defined(VIXEN_COMPOSED_DDA_FALLBACK)
        // Round 3: retargeted to FORMAT_STORED_SDF -- see the closest-hit call site above.
        g_instanceSdfStepScale = conservativeSdfStepScale;
        bool instHit = (configs[oi].formatId == FORMAT_STORED_SDF)
            ? traverseCoarseGridInstancedSdfAnyHit(instOrigin, instDir,
                                           localRayOrigin, localRayDir, gridT,
                                           instTmin, instTmax)
            : traverseOctreeInstancedAnyHit(instOrigin, instDir,
                                           localRayOrigin, localRayDir, gridT,
                                           instTmin, instTmax);
#else
        g_instanceSdfStepScale = conservativeSdfStepScale;
        bool instHit = traverseOctreeInstancedAnyHit(instOrigin, instDir,
                                           localRayOrigin, localRayDir, gridT,
                                           instTmin, instTmax);
#endif

        if (instHit) {
#ifdef VIXEN_SHADOW_DBG
            if (g_shadowDbgArm != 0) { g_shadowDbgInst = instIdx; }
#endif
            return true;  // any-hit: confirmed occluder, stop immediately (already tmin/tmax-checked inside)
        }
    }

    return false;  // no occluder found in [tmin, tmax] across any instance -- lit
}

bool TraceWorldShadow(vec3 origin, vec3 dir, float tmin, float tmax) {
    return TraceWorldShadowImpl(origin, dir, tmin, tmax, false, vec3(0.0), 0.0, 0.0);
}

bool TraceWorldShadowToPoint(vec3 origin, vec3 dir, float tmin, float tmax,
                             vec3 pointLightPosition) {
    return TraceWorldShadowImpl(origin, dir, tmin, tmax, true, pointLightPosition, 0.0, 0.0);
}

// R716: shadow rays from a shaded camera pixel carry that pixel's cone (see ShadowVisibilityWave).
bool TraceWorldShadow(vec3 origin, vec3 dir, float tmin, float tmax,
                      float footprintBase, float footprintPerT) {
    return TraceWorldShadowImpl(origin, dir, tmin, tmax, false, vec3(0.0),
                                footprintBase, footprintPerT);
}

bool TraceWorldShadowToPoint(vec3 origin, vec3 dir, float tmin, float tmax,
                             vec3 pointLightPosition, float footprintBase, float footprintPerT) {
    return TraceWorldShadowImpl(origin, dir, tmin, tmax, true, pointLightPosition,
                                footprintBase, footprintPerT);
}

#endif // TRACEWORLD_GLSL
