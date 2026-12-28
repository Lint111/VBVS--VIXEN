#pragma once

#include "Recipe/SdfInstruction.h"
#include <glm/glm.hpp>
#include <algorithm>
#include <cmath>
#include <limits>
#include <span>
#include <vector>

namespace Vixen::SVO::Recipe {

// A contiguous closed expression in DrawnProgram. Outside this local box
// distance is at least slope * the largest positive coordinate excess.
// Only hard minima expose independent children. Cuts, warps, dynamic reads
// and unknown operators retain the enclosing program and its original bound.
struct RecipeCall {
    size_t begin, end;

    // A missing proof still occupies the same range and certificate words.
    // Every finite point lies in this box, so even a negative incumbent
    // cannot exclude the call. Zero slope alone would not suffice.
    glm::vec3 low{std::numeric_limits<float>::lowest()};
    glm::vec3 high{std::numeric_limits<float>::max()};
    float slope = 0.f;

    bool Bounded() const { return slope > 0.f; }
};

inline std::vector<RecipeCall> RecipeCalls(std::span<const SdfInstruction> program) {
    // The stack stores offsets into the ordered frontier. A smooth operation
    // folds both operands back into one call, including any hard minima below it.
    std::vector<size_t> stack;
    std::vector<RecipeCall> calls;
    for (size_t i = 0; i < program.size(); ++i) {
        const auto& in = program[i];
        if (in.paramMask) return {};
        const auto op = static_cast<SdfOpCode>(in.opCode);
        const auto& d = in.data;
        if (op == SdfOpCode::Union || op == SdfOpCode::SmoothUnion) {
            if (stack.size() < 2) return {};
            stack.pop_back();
            if (op == SdfOpCode::Union) continue;
            const size_t first = stack.back();
            auto& group = calls[first];
            for (size_t j = first + 1; j < calls.size(); ++j) {
                group.low = glm::min(group.low, calls[j].low);
                group.high = glm::max(group.high, calls[j].high);
                group.slope = std::min(group.slope, calls[j].slope);
            }
            group.end = i + 1;
            if (group.Bounded() && d[2] >= 1.e-5f && d[2] <= 1.e3f) {
                // Polynomial smooth min depresses the lesser operand by at most k/4.
                const float reach = (0.25f * d[2] + 0.0005f) / group.slope;
                group.low -= reach;
                group.high += reach;
            } else {
                group = {group.begin, group.end};
            }
            calls.resize(first + 1);
            continue;
        }
        // Only instruction shape determines which calls get lowered.
        stack.push_back(calls.size());
        calls.push_back({i, i + 1});
        glm::vec3 c, r;
        if (op == SdfOpCode::Sphere) {
            c = {d[0], d[1], d[2]};
            r = glm::vec3(d[3]);
        } else if (op == SdfOpCode::RoundedBox || op == SdfOpCode::Ellipsoid) {
            c = {d[4], d[5], d[6]};
            r = {d[0], d[1], d[2]};
            if (op == SdfOpCode::RoundedBox && !(d[3] >= 0 && d[3] <= 1024)) continue;
        } else return {};
        // Stay in the finite domain of the generated operator (including
        // Ellipsoid's denominator clamp). Unknown values never prove absence.
        if (!glm::all(glm::lessThanEqual(glm::abs(c), glm::vec3(1024))) ||
            !glm::all(glm::greaterThanEqual(r, glm::vec3(0.0001f))) ||
            !glm::all(glm::lessThanEqual(r, glm::vec3(1024)))) continue;
        // k1 <= k0 / minRadius outside an ellipsoid. k0 - 1 is at least
        // the coordinate excess divided by maxRadius. Do not assume unit slope.
        const float slope = op == SdfOpCode::Ellipsoid
            ? std::min({r.x, r.y, r.z}) / std::max({r.x, r.y, r.z}) : 1.f;
        const float padding = 0.0005f / slope;
        calls.back() = {i, i + 1, c - r - padding, c + r + padding, slope};
    }
    if (stack.size() != 1) return {};
    return calls;
}

} // namespace Vixen::SVO::Recipe
