#pragma once

#include "SPIRVReflection.h"

#include <gtest/gtest.h>

#include <map>
#include <set>
#include <vector>

/// Reflects the single descriptor set of a compute module with the production reflector, so a
/// test's layout and pool counts never drift from the shader's declared bindings.
///
/// The layout has the bindings that the shader declares and does not use too, as the renderer's
/// layouts have. Leaving them out is valid Vulkan, but Mesa Dozen (the WSL driver) gives each of
/// them register 0. That collides with the binding that really has register 0, and
/// vkCreateComputePipelines then reads a null pointer. Unused bindings need no descriptor write.
inline ShaderManagement::DescriptorLayoutSpec ReflectComputeLayout(const std::vector<uint32_t>& spirv) {
    ShaderManagement::CompiledProgram program{};
    program.stages.push_back({ShaderManagement::ShaderStage::Compute, spirv, "main"});
    auto layout = ShaderManagement::ReflectDescriptorLayout(program);
    EXPECT_NE(layout, nullptr) << "descriptor reflection failed";
    return layout ? *layout : ShaderManagement::DescriptorLayoutSpec{};
}

/// Pool sizes for one set of the layout.
inline std::vector<VkDescriptorPoolSize> PoolSizesFor(const ShaderManagement::DescriptorLayoutSpec& layout) {
    std::map<VkDescriptorType, uint32_t> counts;
    for (const auto& b : layout.bindings) counts[b.descriptorType] += b.descriptorCount;
    std::vector<VkDescriptorPoolSize> sizes;
    for (const auto& [type, count] : counts) sizes.push_back({type, count});
    return sizes;
}

/// One write table serves every shader variant; only the bindings the variant's SPIR-V declares
/// can be written, so the rest are dropped here.
inline std::vector<VkWriteDescriptorSet> WritesForDeclaredBindings(
    const ShaderManagement::DescriptorLayoutSpec& layout, const VkWriteDescriptorSet* writes, size_t count) {
    std::set<uint32_t> declared;
    for (const auto& b : layout.bindings) declared.insert(b.binding);
    std::vector<VkWriteDescriptorSet> kept;
    for (size_t i = 0; i < count; ++i)
        if (declared.count(writes[i].dstBinding)) kept.push_back(writes[i]);
    return kept;
}
