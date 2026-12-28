#include <gtest/gtest.h>

#include "Data/Core/CompileTimeResourceSystem.h"

struct GLFWwindow;  // cross-platform window handle (GLFW); only the pointer type is needed here

using namespace Vixen::RenderGraph;

TEST(PassThroughStorage_HandleTypes, CompileTimeRegistrationAndGetSet) {
    // This test ensures the common handle types used by nodes are registered
    // with the PassThroughStorage Resource system. If a type is missing from the
    // type registry, the call to SetHandle/GetHandle will fail to
    // compile (static_assert in PassThroughStorage).

    Resource r;

    // Cross-platform window handle (GLFWwindow*) — validated via pointer-to-class passthrough
    GLFWwindow* win = reinterpret_cast<GLFWwindow*>(0x1234);
    r.SetHandle<GLFWwindow*>(std::move(win));
    EXPECT_EQ(r.GetHandle<GLFWwindow*>(), reinterpret_cast<GLFWwindow*>(0x1234));

    // Vulkan instance handle
    VkInstance vi = reinterpret_cast<VkInstance>(uintptr_t(0x9));
    r.SetHandle<VkInstance>(std::move(vi));
    EXPECT_EQ(r.GetHandle<VkInstance>(), reinterpret_cast<VkInstance>(uintptr_t(0x9)));

    // Scalar types registered in the registry
    r.SetHandle<uint32_t>(42u);
    EXPECT_EQ(r.GetHandle<uint32_t>(), 42u);

    r.SetHandle<uint64_t>(123456789ull);
    EXPECT_EQ(r.GetHandle<uint64_t>(), 123456789ull);
}

// A Vulkan handle is a pointer to an opaque type, so reading one kind as another does not fail. The
// descriptor kind must therefore come from what was stored: a sampler that comes out as an image
// view is not written to its descriptor.
template<typename HandleT>
class DescriptorHandleKind : public ::testing::Test {};

using SingleDescriptorHandles = ::testing::Types<VkImageView, VkBuffer, VkBufferView, VkSampler, VkImage,
                                                 VkAccelerationStructureKHR>;
TYPED_TEST_SUITE(DescriptorHandleKind, SingleDescriptorHandles);

TYPED_TEST(DescriptorHandleKind, AHandleComesOutAsTheKindThatWasStored) {
    const auto stored = reinterpret_cast<TypeParam>(uintptr_t(0x40));
    Resource resource;
    resource.SetHandle<TypeParam>(TypeParam{stored});
    const DescriptorHandleVariant handle = resource.GetDescriptorHandle();
    ASSERT_TRUE(std::holds_alternative<TypeParam>(handle)) << "alternative " << handle.index();
    EXPECT_EQ(std::get<TypeParam>(handle), stored);
}

template<typename HandleT>
class DescriptorHandleArrayKind : public ::testing::Test {};

using ArrayDescriptorHandles =
    ::testing::Types<VkImageView, VkBuffer, VkBufferView, VkSampler, VkAccelerationStructureKHR>;
TYPED_TEST_SUITE(DescriptorHandleArrayKind, ArrayDescriptorHandles);

TYPED_TEST(DescriptorHandleArrayKind, AnArrayComesOutAsTheKindThatWasStored) {
    const std::vector<TypeParam> stored{reinterpret_cast<TypeParam>(uintptr_t(0x40)),
                                        reinterpret_cast<TypeParam>(uintptr_t(0x80))};
    Resource resource;
    resource.SetHandle<std::vector<TypeParam>>(std::vector<TypeParam>{stored});
    const DescriptorHandleVariant handle = resource.GetDescriptorHandle();
    ASSERT_TRUE(std::holds_alternative<std::vector<TypeParam>>(handle)) << "alternative " << handle.index();
    EXPECT_EQ(std::get<std::vector<TypeParam>>(handle), stored);
}

TEST(DescriptorHandleKindOverTime, TheLastStoredHandleDecidesAndAMovedResourceKeepsIt) {
    Resource resource;
    resource.SetHandle<VkBuffer>(reinterpret_cast<VkBuffer>(uintptr_t(0x40)));
    resource.SetHandle<VkSampler>(reinterpret_cast<VkSampler>(uintptr_t(0x80)));
    const Resource moved = std::move(resource);
    const DescriptorHandleVariant handle = moved.GetDescriptorHandle();
    ASSERT_TRUE(std::holds_alternative<VkSampler>(handle)) << "alternative " << handle.index();
    EXPECT_EQ(std::get<VkSampler>(handle), reinterpret_cast<VkSampler>(uintptr_t(0x80)));
}

// An array passed by reference is kept as a reference to the caller's array, not as a copy.
TEST(DescriptorHandleArrayReference, AnArrayStoredByReferenceComesOutWhole) {
    std::vector<VkSampler> samplers{reinterpret_cast<VkSampler>(uintptr_t(0x40)),
                                    reinterpret_cast<VkSampler>(uintptr_t(0x80))};
    const std::vector<VkSampler>& constSamplers = samplers;
    Resource byReference, byConstReference;
    byReference.SetHandle(samplers);
    byConstReference.SetHandle(constSamplers);
    for (const Resource* resource : {&byReference, &byConstReference}) {
        const DescriptorHandleVariant handle = resource->GetDescriptorHandle();
        ASSERT_TRUE(std::holds_alternative<std::vector<VkSampler>>(handle)) << "alternative " << handle.index();
        EXPECT_EQ(std::get<std::vector<VkSampler>>(handle), samplers);
    }
}

TEST(DescriptorHandleArrayReference, AReferenceStoredAfterACopyReplacesIt) {
    std::vector<VkSampler> next{reinterpret_cast<VkSampler>(uintptr_t(0x80))};
    Resource resource;
    resource.SetHandle(std::vector<VkSampler>{reinterpret_cast<VkSampler>(uintptr_t(0x40))});
    resource.SetHandle(next);
    const DescriptorHandleVariant handle = resource.GetDescriptorHandle();
    ASSERT_TRUE(std::holds_alternative<std::vector<VkSampler>>(handle)) << "alternative " << handle.index();
    EXPECT_EQ(std::get<std::vector<VkSampler>>(handle), next);
}
