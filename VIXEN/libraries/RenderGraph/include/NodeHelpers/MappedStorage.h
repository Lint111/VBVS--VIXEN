#pragma once

#include <vulkan/vulkan.h>

namespace Vixen::RenderGraph {

// Keep map/unmap and coherent CPU writes. A discrete GPU may also expose
// those properties on its local heap, after the system-memory types.
inline VkResult AllocateMappedStorage(
    VkDevice device, VkPhysicalDeviceType deviceType,
    const VkPhysicalDeviceMemoryProperties& memory, uint32_t typeBits,
    const VkMemoryAllocateInfo& fallback, VkDeviceMemory* out) {
    constexpr VkMemoryPropertyFlags localMapped = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU &&
        !(memory.memoryTypes[fallback.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            if (!(typeBits & (1u << i)) ||
                (memory.memoryTypes[i].propertyFlags & localMapped) != localMapped) continue;
            // A BAR heap may expose only a small window into a much larger device heap.
            if (fallback.allocationSize > memory.memoryHeaps[memory.memoryTypes[i].heapIndex].size)
                continue;
            auto request = fallback;
            request.memoryTypeIndex = i;
            const auto result = vkAllocateMemory(device, &request, nullptr, out);
            if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY) return result;
            break;  // A small BAR heap can fill. Retry the original coherent allocation.
        }
    }
    return vkAllocateMemory(device, &fallback, nullptr, out);
}

} // namespace Vixen::RenderGraph
