#include "RayFootprint.glsl"
// ============================================================================
// SceneBindings.glsl - Shared scene bindings + traversal machinery
// ============================================================================
// Sampled Lighting Inc3 M1 (KI-018): extracted VERBATIM from BodyInstanceRayMarch.comp
// so both the march pass and the new DirectLighting.comp pass declare the SAME
// scene SSBOs/globals/traversal functions from ONE source instead of two
// hand-synced copies. TraceWorldShadow (TraceWorld.glsl, included at the end of
// this file) needs the FULL traversal machinery -- bodyInstances, the concatenated
// esvoNodes/brickData/materials/channelPool/brickLookup/mipPool/tierRefTable
// buffers, the g_octreeIdx/g_brickArrayBase globals, the octreeConfig macro, and
// every traversal helper down to traverseOctreeInstanced -- to cast a shadow ray
// against the same scene the march traversed. Byte-for-byte identical to the
// pre-extraction inline block; this is a pure move, not a rewrite (mirrors
// TraceWorld.glsl's own M1 "pure extraction" precedent).
//
// NOT included here (stay per-shader, differ by consumer):
//   - binding 0 (outputImage) / binding 9 (idOutputImage) -- march writes both;
//     DirectLighting.comp writes its own outputImage (same view) and does not
//     touch idOutputImage at all (the march already owns that write).
//   - bindings 16-21 (LightingConfig/HitRecord/ShadowConfig/AccumulationConfig/
//     historyImage/PrevCameraConfig) -- each shader declares only the ones it
//     actually reads/writes.
//
// Must be #included after SVOTypes.glsl/Materials.glsl/VoxelChannelFormat.glsl
// and the local_size_x/y/z layout qualifier (identical to the pre-extraction
// include order in BodyInstanceRayMarch.comp).
// ============================================================================


#include "SVOTypes.glsl"
#include "Materials.glsl"
#include "VoxelChannelFormat.glsl"   // Inc3 M3: SEM_* and FK_* defines
// Concatenated ESVO node descriptors for ALL octrees (≤3), with per-octree
// nodeArrayBase offsets stored in configs[i].nodeArrayBase.
layout(std430, binding = VXB_ESVOBuffer) readonly buffer ESVOBuffer {
    uvec2 esvoNodes[];
};

// Concatenated brick voxel data for ALL octrees; per-octree brickArrayBase
// stored in configs[i].brickArrayBase.
layout(std430, binding = VXB_BrickBuffer) readonly buffer BrickBuffer {
    uint brickData[];
};

layout(std430, binding = VXB_MaterialBuffer) readonly buffer MaterialBuffer {
    Material materials[];
};

// ============================================================================
// STORED-SDF BUFFERS (Inc2 M3 — bindings 11 and 12)
// ============================================================================
// Bound as placeholders (1-byte SSBOs) for binary/Procedural bodies. The shader
// only accesses these when OctreeConfig.formatId == FORMAT_STORED_SDF (1u).
// Inc3 M3: binding 11 renamed sdfData → channelPool (generic multi-channel SoA pool).
layout(std430, binding = VXB_ChannelPoolBuffer) readonly buffer ChannelPoolBuffer { float channelPool[]; };
layout(std430, binding = VXB_BrickLookupBuffer) readonly buffer BrickLookupBuffer { uint  brickLookup[]; };

// ============================================================================
// SPARSE-MIP ESVO LOD BUFFERS (Inc1 M3 — binding 13)
// ============================================================================
// Per-level filtered value sample, one per octree node, one lane per live
// channel — mipPool[mipPoolBase + nodeIdx*channelCount + channelIdx] packs
// a MipSample (2 floats: value, coverage). Bound as a 1-byte placeholder
// when a tree was never mip-baked (concatenated_.mipPool empty); the shader
// only reads it when a leaf's brick is not resident (Task 7) or the LOD
// cutoff says stop (Task 8) — dead code otherwise.
layout(std430, binding = VXB_MipPoolBuffer) readonly buffer MipPoolBuffer { float mipPool[]; };

// ============================================================================
// PER-INSTANCE ITERATION DEBUG BUFFER (Inc1 M4b — binding 14)
// ============================================================================
// One uint per instance slot: the traversal iteration count that instance's
// traverseOctreeInstanced call performed for the CURRENT pixel's ray, written
// unconditionally each instance-loop iteration (last writer wins across the
// dispatch — only meaningful for a single-pixel dispatch, which is exactly
// what the occlusion-reject unit test uses). Bound as a 1-byte placeholder in
// production; the write is a single non-atomic store, negligible next to the
// traversal it instruments.
//
// Baked-perf-pipeline M2 (audit D1, Task 2.2): the 7 instanceIterCount[] stores
// in TraceWorld.glsl are UB when this buffer is bound as the 1-byte production
// placeholder (robustBufferAccess is NOT enabled — see VulkanDevice's feature
// setup) — the store address depends on instIdx, which can exceed byte 0. Gated
// on VIXEN_GPU_TRACE_HOOKS (same define as TraceRecording.glsl/
// snapshotTraversalState): the default-off path contains zero stores into this
// buffer. Tests that read instanceIterCount back (test_body_instance_occlusion_
// reject.cpp, test_tier_crossing_lod_residency.cpp) compile BodyInstanceRayMarch.comp
// with VIXEN_GPU_TRACE_HOOKS defined (see body_instance_raymarch_spv's glslc -D flag)
// and bind the buffer at its real size, so the UB case never arises in either
// configuration.
//
// Semantic-wiring S2 (2026-08-03): the DECLARATION now shares the same gate as
// the stores. The old unconditional-declaration defense ("the reflected
// interface never changes shape, unlike ENABLE_SHADER_COUNTERS' binding-8
// removal") predates the feature-tagged merged SDI: binding 14 is now a
// DECLARED feature member (FEATURES = {VIXEN_GPU_TRACE_HOOKS} in
// generated/sdi/merged/*, checked by ctest sdi_merged_drift_check), so the
// wiring layer sees exactly the members each compiled variant has — a
// feature-shaped interface is the CONTRACT now, not a drift hazard. Default
// builds drop the 1-byte placeholder binding (and its UB guard) entirely.
#ifdef VIXEN_GPU_TRACE_HOOKS
layout(std430, binding = VXB_InstanceIterDebugBuffer) writeonly buffer InstanceIterDebugBuffer { uint instanceIterCount[]; };
#endif

// ============================================================================
// TIER-CROSSING REFERENCE TABLE (Tiered-ESVO Inc2 M3 — binding 15)
// ============================================================================
// One TierRef per registered tier-crossing leaf, concatenated across all
// resident octrees in the SAME order ConcatenatedOctrees::tierRefTable is
// built CPU-side (ShellOctreeGpu.h) — mirrors mipPool's per-octree-base +
// concatenated-buffer convention exactly. A farBit==1 leaf's contourPointer
// (getTierRefIndex above) is an index into the CURRENT octree's own slice,
// offset by configs[g_octreeIdx].tierRefTableBase — NOT a global index.
// Layout must be byte-for-byte identical to Vixen::SVO::TierRef (TierRef.h):
// childOctreeIndex(uint,@0), childOriginLocal(float[3],@4), childScale(float,@16),
// 20 bytes/element, no hidden padding (std430 does not pad a scalar array).
// Bound as a 1-byte placeholder when no tree in the scene has any
// tier-crossing leaves (concatenated_.tierRefTable empty) — the shader only
// reads it after confirming farBit==1 on an actual leaf hit, and bounds-checks
// against tierRefTable.length() below, exactly like MipPoolBuffer above.
struct TierRef {
    uint  childOctreeIndex;
    float childOriginLocal[3];
    float childScale;
};
layout(std430, binding = VXB_TierRefTableBuffer) readonly buffer TierRefTableBuffer { TierRef tierRefTable[]; };

// PER-INSTANCE CAMERA-VISIBILITY MASK (B1 — binding 35)
//
// The fixed binding is retained for B1's primary-march occlusion cull. Six words
// cover the 192-instance cap; B1 writes the camera region at words [6..11].
// Camera visibility is legal for the primary march, but never filters shadow rays.
layout(std430, binding = VXB_InstanceSkipMaskBuffer) readonly buffer InstanceSkipMaskBuffer { uint skipMask[]; };

const uint kInstanceMaskWordCount = 6u;
const uint kCameraVisibilityMaskWordBase = kInstanceMaskWordCount;

bool isInstanceSkippedInRegion(int instIdx, uint wordBase) {
    uint wordIdx = wordBase + (uint(instIdx) >> 5u);
    if (wordIdx >= skipMask.length()) return false;
    uint bitIdx = uint(instIdx) & 31u;
    return (skipMask[wordIdx] & (1u << bitIdx)) != 0u;
}

bool isInstanceCameraVisibilitySkipped(int instIdx) {
    return isInstanceSkippedInRegion(instIdx, kCameraVisibilityMaskWordBase);
}

bool isInstanceSkippedForPrimary(int instIdx) {
    return isInstanceCameraVisibilitySkipped(instIdx);
}

