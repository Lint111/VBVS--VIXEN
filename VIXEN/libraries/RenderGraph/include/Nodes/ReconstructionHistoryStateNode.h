#pragma once

#include "Core/TypedNodeInstance.h"
#include "Data/Nodes/ReconstructionHistoryStateNodeConfig.h"
#include "Data/ReconstructionHistory.h"
#include "Data/ReconstructionJitter.h"

#ifndef UNDERSET_NATIVE_BENCHMARK
#define UNDERSET_NATIVE_BENCHMARK 0
#endif

namespace Vixen::RenderGraph {

class ReconstructionHistoryStateNode final : public TypedNode<ReconstructionHistoryStateNodeConfig> {
public:
    ReconstructionHistoryStateNode(const std::string& name, NodeType* type) : TypedNode(name, type) {}
    void SetSamplingPath(ReconstructionSamplingPath path) { samplingPath_ = path; }
    void Invalidate(ReconstructionHistoryReset reason) { state_.Invalidate(reason); }
    void SetViewportActive(bool active) { state_.SetViewportActive(active); }
    void CommitHistoryFrame() { state_.CommitHistoryFrame(); }
#if UNDERSET_NATIVE_BENCHMARK
    // sn-recipecount1: the jitter offset (input pixels) published on the last Execute, for perf.csv.
    [[nodiscard]] glm::vec2 LastJitter() const { return lastJitter_; }
#endif
protected:
    void TypedCompileImpl(TypedCompileContext& ctx) override;
    void TypedExecuteImpl(TypedExecuteContext& ctx) override;
private:
    ReconstructionSamplingPath samplingPath_ = ReconstructionSamplingPath::CanonicalCapture;
    ReconstructionHistoryState state_;
#if UNDERSET_NATIVE_BENCHMARK
    glm::vec2 lastJitter_{0.0f};
#endif
};

class ReconstructionHistoryStateNode;

class ReconstructionHistoryStateNodeType final : public TypedNodeType<ReconstructionHistoryStateNodeConfig, ReconstructionHistoryStateNode> {
public:
    ReconstructionHistoryStateNodeType() : TypedNodeType("ReconstructionHistoryState") {
        graphExecutionKind = GraphExecutionKind::Cpu;
    }
};

} // namespace Vixen::RenderGraph
