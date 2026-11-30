#pragma once
// ============================================================================
// SdfBake.h — Bake an SdfRecipes recipe into a GaiaVoxelWorld of narrow-band
// SDF voxels (Density = signed distance), then build a LaineKarrasOctree over
// those voxels. Inc2 M1 CPU path.
//
// OWNERSHIP: same pattern as ShellOctree.h — the bundle owns world + registry;
// octree is declared LAST so it destructs FIRST (before the pointers it holds).
// ============================================================================
#include "SdfRecipes.h"
#include "GaiaVoxelWorld.h"
#include "VoxelComponents.h"
#include "AttributeRegistry.h"
#include "LaineKarrasOctree.h"
#include "Recipe/SdfRecipeEval.h"
#include "Recipe/generated/RecipeSimd.g.hpp"
#include "VoxelChannelFormat.h"

#include <glm/glm.hpp>
#include <array>
#include <memory>
#include <optional>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
#include <functional>

// This header (and SdfRecipes.h it includes) uses std::max/glm::min/glm::max heavily. When
// included after <windows.h> (pulled in transitively on the Windows build via Vulkan/GTest),
// the `min`/`max`/`abs` function-like macros mangle every `std::max(`/`glm::min(` into a
// syntax error. NOMINMAX only helps before windows.h is seen, which a header cannot guarantee,
// so drop the macros outright — no C++ code wants them. Same convention as GpuTraversalMirror.h.
#undef min
#undef max
#undef abs

namespace Vixen::SVO {

// Dense, recipe-local sidecar for schema-declared output channels. It is kept next to the
// baked world so CPU/oracle tests can inspect every output without inventing a second recipe
// evaluator or a material-specific bake path.
struct BakedRecipeOutputSet {
    int resolution = 0;
    std::uint32_t valueCount = 0;
    std::vector<Recipe::RecipeOutputDescriptor> outputs;
    std::vector<float> values;

    const float* sample(const glm::ivec3& gridPosition) const {
        if (resolution <= 0 || valueCount == 0u ||
            gridPosition.x < 0 || gridPosition.y < 0 || gridPosition.z < 0 ||
            gridPosition.x >= resolution || gridPosition.y >= resolution || gridPosition.z >= resolution)
            return nullptr;
        const std::size_t cell =
            (static_cast<std::size_t>(gridPosition.z) * static_cast<std::size_t>(resolution) +
             static_cast<std::size_t>(gridPosition.y)) * static_cast<std::size_t>(resolution) +
            static_cast<std::size_t>(gridPosition.x);
        const std::size_t offset = cell * valueCount;
        return offset + valueCount <= values.size() ? values.data() + offset : nullptr;
    }
};

// Adapts the generated SIMD output-set evaluator to BakeSdfWorld's existing batched distance
// interface while retaining all declared output values in a generic per-grid sidecar.
class RecipeOutputSetBakeEvaluator {
public:
    RecipeOutputSetBakeEvaluator(const Recipe::LoweredRecipeProgram& program,
                                 const glm::vec3& center, int resolution,
                                 float recipeUnitsPerVoxel = 1.0f)
        : program_(&program), center_(center), recipeUnitsPerVoxel_(recipeUnitsPerVoxel) {
        if (resolution <= 0) throw std::invalid_argument("recipe output bake resolution must be positive");
        if (!(recipeUnitsPerVoxel_ > 0.0f) || !std::isfinite(recipeUnitsPerVoxel_))
            throw std::invalid_argument("recipe output bake scale must be finite and positive");
        outputSet_.resolution = resolution;
        outputSet_.valueCount = static_cast<std::uint32_t>(program.OutputValueCount());
        if (outputSet_.valueCount == 0u || outputSet_.valueCount > 64u)
            throw std::invalid_argument("generated recipe output-set width is outside the evaluator limit");
        outputSet_.outputs.reserve(program.OutputCount());
        for (std::size_t index = 0; index < program.OutputCount(); ++index) {
            const auto& descriptor = program.OutputAt(index);
            const RecipeOutputChannelSpec* channel = FindRecipeOutputChannelForDescriptor(
                descriptor.channel, descriptor.materialSidecar || descriptor.emissionSidecar);
            if (channel == nullptr || channel->elemCount != descriptor.elementCount)
                throw std::invalid_argument("generated recipe output descriptor has no matching channel schema");
            if (channel->fieldKind == FK_DISTANCE) {
                if (descriptor.elementCount != 1u)
                    throw std::invalid_argument("generated distance output must be scalar");
                distanceOffset_ = descriptor.valueOffset;
            }
            outputSet_.outputs.push_back(descriptor);
        }
        if (distanceOffset_ == kMissingOffset)
            throw std::invalid_argument("generated recipe output set has no declared distance channel");
        const std::size_t cells = static_cast<std::size_t>(resolution) *
                                  static_cast<std::size_t>(resolution) *
                                  static_cast<std::size_t>(resolution);
        outputSet_.values.assign(cells * outputSet_.valueCount, 0.0f);
    }

