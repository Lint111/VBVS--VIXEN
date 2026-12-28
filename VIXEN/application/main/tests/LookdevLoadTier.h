#pragma once

#include "graph/LookdevSceneDefinition.h"

namespace Vixen::App::Lookdev {

constexpr float kCopySpacing = 12.0f;                       // world units between look-dev copies
// Copies per side for each instance tier: 1x1, 3x3, 7x7, 13x13 copies of the 13-instance scene.
constexpr std::array<int, 4> kTierSide{{1, 3, 7, 13}};

// Tiles the look-dev instances (one per material recipe) over side x side copies centered on the
// original scene. `recipeOverride` != 0 moves the Hull instances onto that recipe id (recipe swap).
inline std::vector<Vixen::SVO::BodyInstanceGpu> BuildTier(
    const std::vector<Vixen::SVO::BodyInstanceGpu>& base, int tier, uint32_t recipeOverride, float colourPhase) {
    const int side = kTierSide[static_cast<size_t>(tier)];
    std::vector<Vixen::SVO::BodyInstanceGpu> instances;
    instances.reserve(base.size() * static_cast<size_t>(side) * static_cast<size_t>(side));
    for (int i = 0; i < side; ++i) {
        for (int j = 0; j < side; ++j) {
            const glm::vec3 offset{(static_cast<float>(i) - 0.5f * static_cast<float>(side - 1)) * kCopySpacing,
                                   0.0f,
                                   (static_cast<float>(j) - 0.5f * static_cast<float>(side - 1)) * kCopySpacing};
            for (Vixen::SVO::BodyInstanceGpu instance : base) {
                // Base transforms are pure translations (unit scale, no rotation), so the copy
                // offset adds to the local-to-world translation and subtracts from its inverse.
                for (int row = 0; row < 3; ++row) {
                    instance.transform.localToWorld.rows[row][3] += offset[row];
                    instance.transform.worldToLocal.rows[row][3] -= offset[row];
                }
                // Deterministic per-copy colour variation; the phase animates it across frames.
                const float v = 0.5f + 0.5f * std::sin(colourPhase + 0.7f * static_cast<float>(i) +
                                                       1.3f * static_cast<float>(j));
                instance.material.color[0] *= 0.75f + 0.25f * v;
                instance.material.color[2] *= 1.0f - 0.25f * v;
                if (recipeOverride != 0 && instance.material.recipeId == RecipeId(Material::Hull))
                    instance.material.recipeId = recipeOverride;
                instances.push_back(instance);
            }
        }
    }
    return instances;
}

} // namespace Vixen::App::Lookdev
