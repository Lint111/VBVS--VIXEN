#pragma once

#include "Recipe/RecipeRegistry.h"

#include <cstddef>
#include <cstdint>
#include <set>
#include <vector>

namespace Vixen::SVO::Recipe {

// R864.1 fallback: only recipes in this set are emitted with runtime operands while an edit is
// active. All other recipes keep literal operands and metadata in the generated source, so the
// steady-state shader remains the constant-folded wave measured before recipe editing.
using RecipeEditSet = std::set<std::uint32_t>;

// std430 mirror of RecipeOperandBindings.glsl's RecipeMetaRow (three vec4s / 48 bytes).
struct RecipeMetaRowGpu {
    float boundCenter[3]{};
    float boundRadius = 0.0f;
    float gridAabbMin[3]{};
    float gridCellSize = 0.0f;
    std::uint32_t operandBase = 0u;
    std::uint32_t gridOffset = 0u;
    std::uint32_t gridDim = 0u;
    float stepRelaxation = 1.0f;
};
static_assert(sizeof(RecipeMetaRowGpu) == 48, "RecipeMetaRow is three std430 vec4s");

struct RecipeGpuTables {
    std::vector<SdfInstruction> operands; // buffered recipes' closed programs, concatenated
    std::vector<RecipeMetaRowGpu> meta;    // one row per registry slot
    std::vector<float> occupancy;          // baked grids first, buffered grids after them
};

[[nodiscard]] inline bool RecipeHasOccupancyGrid(const RecipeRegistry::RecipeEntry& entry) {
    return entry.occupancyGridDim != 0u && !entry.occupancyGridValues.empty();
}

[[nodiscard]] inline RecipeGpuTables BuildRecipeGpuTables(const RecipeRegistry& registry,
                                                          const RecipeEditSet& buffered = {}) {
    RecipeGpuTables tables;
    const auto ids = registry.Ids();
    tables.meta.resize(ids.size());

    // Baked grids retain their source offsets. Buffered grids are appended after them and read
    // through their metadata row, so a shape-keeping edit never changes a baked literal offset.
    for (std::uint32_t id : ids) {
        const auto* entry = registry.Get(id);
        if (entry == nullptr || buffered.count(id) != 0u || !RecipeHasOccupancyGrid(*entry)) continue;
        tables.occupancy.insert(tables.occupancy.end(), entry->occupancyGridValues.begin(),
                                entry->occupancyGridValues.end());
    }

    for (std::size_t slot = 0; slot < ids.size(); ++slot) {
        const auto* entry = registry.Get(ids[slot]);
        auto& row = tables.meta[slot];
        if (entry == nullptr || buffered.count(ids[slot]) == 0u) continue;
        row.boundCenter[0] = entry->boundCenter.x;
        row.boundCenter[1] = entry->boundCenter.y;
        row.boundCenter[2] = entry->boundCenter.z;
        row.boundRadius = entry->boundRadius;
        row.gridAabbMin[0] = entry->occupancyGridAabbMin.x;
        row.gridAabbMin[1] = entry->occupancyGridAabbMin.y;
        row.gridAabbMin[2] = entry->occupancyGridAabbMin.z;
        row.gridCellSize = entry->occupancyGridCellSize;
        row.stepRelaxation = entry->stepRelaxation;
        row.operandBase = static_cast<std::uint32_t>(tables.operands.size());
        tables.operands.insert(tables.operands.end(), entry->bytecode.begin(), entry->bytecode.end());
        if (RecipeHasOccupancyGrid(*entry)) {
            row.gridOffset = static_cast<std::uint32_t>(tables.occupancy.size());
            row.gridDim = entry->occupancyGridDim;
            tables.occupancy.insert(tables.occupancy.end(), entry->occupancyGridValues.begin(),
                                    entry->occupancyGridValues.end());
        }
    }
    return tables;
}

} // namespace Vixen::SVO::Recipe
