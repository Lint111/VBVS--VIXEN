#include "Nodes/RaySizeCoefNode.h"
#include "Core/NodeRegistration.h"
#include "Core/NodeLogging.h"
#include <cmath>

namespace Vixen::RenderGraph {


RaySizeCoefNode::RaySizeCoefNode(const std::string& n, NodeType* t)
    : TypedNode<RaySizeCoefNodeConfig>(n, t)
{
}

float RaySizeCoefNode::PixelCone(float fovYDegrees, uint32_t height) {
    const float fovYRadians = fovYDegrees * (3.14159265358979323846f / 180.0f);
    return 2.0f * std::tan((fovYRadians / static_cast<float>(height)) * 0.5f);
}

void RaySizeCoefNode::TypedSetupImpl(TypedSetupContext& ctx) {
}

void RaySizeCoefNode::TypedCompileImpl(TypedCompileContext& ctx) {
    // Read every Compile — this node is a transitive dependent of whatever publishes
    // HEIGHT (RenderTargetNode::HEIGHT_OUT), so a resize drives this via the standard
    // recompile cascade with no per-frame checks anywhere.
    height_ = ctx.In(RaySizeCoefNodeConfig::HEIGHT);
    if (height_ == 0) {
        throw std::runtime_error("[RaySizeCoefNode] HEIGHT is 0");
    }
}

void RaySizeCoefNode::TypedExecuteImpl(TypedExecuteContext& ctx) {
    // A host camera can change its lens on any frame without a recompile.
    const float fov = ctx.In(RaySizeCoefNodeConfig::CAMERA).fov;
    const float raySizeCoef = PixelCone(fov, height_);
    // Once per size only. A zoom would log every frame.
    if (height_ != loggedHeight_) {
        NODE_LOG_INFO("[LOD] raySizeCoef recomputed for height " + std::to_string(height_) +
                      ", lens " + std::to_string(fov) + " degrees: " + std::to_string(raySizeCoef));
        loggedHeight_ = height_;
    }
    ctx.Out(RaySizeCoefNodeConfig::RAY_SIZE_COEF, raySizeCoef);
}

void RaySizeCoefNode::TypedCleanupImpl(TypedCleanupContext& ctx) {
    // No resources to release.
}

} // namespace Vixen::RenderGraph

// Self-registration (M3): registrar kept in this TU; RenderGraphNodes is whole-archived so it is not stripped.
VIXEN_REGISTER_NODE(Vixen::RenderGraph::RaySizeCoefNodeType);
