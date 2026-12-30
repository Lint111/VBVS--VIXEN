#pragma once

#include "Generated/InstanceBound.g.h"
#include "Recipe/RecipeRegistry.h"
#include "Recipe/RecipeGpuTables.h"
#include "Nodes/RecipeLodBandTable.h"
#include "ShellOctreeGpu.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace Vixen::RenderGraph {

// The world-space bound sphere used for a parent and for world queries must
// enclose everything the primary march (TraceWorld.glsl) can hit for that instance,
// otherwise the march never visits the instance in the tiles it covers:
//   - registry recipes (procedural, recipeId >= 2) are traced inside
//     the instance frame sphere or the compiled range sphere from
//     RecipeEntry::boundCenter/boundRadius, in instance-local space;
//   - legacy procedural recipes 0/1 (ShellRoot) are traced inside a sphere of
//     radius params.x (+ |params.y| for the displaced sphere) + 0.01 at the local origin;
//   - stored ESVO bodies occupy the octree's [0,1]^3 grid scaled to the fixed 10-unit
//     instance-local span (kWorldGridSize, BodyOctreeSceneNode.cpp).
struct RecipeBoundSphere {
    glm::vec3 center{0.0f};
    float radius = 0.0f;
    std::shared_ptr<const Vixen::SVO::Recipe::CompiledRecipeField> field{};
};
using RecipeBoundSpheres = std::unordered_map<uint32_t, RecipeBoundSphere>;

// The range spheres published with the compiled recipe directory.
inline RecipeBoundSpheres CollectRecipeBoundSpheres(const Vixen::SVO::RecipeRegistry& registry,
    const Vixen::SVO::Recipe::RecipeFieldCache& fields = {}) {
    RecipeBoundSpheres spheres;
    for (uint32_t id : registry.Ids()) {
        if (const auto* entry = registry.Get(id)) {
            const auto field = fields.find(id);
            // Camera splitting needs a cover of the entire parent. A local
            // query can still prune individual siblings that have proofs.
            const bool covered = field != fields.end() && field->second &&
                std::ranges::all_of(field->second->calls, &Vixen::SVO::Recipe::RecipeCall::Bounded);
            spheres[id] = {entry->boundCenter, entry->boundRadius, covered ? field->second : nullptr};
        }
    }
    return spheres;
}

inline constexpr float kStoredLocalSpan = 10.0f; // unit octree to instance space

inline Vixen::Codegen::Gpu::InstanceBound DeriveInstanceBound(const Vixen::SVO::BodyInstanceGpu& instance,
                                                              const RecipeBoundSpheres& recipes,
        std::span<const float> hostValues = {}) {
    constexpr uint32_t kProviderProcedural = 1u;  // SceneBindings.glsl PROVIDER_PROCEDURAL
    constexpr uint32_t kFirstRegistryRecipe = 2u;  // ids 0/1 are the legacy analytic spheres

    const auto& material = instance.material;
    RecipeBoundSphere local;
    if (material.providerKind != kProviderProcedural) {
        local.center = glm::vec3(0.5f * kStoredLocalSpan);
        local.radius = 0.5f * kStoredLocalSpan * std::sqrt(3.0f);
    } else if (material.recipeId < kFirstRegistryRecipe) {
        const auto inputs = instance.Inputs(hostValues);
        const float displacement = material.recipeId == 1u && inputs.size() >= 2 ? std::fabs(inputs[1]) : 0.0f;
        local.radius = (inputs.empty() ? 0.0f : inputs.front()) + displacement + 0.01f;
    } else if (const auto found = recipes.find(material.recipeId); found != recipes.end()) {
        local = {found->second.center, found->second.radius};
        if (material.recipeFrame && material.recipeBoundRadius > 0.0f) {
            local = {{material.recipeBoundCenterX, material.recipeBoundCenterY, material.recipeBoundCenterZ},
                     material.recipeBoundRadius};
        }
    }
    // An unregistered recipe id keeps a zero radius: the shader's default case returns a
    // zero-radius bound, so the march never hits it either.

    const auto& localToWorld = instance.transform.localToWorld;
    const glm::vec3 center = Vixen::SVO::TransformPoint(localToWorld, local.center);
    Vixen::Codegen::Gpu::InstanceBound bound{};
    bound.centerX = center.x;
    bound.centerY = center.y;
    bound.centerZ = center.z;
    bound.radius = std::max(local.radius, 0.0f) * Vixen::SVO::MaximumAxisScale(localToWorld);
    return bound;
}

