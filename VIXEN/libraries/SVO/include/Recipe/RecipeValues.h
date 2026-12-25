#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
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

/** Floats to put into the host's list from index `first`. */
struct RecipeValueWrite {
    uint32_t first = 0;
    std::span<const float> values;
};

/** Bodies of one recipe whose values are missing or partly missing. They are drawn with defaults, or not at all. */
struct RecipeValueFault {
    uint32_t recipeId = 0;
    uint32_t bodies = 0;        // how many bodies of this recipe
    uint32_t firstBody = 0;     // the first of them, with its range:
    uint32_t rangeFirst = 0;
    uint32_t rangeCount = 0;
    uint32_t needed = 0;
    uint32_t listSize = 0;      // values the host gave in total
    bool unknownRecipe = false;

    bool operator==(const RecipeValueFault&) const = default;

    std::string Text() const {
        const std::string who = std::to_string(bodies) + " bodies of recipe " + std::to_string(recipeId) +
            " (first: body " + std::to_string(firstBody) + ")";
        if (unknownRecipe) return who + " are not drawn: the recipe is not registered, so it has no default values";
        return who + " are drawn with default values: the recipe needs " + std::to_string(needed) + ", body " +
            std::to_string(firstBody) + " names " + std::to_string(rangeCount) + " from index " +
            std::to_string(rangeFirst) + " in a list of " + std::to_string(listSize);
    }
};

/**
 * The one list of recipe input values that the shaders read, on the CPU side.
 *
 * Layout: the defaults of every recipe, by recipe id; the host's list unchanged; then one filled-up block for each
 * body that names too few values. Changed parts are tracked per ring slot. The host's list gets shorter only at Submit.
 */
class RecipeValues {
public:
    using Span = std::pair<uint32_t, uint32_t>;  // [first, second)

    explicit RecipeValues(uint32_t ringSlots) : dirty_(ringSlots, {kEverything}) {}

    /**
     * Registers a recipe. `needed` is the larger of the kernel's counts for the base and the plan tape. Returns the
     * reason, and changes nothing, when there are fewer defaults than that. The list and Bind keep the old recipes
     * until the next Submit; NeedsSubmit tells that one is due.
     */
    std::optional<std::string> SetRecipe(uint32_t recipeId, uint32_t needed, std::span<const float> defaults) {
        if (defaults.size() < needed) {
            return "recipe " + std::to_string(recipeId) + " reads " + std::to_string(needed) +
                " input values but declares " + std::to_string(defaults.size()) + " defaults";
        }
        registered_[recipeId].assign(defaults.begin(), defaults.begin() + needed);
        needsSubmit_ = true;
        return std::nullopt;
    }
    bool NeedsSubmit() const { return needsSubmit_; }

    /**
     * Replaces the host's list; HostValues() may be passed to keep it. Call Bind for every body afterwards: all
     * earlier start indices are void.
     */
    void Submit(std::span<const float> hostValues, uint32_t bodyCount) {
        std::vector<float> next;
        next.reserve(values_.size());
        recipes_.clear();
        for (const auto& [id, defaults] : registered_) {
            recipes_[id] = {static_cast<uint32_t>(next.size()), static_cast<uint32_t>(defaults.size())};
            next.insert(next.end(), defaults.begin(), defaults.end());
        }
        hostStart_ = static_cast<uint32_t>(next.size());
        hostCount_ = static_cast<uint32_t>(hostValues.size());
        next.insert(next.end(), hostValues.begin(), hostValues.end());
        DropBlocks();
        faulty_.clear();
        bodies_.assign(bodyCount, {});
        MarkDifferences(next);
        previous_ = std::exchange(values_, std::move(next));
        needsSubmit_ = false;
    }

    /** Adds or removes rows at the end. New rows must be bound before the next frame. */
    void SetBodyCount(uint32_t bodyCount) {
        for (uint32_t body = bodyCount; body < bodies_.size(); ++body) {
            ReleaseBlock(body);
            faulty_.erase(body);
        }
        bodies_.resize(bodyCount);
    }

    /**
     * The start index for one body, or nothing when its recipe is unknown: then there are no defaults either, and the
     * body must not be drawn. `body` is its row. Call it again for a row that was edited, and for every row after a
     * reorder. Remembers whether the range holds all values of the recipe.
     */
    std::optional<uint32_t> Bind(uint32_t body, uint32_t recipeId, RecipeValueRange range) {
        bodies_[body] = {recipeId, range};
        const auto found = recipes_.find(recipeId);
        const bool inside = range.first <= hostCount_ && range.count <= hostCount_ - range.first;
        const bool good = found != recipes_.end() &&
            (range.count == 0u || (inside && range.count >= found->second.needed));
        if (good) faulty_.erase(body);
        else faulty_.insert(body);
        if (good || found == recipes_.end() || !inside) {
            ReleaseBlock(body);
            if (found == recipes_.end()) return std::nullopt;
            return good && range.count != 0u ? hostStart_ + range.first : found->second.start;
        }
        return FilledBlock(body, found->second, range);
    }

