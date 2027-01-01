#pragma once
#include "Core/TypedNodeInstance.h"
#include "Core/NodeType.h"
#include "Data/Nodes/RaySizeCoefNodeConfig.h"

namespace Vixen::RenderGraph {

/**
 * @brief Node type for RaySizeCoefNode (see RaySizeCoefNodeConfig for the math + rationale).
 * Type ID: 127
 */
class RaySizeCoefNode;

class RaySizeCoefNodeType : public TypedNodeType<RaySizeCoefNodeConfig, RaySizeCoefNode> {
public:
    RaySizeCoefNodeType(const std::string& typeName = "RaySizeCoef")
        : TypedNodeType<RaySizeCoefNodeConfig, RaySizeCoefNode>(typeName) {
        // ExecuteImpl only derives a scalar; no GPU or external state is touched.
        graphExecutionKind = GraphExecutionKind::Cpu;
    }
    virtual ~RaySizeCoefNodeType() = default;

};

/**
 * @brief Derives the LOD ray-cone spread constant (raySizeCoef) from the live target height and lens.
 * See RaySizeCoefNodeConfig for the formula and the resize-cascade mechanism.
 */
class RaySizeCoefNode : public TypedNode<RaySizeCoefNodeConfig> {
public:
    RaySizeCoefNode(const std::string& instanceName, NodeType* nodeType);
    ~RaySizeCoefNode() override = default;

    // Width of one pixel's cone per unit of distance. Every CPU user shares this.
    static float PixelCone(float fovYDegrees, uint32_t height);

protected:
    void TypedSetupImpl(TypedSetupContext& ctx) override;
    void TypedCompileImpl(TypedCompileContext& ctx) override;
    void TypedExecuteImpl(TypedExecuteContext& ctx) override;
    void TypedCleanupImpl(TypedCleanupContext& ctx) override;

private:
    uint32_t height_ = 0;
    uint32_t loggedHeight_ = 0;
};

} // namespace Vixen::RenderGraph
