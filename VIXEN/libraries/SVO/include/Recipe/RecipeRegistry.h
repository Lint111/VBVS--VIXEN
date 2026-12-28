#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <glm/glm.hpp>
#include "VixenHash.h"
#include "Recipe/LodSelection.h"
#include "Recipe/RecipeComposition.h"
#include "Recipe/SdfInstruction.h"
#include "Recipe/RecipeStack.h"
#include "Recipe/GlyphBakeBand.h"
#include "Recipe/GlyphBakeStream.h"
#include "Recipe/generated/GlyphOutlineInstance.g.hpp"
#include "Recipe/generated/PathInstance.g.hpp"

namespace Vixen::SVO {

class RecipeRegistry {
public:
    static constexpr uint32_t kUnbakedSlot = 0xFFFFFFFFu;

    // Recipe-Nested-Invocation M1: fixed, small max nesting depth for InvokeRecipe chains.
    // Chosen per the direction doc's own "2-4 levels is plausible" suggestion — enough to
    // prove the mechanism and give a future A/B test (M2) something to sweep, without
    // entertaining unbounded recursion. Depth 1 = a recipe that itself invokes zero further
    // nested recipes; a chain A->B->C->D->E (4 InvokeRecipe hops) is the deepest chain this
    // constant permits.
    static constexpr uint32_t kMaxRecipeNestingDepth = 4;

    struct RecipeEntry {
        std::vector<Recipe::SdfInstruction> bytecode;
        // The copies that a set places, as one field program: document flattening evaluates the set on the surface it is
        // linked to. bytecode leaves them out; planLayerOp combines the two fields. Empty: the recipe places nothing.
        std::vector<Recipe::SdfInstruction> planProgram;
        uint8_t planLayerOp = 0u;
        float planBlendRadius = 0.0f;
        // Declaring a default adds a material output. Its value can be any
        // runtime row, including zero for the neutral instance colour.
        std::optional<uint32_t> defaultMaterialId;
        uint32_t DefaultMaterial() const { return defaultMaterialId.value_or(0u); }
        // Explicit bake-time scalar snapshot. The transport contract remains the existing
        // six-float BodyInstanceGpu carrier; this CPU-side vector carries the same effective
        // values into BakeRegistryToPool without creating per-recipe GPU parameter blocks.
        std::vector<float> parameterValues;
        uint32_t bakeResolution = 0;   // 0 = engine default
        float    bandVoxels     = 0.f; // 0 = engine default
        uint32_t brickDepth     = 0;   // 0 = engine default (3)
        uint32_t octreeSlot     = kUnbakedSlot;

        // Lazy-Procedural-Delta-Baseline Inc0 M5 Task 10 — zero-bake dispatch metadata.
        // Same "0 = engine default" convention as bakeResolution/bandVoxels/brickDepth above.
        // V1 sourcing: authored directly by the caller, OR filled in by
        // RecipeServices::AnalyzeRecipeRegistration restricted to an explicit opcode
        // whitelist — programs outside the whitelist MUST
        // the whitelist MUST fall back to authored/engine-default rather than guess (a
        // wrong bound silently clips geometry). This does NOT resolve design §8.1 (the
        // interval-VM upgrade path remains open).
        glm::vec3 boundCenter    = glm::vec3(0.0f);  // world-space bound-sphere center
        float     boundRadius    = 0.f;              // 0 = engine default (kResidencyBoundingRadius-style)
        float     stepRelaxation = 0.f;               // 0 = engine default; else must be in (0,1]

        // Recipe Load-Tier Contract M1 (gating tier) — same "0 = not opted in" convention
        // as boundRadius/stepRelaxation above. A positive value is a minimum screen-space
        // footprint (same units/formula as TraceWorld.glsl's
        // `footprint = distance * raySizeCoef + raySizeBias`). The GPU culling consumer
        // drops an instance of this recipe from promotion for a frame where its computed
        // footprint falls below this threshold. Non-participating recipes (the
        // default, 0.0) are entirely unaffected — see Recipe-Load-Tier-Contract-Direction-
        // 2026-07.md.
        float     gateFootprintThreshold = 0.f;