// E11-T1: per-8x8-tile policy word (VIXEN_POLICY_STENCIL_TILES; requires
// VIXEN_POLICY_STENCIL). One uint per BodyInstanceRayMarch workgroup — a
// workgroup IS an 8x8 tile (local_size_x=8, local_size_y=8), so no separate
// reduction dispatch exists; the march reduces in workgroup-shared memory
// and writes one word here per dispatch. Layout mirrors the per-pixel byte
// (SceneBindings.glsl's packPolicyStencilByte): bits 0-2 = OR of every
// present pixel's regime bit (bit (regime-1) set iff that regime occurs
// anywhere in the tile: bit0=Surface, bit1=MipHit, bit2=Cosmic), bit 3 =
// VIRTUAL source present anywhere in the tile, bit 4 = MATERIALIZED source
// present anywhere in the tile, bits 5-7 reserved. ShadowVisibilityWave
// reads this to skip evaluator work for a source axis provably absent
// tile-wide (a tile with bit 3 clear has NO virtual-sourced pixel, so any
// per-pixel logic gated purely on "this pixel came from a virtual source"
// is a no-op for the whole tile).
//
// Binding number 41 (not the next free number in THIS file's own local
// sequence): 37-39 are already taken by other SceneBindings.glsl-adjacent
// shaders (SpatialReuseShade.comp/ProbeGather.comp/ShadowRayTrace.comp each
// declare their OWN binding 37; VIXEN_POLICY_STENCIL_TILES rides
// lightingShaderFeatures, so it reaches every lighting shader's compiled
// variant as an inert #define even where unused) and 40 is
// RayQueryTraversal.glsl's rtQueryTlas. Confirmed via grep across every
// shaders/*.comp + every SceneBindings.glsl includer's transitive includes:
// 41 is free everywhere as of this milestone.
#ifdef VIXEN_POLICY_STENCIL_TILES
// tileWords[0] is a HEADER cell, not a tile: (imgWidthPx << 16) | imgHeightPx,
// written once per dispatch by workgroup (0,0)'s local-index-0 lane (the
// march has imageSize(outputImage) in scope; ShadowVisibilityWave does NOT --
// its 1D dispatch over hitRecords.length() deliberately carries no width/
// height push field (see this shader's own header comment: "no request
// buffer... no extent plumbing"), so threading a new push field through the
// shared 96-byte PushConstants block in SceneCommon.glsl -- consumed by
// every OTHER lighting shader too -- would be a much larger blast radius
// than reusing this buffer's own slot 0 as a self-describing header).
// tileWords[1] is a SECOND header cell: the wave's own skipped-tile-pixel
// counter (atomicAdd'd once per skipped invocation), reusing this buffer
// instead of growing RayTraceBuffer's fixed TraceBufferHeader ABI (DebugRaySample.h)
// for one debug counter. Reset each dispatch by the SAME lane that writes
// the width/height header (workgroup (0,0)'s local-index-0), so it reads as
// "skips this frame" every readback, not a lifetime total.
// Real tile data occupies tileWords[2 .. 2+tileGridW*tileGridH). The wave
// reads the header once (any lane; std430 same-buffer RAW is safe within one
// dispatch's happens-before ordering here because the march pass fully
// completes, with its own pipeline barrier, before the wave pass begins --
// same march-writes-then-wave-reads ordering HitRecordBuffer itself relies
// on) to recover width, then converts its linear pixel slot to a tile index.
layout(std430, binding = VXB_PolicyStencilTileBuffer) buffer PolicyStencilTileBuffer { uint tileWords[]; };

// Tile grid width in tiles, matching BuildRenderGraph.cpp's
// kPolicyStencilMaxTilesPerAxis (the buffer's fixed allocation, NOT the
// live dispatch extent) -- the march clamps its own write to this bound
// (see BodyInstanceRayMarch.comp). Both writer and reader must derive the
// SAME stride for tileWords[2..], so this is the one shared authority for it.
const uint kPolicyStencilTileGridDim = 63u;

uint policyStencilTileIndex(uint pixelX, uint pixelY) {
    return 2u + (pixelY >> 3u) * kPolicyStencilTileGridDim + (pixelX >> 3u);
}

void incrPolicyStencilTileSkip() {
    atomicAdd(tileWords[1], 1u);
}
#endif


#define FORMAT_BINARY     0u
#define FORMAT_STORED_SDF 1u

