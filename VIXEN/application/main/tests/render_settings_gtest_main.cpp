// R859: gtest main for the capture executables that take a render settings record
// (--render-settings <file>). A capture is strict: a record it cannot fully resolve fails the run, and the
// effective settings hash is printed so the image names what it was rendered with.
#include "Settings/RenderSettings.h"

#include <gtest/gtest.h>

#include <iostream>
#include <string>

int main(int argc, char** argv) {
    std::string settingsError;
    if (!Vixen::RenderGraph::ConsumeRenderSettingsArgument(argc, argv, /*strict=*/true, settingsError)) {
        std::cerr << settingsError << std::endl;
        return 2;
    }
    const std::string profile(Vixen::RenderGraph::RenderSettingsQualityProfile());
    std::cout << "[capture] render quality profile "
              << (profile.empty() ? "<defaults>" : profile) << std::endl;
    std::cout << "[capture] render settings hash "
              << Vixen::RenderGraph::RenderSettingsHash(Vixen::RenderGraph::ActiveRenderSettings()) << std::endl;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