        // Recipe Load-Tier Contract M2 (precision tier) — same "0 = not opted in" convention as
        // gateFootprintThreshold above, and the SAME footprint signal/formula (distance *
        // raySizeCoef + raySizeBias): a positive value is the screen-space footprint BELOW which
        // this recipe's instances upload/evaluate render params (RecipeParams, see
        // libraries/SVO/include/Recipe/generated/RecipeParams.g.h) at half precision
        // (RecipeParamsHalf, packHalf2x16) instead of full float. Independent of
        // gateFootprintThreshold — a recipe can opt into gating, precision, both, or neither (the
        // direction doc's §1: these are not mutually exclusive). Non-participating recipes
        // (default 0.0) always evaluate at full precision, byte-identical to before this
        // milestone — see GPU-Struct-Precision-Tiering-Direction-2026-07.md §3 and
        // Recipe-Load-Tier-Contract-Direction-2026-07.md's Milestone Map M2 entry.
        float     precisionFootprintThreshold = 0.f;

        // LOD Wave A: an empty ladder is normalized at registration to the
        // implicit legacy one-band path (or derived legacy bands when the
        // bound radius makes footprint-to-q conversion well-defined).
        std::vector<LodBand> lodLadder;

        // Wave B: ordered composition blocks. An empty list preserves the plain
        // recipe path; blocks are selected at resolve time by the active band's
        // blockMask and each block's bandMask.
        std::vector<BlockRef> blocks;

        // Lazy-Procedural-Delta-Baseline Inc0 M6 Task 13 — coarse occupancy grid metadata.
        // Filled in by RecipeServices::AnalyzeRecipeRegistration at the SAME registration
        // call site as boundCenter/boundRadius above (RegisterProceduralRecipe).
        // occupancyGridValues stays empty when the program uses a non-Lipschitz-whitelisted
        // opcode (DeriveOccupancyGrid's ok=false) — the shader's splice-generated lookup
        // switch treats a zero-dim entry as "no grid, no empty-space skip for this recipe,"
        // never a hard error (an ungridded recipe still renders correctly, just without the
        // Task 13 skip optimization).
        std::vector<float> occupancyGridValues;                 // dim^3 conservative min-|sd|, x-fastest
        uint32_t            occupancyGridDim       = 0;         // 0 = no grid derived
        glm::vec3           occupancyGridAabbMin   = glm::vec3(0.0f);
        float               occupancyGridCellSize  = 0.f;

        // Registration-local rows used to validate and intern GlyphOutline operands. After
        // Register(), operands point into RecipeRegistry's shared GlyphOutlineBlob(); this
        // vector remains as CPU-side staging for existing specialized-shader call sites.
        std::vector<Yeroket::Sdf::Kernels::GlyphOutlineInstance> glyphInstances;
        // R892.14: the same rows as baked glyphs of an imported font, by the same index. The
        // GPU walk and the CPU evaluation read these; a row without a baked form has only the
        // segment row above, which the CPU evaluates and the GPU cannot render.
        std::vector<Recipe::GlyphBakedRow> glyphBakedRows;
        // PathDistance indexes one complete PathInstance row the same way.
        std::vector<Yeroket::Sdf::Kernels::PathInstance> pathInstances;

        // R860 / R892.23: the certified simpler tapes of this recipe (shells), finest first, as
        // the kernel analysis derived them at registration (RecipeServices). A shell's surface
        // stays within certifiedError (recipe units) of the recipe's; a glyph row leaves a shell
        // when its leaf carries its inside distance (StampGlyphInsideDistances); a row that
        // cuts through its ground never leaves (R892.27). The switch threshold is
        // certifiedError / (2 * derivedShellBoundRadius * tolerance in pixels * toleranceScale)
        // in units of q, the pixel footprint over the bound diameter (R860.7); nothing selects
        // a shell per instance yet (lane RL0), so these are data until then.
        struct DerivedShell {
            std::vector<Recipe::SdfInstruction> bytecode;
            float certifiedError = 0.0f;
            std::uint32_t rules = 0;       // YK_RECIPE_ANALYSIS_RULE_*
            std::uint32_t certificate = 0; // YK_RECIPE_ANALYSIS_CERTIFICATE_*
            // The fraction of the pixel tolerance at which this shell switches: 0.4 for a shell
            // that dropped a text row (R892.28), else 1.
            float toleranceScale = 1.0f;
        };
        std::vector<DerivedShell> derivedShells;
        float derivedShellBoundRadius = 0.0f;

        [[nodiscard]] const Recipe::SdfLayerOp* PlacementOperation() const {
            const auto* op = Recipe::FindSdfLayerOp(planLayerOp);
            return op && Recipe::FindSdfOpInfo(op->opcode) ? op : nullptr;
        }