// TRACE-PLUMBING NOTE (S3 hazard observer, 2026-08-04): this declaration is
// deliberately UNCONDITIONAL and plain-`buffer` even though its only writers
// live in TraceRecording.glsl's VIXEN_GPU_TRACE_HOOKS blocks — the graph
// wiring must be variant-independent (the same bound buffer serves plain and
// trace-compiled shaders; the define decides whether writes exist). Qualifier-
// based access reflection therefore reads RW here in every variant, which the
// S3 hazard census would misread as an all-pairs cross-stage writer; the
// census excludes it by explicit annotation instead (see the lighting census
// sites in BuildRenderGraph.cpp).
layout(std430, binding = VXB_RayTraceBuffer) buffer RayTraceBuffer {
    uint traceWriteIndex;
    uint traceCapacity;
    // W-COMPOSED round-3 far-field-cutoff counter (mirrors C++
    // TraceBufferHeader::farFieldCount, DebugRaySample.h). Shader writes are
    // enabled with VIXEN_COMPOSITION_COUNTERS; when enabled, the CPU-side
    // Reset() (RayTraceBuffer.cpp) deliberately leaves it untouched so it
    // accumulates for the whole boot.
    uint farFieldCount;
    // Round-5 far-field diagnostics (validator-mandated): candidates REACHING the
    // gate test, vs farFieldCount above which only counts firings that PASS it.
    // Bumped immediately before each far-field if-test (RayQueryTraversal.glsl,
    // SceneBindings.glsl's traverseCoarseGridInstancedSdf) -- distinguishes "the
    // candidate loop yields nothing" from "the gate expression rejects everything"
    // per the round-5 interpretation tree. Same composition-counter gate and
    // never-reset discipline as farFieldCount; repurposes the former _padding1
    // tail slot so TraceBufferHeader stays 16 B (DebugRaySample.h).
    uint farFieldCandidates;
    // Round-6 DDA-threshold-degeneracy probe (blocker 1): min/max of BOTH
    // gate operands, bit-encoded via floatBitsToUint (values are always
    // non-negative distances -- raw bit order == float order, no sign trick
    // needed) and combined with atomicMin/atomicMax. lhs = the projected
    // footprint (worldDistToCell*raySizeCoef+raySizeBias); rhs = the actual
    // cell size (cellWorldSize). Never reset -- accumulates for the boot.
    uint farFieldLhsMinBits;
    uint farFieldLhsMaxBits;
    uint farFieldRhsMinBits;
    uint farFieldRhsMaxBits;
    // Round-6 blocker-2 localization probe: raw TLAS candidate-loop entries
    // (RayQueryTraversal.glsl's traverseRayQueryWorld, FIRST statement inside
    // while(rayQueryProceedEXT) -- before the AABB-type continue), separate
    // from farFieldCandidates above (which counts candidates reaching the
    // far-field GATE specifically, several continues later). Never reset.
    uint rtLoopEntries;
    // cx-leafinstr2: capture-only log2 histograms and path census. Keep this
    // field order identical to DebugRaySample.h::TraceBufferHeader.
    uint leafInstrStepsLog2[16];
    uint leafInstrBodiesLog2[16];
    uint leafInstrCandidatesLog2[16];
    uint leafInstrPathClass[4];
    uint leafInstrBrickStepsLog2[16];
    // Round-7 blocker-1 probe: does descendToNodeOrdinal+shadeFromMipSample
    // actually resolve a shaded mip sample, or fall through to the
    // vec3(0.5)/-farDirN placeholder? Bumped immediately after that check in
    // both far-field twins (mirrors incrFarFieldCandidates' call-site
    // discipline). Discriminates hypothesis (a) from (b)/(c) -- see
    // farFieldMipSuccess/Fail in DebugRaySample.h's TraceBufferHeader. Never
    // reset.
    uint farFieldMipSuccess;
    uint farFieldMipFail;
    // Round-7 blocker-1 probe #2: how many times the M5/M5b tight-bounds
    // far-hit-rejection guard (BodyInstanceRayMarch.comp, "anyHit = false"
    // near the getOctreeTraceBounds check) actually discards a hit. If this
    // tracks farFieldCount closely, the far-field's own hitWorldPos is
    // routinely landing outside the winning instance's tight trace bounds --
    // the mechanism losing the visible result downstream of a successful mip
    // resolve. Never reset.
    uint farFieldRejectedByBounds;
    // Round-7 blocker-1 probe #3: how many far-field firings (g_lastHitWasFarField)
    // actually WIN TraceWorld's isCloserHit competition against every other
    // instance/candidate for the SAME pixel, i.e. become the pixel's final
    // bestInstIdx. Bumped in TraceWorld.glsl right after each call site's own
    // isCloserHit branch. If this stays near 0 while farFieldCount is huge, the
    // far-field firing is real but never SURVIVES to be the pixel's winning
    // hit -- a closer ordinary hit (same or another instance) always beats it,
    // confirming hypothesis (b). Never reset.
    uint farFieldWon;
    // Round 9: the per-pixel TERMINAL far-field count -- how many pixels'
    // FINAL rendered HitRecord (post far-hit-rejection, post cross-instance
    // isCloserHit resolution) actually carries HITRECORD_FLAG_FAR_FIELD.
    // farFieldWon (above) counts per-instance-loop local wins; this counts
    // survivors of the WHOLE pixel, i.e. what a screenshot could show.
    // Bumped once in BodyInstanceRayMarch.comp right after rec.flags is
    // finalized (after the far-hit-rejection block, so a rejected far-field
    // hit is correctly NOT counted). Never reset.
    uint farFieldTerminal;
    // Batch 10: splits MipFallback.glsl's shadeFromMipSample colorSample.y>0.0
    // branch (see its comment) -- farFieldMipSuccess above proves ONLY that
    // shadeFromMipSample returned true (both the resolved-color arm AND the
    // vec3(0.5) grey-fallback arm return true; only SDF-coverage-missing
    // returns false). These two counters discriminate "a real SEM_COLOR mip
    // sample was resolved" from "fell through to the flat grey placeholder".
    // Never reset. Grows the header by one 16 B block (80 B total) since
    // round-7's single-uint _padRound7B tail had no free slot.
    uint farFieldColorResolved;
    uint farFieldColorFallback;
    // Round 13 probe: splits farFieldMipFail into "descendToNodeOrdinal never
    // reached the brick level" vs "reached it but shadeFromMipSample found no
    // coverage" -- see DebugRaySample.h's TraceBufferHeader for the full
    // rationale. Never reset.
    uint farFieldDescentFail;
    // Round 13 probe #2: min/max of the LEVEL descendToNodeOrdinal was at when
    // it returned false (childExists/farBit/internal-node-at-brick guards),
    // bit-packed as (depth - level) so a level-0 (brick-adjacent) failure
    // reads as a LARGE "hops taken" value and a root-adjacent failure reads
    // small -- lets a single min/max pair localize where in the descent every
    // failure clusters. Never reset.
    uint farFieldDescentFailLevelMin;
    uint farFieldDescentFailLevelMax;
    // (no _padRound10 remainder -- these two fields exactly consumed the
    // slack; struct stays 80 B, matches C++ TraceBufferHeader's alignas(16).)
    // Round 11 (dispatch attribution): see DebugRaySample.h's TraceBufferHeader
    // for the full rationale. index 0 = primary march (BodyInstanceRayMarch.comp),
    // index 1 = probe gather (ProbeGather.comp) -- the ONLY two callers of
    // TraceWorld, itself the ONLY far-field-carrying call path on either
    // backend. Never reset.
    uint farFieldCandidatesByTag[2];
    uint farFieldCountByTag[2];
    uint farFieldColorResolvedByTag[2];
    uint farFieldColorFallbackByTag[2];
    // Round 11 STEP 2: primary-march-only pixel decode ring, see
    // DebugRaySample.h's TraceBufferHeader for layout. Packed (x<<16)|y.
    uint farFieldTerminalPixelWriteCount;
    // Round 17 probe: repurposes _padRound11Pixels[3] (see DebugRaySample.h's
    // TraceBufferHeader for the full rationale) -- octree-3-only candidate-loop
    // breakdown for traverseRayQueryWorld.
    uint rtLoopEntriesOct3;
    uint farFieldGateRejectOct3;
    uint farFieldCandidatesOct3;
    uint farFieldTerminalPixels[32];
    // Batch-24 FARGEN funnel: rect-scoped generation counters (must mirror
    // DebugRaySample.h's TraceBufferHeader field order exactly -- this SSBO
    // layout and the C++ struct read the SAME buffer).
    uint rectRays;
    uint rectCellEntries;
    uint rectGateCross;
    uint _padRound24;
    // Batch-25 JOB 2: 8-bucket histogram of FarFieldGateLhs, rect-scoped
    // (isFarGenRectPixel), edges around the 0.9375 gate threshold:
    // <0.25,<0.5,<0.75,<0.9375,<1.25,<2,<4,>=4. Never reset.
    uint rectLhsHistogram[8];
    // Batch-27 JOB 2: ESVO's OWN cutoff criterion (traverseOctreeInstancedOnce
    // ~SceneBindings.glsl:1497-1498, "tv_max*coef+bias >= scale_exp2"), logged
    // side-by-side with the far-field gate above for the SAME rect pixels, same
    // boot. tv_max/scale_exp2 are LOCAL/NORMALIZED octree-space quantities (no
    // world scale applied) -- contrast with worldDistToCell/cellWorldSize above,
    // which are already world-space. Min/max as float bits (recordFarFieldGateOperands'
    // convention: both operands non-negative, ordering-preserving). Histogram uses
    // the SAME 8 edges as rectLhsHistogram so the two populations are directly
    // comparable. Crossing level = state.scale, recorded at EVERY evaluation of the
    // test (not just crossings) so min/max bracket the full range of depths the
    // test runs at for rect rays. Never reset.
    uint esvoLhsMinBits;
    uint esvoLhsMaxBits;
    uint esvoRhsMinBits;
    uint esvoRhsMaxBits;
    uint esvoLhsHistogram[8];
    uint esvoCrossLevelMin;
    uint esvoCrossLevelMax;
    uint _padBatch27[2];  // keeps the struct 16 B-aligned (alignas(16) TraceBufferHeader)
    // Batch-29 JOB 3 (deep-field mip-accessor policy, regime-2 level ladder):
    // rect-agnostic (whole-frame) 8-bucket histogram of the LEVEL
    // mipPolicyLevel (SVOTypes.glsl) resolves to at every descendToNodeOrdinal
    // call, VIXEN_MIP_POLICY only. Buckets 0-6 = levels 0..6 above brick,
    // bucket 7 = level>=7 (deep/coarse tail). Lets a gate see the ladder
    // actually in use (single-brick-rung shipped behavior would show 100% in
    // bucket 0/1; a working ladder should spread across buckets as far
    // clusters resolve coarser). Never reset (same discipline as the rest of
    // this family).
    uint policyLevelHistogram[8];
    // Batch-29 JOB 4: rect-scoped attribution for ESVO's shadeFromMipSample
    // arms (SceneBindings.glsl) -- the batch-28b validator's ask ("make
    // attribution measured"). Indices match the arm order documented at each
    // recordEsvoMipArm call site. Batch-30 stream B adds index 5 (policy-level
    // arm, VIXEN_MIP_POLICY only) so the gate can see the streaming-grace(1)
    // -> policy(5) arm shift the deep-field mip-policy design doc calls for.
    uint esvoMipArmHits[6];
    uint _padBatch29[2];  // keeps the struct 16 B-aligned (alignas(16) TraceBufferHeader)
    // Batch-32 JOB 1: level-sensitive far-field counter -- min/max/sum/count
    // of the LEVEL that actually fed a shaded far pixel, recorded at the mip-
    // sample call site (both far-field twins), so a level-selection change
    // CAN move this even when the population counters around the policy
    // branch (FarField*/Esvo*/Rect*) can't. Must mirror
    // DebugRaySample.h's field order exactly. Never reset.
    uint farFieldSampledLevelMin;
    uint farFieldSampledLevelMax;
    uint farFieldSampledLevelSum;
    uint farFieldSampledLevelCount;
    // Batch-33 JOB 2: [FarFieldSampleIntensity] -- see DebugRaySample.h's
    // mirror of this struct for the full rationale. Fixed-point sum (not
    // float-bits) because GLSL has no portable atomic float add here.
    uint farFieldSampleIntensityMinBits;
    uint farFieldSampleIntensityMaxBits;
    uint farFieldSampleIntensityFixedSum;
    uint _padBatch33;
    // Batch-35: [PolicyEntryDispatch] -- proves the entry-point inversion
    // (deep-field-mip-policy design doc's "DDA is the exception" ruling)
    // actually happened. Recorded once per instance ray at the DDA's
    // traverseCoarseGridInstancedSdf entry (VIXEN_MIP_POLICY only, before
    // the per-cell march loop): mip = the entry-footprint test picked the
    // mip path directly (no march at all), march = footprint still in the
    // detail regime, falls through to the exact per-cell march unchanged.
    // Plain accumulators, zero-init correct, never reset.
    uint policyEntryDispatchMip;
    uint policyEntryDispatchMarch;
    // BATCH 38: the entry-dispatch gate's OWN LHS probe. Batch 37 proved the
    // existing recordFarFieldGateOperands is BLIND to the entry decision (its two
    // call sites are the mid-march safety net + the RT twin; it fired 7,200x while
    // the entry path ran 409,500x). These two slots repurpose _padBatch35 — no
    // struct growth. Float-bits min/max, same encoding as the round-6 probe.
    uint entryGateLhsMinBits;
    uint entryGateLhsMaxBits;
    // BATCH 39: [PolicyEntryDispatch] third bucket -- splits policyEntryDispatchMarch's
    // conflated population. See DebugRaySample.h's mirror of this struct for the full
    // rationale. Must mirror its field order exactly. Never reset.
    uint policyEntryDispatchEmptyEntry;
    uint _padBatch39;
    // Regime-3 (cosmic accumulation) first slice, deep-field-mip-policy design doc: proves
    // rays actually take the accumulation walk and terminate via the early-out. Must mirror
    // DebugRaySample.h's TraceBufferHeader field order exactly. Plain accumulators, never reset.
    uint regime3EntryCount;
    uint regime3EarlyOutCount;
    // Compositing-slice part 1 (walkCov source audit): repurposes _padRegime3
    // for walkCov min/max (readMipSample(SEM_SDF).y clamped [0,1], the same
    // walkCov the regime-3 walk already computes at SceneBindings.glsl's
    // sample call site) plus walkSampledLevel min/max. Must mirror
    // DebugRaySample.h's TraceBufferHeader field order exactly.
    uint walkCovMinBits;
    uint walkCovMaxBits;
    uint walkSampledLevelMin;
    uint walkSampledLevelMax;
    // B50-T1 follow-up (C3 gate probe): repurposes _padWalkCov, no growth.
    // Must mirror DebugRaySample.h's TraceBufferHeader field order exactly.
    uint compositeBlends;
    uint compositeBehindMaxBits;
    // E6-T2 fixed-capacity per-serialized-body/per-mip-level read ledger.
    // The body index is g_octreeIdx; the level is the mip level selected by
    // descendToNodeOrdinal (0 = brick level).  It is reset per frame by the
    // existing RayTraceBuffer reset path and never grows in shader code.
    uint mipReadBytes[192][16];
    uint mipReadSamples[192][16];
    uint mipReadCounterOverflow;
    uint _mipReadPadding[3];
    uint _reservedTraceWords[7];
    // sn-recipecount1: recipe march eval census, appended; mirrors DebugRaySample.h (see the field comments
    // there). Written only under VIXEN_RECIPE_EVAL_COUNTERS.
    uint recipeEvalCounts[6];
    uint recipeStepsToHitLog2[16];
    uint recipeNearSurfaceSteps;
    uint recipeNearSurfaceNoGridSkip;
    uint traceData[];
};

