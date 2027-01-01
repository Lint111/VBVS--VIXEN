#pragma once

#include <algorithm>
#include <cstdint>

namespace Vixen::RenderGraph {

// The graph allocates before device creation. Fit the shader's full-grid
// addressing into Vulkan's portable image, storage and dispatch limits.
struct ProbeLayout {
    uint32_t x, y, z, rotation;
    static constexpr uint32_t rays = 256;
    static constexpr uint32_t visibilityEdge = 16;
    static constexpr uint32_t requestBytes = 32;
    static constexpr uint32_t waveWidth = 64;

    static constexpr ProbeLayout Fit(uint32_t x, uint32_t y, uint32_t z, uint32_t rotation) {
        constexpr auto columns = 4096u / visibilityEdge;
        constexpr auto capacity = std::min((128u << 20) / requestBytes, 65535u * waveWidth) / rays;
        // Each authored axis is in [1,64]. Reduce the longest axis first.
        while (x*y > columns || x*y*z > capacity) {
            if (x*y <= columns && z >= std::max(x,y)) --z;
            else if (x >= y) --x;
            else --y;
        }
        return {x,y,z,rotation};
    }
    constexpr uint32_t count() const { return x*y*z; }
    constexpr uint32_t slots() const { return count()*rays; }
    constexpr uint32_t groups() const { return (count()+rotation-1)/rotation; }
};
}