        // Both placement operands and the combining operator participate in
        // bounds, glyph band requirements, CPU queries and shader generation.
        [[nodiscard]] std::vector<Recipe::SdfInstruction> DrawnProgram() const {
            if (planProgram.empty()) return bytecode;
            const auto* op = PlacementOperation();
            if (!op)
                throw std::runtime_error("unsupported recipe placement layer operator " + std::to_string(planLayerOp));
            std::vector<Recipe::SdfInstruction> program;
            program.reserve(bytecode.size() + planProgram.size() + 1);
            program.insert(program.end(), bytecode.begin(), bytecode.end());
            program.insert(program.end(), planProgram.begin(), planProgram.end());
            Recipe::SdfInstruction combine{};
            combine.opCode = static_cast<uint8_t>(op->opcode);
            combine.inputMask = 3u;
            combine.data[2] = planBlendRadius;
            program.push_back(combine);
            return program;
        }
    };

    enum class RegisterResult {
        Ok,
        DuplicateId,
        EmptyProgram,
        BadOpCode,
        ParamMaskUnsupported, // paramMask != 0 on an opcode that does NOT accept dynamic params
        ParamMaskRequired,    // paramMask == 0 on ReadParam/ReadParamFloat3 (P4 requires it)
        StackOverflow,     // static stack-depth exceeds 64 or underflows
        BadBoundRadius,    // boundRadius set (nonzero) but not > 0
        BadStepRelaxation, // stepRelaxation set (nonzero) but not in (0,1]
        BadGateFootprintThreshold, // gateFootprintThreshold set (nonzero) but not > 0
        BadPrecisionFootprintThreshold, // precisionFootprintThreshold set (nonzero) but not > 0
        BadLodLadderCount,
        BadLodBandThreshold,
        BadLodLadderOrdering,
        MissingInfiniteLodBand,
        BadLodStrategy,
        BadLodParamTier,
        NonMonotoneLodUploads,
        BadCompositionBlockCount,
        BadCompositionRole,
        BadCompositionShellRadius,
        InvalidGlyphIndex,
        UnknownCalleeRecipe,   // InvokeRecipe references a recipeId not yet Register()-ed
        RecursiveInvocation,   // InvokeRecipe graph contains a cycle (direct or indirect)
        NestingTooDeep,        // InvokeRecipe chain exceeds kMaxRecipeNestingDepth
        MissingId,
        // A recipe offsets a glyph farther than any bake of its font is exact (R892.19).
        // GlyphDiagnostic() names the row, the band needed and the fix.
        GlyphBandUnavailable,
        // R860 RL0: the id is in the range the registry allocates to derived shells
        // (kFirstDerivedShellKey and above); callers never choose a shell's key.
        ReservedId,
    };

    // R860 RL0: keys of derived shells. A shell's identity is its content digest (R841.2); the
    // registry gives each distinct digest the next key from this range, so no caller picks a
    // shell id and two recipes whose shells are the same tape share one registered shell.
    static constexpr uint32_t kFirstDerivedShellKey = 0xFF000000u;

    // Why the last Register() returned GlyphBandUnavailable.
    [[nodiscard]] const std::string& GlyphDiagnostic() const noexcept { return glyphDiagnostic_; }

