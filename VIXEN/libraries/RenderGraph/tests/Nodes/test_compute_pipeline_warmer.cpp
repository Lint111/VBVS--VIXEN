// A pipeline that no worker prepares is compiled on the frame thread. The node's warmer is what reports that, so it
// has to exist also when the node cannot prepare anything. No GPU required.
#include "Nodes/ComputePipelineNode.h"

#include <gtest/gtest.h>

using namespace Vixen::RenderGraph;

TEST(ComputePipelineWarmer, ANodeThatCannotPrepareItsPipelineSaysSo) {
    ComputePipelineNodeType type;
    ComputePipelineNode node("shade", &type);
    const auto warm = node.MakePipelineWarmer();
    ASSERT_TRUE(warm) << "nothing would report the pipeline as a swap blocker";
    EXPECT_EQ(warm(nullptr), "shade: it has not compiled yet");
}
