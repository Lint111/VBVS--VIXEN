#pragma once

#include "Recipe/RecipeCalls.h"
#include "Recipe/LiveProgram.h"
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Vixen::SVO::Recipe {

// A single binding shared by every visibility consumer. A fixed directory points to
// parameter ranges and grids in the same version. Live operands carry their own compact program.
struct RecipeMetaRowGpu {
    float boundCenter[3]{};
    float boundRadius = 0;
    float gridAabbMin[3]{};
    float gridCellSize = 0;
    std::uint32_t operandBase = 0;
    std::uint32_t gridOffset = 0;
    std::uint32_t gridDim = 0;
    float stepRelaxation = 1;
};
inline constexpr size_t RecipeDirectoryStride = sizeof(RecipeMetaRowGpu) / sizeof(float);
static_assert(RecipeDirectoryStride == 12);
static_assert(offsetof(RecipeMetaRowGpu, boundRadius) == 3 * sizeof(float));
static_assert(offsetof(RecipeMetaRowGpu, gridAabbMin) == 4 * sizeof(float));
static_assert(offsetof(RecipeMetaRowGpu, gridCellSize) == 7 * sizeof(float));
static_assert(offsetof(RecipeMetaRowGpu, gridOffset) == 9 * sizeof(float));
static_assert(offsetof(RecipeMetaRowGpu, gridDim) == 10 * sizeof(float));
static_assert(offsetof(RecipeMetaRowGpu, stepRelaxation) == 11 * sizeof(float));

// Cache only the last input per recipe. Comparing the full input avoids
// treating a digest collision or a bitwise-distinct operand as an unchanged edit.
struct CompiledRecipeField {
    // Includes every part of the drawn field, including its placement program.
    uint32_t parameterCount = 0;
    std::string input;
    std::string function;
    std::string requirements;
    std::vector<RecipeCall> calls;
    std::shared_ptr<const ProgramLibrary> library;
    Program edit;
};
using RecipeFieldCache = std::map<uint32_t, std::shared_ptr<const CompiledRecipeField>>;

struct CompiledRecipes {
    RecipeFieldCache fields;
    std::string requirements;
    std::string functions;
    std::vector<float> words;
    std::size_t slots = 0;
    bool material = false;

    auto Library() const {
        return fields.empty() ? nullptr : fields.begin()->second->library;
    }
    std::map<uint32_t,Program> Edits() const {
        std::map<uint32_t,Program> edits;
        for(auto& [id,field]:fields)
            if(!field->edit.empty()) edits.emplace(id,field->edit);
        return edits;
    }

    [[nodiscard]] bool SameCode(const CompiledRecipes& other) const {
        return material == other.material && requirements == other.requirements && functions == other.functions;
    }

    [[nodiscard]] RecipeMetaRowGpu Metadata(size_t slot) const {
        if (slot >= slots) throw std::out_of_range("recipe directory slot");
        RecipeMetaRowGpu row;
        std::memcpy(static_cast<void*>(&row), words.data() + 4 + slot * (RecipeDirectoryStride+2), sizeof row);
        return row;
    }
};

// NaNs and signed zero are data. A range is expressed in words of the new snapshot.
inline std::span<const float> ChangedRecipeWords(std::span<const float> old,
                                                 std::span<const float> next) {
    if (old.size() != next.size()) return next;
    const auto same = [&](size_t index) {
        return std::bit_cast<uint32_t>(old[index]) == std::bit_cast<uint32_t>(next[index]);
    };
    size_t first = 0, end = next.size();
    while (first < end && same(first)) ++first;
    while (end > first && same(end - 1)) --end;
    return next.subspan(first, end - first);
}

// The changed range applies only to slots which still have the preceding
// directory. A missed revision, first use or allocation always needs all words.
struct RecipeWordUpdate {
    uint64_t previous = 0;
    size_t first = 0, count = 0;

    static RecipeWordUpdate Between(uint64_t serial, std::span<const float> old,
                                    std::span<const float> next) {
        const auto changed = ChangedRecipeWords(old, next);
        const auto start = changed.empty() ? 0u : size_t(changed.data()-next.data());
        return {serial, start, changed.size()};
    }

    std::span<const float> ForSlot(std::span<const float> words, uint64_t serial, bool grown) const {
        return !grown && previous && previous == serial ? words.subspan(first, count) : words;
    }
};

// Only the frame thread stages and publishes. Workers own immutable source and
// return their results through futures. Abandoned compiles cannot advance Live().
class RecipePublication {
public:
    void Stage(uint64_t serial, CompiledRecipes snapshot) {
        if (serial <= requested_) return;
        requested_ = serial;
        pending_ = std::move(snapshot);
    }
    [[nodiscard]] bool CanPublish(uint64_t serial) const noexcept {
        return pending_ && serial == requested_;
    }
    [[nodiscard]] bool Publish(uint64_t serial) noexcept {
        if (!CanPublish(serial)) return false;
        live_ = std::move(*pending_);
        pending_.reset();
        version_ = serial;
        return true;
    }
    void Discard() { pending_.reset(); }
    [[nodiscard]] bool Pending() const { return pending_.has_value(); }
    [[nodiscard]] const CompiledRecipes& Staged() const { return pending_.value(); }
    [[nodiscard]] const CompiledRecipes& Live() const { return live_; }
    [[nodiscard]] uint64_t Version() const { return version_; }

private:
    uint64_t requested_ = 0, version_ = 0;
    CompiledRecipes live_;
    std::optional<CompiledRecipes> pending_;
};
} // namespace Vixen::SVO::Recipe