    RegisterResult Register(uint32_t recipeId, const RecipeEntry& entry) {
        if (recipeId >= kFirstDerivedShellKey && !registeringDerivedShell_) return RegisterResult::ReservedId;
        if (entries_.count(recipeId)) return RegisterResult::DuplicateId;
        if (entry.bytecode.empty())   return RegisterResult::EmptyProgram;
        if (!entry.planProgram.empty() && !entry.PlacementOperation()) return RegisterResult::BadOpCode;
        // "0 = engine default" — anything nonzero must be a valid conservative value.
        if (entry.boundRadius != 0.f && !(entry.boundRadius > 0.f))
            return RegisterResult::BadBoundRadius;
        if (entry.stepRelaxation != 0.f && !(entry.stepRelaxation > 0.f && entry.stepRelaxation <= 1.f))
            return RegisterResult::BadStepRelaxation;
        if (entry.gateFootprintThreshold != 0.f && !(entry.gateFootprintThreshold > 0.f))
            return RegisterResult::BadGateFootprintThreshold;
        if (entry.precisionFootprintThreshold != 0.f && !(entry.precisionFootprintThreshold > 0.f))
            return RegisterResult::BadPrecisionFootprintThreshold;
        switch (ValidateComposition(entry)) {
            case RegisterResult::Ok: break;
            case RegisterResult::BadCompositionBlockCount: return RegisterResult::BadCompositionBlockCount;
            case RegisterResult::BadCompositionRole: return RegisterResult::BadCompositionRole;
            case RegisterResult::BadCompositionShellRadius: return RegisterResult::BadCompositionShellRadius;
            default: break;
        }

        RecipeEntry normalizedEntry = entry;
        if (normalizedEntry.lodLadder.empty())
            normalizedEntry.lodLadder = BuildImplicitLodLadder(normalizedEntry);

        // R631: recipe construction may provide rows local to this entry, but the
        // renderer owns one immutable blob for every registered glyph outline. Content
        // hashing makes repeated (font, glyph) rows across text jobs and recipes share one
        // upload; byte comparison in the hash bucket keeps collisions harmless. Rewrite the
        // bytecode operands to the blob's stable global indices before publication.
        const auto program = normalizedEntry.DrawnProgram();
        for (const auto& instruction : program) {
            if (static_cast<Recipe::SdfOpCode>(instruction.opCode) != Recipe::SdfOpCode::GlyphOutline)
                continue;
            const std::uint32_t localIndex = std::bit_cast<std::uint32_t>(instruction.data[0]);
            if (localIndex >= normalizedEntry.glyphInstances.size())
                return RegisterResult::InvalidGlyphIndex;
        }
        // R892.19: the exact band each baked row needs is the largest offset this program
        // applies to it plus a margin; a row no bake of its font covers is refused here, never
        // rendered from a bound.
        std::vector<float> neededBandEm(normalizedEntry.glyphInstances.size(), 0.0f);
        for (const Recipe::GlyphBandNeed& need : Recipe::DeriveGlyphBandNeeds(program)) {
            if (need.row >= normalizedEntry.glyphBakedRows.size() || !normalizedEntry.glyphBakedRows[need.row].Baked())
                continue;
            const Recipe::GlyphBakedRow& row = normalizedEntry.glyphBakedRows[need.row];
            const float unitsPerEm = row.face->images.empty() || !row.face->images.front()
                ? 1.0f : static_cast<float>(row.face->images.front()->UnitsPerEm());
            const float bandEm = need.offsetRowUnits * row.fontUnitsPerRowUnit / unitsPerEm + Recipe::kGlyphBakeBandMarginEm;
            neededBandEm[need.row] = std::max(neededBandEm[need.row], bandEm);
            const std::vector<std::uint32_t> glyphIds = row.GlyphIds();
            if (!row.face->Select(neededBandEm[need.row], glyphIds)) {
                glyphDiagnostic_ = "recipe " + std::to_string(recipeId) + ": instruction " + std::to_string(need.instructionIndex) +
                    " offsets glyph row " + std::to_string(need.row) + " of face " + row.face->name + " by " +
                    std::to_string(need.offsetRowUnits) + " row units and needs an exact band of " + std::to_string(bandEm) +
                    " em; the widest bake of the face has " + std::to_string(row.face->WidestBandEm()) +
                    " em (or a glyph of the row has no outline). Fix: add a wider band to VIXEN_GLYPH_BAKE_BANDS_EM";
                return RegisterResult::GlyphBandUnavailable;
            }
        }
        const auto rebaseGlyphs = [&](auto& instructions) {
            for (auto& instruction : instructions) {
                if (static_cast<Recipe::SdfOpCode>(instruction.opCode) != Recipe::SdfOpCode::GlyphOutline)
                    continue;
                const std::uint32_t localIndex = std::bit_cast<std::uint32_t>(instruction.data[0]);
                static const Recipe::GlyphBakedRow kNotBaked;
                instruction.data[0] = std::bit_cast<float>(InternGlyphOutline(
                    normalizedEntry.glyphInstances[localIndex],
                    localIndex < normalizedEntry.glyphBakedRows.size() ? normalizedEntry.glyphBakedRows[localIndex] : kNotBaked,
                    neededBandEm[localIndex]));
            }
        };
        rebaseGlyphs(normalizedEntry.bytecode);
        rebaseGlyphs(normalizedEntry.planProgram);

        switch (ValidateLodLadder(normalizedEntry.lodLadder)) {
            case LodValidationError::None: break;
            case LodValidationError::TooManyBands: return RegisterResult::BadLodLadderCount;
            case LodValidationError::NegativeOrNaNThreshold: return RegisterResult::BadLodBandThreshold;
            case LodValidationError::NonAscendingThresholds: return RegisterResult::BadLodLadderOrdering;
            case LodValidationError::FinalBandMustBeInfinite: return RegisterResult::MissingInfiniteLodBand;
            case LodValidationError::InvalidStrategy: return RegisterResult::BadLodStrategy;
            case LodValidationError::InvalidParamTier: return RegisterResult::BadLodParamTier;
            case LodValidationError::UploadSetNotMonotone: return RegisterResult::NonMonotoneLodUploads;
            case LodValidationError::Empty: return RegisterResult::BadLodLadderCount;
        }

        int sp = 0, psp = 0;
        for (const auto& in : normalizedEntry.bytecode) {
            if (!IsValidSdfOpCode(in.opCode)) return RegisterResult::BadOpCode;

            // paramMask gate: ReadParam/ReadParamFloat3 (P4) REQUIRE an explicit non-zero marker
            // (convention: paramMask must equal 1, meaning "data[0] is a runtime param-array
            // index"); every other opcode still hard-rejects a nonzero paramMask unchanged.
            const auto op = static_cast<Recipe::SdfOpCode>(in.opCode);
            const bool isParamOp = (op == Recipe::SdfOpCode::ReadParam) ||
                                    (op == Recipe::SdfOpCode::ReadParamFloat3);
            if (isParamOp) {
                if (in.paramMask == 0) return RegisterResult::ParamMaskRequired;
            } else {
                if (in.paramMask != 0) return RegisterResult::ParamMaskUnsupported;
            }

            auto a = Recipe::RecipeStackStaticArity(static_cast<Recipe::SdfOpCode>(in.opCode));
            // underflow checks
            if (sp < a.vPop)  return RegisterResult::StackOverflow;
            if (psp < a.pPop) return RegisterResult::StackOverflow;
            // apply delta
            sp  = sp  - a.vPop  + a.vPush;
            psp = psp - a.pPop  + a.pPush;
            // overflow checks (64-slot stacks)
            if (sp  > 64) return RegisterResult::StackOverflow;
            if (psp > 64) return RegisterResult::StackOverflow;
        }

        // Recipe-Nested-Invocation M1: InvokeRecipe cycle/depth guard, done at Register()
        // time (never runtime-only) so an unguarded cycle can never reach evalRecipe or the
        // GLSL emitter. Every InvokeRecipe callee referenced by `entry` must already be a
        // registered entry (recipes register in dependency order — a callee must exist before
        // a caller referencing it can be registered), so the ENTIRE transitive callee graph is
        // already present in entries_ except for `entry` itself (about to be inserted as
        // `recipeId`). This walk therefore only needs to look at entries_ plus `entry`.
        {
            RegisterResult guardResult = ValidateNestingGuard(recipeId, normalizedEntry);
            if (guardResult != RegisterResult::Ok) return guardResult;
        }

        entries_.emplace(recipeId, std::move(normalizedEntry));
        ++generation_;
        return RegisterResult::Ok;
    }

