#pragma once

#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// Check the physical device passed to vkCreateDevice. A loader manifest can expose
// several devices. In particular, Dozen can expose either a GPU or WARP.
inline bool VixenHardwareAdapter(const VkPhysicalDeviceProperties& props) {
    if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
        props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) return false;
    std::string name(props.deviceName);
    for (char& ch : name) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    return name.find("llvmpipe") == std::string::npos &&
           name.find("lavapipe") == std::string::npos &&
           name.find("swiftshader") == std::string::npos &&
           name.find("microsoft basic render driver") == std::string::npos &&
           name.find("warp") == std::string::npos;
}

inline bool VixenCheckAdapter(VkPhysicalDevice physical) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physical, &props);
    const bool hardware = VixenHardwareAdapter(props);
    const char* flag = std::getenv("VIXEN_ALLOW_SOFTWARE_VULKAN");
    const bool debug = flag && std::strcmp(flag, "1") == 0;
    std::fprintf(stderr, "[Vulkan] %s type=%d name=%s vendor=%04x driver=%u\n",
                 hardware ? "hardware" : debug ? "software-debug" : "rejected",
                 int(props.deviceType), props.deviceName, props.vendorID, props.driverVersion);
    if (hardware || debug) return true;
    std::fprintf(stderr, "Hardware Vulkan required. Set VIXEN_ALLOW_SOFTWARE_VULKAN=1 for debugging only.\n");
    return false;
}
