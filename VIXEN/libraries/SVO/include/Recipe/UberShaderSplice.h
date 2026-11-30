#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <sstream>
#include <string>
#include <stdexcept>
#include "Recipe/RecipeRegistry.h"
#include "Recipe/RecipeGpuTables.h"
#include "Recipe/RecipeServices.h"

namespace Vixen::SVO::Recipe {

static_assert(sizeof(SdfInstruction) == sizeof(YkRecipeGpuTapeInstruction),
              "runtime recipe operand tables must match the kernel tape record ABI");

// Ordinary Output instructions use generated output slots. The channel-capable variant is
// selected by MaterialRef/Attach/default state or by a generated semantic sidecar; a compact
// slot such as MaterialId's 8 is not itself a sidecar request.
inline bool RecipeRequiresMaterialVariant(const RecipeRegistry::RecipeEntry* entry) noexcept {
    if (!entry) return false;
    if (entry->planContextAvailable) return true;
    if (entry->defaultMaterialId != 0u) return true;
    const auto materialSidecarChannel = static_cast<float>(
        RecipeMaterialSidecarChannelFor(SEM_MATERIAL_ID));
    for (const auto& instruction : entry->bytecode) {
        const auto op = static_cast<SdfOpCode>(instruction.opCode);
        if (op == SdfOpCode::MaterialRef || op == SdfOpCode::Attach) return true;
        if (op == SdfOpCode::Output && std::isfinite(instruction.data[0]) &&
            instruction.data[0] == materialSidecarChannel)
            return true;
    }
    return false;
}

inline bool RecipeRequiresEmissionVariant(const RecipeRegistry::RecipeEntry* entry) noexcept {
    if (!entry) return false;
    const float emissionSidecarChannel = static_cast<float>(RecipeSidecarChannelFor(SEM_EMISSION));
    for (const auto& instruction : entry->bytecode) {
        const auto op = static_cast<SdfOpCode>(instruction.opCode);
        if (op == SdfOpCode::AttachEmission) return true;
        if (op == SdfOpCode::Output && std::isfinite(instruction.data[0]) &&
            instruction.data[0] == emissionSidecarChannel)
            return true;
    }
    return false;
}

inline bool RecipeRequiresChannelVariant(const RecipeRegistry::RecipeEntry* entry) noexcept {
    return RecipeRequiresMaterialVariant(entry) || RecipeRequiresEmissionVariant(entry);
}

inline bool RegistryRequiresMaterialVariant(const RecipeRegistry& registry) noexcept {
    for (const std::uint32_t id : registry.Ids())
        if (RecipeRequiresChannelVariant(registry.Get(id))) return true;
    return false;
}

static_assert(RecipeMaterialSidecarChannelFor(SEM_MATERIAL_ID) < SEM_COUNT,
              "generated channel vocabulary must expose MaterialId as a semantic sidecar ordinal");
static_assert(RecipeOutputSlotFor(SEM_MATERIAL_ID) != 0u,
              "generated channel vocabulary must expose a non-distance MaterialId output slot");

[[nodiscard]] inline bool RecipeUsesDeclaredPosition(std::span<const SdfInstruction> bytecode) {
    for (const auto& instruction : bytecode) {
        if (static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::DeclarePosition) return true;
    }
    return false;
}

// Emit one recipe field in the shape used by the edit-mode fallback. Buffered operands make the
// field text depend on opcode shape, not literal values; baked fields retain the pre-R864 literal
// form and its constant-folding behavior.
[[nodiscard]] inline std::string RecipeUberField(const RecipeRegistry::RecipeEntry& entry,
                                                 std::uint32_t recipeId,
                                                 bool buffered = true,
                                                 bool carryMaterialId = false,
                                                 bool carryEmission = false) {
    return RecipeGpuField(entry.bytecode, recipeId, RecipeUsesDeclaredPosition(entry.bytecode),
                          entry.pathInstances, /*glyphIndexBase=*/0u, /*boundedGlyph=*/true,
                          /*readInstructionOperands=*/buffered,
                          /*carryMaterialId=*/carryMaterialId,
                          /*materialDefault=*/entry.defaultMaterialId,
                          /*carryEmission=*/carryEmission);
}

// SpliceProceduralRecipesIntoSource — Lazy-Procedural-Delta-Baseline Inc0 M5 Task 11.
//
// Textually inserts, right after BodyInstanceRayMarch.comp's
// "// VIXEN_UBER_RECIPE_SPLICE_MARKER" line:
//   1. #define VIXEN_UBER_RECIPE_SPLICED (gates the recipeId>=2 branch in main(), so an
//      unspliced source — zero registrations — never references an undeclared identifier)
//   2. one kernel-service-emitted sdfRecipe_<id>(vec3) per registered recipe
//   3. a generated evalRecipeField(uint recipeId, vec3 p) switch dispatching to those functions
//   4. a generated getRecipeBoundSphere(uint recipeId, out vec3 center, out float radius,
//      out float relaxation) switch — each case's bound/relaxation are baked as GLSL float
//      literals directly in the switch body (compile-time constants per case, per Task 11's
//      "no new binding" scope line — registration already forces a recompile, so an SSBO here
//      buys nothing in v1; that one-new-binding budget stays reserved for M6's occupancy grid)
//   5. (M6 Task 13, only when outConcatenatedOccupancyGrid != nullptr) a generated
//      getRecipeOccupancyGrid(uint recipeId, out uint gridOffset, out uint gridDim,
//      out vec3 gridAabbMin, out float gridCellSize) switch — offset/dim/aabbMin/cellSize
//      are baked as GLSL literals per case (same "no metadata SSBO" convention as bound
//      sphere above); the actual dim^3 float values for EVERY registered recipe's grid are
//      concatenated (Ids() ascending order, gridOffset = running float-element offset) into
//      *outConcatenatedOccupancyGrid — the caller uploads that ONE blob to the new SSBO
//      binding this milestone reserves. A recipe with occupancyGridDim==0 (ungridded —
//      DeriveOccupancyGrid declined the program) gets gridDim=0u in its switch case and
//      contributes nothing to the blob; the shader treats gridDim==0 as "no grid available,
//      skip the occupancy fast-path for this instance" (never a hard error).
//   6. (R631, only when outConcatenatedGlyphInstances != nullptr) the registry's one
//      content-deduplicated typed glyph blob is copied into the runtime SSBO payload.
//      GlyphOutline operands already carry its global indices; no outline coordinates or
//      contour buckets are embedded in shader source.
//
// The switch's default case returns a zero-radius bound-sphere miss and a zero field value —
// unreachable in practice (a BodyInstance's recipeId is only ever set to an id the CPU side
// actually registered), but keeps the generated GLSL well-formed regardless (glslang requires
// every path through a value-returning function to return something).
//
// Marker not found -> throws: this means BodyInstanceRayMarch.comp's marker comment was
// edited/removed without updating this splice function, which is a build-breaking drift this
// function should fail loudly on rather than silently produce an un-recipe-aware shader.
inline std::string SpliceProceduralRecipesIntoSource(
    const std::string& rawSource,
    const RecipeRegistry& registry,
    std::vector<float>* outConcatenatedOccupancyGrid = nullptr,
    std::vector<Yeroket::Sdf::Kernels::GlyphOutlineInstance>* outConcatenatedGlyphInstances = nullptr,
    // Optional CPU/editor witness only. The production GPU splice never requests this blob;
    // R894 keeps tape lowering on the CPU until a recipe is baked.
    std::vector<YkRecipeGpuTapeInstruction>* outConcatenatedRecipeTape = nullptr,
    bool forceMaterialVariant = false,
    const RecipeEditSet& editSetIn = {},
    // R894: only the editor preview may read operands from the GPU tape (live edits, before the bake
    // completes). Production, look-dev and every baked recipe keep literal unrolled operands.
    bool editorTapeRoute = false)
{
    static const RecipeEditSet kNoEdits;
    const RecipeEditSet& buffered = editorTapeRoute ? editSetIn : kNoEdits;
    if (outConcatenatedOccupancyGrid) outConcatenatedOccupancyGrid->clear();
    if (outConcatenatedGlyphInstances) outConcatenatedGlyphInstances->clear();
    if (outConcatenatedRecipeTape) outConcatenatedRecipeTape->clear();
    static const std::string kMarker = "// VIXEN_UBER_RECIPE_SPLICE_MARKER";
    const size_t markerPos = rawSource.find(kMarker);
    if (markerPos == std::string::npos) {
        throw std::runtime_error(
            "SpliceProceduralRecipesIntoSource: VIXEN_UBER_RECIPE_SPLICE_MARKER not found in "
            "BodyInstanceRayMarch.comp — the splice anchor was removed or renamed without "
            "updating UberShaderSplice.h");
    }
    const size_t insertPos = markerPos + kMarker.size();

    const auto ids = registry.Ids();  // ascending (RecipeRegistry::Ids' own guarantee)
    if (ids.empty()) {
        // Nothing registered: splice in only the SPLICED macro's absence is correct here —
        // do NOT define VIXEN_UBER_RECIPE_SPLICED, so main()'s recipeId>=2 branch compiles
        // out entirely and the source is byte-identical in spirit to the pre-M5 shader.
        return rawSource;
    }

    // Bounds and grid metadata obey the same binary32 transport contract as operands.
    const auto f = RecipeGlslFloatLiteral;

    const bool materialVariant = forceMaterialVariant || std::any_of(ids.begin(), ids.end(), [&](uint32_t id) {
        return RecipeRequiresChannelVariant(registry.Get(id));
    });
    const bool hasBuffered = !buffered.empty();
    std::vector<uint32_t> tapeBases;
    std::vector<uint32_t> planTapeBases;
    std::vector<uint32_t> planTapeCounts;
    tapeBases.reserve(ids.size());
    planTapeBases.reserve(ids.size());
    planTapeCounts.reserve(ids.size());
    uint32_t tapeOffset = 0u;
    uint32_t maxTapeValueCount = 1u;
    uint32_t maxTapePositionCount = 0u;
    bool hasPlanTape = false;
    for (uint32_t id : ids) {
        const auto* entry = registry.Get(id);
        tapeBases.push_back(tapeOffset);
        planTapeBases.push_back(0u);
        planTapeCounts.push_back(0u);
        if (entry != nullptr && editorTapeRoute && (materialVariant || buffered.count(id) != 0u)) {
            const auto tape = RecipeGpuTape(std::span<const SdfInstruction>(entry->bytecode));
            if (tape.status != YK_RECIPE_GPU_OK || tape.instructions.size() != entry->bytecode.size()) {
                throw std::runtime_error("SpliceProceduralRecipesIntoSource: recipe " + std::to_string(id) +
                    " field tape lowering refused (" + (tape.diagnostic.empty() ? "no diagnostic" : tape.diagnostic) + ")");
            }
            maxTapeValueCount = std::max(maxTapeValueCount, tape.valueCount);
            maxTapePositionCount = std::max(maxTapePositionCount, tape.positionCount);
            if (outConcatenatedRecipeTape) {
                outConcatenatedRecipeTape->insert(outConcatenatedRecipeTape->end(),
                    tape.instructions.begin(), tape.instructions.end());
            }
            tapeOffset += static_cast<uint32_t>(tape.instructions.size());
        }
        if (entry != nullptr && editorTapeRoute && entry->planContextAvailable) {
            const auto planTape = RecipeGpuTape(*entry);
            if (planTape.status != YK_RECIPE_GPU_OK || planTape.instructions.empty()) {
                throw std::runtime_error("SpliceProceduralRecipesIntoSource: recipe " + std::to_string(id) +
                    " plan tape lowering refused (" +
                    (planTape.diagnostic.empty() ? "no diagnostic" : planTape.diagnostic) + ")");
            }
            planTapeBases.back() = tapeOffset;
            planTapeCounts.back() = static_cast<uint32_t>(planTape.instructions.size());
            maxTapeValueCount = std::max(maxTapeValueCount, planTape.valueCount);
            maxTapePositionCount = std::max(maxTapePositionCount, planTape.positionCount);
            hasPlanTape = true;
            if (outConcatenatedRecipeTape) {
                outConcatenatedRecipeTape->insert(outConcatenatedRecipeTape->end(),
                    planTape.instructions.begin(), planTape.instructions.end());
            }
            tapeOffset += static_cast<uint32_t>(planTape.instructions.size());
        }
    }

    std::ostringstream out;
    out << "\n#define VIXEN_UBER_RECIPE_SPLICED 1\n";
    if (hasPlanTape) {
        out << "#define RECIPE_TAPE_VALUE_COUNT " << maxTapeValueCount << "\n"
            << "#define RECIPE_TAPE_POSITION_COUNT " << maxTapePositionCount << "\n"
            << "#define RECIPE_TAPE_SHARED_CHUNK 0\n"
            << "#include \"recipe/RecipeTapeEval.g.glsl\"\n"
            << "#undef RECIPE_TAPE_VALUE_COUNT\n"
            << "#undef RECIPE_TAPE_POSITION_COUNT\n"
            << "#undef RECIPE_TAPE_SHARED_CHUNK\n";
    }

    // Recipe-Diversity-Stress-Scene Inc6 M2: a recipe containing DeclarePosition (M1's
    // spatial-contract opcode) MUST be emitted with emitDeclaredPositionOutParam=true —
    // The kernel service's DeclarePosition lowering writes
    // `declaredPos = vec3(...)`, which only compiles when the function signature actually
    // declares that out-param (asserted in Debug, a raw GLSL compile error in Release either
    // way). Every OTHER recipe (the overwhelming majority — every pre-Inc6 demo, and every
    // Inc6-diversity-demo recipe that happens not to use DeclarePosition) keeps the plain
    // 3-arg signature unchanged, so this is genuinely per-recipe opt-in, not a blanket
    // signature change. The declared position itself is never read back by evalRecipeField's
    // own callers (traceUberRecipeBody/occupancy sampling already get an instance's placement
    // from RecipeEntry::boundCenter, authored separately at registration) — the out-param
    // exists solely so DeclarePosition's assignment has somewhere to go; a throwaway local at
    // the call site (below) is all production code needs.
    for (uint32_t id : ids) {
        const RecipeRegistry::RecipeEntry* entry = registry.Get(id);
        // Register() already guarantees a non-null, non-empty bytecode for every id in Ids() —
        // defensive only, mirrors the assert-not-throw discipline the CPU emitter itself uses.
        if (!entry) continue;
        const bool bufferedRecipe = buffered.count(id) != 0u;
        const bool usesTape = editorTapeRoute && (materialVariant || bufferedRecipe);
        std::string field = RecipeUberField(*entry, id, usesTape, materialVariant, materialVariant);
        if (field.empty()) {
            for (std::size_t instructionIndex = 0; instructionIndex < entry->bytecode.size(); ++instructionIndex) {
                const auto op = static_cast<SdfOpCode>(entry->bytecode[instructionIndex].opCode);
                if (op == SdfOpCode::SampleSurface || op == SdfOpCode::Instance) {
                    throw std::runtime_error("SpliceProceduralRecipesIntoSource: recipe " + std::to_string(id) +
                        " refused at instruction " + std::to_string(instructionIndex) + " (" +
                        std::string(SdfOpCodeName(op)) + "): GLSL field consumer cannot expand set operands");
                }
            }
            throw std::runtime_error("SpliceProceduralRecipesIntoSource: recipe GPU service returned no field");
        }
        out << field << "\n";
    }

    if (outConcatenatedGlyphInstances) {
        const auto blob = registry.GlyphOutlineBlob();
        outConcatenatedGlyphInstances->assign(blob.begin(), blob.end());
    }

    // params (Recipe-Parameterization M2 Task 6): threaded through as a plain function
    // argument, following the TraceWorld.glsl legacy-path precedent (BodyInstance.recipeParams
    // read out of the SSBO once at the call site, passed down as an argument — not re-indexed
    // from the SSBO inside deeply-nested functions). Every case takes it uniformly even though
    // only ReadParam/ReadParamFloat3-using recipes reference it.
    out << "float evalRecipeField(uint recipeId, vec3 p, float params[6]"
        << (materialVariant ? ", out uint materialId, out float emission" : "") << ") {\n"
           "  vec3 unusedDeclaredPos;\n"
           "  switch (recipeId) {\n";
    for (uint32_t id : ids) {
        const RecipeRegistry::RecipeEntry* entry = registry.Get(id);
        if (!entry) continue;
        const auto idIt = std::find(ids.begin(), ids.end(), id);
        const std::size_t index = static_cast<std::size_t>(idIt - ids.begin());
        const uint32_t tapeBase = tapeBases[index];
        const bool usesTape = editorTapeRoute && (materialVariant || buffered.count(id) != 0u);
        out << "    case " << id << "u: ";
        if (editorTapeRoute && entry->planContextAvailable) {
            if (planTapeCounts[index] == 0u) {
                throw std::runtime_error("SpliceProceduralRecipesIntoSource: recipe " + std::to_string(id) +
                    " has plan provenance but no lowered plan tape");
            }
            out << "{ float baseDistance = sdfRecipe_" << id << "(p, params";
            if (usesTape) out << ", " << tapeBase << "u";
            if (RecipeUsesDeclaredPosition(entry->bytecode)) out << ", unusedDeclaredPos";
            if (materialVariant) out << ", materialId, emission";
            out << "); float planDistance = 0.0; uint planClauses = 0u; "
                << "if (!EvalRecipeTape(" << planTapeBases[index] << "u, " << planTapeCounts[index]
                << "u, p, params, planDistance, unusedDeclaredPos, planClauses)) return baseDistance; "
                << "return ";
            switch (entry->planLayerOp) {
                case 0u: out << "SdfCore_Union(baseDistance, planDistance)"; break;
                case 1u: out << "SdfCore_SmoothUnion(baseDistance, planDistance, "
                             << f(entry->planBlendRadius) << ")"; break;
                case 2u: out << "SdfCore_Subtract(baseDistance, planDistance)"; break;
                case 3u: out << "SdfCore_Intersect(baseDistance, planDistance)"; break;
                default:
                    throw std::runtime_error("SpliceProceduralRecipesIntoSource: recipe " + std::to_string(id) +
                        " has unsupported plan layer operation " + std::to_string(entry->planLayerOp));
            }
            out << "; }\n";
            continue;
        }
        out << "return sdfRecipe_" << id << "(p, params";
        if (usesTape) out << ", " << tapeBase << "u";
        if (RecipeUsesDeclaredPosition(entry->bytecode)) {
            out << ", unusedDeclaredPos";
        }
        if (materialVariant) out << ", materialId, emission";
        out << ");\n";
    }
    out << "    default: return 0.0;\n"
           "  }\n"
           "}\n";
    if (materialVariant) {
        out << "float evalRecipeField(uint recipeId, vec3 p, float params[6]) {\n"
               "  uint unusedMaterial; float unusedEmission;\n"
               "  return evalRecipeField(recipeId, p, params, unusedMaterial, unusedEmission);\n"
               "}\n";
    }

    out << "void getRecipeBoundSphere(uint recipeId, out vec3 center, out float radius, "
           "out float relaxation) {\n"
           "  switch (recipeId) {\n";
    for (uint32_t id : ids) {
        const RecipeRegistry::RecipeEntry* entry = registry.Get(id);
        if (!entry) continue;
        const auto slot = static_cast<std::size_t>(std::find(ids.begin(), ids.end(), id) - ids.begin());
        if (buffered.count(id) != 0u) {
            out << "    case " << id << "u: center = recipeMeta[" << slot
                << "u].boundSphere.xyz; radius = recipeMeta[" << slot
                << "u].boundSphere.w; relaxation = uintBitsToFloat(recipeMeta[" << slot
                << "u].words.w); return;\n";
            continue;
        }
        out << "    case " << id << "u: center = vec3("
            << f(entry->boundCenter.x) << ", " << f(entry->boundCenter.y) << ", " << f(entry->boundCenter.z)
            << "); radius = " << f(entry->boundRadius) << "; relaxation = "
            << f(entry->stepRelaxation) << "; return;\n";
    }
    out << "    default: center = vec3(0.0); radius = 0.0; relaxation = 1.0; return;\n"
           "  }\n"
           "}\n";

    // M6 Task 13: occupancy-grid lookup switch + concatenated blob (see header comment's
    // point 5). Emitted unconditionally (even when outConcatenatedOccupancyGrid is null and
    // no caller will ever upload the blob) so the shader's getRecipeOccupancyGrid symbol
    // always exists once ANY recipe is registered — matching getRecipeBoundSphere's own
    // "declared whenever the splice fires at all" discipline; a caller that doesn't pass the
    // out-param simply never gets non-zero gridDim cases (every case falls through to the
    // default gridDim=0u), which the shader already treats as "no grid, skip nothing extra."
    out << "void getRecipeOccupancyGrid(uint recipeId, out uint gridOffset, out uint gridDim, "
           "out vec3 gridAabbMin, out float gridCellSize) {\n"
           "  switch (recipeId) {\n";
    uint32_t runningOffset = 0;
    for (uint32_t id : ids) {
        const RecipeRegistry::RecipeEntry* entry = registry.Get(id);
        if (!entry) continue;
        const auto slot = static_cast<std::size_t>(std::find(ids.begin(), ids.end(), id) - ids.begin());
        if (buffered.count(id) != 0u) {
            out << "    case " << id << "u: gridOffset = recipeMeta[" << slot
                << "u].words.y; gridDim = recipeMeta[" << slot
                << "u].words.z; gridAabbMin = recipeMeta[" << slot
                << "u].gridAabbMinCell.xyz; gridCellSize = recipeMeta[" << slot
                << "u].gridAabbMinCell.w; return;\n";
            continue;
        }
        if (entry->occupancyGridDim == 0 || entry->occupancyGridValues.empty()) continue;
        out << "    case " << id << "u: gridOffset = " << runningOffset << "u; gridDim = "
            << entry->occupancyGridDim << "u; gridAabbMin = vec3("
            << f(entry->occupancyGridAabbMin.x) << ", " << f(entry->occupancyGridAabbMin.y) << ", "
            << f(entry->occupancyGridAabbMin.z) << "); gridCellSize = "
            << f(entry->occupancyGridCellSize) << "; return;\n";
        runningOffset += static_cast<uint32_t>(entry->occupancyGridValues.size());
    }
    out << "    default: gridOffset = 0u; gridDim = 0u; gridAabbMin = vec3(0.0); "
           "gridCellSize = 0.0; return;\n"
           "  }\n"
           "}\n";

    if (outConcatenatedOccupancyGrid) {
        *outConcatenatedOccupancyGrid = BuildRecipeGpuTables(registry, buffered).occupancy;
    }

    std::string spliced = rawSource.substr(0, insertPos) + out.str() + rawSource.substr(insertPos);
    // R896: the tape and metadata bindings are declared statically (RecipeEditBindings.glsl,
    // included before the marker) and allocated by the generator. The splice only selects the
    // variant, ahead of that include: TAPE whenever any field reads operands from the tape,
    // MATERIAL for the material-capable fields, EDIT for the active edit set's metadata rows.
    std::string variantDefines;
    if (editorTapeRoute && (materialVariant || hasBuffered || hasPlanTape)) variantDefines += "#define VIXEN_UBER_RECIPE_TAPE 1\n";
    if (materialVariant) variantDefines += "#define VIXEN_UBER_RECIPE_MATERIAL 1\n";
    if (hasBuffered) variantDefines += "#define VIXEN_UBER_RECIPE_EDIT 1\n";
    if (!variantDefines.empty()) {
        // After the #version line (GLSL requires it first); a fragment without one takes the
        // defines at its top.
        const size_t versionPos = spliced.find("#version");
        const size_t lineEnd = versionPos == std::string::npos ? std::string::npos
                                                               : spliced.find('\n', versionPos);
        spliced.insert(lineEnd == std::string::npos ? 0 : lineEnd + 1, variantDefines);
    }
    return spliced;
}

// Convenience overload for consumers that only need the edit set and do not collect runtime
// payloads. Keep the payload-bearing form above explicit so existing material-tape call sites
// retain their ABI while R864.1 callers can pass a set directly as the fifth optional argument.
inline std::string SpliceProceduralRecipesIntoSource(
    const std::string& rawSource,
    const RecipeRegistry& registry,
    const RecipeEditSet& buffered) {
    return SpliceProceduralRecipesIntoSource(rawSource, registry, nullptr, nullptr, nullptr,
                                             false, buffered, /*editorTapeRoute=*/true);
}

inline std::string SpliceProceduralRecipesIntoSource(
    const std::string& rawSource,
    const RecipeRegistry& registry,
    std::vector<float>* outConcatenatedOccupancyGrid,
    std::vector<Yeroket::Sdf::Kernels::GlyphOutlineInstance>* outConcatenatedGlyphInstances,
    const RecipeEditSet& buffered) {
    return SpliceProceduralRecipesIntoSource(rawSource, registry, outConcatenatedOccupancyGrid,
                                             outConcatenatedGlyphInstances, nullptr, false, buffered,
                                             /*editorTapeRoute=*/true);
}

} // namespace Vixen::SVO::Recipe
