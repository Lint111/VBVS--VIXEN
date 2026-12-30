#pragma once

// ShellOctreeGpu — SP2 Task 5a.
//
// Convert one or more ShellOctrees (the sparse surface-shell ESVOs built by
// BuildShellOctree, ShellOctree.h) into PLAIN CPU byte buffers in the EXACT
// format the ray-march shader consumes, ready for a later Vulkan upload node
// (Task 5b). There is NO Vulkan here — pure CPU serialization, headless-testable.
//
// ===========================================================================
// THE BYTE FORMAT (reproduced from the canonical serializer + shader)
// ===========================================================================
// This mirrors VoxelSceneCacher::BuildOctree()
// (libraries/CashSystem/src/VoxelSceneCacher.cpp) and is consumed by
// shaders/VoxelRayMarch.comp. Citations are file:line in this engine tree.
//
//   nodes    : the octree's root->childDescriptors copied verbatim.
//              stride = sizeof(ChildDescriptor) == 8 bytes (SVOTypes.h:117).
//              VoxelSceneCacher.cpp:557-560.
//
//   bricks   : 512 * uint32_t per brick == 2048 bytes/brick. One brick per
//              root->brickViews entry, in brickViews order. Per brick, voxels
//              are emitted in linear order z*64 + y*8 + x (x innermost) — the
//              cacher's nested bz/by/bx push order (VoxelSceneCacher.cpp:575-593)
//              is exactly the index the shader reads:
//                  brickData[brickIndex*512 + (z*64 + y*8 + x)]
//              (VoxelRayMarch.comp:193-194). Each word is the voxel's Material
//              component value, or 0 for an empty voxel slot.
//
//              NOTE — re-deriving brick bytes WITHOUT a dense grid:
//              the cacher re-queries its cached VoxelGrid by world position. A
//              ShellOctree has NO grid; its voxels live in `world` (a
//              GaiaVoxelWorld). We therefore query the world by world position:
//                  for each brick: gridOrigin = view.getLocalGridOrigin();
//                  for z,y,x: e = world.getEntityByWorldSpace(gridOrigin+offset);
//                             word = e ? world.getComponentValue<Material>(e) : 0
//              The shell is built with worldMin = (0,0,0) (ShellOctree.h:92), so
//              the brick LOCAL grid origin equals the WORLD grid coord, exactly
//              as in the cacher (which also builds at worldMin = 0). Morton keys
//              floor onto the integer grid (GaiaVoxelWorld.cpp:389), and shell
//              voxels are created at integer positions (ShellOctree.h:77), so the
//              integer-coord lookup is exact.
//
//   materials: GPUMaterial palette, stride 32 bytes (VoxelSceneCacher.h:88).
//              We reproduce the cacher's default 64-entry palette
//              (VoxelSceneCacher.cpp:414-451). materialsSize on the GPU is
//              materials.size()*sizeof(GPUMaterial) (VoxelSceneCacher.cpp:740).
//
//   config   : OctreeConfig, the 256-byte std140 UBO (VoxelSceneCacher.h:100-133,
//              shader VoxelRayMarch.comp:46-62). Fields filled per shell from the
//              octree's maxLevels / brickDepth / bounds
//              (VoxelSceneCacher.cpp:601-636).
//
// ===========================================================================
// PER-OCTREE BASE OFFSETS — THE CONTRACT (unbounded-count concatenation)
// ===========================================================================
// Concatenate() packs N octrees into ONE `nodes` buffer and ONE `bricks`
// buffer (verbatim append, in input order) and records, for octree k:
//   - configs[k].nodeArrayBase  = element offset of octree k's first node
//   - configs[k].brickArrayBase = element offset of octree k's first brick
// so the shader, when it selects octree k for an instance, indexes
//   childDescriptors[nodeArrayBase + localNodeIdx]
//   brickData[(brickArrayBase + localBrickIdx)*512 + voxelIdx].
// These two int32 bases live INSIDE OctreeConfig, in the named fields
// nodeArrayBase / brickArrayBase that were added to the struct tail. The tail
// is uploaded but was unused by the shader, so the struct stays byte-identical
// (exactly 432 B) and the existing shader UBO layout is unchanged.