inline bool PositiveUniformFrame(const Vixen::SVO::BodyInstanceGpu& instance) {
    const auto& m = instance.transform.localToWorld.rows;
    return m[0][0] > 0.f && m[0][0] == m[1][1] && m[0][0] == m[2][2] &&
        m[0][1] == 0.f && m[0][2] == 0.f && m[1][0] == 0.f &&
        m[1][2] == 0.f && m[2][0] == 0.f && m[2][1] == 0.f;
}

// An LOD shell has its own analyzed sphere. A zero radius forces traversal
// of the group. Keep the tighter base sphere for projection and LOD selection.
inline float ShadowRangeRadius(const Vixen::SVO::BodyInstanceGpu& instance,
                               const Vixen::Codegen::Gpu::InstanceBound& parent,
                               const RecipeBoundSpheres& recipes, const RecipeLodBandTable& ladders) {
    const auto& material = instance.material;
    if (material.providerKind != 1u || !PositiveUniformFrame(instance) || !(parent.radius > 0.f))
        return 0.f;
    // applyInstanceBound replaces the sphere of every selected variant.
    if (material.recipeId < 2u || (material.recipeFrame && material.recipeBoundRadius > 0.f))
        return parent.radius;
    const auto slot = ladders.SlotOf(material.recipeId);
    if (!slot) return parent.radius;
    const size_t first = size_t(slot) * kLodBandsPerRecipe;
    if (first + kLodBandsPerRecipe > ladders.rows.size()) return 0.f;

    const auto& frame = instance.transform.localToWorld;
    const glm::dvec3 center(parent.centerX, parent.centerY, parent.centerZ);
    float radius = parent.radius;
    for (size_t i = first; i < first + kLodBandsPerRecipe; ++i) {
        const auto id = ladders.rows[i].variantRecipeId;
        if (id == kLodSelfRecipe || (i > first && id == ladders.rows[i - 1].variantRecipeId)) continue;
        const auto it = recipes.find(id);
        if (id < 2u || it == recipes.end() || !(it->second.radius > 0.f)) return 0.f;
        const auto& shell = it->second;
        const auto other = Vixen::SVO::TransformPoint(frame, shell.center);
        const double reach = glm::distance(center, glm::dvec3(other)) + double(shell.radius) * frame.rows[0][0];
        if (!std::isfinite(reach)) return 0.f;
        radius = std::max(radius, std::nextafter(float(reach), std::numeric_limits<float>::infinity()));
    }
    return radius;
}

// Keep source order within a parent. One prefix feeds every world query,
// independently of camera rejection. The suffix has no per-instance cap.
inline int32_t BuildCameraBounds(std::span<const Vixen::SVO::BodyInstanceGpu> instances,
    const RecipeBoundSpheres& recipes, const RecipeLodBandTable& ladders,
    std::vector<Vixen::Codegen::Gpu::InstanceBound>& rows, std::span<const float> hostValues = {}) {
    rows.resize(instances.size());
    for (size_t i = 0; i < instances.size(); ++i) {
        const auto& instance = instances[i];
        const auto& material = instance.material;
        const auto parent = DeriveInstanceBound(instance, recipes, hostValues);
        rows[i] = parent;
        const auto field = recipes.find(material.recipeId);
        std::span<const Vixen::SVO::Recipe::RecipeCall> calls;
        // Shells and animated parameters need their own proof. Keep the
        // original march for transforms outside the certified frame.
        if (material.providerKind == 1u && material.recipeId >= 2u && !material.recipeFrame &&
            ladders.SlotOf(material.recipeId) == 0 && PositiveUniformFrame(instance) &&
            field != recipes.end() && field->second.field && parent.radius > 0.f)
            calls = field->second.field->calls;
        const auto count = std::max<size_t>(1, calls.size());
        if (rows.size() + count > INT32_MAX) throw std::length_error("camera call address overflow");
        for (size_t j = 0; j < count; ++j) {
            auto row = parent;
            row.parent = static_cast<int32_t>(i);
            if (!calls.empty()) {
                const auto& frame = instance.transform.localToWorld;
                const auto& call = calls[j];
                const auto center = Vixen::SVO::TransformPoint(frame, 0.5f * (call.low + call.high));
                const auto reach = 0.5f * (call.high - call.low) * frame.rows[0][0];
                // Round outwards through the affine transform and world translation.
                const auto half = reach + 16.f * std::numeric_limits<float>::epsilon() *
                    (glm::abs(center) + glm::vec3(parent.radius + 1.f));
                row.centerX = center.x; row.centerY = center.y; row.centerZ = center.z;
                row.halfX = half.x; row.halfY = half.y; row.halfZ = half.z;
            }
            rows.push_back(row);
        }
    }
    return static_cast<int32_t>(rows.size() - instances.size());
}

} // namespace Vixen::RenderGraph
