#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>
#include <glm/glm.hpp>

namespace Vixen::Editor {

// The farthest the editor's orbit may go: a framed document stays inside the camera's 1000-unit far plane.
inline constexpr float kEditorOrbitDistanceMax = 900.0f;

struct EditorCameraFrame {
    glm::vec3 center{0.0f};
    float distance = 1.0f;
    float worldRadius = 0.0f;
    // The filled cells of the document, as centres and one edge length. Empty when they could not be derived.
    std::vector<glm::vec3> cells;
    float cellSize = 0.0f;
};

// The part of the window that shows the document, as seen from the camera: the direction of its centre and half its
// size, both as tangents.
struct EditorViewWindow {
    glm::vec3 forward, right, up;
    glm::vec2 centre{0.0f}, half{1.0f};
};

struct EditorViewFit {
    glm::vec3 center{0.0f};
    float distance = 1.0f;
};

// The editor can preview the same document through either the procedural recipe or the
// stored material-bearing bake. Keep the affine placement and the camera bounds derived from
// one value object; otherwise the stored octree's grid-centred frame and the procedural origin
// silently disagree when a material is first authored.
struct EditorBodyPlacement {
    glm::vec3 origin{0.0f};
    float renderScale = 1.0f;
    glm::vec3 worldCenter{0.0f};
    float worldRadius = 0.0f;
};

inline EditorBodyPlacement PlaceEditorBody(const glm::vec3& recipeCenter, float recipeRadius,
                                           bool storedMaterialBake,
                                           float worldGridSize = 10.0f,
                                           int bakeResolution = 64,
                                           float storedRenderScale = 6.4f,
                                           float recipeUnitsPerVoxel = 1.0f) {
    EditorBodyPlacement placement{};
    if (!std::isfinite(worldGridSize) || !std::isfinite(storedRenderScale) ||
        !std::isfinite(recipeUnitsPerVoxel) || recipeUnitsPerVoxel <= 0.0f || bakeResolution <= 0)
        return placement;
    if (!storedMaterialBake) {
        placement.worldCenter = recipeCenter;
        placement.worldRadius = std::max(0.01f, std::abs(recipeRadius));
        return placement;
    }

    // One recipe unit occupies 1/recipeUnitsPerVoxel bake voxels.  The instance scale
    // shrinks the fixed [0,10] octree span by the same factor, so the two conversions
    // cancel in document space rather than multiplying the unit scale twice.
    const float effectiveRenderScale = storedRenderScale * recipeUnitsPerVoxel;
    const float gridToWorld = (worldGridSize / static_cast<float>(bakeResolution)) *
                              effectiveRenderScale;
    const float kBakeCenter = static_cast<float>(bakeResolution) * 0.5f;
    placement.renderScale = effectiveRenderScale;
    placement.origin = glm::vec3(-kBakeCenter * gridToWorld);
    placement.worldCenter = placement.origin +
                            (glm::vec3(kBakeCenter) + recipeCenter / recipeUnitsPerVoxel) *
                                gridToWorld;
    placement.worldRadius = std::max(0.01f,
                                     std::abs(recipeRadius / recipeUnitsPerVoxel) * gridToWorld);
    return placement;
}

inline EditorCameraFrame FitEditorCameraToWorldBounds(
    const glm::vec3& worldCenter, float worldRadius,
    float verticalFovDegrees = 45.0f, float padding = 1.15f) {
    EditorCameraFrame frame{};
    if (!std::isfinite(worldRadius) || !std::isfinite(verticalFovDegrees) || !std::isfinite(padding))
        return frame;
    frame.center = worldCenter;
    frame.worldRadius = std::max(0.01f, std::abs(worldRadius));
    constexpr float kPi = 3.14159265358979323846f;
    const float halfFov = std::clamp(verticalFovDegrees, 1.0f, 179.0f) * (kPi / 360.0f);
    const float safeSine = std::max(std::sin(halfFov), 1e-4f);
    frame.distance = std::clamp(frame.worldRadius / safeSine * std::max(padding, 1.0f),
                                0.1f, kEditorOrbitDistanceMax);
    return frame;
}

// The view from an orbit at `yaw` and `pitch` (radians). The projection spans the whole window height; panels leave the
// rectangle at `freeMin` free, all in pixels.
inline EditorViewWindow ViewWindow(float yaw, float pitch, const glm::vec2& windowSize, const glm::vec2& freeMin,
                                   const glm::vec2& freeSize, float verticalFovDegrees, float marginPixels) {
    EditorViewWindow window;
    window.forward = {-std::cos(pitch) * std::sin(yaw), -std::sin(pitch), -std::cos(pitch) * std::cos(yaw)};
    window.right = glm::normalize(glm::cross(window.forward, glm::vec3(0.0f, 1.0f, 0.0f)));
    window.up = glm::cross(window.right, window.forward);
    const float tangentPerPixel = 2.0f / windowSize.y * std::tan(verticalFovDegrees * (3.14159265358979323846f / 360.0f));
    window.centre = (freeMin + (freeSize - windowSize) * 0.5f) * tangentPerPixel;
    window.half = glm::max(freeSize * 0.5f - marginPixels, glm::vec2(0.5f)) * tangentPerPixel;
    return window;
}

// The view centre and the orbit distance at which the document fills its part of the window from this direction.
// Without cells it is the bounding sphere that has to fit.
inline EditorViewFit FitEditorView(const EditorCameraFrame& frame, const EditorViewWindow& window, float padding = 1.15f) {
    if (!frame.cells.empty()) {
        EditorViewFit fit{frame.center, 0.0f};
        const auto along = [&](const glm::vec3& cell) {
            return glm::vec2(glm::dot(cell - frame.center, window.right), glm::dot(cell - frame.center, window.up));
        };
        glm::vec2 low(std::numeric_limits<float>::max()), high(std::numeric_limits<float>::lowest());
        for (const glm::vec3& cell : frame.cells) {
            low = glm::min(low, along(cell));
            high = glm::max(high, along(cell));
        }
        const glm::vec2 middle = (low + high) * 0.5f;
        fit.center = frame.center + window.right * middle.x + window.up * middle.y;
        // A point at depth z beyond the centre is seen at (x + centre * distance) / (distance + z), and that has to lie
        // within centre - half and centre + half. The corner of a cell that reaches farthest decides.
        for (const glm::vec3& cell : frame.cells) {
            const glm::vec2 x = along(cell) - middle;
            const float z = glm::dot(cell - fit.center, window.forward);
            for (int axis = 0; axis < 2; ++axis)
                for (const float side : {-1.0f, 1.0f}) {
                    const float edge = side * window.centre[axis] + window.half[axis];
                    const glm::vec3 outward = glm::abs(side * (axis == 0 ? window.right : window.up) - edge * window.forward);
                    const float corner = 0.5f * frame.cellSize * (outward.x + outward.y + outward.z);
                    fit.distance = std::max(fit.distance, (side * x[axis] - edge * z + corner) / std::max(1e-4f, window.half[axis]));
                }
        }
        fit.distance = std::clamp(fit.distance, 0.1f, kEditorOrbitDistanceMax);
        return fit;
    }
    const float tangent = std::max(1e-4f, std::min(window.half.x, window.half.y));
    return {frame.center, std::clamp(frame.worldRadius * std::sqrt(1.0f + tangent * tangent) / tangent * std::max(padding, 1.0f),
                                     0.1f, kEditorOrbitDistanceMax)};
}

// Convert a conservative recipe-space sphere into the world frame used by the baked octree,
// then place an orbit camera far enough away for the entire sphere to fit vertically. Recipe
// coordinates are voxel units around bakeCenter; the octree spans worldGridSize units and the
// editor instance applies renderScale after that mapping.
inline EditorCameraFrame FitEditorCameraToBounds(
    const glm::vec3& recipeCenter, float recipeRadius,
    const glm::vec3& bakeCenter, int bakeResolution,
    float worldGridSize = 10.0f, float renderScale = 5.0f,
    float verticalFovDegrees = 45.0f, float padding = 1.15f) {
    EditorCameraFrame frame{};
    if (bakeResolution <= 0 || !std::isfinite(recipeRadius) ||
        !std::isfinite(worldGridSize) || !std::isfinite(renderScale) ||
        !std::isfinite(verticalFovDegrees) || !std::isfinite(padding)) {
        return frame;
    }

    const float gridToWorld = (worldGridSize / static_cast<float>(bakeResolution)) * renderScale;
    return FitEditorCameraToWorldBounds((bakeCenter + recipeCenter) * gridToWorld,
                                        std::abs(recipeRadius) * gridToWorld,
                                        verticalFovDegrees, padding);
}

}  // namespace Vixen::Editor