#include "ShellOctree.h"      // ShellOctree, BuildShellOctree
#include "SdfBake.h"          // SdfBodyOctree, BakeRecipeToSdfWorld, BuildSdfBodyOctree
#include "SVOTypes.h"         // ChildDescriptor
#include "SVOBuilder.h"       // Octree / OctreeBlock
#include "LaineKarrasOctree.h"
#include "GaiaVoxelWorld.h"
#include "EntityBrickView.h"  // Baked-Perf M7 Task 7.2: getEntityFast bulk brick lookup
#include "VoxelComponents.h"  // Material, Density
#include "VoxelChannelFormat.h"  // ChannelDesc, kMaxChannels, SemanticId, FieldKind (Inc3 M1)
#include "Generated/BodyInstanceMotion.g.h"
#include "Generated/BodyInstance.g.h"
#include "Recipe/RecipeValues.h"
#include "Generated/RecipeFrame.g.hpp"
#include "TierRef.h"          // TierRef (Tiered-ESVO Inc2 M1 Task 1)

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>  // glm::scale / glm::translate

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace Vixen::SVO {

// ===========================================================================
// GPU structs (re-declared to match the cacher / shader byte layout exactly)
// ===========================================================================

/**
 * GPU material palette entry. MUST match CashSystem::GPUMaterial and the
 * shader's Material struct: 32 bytes (VoxelSceneCacher.h:81-88).
 */
struct GPUMaterial {
    float albedo[3];   // 12 bytes
    float roughness;   // 4 bytes
    float metallic;    // 4 bytes
    float emissive;    // 4 bytes
    float padding[2];  // 8 bytes
};
static_assert(sizeof(GPUMaterial) == 32, "GPUMaterial must be 32 bytes (matches the shader palette stride)");

/**
 * Octree configuration record (one per octree in the runtime-sized SSBO at binding 5).
 * `sizeof(OctreeConfig)` is the ARRAY STRIDE the GPU reads `configs[i]` with — it MUST
 * equal 432 bytes or indices >0 read garbage (see static_assert + the stride trap below).
 *
 * ===================== std140 UBO-ARRAY-STRIDE TRAP (fixed 2026-06-20) ============
 * The shader's element is laid out by std140, where an ARRAY OF SCALARS rounds each
 * element up to 16 bytes (vec4 alignment). The trailing `float _padding4_tail[14]`
 * therefore occupies 14*16 = 224 bytes (NOT 14*4 = 56), so the shader's whole
 * OctreeConfig element strides at **432 bytes** — verified from the compiled SPIR-V:
 *   OpDecorate %_arr_OctreeConfig_uint_3 ArrayStride 432
 *   OpDecorate %_arr_float_uint_14       ArrayStride 16
 * (The shader source's "14 * 4 = 56 B" comment is wrong — it ignores std140 scalar-
 * array padding.) BodyOctreeSceneNode uploads `std::array<OctreeConfig,3>` at THIS
 * struct's sizeof stride, so the C++ struct MUST also be 432 bytes: then configs[0]
 * (byte 0), configs[1] (byte 432), configs[2] (byte 864) all align with the shader.
 * A tighter sizeof (the old 256/260) put configs[1]/[2] before the shader's read
 * point → garbage localToWorld/worldToLocal → the AABB cull failed → every body with
 * octreeIndex>0 silently drew NOTHING (only octree 0, at base offset 0, rendered).
 *
 * The shader reads fields only at byte offsets 0..199 (the header ints, gridMin/Max,
 * the two mat4s, and nodeArrayBase@192 / brickArrayBase@196); bytes 200..431 are
 * pure pad it never touches, so the ONLY constraint on the tail is that it makes the
 * struct exactly 432 bytes. (The `worldGridSize` convenience field that used to trail
 * this struct was removed — it was write-only here; the live readers use the SEPARATE
 * CashSystem::OctreeConfig.) Do NOT change the offset of any field at <200; keep the
 * struct exactly 432 bytes so the array stride matches the shader.
 */
// OctreeConfig is generated from the canonical [GpuStruct] (Phase C). Its 432 B
// std430 layout + full sizeof/offsetof static_assert battery live in the generated
// header (included transitively via VoxelChannelFormat.h). ChannelDesc is aliased
// there too. All consumers keep the Vixen::SVO::OctreeConfig spelling.
using Vixen::Gpu::OctreeConfig;

// ============================================================================
// Inc2 Stored-SDF descriptor helpers (thin shims over named fields, Inc3 M1)
// ============================================================================
// These preserve the Inc2 public API so existing call sites in ConcatenateSdf,
// SerializeSdf, and test_soa_sdf_serialize.cpp continue to compile unchanged.

/// Format IDs for OctreeConfig::formatId (byte 200).
static constexpr uint32_t FORMAT_BINARY = 0u;  ///< binary ESVO path (default)
static constexpr uint32_t STORED_SDF    = 1u;  ///< Inc2 trilinear iso-surface path

// ============================================================================
// brickGridLookup sentinel encoding
// ============================================================================
// A cell of the dense grid→brick lookup table (brickGridLookup) holds either an
// allocated brickView index (0 .. brickCount-1) OR the single "no brick" sentinel
// kBrickUnalloc (0xFFFFFFFF). The GPU sampler returns a large positive distance for
// such a cell — legitimate defensive handling for genuinely out-of-grid / far-exterior
// samples. (Brick selection is OCCUPANCY-based — every active brick, interior or shell,
// is allocated — so a surface stencil never reaches into an unallocated interior brick;
// there is no sign-aware interior sentinel to distinguish.)
static constexpr uint32_t kBrickUnalloc = 0xFFFFFFFFu;  ///< no allocated brick
/// True if a brickGridLookup value is the "no brick" sentinel.
inline bool isBrickUnallocated(uint32_t v) {
    return v == kBrickUnalloc;
}

/// Read the formatId from the OctreeConfig tail (byte 200, now a named field).
inline uint32_t formatIdOf(const OctreeConfig& c) {
    return c.formatId;
}
/// Write formatId into the OctreeConfig tail.
inline void setFormatId(OctreeConfig& c, uint32_t id) {
    c.formatId = id;
}
/// Read the poolBrickBase (formerly sdfBrickArrayBase) from OctreeConfig (byte 208).
inline uint32_t sdfBrickArrayBaseOf(const OctreeConfig& c) {
    return c.poolBrickBase;
}
/// Write poolBrickBase (formerly sdfBrickArrayBase) into the OctreeConfig tail.
inline void setSdfBrickArrayBase(OctreeConfig& c, uint32_t base) {
    c.poolBrickBase = base;
}
/// Write bricksPerAxisSdf into the OctreeConfig tail (byte 204).
inline void setDescriptorBricksPerAxis(OctreeConfig& c, uint32_t bpa) {
    c.bricksPerAxisSdf = bpa;
}
/// Read the mipPoolBase (Sparse-Mip ESVO LOD Inc1 M1 Task 3) from OctreeConfig (byte 352).
inline uint32_t mipPoolBaseOf(const OctreeConfig& c) {
    return c.mipPoolBase;
}
/// Write mipPoolBase into the OctreeConfig tail.
inline void setMipPoolBase(OctreeConfig& c, uint32_t base) {
    c.mipPoolBase = base;
}
/// Read brickResident (Sparse-Mip ESVO LOD Inc1 M3 Task 7) from OctreeConfig (byte 356).
inline bool brickResidentOf(const OctreeConfig& c) {
    return c.brickResident != 0u;
}
/// Write brickResident into the OctreeConfig tail — per-tree binary residency
/// (§0 scope): 0 = bricksBuffer_ region allocated but not populated (mip-only),
/// 1 = fully uploaded. The shader's leaf-hit existence check reads this field
/// directly rather than hasBrick()/contourPointer, which stays valid regardless
/// of residency (M2 Task 4) and so cannot itself signal "not yet uploaded."
inline void setBrickResident(OctreeConfig& c, bool resident) {
    c.brickResident = resident ? 1u : 0u;
}
/// Read the tierRefTableBase (Tiered-ESVO Inc2 M1 Task 3) from OctreeConfig.
/// Element offset (in TierRef units) of this octree's own slice of the
/// concatenated ConcatenatedOctrees::tierRefTable — mirrors mipPoolBase's
/// convention exactly (0 == "no tier-ref entries before this offset", not
/// necessarily "this tree has no tier-ref entries" — the per-octree COUNT,
/// see ConcatenatedOctrees::tierRefCounts, is what a future traversal-restart
/// milestone would need to bound the slice, analogous to how mipPoolBase
/// alone does not bound a slice either — both rely on the shader knowing
/// where the NEXT tree's base starts, or a stored per-tree count).
inline uint32_t tierRefTableBaseOf(const OctreeConfig& c) {
    return c.tierRefTableBase;
}
/// Write tierRefTableBase into the OctreeConfig tail.
inline void setTierRefTableBase(OctreeConfig& c, uint32_t base) {
    c.tierRefTableBase = base;
}
/// Read the brickLookupBase (Baked-Perf M1 Task 1.1) from OctreeConfig.
/// Element offset (in brickLookup[] uint32 TABLE-ENTRY units, i.e. bpa^3
/// units — NOT bytes, NOT related to poolBrickBase's float-element units)
/// of this octree's own slice of the concatenated brickGridLookup table.
/// Mirrors mipPoolBase's/tierRefTableBase's convention, but is NOT
/// derivable from them: the brickLookup sub-table size is this octree's
/// OWN bpa^3 (a grid dimension), unrelated to nodeCount/brickCount. Before
/// this field existed, the shader assumed every concatenated octree shared
/// one uniform bpa and computed lookupBase = octreeIdx*bpa^3 with its OWN
/// bpa — wrong the instant octrees differ (Cornell mixes bpa=16 walls with
/// bpa=2 bodies), silently indexing garbage brickLookup entries for every
/// octree after the first mismatched one.
inline uint32_t brickLookupBaseOf(const OctreeConfig& c) {
    return c.brickLookupBase;
}
/// Write brickLookupBase into the OctreeConfig tail.
inline void setBrickLookupBase(OctreeConfig& c, uint32_t base) {
    c.brickLookupBase = base;
}

// Surface-Shell normals (VIXEN_SHELL_NORMALS): the generated OctreeConfig keeps
// its 64-byte tail reserved for additive payload metadata.  These helpers use
// three of those existing words rather than changing the generated ABI.  The
// values are float-element offsets in the compact shell channel pool:
//   _tailPad[1] = normal words' offset within one compact brick
//   _tailPad[2] = normal words per compact brick (256 for 512 oct8 pairs)
//   _tailPad[3] = 1 when this compact tree carries baked normals
inline uint32_t shellNormalOffsetFloatsOf(const OctreeConfig& c) {
    return c._tailPad[1];
}
inline uint32_t shellNormalStrideFloatsOf(const OctreeConfig& c) {
    return c._tailPad[2];
}
inline bool shellNormalsBakedOf(const OctreeConfig& c) {
    return c._tailPad[3] != 0u && c._tailPad[2] != 0u;
}
inline void setShellNormalDescriptor(OctreeConfig& c, uint32_t offsetFloats,
                                     uint32_t strideFloats, bool enabled) {
    c._tailPad[1] = offsetFloats;
    c._tailPad[2] = strideFloats;
    c._tailPad[3] = enabled ? 1u : 0u;
}

// Normal mip samples are appended to the existing MipSample stream (two
// MipSample units per node: xyz + coverage as four floats).  Word five is a
// separate ready bit because a valid first-tree base is zero.
inline uint32_t normalMipPoolBaseOf(const OctreeConfig& c) {
    return c._tailPad[4];
}
inline bool normalMipPoolBakedOf(const OctreeConfig& c) {
    return c._tailPad[5] != 0u;
}
inline void setNormalMipPoolDescriptor(OctreeConfig& c, uint32_t baseMipSamples, bool enabled) {
    c._tailPad[4] = baseMipSamples;
    c._tailPad[5] = enabled ? 1u : 0u;
}

// R502.2 sparse emitter power lane (EmitterPower.h) rides the same MipSample stream after the
// normal mips. Word seven is a separate ready bit because a valid first-tree base is zero.
inline uint32_t emitterPowerPoolBaseOf(const OctreeConfig& c) {
    return c._tailPad[6];
}
inline bool emitterPowerPoolBakedOf(const OctreeConfig& c) {
    return c._tailPad[7] != 0u;
}
inline void setEmitterPowerPoolDescriptor(OctreeConfig& c, uint32_t baseMipSamples, bool enabled) {
    c._tailPad[6] = baseMipSamples;
    c._tailPad[7] = enabled ? 1u : 0u;
}
/// Read traceBoundsMin (Baked-Perf M5 Task 5.1) from OctreeConfig (byte 32).
/// Conservative allocated-brick AABB minimum, in this octree's OWN normalized
/// [0,1]^3 local grid space (NOT world space). See the field's own schema doc
/// comment (codegen/config-schemas/OctreeConfig.cs) for the full contract,
/// including the backward-safe all-zero "no tighter bound" sentinel.
inline glm::vec3 traceBoundsMinOf(const OctreeConfig& c) {
    return glm::vec3(c.traceBoundsMinX, c.traceBoundsMinY, c.traceBoundsMinZ);
}
/// Read traceBoundsMax (Baked-Perf M5 Task 5.1) from OctreeConfig (byte 48).
inline glm::vec3 traceBoundsMaxOf(const OctreeConfig& c) {
    return glm::vec3(c.traceBoundsMaxX, c.traceBoundsMaxY, c.traceBoundsMaxZ);
}
/// Write traceBoundsMin/Max into the OctreeConfig header.
inline void setTraceBounds(OctreeConfig& c, const glm::vec3& boundsMin, const glm::vec3& boundsMax) {
    c.traceBoundsMinX = boundsMin.x; c.traceBoundsMinY = boundsMin.y; c.traceBoundsMinZ = boundsMin.z;
    c.traceBoundsMaxX = boundsMax.x; c.traceBoundsMaxY = boundsMax.y; c.traceBoundsMaxZ = boundsMax.z;
}
/// True if traceBoundsMin/Max hold a genuinely tighter bound than the full [0,1]^3
/// root (mirrors TraceWorld.glsl's getOctreeTraceBounds validity check exactly —
/// keep both in sync if either changes).
inline bool hasTightTraceBounds(const OctreeConfig& c) {
    const glm::vec3 bmin = traceBoundsMinOf(c);
    const glm::vec3 bmax = traceBoundsMaxOf(c);
    const bool valid = glm::all(glm::greaterThan(bmax, bmin)) &&
                        glm::all(glm::greaterThanEqual(bmin, glm::vec3(0.0f))) &&
                        glm::all(glm::lessThanEqual(bmax, glm::vec3(1.0f)));
    if (!valid) return false;
    return glm::any(glm::greaterThan(bmin, glm::vec3(0.0f))) ||
           glm::any(glm::lessThan(bmax, glm::vec3(1.0f)));
}
// ===========================================================================
// Serialized output
// ===========================================================================

/**
 * One ShellOctree serialized to CPU byte buffers, ready to upload.
 */
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Generated OctreeConfig alignment intentionally raises this CPU aggregate's alignment.
#endif
struct SerializedOctree {
    // Voxel order within a brick is z*64 + y*8 + x; one word (uint32 material id)
    // per voxel; 512 voxels per 8^3 brick => 2048 bytes/brick.
    static constexpr uint32_t kBrickStrideBytes = 512u * sizeof(uint32_t);  // 2048
    static constexpr uint32_t kVoxelsPerBrick = 512u;

    std::vector<uint8_t> nodes;           // ChildDescriptor array (stride 8)
    std::vector<uint8_t> bricks;          // 512*uint32 per brick (stride 2048)
    std::vector<uint8_t> materials;       // GPUMaterial palette (stride 32)
    OctreeConfig config{};

    // Inc3 M2 — Generic multi-channel SoA pool (emitSdf=true only):
    // Layout: channelPool[brick * brickStrideFloats + channelBaseFloats[c] + comp*512 + voxel]
    // Channels in canonical order: SDF(1 float), Color(3 floats), Roughness(1 float), ...
    std::vector<uint8_t> channelPool;     // brickCount * brickStrideFloats * sizeof(float)
    uint32_t channelCount     = 0;        // number of live channels
    uint32_t brickStrideFloats = 0;       // total floats per brick (sum over all channels)
    ChannelDesc channels[kMaxChannels]{};  // per-channel descriptors (channelBaseFloats packed inside)

    std::vector<uint8_t> brickGridLookup; // uint32[bricksPerAxis^3]: grid-coord→brickIndex,
                                          // 0xFFFFFFFF = unallocated brick.

    // Sparse-Mip ESVO LOD Inc1 M1 Task 3 — per-node, per-channel filtered mip
    // pool (bottom-up bake fill, MipBake.h::BakeMipPool). SoA layout mirrors
    // channelPool's read-by-semantic convention but at NODE granularity:
    //   mipPool[nodeIdx * channelCount + channelIdx] -> one packed MipSample
    //   (2 floats: value, coverage), stride sizeof(MipSample) bytes.
    // Empty (zero-size) unless the caller populates it via SetMipPool below —
    // M1's bake/serialize is opt-in per Task's own scope (existing SerializeSdf
    // callers are unaffected until they choose to call it).
    std::vector<uint8_t> mipPool;
    // Optional VIXEN_SHELL_NORMALS coarse-normal tail.  Each node consumes
    // 16 bytes (two MipSample units): xyz is the renormalized filtered normal
    // and w is the filtered coverage.  It is appended into the same GPU
    // binding as mipPool so the descriptor interface remains unchanged.
    std::vector<uint8_t> normalMipPool;
    // R502.2 sparse emitter power lane (EmitterPower.h): per-node emitted power plus
    // per-emissive-brick octant sums, appended after normalMipPool in the mip stream. Empty
    // for trees with no emissive voxel (zero cost, far-field bytes unchanged).
    std::vector<uint8_t> emitterPowerPool;

    // Deep-Field Mip Policy — anisotropic coarse mips (MipAnisoPool.h): a
    // fully ADDITIVE side pool, same SoA addressing as mipPool
    // (mipAnisoPool[nodeIdx * channelCount + channelIdx], stride
    // sizeof(MipAnisoSample) = 24 bytes) but populated ONLY for coarse
    // interior nodes (see MipAnisoPool.h's threshold-level parameter).
    // Empty unless the caller opts in via SerializeSdfWithAniso/
    // ConcatenateSdfWithAniso (MipBake.h) — existing mipPool consumers and
    // every other SerializeSdf/ConcatenateSdf* caller are byte-identical.
    std::vector<uint8_t> mipAnisoPool;

    // Tiered-ESVO Inc2 M1 Task 2 — this octree's own tier-crossing edges
    // (one TierRef per registered cross-tier leaf; §3.2). Unlike mipPool/
    // channelPool, this is NOT baked from the tree's existing geometry — it
    // is explicitly registered by a caller (M2's construction path adds
    // entries alongside marking a leaf's ChildDescriptor::farBit=1; this
    // milestone only provides the storage + concatenation bookkeeping).
    // Empty for every tree that has no tier-crossing leaves (today: all of
    // them — M2 has not shipped yet).
    std::vector<TierRef> tierRefs;

    uint32_t nodeCount = 0;   // == nodes.size() / sizeof(ChildDescriptor)
    uint32_t brickCount = 0;  // == bricks.size() / kBrickStrideBytes

    // Baked-Perf M7 Task 7.5: occupancy stats, accumulated for free during the
    // existing per-voxel serialize loop below (no extra pass over the octree).
    // occupiedVoxelCount / (brickCount * kVoxelsPerBrick) = voxel fill ratio
    // within allocated bricks; feeds the M8 dense-3D-texture-vs-ESVO per-body
    // decision (a dense texture only wins where fill ratio is near 1.0).
    uint32_t occupiedVoxelCount = 0;
    // Per-brick occupied-voxel count, parallel to bricks[]/channelPool (index i =
    // brick i's own count). Task 7.6 (brick dedup) needs this: occupiedVoxelCount
    // is a single body-wide SUM taken BEFORE dedup can ever run, so collapsing
    // duplicate bricks would silently inflate occupiedVoxelCount/brickCount's
    // ratio past 1.0 (the sum still reflects every ORIGINAL occurrence, but
    // brickCount shrinks to the deduplicated slot count) unless DedupBricks
    // recomputes the body-wide sum from only the KEPT bricks' own counts --
    // this per-brick array is what makes that recomputation exact rather than
    // an approximation. Empty unless populated by SerializeSdf below.
    std::vector<uint32_t> perBrickOccupiedVoxelCount;

    // Returns the channelBaseFloats for the given semantic (scans channels[]).
    // Returns 0xFFFFFFFFu if the semantic is not present.
    uint32_t channelBaseFloats(SemanticId sem) const {
        for (uint32_t i = 0; i < channelCount; ++i) {
            if (channels[i].semanticId == static_cast<uint32_t>(sem))
                return channels[i].channelBaseFloats;
        }
        return 0xFFFFFFFFu;
    }

    // Read a single float from the pool:
    //   brick  — brick index (0..brickCount-1)
    //   voxel  — voxel slot within brick (0..511, z*64+y*8+x order)
    //   comp   — component index within the channel's elemCount (0 for scalars)
    // Returns 0.0f if the semantic is not present.
    float readPoolVoxel(SemanticId sem, uint32_t brick, uint32_t voxel, uint32_t comp) const {
        const uint32_t base = channelBaseFloats(sem);
        if (base == 0xFFFFFFFFu) return 0.0f;
        const uint32_t floatIdx = brick * brickStrideFloats + base + comp * kVoxelsPerBrick + voxel;
        const size_t   byteOff  = static_cast<size_t>(floatIdx) * sizeof(float);
        if (byteOff + sizeof(float) > channelPool.size()) return 0.0f;
        float val = 0.0f;
        std::memcpy(&val, channelPool.data() + byteOff, sizeof(float));
        return val;
    }
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

/**
 * N ShellOctrees concatenated into shared node/brick buffers, plus per-octree
 * configs (carrying nodeArrayBase / brickArrayBase) and count tables.
 * Count is unbounded — the only limit is the memory budget applied by the baker.
 */
struct ConcatenatedOctrees {
    std::vector<uint8_t> nodes;      // octree0 nodes ++ octree1 nodes ++ ...
    std::vector<uint8_t> bricks;     // octree0 bricks ++ octree1 bricks ++ ...
    std::vector<uint8_t> materials;  // shared palette (identical across shells)

    // Inc3 M2 — Generic multi-channel SoA pool (populated by ConcatenateSdf; empty otherwise):
    std::vector<uint8_t> channelPool;     // octree0 pool ++ octree1 pool ++ ...
    std::vector<uint8_t> brickGridLookup; // octrees concatenated; each sub-table is
                                          // uint32[bpa^3] where bpa = bricksPerAxis.
                                          // Per-octree size varies; M3 uploads them separately.

    // Sparse-Mip ESVO LOD Inc1 M1 Task 3 — concatenated per-octree mip pools
    // (empty unless the caller populated each SerializedOctree::mipPool before
    // concatenation — see ConcatenateSdf).
    std::vector<uint8_t> mipPool;

    // Deep-Field Mip Policy — concatenated per-octree ADDITIVE aniso pools
    // (empty unless the caller populated each SerializedOctree::mipAnisoPool
    // before concatenation — see MipBake.h::ConcatenateSdfWithAniso). Uses
    // its OWN base offset (mipAnisoPoolBases below), NOT mipPoolBase — the
    // two pools have different per-node strides (2 floats vs 6 floats) so
    // they cannot share one base's arithmetic.
    std::vector<uint8_t> mipAnisoPool;
    // Per-octree element offset (MipAnisoSample units) into mipAnisoPool
    // above, mirroring configs[]/nodeCounts[]'s parallel-array convention
    // (kept OUT of OctreeConfig — that struct is kernel-codegen-generated,
    // see Generated/OctreeConfig.g.h; this pool stays host-side-only until a
    // shader-consumption slice adds a generated field for it).
    std::vector<uint32_t> mipAnisoPoolBases;

    // Tiered-ESVO Inc2 M1 Task 2 — concatenated per-octree tier-crossing
    // edges: octree0's tierRefs ++ octree1's tierRefs ++ ... , in the exact
    // order Concatenate/ConcatenateSdf iterate octrees, matching every other
    // pool's append convention. A tier-crossing leaf's ChildDescriptor::
    // contourPointer (§3.1, not touched by this milestone) indexes into this
    // tree's OWN slice, offset by OctreeConfig::tierRefTableBase (Task 3) —
    // exactly the poolBrickBase/mipPoolBase pattern.
    std::vector<TierRef> tierRefTable;

    std::vector<OctreeConfig> configs;    // per-octree config (size == count)
    std::vector<uint32_t>     nodeCounts; // per-octree node count
    std::vector<uint32_t>     brickCounts;// per-octree brick count
    std::vector<uint32_t>     tierRefCounts; // per-octree tier-ref-table entry count
    // Baked-Perf M7 Task 7.5: per-octree occupied-voxel count (mirrors brickCounts'
    // own per-octree convention) -- feeds the M8 per-body dense-texture decision.
    std::vector<uint32_t>     occupiedVoxelCounts;
    uint32_t count = 0;  // number of octrees packed (== configs.size())
};

/**
 * One affine transform stored as three 16-byte rows. This row-major 3x4 shape
 * has the same 12 floats and byte order as VkTransformMatrixKHR::matrix.
 */
struct alignas(16) Affine3x4Gpu {
    float rows[3][4] = {
        {1.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 1.0f, 0.0f},
    };
};
static_assert(sizeof(Affine3x4Gpu) == 48, "an affine 3x4 row matrix is 48 bytes");
static_assert(alignof(Affine3x4Gpu) == 16);

struct alignas(16) BodyInstanceTransformGpu {
    Affine3x4Gpu localToWorld{};
    Affine3x4Gpu worldToLocal{};
};
static_assert(sizeof(BodyInstanceTransformGpu) == 96,
              "the hot instance transform record is two packed 3x4 matrices");

// Each instance index selects one row of the existing material ring. Both
// argument generations live in the fenced frame, even with motion guides off.
inline constexpr uint32_t kUnknownRecipe = UINT32_MAX;
using BodyInstanceMaterialGpu = Vixen::Gpu::BodyInstance;

struct alignas(16) BodyInstanceGpu {
    BodyInstanceTransformGpu transform{};
    BodyInstanceMaterialGpu material{};
    Vixen::Gpu::BodyInstanceMotion motion{};
    RecipeValueRange values{};
    RecipeValueRange previousValues{};

    std::span<const float> Inputs(std::span<const float> host) const {
        return values.first <= host.size() && values.count <= host.size() - values.first
            ? host.subspan(values.first, values.count) : std::span<const float>{};
    }
};

// Normalized phase and two argument sets are producer inputs. The producer
// supplies a local sphere only when linear interpolation encloses the entire
// transition. Otherwise zero radius retains the authored parameter-range bound.
struct RecipeFrameState {
    std::vector<float> arguments;
    glm::vec3 center{};
    float radius = 0;
};

// Rotate two disjoint spans in the producer's input list. No body stores a
// pointer into that list, so a later append cannot invalidate a row.
inline bool AdvanceRecipeFrame(BodyInstanceGpu& instance, std::vector<float>& host, uint32_t frame,
                               const RecipeFrameState& start, const RecipeFrameState& end,
                               float phase, uint32_t continuousMask = ~0u) {
    auto& row = instance.material;
    if (!frame || !std::isfinite(phase) || (row.recipeFrame &&
        (row.recipeFrame == frame || frame - row.recipeFrame > 0x7fffffffu))) return false;
    // The C# callable runs once here per lane. Shaders consume only the result.
    using Vixen::Animation::FrameArgument;
    const auto count = start.arguments.size();
    if (count != end.arguments.size() || host.size() > UINT32_MAX || count > (UINT32_MAX - host.size()) / 2) return false;
    const auto prior = instance.Inputs(host);
    if (prior.size() != count) {
        const auto oldFirst = instance.values.first;
        instance.values = {static_cast<uint32_t>(host.size()), static_cast<uint32_t>(count)};
        const auto n = std::min(prior.size(), count);
        host.resize(host.size() + count);
        if (n) std::copy_n(host.data() + oldFirst, n, host.data() + instance.values.first);
    }
    auto& scratch = instance.previousValues;
    if (scratch.count != count || scratch.first > host.size() || count > host.size() - scratch.first ||
        (scratch.first < instance.values.first + count && instance.values.first < scratch.first + count)) {
        scratch = {static_cast<uint32_t>(host.size()), static_cast<uint32_t>(count)};
        host.resize(host.size() + count);
    }
    std::swap(instance.values, instance.previousValues);
    for (size_t i = 0; i < count; ++i) {
        const bool continuous = i < 32 ? ((continuousMask >> i) & 1u) : continuousMask == ~0u;
        host[instance.values.first + i] = FrameArgument(start.arguments[i], end.arguments[i], phase, continuous);
    }
    row.recipeBoundCenterX = FrameArgument(start.center.x, end.center.x, phase, 1u);
    row.recipeBoundCenterY = FrameArgument(start.center.y, end.center.y, phase, 1u);
    row.recipeBoundCenterZ = FrameArgument(start.center.z, end.center.z, phase, 1u);
    row.recipeBoundRadius = start.radius > 0 && end.radius > 0 &&
            std::isfinite(row.recipeBoundCenterX) && std::isfinite(row.recipeBoundCenterY) &&
            std::isfinite(row.recipeBoundCenterZ) && std::isfinite(start.radius) && std::isfinite(end.radius)
        ? FrameArgument(start.radius, end.radius, phase, 1u) : 0.0f;
    if (count && std::memcmp(host.data() + instance.previousValues.first,
                             host.data() + instance.values.first, count * sizeof(float)) != 0)
        instance.motion.valid = 0u; // Deformation needs a proof of surface correspondence.
    row.recipeFrame = frame;
    return true;
}

/** One edited row of the staged instance list (RE5 row delta). */
struct BodyInstanceRowDelta {
    uint32_t row = 0;
    BodyInstanceGpu instance{};
};
static_assert(offsetof(BodyInstanceGpu, material) == sizeof(BodyInstanceTransformGpu));

inline glm::mat4 ToMat4(const Affine3x4Gpu& affine) {
    glm::mat4 result(1.0f);
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 4; ++column) {
            result[column][row] = affine.rows[row][column];
        }
    }
    return result;
}

