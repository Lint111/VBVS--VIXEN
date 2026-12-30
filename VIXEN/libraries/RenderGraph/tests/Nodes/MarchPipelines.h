#pragma once

#include <gtest/gtest.h>
#include <vulkan/vulkan.h>
#include <map>
#include <tuple>
#include <vector>

namespace Vixen::RenderGraph::Tests {

// Each fixture uses one device and one binding scheme per shader. Share only
// the immutable pipeline objects. Pools, descriptor writes and input/output
// resources still belong to each dispatch. Compare complete SPIR-V so runtime
// recipe edits and instrumentation variants cannot accidentally share a program.
class MarchPipelines {
public:
    struct Program {
        VkDescriptorSetLayout descriptors{};
        VkPipelineLayout layout{};
        VkPipeline pipeline{};
    };

    template<class Bindings>
    void Get(VkDevice device, const std::vector<uint32_t>& code, const Bindings& bindings,
             uint32_t pushBytes, VkPipelineCreateFlags flags, Program& out) {
        auto& program = programs_[{code, pushBytes, flags}];
        if (program.pipeline) {
            out = program;
            return;
        }

        VkDescriptorSetLayoutCreateInfo set{};
        set.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        set.bindingCount = static_cast<uint32_t>(bindings.size());
        set.pBindings = bindings.data();
        ASSERT_EQ(vkCreateDescriptorSetLayout(device, &set, nullptr, &program.descriptors), VK_SUCCESS);

        const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes};
        VkPipelineLayoutCreateInfo layout{};
        layout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &program.descriptors;
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &range;
        ASSERT_EQ(vkCreatePipelineLayout(device, &layout, nullptr, &program.layout), VK_SUCCESS);

        VkShaderModuleCreateInfo module{};
        module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        module.codeSize = code.size() * sizeof(uint32_t);
        module.pCode = code.data();
        VkShaderModule shader{};
        ASSERT_EQ(vkCreateShaderModule(device, &module, nullptr, &shader), VK_SUCCESS);
        VkComputePipelineCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        info.flags = flags;
        info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = shader;
        info.stage.pName = "main";
        info.layout = program.layout;
        const auto result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &program.pipeline);
        vkDestroyShaderModule(device, shader, nullptr);
        ASSERT_EQ(result, VK_SUCCESS);
        out = program;
    }

    void Release(VkDevice device) {
        for (const auto& [key, program] : programs_) {
            vkDestroyPipeline(device, program.pipeline, nullptr);
            vkDestroyPipelineLayout(device, program.layout, nullptr);
            vkDestroyDescriptorSetLayout(device, program.descriptors, nullptr);
        }
        programs_.clear();
    }

private:
    using Key = std::tuple<std::vector<uint32_t>, uint32_t, VkPipelineCreateFlags>;
    std::map<Key, Program> programs_;
};

} // namespace Vixen::RenderGraph::Tests
