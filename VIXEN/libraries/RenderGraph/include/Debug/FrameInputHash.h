#pragma once

// sn-recipecount1: a per-frame summary of everything that decides a frame's pixels, so a bench can count
// how many frames are byte-for-byte repeats of the previous one (retrace's static-frame share).
//
// SCENE INPUTS ONLY. The hash covers what the scene description decides: camera basis/position/fov/aspect as
// raw float bytes, the instance epoch, the recipe-table generation and the uploaded light-row bytes.
// It EXCLUDES sub-pixel jitter, exposure/adaptation and history state, and render resolution, so equal
// hashes mean "same scene", not "same output image" (a jittered or still-adapting frame differs).
// The perf.csv jitter_x_px/jitter_y_px columns carry the jitter, so scene-static and fully static frames
// are told apart. Invariant the census rerun checks: with jitter off, consecutive equal-hash frames
// produce an identical output image on a sampled subset. Equal inputs always hash equal; unequal inputs
// differ except for a 64-bit FNV-1a collision.

#include "Data/CameraData.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace Vixen::RenderGraph::Debug {

class FrameInputHasher {
public:
    void Bytes(const void* data, size_t size) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < size; ++i) {
            state_ ^= bytes[i];
            state_ *= kPrime;
        }
    }
    template <typename T>
    void Value(const T& value) { Bytes(&value, sizeof(T)); }
    [[nodiscard]] uint64_t Digest() const { return state_; }

private:
    static constexpr uint64_t kPrime = 1099511628211ull;
    uint64_t state_ = 14695981039346656037ull;
};

[[nodiscard]] inline uint64_t HashFrameInputs(const CameraData& camera, uint64_t instanceEpoch,
                                               std::span<const std::byte> lightRows,
                                               uint64_t recipeTableVersion) {
    FrameInputHasher hasher;
    hasher.Value(camera.cameraPos);
    hasher.Value(camera.cameraDir);
    hasher.Value(camera.cameraUp);
    hasher.Value(camera.cameraRight);
    hasher.Value(camera.fov);
    hasher.Value(camera.aspect);
    hasher.Value(instanceEpoch);
    hasher.Value(recipeTableVersion);
    hasher.Value(static_cast<uint64_t>(lightRows.size()));
    hasher.Bytes(lightRows.data(), lightRows.size());
    return hasher.Digest();
}

}  // namespace Vixen::RenderGraph::Debug