// sn-recipecount1: recipe march evaluation census. Classes (index into recipeEvalCounts):
// 0 traversal (nearest-hit march step), 1 gradient tap, 2 material, 3 shadow any-hit march step,
// 4 refinement probe (cone bracket / scan / bisection evaluations), 5 cell-shade gradient tap
// (HitAccumCellShade.comp's own 6-tap normal). The steps-to-hit histogram and near-surface counts
// are primary rays only (nearest-hit marches); shadow any-hit marches appear only in class 3.
#ifdef VIXEN_RECIPE_EVAL_COUNTERS
const uint RECIPE_EVAL_TRAVERSAL = 0u;
const uint RECIPE_EVAL_GRADIENT_TAP = 1u;
const uint RECIPE_EVAL_MATERIAL = 2u;
const uint RECIPE_EVAL_SHADOW_ANYHIT = 3u;
const uint RECIPE_EVAL_REFINEMENT = 4u;
const uint RECIPE_EVAL_CELL_SHADE_GRADIENT = 5u;
// near surface = d < RECIPE_NEAR_SURFACE_K * pixelAngle * t, K mirrors DebugRaySample.h.
const float RECIPE_NEAR_SURFACE_K = 1.0;
void recordRecipeEval(uint evalClass, uint n) {
    atomicAdd(recipeEvalCounts[evalClass], n);
}
// Bucket 0 = 0 steps; bucket b in 1..15 = steps in [2^(b-1), 2^b - 1]; 15 saturates.
void recordRecipeHitSteps(uint steps) {
    uint bucket = steps == 0u ? 0u : min(uint(findMSB(steps)) + 1u, 15u);
    atomicAdd(recipeStepsToHitLog2[bucket], 1u);
}
void recordRecipeNearSurface(float d, float t, float pixelAngle, bool gridRaisedStep) {
    if (d >= RECIPE_NEAR_SURFACE_K * max(pixelAngle, 0.0) * max(t, 0.0)) return;
    atomicAdd(recipeNearSurfaceSteps, 1u);
    if (!gridRaisedStep) atomicAdd(recipeNearSurfaceNoGridSkip, 1u);
}
#else
#define recordRecipeEval(evalClass, n)
#define recordRecipeHitSteps(steps)
#define recordRecipeNearSurface(d, t, pixelAngle, gridRaisedStep)
#endif

// Fixed-point scale for farFieldSampleIntensityFixedSum -- luminance is a
// small [0,~2] float (shaded mip color channel range), so this keeps ~6
// decimal digits of precision in a uint sum well under overflow for any
// realistic per-frame far-field sample count.
const uint kIntensityFixedPointScale = 1000000u;

// The old terminal-pixel decode used a default-only atomic ring write. Its
// 32 slots alias the composition and policy-stencil readback words, so those
// modes already disabled it. Keep the optional pixel sample out of normal
// traversal; the exact aggregate remains available through the gated counter.
#define recordFarFieldTerminalPixel(pixel)

// E6-T1: the shared CellFootprintRegime classifier (stencil doc's prerequisite +
// residency-unification design's step 1). ZERO behavior change: this is the
// exact three-comparison arithmetic that was previously duplicated inline at
// this file's entry dispatch and at TraceWorld.glsl's two composition-probe
// call sites, now named ONE function every call site routes through. Returns
// 1=Surface, 2=MipHit, 3=Cosmic (E1-T1's stencil-slot numbering, preserved
// bit-for-bit). `raySizeCoef`/`raySizeBias`/`cosmicK` come straight from the
// frame's push constants; the /8.0 brick divisor is the entry-cell subdivision
// this composition probe has always used (matches SceneBindings.glsl's real
// (non-probe) entry-dispatch gate's constant at this same file, and
// TraceWorld.glsl's two former inline copies).
uint classifyCellFootprintRegime(float worldDist, float cellWorldSize,
                              float raySizeCoef, float raySizeBias, float cosmicK) {
    float footprint = worldDist * raySizeCoef + raySizeBias;
    return (raySizeCoef <= 0.0 || footprint < cellWorldSize / 8.0)
        ? 1u
        : (footprint < cosmicK * cellWorldSize ? 2u : 3u);
}

// E7-T1 primary policy stencil. The frozen byte layout is regime bits 0..2,
// VIRTUAL bit 3, MATERIALIZED bit 4, reserved bits 5..7. HitRecord.shadowVisibility
// stores that byte shifted to bits 8..15 so shadow visibility retains bits
// 0..4. TraceWorld's sourceMask is 1=virtual/procedural, 2=materialized/stored.
const uint POLICY_STENCIL_WORD_MASK = 0x0000FF00u;

uint packPolicyStencilByte(uint regime, uint sourceMask) {
    uint stencil = regime & 0x7u;
    if ((sourceMask & 1u) != 0u) stencil |= 0x08u;
    if ((sourceMask & 2u) != 0u) stencil |= 0x10u;
    return stencil;
}

uint packPolicyStencilWord(uint regime, uint sourceMask) {
    return packPolicyStencilByte(regime, sourceMask) << 8u;
}

#ifdef VIXEN_POLICY_STENCIL
// The four boot-lifetime readback words are the last formerly-reserved slots
// in TraceBufferHeader.farFieldTerminalPixels:
//   28 primary materializations, 29 analytic RMW checks, 30 reservoir RMWs,
//   31 atomic-OR summary:
//      [0..7] primary stencil, [8..15] analytic stencil,
//      [16..23] reservoir stencil, [24..27] analytic visibility bits,
//      [28] reservoir-visible bit, [29] primary low-word contamination,
//      [30] analytic stencil mismatch, [31] reservoir preservation mismatch
//      (analytic bits 0..3 or stencil bits 8..15 changed).
void recordPolicyStencilPrimary(uint word) {
    uint stencil = (word & POLICY_STENCIL_WORD_MASK) >> 8u;
    if (stencil == 0u) return;
    atomicAdd(farFieldTerminalPixels[28], 1u);
    uint summary = stencil;
    if ((word & 0x1Fu) != 0u) summary |= 1u << 29u;
    atomicOr(farFieldTerminalPixels[31], summary);
}

void recordPolicyStencilAnalytic(uint beforeWord, uint afterWord) {
    uint beforeStencil = beforeWord & POLICY_STENCIL_WORD_MASK;
    if (beforeStencil == 0u) return;
    atomicAdd(farFieldTerminalPixels[29], 1u);
    uint summary = ((afterWord & POLICY_STENCIL_WORD_MASK) >> 8u) << 8u;
    summary |= (afterWord & 0xFu) << 24u;
    if ((beforeWord & POLICY_STENCIL_WORD_MASK) !=
        (afterWord & POLICY_STENCIL_WORD_MASK)) {
        summary |= 1u << 30u;
    }
    atomicOr(farFieldTerminalPixels[31], summary);
}

void recordPolicyStencilReservoir(uint beforeWord, uint afterWord) {
    uint beforeStencil = beforeWord & POLICY_STENCIL_WORD_MASK;
    if (beforeStencil == 0u) return;
    atomicAdd(farFieldTerminalPixels[30], 1u);
    uint summary = ((afterWord & POLICY_STENCIL_WORD_MASK) >> 8u) << 16u;
    if ((afterWord & 0x10u) != 0u) summary |= 1u << 28u;
    const uint reservoirPreserveMask = POLICY_STENCIL_WORD_MASK | 0xFu;
    if ((beforeWord & reservoirPreserveMask) !=
        (afterWord & reservoirPreserveMask)) {
        summary |= 1u << 31u;
    }
    atomicOr(farFieldTerminalPixels[31], summary);
}
#endif

// E1-T1 stencil slice 0 composition census, now consuming the shared production
// CellFootprintRegime classifier: 1=Surface, 2=MipHit, 3=Cosmic; source bits
// 1=virtual, 2=materialized.
#ifdef VIXEN_COMPOSITION_COUNTERS
uint compositionSourceClass(uint sourceMask) {
    return sourceMask == 1u ? 0u : (sourceMask == 2u ? 1u : 2u);
}

void recordCompositionPixel(uint regime, uint sourceMask) {
    if (regime < 1u || regime > 3u || sourceMask == 0u) return;
    atomicAdd(farFieldTerminalPixels[(regime - 1u) * 3u + compositionSourceClass(sourceMask)], 1u);
}

void recordCompositionShadowWave(uint waveType, uint regime, uint sourceMask) {
    if (waveType > 1u || regime < 1u || regime > 3u || sourceMask == 0u) return;
    uint slot = 9u + waveType * 9u + (regime - 1u) * 3u + compositionSourceClass(sourceMask);
    atomicAdd(farFieldTerminalPixels[slot], 1u);
}

void recordCompositionRelaxedRay() {
    // E2-T1 owns the first of slice 0's formerly five reserved slots. TraceWorld calls
    // this at most once per primary ray whose old entry-cull is overridden.
    atomicAdd(farFieldTerminalPixels[27], 1u);
}
#else
#define recordCompositionPixel(regime, sourceMask)
#define recordCompositionShadowWave(waveType, regime, sourceMask)
#define recordCompositionRelaxedRay()
#endif

// g_dispatchIsPrimaryMarch: round 11, set once (compile-time constant folds
// to a single branch) from VIXEN_DISPATCH_IS_PRIMARY_MARCH, which is spliced
// into BodyInstanceRayMarch.comp only (see BuildRenderGraph.cpp's
// ReadShaderSourceWithTraceHooksGate precedent). Every other TraceWorld
// caller (currently just ProbeGather.comp) leaves it undefined -> tag 1.
#ifdef VIXEN_DISPATCH_IS_PRIMARY_MARCH
const uint g_dispatchTag = 0u;
#else
const uint g_dispatchTag = 1u;
#endif

