#pragma once

#include "Data/CameraData.h"
#include "Data/ReconstructionDepth.h"
#include "Generated/TileBinView.g.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>

namespace Vixen::RenderGraph {

inline void SetCameraCallCount(Vixen::Codegen::Gpu::TileBinView& view, int32_t calls) {
    view.callCount = calls;
}

// The camera projection, in the exact pixel convention of
// the primary rays (CameraRay.glsl getRayDir):
//   ndc.x = 2(px + 0.5)/W - 1,  ndc.y = -(2(py + 0.5)/H - 1)
//   dir   = forward + right * ndc.x * tan(fov/2) * aspect + up * ndc.y * tan(fov/2)
// with fov in DEGREES and pixel rows growing downward. Solving for the pixel of a
// view-space point (x, y, z) gives
//   px + 0.5 = W/2 + (W / (2 tan(fov/2) aspect)) * x / z
//   py + 0.5 = H/2 + (H / (2 tan(fov/2)))        * (-y) / z
// so the record's Y row is the DOWN axis and both focal lengths stay positive,
// which keeps ProjectBound's min/max rectangle construction valid.
inline Vixen::Codegen::Gpu::TileBinView MakeTileBinView(const CameraData& camera, uint32_t width,
                                                       uint32_t height, int32_t instanceCount) {
    Vixen::Codegen::Gpu::TileBinView view{};
    const glm::vec3 forward = glm::normalize(camera.cameraDir);
    const glm::vec3 right = glm::normalize(camera.cameraRight);
    const glm::vec3 down = -glm::normalize(camera.cameraUp);
    view.viewXx = right.x; view.viewXy = right.y; view.viewXz = right.z;
    view.viewXw = -glm::dot(right, camera.cameraPos);
    view.viewYx = down.x; view.viewYy = down.y; view.viewYz = down.z;
    view.viewYw = -glm::dot(down, camera.cameraPos);
    view.viewZx = forward.x; view.viewZy = forward.y; view.viewZz = forward.z;
    view.viewZw = -glm::dot(forward, camera.cameraPos);
    const float tanHalfFov = std::tan(glm::radians(0.5f * camera.fov));
    view.focalX = 0.5f * static_cast<float>(width) / (tanHalfFov * camera.aspect);
    view.focalY = 0.5f * static_cast<float>(height) / tanHalfFov;
    view.centerX = 0.5f * static_cast<float>(width);
    view.centerY = 0.5f * static_cast<float>(height);
    view.nearPlane = 0.001f;
    // One bit per 8x8 workgroup. Cull with the same outward-rounded
    // projected box as the ungrouped scatter.
    view.tileSize = 32.0f;
    view.tilesX = static_cast<int32_t>((width + 31u) / 32u);
    view.tilesY = static_cast<int32_t>((height + 31u) / 32u);
    view.instanceCount = std::max(instanceCount, 0);
    const auto& inv = camera.invProjection;
    view.projectionZX = inv[3][2];
    view.projectionZY = inv[3][3];
    view.projectionZZ = inv[2][3];
    view.projectionZW = inv[2][2];
    const auto encoding = ReconstructionDepthEncoding(ReconstructionDepthConvention::ForwardZeroToOne);
    view.depthEncodingX = encoding.x;
    view.depthEncodingY = encoding.y;
    view.depthEncodingZ = encoding.z;
    view.depthEncodingW = encoding.w;
    SetCameraCallCount(view, view.instanceCount);
    return view;
}

} // namespace Vixen::RenderGraph