    /**
     * Overwrites part of the host's list, for every body that names it. Returns false, and changes nothing, when the
     * range lies outside the list.
     */
    bool Update(uint32_t first, std::span<const float> next) {
        if (first > hostCount_ || next.size() > hostCount_ - first) return false;
        const uint32_t end = first + static_cast<uint32_t>(next.size());
        Store(hostStart_ + first, next);
        for (const auto& [body, block] : blocks_) {
            const RecipeValueRange range = bodies_[body].range;
            const uint32_t from = std::max(first, range.first);
            const uint32_t to = std::min(end, range.first + range.count);
            if (from < to) Store(block.start + (from - range.first), next.subspan(from - first, to - from));
        }
        return true;
    }

    /** Whether Write can do all of these, in this order: each must start inside the list or right at its end. */
    bool CanWrite(std::span<const RecipeValueWrite> writes) const {
        uint64_t count = hostCount_;
        for (const RecipeValueWrite& write : writes) {
            if (write.first > count) return false;
            count = std::max(count, uint64_t{write.first} + write.values.size());
        }
        return hostStart_ + count < ~0u;
    }

    /**
     * Like Update, but a write may run past the end of the host's list, which then gets longer. Returns the rows to
     * bind again: a longer list moves the filled-up blocks, and a range that lay outside may be complete now. The
     * start indices of all other bodies stay. Call only when CanWrite says yes.
     */
    std::vector<uint32_t> Write(std::span<const RecipeValueWrite> writes) {
        bool longer = false;
        for (const RecipeValueWrite& write : writes) {
            const size_t inside = std::min<size_t>(write.values.size(), hostCount_ - write.first);
            Update(write.first, write.values.first(inside));
            if (inside == write.values.size()) continue;
            if (!longer) {
                values_.resize(hostStart_ + hostCount_);
                DropBlocks();
                previous_.clear();  // the slots may hold a block where values go now
                longer = true;
            }
            const uint32_t at = static_cast<uint32_t>(values_.size());
            values_.insert(values_.end(), write.values.begin() + inside, write.values.end());
            hostCount_ = static_cast<uint32_t>(values_.size()) - hostStart_;
            Mark(at, static_cast<uint32_t>(values_.size()));
        }
        if (!longer) return {};
        return {faulty_.begin(), faulty_.end()};
    }

    std::span<const float> Values() const { return values_; }
    std::span<const float> HostValues() const { return Values().subspan(hostStart_, hostCount_); }

