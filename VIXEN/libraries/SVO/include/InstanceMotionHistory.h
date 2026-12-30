#pragma once

#include "ShellOctreeGpu.h"
#include <unordered_map>
#include <vector>

namespace Vixen::SVO {

// Producer-side payload: TKindRef is the source kind's generated Ref, copied
// from its row. generation is the store's slot generation, never a render index.
// The producer retains this typed identity; the GPU only needs correspondence.
template<class TKindRef>
struct BodyInstanceSource {
    TKindRef sourceRef;
    uint64_t generation;
    BodyInstanceGpu instance;
};

// One cache per producer/viewport, advanced once for each rendered frame. This
// stores previous values under supplied identities; it does not allocate IDs.
template<class TKindRef, class THash = std::hash<TKindRef>>
class InstanceMotionHistory {
public:
    std::vector<BodyInstanceGpu> ResolveFrame(const std::vector<BodyInstanceSource<TKindRef>>& rows) {
        std::vector<float> unused;
        return ResolveFrame(rows, {}, unused);
    }

    // The result ranges name a single submission list, including the history
    // needed by moving bodies. Keep only the current input list across frames.
    std::vector<BodyInstanceGpu> ResolveFrame(const std::vector<BodyInstanceSource<TKindRef>>& rows,
                                               std::span<const float> inputs, std::vector<float>& frame) {
        if (inputs.size() > UINT32_MAX || previousInputs_.size() > UINT32_MAX - inputs.size())
            throw std::length_error("motion input address overflow");
        frame.assign(inputs.begin(), inputs.end());
        frame.insert(frame.end(), previousInputs_.begin(), previousInputs_.end());
        std::unordered_map<TKindRef, Snapshot, THash> next;
        std::unordered_map<TKindRef, size_t, THash> occurrences;
        for (const auto& row : rows) ++occurrences[row.sourceRef];
        std::vector<BodyInstanceGpu> result;
        result.reserve(rows.size());
        for (const auto& row : rows) {
            auto instance = row.instance;
            instance.motion.valid = 0u;
            instance.motion.previousLocalToWorld = ToMat4(instance.transform.localToWorld);
            const auto previous = previous_.find(row.sourceRef);
            const bool unique = occurrences[row.sourceRef] == 1u;
            auto& material = instance.material;
            const bool matched = unique && previous != previous_.end() &&
                previous->second.generation == row.generation &&
                previous->second.material.recipeId == material.recipeId &&
                previous->second.material.providerKind == material.providerKind;
            const auto current = instance.Inputs(inputs);
            bool rigid = false;
            instance.previousValues = instance.values;
            if (matched) {
                const auto& prior = previous->second;
                const auto range = prior.values;
                if (current.size() == instance.values.count && current.size() == range.count &&
                    range.first <= previousInputs_.size() && range.count <= previousInputs_.size() - range.first) {
                    instance.previousValues = {static_cast<uint32_t>(inputs.size()) + range.first, range.count};
                    rigid = current.empty() || std::memcmp(current.data(), previousInputs_.data() + range.first,
                                                           current.size_bytes()) == 0;
                }
            }
            // A new frame number or a relocation alone is not a deformation.
            if (rigid && std::memcmp(&previous->second.material, &material,
                                     offsetof(BodyInstanceMaterialGpu, recipeFrame)) == 0) {
                instance.motion.previousLocalToWorld = ToMat4(previous->second.localToWorld);
                instance.motion.valid = 1u;
            }
            if (unique) next.emplace(row.sourceRef, Snapshot{
                row.generation, instance.transform.localToWorld, instance.material, instance.values});
            result.push_back(instance);
        }
        previousInputs_.assign(inputs.begin(), inputs.end());
        previous_ = std::move(next); // Deleted identities cannot regain stale correspondence.
        return result;
    }

    void Reset() { previous_.clear(); previousInputs_.clear(); }

private:
    struct Snapshot {
        uint64_t generation;
        Affine3x4Gpu localToWorld;
        BodyInstanceMaterialGpu material;
        RecipeValueRange values;
    };
    std::vector<float> previousInputs_;
    std::unordered_map<TKindRef, Snapshot, THash> previous_;
};

} // namespace Vixen::SVO
