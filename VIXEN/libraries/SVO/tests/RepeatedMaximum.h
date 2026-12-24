#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <vector>

namespace Vixen::SVO::Tests {

struct RepeatedMaximum {
    double value = 0.0;
    std::size_t position = 0;
};

// The time of the slowest position. `samples` holds one round after the other, each with one time per position. A
// position's time is the one that 99% of its own rounds do not exceed: a slow round now and then can come from other
// work on the GPU, a position that is slow in more than 1% of the rounds is slow itself. A p99 over all samples together
// would hide such a position. With fewer than 100 rounds the largest time counts.
inline RepeatedMaximum SlowestPosition(std::span<const double> samples, std::size_t positions) {
    RepeatedMaximum slowest;
    const std::size_t rounds = samples.size() / positions;
    if (rounds == 0u) return slowest;
    std::vector<double> times(rounds);
    const auto rank = times.end() - 1 - static_cast<std::ptrdiff_t>(rounds / 100u);
    for (std::size_t position = 0; position < positions; ++position) {
        for (std::size_t round = 0; round < rounds; ++round) times[round] = samples[round * positions + position];
        std::nth_element(times.begin(), rank, times.end());
        if (*rank > slowest.value) slowest = {*rank, position};
    }
    return slowest;
}

}  // namespace Vixen::SVO::Tests