    void eval4(const glm::vec3* points, std::size_t count, float* distances) {
        alignas(16) glm::vec3 localPoints[4]{};
        for (std::size_t lane = 0; lane < 4; ++lane)
            localPoints[lane] = (points[lane] - center_) * recipeUnitsPerVoxel_;

        alignas(16) std::array<float, 64u * 4u> outputs{};
        std::string error;
        if (!program_->EvaluateOutputSet4(localPoints, outputs.data(), outputs.size(), nullptr, &error))
            throw std::runtime_error("generated recipe output evaluation failed: " + error);

        for (std::size_t lane = 0; lane < count; ++lane) {
            distances[lane] = outputs[static_cast<std::size_t>(distanceOffset_) * 4u + lane] /
                              recipeUnitsPerVoxel_;
            const glm::ivec3 gridPosition(
                static_cast<int>(std::lround(points[lane].x)),
                static_cast<int>(std::lround(points[lane].y)),
                static_cast<int>(std::lround(points[lane].z)));
            const float* cell = outputSet_.sample(gridPosition);
            if (cell == nullptr) continue;
            const std::size_t cellOffset = static_cast<std::size_t>(cell - outputSet_.values.data());
            for (std::uint32_t value = 0; value < outputSet_.valueCount; ++value) {
                float outputValue = outputs[static_cast<std::size_t>(value) * 4u + lane];
                if (value == distanceOffset_) outputValue /= recipeUnitsPerVoxel_;
                outputSet_.values[cellOffset + value] = outputValue;
            }
        }
    }

    BakedRecipeOutputSet takeOutputSet() && { return std::move(outputSet_); }

private:
    static constexpr std::uint8_t kMissingOffset = std::numeric_limits<std::uint8_t>::max();
    const Recipe::LoweredRecipeProgram* program_ = nullptr;
    glm::vec3 center_{0.0f};
    std::uint8_t distanceOffset_ = kMissingOffset;
    float recipeUnitsPerVoxel_ = 1.0f;
    BakedRecipeOutputSet outputSet_;
};

// ---------------------------------------------------------------------------
// SdfBakeResult — world + registry of narrow-band SDF voxels (no octree yet).
// sampleStored queries the world at an integer grid position.
// ---------------------------------------------------------------------------
struct SdfBakeResult {
    std::unique_ptr<Vixen::GaiaVoxel::GaiaVoxelWorld> world;
    std::unique_ptr<AttributeRegistry> registry;
    int n = 0;        // Grid side length; integer grid coordinates are voxel centres
    glm::vec3 center{0.0f};
    BakedRecipeOutputSet recipeOutputSet;

    // Fetches the baked Density at one integer grid cell. This is a storage
    // lookup for interpolation stencils, not a fractional-position reconstruction.
    // Returns nullopt if that cell is outside the narrow band (unallocated).
    std::optional<float> sampleStored(const glm::vec3& gridPos) const;