inline Affine3x4Gpu ToAffine3x4(const glm::mat4& matrix) {
    Affine3x4Gpu result{};
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 4; ++column) {
            result.rows[row][column] = matrix[column][row];
        }
    }
    return result;
}

inline Affine3x4Gpu ComposeAffine(const Affine3x4Gpu& parent, const Affine3x4Gpu& child) {
    return ToAffine3x4(ToMat4(parent) * ToMat4(child));
}

inline glm::vec3 TransformPoint(const Affine3x4Gpu& affine, const glm::vec3& point) {
    const float x = point.x;
    const float y = point.y;
    const float z = point.z;
    return {
        affine.rows[0][0] * x + affine.rows[0][1] * y + affine.rows[0][2] * z + affine.rows[0][3],
        affine.rows[1][0] * x + affine.rows[1][1] * y + affine.rows[1][2] * z + affine.rows[1][3],
        affine.rows[2][0] * x + affine.rows[2][1] * y + affine.rows[2][2] * z + affine.rows[2][3],
    };
}

inline glm::vec3 TransformVector(const Affine3x4Gpu& affine, const glm::vec3& vector) {
    const float x = vector.x;
    const float y = vector.y;
    const float z = vector.z;
    return {
        affine.rows[0][0] * x + affine.rows[0][1] * y + affine.rows[0][2] * z,
        affine.rows[1][0] * x + affine.rows[1][1] * y + affine.rows[1][2] * z,
        affine.rows[2][0] * x + affine.rows[2][1] * y + affine.rows[2][2] * z,
    };
}

