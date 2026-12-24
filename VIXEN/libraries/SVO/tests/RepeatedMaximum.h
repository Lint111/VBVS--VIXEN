#pragma once

#include <cstddef>
#include <span>

namespace Vixen::SVO::Tests {

struct RepeatedMaximum {
    double value = 0.0;
    std::size_t position = 0;
};

// The time of the slowest position. `samples` holds one round after the other, each with one time per position.
inline RepeatedMaximum SlowestPosition(std::span<const double> samples, std::size_t positions) {
    RepeatedMaximum slowest;
    for (std::size_t index = 0; index < samples.size(); ++index)
        if (samples[index] > slowest.value) slowest = {samples[index], index % positions};
    return slowest;
}

}  // namespace Vixen::SVO::Tests
