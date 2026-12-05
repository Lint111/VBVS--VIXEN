// Consumer contract for the compile-time logger switch (R889.1).
//
// VIXEN_LOG_OUTPUT selects which ILoggable/Logger definitions the headers declare: with output off,
// ILoggable is an empty class; with output on it carries a vtable and a shared_ptr<Logger>. Every
// class that holds an ILoggable (VulkanInstance -> VulkanLayerAndExtension, so VulkanApplicationBase
// and VulkanGraphApplication) changes size with it. A translation unit outside VIXEN's own
// directories (KFR's SessionRenderer, an undertow host) that does not see the value the libraries
// were built with falls back to LoggerMacros.h's default (1) and reads every later member at the
// wrong offset: the Release-only null RenderGraph in KFR's BuildRenderGraph.
//
// This target is compiled without VIXEN's directory-scoped definitions (see CMakeLists.txt), so it
// sees exactly what an external consumer sees: Logger's usage requirements and nothing else.
#include <gtest/gtest.h>

#include <type_traits>

#include "ILoggable.h"

#ifndef VIXEN_LOG_OUTPUT_CONFIGURED
#error "VIXEN_LOG_OUTPUT_CONFIGURED must carry the configured VIXEN_LOG_OUTPUT value (0 or 1)"
#endif

TEST(LoggerConsumerContract, ConsumerSeesTheConfiguredLogOutput) {
    EXPECT_EQ(VIXEN_LOG_OUTPUT, VIXEN_LOG_OUTPUT_CONFIGURED)
        << "a consumer of the Logger target compiles a different VIXEN_LOG_OUTPUT than the libraries";
}

TEST(LoggerConsumerContract, ILoggableLayoutMatchesTheConfiguredLogOutput) {
    EXPECT_EQ(std::is_empty_v<Vixen::Log::ILoggable>, VIXEN_LOG_OUTPUT_CONFIGURED == 0)
        << "ILoggable has a different layout in a consumer than in the VIXEN libraries";
}