#ifdef VIXEN_LEAF_INSTR_COUNTERS
// cx-leafinstr2: per-invocation accumulators are reset by TraceWorld and
// reduced into the boot-lifetime binding-4 histograms at its return. The
// histogram itself is capture-only; the default shader has no atomic writes.
uint g_leafInstrRaySteps = 0u;
uint g_leafInstrBodies = 0u;
uint g_leafInstrCandidates = 0u;

uint leafInstrLog2Bucket(uint value) {
    if (value == 0u) return 0u;
    return min(uint(findMSB(value)) + 1u, 15u);
}

void addLeafInstrSteps(uint value) { g_leafInstrRaySteps += value; }
void incrLeafInstrBody() { ++g_leafInstrBodies; }
void incrLeafInstrCandidate() { ++g_leafInstrCandidates; }

void recordLeafInstrBrickSteps(uint value) {
    atomicAdd(leafInstrBrickStepsLog2[leafInstrLog2Bucket(value)], 1u);
}

void recordLeafInstrRay(uint steps, uint bodies, uint candidates, uint pathClass) {
    atomicAdd(leafInstrStepsLog2[leafInstrLog2Bucket(steps)], 1u);
    atomicAdd(leafInstrBodiesLog2[leafInstrLog2Bucket(bodies)], 1u);
    atomicAdd(leafInstrCandidatesLog2[leafInstrLog2Bucket(candidates)], 1u);
    atomicAdd(leafInstrPathClass[min(pathClass, 3u)], 1u);
}
#else
#define addLeafInstrSteps(value)
#define incrLeafInstrBody()
#define incrLeafInstrCandidate()
#define recordLeafInstrBrickSteps(value)
#define recordLeafInstrRay(steps, bodies, candidates, pathClass)
#endif

#ifdef VIXEN_LEAF_SHADER_CLOCK
void recordLeafShaderClockWave(uint startTick, uint endTick) {
    // The low 32 bits are sufficient for a single dispatch span; the host
    // subtracts with unsigned wrap semantics when it drains the capture.
    atomicMin(farFieldTerminalPixels[28], startTick);
    atomicMax(farFieldTerminalPixels[29], endTick);
}
#endif

#ifdef VIXEN_COMPOSITION_COUNTERS
// incrFarFieldCount: single atomic call site for both far-field twins (DDA in
// SceneBindings.glsl, RT in RayQueryTraversal.glsl) -- see the struct comment
// above for the counter layout.
void incrFarFieldCount() {
    atomicAdd(farFieldCount, 1u);
    atomicAdd(farFieldCountByTag[g_dispatchTag], 1u);  // round 11
}

// incrFarFieldCandidates: mirrors incrFarFieldCount but counts candidates
// REACHING the far-field gate test, called immediately before the if() in both
// twins -- see the struct comment above.
void incrFarFieldCandidates() {
    atomicAdd(farFieldCandidates, 1u);
    atomicAdd(farFieldCandidatesByTag[g_dispatchTag], 1u);  // round 11
}

// recordFarFieldGateOperands: round-6 min/max probe, called immediately
// before the gate if() in both far-field twins (mirrors incrFarFieldCandidates'
// call-site discipline). lhs/rhs are non-negative world-space distances, so
// floatBitsToUint preserves ordering and plain atomicMin/atomicMax work with
// no sign-bit correction.
// recordEntryGateLhs (batch 38): min/max of the ENTRY dispatch's footprint LHS.
// Separate counter from recordFarFieldGateOperands on purpose -- that one is
// called only from the mid-march safety net and the RT twin, so it cannot see
// the entry decision at all (batch-37 finding). Non-negative by construction,
// so raw float bits preserve ordering for atomicMin/Max.
void recordEntryGateLhs(float lhs) {
    uint bits = floatBitsToUint(max(lhs, 0.0));
    atomicMin(entryGateLhsMinBits, bits);
    atomicMax(entryGateLhsMaxBits, bits);
}

void recordFarFieldGateOperands(float lhs, float rhs) {
    atomicMin(farFieldLhsMinBits, floatBitsToUint(lhs));
    atomicMax(farFieldLhsMaxBits, floatBitsToUint(lhs));
    atomicMin(farFieldRhsMinBits, floatBitsToUint(rhs));
    atomicMax(farFieldRhsMaxBits, floatBitsToUint(rhs));
}

// incrRtLoopEntries: round-6 blocker-2 probe, see rtLoopEntries field comment.
void incrRtLoopEntries() {
    atomicAdd(rtLoopEntries, 1u);
}

// Batch-24 FARGEN funnel: rect-scoped generation counters, TIGHTENED batch-25
// JOB 2 from the loose 28x22 box (x363-390,y239-260, 616px) to the exact
// census rects c1∪c2 (c1: 366,240-376,259; c2: 380,240-389,259; 420px total)
// so the funnel and the ESVO/dda/composed census agree on the SAME pixel
// population. gl_GlobalInvocationID.xy IS the pixel coordinate in this
// compute stage (same convention as recordFarFieldTerminalPixel above) -- no
// plumbing needed, just a bounds check at each call site.
bool isFarGenRectPixel() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    bool inC1 = p.x >= 366 && p.x <= 376 && p.y >= 240 && p.y <= 259;
    bool inC2 = p.x >= 380 && p.x <= 389 && p.y >= 240 && p.y <= 259;
    return inC1 || inC2;
}

// incrFarGenRectRay: bump once per invocation landing in the rect (census).
void incrFarGenRectRay() {
    if (isFarGenRectPixel()) atomicAdd(rectRays, 1u);
}

// incrFarGenRectCellEntry: bump at the far-field candidate-loop entry point
// (mirrors incrFarFieldCandidates' call-site discipline) for rect rays only.
void incrFarGenRectCellEntry() {
    if (isFarGenRectPixel()) atomicAdd(rectCellEntries, 1u);
}

// incrFarGenRectGateCross: bump when a rect ray's candidate PASSES the
// far-field footprint gate (mirrors the gate if() call sites).
void incrFarGenRectGateCross() {
    if (isFarGenRectPixel()) atomicAdd(rectGateCross, 1u);
}

// recordFarGenRectLhsHistogram: batch-25 JOB 2. Bucket lhs against edges
// around the 0.9375 gate threshold; rect-scoped only. Called alongside
// recordFarFieldGateOperands in both far-field twins.
void recordFarGenRectLhsHistogram(float lhs) {
    if (!isFarGenRectPixel()) return;
    uint b = lhs < 0.25 ? 0u : lhs < 0.5 ? 1u : lhs < 0.75 ? 2u : lhs < 0.9375 ? 3u :
             lhs < 1.25 ? 4u : lhs < 2.0 ? 5u : lhs < 4.0 ? 6u : 7u;
    atomicAdd(rectLhsHistogram[b], 1u);
}

// recordEsvoCutoffOperands: batch-27 JOB 2. Called at ESVO's own LOD cutoff
// test (traverseOctreeInstancedOnce, ~line 1497-1498), rect-scoped only —
// side-by-side with recordFarFieldGateOperands/recordFarGenRectLhsHistogram
// so both criteria's operands come out of the SAME boot for the SAME rays.
// lhs/rhs are non-negative local/normalized quantities (tv_max, scale_exp2),
// same ordering-preserving floatBitsToUint trick as the far-field probe.
// level = state.scale, the octree depth the test evaluated at.
void recordEsvoCutoffOperands(float lhs, float rhs, uint level) {
    if (!isFarGenRectPixel()) return;
    atomicMin(esvoLhsMinBits, floatBitsToUint(lhs));
    atomicMax(esvoLhsMaxBits, floatBitsToUint(lhs));
    atomicMin(esvoRhsMinBits, floatBitsToUint(rhs));
    atomicMax(esvoRhsMaxBits, floatBitsToUint(rhs));
    uint b = lhs < 0.25 ? 0u : lhs < 0.5 ? 1u : lhs < 0.75 ? 2u : lhs < 0.9375 ? 3u :
             lhs < 1.25 ? 4u : lhs < 2.0 ? 5u : lhs < 4.0 ? 6u : 7u;
    atomicAdd(esvoLhsHistogram[b], 1u);
    atomicMin(esvoCrossLevelMin, level);
    atomicMax(esvoCrossLevelMax, level);
}

// Round-17 probe: octree-3-only breakdown of traverseRayQueryWorld's
// candidate loop, see rtLoopEntriesOct3/farFieldGateRejectOct3/
// farFieldCandidatesOct3 field comment (DebugRaySample.h).
void incrRtLoopEntriesOct3() {
    atomicAdd(rtLoopEntriesOct3, 1u);
}
void incrFarFieldGateRejectOct3() {
    atomicAdd(farFieldGateRejectOct3, 1u);
}
void incrFarFieldCandidatesOct3() {
    atomicAdd(farFieldCandidatesOct3, 1u);
}

// incrFarFieldWon: round-7 blocker-1 probe #3, see farFieldWon field comment.
void incrFarFieldWon() {
    atomicAdd(farFieldWon, 1u);
}

// recordFarFieldMipResolve: round-7 blocker-1 probe, see farFieldMipSuccess/
// Fail field comment. Called immediately after the descendToNodeOrdinal +
// shadeFromMipSample check in both far-field twins.
void recordFarFieldMipResolve(bool resolved) {
    if (resolved) {
        atomicAdd(farFieldMipSuccess, 1u);
    } else {
        atomicAdd(farFieldMipFail, 1u);
    }
}

// incrFarFieldDescentFail: round-13 probe, see farFieldDescentFail field
// comment. Called when descendToNodeOrdinal itself returns false (before the
// short-circuited shadeFromMipSample call) -- splits farFieldMipFail's two
// sub-causes apart.
void incrFarFieldDescentFail() {
    atomicAdd(farFieldDescentFail, 1u);
}