inline glm::vec3 TransformNormalToWorld(const BodyInstanceTransformGpu& transform,
                                       const glm::vec3& localNormal) {
    const Affine3x4Gpu& inverse = transform.worldToLocal;
    return glm::normalize(glm::vec3(
        inverse.rows[0][0] * localNormal.x + inverse.rows[1][0] * localNormal.y + inverse.rows[2][0] * localNormal.z,
        inverse.rows[0][1] * localNormal.x + inverse.rows[1][1] * localNormal.y + inverse.rows[2][1] * localNormal.z,
        inverse.rows[0][2] * localNormal.x + inverse.rows[1][2] * localNormal.y + inverse.rows[2][2] * localNormal.z));
}

inline float MinimumAxisScale(const Affine3x4Gpu& affine) {
    const glm::vec3 xAxis(affine.rows[0][0], affine.rows[1][0], affine.rows[2][0]);
    const glm::vec3 yAxis(affine.rows[0][1], affine.rows[1][1], affine.rows[2][1]);
    const glm::vec3 zAxis(affine.rows[0][2], affine.rows[1][2], affine.rows[2][2]);
    return std::min({glm::length(xAxis), glm::length(yAxis), glm::length(zAxis)});
}

inline float MaximumAxisScale(const Affine3x4Gpu& affine) {
    const glm::vec3 xAxis(affine.rows[0][0], affine.rows[1][0], affine.rows[2][0]);
    const glm::vec3 yAxis(affine.rows[0][1], affine.rows[1][1], affine.rows[2][1]);
    const glm::vec3 zAxis(affine.rows[0][2], affine.rows[1][2], affine.rows[2][2]);
    return std::max({glm::length(xAxis), glm::length(yAxis), glm::length(zAxis)});
}

inline glm::vec3 traceBoundsWorldCenterOf(const OctreeConfig& config,
                                         const Affine3x4Gpu& instanceLocalToWorld,
                                         float worldGridSize) {
    const glm::vec3 localCenter = 0.5f * (traceBoundsMinOf(config) + traceBoundsMaxOf(config));
    return TransformPoint(instanceLocalToWorld, localCenter * worldGridSize);
}

inline void SetInstanceTransform(BodyInstanceGpu& instance, const glm::mat4& localToWorld) {
    instance.transform.localToWorld = ToAffine3x4(localToWorld);
    instance.transform.worldToLocal = ToAffine3x4(glm::inverse(localToWorld));
}

inline void SetInstanceTranslationScale(BodyInstanceGpu& instance, const glm::vec3& origin,
                                        float uniformScale) {
    const float inverseScale = 1.0f / uniformScale;
    Affine3x4Gpu& localToWorld = instance.transform.localToWorld;
    localToWorld.rows[0][0] = uniformScale;
    localToWorld.rows[0][1] = 0.0f;
    localToWorld.rows[0][2] = 0.0f;
    localToWorld.rows[0][3] = origin.x;
    localToWorld.rows[1][0] = 0.0f;
    localToWorld.rows[1][1] = uniformScale;
    localToWorld.rows[1][2] = 0.0f;
    localToWorld.rows[1][3] = origin.y;
    localToWorld.rows[2][0] = 0.0f;
    localToWorld.rows[2][1] = 0.0f;
    localToWorld.rows[2][2] = uniformScale;
    localToWorld.rows[2][3] = origin.z;

    Affine3x4Gpu& worldToLocal = instance.transform.worldToLocal;
    worldToLocal.rows[0][0] = inverseScale;
    worldToLocal.rows[0][1] = 0.0f;
    worldToLocal.rows[0][2] = 0.0f;
    worldToLocal.rows[0][3] = -origin.x * inverseScale;
    worldToLocal.rows[1][0] = 0.0f;
    worldToLocal.rows[1][1] = inverseScale;
    worldToLocal.rows[1][2] = 0.0f;
    worldToLocal.rows[1][3] = -origin.y * inverseScale;
    worldToLocal.rows[2][0] = 0.0f;
    worldToLocal.rows[2][1] = 0.0f;
    worldToLocal.rows[2][2] = inverseScale;
    worldToLocal.rows[2][3] = -origin.z * inverseScale;
}

inline void SetInstanceTranslationComponent(BodyInstanceGpu& instance, uint32_t axis, float value) {
    if (axis >= 3u) return;
    Affine3x4Gpu& localToWorld = instance.transform.localToWorld;
    localToWorld.rows[axis][3] = value;

    const glm::vec3 translation(localToWorld.rows[0][3], localToWorld.rows[1][3],
                                localToWorld.rows[2][3]);
    Affine3x4Gpu& worldToLocal = instance.transform.worldToLocal;
    for (uint32_t row = 0; row < 3u; ++row) {
        worldToLocal.rows[row][3] = -(
            worldToLocal.rows[row][0] * translation.x +
            worldToLocal.rows[row][1] * translation.y +
            worldToLocal.rows[row][2] * translation.z);
    }
}

inline void SetInstanceUniformScale(BodyInstanceGpu& instance, float uniformScale) {
    const Affine3x4Gpu& localToWorld = instance.transform.localToWorld;
    SetInstanceTranslationScale(instance,
        glm::vec3(localToWorld.rows[0][3], localToWorld.rows[1][3], localToWorld.rows[2][3]),
        uniformScale);
}

// ===========================================================================
// Implementation helpers
// ===========================================================================

namespace detail {

// Reproduce the cacher's default 64-entry material palette
// (VoxelSceneCacher.cpp:414-451). We only need indices 0..20 to be meaningful;
// the rest default to mid-grey, exactly as the cacher fills them.
inline std::vector<GPUMaterial> BuildDefaultMaterialPalette() {
    std::vector<GPUMaterial> m(64, GPUMaterial{{0.5f, 0.5f, 0.5f}, 0.5f, 0.0f, 0.0f, {0.0f, 0.0f}});
    m[0]  = {{0.8f, 0.8f, 0.8f}, 0.8f, 0.0f, 0.0f, {0.0f, 0.0f}};  // default white diffuse
    m[1]  = {{0.75f, 0.1f, 0.1f}, 0.9f, 0.0f, 0.0f, {0.0f, 0.0f}};  // red
    m[2]  = {{0.1f, 0.75f, 0.1f}, 0.9f, 0.0f, 0.0f, {0.0f, 0.0f}};  // green
    m[3]  = {{0.9f, 0.9f, 0.9f}, 0.9f, 0.0f, 0.0f, {0.0f, 0.0f}};  // white
    m[4]  = {{0.9f, 0.9f, 0.9f}, 0.9f, 0.0f, 0.0f, {0.0f, 0.0f}};
    m[5]  = {{0.9f, 0.9f, 0.9f}, 0.9f, 0.0f, 0.0f, {0.0f, 0.0f}};
    m[6]  = {{0.7f, 0.7f, 0.7f}, 0.9f, 0.0f, 0.0f, {0.0f, 0.0f}};
    m[7]  = {{0.3f, 0.3f, 0.3f}, 0.9f, 0.0f, 0.0f, {0.0f, 0.0f}};
    m[8]  = {{0.5f, 0.5f, 0.5f}, 0.5f, 0.0f, 0.0f, {0.0f, 0.0f}};
    m[9]  = {{0.5f, 0.5f, 0.5f}, 0.5f, 0.0f, 0.0f, {0.0f, 0.0f}};
    m[10] = {{0.8f, 0.7f, 0.5f}, 0.8f, 0.0f, 0.0f, {0.0f, 0.0f}};  // beige
    m[11] = {{0.4f, 0.6f, 0.8f}, 0.7f, 0.0f, 0.0f, {0.0f, 0.0f}};  // light blue
    m[19] = {{1.0f, 0.0f, 1.0f}, 0.0f, 0.0f, 0.0f, {0.0f, 0.0f}};  // debug magenta
    m[20] = {{1.0f, 1.0f, 0.9f}, 0.0f, 0.0f, 5.0f, {0.0f, 0.0f}};  // emissive light
    return m;
}

}  // namespace detail

// ===========================================================================
// Single-octree serialization
// ===========================================================================

// Both storage formats publish the same sparse payload index per grid cell.
inline void BuildBrickLookup(const Octree& tree, SerializedOctree& out,
                             glm::ivec3& brickCellMin, glm::ivec3& brickCellMax) {
    const int bpa = tree.bricksPerAxis;
    const uint32_t tableSize = static_cast<uint32_t>(bpa) *
                               static_cast<uint32_t>(bpa) *
                               static_cast<uint32_t>(bpa);
    std::vector<uint32_t> lookupTable(tableSize, 0xFFFFFFFFu);
    for (const auto& kv : tree.root->brickGridToBrickView) {
        const uint32_t key = kv.first;
        const uint32_t brickViewIdx = kv.second;
        const uint32_t gx = (key)       & 0x3FFu;
        const uint32_t gy = (key >> 10) & 0x3FFu;
        const uint32_t gz = (key >> 20) & 0x3FFu;
        const uint32_t flatIdx = gx
                               + gy * static_cast<uint32_t>(bpa)
                               + gz * static_cast<uint32_t>(bpa) * static_cast<uint32_t>(bpa);
        if (flatIdx < tableSize) {
            lookupTable[flatIdx] = brickViewIdx;
            brickCellMin.x = std::min(brickCellMin.x, static_cast<int>(gx));
            brickCellMin.y = std::min(brickCellMin.y, static_cast<int>(gy));
            brickCellMin.z = std::min(brickCellMin.z, static_cast<int>(gz));
            brickCellMax.x = std::max(brickCellMax.x, static_cast<int>(gx));
            brickCellMax.y = std::max(brickCellMax.y, static_cast<int>(gy));
            brickCellMax.z = std::max(brickCellMax.z, static_cast<int>(gz));
        }
    }

    out.brickGridLookup.resize(tableSize * sizeof(uint32_t));
    if (!lookupTable.empty()) {
        std::memcpy(out.brickGridLookup.data(), lookupTable.data(), out.brickGridLookup.size());
    }
}

