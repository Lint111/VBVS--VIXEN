// ============================================================================
// HitRecord.glsl - per-pixel hit record (G-buffer-equivalent)
// ============================================================================
// Sampled Lighting Inc1 M3: the record a primary pass writes and a shade pass
// reads, splitting "what did the ray hit" from "how do we light it". This
// milestone keeps march and shade in the SAME shader (BodyInstanceRayMarch.comp)
// and proves the SSBO round-trip is lossless; Task 4 moves the shade into a
// separate DirectLighting.comp pass that only reads this buffer.
//
// Hand-written (not [GpuStruct]-codegenned): this struct has NO C++ consumer
// this milestone (no host upload, no CPU-side struct in engine code — the only
// C++ reader is the SDI-parity test's own local mirror struct, exactly the way
// test_lightingconfig_sdi_parity.cpp checks OctreeConfig/LightingConfig without
// requiring every reflected shader struct to be an engine type). Running the
// Yeroket CodegenTool for a struct nothing in C++ includes would emit a
// Generated/HitRecord.g.h with zero consumers — disproportionate for this
// milestone's scope. If Task 4 or later grows a real C++-side consumer (e.g. a
// CPU debug inspector), promote this to [GpuStruct] then, mirroring the
// LightingConfig precedent.
//
// std430 layout (see test_hitrecord_sdi_parity.cpp for the SPIR-V-reflection-
// vs-C++-mirror drift-guard proof). This is the generated FrameHitPayload
// contract: the legacy hit metadata lives in padding words while the declared
// channels occupy their generated offsets. Every camera pixel is therefore one
// 96-byte payload, with no hand-written bridge between the march and generated
// render-system dispatch.
//   0  albedo             vec3 + pad
//   16 roughness          float + flags + instanceIndex + hitT
//   32 worldNormal        vec3 + primaryFootprint
//   48 emission           float + reserved words
//   64 worldPos           vec3 + explicit std430 row pad
//   80 shadowVisibility.bits
//   84 _pad2              uint[3]
// Total: 96 bytes/element (the generated FrameHitPayload stride).
//
// flags: bit0 (0x1) = hit/miss (1 = TraceWorld found a hit; 0 = sky/miss).
// bit1 (0x2) = CELL_RESOLVED (W-LEAN L1): the pixel's blend weight saturates
// (footprint ≥ 2·detailSize0 ⇔ the resolve replaces its ENTIRE color) — the
// shadow wave classifies + stamps it, then skips per-pixel work the composite
// would discard; later lean slices (transport skip / resolve fold) read the
// SAME bit so the classification has one owner. Only ever set when the lean
// switch is on (params camForward.w > 0).
//
// primaryFootprint is written by the primary march from hitT and the primary
// camera ray coefficient. Shadow stages use it to scale their normal offset;
// their secondary raySizeCoef is an independent traversal coefficient.
//
// shadowVisibility: bits 0..3 = ShadowVisibilityWave's analytic-light bitmask
// (bit i = light i unoccluded), bit 4 = its ReSTIR reservoir-ray answer, bits
// 5..7 reserved, and bits 8..15 = the primary policy stencil (regime bits
// 8..10, VIRTUAL bit 11, MATERIALIZED bit 12, bits 13..15 reserved). The
// march owns bits 8..15; both shadow phases use masked RMWs and own only bits
// 0..4. The final three words are diagnostic-only storage for VIXEN_SHADOW_DBG.
// ============================================================================

#ifndef HITRECORD_GLSL
#define HITRECORD_GLSL

#define HITRECORD_FLAG_HIT 0x1u
#define HITRECORD_FLAG_CELL_RESOLVED 0x2u
// round-9: set iff this pixel's FINAL (terminal) winning hit came off the
// far-field mip-resolve path (TraceWorld's WorldHit.wasFarField), not merely
// "some instance's far-field candidate won its own per-instance compare" --
// see WorldHit.wasFarField's comment in TraceWorld.glsl for why those differ.
// Rides the bestHit selection (overwritten/cleared whenever a later,
// non-far-field instance wins), never a sticky global.
#define HITRECORD_FLAG_FAR_FIELD 0x4u
// R716: a procedural march on this pixel's primary ray (0x8) or on one of its analytic
// shadow rays (0x10) used its whole step budget. Counted from readback; never a silent miss.
#define HITRECORD_FLAG_TRACE_EXHAUSTED 0x8u
#define HITRECORD_FLAG_SHADOW_TRACE_EXHAUSTED 0x10u

struct HitRecord {
    vec3  albedo;
    uint  _albedoPad;
    float roughness;
    uint  flags;
    uint  instanceIndex;
    float hitT;
    vec3  worldNormal;
    float primaryFootprint;
    float emission;
    uint  _pad1[3];
    vec3  worldPos;
    uint  _worldPosPad;
    uint  shadowVisibility;
    uint  _pad2[3];
};

#endif // HITRECORD_GLSL