    // Atomically validate and replace an existing recipe. Re-registering the same id is useful
    // for editor-authored bytecode changes: build a candidate registry without the old entry,
    // validate the replacement against that candidate, then publish it in one assignment.
    RegisterResult Replace(uint32_t recipeId, const RecipeEntry& entry) {
        if (!entries_.count(recipeId)) return RegisterResult::MissingId;
        RecipeRegistry candidate = *this;
        candidate.entries_.erase(recipeId);
        // R860 RL0: the shells were derived from the replaced program; the recipe marches itself
        // until its new shells are registered.
        candidate.shellVariants_.erase(recipeId);
        const RegisterResult result = candidate.Register(recipeId, entry);
        if (result != RegisterResult::Ok) return result;
        *this = std::move(candidate);
        return RegisterResult::Ok;
    }

    // R860 RL0: registers one derived shell under the key of its content digest: the existing key
    // when the digest is already registered, else the next key of the derived range. `key` is set
    // on Ok. The entry is a complete recipe (its own bound and grid, analysed by the caller).
    RegisterResult RegisterDerivedShell(const std::string& contentDigest, const RecipeEntry& entry,
                                        uint32_t& key) {
        if (contentDigest.empty()) return RegisterResult::MissingId;
        if (const auto found = derivedShellKeys_.find(contentDigest); found != derivedShellKeys_.end()) {
            key = found->second;
            return RegisterResult::Ok;
        }
        if (nextDerivedShellKey_ == 0xFFFFFFFFu) return RegisterResult::ReservedId;
        registeringDerivedShell_ = true;
        const RegisterResult result = Register(nextDerivedShellKey_, entry);
        registeringDerivedShell_ = false;
        if (result != RegisterResult::Ok) return result;
        key = nextDerivedShellKey_++;
        derivedShellKeys_.emplace(contentDigest, key);
        return RegisterResult::Ok;
    }