inline SerializedOctree Serialize(const ShellOctree& shell) {
    if (!shell.octree || !shell.world) {
        throw std::runtime_error("ShellOctreeGpu::Serialize: shell missing octree or world");
    }
    const Octree* oct = shell.octree->getOctree();
    if (!oct || !oct->root) {
        throw std::runtime_error("ShellOctreeGpu::Serialize: octree has no root (call rebuild)");
    }

    SerializedOctree out;
    Vixen::GaiaVoxel::GaiaVoxelWorld& world = *shell.world;

    // --- nodes: raw ChildDescriptor array (VoxelSceneCacher.cpp:557-560).
    const std::vector<ChildDescriptor>& descriptors = oct->root->childDescriptors;
    out.nodeCount = static_cast<uint32_t>(descriptors.size());
    out.nodes.resize(descriptors.size() * sizeof(ChildDescriptor));
    if (!descriptors.empty()) {
        std::memcpy(out.nodes.data(), descriptors.data(), out.nodes.size());
    }

    // --- bricks: 512 uint32 per brick, voxel order z*64+y*8+x, queried by world
    //     position (VoxelSceneCacher.cpp:570-594; shader index L193-194).
    const std::vector<Vixen::GaiaVoxel::EntityBrickView>& brickViews = oct->root->brickViews;
    const int brickSide = oct->brickSideLength;  // 8
    out.brickCount = static_cast<uint32_t>(brickViews.size());

    std::vector<uint32_t> brickWords;
    brickWords.reserve(brickViews.size() * SerializedOctree::kVoxelsPerBrick);
    for (const Vixen::GaiaVoxel::EntityBrickView& view : brickViews) {
        const glm::ivec3 gridOrigin = view.getLocalGridOrigin();
        for (int bz = 0; bz < brickSide; ++bz) {
            for (int by = 0; by < brickSide; ++by) {
                for (int bx = 0; bx < brickSide; ++bx) {
                    const glm::vec3 worldPos(
                        static_cast<float>(gridOrigin.x + bx),
                        static_cast<float>(gridOrigin.y + by),
                        static_cast<float>(gridOrigin.z + bz));
                    uint32_t materialId = 0u;
                    const auto entity = world.getEntityByWorldSpace(worldPos);
                    if (world.exists(entity)) {
                        const auto mat = world.getComponentValue<Vixen::GaiaVoxel::Material>(entity);
                        materialId = mat.has_value() ? mat.value() : 0u;
                    }
                    brickWords.push_back(materialId);
                }
            }
        }
    }
    out.bricks.resize(brickWords.size() * sizeof(uint32_t));
    if (!brickWords.empty()) {
        std::memcpy(out.bricks.data(), brickWords.data(), out.bricks.size());
    }

    glm::ivec3 lo(std::numeric_limits<int>::max()), hi(std::numeric_limits<int>::min());
    BuildBrickLookup(*oct, out, lo, hi);

    // --- materials: the default palette (VoxelSceneCacher.cpp:414-451).
    const std::vector<GPUMaterial> palette = detail::BuildDefaultMaterialPalette();
    out.materials.resize(palette.size() * sizeof(GPUMaterial));
    std::memcpy(out.materials.data(), palette.data(), out.materials.size());

    // --- config: OctreeConfig per shell (VoxelSceneCacher.cpp:601-636).
    OctreeConfig& c = out.config;
    std::memset(&c, 0, sizeof(OctreeConfig));  // zero padding (Release-safe, cacher L603)

    const int maxLevels = oct->maxLevels;
    const int brickDepth = brickSide > 0
        ? static_cast<int>(std::lround(std::log2(static_cast<double>(brickSide))))
        : 3;

    c.esvoMaxScale = LaineKarrasOctree::ESVO_MAX_SCALE;
    c.userMaxLevels = maxLevels;
    c.brickDepthLevels = brickDepth;
    c.brickSize = 1 << brickDepth;

    c.minESVOScale = c.esvoMaxScale - c.userMaxLevels + 1;
    const int brickUserScale = c.userMaxLevels - c.brickDepthLevels;
    c.brickESVOScale = c.esvoMaxScale - (c.userMaxLevels - 1 - brickUserScale);
    c.bricksPerAxis = oct->bricksPerAxis;

    // World-grid extent the base octree's localToWorld scales by (matches cacher
    // WORLD_GRID_SIZE). Used below for the localToWorld/worldToLocal matrices; it is
    // NOT stored on OctreeConfig (the former trailing worldGridSize field was removed
    // to keep sizeof(OctreeConfig)==256 — see the struct's stride-trap note).
    constexpr float kWorldGridSize = 10.0f;

    // Binary shells use the conservative full root.
    c.traceBoundsMinX = 0.0f; c.traceBoundsMinY = 0.0f; c.traceBoundsMinZ = 0.0f;
    c.traceBoundsMaxX = 0.0f; c.traceBoundsMaxY = 0.0f; c.traceBoundsMaxZ = 0.0f;

    const glm::mat4 scaleMat = glm::scale(glm::mat4(1.0f), glm::vec3(kWorldGridSize));
    const glm::mat4 translateMat = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f));
    c.localToWorld = translateMat * scaleMat;
    c.worldToLocal = glm::inverse(c.localToWorld);

    // Single-octree: bases are zero (it is the only octree in its own buffers).
    c.nodeArrayBase = 0;
    c.brickArrayBase = 0;

    return out;
}

// ===========================================================================
// Tier-crossing leaf construction (Tiered-ESVO Inc2 M2 Task 4)
// ===========================================================================
//
// MarkLeafAsTierCrossing is the ONE, explicit opt-in a caller uses to turn an
// already-serialized leaf into a tier-crossing reference (farBit=1) instead of
// an ordinary brick leaf. This is deliberately a SEPARATE, additive path next
// to Serialize()/SerializeSdf() — every existing call path is completely
// unaffected (it still emits farBit=0 leaves exactly as before,
// SVORebuild.cpp:439,512); nothing here changes default tree-building
// behavior for anyone who does not call this function.
//
// Shape mirrors this file's own established "opt a tree into a special
// behavior via one small explicit call" convention (setBodyOctree,
// setSignedDistanceField, LaineKarrasOctree.h) — applied post-serialization,
// at leaf granularity, since a tier-crossing edge is a property of one
// specific leaf, not the whole tree.
//
// Usage: call Serialize()/SerializeSdf() as normal to get a SerializedOctree,
// then call this once per leaf you want to mark, identifying the leaf by the
// (parent descriptor index, octant) pair — the same addressing scheme
// existing tests already use to locate a specific leaf
// (test_mip_sample_bake.cpp's `leafToBrickView` key convention:
// `(parentDescriptorIndex << 3) | octant`). Registers a new TierRef entry in
// out.tierRefs and points the leaf's ChildDescriptor at it.
//
// childRootScaleHint (0-22, §3.1) is the child tree's own root ESVO scale —
// an intrinsic property of the CHILD octree's construction (its
// maxLevels/userToESVOScale mapping, LaineKarrasOctree.h:409), not something
// derivable from TierRef::childScale (a parent-local linear scale factor,
// a different quantity entirely — see TierRef.h §3.3). The caller must
// supply it explicitly, exactly as the plan's own Task 4 text specifies
// (`setTierCrossing(tierRefIndex, childRootScale)`).

// Tiered-ESVO Inc3 M5 Task 9: the marked leaf's OWN cell center, in the
// PARENT's local [1,2) frame, for a leaf that is a DIRECT CHILD OF THE ROOT
// (parentDescriptorIndex==0 — every tier-crossing demo fixture to date marks
// only root-level leaves). TierRef.h's own header requires childOriginLocal
// to be "the point that maps to the child's [1,2) frame center" (the SumTail
// composition's inverse, remapRayIntoChildFrame); for a root-level leaf that
// point is the LEAF'S OWN CENTER, at (1.25 or 1.75) per axis depending on
// the octant's bit (bit0=x,bit1=y,bit2=z; SVOTypes.h's mirroredToLocalOctant
// convention) — NEVER the constant (1.5,1.5,1.5), which is the ROOT CUBE'S
// shared CORNER, common to all 8 octants, not any one octant's center. Using
// that corner as childOriginLocal was the M5 root-caused defect: it makes
// the octant corner nearest (1.5,1.5,1.5) a SCALE-INVARIANT FIXED POINT (the
// remap maps it to 1.5 regardless of childScale) while the leaf's opposite
// corner races away proportionally to 1/childScale — a corner-anchored,
// non-concentric "wedge" collapse instead of a shrink centered on the leaf,
// with the far side immediately clipped by the child tree's own [1,2)
// domain boundary (hence the observed near-zero magnification and the
// silhouette saturating almost immediately below childScale==1.0).
inline glm::vec3 RootLeafOctantCenterLocal(int octant) {
    return glm::vec3(
        (octant & 1) ? 1.75f : 1.25f,
        (octant & 2) ? 1.75f : 1.25f,
        (octant & 4) ? 1.75f : 1.25f);
}

inline void MarkLeafAsTierCrossing(SerializedOctree& out,
                                   uint32_t parentDescriptorIndex,
                                   int octant,
                                   const TierRef& tierRef,
                                   uint8_t childRootScaleHint) {
    if (octant < 0 || octant > 7) {
        throw std::runtime_error("ShellOctreeGpu::MarkLeafAsTierCrossing: octant must be 0..7");
    }
    if (childRootScaleHint > 22) {
        throw std::runtime_error("ShellOctreeGpu::MarkLeafAsTierCrossing: childRootScaleHint must be 0..22");
    }
    const size_t descByteOffset = static_cast<size_t>(parentDescriptorIndex) * sizeof(ChildDescriptor);
    if (descByteOffset + sizeof(ChildDescriptor) > out.nodes.size()) {
        throw std::runtime_error("ShellOctreeGpu::MarkLeafAsTierCrossing: parentDescriptorIndex out of range");
    }

    ChildDescriptor parentDesc;
    std::memcpy(&parentDesc, out.nodes.data() + descByteOffset, sizeof(ChildDescriptor));
    if (!parentDesc.hasChild(octant) || !parentDesc.isLeaf(octant)) {
        throw std::runtime_error(
            "ShellOctreeGpu::MarkLeafAsTierCrossing: (parentDescriptorIndex, octant) is not an existing leaf child");
    }

    // Locate the CHILD descriptor this leaf occupies — the same addressing
    // SVORebuild.cpp's/SVOTraversal.cpp's leaf-hit path uses (leafDescIdx =
    // childPointer + totalInternalChildren [across the WHOLE valid set] +
    // leafChildrenBeforeThisOctant).
    const uint32_t totalInternal = static_cast<uint32_t>(std::popcount(
        static_cast<uint8_t>(parentDesc.validMask & ~parentDesc.leafMask)));
    uint32_t leafBefore = 0;
    for (int i = 0; i < octant; ++i) {
        if (parentDesc.hasChild(i) && parentDesc.isLeaf(i)) ++leafBefore;
    }
    const uint32_t leafDescIdx = parentDesc.childPointer + totalInternal + leafBefore;

    const size_t leafByteOffset = static_cast<size_t>(leafDescIdx) * sizeof(ChildDescriptor);
    if (leafByteOffset + sizeof(ChildDescriptor) > out.nodes.size()) {
        throw std::runtime_error("ShellOctreeGpu::MarkLeafAsTierCrossing: resolved leaf descriptor index out of range");
    }

    ChildDescriptor leafDesc;
    std::memcpy(&leafDesc, out.nodes.data() + leafByteOffset, sizeof(ChildDescriptor));

    const uint32_t tierRefIndex = static_cast<uint32_t>(out.tierRefs.size());
    leafDesc.setTierCrossing(tierRefIndex, childRootScaleHint);

    std::memcpy(out.nodes.data() + leafByteOffset, &leafDesc, sizeof(ChildDescriptor));
    out.tierRefs.push_back(tierRef);
}

// ===========================================================================
// SoA-SDF Serialize (Inc2 M2) — SdfBodyOctree → SerializedOctree with
//   channelPool + brickGridLookup + layout descriptor in OctreeConfig named fields.
// ===========================================================================

/**
 * Serialize one SdfBodyOctree into CPU byte buffers (material bricks + generic
 * multi-channel SoA pool + dense grid-lookup table + OctreeConfig with
 * Stored-SDF descriptor).
 *
 * Voxel order in the channelPool: identical to the material bricks loop —
 *   channelPool[brick * brickStrideFloats + channelBase + voxel] where voxel
 *   = z*64+y*8+x. Same z-outer, y-middle, x-inner order as the binary Serialize above.
 *
 * Dense grid→brick lookup (brickGridLookup):
 *   A flat uint32[bpa^3] table (bpa = oct->bricksPerAxis, read from Octree).
 *   GPU flat index:  brickX + brickY*bpa + brickZ*bpa^2
 *   Value: brickView index (0..brickCount-1), or 0xFFFFFFFF = unallocated.
 *   Built by inverting brickGridToBrickView (SVOBuilder.h:59-61):
 *     packed key = brickX | (brickY<<10) | (brickZ<<20)
 *
 * Layout descriptor (OctreeConfig named tail fields, sizeof = 432):
 *   byte 200 (formatId,       uint32): STORED_SDF (1u)
 *   byte 204 (bricksPerAxis,  uint32): bricks per axis of the octree
 *   byte 208 (poolBrickBase,  uint32): element offset (floats) of this octree's
 *                                      first brick in the shared channelPool
 *                                      (0 for single-octree; ConcatenateSdf
 *                                      updates per-octree)
 * M4's GLSL OctreeConfig must match these exact byte offsets.
 */