    /** One entry per recipe with faulty bodies, in order of the first such body. */
    std::vector<RecipeValueFault> Faults() const {
        std::vector<RecipeValueFault> faults;
        for (const uint32_t body : faulty_) {
            const BodyState& state = bodies_[body];
            const auto known = std::find_if(faults.begin(), faults.end(),
                [&](const RecipeValueFault& fault) { return fault.recipeId == state.recipeId; });
            if (known != faults.end()) {
                ++known->bodies;
                continue;
            }
            const auto recipe = recipes_.find(state.recipeId);
            const bool unknown = recipe == recipes_.end();
            faults.push_back({state.recipeId, 1u, body, state.range.first, state.range.count,
                              unknown ? 0u : recipe->second.needed, hostCount_, unknown});
        }
        return faults;
    }
    uint32_t FaultyBodies() const { return static_cast<uint32_t>(faulty_.size()); }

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
        uint32_t start = 0;
        uint32_t needed = 0;
    };
    struct BodyState {
        uint32_t recipeId = 0;
        RecipeValueRange range{};
    };
    struct Block {
        uint32_t start = 0;
        uint32_t size = 0;
    };

    void Mark(uint32_t first, uint32_t end) {
        for (std::vector<Span>& spans : dirty_) {
            if (!spans.empty() && spans.back().second >= first && spans.back().first <= end) {
                spans.back() = {std::min(spans.back().first, first), std::max(spans.back().second, end)};
            } else {
                spans.push_back({first, end});
            }
        }
    }

    void Store(uint32_t start, std::span<const float> next) {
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

    void DropBlocks() {
        blocks_.clear();
        freeBlocks_.clear();
    }

    void ReleaseBlock(uint32_t body) {
        const auto held = blocks_.find(body);
        if (held == blocks_.end()) return;
        freeBlocks_.emplace(held->second.size, held->second.start);
        blocks_.erase(held);
    }

    // The body's own block, a free one that is large enough, or a new one. A new block is made only when every block
    // of that size or larger is in use, so there are never more of them than faulty bodies at one time.
    uint32_t FilledBlock(uint32_t body, const Recipe& recipe, RecipeValueRange range) {
        const auto held = blocks_.find(body);
        if (held != blocks_.end() && held->second.size < recipe.needed) ReleaseBlock(body);
        const auto [mine, wanted] = blocks_.try_emplace(body, Block{0u, recipe.needed});
        if (wanted) {
            const auto free = freeBlocks_.lower_bound(recipe.needed);
            if (free != freeBlocks_.end()) {
                mine->second = {free->second, free->first};
                freeBlocks_.erase(free);
            } else {
                mine->second.start = static_cast<uint32_t>(values_.size());
            }
        }
        const uint32_t start = mine->second.start;
        for (uint32_t i = 0; i < recipe.needed; ++i) {
            const float value = values_[i < range.count ? hostStart_ + range.first + i : recipe.start + i];
            const uint32_t at = start + i;
            if (at < values_.size()) {
                Store(at, {&value, 1u});
                continue;
            }
            values_.push_back(value);
            // A submission with the same block at the same place uploads nothing.
            if (at >= previous_.size() || std::memcmp(&previous_[at], &value, sizeof(float)) != 0) Mark(at, at + 1u);
        }
        return start;
    }

    std::map<uint32_t, std::vector<float>> registered_;  // recipe id to defaults, for the next Submit
    std::map<uint32_t, Recipe> recipes_;                 // the recipes whose defaults are in the list
    std::map<uint32_t, Block> blocks_;                   // body to its filled-up block
    std::multimap<uint32_t, uint32_t> freeBlocks_;       // size to start
    std::vector<float> values_;
    std::vector<float> previous_;  // the list before the last Submit
    std::vector<BodyState> bodies_;
    std::set<uint32_t> faulty_;
    std::vector<std::vector<Span>> dirty_;
    uint32_t hostStart_ = 0;
    uint32_t hostCount_ = 0;
    bool needsSubmit_ = false;
};

/**
 * Places in the host's list, for hosts that add and remove rows: a range that no row names any more is used again, so
 * the list gets longer only when nothing free fits. All hosts use this one. It does not touch the values.
 *
 * It counts on every returned range being written with the same edit. After a refused edit go back to a copy made
 * before it; after SetInstances start with a new one.
 */
class RecipeValuePlaces {
public:
    /** A place for `count` values, used by one row. It may lie at or run past End(). */
    RecipeValueRange Take(uint32_t count) {
        if (count == 0u) return {};
        auto place = std::find_if(free_.begin(), free_.end(), [&](const auto& hole) { return hole.second >= count; });
        uint32_t first = end_;
        if (place == free_.end() && !free_.empty()) {
            const auto last = std::prev(free_.end());
            if (last->first + last->second == end_) place = last;
        }
        if (place != free_.end()) {
            const auto [holeFirst, holeCount] = *place;
            free_.erase(place);
            first = holeFirst;
            if (holeCount > count) free_.emplace(first + count, holeCount - count);
        }
        end_ = std::max(end_, first + count);
        users_[first] = {count, 1u};
        return {first, count};
    }

    /** One more row names a range that Take returned. */
    void Share(RecipeValueRange range) {
        if (range.count != 0u) ++users_.at(range.first).second;
    }

    /** A row that named the range is gone. The place is free when no row is left. */
    void Release(RecipeValueRange range) {
        if (range.count == 0u) return;
        const auto used = users_.find(range.first);
        if (used == users_.end() || --used->second.second != 0u) return;
        auto hole = free_.emplace(range.first, used->second.first).first;
        users_.erase(used);
        const auto next = std::next(hole);
        if (next != free_.end() && hole->first + hole->second == next->first) {
            hole->second += next->second;
            free_.erase(next);
        }
        if (hole == free_.begin()) return;
        const auto before = std::prev(hole);
        if (before->first + before->second == hole->first) {
            before->second += hole->second;
            free_.erase(hole);
        }
    }

    /** The length of the host's list with every range written. */
    uint32_t End() const { return end_; }

private:
    std::map<uint32_t, uint32_t> free_;                        // first to count, never touching each other
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> users_;  // first to count and rows
    uint32_t end_ = 0;
};

}  // namespace Vixen::SVO