    // R860 RL0: the registered keys of a recipe's derived shells, in RecipeEntry::derivedShells
    // order (finest first). The band table turns them into the recipe's per-instance ladder.
    void SetShellVariants(uint32_t recipeId, std::vector<uint32_t> keys) {
        shellVariants_[recipeId] = std::move(keys);
        ++generation_;
    }
    [[nodiscard]] const std::vector<uint32_t>* ShellVariants(uint32_t recipeId) const {
        const auto found = shellVariants_.find(recipeId);
        return found == shellVariants_.end() ? nullptr : &found->second;
    }

    // Drops every entry. The generation still advances so cached snapshots keyed on it are invalidated.
    void Clear() {
        entries_.clear();
        derivedShellKeys_.clear();
        shellVariants_.clear();
        nextDerivedShellKey_ = kFirstDerivedShellKey;
        glyphOutlineBlob_.clear();
        glyphOutlineHashBuckets_.clear();
        glyphBakedBlob_.clear();
        glyphBandNeedEm_.clear();
        ++generation_;
    }

    /// Monotonic generation for consumers that cache derived registry data.
    [[nodiscard]] std::uint64_t GetGeneration() const noexcept { return generation_; }

    const RecipeEntry* Get(uint32_t recipeId) const {
        auto it = entries_.find(recipeId);
        return it == entries_.end() ? nullptr : &it->second;
    }

    // Resolve the field recipe and active composition blocks for an already-selected
    // LOD band. MarchVariant redirects the field to its registered variant; all other
    // field strategies keep the parent recipe id. Skip has no field, but still returns
    // a valid result so callers can inspect the band and its block participation.
    [[nodiscard]] std::optional<ResolvedSdfComposite> ResolveSdfComposite(
        uint32_t recipeId, std::size_t bandIndex) const;

    // Convenience overload for callers that have the normalized footprint.
    [[nodiscard]] std::optional<ResolvedSdfComposite> ResolveSdfCompositeAtQ(
        uint32_t recipeId, float q) const {
        const RecipeEntry* entry = Get(recipeId);
        if (!entry) return std::nullopt;
        return ResolveSdfComposite(recipeId, SelectLodBand(entry->lodLadder, q));
    }

    [[nodiscard]] std::optional<ResolvedSdfComposite> ResolveComposition(
        uint32_t recipeId, std::size_t bandIndex) const {
        return ResolveSdfComposite(recipeId, bandIndex);
    }

    // Mutable access for the baker (I3) to stamp octreeSlot.
    RecipeEntry* GetMutable(uint32_t recipeId) {
        auto it = entries_.find(recipeId);
        return it == entries_.end() ? nullptr : &it->second;
    }

    std::vector<uint32_t> Ids() const {
        std::vector<uint32_t> out; out.reserve(entries_.size());
        for (const auto& kv : entries_) out.push_back(kv.first); // std::map → ascending
        return out;
    }

    // The single immutable runtime glyph resource consumed by all registered recipe jobs.
    [[nodiscard]] std::span<const Yeroket::Sdf::Kernels::GlyphOutlineInstance>
    GlyphOutlineBlob() const noexcept {
        return glyphOutlineBlob_;
    }

    [[nodiscard]] std::uint64_t GlyphOutlineBytes() const noexcept {
        return glyphOutlineBlob_.size() * sizeof(Yeroket::Sdf::Kernels::GlyphOutlineInstance);
    }

    // R892.14: the baked form of GlyphOutlineBlob(), row for row (a row registered without one
    // is not Baked()).
    [[nodiscard]] std::span<const Recipe::GlyphBakedRow> GlyphBakedBlob() const noexcept { return glyphBakedBlob_; }

    // Rows that have an outline and no baked form: the GPU cannot render them. (A row without
    // segments, a space, is empty in both forms.)
    [[nodiscard]] std::vector<std::uint32_t> UnbakedGlyphRows() const {
        std::vector<std::uint32_t> rows;
        for (std::uint32_t index = 0; index < glyphBakedBlob_.size(); ++index)
            if (!glyphBakedBlob_[index].Baked() && glyphOutlineBlob_[index].SegmentCount != 0u) rows.push_back(index);
        return rows;
    }

    // The packed words of every registered row, for the packed glyph buffer and for CPU
    // evaluation (evalRecipe reads the same words). Each row uses the narrowest bake that
    // covers the band its recipes need.
    [[nodiscard]] bool BuildGlyphBakeStream(std::vector<std::uint32_t>& words, std::string* error = nullptr) const {
        return Recipe::BuildGlyphBakeStream(glyphBakedBlob_, glyphBandNeedEm_, words, error);
    }