inline SerializedOctree SerializeSdf(const SdfBodyOctree& body) {
    if (!body.octree || !body.world) {
        throw std::runtime_error("ShellOctreeGpu::SerializeSdf: body missing octree or world");
    }
    const Octree* oct = body.octree->getOctree();
    if (!oct || !oct->root) {
        throw std::runtime_error("ShellOctreeGpu::SerializeSdf: octree has no root (call rebuild)");
    }

    SerializedOctree out;
    Vixen::GaiaVoxel::GaiaVoxelWorld& world = *body.world;

    // --- nodes: raw ChildDescriptor array (same as binary path)
    const std::vector<ChildDescriptor>& descriptors = oct->root->childDescriptors;
    out.nodeCount = static_cast<uint32_t>(descriptors.size());
    out.nodes.resize(descriptors.size() * sizeof(ChildDescriptor));
    if (!descriptors.empty()) {
        std::memcpy(out.nodes.data(), descriptors.data(), out.nodes.size());
    }

    // --- Channel table: the generated vocabulary owns the stored order and layout.
    //     Runtime recipe outputs are appended only when a recipe declares them. This keeps
    //     the no-output path byte-identical while allowing SEM_MATERIAL_ID and its sibling
    //     channels to reach the same generic pool used by the shader.
    std::array<const Recipe::RecipeOutputDescriptor*, kMaxChannels> storedOutputDescriptors{};
    std::array<const Recipe::RecipeOutputDescriptor*, kMaxChannels> outputDescriptors{};
    std::array<const RecipeOutputChannelSpec*, kMaxChannels> outputSpecs{};
    uint32_t outputChannelCount = 0u;
    for (const Recipe::RecipeOutputDescriptor& descriptor : body.recipeOutputSet.outputs) {
        const RecipeOutputChannelSpec* spec = FindRecipeOutputChannelForDescriptor(
            descriptor.channel, descriptor.materialSidecar || descriptor.emissionSidecar);
        if (spec == nullptr || spec->semantic == SEM_SDF) continue; // SDF is already stored.
        bool isStoredChannel = false;
        for (std::size_t storedIndex = 0; storedIndex < kStoredChannelSpecs.size(); ++storedIndex) {
            if (kStoredChannelSpecs[storedIndex].semantic != spec->semantic) continue;
            if (storedOutputDescriptors[storedIndex] == nullptr)
                storedOutputDescriptors[storedIndex] = &descriptor;
            isStoredChannel = true;
            break;
        }
        if (isStoredChannel) continue;
        bool duplicate = false;
        for (uint32_t i = 0; i < outputChannelCount; ++i)
            duplicate = duplicate || outputSpecs[i]->semantic == spec->semantic;
        if (duplicate) continue;
        if (kStoredChannelSpecs.size() + outputChannelCount >= kMaxChannels)
            throw std::runtime_error("ShellOctreeGpu::SerializeSdf: recipe output channels exceed kMaxChannels");
        outputDescriptors[outputChannelCount] = &descriptor;
        outputSpecs[outputChannelCount] = spec;
        ++outputChannelCount;
    }
    const uint32_t storedChannelCount = static_cast<uint32_t>(kStoredChannelSpecs.size());
    const uint32_t kNumChannels = storedChannelCount + outputChannelCount;

    // Build out.channels[] and compute brickStrideFloats.
    uint32_t runningBase = 0u;
    for (uint32_t ci = 0; ci < kNumChannels; ++ci) {
        const SemanticId semantic = ci < storedChannelCount
            ? kStoredChannelSpecs[ci].semantic
            : outputSpecs[ci - storedChannelCount]->semantic;
        const uint32_t elemCount = ci < storedChannelCount
            ? kStoredChannelSpecs[ci].elemCount
            : outputSpecs[ci - storedChannelCount]->elemCount;
        const uint32_t fieldKind = ci < storedChannelCount
            ? kStoredChannelSpecs[ci].fieldKind
            : outputSpecs[ci - storedChannelCount]->fieldKind;
        out.channels[ci].semanticId        = static_cast<uint32_t>(semantic);
        out.channels[ci].elemCount         = elemCount;
        out.channels[ci].channelBaseFloats = runningBase;
        out.channels[ci].fieldKind         = fieldKind;
        runningBase += elemCount * SerializedOctree::kVoxelsPerBrick;
    }
    out.channelCount      = kNumChannels;
    out.brickStrideFloats = runningBase;  // total floats per brick

    // --- bricks (material) + generic SoA pool: iterate brickViews in order.
    const std::vector<Vixen::GaiaVoxel::EntityBrickView>& brickViews = oct->root->brickViews;
    const int brickSide = oct->brickSideLength;  // 8
    out.brickCount = static_cast<uint32_t>(brickViews.size());

    std::vector<uint32_t> brickWords;
    brickWords.reserve(out.brickCount * SerializedOctree::kVoxelsPerBrick);

    // channelPool: brickCount * brickStrideFloats floats, zero-initialised.
    const size_t poolFloats = static_cast<size_t>(out.brickCount) * out.brickStrideFloats;
    std::vector<float> pool(poolFloats, 0.0f);

    // Task 7.6 (see the field's own header comment): per-brick occupied-voxel
    // counts, so DedupBricks can recompute an exact body-wide occupiedVoxelCount
    // from only the bricks it actually keeps.
    out.perBrickOccupiedVoxelCount.assign(out.brickCount, 0u);

    // Baked-Perf M7 Task 7.2 (audit F4): per-voxel lookup used to go through
    // world.getEntityByWorldSpace(worldPos) -- a float grid position re-derived via
    // MortonKey::fromPosition (float->Morton conversion) then a hash lookup, called
    // fresh for EVERY one of the 512 voxels/brick. A per-brick EntityBrickView built
    // once (over the brick's own INTEGER gridOrigin, matching its local grid frame
    // exactly) precomputes ONE Morton base in its constructor; getEntityFast() then
    // reaches each voxel via cheap integer Morton arithmetic (addLocalOffset) + a
    // direct-by-Morton hash lookup, skipping the float round-trip 512x per brick.
    // getBrickEntitiesInto/getEntityFast were previously zero-caller (dormant-work
    // inventory #4) -- this is byte-identical output (same entities, same order),
    // strictly a lookup-cost fix, not a behavior change.
    // brickSide == 1<<brickDepth (SVOBuilder.h's own brickSideLength convention);
    // EntityBrickView's integer-grid ctor wants the depth, not the side length.
    const uint8_t brickDepthForView = static_cast<uint8_t>(std::countr_zero(static_cast<unsigned>(brickSide)));
    for (uint32_t bi = 0; bi < out.brickCount; ++bi) {
        const Vixen::GaiaVoxel::EntityBrickView& view = brickViews[bi];
        const glm::ivec3 gridOrigin = view.getLocalGridOrigin();
        Vixen::GaiaVoxel::EntityBrickView fastView(world, gridOrigin, brickDepthForView);
        uint32_t voxelSlot = 0u;
        for (int bz = 0; bz < brickSide; ++bz) {
            for (int by = 0; by < brickSide; ++by) {
                for (int bx = 0; bx < brickSide; ++bx, ++voxelSlot) {
                    const auto entity = fastView.getEntityFast(bx, by, bz);
                    const bool alive  = world.exists(entity);
                    if (alive) {
                        ++out.occupiedVoxelCount;  // Task 7.5 occupancy stat
                        ++out.perBrickOccupiedVoxelCount[bi];  // Task 7.6: per-brick, for dedup recompute
                    }

                    // material brick (unchanged)
                    uint32_t materialId = 0u;
                    if (alive) {
                        const auto mat = world.getComponentValue<Vixen::GaiaVoxel::Material>(entity);
                        materialId = mat.has_value() ? mat.value() : 0u;
                    }
                    brickWords.push_back(materialId);

                    // Generic channel pool — write each channel in canonical order.
                    for (uint32_t ci = 0; ci < kNumChannels; ++ci) {
                        const uint32_t base = out.channels[ci].channelBaseFloats;
                        const uint32_t ec   = out.channels[ci].elemCount;
                        const bool isStored = ci < storedChannelCount;
                        SemanticId sem = isStored
                            ? kStoredChannelSpecs[ci].semantic
                            : outputSpecs[ci - storedChannelCount]->semantic;

                        if (!alive) {
                            // Leave zero (default) — no voxel here.
                            continue;
                        }

                        if (isStored && storedOutputDescriptors[ci] != nullptr) {
                            const Recipe::RecipeOutputDescriptor& descriptor = *storedOutputDescriptors[ci];
                            const float* outputValues = body.recipeOutputSet.sample(
                                gridOrigin + glm::ivec3(bx, by, bz));
                            if (outputValues != nullptr) {
                                for (uint32_t comp = 0; comp < ec; ++comp) {
                                    pool[bi * out.brickStrideFloats + base +
                                         comp * SerializedOctree::kVoxelsPerBrick + voxelSlot] =
                                        outputValues[descriptor.valueOffset + comp];
                                }
                            }
                        } else if (!isStored) {
                            const Recipe::RecipeOutputDescriptor& descriptor =
                                *outputDescriptors[ci - storedChannelCount];
                            const float* outputValues = body.recipeOutputSet.sample(
                                gridOrigin + glm::ivec3(bx, by, bz));
                            if (outputValues != nullptr) {
                                for (uint32_t comp = 0; comp < ec; ++comp) {
                                    pool[bi * out.brickStrideFloats + base +
                                         comp * SerializedOctree::kVoxelsPerBrick + voxelSlot] =
                                        outputValues[descriptor.valueOffset + comp];
                                }
                            }
                        } else if (sem == SEM_SDF) {
                            const auto den = world.getComponentValue<Vixen::GaiaVoxel::Density>(entity);
                            pool[bi * out.brickStrideFloats + base + voxelSlot] =
                                den.has_value() ? den.value() : 0.0f;
                        } else if (sem == SEM_COLOR) {
                            const auto col = world.getComponentValue<Vixen::GaiaVoxel::Color>(entity);
                            glm::vec3 cv(1.0f);
                            if (col.has_value()) cv = col.value();
                            // Color: 3 components, each occupying a full 512-voxel lane.
                            // comp*512 offsets: comp=0 → base+0..511, comp=1 → base+512..1023, etc.
                            for (uint32_t comp = 0; comp < ec; ++comp) {
                                pool[bi * out.brickStrideFloats + base + comp * kVoxelsPerBrick + voxelSlot] = cv[comp];
                            }
                        } else if (sem == SEM_ROUGHNESS) {
                            const auto rgh = world.getComponentValue<Vixen::GaiaVoxel::Roughness>(entity);
                            pool[bi * out.brickStrideFloats + base + voxelSlot] =
                                rgh.has_value() ? rgh.value() : 0.5f;
                        } else if (sem == SEM_EMISSION) {
                            // Sampled Lighting Inc3 M3: scalar emissive intensity.
                            // Missing default 0.0 (non-emissive) — the byte-identity
                            // escape hatch for scenes that never bake emission.
                            const auto emi = world.getComponentValue<Vixen::GaiaVoxel::EmissionIntensity>(entity);
                            pool[bi * out.brickStrideFloats + base + voxelSlot] =
                                emi.has_value() ? emi.value() : 0.0f;
                        }
                        (void)ec;  // suppress warning for single-elem channels
                    }
                }
            }
        }
    }

    out.bricks.resize(brickWords.size() * sizeof(uint32_t));
    if (!brickWords.empty()) {
        std::memcpy(out.bricks.data(), brickWords.data(), out.bricks.size());
    }
    out.channelPool.resize(poolFloats * sizeof(float));
    if (!pool.empty()) {
        std::memcpy(out.channelPool.data(), pool.data(), out.channelPool.size());
    }

    // --- materials: default palette
    const std::vector<GPUMaterial> palette = detail::BuildDefaultMaterialPalette();
    out.materials.resize(palette.size() * sizeof(GPUMaterial));
    std::memcpy(out.materials.data(), palette.data(), out.materials.size());

    // --- Dense grid→brick lookup: uint32[bpa^3]. Baked-Perf M5 Task 5.1: this SAME loop
    // already visits every ALLOCATED brick's grid cell (gx,gy,gz) exactly once -- the
    // cheapest possible place to also accumulate the conservative allocated-brick AABB
    // (traceBoundsMin/Max below) with no extra pass over the octree.
    glm::ivec3 brickCellMin(std::numeric_limits<int>::max());
    glm::ivec3 brickCellMax(std::numeric_limits<int>::min());
    BuildBrickLookup(*oct, out, brickCellMin, brickCellMax);
    const bool anyBrickAllocated = brickCellMin.x <= brickCellMax.x;

    // --- OctreeConfig (same header fields as binary Serialize)
    OctreeConfig& c = out.config;
    std::memset(&c, 0, sizeof(OctreeConfig));

    const int maxLevels = oct->maxLevels;
    const int brickDepth = brickSide > 0
        ? static_cast<int>(std::lround(std::log2(static_cast<double>(brickSide))))
        : 3;
    c.esvoMaxScale    = LaineKarrasOctree::ESVO_MAX_SCALE;
    c.userMaxLevels   = maxLevels;
    c.brickDepthLevels= brickDepth;
    c.brickSize       = 1 << brickDepth;
    c.minESVOScale    = c.esvoMaxScale - c.userMaxLevels + 1;
    const int brickUserScale = c.userMaxLevels - c.brickDepthLevels;
    c.brickESVOScale  = c.esvoMaxScale - (c.userMaxLevels - 1 - brickUserScale);
    c.bricksPerAxis   = oct->bricksPerAxis;

    // NOT FIXED IN M1 -- see M1 Progress Log entry. localToWorld's hardcoded uniform
    // kWorldGridSize=10.0 scale (ignoring the octree's own worldMin/worldMax) is a
    // genuine bug in isolation, but a dedicated investigation found it is currently a DE
    // FACTO load-bearing convention: application/main/source/graph/BuildRenderGraph.cpp
    // independently redeclares the identical `constexpr float kWorldGridSize = 10.0f;` in
    // 4 places (search that file for the symbol) and uses it to convert every baked
    // body's grid-space world position/extent (including light-tree cuts) into world
    // units via BodyInstanceGpu's separate worldPos/renderScale instancing layer -- NOT
    // via this localToWorld matrix, which the instanced shader path (TraceWorld.glsl)
    // treats as a fixed body-LOCAL [0,1]^3->[0,10]^3 frame, already de-instanced before
    // worldToLocal is ever applied. Changing this scale to the octree's real
    // worldMax-worldMin here without ALSO updating every one of those
    // BuildRenderGraph.cpp call sites in lockstep silently mis-sizes/mis-places every
    // demo body (Cornell walls, DDGI leak-gate, tier-crossing spheres) currently
    // rendered via the instanced path -- a regression far outside M1's zero-behavior-
    // change gate. Left as pre-existing behavior; flagged back to the plan owner as a
    // separate, larger cross-cutting fix (touches every scene authoring call site, not
    // just SDF bake) rather than silently expanding this plan.
    constexpr float kWorldGridSize = 10.0f;

    // Baked-Perf M5 Task 5.1: traceBoundsMin/Max is the conservative allocated-brick AABB
    // in this octree's OWN normalized [0,1]^3 local grid space (the SAME space the
    // worldToLocal-transformed ray occupies in TraceWorld.glsl's rayAABBIntersection cull,
    // and the space getOctreeTraceBounds's validity check clamps against) -- NOT world
    // space, and NOT the octree's raw bricksPerAxis grid-cell units. Each allocated brick
    // cell gx/gy/gz (accumulated in the grid->brick lookup loop just above) occupies
    // [gx/bpa, (gx+1)/bpa] along that axis (bpa bricks tile the full [0,1] cube), so the
    // tight bound over every allocated cell is [minCell/bpa, (maxCell+1)/bpa]. Zero brick
    // allocated (anyBrickAllocated==false, e.g. an empty/degenerate bake) leaves both
    // fields at the memset(0) default -- the documented backward-safe "no tighter bound"
    // sentinel, deliberately NOT a synthesized inverted/empty range that could misbehave
    // in the shader's cull math.
    if (anyBrickAllocated) {
        const float invBpa = 1.0f / static_cast<float>(oct->bricksPerAxis);
        const glm::vec3 tbMin = glm::vec3(brickCellMin) * invBpa;
        const glm::vec3 tbMax = glm::vec3(brickCellMax + glm::ivec3(1)) * invBpa;
        c.traceBoundsMinX = tbMin.x; c.traceBoundsMinY = tbMin.y; c.traceBoundsMinZ = tbMin.z;
        c.traceBoundsMaxX = tbMax.x; c.traceBoundsMaxY = tbMax.y; c.traceBoundsMaxZ = tbMax.z;
    }

    const glm::mat4 scaleMat = glm::scale(glm::mat4(1.0f), glm::vec3(kWorldGridSize));
    const glm::mat4 translateMat = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f));
    c.localToWorld = translateMat * scaleMat;
    c.worldToLocal = glm::inverse(c.localToWorld);

    c.nodeArrayBase  = 0;
    c.brickArrayBase = 0;

    // Stored-SDF layout descriptor: formatId, bricksPerAxis, poolBrickBase (=0 single-octree),
    // channelCount, brickStrideFloats, channels[].
    setFormatId(c, STORED_SDF);
    setDescriptorBricksPerAxis(c, static_cast<uint32_t>(oct->bricksPerAxis));
    setSdfBrickArrayBase(c, 0u);  // poolBrickBase; ConcatenateSdf sets per-octree value
    c.channelCount      = out.channelCount;
    c.brickStrideFloats = out.brickStrideFloats;
    for (uint32_t ci = 0; ci < out.channelCount && ci < kMaxChannels; ++ci) {
        c.channels[ci] = out.channels[ci];
    }

    return out;
}

