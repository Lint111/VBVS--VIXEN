#include "NodeHelpers/MappedStorage.h"
#include <gtest/gtest.h>
#include <vector>

namespace {
constexpr auto coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
constexpr auto local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
std::vector<uint32_t> requests;
VkResult firstResult;
VkResult retryResult;
const VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};

class MappedStorage : public testing::Test {
protected:
    VkPhysicalDeviceMemoryProperties memory{};
    VkMemoryAllocateInfo fallback{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags, 4096, 0};
    VkDeviceMemory handle{};

    void SetUp() override {
        requests.clear();
        firstResult = retryResult = VK_SUCCESS;
        memory.memoryHeapCount = 2;
        memory.memoryHeaps[0].size = 8192;
        memory.memoryHeaps[1].size = fallback.allocationSize;
        memory.memoryTypeCount = 5;
        memory.memoryTypes[4].heapIndex = 1;
        memory.memoryTypes[0].propertyFlags = coherent;
        memory.memoryTypes[1].propertyFlags = local;
        memory.memoryTypes[2].propertyFlags = local | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        memory.memoryTypes[3].propertyFlags = local | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        memory.memoryTypes[4].propertyFlags = local | coherent;
    }

    VkResult Allocate(VkPhysicalDeviceType type = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
                      uint32_t bits = 0x1fu) {
        return Vixen::RenderGraph::AllocateMappedStorage(
            VK_NULL_HANDLE, type, memory, bits, fallback, &handle);
    }
};
} // namespace

// This target links the Vulkan headers only. Capture the actual allocator calls.
VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(
    VkDevice, const VkMemoryAllocateInfo* request, const VkAllocationCallbacks*, VkDeviceMemory*) {
    EXPECT_EQ(request->allocationSize, 4096u);
    EXPECT_EQ(request->pNext, &flags);
    EXPECT_EQ(request->sType, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    requests.push_back(request->memoryTypeIndex);
    return requests.size() == 1 ? firstResult : retryResult;
}

TEST_F(MappedStorage, PrefersLocalCoherentMappingOverSystemMemory) {
    EXPECT_EQ(Allocate(), VK_SUCCESS);
    EXPECT_EQ(requests, std::vector<uint32_t>{4});
    EXPECT_EQ(fallback.memoryTypeIndex, 0u);
}

TEST_F(MappedStorage, RespectsTypeBitsAndRequiresAllThreeProperties) {
    EXPECT_EQ(Allocate(VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x0fu), VK_SUCCESS);
    EXPECT_EQ(requests, std::vector<uint32_t>{0});
}

TEST_F(MappedStorage, LeavesIntegratedGpuChoiceAlone) {
    EXPECT_EQ(Allocate(VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU), VK_SUCCESS);
    EXPECT_EQ(requests, std::vector<uint32_t>{0});
}

TEST_F(MappedStorage, KeepsAnAlreadyLocalTypeEvenWhenAnEarlierTypeMatches) {
    memory.memoryTypes[0].propertyFlags |= local;
    fallback.memoryTypeIndex = 4;
    firstResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    EXPECT_EQ(Allocate(), VK_ERROR_OUT_OF_DEVICE_MEMORY);
    EXPECT_EQ(requests, std::vector<uint32_t>{4});
}

TEST_F(MappedStorage, SkipsABarHeapSmallerThanTheAllocation) {
    memory.memoryHeaps[1].size = fallback.allocationSize - 1;
    EXPECT_EQ(Allocate(), VK_SUCCESS);
    EXPECT_EQ(requests, std::vector<uint32_t>{0});
}

TEST_F(MappedStorage, RetriesOriginalTypeOnceWhenLocalHeapIsFull) {
    firstResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    EXPECT_EQ(Allocate(), VK_SUCCESS);
    EXPECT_EQ(requests, (std::vector<uint32_t>{4, 0}));
}

TEST_F(MappedStorage, PropagatesFallbackFailure) {
    firstResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    retryResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    EXPECT_EQ(Allocate(), VK_ERROR_OUT_OF_HOST_MEMORY);
    EXPECT_EQ(requests, (std::vector<uint32_t>{4, 0}));
}

TEST_F(MappedStorage, DoesNotHideOtherFailures) {
    firstResult = VK_ERROR_DEVICE_LOST;
    EXPECT_EQ(Allocate(), VK_ERROR_DEVICE_LOST);
    EXPECT_EQ(requests, std::vector<uint32_t>{4});
}