    // Compatibility accessor for specialized pipeline call sites. GlyphOutline operands are
    // global shared-blob indices after Register(), so no per-entry prefix is required.
    [[nodiscard]] uint32_t GlyphInstanceBase(uint32_t recipeId) const {
        (void)recipeId;
        // GlyphOutline operands are global blob indices after Register(). There is no
        // per-recipe prefix to add; retain this accessor for source compatibility with the
        // specialized-pipeline callers while making the old duplication impossible.
        return 0;
    }

private:
    std::uint64_t generation_ = 0;
    std::vector<Yeroket::Sdf::Kernels::GlyphOutlineInstance> glyphOutlineBlob_;
    std::map<std::uint64_t, std::vector<std::uint32_t>> glyphOutlineHashBuckets_;
    // Parallel to glyphOutlineBlob_: the baked form of each row and the widest exact band (em)
    // any registered recipe needs around it.
    std::vector<Recipe::GlyphBakedRow> glyphBakedBlob_;
    std::vector<float> glyphBandNeedEm_;
    std::string glyphDiagnostic_;

    [[nodiscard]] std::uint32_t InternGlyphOutline(
        const Yeroket::Sdf::Kernels::GlyphOutlineInstance& outline,
        const Recipe::GlyphBakedRow& baked, float neededBandEm) {
        const std::uint64_t hash = Vixen::Hash::ComputeHash64(&outline, sizeof(outline));
        auto& candidates = glyphOutlineHashBuckets_[hash];
        for (const std::uint32_t index : candidates) {
            if (std::memcmp(&glyphOutlineBlob_[index], &outline, sizeof(outline)) == 0 &&
                glyphBakedBlob_[index] == baked) {
                glyphBandNeedEm_[index] = std::max(glyphBandNeedEm_[index], neededBandEm);
                return index;
            }
        }
        const std::uint32_t index = static_cast<std::uint32_t>(glyphOutlineBlob_.size());
        glyphOutlineBlob_.push_back(outline);
        glyphBakedBlob_.push_back(baked);
        glyphBandNeedEm_.push_back(neededBandEm);
        candidates.push_back(index);
        return index;
    }

    static RegisterResult ValidateComposition(const RecipeEntry& entry) {
        if (entry.blocks.size() > kMaxCompositionBlocks)
            return RegisterResult::BadCompositionBlockCount;

        for (const BlockRef& block : entry.blocks) {
            if (!IsValidSdfCompositeRole(block.role))
                return RegisterResult::BadCompositionRole;
            if (!IsFiniteFloat(block.shellRadius) || block.shellRadius < 0.0f)
                return RegisterResult::BadCompositionShellRadius;
            if (block.role != static_cast<uint8_t>(SdfCompositeRole::Interval) &&
                block.shellRadius != 0.0f)
                return RegisterResult::BadCompositionShellRadius;
        }
        return RegisterResult::Ok;
    }

    static std::vector<LodBand> BuildImplicitLodLadder(const RecipeEntry& entry) {
        LodBand base;
        base.maxQ = std::numeric_limits<float>::infinity();
        if (!(entry.boundRadius > 0.0f) || !IsFiniteFloat(entry.boundRadius))
            return {base};

        const float gateQ = entry.gateFootprintThreshold > 0.0f
            ? entry.gateFootprintThreshold / (2.0f * entry.boundRadius)
            : std::numeric_limits<float>::infinity();
        const float precisionQ = entry.precisionFootprintThreshold > 0.0f
            ? entry.precisionFootprintThreshold / (2.0f * entry.boundRadius)
            : std::numeric_limits<float>::infinity();

        std::vector<float> edges;
        if (IsFiniteFloat(precisionQ) && precisionQ > 0.0f) edges.push_back(precisionQ);
        if (IsFiniteFloat(gateQ) && gateQ > 0.0f) edges.push_back(gateQ);
        std::sort(edges.begin(), edges.end());
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());

        std::vector<LodBand> ladder;
        ladder.reserve(edges.size() + 1);
        float lowerQ = 0.0f;
        for (float edge : edges) {
            LodBand band = base;
            if (IsFiniteFloat(precisionQ) && lowerQ >= precisionQ)
                band.paramTier = static_cast<uint8_t>(LodParamTier::Half);
            if (IsFiniteFloat(gateQ) && lowerQ >= gateQ) {
                band.strategy = static_cast<uint8_t>(LodStrategy::Skip);
                band.uploadSet = 0;
                band.blockMask = 0;
            }
            band.maxQ = edge;
            ladder.push_back(band);
            lowerQ = edge;
        }