// recordFarFieldDescentFailLevel: round-13 probe #2, see
// farFieldDescentFailLevelMin/Max field comment. `hops` = depth - level at
// the point of failure (0 == failed immediately at the root's own first
// child-existence check, larger == failed deeper/closer to brick level).
void recordFarFieldDescentFailLevel(uint hops) {
    atomicMin(farFieldDescentFailLevelMin, hops);
    atomicMax(farFieldDescentFailLevelMax, hops);
}

// recordPolicyLevel: batch-29 JOB 3, see policyLevelHistogram field comment
// (DebugRaySample.h/this file's TraceBufferHeader). Called from
// descendToNodeOrdinal (ESVOTraversal.glsl) every VIXEN_MIP_POLICY call,
// rect-agnostic (whole-frame) -- this is the "is the ladder in use" gate,
// not an attribution probe, so it deliberately isn't scoped to the far
// clusters like the rectLhsHistogram family above.
void recordPolicyLevel(uint level) {
    atomicAdd(policyLevelHistogram[min(level, 7u)], 1u);
}

// recordFarFieldSampledLevel: batch-32 JOB 1, see farFieldSampledLevelMin/
// Max/Sum/Count field comment. Called at the mip-sample call site (both
// far-field twins) right after descendToNodeOrdinal returns + shadeFromMipSample
// resolves -- level is the ACTUAL level the sample was read at (depth - the
// loop level descendToNodeOrdinal stopped on), so unlike PolicyLevelHistogram
// (every policy decision, rect-agnostic) this only counts levels that fed a
// real shaded far pixel. Rect-agnostic like PolicyLevelHistogram (whole-frame
// liveness signal, not an attribution probe).
void recordFarFieldSampledLevel(uint level) {
    atomicMin(farFieldSampledLevelMin, level);
    atomicMax(farFieldSampledLevelMax, level);
    atomicAdd(farFieldSampledLevelSum, level);
    atomicAdd(farFieldSampledLevelCount, 1u);
}

// recordFarFieldSampleIntensity: batch-33 JOB 2. Called alongside
// recordFarFieldSampledLevel (same call site, both far-field twins) so
// [FarFieldSampleIntensity] and [FarFieldSampledLevel] share one count
// (farFieldSampledLevelCount) -- distinguishes "level chosen" from "sample
// value", per the batch-32 open ruling (ESVO dimmed under policy while the
// level/count census stayed flat). `luminance` is the shaded mip color's
// luminance (dot with standard Rec.709 weights) at the point
// recordFarFieldSampledLevel is called. min/max via floatBitsToUint (valid
// since luminance >= 0); sum via fixed-point uint (see kIntensityFixedPointScale).
void recordFarFieldSampleIntensity(float luminance) {
    uint bits = floatBitsToUint(luminance);
    atomicMin(farFieldSampleIntensityMinBits, bits);
    atomicMax(farFieldSampleIntensityMaxBits, bits);
    atomicAdd(farFieldSampleIntensityFixedSum, uint(clamp(luminance, 0.0, 4000.0) * float(kIntensityFixedPointScale)));
}

// recordPolicyEntryDispatch: batch-35, see policyEntryDispatchMip/March field
// comment. Called ONCE per instance ray at the DDA's entry-point regime
// decision (before the per-cell march loop) -- proves the dispatch inversion
// happened: mip=true means the entry footprint already covered a voxel-or-
// coarser rung and the ray took the mip path with NO march; mip=false means
// genuine detail was in view and the ray fell through to the exact march.
void recordPolicyEntryDispatch(bool tookMip) {
    if (tookMip) {
        atomicAdd(policyEntryDispatchMip, 1u);
    } else {
        atomicAdd(policyEntryDispatchMarch, 1u);
    }
}

// recordPolicyEntryEmptyEntry: batch-39, see policyEntryDispatchEmptyEntry field
// comment. Called ONLY for the admitted-but-empty-entry-cell population, right
// where that fall-through happens -- BEFORE the shared recordPolicyEntryDispatch(false)
// call, so march (unchanged) still counts this population too (additive split, not
// a move): march = detail-regime rays + empty-entry rays; emptyEntry = the subset of
// march that was actually admitted but had no brick at the entry cell.
void recordPolicyEntryEmptyEntry() {
    atomicAdd(policyEntryDispatchEmptyEntry, 1u);
}

// recordRegime3Entry / recordRegime3EarlyOut: regime-3 (cosmic accumulation)
// first slice, see regime3EntryCount/regime3EarlyOutCount field comment.
// recordRegime3Entry is called once per ray that takes the accumulation walk
// (VIXEN_REGIME3 && footprint >= K*cell at entry dispatch); recordRegime3EarlyOut
// once for the subset that terminates via the T~eps early-out rather than
// exhausting the walk's cell budget.
void recordRegime3Entry() {
    atomicAdd(regime3EntryCount, 1u);
}

void recordRegime3EarlyOut() {
    atomicAdd(regime3EarlyOutCount, 1u);
}

// recordWalkCov / recordWalkSampledLevel: compositing-slice part 1 probe.
// Called at the regime-3 walk's SEM_SDF mip-sample call site (walkCov is
// already computed there for the accumulation math) to establish whether
// coverage tracks bake sparsity or saturates regardless of it. Non-negative
// by construction (clamp(...,0,1)), so floatBitsToUint preserves ordering --
// same encoding/seeding discipline as recordEntryGateLhs.
void recordWalkCov(float cov) {
    uint bits = floatBitsToUint(max(cov, 0.0));
    atomicMin(walkCovMinBits, bits);
    atomicMax(walkCovMaxBits, bits);
}

void recordWalkSampledLevel(uint level) {
    atomicMin(walkSampledLevelMin, level);
    atomicMax(walkSampledLevelMax, level);
}

// recordCompositeBlend: B50-T1 follow-up C3 probe. Called from
// BodyInstanceRayMarch.comp at the composite blend itself, INSIDE the
// residualT in-range gate, so the count is exactly "blends that executed"
// and the max is over exactly those blends' behindColor. behindColor is
// non-negative by construction (a product of mip colors and instance tints),
// so floatBitsToUint preserves ordering -- same encoding as recordWalkCov.
void recordCompositeBlend(vec3 behindColor) {
    atomicAdd(compositeBlends, 1u);
    float mag = max(max(behindColor.r, behindColor.g), behindColor.b);
    atomicMax(compositeBehindMaxBits, floatBitsToUint(max(mag, 0.0)));
}

// recordEsvoMipArm: batch-29 JOB 4, see esvoMipArmHits field comment. Called
// at each of ESVO's shadeFromMipSample call sites (rect-scoped, same
// isFarGenRectPixel population as the rest of the rect family) so the
// batch-28b validator's "make attribution measured" ask has real per-arm
// counts instead of an elimination argument. Arm indices:
//   0 = tier-crossing subpixel-footprint/childNotResident (~line 1413+K)
//   1 = streaming-grace non-resident brick (~line 1478+K)
//   2 = deliberate LOD screen-space cutoff (~line 1546+K, ESVO's OWN
//       criterion -- the regime-2 mip-hit site proper)
//   3 = tier-crossing child-miss fallback (~line 1761+K)
//   4 = hop-budget-exhausted fallback (~line 1864+K, the SAME site the
//       batch-28b elimination argument pointed at as "lights far content
//       today by incidental fallback, not the policy")
//   5 = batch-30 stream B: policy-level arm (VIXEN_MIP_POLICY only) -- the
//       streaming-grace site (arm 1) resolved a policy level > 0 and sampled
//       an ancestor node instead of the leaf. Flag-off this index is never
//       written (arm 1 fires unconditionally, matching pre-batch-30 behavior
//       byte-exact); flag-on the gate reads the arm-1-vs-arm-5 split.
void recordEsvoMipArm(uint armIndex) {
    if (!isFarGenRectPixel()) return;
    atomicAdd(esvoMipArmHits[min(armIndex, 5u)], 1u);
}

// incrFarFieldRejectedByBounds: round-7 blocker-1 probe #2, see
// farFieldRejectedByBounds field comment. Called in BodyInstanceRayMarch.comp
// when the M5/M5b tight-bounds far-hit-rejection guard discards a hit whose
// worldHit.t traces back to a TRACE_STEP_FAR_FIELD_CUTOFF sample.
void incrFarFieldRejectedByBounds() {
    atomicAdd(farFieldRejectedByBounds, 1u);
}

// incrFarFieldTerminal: round 9, see farFieldTerminal field comment. Called
// once in BodyInstanceRayMarch.comp right after rec.flags is finalized
// (after the far-hit-rejection block), when the pixel's FINAL HitRecord
// carries HITRECORD_FLAG_FAR_FIELD.
void incrFarFieldTerminal() {
    atomicAdd(farFieldTerminal, 1u);
}

// incrFarFieldColorResolved/incrFarFieldColorFallback: batch 10, see
// farFieldColorResolved/farFieldColorFallback field comment. Called from
// MipFallback.glsl's shadeFromMipSample on the resolved-color arm vs the
// vec3(0.5) grey-fallback arm of its colorSample.y>0.0 branch.
void incrFarFieldColorResolved() {
    atomicAdd(farFieldColorResolved, 1u);
    atomicAdd(farFieldColorResolvedByTag[g_dispatchTag], 1u);  // round 11
}