// ===========================================================================
// Baked-Perf M7 Task 7.6 — brick dedup by reference (content-addressed pool)
// ===========================================================================
// DedupBricks: an OPT-IN post-process over an already-built SerializedOctree.
// Deliberately NOT folded into SerializeSdf/ConcatenateSdf/ConcatenateSdfWithMips
// themselves -- test_soa_sdf_serialize.cpp pins their output sizes exactly
// (BrickBufferSize, ConcatenateSdfBrickArrayBase, etc.), and every other caller of
// those functions across the demos/tests expects today's undeduplicated behavior.
// A caller that wants dedup calls this explicitly on the SerializedOctree BEFORE
// concatenation (dedup is scoped per-octree, matching brickGridLookup's own
// per-octree-local brickIdx addressing -- ConcatenateSdfWithMips's poolBrickBase
// prefix-sum bookkeeping is untouched, since it only ever sees `out.brickCount`
// as a black box after this runs).
//
// Mechanism: hash each brick's full payload -- the material word slice
// (bricks[i*512..(i+1)*512)) AND the channelPool slice
// (channelPool[i*brickStrideFloats..(i+1)*brickStrideFloats)), since BOTH
// contribute to what the shader reads for a given brickIdx (SEM_SDF/COLOR/
// ROUGHNESS/EMISSION via channelPool; material via bricks). Two bricks are
// interchangeable ONLY if every byte of both slices matches bit-for-bit --
// there is no addressing metadata inside a brick's own payload (base/scale/
// origin all live on the REFERENCING leaf's brickGridLookup entry + the
// octree-wide OctreeConfig, never inside the brick itself), so a payload-only
// hash is the complete and correct dedup key: nothing about how a brick is
// addressed changes when its slot is shared.
//
// Effect: compacts `out.bricks`/`out.channelPool` down to the unique-payload
// set, then rewrites every brickGridLookup[] entry that pointed at a removed
// duplicate to point at the surviving slot instead (leaves that referenced a
// duplicate keep their OWN grid-cell/addressing -- only the brickIdx they
// resolve to changes, exactly the "share the DATA, not the leaf's addressing"
// requirement). out.brickCount is updated to the deduplicated count.
//
// Returns the dedup ratio (originalBrickCount / dedupedBrickCount) for the
// caller to report; a ratio of 1.0 means no duplicates were found (safe
// no-op, not an error).
struct BrickDedupResult {
    uint32_t originalBrickCount = 0;
    uint32_t dedupedBrickCount  = 0;
    float dedupRatio() const {
        return dedupedBrickCount > 0
            ? static_cast<float>(originalBrickCount) / static_cast<float>(dedupedBrickCount)
            : 1.0f;
    }
};

inline BrickDedupResult DedupBricks(SerializedOctree& out) {
    BrickDedupResult result;
    result.originalBrickCount = out.brickCount;
    result.dedupedBrickCount  = out.brickCount;

    if (out.brickCount == 0) {
        return result;  // nothing to dedup
    }

    const size_t materialStrideBytes = SerializedOctree::kBrickStrideBytes;  // 2048 B (512 uint32)
    const size_t poolStrideFloats    = out.brickStrideFloats;
    const size_t poolStrideBytes     = poolStrideFloats * sizeof(float);

    // FNV-1a 64-bit over BOTH slices concatenated -- matches the existing
    // BakeArtifactKeyBuilder/GaiaVoxelWorld::BlockQueryKeyHash idiom already in
    // this codebase. Collision risk is negligible at this key's entropy (whole
    // multi-KB brick payloads); a false-positive hash match would need to ALSO
    // survive the byte-exact tie-break comparison below before two bricks are
    // ever actually merged, so a hash collision alone cannot silently corrupt
    // output -- it only costs an extra byte compare.
    auto hashBrick = [&](uint32_t brickIdx) -> uint64_t {
        uint64_t h = 0xcbf29ce484222325ULL;
        const uint8_t* matBytes = out.bricks.data() + static_cast<size_t>(brickIdx) * materialStrideBytes;
        for (size_t i = 0; i < materialStrideBytes; ++i) {
            h ^= static_cast<uint64_t>(matBytes[i]);
            h *= 0x100000001b3ULL;
        }
        const uint8_t* poolBytes = out.channelPool.data() + static_cast<size_t>(brickIdx) * poolStrideBytes;
        for (size_t i = 0; i < poolStrideBytes; ++i) {
            h ^= static_cast<uint64_t>(poolBytes[i]);
            h *= 0x100000001b3ULL;
        }
        return h;
    };

    auto bricksEqual = [&](uint32_t a, uint32_t b) -> bool {
        const uint8_t* matA = out.bricks.data() + static_cast<size_t>(a) * materialStrideBytes;
        const uint8_t* matB = out.bricks.data() + static_cast<size_t>(b) * materialStrideBytes;
        if (std::memcmp(matA, matB, materialStrideBytes) != 0) return false;
        const uint8_t* poolA = out.channelPool.data() + static_cast<size_t>(a) * poolStrideBytes;
        const uint8_t* poolB = out.channelPool.data() + static_cast<size_t>(b) * poolStrideBytes;
        return std::memcmp(poolA, poolB, poolStrideBytes) == 0;
    };

    // hash -> list of ALREADY-KEPT unique brick indices sharing that hash (handles
    // the rare hash-collision-but-different-payload case via the tie-break above).
    std::unordered_map<uint64_t, std::vector<uint32_t>> hashToKeptBricks;
    hashToKeptBricks.reserve(out.brickCount);

    // oldBrickIdx -> newBrickIdx (into the compacted array). A brick that is its
    // own first occurrence maps to its own new (compacted) slot; a duplicate maps
    // to the FIRST occurrence's new slot.
    std::vector<uint32_t> oldToNew(out.brickCount);
    std::vector<uint32_t> keptOldIndices;  // old indices of surviving (unique) bricks, in order
    keptOldIndices.reserve(out.brickCount);

    for (uint32_t oldIdx = 0; oldIdx < out.brickCount; ++oldIdx) {
        const uint64_t h = hashBrick(oldIdx);
        auto& candidates = hashToKeptBricks[h];
        uint32_t matchedNewIdx = kBrickUnalloc;
        for (uint32_t keptOld : candidates) {
            if (bricksEqual(oldIdx, keptOld)) {
                matchedNewIdx = oldToNew[keptOld];
                break;
            }
        }
        if (matchedNewIdx != kBrickUnalloc) {
            oldToNew[oldIdx] = matchedNewIdx;
        } else {
            const uint32_t newIdx = static_cast<uint32_t>(keptOldIndices.size());
            oldToNew[oldIdx] = newIdx;
            keptOldIndices.push_back(oldIdx);
            candidates.push_back(oldIdx);
        }
    }

    const uint32_t dedupedCount = static_cast<uint32_t>(keptOldIndices.size());
    if (dedupedCount == out.brickCount) {
        return result;  // no duplicates found -- leave everything untouched, ratio 1.0
    }

    // Compact bricks/channelPool down to the kept set, in kept order (stable --
    // each surviving brick's FIRST occurrence keeps its original relative order,
    // so any incidental ordering assumption elsewhere is preserved as much as
    // possible; nothing in the addressing scheme actually depends on brick order,
    // only on brickGridLookup[] resolving to the correct payload).
    std::vector<uint8_t> newBricks(static_cast<size_t>(dedupedCount) * materialStrideBytes);
    std::vector<uint8_t> newPool(static_cast<size_t>(dedupedCount) * poolStrideBytes);
    for (uint32_t newIdx = 0; newIdx < dedupedCount; ++newIdx) {
        const uint32_t oldIdx = keptOldIndices[newIdx];
        std::memcpy(newBricks.data() + static_cast<size_t>(newIdx) * materialStrideBytes,
                    out.bricks.data() + static_cast<size_t>(oldIdx) * materialStrideBytes,
                    materialStrideBytes);
        std::memcpy(newPool.data() + static_cast<size_t>(newIdx) * poolStrideBytes,
                    out.channelPool.data() + static_cast<size_t>(oldIdx) * poolStrideBytes,
                    poolStrideBytes);
    }
    out.bricks      = std::move(newBricks);
    out.channelPool = std::move(newPool);
    out.brickCount  = dedupedCount;

    // Task 7.5/7.6 interaction fix: occupiedVoxelCount was accumulated as a body-
    // wide SUM across every ORIGINAL brick occurrence (SerializeSdf, before this
    // function ever runs). Left as-is, it would still count every duplicate's
    // voxels even though only ONE copy of that payload survives -- silently
    // inflating occupiedVoxelCount/(brickCount*kVoxelsPerBrick) (the voxel FILL
    // ratio M8 reads) past 1.0 for any deduplicated body. Recompute it exactly
    // from only the KEPT bricks' own per-brick counts (compacted the same way as
    // bricks/channelPool above) rather than leaving a stale, now-wrong number.
    if (!out.perBrickOccupiedVoxelCount.empty()) {
        std::vector<uint32_t> newPerBrickCounts(dedupedCount);
        uint32_t recomputedTotal = 0;
        for (uint32_t newIdx = 0; newIdx < dedupedCount; ++newIdx) {
            const uint32_t oldIdx = keptOldIndices[newIdx];
            const uint32_t count = out.perBrickOccupiedVoxelCount[oldIdx];
            newPerBrickCounts[newIdx] = count;
            recomputedTotal += count;
        }
        out.perBrickOccupiedVoxelCount = std::move(newPerBrickCounts);
        out.occupiedVoxelCount = recomputedTotal;
    }

    // Rewrite brickGridLookup[]: every entry pointed at an OLD brickIdx; remap
    // through oldToNew so each leaf's grid-cell/addressing is untouched but now
    // resolves to the (possibly shared) COMPACTED slot.
    const size_t lookupCount = out.brickGridLookup.size() / sizeof(uint32_t);
    for (size_t i = 0; i < lookupCount; ++i) {
        uint32_t entry = 0;
        std::memcpy(&entry, out.brickGridLookup.data() + i * sizeof(uint32_t), sizeof(uint32_t));
        if (entry != kBrickUnalloc && entry < oldToNew.size()) {
            const uint32_t remapped = oldToNew[entry];
            std::memcpy(out.brickGridLookup.data() + i * sizeof(uint32_t), &remapped, sizeof(uint32_t));
        }
    }

    result.dedupedBrickCount = dedupedCount;
    return result;
}

