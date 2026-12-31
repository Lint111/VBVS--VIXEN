#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <initializer_list>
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
    bool operator==(const RecipeValueRange&) const = default;
};

/** Appends one body's values to the host's list. */
inline RecipeValueRange AddRecipeValues(std::vector<float>& list, std::initializer_list<float> values) {
    const RecipeValueRange range{static_cast<uint32_t>(list.size()), static_cast<uint32_t>(values.size())};
    list.insert(list.end(), values);
    return range;
}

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
    bool unknownRecipe = false; // needed is 0 when it was never registered, else it declares too few defaults
    uint32_t declared = 0;

    bool operator==(const RecipeValueFault&) const = default;

    std::string Text() const {
        const std::string who = std::to_string(bodies) + " bodies of recipe " + std::to_string(recipeId) +
            " (first: body " + std::to_string(firstBody) + ")";
        if (unknownRecipe && needed > declared)
            return who + " are not drawn: the recipe needs " + std::to_string(needed) +
                " input values and declares defaults for " + std::to_string(declared);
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
     * Registers a recipe. `needed` is the largest of the kernel's counts for the programs that run with the body's
     * values: base, plan, LOD variants. With fewer defaults than that it returns the reason and the recipe is unknown
     * from the next Submit on, also when it was known before: its new program would read past the old values.
     * The list and Bind keep the old recipes until that Submit; NeedsSubmit tells that one is due.
     */
    std::optional<std::string> SetRecipe(uint32_t recipeId, uint32_t needed, std::span<const float> defaults) {
        needsSubmit_ = true;
        staged_.erase(recipeId);
        auto refusal = Refusal(recipeId, needed, defaults.size());
        if (refusal) {
            registered_.erase(recipeId);
            refused_[recipeId] = {needed, static_cast<uint32_t>(defaults.size())};
        } else {
            refused_.erase(recipeId);
            registered_[recipeId].assign(defaults.begin(), defaults.begin() + needed);
        }
        return refusal;
    }

    /**
     * Keeps a registration back until CommitStaged, for a recipe whose new shader is still being built: the shader in
     * use reads as many values as before. The latest one of a recipe wins. Returns the reason when it will be refused.
     */
    std::optional<std::string> StageRecipe(uint32_t recipeId, uint32_t needed, std::span<const float> defaults) {
        staged_[recipeId] = {needed, {defaults.begin(), defaults.end()}};
        return Refusal(recipeId, needed, defaults.size());
    }
    /** SetRecipe for everything staged. Call it when the shader that reads the new values goes into use. */
    void CommitStaged() {
        for (const auto& [recipeId, recipe] : std::exchange(staged_, {}))
            SetRecipe(recipeId, recipe.needed, recipe.defaults);
    }
    bool NeedsSubmit() const { return needsSubmit_; }
    /** Whether bodies of this recipe get a start index. */
    bool Knows(uint32_t recipeId) const { return recipes_.contains(recipeId); }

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

    /** For a row whose body reads no recipe values, such as a stored one. */
    void Unbind(uint32_t body) {
        bodies_[body] = {};
        faulty_.erase(body);
        ReleaseBlock(body);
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
     * start indices of all other bodies stay. Call only when CanWrite says yes, and never with values that lie in
     * this list (HostValues): it may move while it grows.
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

    // Previous values must cover the same reads as this frame. Missing history
    // uses the already validated current values instead of another body's range.
    uint32_t Previous(uint32_t id, RecipeValueRange range, uint32_t current) const {
        if (!range.count || range.first > hostCount_ || range.count > hostCount_ - range.first ||
            range.count < recipes_.at(id).needed) return current;
        return hostStart_ + range.first;
    }
    std::span<const float> Inputs(uint32_t id, uint32_t first) const {
        const auto row = recipes_.find(id);
        return row == recipes_.end() ? std::span<const float>{} : Values().subspan(first, row->second.needed);
    }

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
            const auto refused = refused_.find(state.recipeId);
            const Refused reason = unknown && refused != refused_.end() ? refused->second : Refused{};
            faults.push_back({state.recipeId, 1u, body, state.range.first, state.range.count,
                              unknown ? reason.needed : recipe->second.needed, hostCount_, unknown, reason.declared});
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
            span.second = std::min(span.second, size);
            if (span.first >= span.second) continue;
            if (!merged.empty() && span.first <= merged.back().second)
                merged.back().second = std::max(merged.back().second, span.second);
            else
                merged.push_back(span);
        }
        // The directory can overwrite any word beyond this slot's published list.
        // Retain one invalid tail even if the released words were previously clean.
        dirty_[slot].push_back({size, kEverything.second});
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
    struct Refused {
        uint32_t needed = 0;
        uint32_t declared = 0;
    };
    struct Staged {
        uint32_t needed = 0;
        std::vector<float> defaults;
    };
    struct BodyState {
        uint32_t recipeId = 0;
        RecipeValueRange range{};
    };
    struct Block {
        uint32_t start = 0;
        uint32_t size = 0;
    };

    static std::optional<std::string> Refusal(uint32_t recipeId, uint32_t needed, size_t declared) {
        if (declared >= needed) return std::nullopt;
        return "recipe " + std::to_string(recipeId) + " reads " + std::to_string(needed) +
            " input values but declares " + std::to_string(declared) + " defaults";
    }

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
    std::map<uint32_t, Refused> refused_;                // recipes with too few defaults, for the fault text
    std::map<uint32_t, Staged> staged_;                  // registrations that wait for their shader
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
 * Places in the host's list, for hosts that add and remove rows: values that no row names any more are used again, so
 * the list gets longer only when nothing free fits. All hosts use this one. It does not touch the values.
 *
 * Rows may name the same range, or ranges that overlap: a value in the list is free only when no row names it.
 *
 * What a row names past the end of the list is not counted, because the host gave a bad range; the node reports the
 * row as faulty. Such values can be handed out when the list grows over them. The row then lies inside the list,
 * reads the values of another row, and is no longer reported.
 *
 * It counts on every returned range being written with the same edit. After a refused edit, and after SetInstances,
 * make a new one from the ranges of the rows that are there.
 */
class RecipeValuePlaces {
public:
    RecipeValuePlaces() = default;

    /** From the range of every row (a shared one once per row) and the length of the host's list. */
    RecipeValuePlaces(std::span<const RecipeValueRange> rows, uint32_t listSize) : end_(listSize) {
        for (const RecipeValueRange& range : rows) Share(range);
    }

    /** A place for `count` values, used by one row. It may lie at or run past End(). */
    RecipeValueRange Take(uint32_t count) {
        if (count == 0u) return {};
        // The smallest free part that fits. The last part has no end and counts as the largest, so there is always one.
        const RecipeValueRange place{free_.lower_bound({count, 0u})->second, count};
        end_ = std::max(end_, place.first + count);
        Share(place);
        return place;
    }

    /** One more row names this range. */
    void Share(RecipeValueRange range) {
        if (range.count == 0u) return;
        Named& named = named_[{range.first, range.count}];
        ++named.rows;
        const uint32_t end = static_cast<uint32_t>(std::min<uint64_t>(uint64_t{range.first} + range.count, end_));
        if (end <= std::max(named.end, range.first)) return;  // counted already, or outside the list
        Count(std::max(named.end, range.first), end, 1);
        named.end = end;
    }

    /** A row that named the range is gone. Free is what no other row names. */
    void Release(RecipeValueRange range) {
        const auto named = named_.find({range.first, range.count});
        if (named == named_.end() || --named->second.rows != 0u) return;
        if (named->second.end > range.first) Count(range.first, named->second.end, -1);
        named_.erase(named);
    }

    /** The length of the host's list with every range written. */
    uint32_t End() const { return end_; }

private:
    struct Named {
        uint32_t rows = 0;
        uint32_t end = 0;  // the values from the range's first to here are counted in users_
    };

    using Parts = std::map<uint32_t, uint32_t>;

    // The entry of a part in free_: its size and where it starts.
    std::pair<uint32_t, uint32_t> Entry(Parts::iterator part) {
        const auto next = std::next(part);
        return {next == users_.end() ? ~0u : next->first - part->first, part->first};
    }
    // Before a part changes its count or size, and after.
    void Forget(Parts::iterator part) {
        if (part->second == 0u) free_.erase(Entry(part));
    }
    void Remember(Parts::iterator part) {
        if (part->second == 0u) free_.insert(Entry(part));
    }

    // users_ gets a border at `at`; both sides keep the count.
    Parts::iterator Split(uint32_t at) {
        const auto part = std::prev(users_.upper_bound(at));
        if (part->first == at) return part;
        Forget(part);
        const auto rest = users_.emplace_hint(std::next(part), at, part->second);
        Remember(part);
        Remember(rest);
        return rest;
    }

    // One range more or less names the values from `from` up to `to`.
    void Count(uint32_t from, uint32_t to, int change) {
        const auto last = Split(to);
        const auto first = Split(from);
        for (auto part = first; part != last; ++part) {
            Forget(part);
            part->second += static_cast<uint32_t>(change);
            Remember(part);
        }
        // Free parts that touch become one.
        auto part = first == users_.begin() ? first : std::prev(first);
        while (part != last) {
            const auto next = std::next(part);
            const bool end = next == last;
            if (part->second == 0u && next->second == 0u) {
                Forget(next);
                Forget(part);
                users_.erase(next);
                Remember(part);
            } else {
                part = next;
            }
            if (end) break;
        }
    }

    std::map<std::pair<uint32_t, uint32_t>, Named> named_;  // the ranges that rows name, by first and count
    Parts users_{{0u, 0u}};  // a value has the count of the last key at or before it
    std::set<std::pair<uint32_t, uint32_t>> free_{{~0u, 0u}};  // the parts of users_ with count 0, by size and start
    uint32_t end_ = 0;
};

}  // namespace Vixen::SVO