void incrFarFieldColorFallback() {
    atomicAdd(farFieldColorFallback, 1u);
    atomicAdd(farFieldColorFallbackByTag[g_dispatchTag], 1u);  // round 11
}
#else
// Function-like macros erase probe call sites before shader compilation. This
// matters in the per-cell DDA loop: empty probe functions can still leave a
// function call in intermediate SPIR-V on some compiler paths.
#define incrFarFieldCount()
#define incrFarFieldCandidates()
#define recordEntryGateLhs(lhs)
#define recordFarFieldGateOperands(lhs, rhs)
#define incrRtLoopEntries()
#define incrFarGenRectRay()
#define incrFarGenRectCellEntry()
#define incrFarGenRectGateCross()
#define recordFarGenRectLhsHistogram(lhs)
#define recordEsvoCutoffOperands(lhs, rhs, level)
#define incrRtLoopEntriesOct3()
#define incrFarFieldGateRejectOct3()
#define incrFarFieldCandidatesOct3()
#define incrFarFieldWon()
#define recordFarFieldMipResolve(resolved)
#define incrFarFieldDescentFail()
#define recordFarFieldDescentFailLevel(hops)
#define recordPolicyLevel(level)
#define recordFarFieldSampledLevel(level)
#define recordFarFieldSampleIntensity(luminance)
#define recordPolicyEntryDispatch(tookMip)
#define recordPolicyEntryEmptyEntry()
#define recordRegime3Entry()
#define recordRegime3EarlyOut()
#define recordWalkCov(cov)
#define recordWalkSampledLevel(level)
#define recordCompositeBlend(behindColor)
#define recordEsvoMipArm(armIndex)
#define incrFarFieldRejectedByBounds()
#define incrFarFieldTerminal()
#define incrFarFieldColorResolved()
#define incrFarFieldColorFallback()
#endif

// ============================================================================
// OCTREE CONFIG SSBO (binding 5, std430, 432 B / element, N elements)
// ============================================================================
// Struct layout must be byte-for-byte identical to the C++ OctreeConfig (432 B).
//
// LAYOUT NOTE (I3.2 — UBO→SSBO migration):
//   Under std430, scalar arrays (float[], uint[]) stride at 4 B per element.
//   The tail was previously `float _tailPad[5]` (80 B under std140's 16 B/elem stride).
//   Under std430 that would be only 5*4=20 B, shrinking the struct to 372 B — WRONG.
//   Fix: use `uvec4 _tailPad[5]` (vec4-aligned type, 16 B/elem under BOTH std140 and
//   std430) → 5*16=80 B in both layouts → struct stays 432 B. ✓
//   All other fields use vec4/mat4/uvec4 types that have identical alignment under
//   both layouts (scalar ints/uints that are NOT in bare arrays are unaffected).
//
// Byte offsets (std430 SSBO — identical to the old std140 UBO for all read fields):
//   0   esvoMaxScale        int
//   4   userMaxLevels       int
//   8   brickDepthLevels    int
//   12  brickSize           int
//   16  minESVOScale        int
//   20  brickESVOScale      int
//   24  bricksPerAxis       int
//   28  _padding1           int
//   32  gridMin             vec3  (+4 B pad → 48)
//   48  gridMax             vec3  (+4 B pad → 64)
//   64  localToWorld        mat4  (64 B → 128)
//   128 worldToLocal        mat4  (64 B → 192)
//   192 nodeArrayBase       int
//   196 brickArrayBase      int
//   200 formatId            uint  ← 0=FORMAT_BINARY, 1=FORMAT_STORED_SDF
//   204 bricksPerAxisSdf    uint  ← brick-grid cube side length
//   208 poolBrickBase       uint  ← float-element offset into channelPool[]
//   212 channelCount        uint  ← number of live channels in channels[]
//   216 brickStrideFloats   uint  ← floats per brick (sum over all channels)
//   220 _padChannels        uint  ← explicit 4-byte pad (std430: arrays are 16-aligned)
//   224 channels[8]         uvec4 ← 8*16=128 B → ends at byte 352
//   352 _tailPad[5]         uvec4   5*16=80 B (uvec4 stride=16 under std430) → 432 B ✓
// ============================================================================
#include "Generated/OctreeConfig.glsl"   // generated single-source struct (Phase C); was an inline copy

layout(std430, binding = VXB_OctreeConfigsSSBO) readonly buffer OctreeConfigsSSBO {
    OctreeConfig configs[];
};

// ============================================================================
// BODY INSTANCE MATERIAL AND RECIPE FRAME (generated std430 record)
// ============================================================================
#include "BodyInstanceRecord.glsl"

layout(std430, binding = VXB_BodyInstanceBuffer) readonly buffer BodyInstanceBuffer {
    BodyInstance bodyInstances[];
};

// HOT INSTANCE TRANSFORM STREAM (binding 47, std430, 96 B / element).
// Each matrix is three row-major vec4 values with an implicit (0,0,0,1) row.
struct BodyInstanceTransform {
    vec4 localToWorldRows[3];
    vec4 worldToLocalRows[3];
};
layout(std430, binding = VXB_BodyInstanceTransformBuffer) readonly buffer BodyInstanceTransformBuffer {
    BodyInstanceTransform bodyInstanceTransforms[];
};

#ifdef VIXEN_PRIMARY_TILE_CANDIDATES
// Reconstruction consumes the projection and depth convention.
#include "Generated/TileBinView.glsl"
layout(std430, binding = VXB_TileBinViewBuffer) readonly buffer TileBinViewBuffer {
    TileBinView tileBinView[];
};
#endif

vec3 instanceTransformPoint(vec4 rows[3], vec3 p) {
    vec4 hp = vec4(p, 1.0);
    return vec3(dot(rows[0], hp), dot(rows[1], hp), dot(rows[2], hp));
}
vec3 instanceTransformVector(vec4 rows[3], vec3 v) {
    return vec3(dot(rows[0].xyz, v), dot(rows[1].xyz, v), dot(rows[2].xyz, v));
}
bool instanceIsAxisAlignedUniformScale(uint instanceIndex) {
    vec4 l0 = bodyInstanceTransforms[instanceIndex].localToWorldRows[0];
    vec4 l1 = bodyInstanceTransforms[instanceIndex].localToWorldRows[1];
    vec4 l2 = bodyInstanceTransforms[instanceIndex].localToWorldRows[2];
    return l0.y == 0.0 && l0.z == 0.0 && l1.x == 0.0 && l1.z == 0.0 &&
           l2.x == 0.0 && l2.y == 0.0 && l0.x > 0.0 &&
           l0.x == l1.y && l1.y == l2.z;
}
float instanceUniformAxisScale(uint instanceIndex) {
    return bodyInstanceTransforms[instanceIndex].localToWorldRows[0].x;
}
vec3 instanceTranslation(uint instanceIndex) {
    return vec3(bodyInstanceTransforms[instanceIndex].localToWorldRows[0].w,
                bodyInstanceTransforms[instanceIndex].localToWorldRows[1].w,
                bodyInstanceTransforms[instanceIndex].localToWorldRows[2].w);
}
vec3 instanceLocalToWorldPoint(uint instanceIndex, vec3 p) {
    // Keep the previous translation + uniform-scale operation ordering exactly
    // for the canonical affine form while deriving both values from this matrix.
    if (instanceIsAxisAlignedUniformScale(instanceIndex)) {
        return instanceTranslation(instanceIndex) + p * instanceUniformAxisScale(instanceIndex);
    }
    return instanceTransformPoint(bodyInstanceTransforms[instanceIndex].localToWorldRows, p);
}
vec3 instanceWorldToLocalPoint(uint instanceIndex, vec3 p) {
    if (instanceIsAxisAlignedUniformScale(instanceIndex)) {
        return (p - instanceTranslation(instanceIndex)) / instanceUniformAxisScale(instanceIndex);
    }
    return instanceTransformPoint(bodyInstanceTransforms[instanceIndex].worldToLocalRows, p);
}
vec3 instanceWorldToLocalVector(uint instanceIndex, vec3 v) {
    return instanceTransformVector(bodyInstanceTransforms[instanceIndex].worldToLocalRows, v);
}
vec3 instanceLocalToWorldNormal(uint instanceIndex, vec3 localNormal) {
    // worldToLocal's transpose is the inverse-transpose required for normals.
    // Preserve the legacy axis-aligned uniform-scale result bit-for-bit: its
    // inverse-transpose is a positive scalar multiple of the sampled normal,
    // so normalizing it again only adds rounding without changing direction.
    if (instanceIsAxisAlignedUniformScale(instanceIndex)) {
        return localNormal;
    }
    vec4 r0 = bodyInstanceTransforms[instanceIndex].worldToLocalRows[0];
    vec4 r1 = bodyInstanceTransforms[instanceIndex].worldToLocalRows[1];
    vec4 r2 = bodyInstanceTransforms[instanceIndex].worldToLocalRows[2];
    return normalize(vec3(dot(vec3(r0.x, r1.x, r2.x), localNormal),
                          dot(vec3(r0.y, r1.y, r2.y), localNormal),
                          dot(vec3(r0.z, r1.z, r2.z), localNormal)));
}
float instanceMinimumAxisScale(uint instanceIndex) {
    vec4 r0 = bodyInstanceTransforms[instanceIndex].localToWorldRows[0];
    vec4 r1 = bodyInstanceTransforms[instanceIndex].localToWorldRows[1];
    vec4 r2 = bodyInstanceTransforms[instanceIndex].localToWorldRows[2];
    return min(length(vec3(r0.x, r1.x, r2.x)),
               min(length(vec3(r0.y, r1.y, r2.y)), length(vec3(r0.z, r1.z, r2.z))));
}

