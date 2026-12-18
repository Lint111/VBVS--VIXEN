#include "Ui/UiHostArena.h"

#include <algorithm>

namespace Vixen::Ui {

namespace {
constexpr VkDeviceSize AlignUp(VkDeviceSize value) {
    return (value + UiHostArena::kAlignment - 1) & ~(UiHostArena::kAlignment - 1);
}
} // namespace

void UiHostArena::Init(ResourceManagement::IMemoryAllocator* allocator, VkBufferUsageFlags usage,
                       VkDeviceSize firstBlockBytes) {
    allocator_ = allocator;
    usage_ = usage;
    nextBlockBytes_ = AlignUp(firstBlockBytes);
}

void UiHostArena::Shutdown() {
    for (Block& block : blocks_) {
        if (allocator_ && block.allocation.buffer != VK_NULL_HANDLE) allocator_->FreeBuffer(block.allocation);
    }
    blocks_.clear();
}

bool UiHostArena::AddBlock(VkDeviceSize minBytes) {
    if (!allocator_) return false;
    const VkDeviceSize bytes = std::max(nextBlockBytes_, AlignUp(minBytes));
    ResourceManagement::BufferAllocationRequest request;
    request.size = bytes;
    request.usage = usage_;
    request.location = ResourceManagement::MemoryLocation::HostVisible;
    request.debugName = "UiHostArena";
    auto result = allocator_->AllocateBuffer(request);
    if (!result) return false;
    Block block;
    block.allocation = *result;
    block.mapped = block.allocation.mappedData ? block.allocation.mappedData : allocator_->MapBuffer(block.allocation);
    if (!block.mapped) {
        allocator_->FreeBuffer(block.allocation);
        return false;
    }
    block.freeList.emplace_back(0, bytes);
    blocks_.push_back(std::move(block));
    nextBlockBytes_ = bytes * 2;  // doubling growth
    return true;
}

UiHostArena::Range UiHostArena::Allocate(VkDeviceSize bytes) {
    if (bytes == 0) bytes = 1;
    const VkDeviceSize need = AlignUp(bytes);
    for (int attempt = 0; attempt < 2; ++attempt) {
        for (uint32_t b = 0; b < blocks_.size(); ++b) {
            Block& block = blocks_[b];
            for (auto it = block.freeList.begin(); it != block.freeList.end(); ++it) {
                if (it->second < need) continue;
                Range range;
                range.buffer = block.allocation.buffer;
                range.offset = it->first;
                range.size = need;
                range.mapped = static_cast<char*>(block.mapped) + it->first;
                range.block = b;
                if (it->second == need) block.freeList.erase(it);
                else { it->first += need; it->second -= need; }
                return range;
            }
        }
        if (attempt == 0 && !AddBlock(need)) break;
    }
    return {};
}

void UiHostArena::Free(const Range& range) {
    if (!range || range.block >= blocks_.size()) return;
    auto& list = blocks_[range.block].freeList;
    auto it = std::lower_bound(list.begin(), list.end(), range.offset,
                               [](const auto& entry, VkDeviceSize offset) { return entry.first < offset; });
    it = list.insert(it, {range.offset, range.size});
    auto next = it + 1;
    if (next != list.end() && it->first + it->second == next->first) {
        it->second += next->second;
        next = list.erase(next);
    }
    if (it != list.begin()) {
        auto prev = it - 1;
        if (prev->first + prev->second == it->first) {
            prev->second += it->second;
            list.erase(it);
        }
    }
}

void UiHostArena::Flush(const Range& range) {
    if (!range || !allocator_ || range.block >= blocks_.size()) return;
    allocator_->FlushMappedRange(blocks_[range.block].allocation, range.offset, range.size);
}

} // namespace Vixen::Ui
