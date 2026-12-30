#pragma once

#include "Nodes/BodyOctreeSceneNode.h"
#include "Nodes/TileBinViewProjection.h"

// The part directory the scene builds for a fixture's camera: what the renderer
// binds as OccupancyGridBuffer. The march finds every body through it. Every call
// starts a new frame, whose tick goes into the hit records: renders that a test compares share one.
template <typename MarchPushConstants>
VkBuffer PartDirectoryFor(Vixen::RenderGraph::BodyOctreeSceneNode& scene, const MarchPushConstants& pc,
                          uint32_t width, uint32_t height, uint32_t frame = 0) {
    const Vixen::RenderGraph::CameraData camera{pc.cameraPos, pc.time, pc.cameraDir, pc.fov,
                                                pc.cameraUp, pc.aspect, pc.cameraRight, pc.debugMode};
    return scene.DistanceFrame(
        frame, Vixen::RenderGraph::MakeTileBinView(camera, width, height, pc.instanceCount));
}