    // Reconstruct the stored field at a fractional grid position using the same
    // 8-corner trilinear weights as StoredSdf.glsl. Returns nullopt when any
    // stencil corner is outside the allocated narrow band.
    std::optional<float> sampleStoredTrilinear(const glm::vec3& gridPos) const;
};

// ---------------------------------------------------------------------------
// BakeRecipeToSdfWorld
//
// Occupancy-based SDF, sparse at the BRICK level (occupancy fix — supersedes the
// old Inc2 M6 thin-band criterion):
//   1. A brick (brickDepth → 8^3 cells) is OCCUPIED if any of its cells is inside
//      the solid OR within the surface band (evalSdf <= bandVoxels) — i.e. it holds
//      interior AND surface-shell bricks, not just the shell.
//   2. Every cell of an ACTIVE (occupied + 1-brick dilation) brick gets a voxel
//      entity carrying the TRUE signed distance (Density), Color, Roughness, Material.
//   3. Non-occupied exterior bricks (beyond the band) get no voxels → the octree
//      skips them. The old |evalSdf| <= band predicate dropped a body's deep-interior
//      bricks (SDF interior holes); the occupancy predicate fills the whole solid.
//
// Why fully populate active bricks (not just band cells): the GPU trilinear march
// (StoredSdf.glsl) samples the SDF across a whole leaf brick. If non-band cells in
// an allocated brick were left empty, ShellOctreeGpu::SerializeSdf packs them as
// 0.0 — a FALSE iso-surface (sd==0) that the per-brick march hits as brick-shaped
// facets. Storing the real SDF over the entire active brick makes the field a
// correct, hole-free signed distance inside every allocated brick. Buffer sizes are
// unchanged: SerializeSdf always reserves 512 floats per brick; this just fills the
// zeros with real distances.
//
// The AttributeRegistry keys mirror ShellOctree.h ("density" Float key + "color"
// Vec3 attribute), so the same SVORebuild / ShellOctreeGpu pipeline consumes the
// result unchanged.
// ---------------------------------------------------------------------------
// Default emission-eval: every voxel is non-emissive (0.0). Passed as
// BakeSdfWorld's default EmitFn so every existing call site (BakeRecipeToSdfWorld,
// BakeRecipeInstructionsToSdfWorld) stays byte-identical — the M3 gate scene is
// the only caller that supplies a real emission function.
inline float NoEmission(const glm::vec3&) { return 0.0f; }

// Default per-voxel color: smooth RGB bands varying across the grid (visible
// per-voxel variation, a debug-friendly default). Passed as BakeSdfWorld's
// default ColorFn so every existing call site stays byte-identical (this exact
// formula is asserted by test_body_instance_raymarch_render.cpp). A caller that
// wants a FLAT authored color (e.g. the Cornell box's per-wall tint) passes its
// own ColorFn instead — the per-voxel rainbow is only a default, not a
// requirement of the bake.
inline glm::vec3 DefaultBandColor(const glm::vec3& p) {
    return 0.5f + 0.5f * glm::cos(glm::vec3(p.x, p.y, p.z) * 0.12f
                                  + glm::vec3(0.0f, 2.094f, 4.188f));
}

template<class EvalFn>
inline void EvalSdfBatch4(EvalFn& eval, const glm::vec3* points,
                          std::size_t count, float* values) {
    if constexpr (requires { eval.eval4(points, count, values); }) {
        eval.eval4(points, count, values);
    } else {
        for (std::size_t lane = 0; lane < count; ++lane)
            values[lane] = eval(points[lane]);
    }
}

// Filter under-resolved detail over one voxel footprint before storing it. The
// two-point Gauss-Legendre rule on each axis gives eight symmetric samples at
// +/-1/(2*sqrt(3)); affine distance fields (notably planes) therefore retain
// their exact centre value. Broad, low-curvature surfaces also keep their exact
// centre sample: the filter is blended in only when its footprint average
// materially differs from that sample, which identifies curvature/detail at or
// below the voxel scale. The filter preserves the footprint average's smoothing
// contribution, including the sub-voxel sign transition that the stored bake
// accuracy contract relies on.
template<class EvalFn>
inline float FilterSubVoxelDistanceAtGridCenter(EvalFn& eval,
                                                const glm::vec3& gridCenter,
                                                float centerDistance) {
    constexpr float kFilterBand = 1.5f;
    constexpr float kGaussOffset = 0.28867513459481287f; // 1 / (2 * sqrt(3))
    constexpr float kCorrectionStart = 0.0625f;
    constexpr float kCorrectionFull = 0.25f;
    if (std::abs(centerDistance) >= kFilterBand) return centerDistance;

    std::array<glm::vec3, 8> footprintPoints{};
    std::array<float, 8> footprintDistances{};
    std::size_t sampleIndex = 0;
    constexpr std::array<float, 2> kGaussSigns{-1.0f, 1.0f};
    for (float zSign : kGaussSigns)
        for (float ySign : kGaussSigns)
            for (float xSign : kGaussSigns) {
                const glm::vec3 offset(xSign * kGaussOffset,
                                       ySign * kGaussOffset,
                                       zSign * kGaussOffset);
                footprintPoints[sampleIndex++] = gridCenter + offset;
            }
    for (std::size_t batch = 0; batch < footprintPoints.size(); batch += 4)
        EvalSdfBatch4(eval, footprintPoints.data() + batch, 4,
                      footprintDistances.data() + batch);
    float footprintAverage = 0.0f;
    for (float distance : footprintDistances) footprintAverage += distance;
    footprintAverage *= 0.125f;

    const float correction = std::abs(footprintAverage - centerDistance);
    const float t = glm::clamp((correction - kCorrectionStart) /
                               (kCorrectionFull - kCorrectionStart), 0.0f, 1.0f);
    const float weight = t * t * (3.0f - 2.0f * t);
    return centerDistance + (footprintAverage - centerDistance) * weight;
}

// ---------------------------------------------------------------------------
// BakeSdfWorld — eval-callable core (P2.1 M1).
//
// Two-pass narrow-band bake. EvalFn: float(glm::vec3 gridPos).
// Color/roughness synthesis is unchanged from the original analytic path.
// EmitFn: float(glm::vec3 gridPos) -> emissive intensity (Sampled Lighting
// Inc3 M3); defaults to NoEmission so pre-M3 callers are unaffected.
//
// bakeRegion (SDF Bake Box-Tight Region M1): optional per-axis extent the two
// bake passes actually iterate over, defaulting to glm::ivec3(n) -- today's
// unconditional [0,n)^3 cube on every axis, byte-identical for every existing
// caller that doesn't pass this. A caller whose true geometry is thin on one
// axis (e.g. a wall) can pass a tighter (thinAxis, wide, wide) region so the
// two bake passes (occupancy scan + full-brick population) never touch, and
// therefore never allocate, bricks outside the body's real extent -- those
// stay in the octree builder's default "unallocated" state. bakeRegion must be
// <= glm::ivec3(n) on every axis (the occupancy/active arrays are still sized
// by the FULL n-cube's bricksPerAxis, since the octree remains a cube grid per
// its own descent contract -- see BuildSdfBodyOctree; only which bricks WITHIN
// that cube get baked changes).
// ---------------------------------------------------------------------------
template<class EvalFn, class EmitFn = float(*)(const glm::vec3&),
         class ColorFn = glm::vec3(*)(const glm::vec3&)>
inline SdfBakeResult BakeSdfWorld(EvalFn&& eval, const glm::vec3& center,
                                  int n, float bandVoxels, int brickDepth = 3,
                                  EmitFn&& emit = NoEmission,
                                  ColorFn&& colorFn = DefaultBandColor,
                                  glm::ivec3 bakeRegion = glm::ivec3(0)) {
    SdfBakeResult r;
    r.n      = n;
    r.center = center;

    // Default-preserving: bakeRegion=(0,0,0) (the type's zero-init default, never a
    // meaningful caller-supplied region) means "today's behavior" -- the full [0,n)^3
    // cube. Clamp to [1,n] per axis so a caller-supplied region can never read/write
    // outside the allocated bricksPerAxis^3 occupancy arrays below.
    if (bakeRegion == glm::ivec3(0)) bakeRegion = glm::ivec3(n);
    bakeRegion = glm::clamp(bakeRegion, glm::ivec3(1), glm::ivec3(n));

    // Registry (density Float key + color Vec3 attr + roughness Float attr)
    r.registry = std::make_unique<AttributeRegistry>();
    r.registry->registerKey("density", Vixen::VoxelData::AttributeType::Float, 0.0f);
    r.registry->addAttribute("color", Vixen::VoxelData::AttributeType::Vec3, glm::vec3(1.0f));
    r.registry->addAttribute("roughness", Vixen::VoxelData::AttributeType::Float, 0.5f);
    // Sampled Lighting Inc3 M3: scalar emissive-intensity channel. Default 0.0
    // (non-emissive) — a bake that never sets EmissionIntensity produces an
    // all-zero emissive channel, which is the M3 byte-identity escape hatch
    // (an emissive-absent scene must reproduce the pre-emissive M1/M2 output).
    r.registry->addAttribute("emissionIntensity", Vixen::VoxelData::AttributeType::Float, 0.0f);

    // World
    r.world = std::make_unique<Vixen::GaiaVoxel::GaiaVoxelWorld>();

    const int brickSide     = 1 << brickDepth;                       // 8
    const int bricksPerAxis = (n + brickSide - 1) / brickSide;
    auto brickIndex = [&](int bx, int by, int bz) {
        return (bz * bricksPerAxis + by) * bricksPerAxis + bx;
    };

    // Pass 1 — mark OCCUPIED bricks: a brick is occupied if any of its cells is
    // INSIDE the solid OR within the surface band, i.e. sd <= bandVoxels (negative =
    // inside, confirmed SdfRecipes.h:46). This view-independent occupancy predicate is
    // true for all deep-interior cells (sd very negative) AND the outward band up to
    // +bandVoxels; it is false only for exterior cells beyond the band. Dropping the old
    // std::abs() is the fix: the previous |sd| <= band predicate only marked bricks the
    // thin surface shell passed through, leaving a body's deep-interior bricks (sd far
    // below -band, never touching the shell) UNALLOCATED — the Stored-SDF interior-hole
    // bug. Now a body's full solid interior gets real SDF data.
    const size_t numBricks = static_cast<size_t>(bricksPerAxis) * bricksPerAxis * bricksPerAxis;
    std::vector<uint8_t> occupiedBrick(numBricks, 0u);
    for (int z = 0; z < bakeRegion.z; ++z)
      for (int y = 0; y < bakeRegion.y; ++y)
        for (int xBase = 0; xBase < bakeRegion.x; xBase += 4) {
            const std::size_t count = static_cast<std::size_t>(std::min(4, bakeRegion.x - xBase));
            glm::vec3 points[4]{};
            float values[4]{};
            for (std::size_t lane = 0; lane < count; ++lane)
                points[lane] = glm::vec3(static_cast<float>(xBase + static_cast<int>(lane)),
                                         static_cast<float>(y), static_cast<float>(z));
            EvalSdfBatch4(eval, points, count, values);
            for (std::size_t lane = 0; lane < count; ++lane) {
                const int x = xBase + static_cast<int>(lane);
                if (values[lane] <= bandVoxels)
                    occupiedBrick[brickIndex(x / brickSide, y / brickSide, z / brickSide)] = 1u;
            }
        }

    // Dilate the occupied set by ONE brick. The GPU trilinear stencil + gradient at an
    // outer-boundary brick's faces reach one voxel into the neighbouring brick; if that
    // neighbour were unallocated, _sampleSdfVoxel returns its 1e9 sentinel and corrupts the
    // sample/normal at the face. Populating a 1-brick margin guarantees every stencil around a
    // real surface brick reads honest data, so the march sphere-traces cleanly with consistent
    // normals (no brick-face shading seams). Under the occupancy predicate the interior is
    // already fully populated, so this dilation now only adds the one-brick OUTWARD skirt beyond
    // the surface — exactly the exterior trilinear-stencil margin it was meant for. Sparsity is
    // preserved (solid body + 1 exterior margin, not the whole grid).
    std::vector<uint8_t> activeBrick(numBricks, 0u);
    // NOTE: do NOT name a variable `near`/`far` — MSVC reserves them (legacy segment
    // qualifiers via windows.h), which GCC does not, so it silently breaks the MSVC build.
    for (int bz = 0; bz < bricksPerAxis; ++bz)
      for (int by = 0; by < bricksPerAxis; ++by)
        for (int bx = 0; bx < bricksPerAxis; ++bx) {
            bool touchesOccupied = false;
            for (int dz = -1; dz <= 1 && !touchesOccupied; ++dz)
              for (int dy = -1; dy <= 1 && !touchesOccupied; ++dy)
                for (int dx = -1; dx <= 1 && !touchesOccupied; ++dx) {
                    const int nx = bx + dx, ny = by + dy, nz = bz + dz;
                    if (nx < 0 || ny < 0 || nz < 0 ||
                        nx >= bricksPerAxis || ny >= bricksPerAxis || nz >= bricksPerAxis) continue;
                    if (occupiedBrick[brickIndex(nx, ny, nz)]) touchesOccupied = true;
                }
            if (touchesOccupied) activeBrick[brickIndex(bx, by, bz)] = 1u;
        }

    // Pass 2 — fully populate every active brick with the TRUE signed distance
    // plus spatially-varying color and roughness (Inc3 M2 multi-channel bake).
    //
    // Batched via createVoxelsBatch (root-caused 2026-07-12): per-voxel createVoxel()
    // calls tryAutoParentToChunk() per entity, an O(chunks) query over the WHOLE world
    // per voxel -- for a fresh, chunk-free bake world (constructed above, never touched
    // by chunk-management code) this query always finds zero ChunkOrigin entities and
    // is a guaranteed no-op (GaiaVoxelWorld.cpp:108-146), so skipping it via the batch
    // path changes nothing observable. createVoxelsBatch also defers cache invalidation
    // to ONE call at the end (GaiaVoxelWorld.cpp:590) instead of per-entity -- since
    // nothing reads the block cache mid-bake, this produces the identical final (empty)
    // cache state, not a weaker one. Verified against every other production caller of
    // BakeSdfWorld (all construct a fresh, chunk-free world the same way) and against
    // LaineKarrasOctree::rebuild() (reads only Morton-keyed spatial queries, never
    // chunk-parenting) before landing this change -- this is a genuine perf fix aligned
    // with the Lazy-Procedural-Delta-Baseline program's "instructions-first, minimize
    // eager materialization cost" direction, not a workaround.
    //
    // Requests reference their component arrays via non-owning std::span
    // (VoxelCreationRequest::components, ComponentData.h:69) -- each active voxel's
    // component array must outlive the single createVoxelsBatch call below, so both the
    // owning component storage and the request vector are reserve()'d to the exact
    // active-voxel count up front (computed from activeBrick, already built above) —
    // with capacity fixed before any push_back, neither vector ever reallocates, so a
    // request's span into compStorage[i] stays valid for the whole loop and the batch
    // call after it.
    size_t activeVoxelCount = 0;
    for (int z = 0; z < bakeRegion.z; ++z)
      for (int y = 0; y < bakeRegion.y; ++y)
        for (int x = 0; x < bakeRegion.x; ++x)
            if (activeBrick[brickIndex(x / brickSide, y / brickSide, z / brickSide)])
                ++activeVoxelCount;

    std::vector<std::array<Vixen::GaiaVoxel::ComponentQueryRequest, 5>> compStorage;
    std::vector<Vixen::GaiaVoxel::VoxelCreationRequest> requests;
    compStorage.reserve(activeVoxelCount);
    requests.reserve(activeVoxelCount);

    for (int z = 0; z < bakeRegion.z; ++z)
      for (int y = 0; y < bakeRegion.y; ++y)
        for (int xBase = 0; xBase < bakeRegion.x; xBase += 4) {
            glm::vec3 points[4]{};
            std::size_t count = 0;
            for (int offset = 0; offset < 4 && xBase + offset < bakeRegion.x; ++offset) {
                const int x = xBase + offset;
                if (!activeBrick[brickIndex(x / brickSide, y / brickSide, z / brickSide)])
                    continue;
                points[count++] = glm::vec3(static_cast<float>(x),
                                            static_cast<float>(y),
                                            static_cast<float>(z));
            }
            if (count == 0) continue;
            float values[4]{};
            EvalSdfBatch4(eval, points, count, values);
            for (std::size_t lane = 0; lane < count; ++lane) {
                const glm::vec3& p = points[lane];
                // Keep exact centre samples on resolved fields. Near the surface,
                // low-pass only the sub-voxel detail that the grid cannot represent.
                const float sd = FilterSubVoxelDistanceAtGridCenter(eval, p, values[lane]);
                // Per-voxel color from the caller's ColorFn (defaults to DefaultBandColor's
                // smooth RGB bands; a scene wanting a flat authored tint passes its own).
                const glm::vec3 col = colorFn(p);
                // Roughness: striped along Y, clamped to [0,1]
                const float rough = glm::clamp(
                    0.2f + 0.6f * glm::fract(p.y * 0.0625f), 0.0f, 1.0f);
                const float emission = emit(p);
                auto& comps = compStorage.emplace_back(std::array<Vixen::GaiaVoxel::ComponentQueryRequest, 5>{
                    Vixen::GaiaVoxel::ComponentQueryRequest{Vixen::GaiaVoxel::Density{sd}},
                    Vixen::GaiaVoxel::ComponentQueryRequest{Vixen::GaiaVoxel::Color{col}},
                    Vixen::GaiaVoxel::ComponentQueryRequest{Vixen::GaiaVoxel::Roughness{rough}},
                    Vixen::GaiaVoxel::ComponentQueryRequest{Vixen::GaiaVoxel::Material{1u}},
                    Vixen::GaiaVoxel::ComponentQueryRequest{Vixen::GaiaVoxel::EmissionIntensity{emission}},
                });
                requests.emplace_back(p, std::span<const Vixen::GaiaVoxel::ComponentQueryRequest>(
                    comps.data(), comps.size()));
            }
        }
    r.world->createVoxelsBatch(requests);

    if constexpr (requires { std::move(eval).takeOutputSet(); })
        r.recipeOutputSet = std::move(eval).takeOutputSet();

    return r;
}

// Thin wrapper — analytic recipe path (behaviour-identical to the original).
inline SdfBakeResult BakeRecipeToSdfWorld(uint32_t recipeId, const glm::vec3& center,
                                          const RecipeParams& rp, int n, float bandVoxels,
                                          int brickDepth = 3) {
    return BakeSdfWorld(
        [&](const glm::vec3& p) { return evalSdf(recipeId, p, center, rp); },
        center, n, bandVoxels, brickDepth);
}

// Sampled Lighting Inc3 M3: analytic recipe path + an explicit emissive-intensity
// eval function, for authoring the >=10^3-emissive-voxel gate scene. EmitFn is
// evaluated in the SAME grid space as `eval` (world-space grid coords, not
// object-centered) — callers wanting object-centered emission should subtract
// `center` themselves, mirroring evalSdf's own convention.
template<class EmitFn>
inline SdfBakeResult BakeRecipeToSdfWorldWithEmission(uint32_t recipeId, const glm::vec3& center,
                                                      const RecipeParams& rp, int n, float bandVoxels,
                                                      EmitFn&& emit, int brickDepth = 3) {
    return BakeSdfWorld(
        [&](const glm::vec3& p) { return evalSdf(recipeId, p, center, rp); },
        center, n, bandVoxels, brickDepth,
        std::forward<EmitFn>(emit));
}

// Recipe-instruction path — evaluates a P0 SdfInstruction[] program via the CPU stack-VM.
// The program is authored in OBJECT-CENTERED space (matching evalSdf's
// convention on the analytic path): `center` is subtracted from the grid
// sample point before evaluation, so a primitive authored at local (0,0,0)
// lands at `center` in the grid. This mirrors evalSdf's `p - center` exactly
// (SdfBake.h ~line 45) — the two bake paths are now consistent.
//
// params: Recipe-Parameterization M3 Task 10 — bake-time SNAPSHOT for a ReadParam/
// ReadParamFloat3 recipe. Baking produces a static voxel grid, so a "dynamic" runtime
// param becomes whatever value is current AT BAKE TIME — this is exactly that snapshot,
// threaded straight to evalRecipe's own params span. Defaults to an empty span so every
// existing call site (BakeRegistryToPool's generic per-entry loop, which has no natural
// per-recipe snapshot source today) compiles unchanged and falls back to evalRecipe's own
// well-defined zero-fill fail-safe on ReadParam (documented behavior, not a footgun) — a
// caller baking a SPECIFIC ReadParam recipe that needs a real snapshot value passes one
// explicitly (e.g. the authoring/demo path that already knows the intended param value at
// bake time).
inline SdfBakeResult BakeRecipeInstructionsToSdfWorld(const Recipe::SdfInstruction* prog,
                                                      uint32_t count,
                                                      const glm::vec3& center,
                                                      int n, float bandVoxels,
                                                      int brickDepth = 3,
                                                      std::span<const float> params = {},
                                                      std::span<const Yeroket::Sdf::Kernels::GlyphOutlineInstance> glyphInstances = {},
                                                      std::span<const Yeroket::Sdf::Kernels::PathInstance> pathInstances = {},
                                                      const RecipeRegistry* recipeRegistry = nullptr,
                                                      float recipeUnitsPerVoxel = 1.0f,
                                                      std::span<const std::uint32_t> glyphBakeStream = {}) {
    if (!(recipeUnitsPerVoxel > 0.0f) || !std::isfinite(recipeUnitsPerVoxel))
        throw std::invalid_argument("recipe instruction bake scale must be finite and positive");
    return BakeSdfWorld(
        [&](const glm::vec3& p) {
            return Recipe::evalRecipe(prog, count, (p - center) * recipeUnitsPerVoxel,
                                      params, nullptr, recipeRegistry, glyphInstances,
                                      pathInstances, nullptr, 0u, nullptr, 0u, glyphBakeStream) / recipeUnitsPerVoxel;
        },
        center, n, bandVoxels, brickDepth);
}

// Sampled Lighting Cornell Box Demo M1: recipe-instruction path + an explicit
// emissive-intensity eval function, mirroring BakeRecipeToSdfWorldWithEmission's
// analytic-recipe overload above (M1's own investigation found no emission
// opcode/material-tag in the recipe-VM's SdfOpCode catalogue or RecipeRegistry::
// RecipeEntry -- emission stays a SEPARATE CPU-side bake-time concern layered on
// top of geometry recipes, same convention as the analytic overload). EmitFn is
// evaluated in the SAME grid space as `eval` (world-space grid coords) — mirrors
// BakeRecipeToSdfWorldWithEmission's own convention exactly.
template<class EmitFn>
inline SdfBakeResult BakeRecipeInstructionsToSdfWorldWithEmission(const Recipe::SdfInstruction* prog,
                                                                  uint32_t count,
                                                                  const glm::vec3& center,
                                                                  int n, float bandVoxels,
                                                                  EmitFn&& emit, int brickDepth = 3,
                                                                  std::span<const float> params = {},
                                                                  std::span<const Yeroket::Sdf::Kernels::GlyphOutlineInstance> glyphInstances = {},
                                                      std::span<const Yeroket::Sdf::Kernels::PathInstance> pathInstances = {},
                                                      const RecipeRegistry* recipeRegistry = nullptr) {
    return BakeSdfWorld(
        [&](const glm::vec3& p) {
            return Recipe::evalRecipe(prog, count, p - center, params, nullptr, recipeRegistry, glyphInstances, pathInstances);
        },
        center, n, bandVoxels, brickDepth,
        std::forward<EmitFn>(emit));
}

// sampleStored implementation (out-of-line in the header — inline body)
inline std::optional<float> SdfBakeResult::sampleStored(const glm::vec3& gridPos) const {
    // getEntityByWorldSpace returns a bare EntityID (gaia::ecs::Entity); check
    // existence with world->exists() before querying components.
    const Vixen::GaiaVoxel::GaiaVoxelWorld::EntityID e =
        world->getEntityByWorldSpace(gridPos);
    if (!world->exists(e)) return std::nullopt;
    auto d = world->getComponentValue<Vixen::GaiaVoxel::Density>(e);
    return d.has_value() ? std::optional<float>(d.value()) : std::nullopt;
}

inline std::optional<float> SdfBakeResult::sampleStoredTrilinear(const glm::vec3& gridPos) const {
    const glm::vec3 base = glm::floor(gridPos);
    const glm::vec3 f = gridPos - base;
    const glm::ivec3 i(base);
    const auto c000 = sampleStored(glm::vec3(i + glm::ivec3(0, 0, 0)));
    const auto c100 = sampleStored(glm::vec3(i + glm::ivec3(1, 0, 0)));
    const auto c010 = sampleStored(glm::vec3(i + glm::ivec3(0, 1, 0)));
    const auto c110 = sampleStored(glm::vec3(i + glm::ivec3(1, 1, 0)));
    const auto c001 = sampleStored(glm::vec3(i + glm::ivec3(0, 0, 1)));
    const auto c101 = sampleStored(glm::vec3(i + glm::ivec3(1, 0, 1)));
    const auto c011 = sampleStored(glm::vec3(i + glm::ivec3(0, 1, 1)));
    const auto c111 = sampleStored(glm::vec3(i + glm::ivec3(1, 1, 1)));
    if (!c000 || !c100 || !c010 || !c110 || !c001 || !c101 || !c011 || !c111)
        return std::nullopt;

    const float z0 = glm::mix(glm::mix(*c000, *c100, f.x),
                              glm::mix(*c010, *c110, f.x), f.y);
    const float z1 = glm::mix(glm::mix(*c001, *c101, f.x),
                              glm::mix(*c011, *c111, f.x), f.y);
    return glm::mix(z0, z1, f.z);
}

// ---------------------------------------------------------------------------
// SdfBodyOctree — owning bundle returned by BuildSdfBodyOctree.
// Declaration order matters: octree last => destructs first.
// ---------------------------------------------------------------------------
struct SdfBodyOctree {
    std::unique_ptr<Vixen::GaiaVoxel::GaiaVoxelWorld> world;
    std::unique_ptr<AttributeRegistry> registry;
    BakedRecipeOutputSet recipeOutputSet;
    std::unique_ptr<LaineKarrasOctree> octree;
};

// ---------------------------------------------------------------------------
// BuildSdfBodyOctree
//
// Builds a LaineKarrasOctree over the baked SDF world, using the same
// parameter choices as ShellOctree.h::BuildShellOctree:
//   - worldMin = (0,0,0), worldMax = (n,n,n) where n = baked.n
//   - maxLevels = log2(n) + brickDepth  (exact, as derived in ShellOctree.h)
//   - setBodyOctree(true) so non-LOD castRay uses the GPU-parity traversal
//
// The baked world and registry are MOVED into the returned bundle (the
// SdfBakeResult is left with null pointers after the call).
// ---------------------------------------------------------------------------
inline SdfBodyOctree BuildSdfBodyOctree(SdfBakeResult& baked, int brickDepth /*= 3*/) {
    SdfBodyOctree result;

    // Transfer ownership from the bake result
    result.world    = std::move(baked.world);
    result.registry = std::move(baked.registry);
    result.recipeOutputSet = std::move(baked.recipeOutputSet);

    const int n          = baked.n;
    const glm::vec3 worldMin(0.0f);

    // The octree's own grid resolution must be a power of two (2^maxLevels), but the
    // bake grid `n` is not guaranteed to already be one (a caller deriving `n` from a
    // body's true extent, e.g. box-tight bake regions, will often land on a non-pow2
    // value). ROUND UP to the next pow2 >= n, never down: rounding down would make
    // `worldMax` (and therefore `rebuild()`'s derived `bricksPerAxis`/scale, SVORebuild.cpp)
    // SMALLER than the region actually baked, desyncing the octree's brick addressing from
    // the bake's own brick grid -- this exact mechanism caused a real bug (Cornell
    // kWallN=112 -> the old round-down path silently built a 64-voxel octree over a
    // 112-voxel bake, corrupting brick/voxel addressing). Rounding UP instead only ever
    // grows worldMax to cover a few extra never-baked voxels beyond `n`; those bricks are
    // simply left unallocated (the same safe "not populated" state box-tight regions
    // already rely on), so this is a strict superset, never a data loss.
    int log2nUp = 0;
    {
        int tmp = 1;
        while (tmp < n) { tmp <<= 1; ++log2nUp; }
    }
    const int nRounded = 1 << log2nUp;
    const glm::vec3 worldMax(static_cast<float>(nRounded));
    const int maxLevels = log2nUp + brickDepth;

    result.octree = std::make_unique<LaineKarrasOctree>(
        *result.world, result.registry.get(), maxLevels, brickDepth);
    // Density carries the SIGNED distance (negative inside), so rebuild must keep
    // all-interior bricks: select voxels by occupancy, not density>0. MUST precede
    // rebuild() — it decides which voxels become bricks (fixes the dropped-interior-
    // brick sentinel contamination, the Stored-SDF brick-fleck root cause).
    result.octree->setSignedDistanceField(true);
    result.octree->rebuild(*result.world, worldMin, worldMax);
    result.octree->setBodyOctree(true);

    return result;
}

}  // namespace Vixen::SVO
