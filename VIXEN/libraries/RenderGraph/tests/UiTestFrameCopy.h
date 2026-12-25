#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>

// For a render pass whose image is copied out right after it: the copy waits for the colour writes.
// The pass itself moves the image to VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL (its finalLayout).
inline constexpr VkSubpassDependency kFrameCopyWaitsForDrawing{
    0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0};

// Copies the drawn frame into a host-visible buffer and makes it readable for the CPU.
inline void RecordFrameCopy(VkCommandBuffer cmd, VkImage frame, VkBuffer readback, VkExtent2D size) {
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {size.width, size.height, 1};
    vkCmdCopyImageToBuffer(cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
    VkMemoryBarrier toHost{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0, nullptr, 0,
                         nullptr);
}

// VIXEN_UI_STARTUP_OUT=<dir> keeps the raw RGBA frame, so that two builds can be compared and the picture can be looked at.
inline void KeepFrame(const char* fileName, const void* rgba, std::size_t bytes) {
    const char* dir = std::getenv("VIXEN_UI_STARTUP_OUT");
    if (!dir) return;
    std::filesystem::create_directories(dir);
    std::ofstream(std::filesystem::path(dir) / fileName, std::ios::binary)
        .write(static_cast<const char*>(rgba), static_cast<std::streamsize>(bytes));
}
