#pragma once
// UiHostArena — the HUD's persistently mapped host-visible sub-allocator (qa-perf-20261218-007).
// Vertex, index and text-instance data of every UI draw is sub-allocated out of a few large blocks
// obtained from the engine's IMemoryAllocator, so a steady HUD frame issues no vkAllocateMemory /
// vkFreeMemory (R851.9, R768). A block is mapped once for its whole life; there is no per-buffer
// map/unmap. When no block has room a new block of twice the previous size is added; blocks already
// holding live ranges are never moved or freed until Shutdown, so a Range stays valid until Free.
// The owner defers Free by its in-flight frame count, exactly as it deferred the buffer destroys.
// Allocation failure returns an invalid Range (R213: never throws on the frame path).

#include "Memory/IMemoryAllocator.h"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <utility>
#include <vector>

namespace Vixen::Ui {

class UiHostArena {
public:
    struct Range {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
        VkDeviceSize size = 0;
        void* mapped = nullptr;   // CPU pointer to `offset` within the block
        uint32_t block = UINT32_MAX;
        [[nodiscard]] explicit operator bool() const noexcept { return buffer != VK_NULL_HANDLE; }
    };

    // Offsets are multiples of kAlignment: the largest minStorageBufferOffsetAlignment the spec allows.
    static constexpr VkDeviceSize kAlignment = 256;

    void Init(ResourceManagement::IMemoryAllocator* allocator, VkBufferUsageFlags usage,
              VkDeviceSize firstBlockBytes);
    void Shutdown();

    [[nodiscard]] Range Allocate(VkDeviceSize bytes);
    void Free(const Range& range);
    // Make CPU writes to `range` visible to the GPU (a no-op on coherent memory).
    void Flush(const Range& range);

    [[nodiscard]] uint32_t BlockCount() const noexcept { return static_cast<uint32_t>(blocks_.size()); }

private:
    struct Block {
        ResourceManagement::BufferAllocation allocation;
        void* mapped = nullptr;
        std::vector<std::pair<VkDeviceSize, VkDeviceSize>> freeList;  // {offset, size}, offset-sorted
    };
    bool AddBlock(VkDeviceSize minBytes);

    ResourceManagement::IMemoryAllocator* allocator_ = nullptr;
    VkBufferUsageFlags usage_ = 0;
    VkDeviceSize nextBlockBytes_ = 0;
    std::vector<Block> blocks_;
};

} // namespace Vixen::Ui