// ===========================================================================
// Multi-octree concatenation (unbounded count)
// ===========================================================================

/**
 * Concatenate N ShellOctrees into shared node/brick buffers, recording each
 * octree's nodeArrayBase / brickArrayBase in its config (THE contract).
 * Count is unbounded.
 */
inline ConcatenatedOctrees Concatenate(const std::vector<const ShellOctree*>& octrees) {
    ConcatenatedOctrees cat;
    cat.count = static_cast<uint32_t>(octrees.size());
    cat.configs.resize(octrees.size());
    cat.nodeCounts.resize(octrees.size());
    cat.brickCounts.resize(octrees.size());
    cat.tierRefCounts.resize(octrees.size());

    uint32_t nodeBase = 0;   // running element offset into the node buffer
    uint32_t brickBase = 0;  // running brick offset into the brick buffer
    uint32_t tierRefBase = 0; // running element offset into the tier-ref table (Inc2 M1 Task 2)

    for (size_t k = 0; k < octrees.size(); ++k) {
        if (octrees[k] == nullptr) {
            throw std::invalid_argument("ShellOctreeGpu::Concatenate: null octree pointer");
        }
        SerializedOctree s = Serialize(*octrees[k]);

        // Record bases BEFORE appending, then stamp them into this octree's config.
        s.config.nodeArrayBase = static_cast<int32_t>(nodeBase);
        s.config.brickArrayBase = static_cast<int32_t>(brickBase);
        s.config.brickLookupBase = uint32_t(cat.brickGridLookup.size()/sizeof(uint32_t));
        cat.brickGridLookup.insert(cat.brickGridLookup.end(), s.brickGridLookup.begin(), s.brickGridLookup.end());
        // tierRefTableBase (Task 3): s.tierRefs is always empty via this plain
        // Serialize() path (no tier-crossing construction path exists yet, M2),
        // so this simply stamps the correct (currently-unused) base for every
        // tree, matching mipPoolBase's "0 == no pool" convention.
        setTierRefTableBase(s.config, tierRefBase);

        cat.configs[k] = s.config;
        cat.nodeCounts[k] = s.nodeCount;
        cat.brickCounts[k] = s.brickCount;
        cat.tierRefCounts[k] = static_cast<uint32_t>(s.tierRefs.size());

        cat.nodes.insert(cat.nodes.end(), s.nodes.begin(), s.nodes.end());
        cat.bricks.insert(cat.bricks.end(), s.bricks.begin(), s.bricks.end());
        cat.tierRefTable.insert(cat.tierRefTable.end(), s.tierRefs.begin(), s.tierRefs.end());

        // The palette is identical across shells; keep one shared copy.
        if (cat.materials.empty()) {
            cat.materials = std::move(s.materials);
        }

        nodeBase += s.nodeCount;
        brickBase += s.brickCount;
        tierRefBase += static_cast<uint32_t>(s.tierRefs.size());
    }

    return cat;
}

/**
 * Concatenate N SdfBodyOctrees into shared node/brick/channelPool buffers.
 * Records per-octree nodeArrayBase, brickArrayBase, and poolBrickBase
 * (OctreeConfig.poolBrickBase@208) for each octree. Count is unbounded.
 *
 * poolBrickBase is the ELEMENT offset (in float units) of each octree's
 * first brick in the concatenated channelPool buffer — mirrors the
 * brickArrayBase convention (VoxelSceneCacher.cpp:740 pattern).
 *
 * brickGridLookup: the per-octree lookup tables are appended in order.
 * Each sub-table is uint32[bpa^3] for that octree (bpa may differ if octrees
 * have different bricksPerAxis, though in practice they match). M3 uploads
 * them together; the poolBrickBase offset in the descriptor is sufficient
 * for the shader to index the right sub-table if sizes are equal.
 */
inline ConcatenatedOctrees ConcatenateSdf(const std::vector<const SdfBodyOctree*>& octrees) {
    ConcatenatedOctrees cat;
    cat.count = static_cast<uint32_t>(octrees.size());
    cat.configs.resize(octrees.size());
    cat.nodeCounts.resize(octrees.size());
    cat.brickCounts.resize(octrees.size());
    cat.tierRefCounts.resize(octrees.size());

    uint32_t nodeBase        = 0;   // running node element offset
    uint32_t brickBase       = 0;   // running brick offset
    uint32_t poolBase        = 0;   // running pool element offset (in floats)
    uint32_t tierRefBase     = 0;   // running tier-ref-table element offset (Inc2 M1 Task 2)
    uint32_t brickLookupBase = 0;   // running brickGridLookup element offset (Baked-Perf M1 Task 1.1)

    for (size_t k = 0; k < octrees.size(); ++k) {
        if (octrees[k] == nullptr) {
            throw std::invalid_argument("ShellOctreeGpu::ConcatenateSdf: null octree pointer");
        }
        SerializedOctree s = SerializeSdf(*octrees[k]);

        // Stamp bases into this octree's config BEFORE appending.
        // poolBase is the float-element offset of this octree's first brick in the pool.
        s.config.nodeArrayBase  = static_cast<int32_t>(nodeBase);
        s.config.brickArrayBase = static_cast<int32_t>(brickBase);
        setSdfBrickArrayBase(s.config, poolBase);  // poolBrickBase = poolBase
        // brickLookupBase: EXACT prefix sum over each octree's own bpa^3 (not a
        // uniform-bpa assumption — see brickLookupBaseOf's doc comment). s's own
        // sub-table size (just serialized above) is authoritative here.
        setBrickLookupBase(s.config, brickLookupBase);
        // mipPoolBase is intentionally left at its default (0): SerializeSdf
        // never populates mip pools (opt-in, see MipBake.h), and this plain
        // ConcatenateSdf does not bake them either — ConcatenateSdfWithMips
        // (MipBake.h) is the mip-aware sibling that stamps mipPoolBase and
        // appends cat.mipPool. Leaving it untouched here (rather than
        // advancing it against empty data) keeps mipPoolBase==0 meaningfully
        // "no mip pool" for every octree, matching cat.mipPool staying empty.
        // tierRefTableBase (Task 3): s.tierRefs is populated only by a caller
        // that explicitly registered cross-tier edges before calling
        // ConcatenateSdf (M2's construction path, not built yet) — stamping
        // the base here regardless keeps the field meaningful (0 == "no
        // tier-ref entries before this offset") the same way poolBrickBase/
        // mipPoolBase are always stamped even when their pools are empty.
        setTierRefTableBase(s.config, tierRefBase);

        cat.configs[k]     = s.config;
        cat.nodeCounts[k]  = s.nodeCount;
        cat.brickCounts[k] = s.brickCount;
        cat.tierRefCounts[k] = static_cast<uint32_t>(s.tierRefs.size());

        cat.nodes.insert(cat.nodes.end(),   s.nodes.begin(),   s.nodes.end());
        cat.bricks.insert(cat.bricks.end(), s.bricks.begin(),  s.bricks.end());
        cat.channelPool.insert(cat.channelPool.end(),
                               s.channelPool.begin(), s.channelPool.end());
        cat.brickGridLookup.insert(cat.brickGridLookup.end(),
                                   s.brickGridLookup.begin(), s.brickGridLookup.end());
        cat.tierRefTable.insert(cat.tierRefTable.end(), s.tierRefs.begin(), s.tierRefs.end());

        if (cat.materials.empty()) {
            cat.materials = std::move(s.materials);
        }

        nodeBase  += s.nodeCount;
        brickBase += s.brickCount;
        // poolBase advances by brickCount * brickStrideFloats (total floats per brick)
        poolBase  += s.brickCount * s.brickStrideFloats;
        tierRefBase += static_cast<uint32_t>(s.tierRefs.size());
        // brickLookupBase advances by THIS octree's own bpa^3 (its just-appended
        // sub-table's element count), not a uniform assumption across octrees.
        brickLookupBase += static_cast<uint32_t>(s.brickGridLookup.size() / sizeof(uint32_t));
    }

    return cat;
}

// ===========================================================================
// Instance packing
// ===========================================================================

/** Pack the hot local/world matrix pairs as one contiguous upload span. */
inline std::vector<uint8_t> PackInstanceTransforms(const std::vector<BodyInstanceGpu>& instances) {
    std::vector<uint8_t> bytes(instances.size() * sizeof(BodyInstanceTransformGpu));
    for (size_t i = 0; i < instances.size(); ++i) {
        std::memcpy(bytes.data() + i * sizeof(BodyInstanceTransformGpu),
                    &instances[i].transform, sizeof(BodyInstanceTransformGpu));
    }
    return bytes;
}

/** Pack the cold material/provider/recipe rows as one contiguous upload span. */
inline std::vector<uint8_t> PackInstanceMaterials(const std::vector<BodyInstanceGpu>& instances) {
    std::vector<uint8_t> bytes(instances.size() * sizeof(BodyInstanceMaterialGpu));
    for (size_t i = 0; i < instances.size(); ++i) {
        std::memcpy(bytes.data() + i * sizeof(BodyInstanceMaterialGpu),
                    &instances[i].material, sizeof(BodyInstanceMaterialGpu));
    }
    return bytes;
}

}  // namespace Vixen::SVO