// A stored-SDF hit can sit slightly inside the trilinear surface reconstructed
// from voxel-centre samples. Keep the normal offset in transformed voxel-pitch
// units, then add a bounded slope term for grazing light directions. The
// extra offset is capped at two pitches so contact and concave shadows remain
// attached while the base three-pitch offset continues to suppress the 128^3
// lattice acne.
float storedSdfShadowOriginBias(uint sourceInstanceIndex, float configuredBias,
                                vec3 surfaceNormal, vec3 lightDirection,
                                float primaryFootprint) {
    // The primary SDF march certifies a hit at 0.25 * pixel footprint
    // (CONE_EPSILON_SCALE in SdfRecipes.glsl). Four such widths, one whole
    // footprint, are the smallest normal offset that makes the secondary ray
    // independent of that contact footprint. A larger offset slips a lit sliver
    // under every overhang edge, as thick as the offset (night-service's
    // worklight seam across the top box). Keep the configured bias as the floor
    // for callers without a camera-ray footprint.
    const float kPrimaryCertifiedFootprintFraction = 0.25;
    const float kContactOffsetCertifiedWidths = 4.0;
    float footprintBias = max(configuredBias,
        kContactOffsetCertifiedWidths * kPrimaryCertifiedFootprintFraction *
        max(primaryFootprint, 0.0));
    if (sourceInstanceIndex >= uint(bodyInstances.length())) return footprintBias;
    BodyInstance sourceInstance = bodyInstances[sourceInstanceIndex];
    uint octreeIndex = sourceInstance.octreeIndex;
    if (octreeIndex >= uint(configs.length())) return footprintBias;

    OctreeConfig sourceConfig = configs[octreeIndex];
    if (sourceConfig.formatId != FORMAT_STORED_SDF || sourceConfig.bricksPerAxisSdf == 0u)
        return footprintBias;

    // localToWorld maps the normalized ESVO grid into the body-local [0,10]^3
    // frame; the instance transform then maps that body frame to world space.
    // Compose their three grid axes so non-uniform instance transforms use the
    // largest actual world-space voxel edge.
    vec3 gridAxisX = instanceTransformVector(
        bodyInstanceTransforms[sourceInstanceIndex].localToWorldRows,
        sourceConfig.localToWorld[0].xyz);
    vec3 gridAxisY = instanceTransformVector(
        bodyInstanceTransforms[sourceInstanceIndex].localToWorldRows,
        sourceConfig.localToWorld[1].xyz);
    vec3 gridAxisZ = instanceTransformVector(
        bodyInstanceTransforms[sourceInstanceIndex].localToWorldRows,
        sourceConfig.localToWorld[2].xyz);
    float voxelCount = float(sourceConfig.bricksPerAxisSdf) * 8.0;
    float voxelWorldPitch = max(length(gridAxisX), max(length(gridAxisY), length(gridAxisZ))) /
                            voxelCount;
    float normalOffsetBias = max(footprintBias, 3.0 * voxelWorldPitch);
    float normalLightCos = clamp(dot(surfaceNormal, lightDirection), 0.0, 1.0);
    float slope = sqrt(max(1.0 - normalLightCos * normalLightCos, 0.0)) /
                  max(normalLightCos, 0.2);
    float slopeOffsetBias = min(slope, 2.0) * voxelWorldPitch;
    return normalOffsetBias + slopeOffsetBias;
}


// ============================================================================
// SHADER COUNTERS (Performance Metrics)
// ============================================================================
// The live app compiles this shader WITHOUT ENABLE_SHADER_COUNTERS, so the
// calls below resolve to the no-op stubs in ShaderCounters.glsl and the counter
// binding does not exist in the reflected interface. There is NO runtime opt-in:
// ShaderBundleBuilder::SetStageDefines does token substitution, not #define
// injection (see BuildRenderGraph.cpp), so re-enabling counters means
// hand-adding `#define ENABLE_SHADER_COUNTERS` here (and wiring ShaderCountersBuffer).
// R896: the number is the includer's generated VXB_ allocation, never hand-picked.
#define SHADER_COUNTERS_BINDING VXB_ShaderCountersBuffer
#include "ShaderCounters.glsl"

// ============================================================================
// PUSH CONSTANTS
// ============================================================================
// W1b: the PushConstants block + DEBUG_MODE vocabulary + getRayDir moved
// VERBATIM to SceneCommon.glsl (one source) so non-traversal consumers can
// take the camera/push interface without this file's traversal machinery.
// Included here at the block's original position — every traversal consumer
// sees the identical interface.
#include "SceneCommon.glsl"

// ============================================================================
// PER-DISPATCH GLOBALS
// ============================================================================
// These are set once per instance iteration before calling traversal helpers.
// g_octreeIdx is used by the octreeConfig macro below.
// g_esvoNodeBase is declared in ESVOTraversal.glsl (defaults to 0 for the dense
// path); we set it here per-instance so fetchESVONode() addresses the right
// sub-range of the concatenated esvoNodes[] buffer.
// g_brickArrayBase applies the per-octree brick offset in marchBrickInstanced().
int g_octreeIdx      = 0;   // index into configs[] for the active octree
int g_brickArrayBase = 0;   // configs[g_octreeIdx].brickArrayBase
uint g_mipSampleLevel = 0u; // last resolved mip level for readMipSample accounting
float g_instanceSdfStepScale = 1.0; // affine minimum-axis conservative scale; set per instance before traversal
// Round-7 blocker-1 probe #3: set true immediately before the far-field
// early-return in both twins (traverseCoarseGridInstancedSdf below,
// traverseRayQueryWorld in RayQueryTraversal.glsl), read by TraceWorld.glsl
// right after each per-instance call to count how many far-field firings
// actually WIN isCloserHit (survive to bestT/bestColor) vs lose to a nearer
// hit from another instance/candidate -- discriminates hypothesis (b).
// Per-invocation global (same convention as g_octreeIdx above); reset to
// false at the top of TraceWorld() before the loop, like anyHit.
bool g_lastHitWasFarField = false;

// Shared call-boundary results consumed by the production policy stencil and
// the optional composition census. CellFootprintRegime is classified once by the
// shared function above and carried with the winning WorldHit.
uint g_lastFootprintRegime = 1u;
uint g_lastShadowCompositionRegime = 1u;
uint g_lastShadowCompositionSourceMask = 0u;

// Regime-3 compositing (VIXEN_REGIME3_COMPOSITE), part 2: residual transmittance
// T left over from the regime-3 accumulation walk's early-out/budget-exhaustion
// (SceneBindings.glsl's regime3Admits block below) -- 1.0 (fully transparent,
// i.e. this candidate contributed no coverage) whenever the winning hit did NOT
// come from that walk. Same per-invocation-global / reset-before-call convention
// as g_lastHitWasFarField above; consumed+reset by TraceWorld.glsl right after
// each per-instance call. Flag-off (VIXEN_REGIME3_COMPOSITE unset): never
// written away from its 1.0 default, so the composite blend at the shade
// resolve is always a no-op -- see BodyInstanceRayMarch.comp's blend site.
float g_lastRegime3ResidualT = 1.0;

#ifdef VIXEN_SHADOW_DBG
// M10 shadow-diagnostic (env-gated, off by default): populated ONLY when the
// shade pass sets g_shadowDbgArm=1 for one target pixel just before its shadow
// trace. marchBrickSdfAnyHit records, at the FIRST crossing it registers, the
// d value it crossed on, the grid-arc-length of the crossing, and the step
// index; TraceWorldShadow records which instIdx that occluder was. Zero cost
// and zero behavior change when g_shadowDbgArm==0 (every store is guarded).
int   g_shadowDbgArm      = 0;    // 1 = capture for THIS pixel's shadow trace
int   g_shadowDbgCurInst  = -1;   // instIdx of the instance currently being marched
int   g_shadowDbgInst     = -1;   // occluding instIdx (-1 = none/lit)
int   g_shadowDbgLeafKind = -1;   // 0 = SDF march, 1 = binary DDA, 2 = procedural
float g_shadowDbgD        = 1e9;  // d value at the crossing sample
float g_shadowDbgSHitGrid = -1.0; // grid-arc-length to crossing (from brick entry)
int   g_shadowDbgStep     = -1;   // step index within the brick where it crossed
int   g_shadowDbgHops     = 0;    // brick-hops taken before crossing
#endif

// ============================================================================
// MACRO OVERRIDE: octreeConfig
// ============================================================================
// The shared includes (ESVOTraversal.glsl, ESVOCoefficients.glsl,
// RayGeneration.glsl, CoordinateTransforms.glsl) all reference a symbol named
// "octreeConfig".  By defining it as a macro BEFORE including those files we
// redirect every "octreeConfig.field" to "configs[g_octreeIdx].field" without
// touching the shared source.
#define octreeConfig configs[g_octreeIdx]

// ============================================================================
// SHARED INCLUDES (order matters — macros above must be defined first)
// ============================================================================
// Generated/LightingConfig.glsl (Sampled Lighting Inc3 M1 fix): Lighting.glsl's
// data-driven computeLighting(...,LightingConfig) overload needs the
// LightingConfig/Light STRUCT TYPES declared before it's parsed. This is a
// type-only include (no `layout(binding=...)` — see the file itself), safe to
// pull in here even though the actual LightingConfigSSBO binding stays
// per-shader (each consumer #includes Generated/LightingConfig.glsl again for
// its own binding declaration; the struct has an include guard, so no
// redefinition error). Pre-extraction this worked by accident of file order
// (BodyInstanceRayMarch.comp declared the binding, and therefore this type,
// earlier in the same TU); the split broke that implicit ordering, so it is
// made explicit here instead.
#include "Generated/LightingConfig.glsl"
#include "CoordinateTransforms.glsl"
#include "RayGeneration.glsl"
#include "BodyFootprintRegime.glsl"
#include "TraceRecording.glsl"
#include "Lighting.glsl"
#include "SdfRecipes.glsl"
// Provider kinds (mirror ShellOctreeGpu.h ProviderKind + SdfRecipes.h).
#define PROVIDER_STORED     0u
#define PROVIDER_PROCEDURAL 1u
#include "TraceWorld.glsl"