        LodBand finalBand = base;
        if (IsFiniteFloat(precisionQ))
            finalBand.paramTier = static_cast<uint8_t>(LodParamTier::Half);
        if (IsFiniteFloat(gateQ)) {
            finalBand.strategy = static_cast<uint8_t>(LodStrategy::Skip);
            finalBand.uploadSet = 0;
            finalBand.blockMask = 0;
        }
        finalBand.maxQ = std::numeric_limits<float>::infinity();
        ladder.push_back(finalBand);
        return ladder;
    }

    // Recipe-Nested-Invocation M1: walks `entry`'s InvokeRecipe callees (recursively, via
    // already-registered entries_) to reject a cycle (direct self-invocation or an indirect
    // cycle through other recipes) or a chain exceeding kMaxRecipeNestingDepth. `path` tracks
    // the current call-chain (by recipeId, starting with the not-yet-inserted `recipeId` being
    // registered) so a repeat anywhere in `path` is detected as a cycle; `depth` counts
    // InvokeRecipe hops from the entry point.
    RegisterResult ValidateNestingGuard(uint32_t recipeId, const RecipeEntry& entry) const {
        return WalkNestingGuard(recipeId, entry, /*depth=*/0, /*path=*/{recipeId});
    }

    RegisterResult WalkNestingGuard(uint32_t /*ownerId*/, const RecipeEntry& entry,
                                     uint32_t depth, std::vector<uint32_t> path) const {
        for (const auto& in : entry.bytecode) {
            if (static_cast<Recipe::SdfOpCode>(in.opCode) != Recipe::SdfOpCode::InvokeRecipe)
                continue;

            const uint32_t calleeId = static_cast<uint32_t>(in.data[0]);

            // Cycle check: callee already appears earlier in the current call chain (covers
            // both direct self-invocation, calleeId == path.front() with an empty chain so
            // far, and an indirect A->B->A-style cycle).
            for (uint32_t seen : path) {
                if (seen == calleeId) return RegisterResult::RecursiveInvocation;
            }

            if (depth + 1 > kMaxRecipeNestingDepth) return RegisterResult::NestingTooDeep;

            const RecipeEntry* callee = Get(calleeId);
            if (!callee) return RegisterResult::UnknownCalleeRecipe;

            std::vector<uint32_t> nextPath = path;
            nextPath.push_back(calleeId);
            RegisterResult sub = WalkNestingGuard(calleeId, *callee, depth + 1, nextPath);
            if (sub != RegisterResult::Ok) return sub;
        }

        // MarchVariant references are recipe dependencies too. Include them in
        // the same cycle/depth walk as InvokeRecipe so a variant cannot bypass
        // registration-time safety.
        for (const LodBand& band : entry.lodLadder) {
            if (static_cast<LodStrategy>(band.strategy) != LodStrategy::MarchVariant)
                continue;
            const uint32_t calleeId = band.variantId;
            for (uint32_t seen : path) {
                if (seen == calleeId) return RegisterResult::RecursiveInvocation;
            }
            if (depth + 1 > kMaxRecipeNestingDepth) return RegisterResult::NestingTooDeep;
            const RecipeEntry* callee = Get(calleeId);
            if (!callee) return RegisterResult::UnknownCalleeRecipe;
            std::vector<uint32_t> nextPath = path;
            nextPath.push_back(calleeId);
            RegisterResult sub = WalkNestingGuard(calleeId, *callee, depth + 1, nextPath);
            if (sub != RegisterResult::Ok) return sub;
        }

        // Composition blocks are registry dependencies too. Walking them here keeps
        // block references from bypassing the existing cycle/depth guard.
        for (const BlockRef& block : entry.blocks) {
            const uint32_t calleeId = block.recipeId;
            for (uint32_t seen : path) {
                if (seen == calleeId) return RegisterResult::RecursiveInvocation;
            }
            if (depth + 1 > kMaxRecipeNestingDepth) return RegisterResult::NestingTooDeep;
            const RecipeEntry* callee = Get(calleeId);
            if (!callee) return RegisterResult::UnknownCalleeRecipe;
            std::vector<uint32_t> nextPath = path;
            nextPath.push_back(calleeId);
            RegisterResult sub = WalkNestingGuard(calleeId, *callee, depth + 1, nextPath);
            if (sub != RegisterResult::Ok) return sub;
        }
        return RegisterResult::Ok;
    }

    std::map<uint32_t, RecipeEntry> entries_;
    std::map<std::string, uint32_t> derivedShellKeys_;          // content digest -> key
    std::map<uint32_t, std::vector<uint32_t>> shellVariants_;   // recipe id -> shell keys
    uint32_t nextDerivedShellKey_ = kFirstDerivedShellKey;
    bool registeringDerivedShell_ = false;
};

} // namespace Vixen::SVO
