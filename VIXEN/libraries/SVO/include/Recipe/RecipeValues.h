#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Vixen::SVO {

/**
 * Where a body's recipe input values lie in the host's value list. The host sets this; the start index in the
 * GPU record is written by the node. Several bodies may name the same range: they then share the values, and one
 * changed value changes all of them. count 0 means "use the recipe's defaults".
 */
struct RecipeValueRange {
    uint32_t first = 0;
    uint32_t count = 0;
};

/** Bodies of one recipe in one submission whose values were missing or partly missing. They are drawn with defaults. */
struct RecipeValueFault {
    uint32_t recipeId = 0;
    uint32_t bodies = 0;       // how many bodies of this recipe
    uint32_t firstBody = 0;    // the first of them, with its range:
    RecipeValueRange range{};
    uint32_t needed = 0;
    uint32_t listSize = 0;     // values the host gave in total
    bool unknownRecipe = false;

    std::string Text() const {
        const std::string who = std::to_string(bodies) + " bodies of recipe " + std::to_string(recipeId) +
            " (first: body " + std::to_string(firstBody) + ")";
        if (unknownRecipe) return who + " use a recipe that is not registered, so it has no default values";
        return who + " are drawn with default values: the recipe needs " + std::to_string(needed) + ", body " +
            std::to_string(firstBody) + " names " + std::to_string(range.count) + " from index " +
            std::to_string(range.first) + " in a list of " + std::to_string(listSize);
    }
};

/**
 * The one list of recipe input values that the shaders read, on the CPU side.
 *
 * Layout: the defaults of every recipe, by recipe id; the host's list unchanged; then a block of its own for each
 * range that has too few values, filled up from the defaults. Changed parts are tracked per ring slot.
 */
class RecipeValues {
public:
    using Span = std::pair<uint32_t, uint32_t>;  // [first, second)

    explicit RecipeValues(uint32_t ringSlots) : dirty_(ringSlots, {kEverything}) {}

    /**
     * Registers a recipe. `needed` is the larger of the kernel's counts for the base and the plan tape. Returns the
     * reason, and changes nothing, when there are fewer defaults than that. Takes effect with the next Submit.
     */
    std::optional<std::string> SetRecipe(uint32_t recipeId, uint32_t needed, std::span<const float> defaults) {
        if (defaults.size() < needed) {
            return "recipe " + std::to_string(recipeId) + " reads " + std::to_string(needed) +
                " input values but declares " + std::to_string(defaults.size()) + " defaults";
        }
        recipes_[recipeId].defaults.assign(defaults.begin(), defaults.begin() + needed);
        return std::nullopt;
    }

    /** Replaces the host's list. Call Bind for every body afterwards: all earlier start indices are void. */
    void Submit(std::span<const float> hostValues, uint32_t bodyCount) {
        std::vector<float> next;
        next.reserve(values_.size());
        for (auto& [id, recipe] : recipes_) {
            recipe.start = static_cast<uint32_t>(next.size());
            next.insert(next.end(), recipe.defaults.begin(), recipe.defaults.end());
        }
        hostStart_ = static_cast<uint32_t>(next.size());
        hostCount_ = static_cast<uint32_t>(hostValues.size());
        next.insert(next.end(), hostValues.begin(), hostValues.end());
        filled_.clear();
        bodies_.assign(bodyCount, {});
        MarkDifferences(next);
        previous_ = std::exchange(values_, std::move(next));
    }

    /**
     * The start index for one body; `body` is its row, below the count given to Submit. Call it again for a row that
     * was edited, and for every row after a reorder. Remembers whether the range holds all values of the recipe.
     */
    uint32_t Bind(uint32_t body, uint32_t recipeId, RecipeValueRange range) {
        BodyState& state = bodies_[body];
        state = {recipeId, range, Fault::None};
        const auto found = recipes_.find(recipeId);
        if (found == recipes_.end()) {
            state.fault = Fault::UnknownRecipe;
            return 0u;
        }
        const Recipe& recipe = found->second;
        const uint32_t needed = static_cast<uint32_t>(recipe.defaults.size());
        if (range.count == 0u) return recipe.start;
        const bool inside = range.first <= hostCount_ && range.count <= hostCount_ - range.first;
        if (inside && range.count >= needed) return hostStart_ + range.first;
        state.fault = Fault::TooFewValues;
        return inside ? FilledBlock(recipeId, recipe, range) : recipe.start;
    }

    /**
     * Overwrites part of the host's list, for every body that names it. Returns false, and changes nothing, when the
     * range lies outside the list.
     */
    bool Update(uint32_t first, std::span<const float> next) {
        if (first > hostCount_ || next.size() > hostCount_ - first) return false;
        const uint32_t end = first + static_cast<uint32_t>(next.size());
        Write(hostStart_ + first, next);
        for (const auto& [key, start] : filled_) {
            const auto [recipeId, blockFirst, count] = key;
            const uint32_t from = std::max(first, blockFirst);
            const uint32_t to = std::min(end, blockFirst + count);
            if (from < to) Write(start + (from - blockFirst), next.subspan(from - first, to - from));
        }
        return true;
    }

    std::span<const float> Values() const { return values_; }

    /** One entry per recipe with faulty bodies, in order of the first such body. */
    std::vector<RecipeValueFault> Faults() const {
        std::vector<RecipeValueFault> faults;
        for (uint32_t body = 0; body < bodies_.size(); ++body) {
            const BodyState& state = bodies_[body];
            if (state.fault == Fault::None) continue;
            const auto known = std::find_if(faults.begin(), faults.end(),
                [&](const RecipeValueFault& fault) { return fault.recipeId == state.recipeId; });
            if (known != faults.end()) {
                ++known->bodies;
                continue;
            }
            const bool unknown = state.fault == Fault::UnknownRecipe;
            const uint32_t needed =
                unknown ? 0u : static_cast<uint32_t>(recipes_.at(state.recipeId).defaults.size());
            faults.push_back({state.recipeId, 1u, body, state.range, needed, hostCount_, unknown});
        }
        return faults;
    }
    uint32_t FaultyBodies() const {
        return static_cast<uint32_t>(std::count_if(bodies_.begin(), bodies_.end(),
            [](const BodyState& state) { return state.fault != Fault::None; }));
    }

    /** The parts to upload into this ring slot, ascending, not touching each other. Cleared by the call. */
    std::vector<Span> TakeDirty(uint32_t slot) {
        std::vector<Span> spans = std::exchange(dirty_[slot], {});
        std::sort(spans.begin(), spans.end());
        std::vector<Span> merged;
        const uint32_t size = static_cast<uint32_t>(values_.size());
        for (Span span : spans) {
            // The slot lacks everything past the end too, for when the list grows over that part.
            if (span.second > size) dirty_[slot].push_back({std::max(span.first, size), span.second});
            span.second = std::min(span.second, size);
            if (span.first >= span.second) continue;
            if (!merged.empty() && span.first <= merged.back().second)
                merged.back().second = std::max(merged.back().second, span.second);
            else
                merged.push_back(span);
        }
        return merged;
    }

    /** For a slot whose buffer was replaced: it holds nothing yet. */
    void MarkAll(uint32_t slot) { dirty_[slot] = {kEverything}; }

private:
    static constexpr Span kEverything{0u, ~0u};
    struct Recipe {
        std::vector<float> defaults;
        uint32_t start = 0;
    };
    enum class Fault : uint8_t { None, TooFewValues, UnknownRecipe };
    struct BodyState {
        uint32_t recipeId = 0;
        RecipeValueRange range{};
        Fault fault = Fault::None;
    };
    using BlockKey = std::tuple<uint32_t, uint32_t, uint32_t>;  // recipe, first, count

    void Mark(uint32_t first, uint32_t end) {
        for (std::vector<Span>& spans : dirty_) {
            if (!spans.empty() && spans.back().second >= first && spans.back().first <= end) {
                spans.back() = {std::min(spans.back().first, first), std::max(spans.back().second, end)};
            } else {
                spans.push_back({first, end});
            }
        }
    }

    void Write(uint32_t start, std::span<const float> next) {
        for (uint32_t i = 0; i < next.size(); ++i) {
            if (std::memcmp(&values_[start + i], &next[i], sizeof(float)) == 0) continue;
            values_[start + i] = next[i];
            Mark(start + i, start + i + 1u);
        }
    }

    void MarkDifferences(const std::vector<float>& next) {
        const uint32_t common = static_cast<uint32_t>(std::min(values_.size(), next.size()));
        for (uint32_t i = 0; i < common; ++i) {
            if (std::memcmp(&values_[i], &next[i], sizeof(float)) != 0) Mark(i, i + 1u);
        }
        if (next.size() > common) Mark(common, static_cast<uint32_t>(next.size()));
    }

    uint32_t FilledBlock(uint32_t recipeId, const Recipe& recipe, RecipeValueRange range) {
        const auto [block, added] = filled_.try_emplace(BlockKey{recipeId, range.first, range.count},
                                                        static_cast<uint32_t>(values_.size()));
        if (added) {
            for (uint32_t i = 0; i < recipe.defaults.size(); ++i) {
                const float value = i < range.count ? values_[hostStart_ + range.first + i] : recipe.defaults[i];
                const uint32_t at = static_cast<uint32_t>(values_.size());
                values_.push_back(value);
                // A submission with the same block at the same place uploads nothing.
                if (at >= previous_.size() || std::memcmp(&previous_[at], &value, sizeof(float)) != 0) Mark(at, at + 1u);
            }
        }
        return block->second;
    }

    std::map<uint32_t, Recipe> recipes_;
    std::map<BlockKey, uint32_t> filled_;
    std::vector<float> values_;
    std::vector<float> previous_;  // the list before the last Submit
    std::vector<BodyState> bodies_;
    std::vector<std::vector<Span>> dirty_;
    uint32_t hostStart_ = 0;
    uint32_t hostCount_ = 0;
};

}  // namespace Vixen::SVO
