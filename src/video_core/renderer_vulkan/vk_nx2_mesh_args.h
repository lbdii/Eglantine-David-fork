// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// This build: host_shaders/nx2_mesh_args.comp (see there).

#include <algorithm>
#include <array>
#include <span>

#include "common/common_types.h"
#include "video_core/host_shaders/nx2_mesh_args_comp_spv.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Nx2MeshArgsPass {
public:
    struct PushConstants {
        u32 source_word;
        u32 vertices_per_group;
        u32 max_groups;
    };

    static bool Supported(const Device& device) {
        return device.IsKhrPushDescriptorSupported() && device.MaxPushDescriptors() >= 2;
    }

    explicit Nx2MeshArgsPass(const Device& device_) : device{device_} {
        const vk::Device& logical = device.GetLogical();
        std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
        for (u32 i = 0; i < 2; ++i) {
            bindings[i] = {
                .binding = i,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
                .pImmutableSamplers = nullptr,
            };
        }
        set_layout = logical.CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
        const VkPushConstantRange push_range{
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .offset = 0,
            .size = sizeof(PushConstants),
        };
        pipeline_layout = logical.CreatePipelineLayout({
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .setLayoutCount = 1,
            .pSetLayouts = set_layout.address(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_range,
        });
        const std::span<const u32> code = NX2_MESH_ARGS_COMP_SPV;
        module = logical.CreateShaderModule({
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .codeSize = static_cast<u32>(code.size_bytes()),
            .pCode = code.data(),
        });
        pipeline = logical.CreateComputePipeline(
            VkComputePipelineCreateInfo{
                .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage{
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                    .module = *module,
                    .pName = "main",
                    .pSpecializationInfo = nullptr,
                },
                .layout = *pipeline_layout,
                .basePipelineHandle = {},
                .basePipelineIndex = 0,
            },
            VK_NULL_HANDLE);
    }

    /// Outside a render pass; the caller orders reads and writes with barriers.
    void Record(vk::CommandBuffer cmd, VkBuffer source, u64 source_offset, VkBuffer destination,
                u64 destination_offset, u32 vertices_per_group, u32 max_groups) const {
        const u64 alignment = (std::max<u64>)(device.GetStorageBufferAlignment(), 4);
        const u64 source_base = source_offset / alignment * alignment;
        const std::array<VkDescriptorBufferInfo, 2> buffers{{
            {.buffer = source, .offset = source_base, .range = source_offset - source_base + 8},
            {.buffer = destination, .offset = destination_offset, .range = 32},
        }};
        std::array<VkWriteDescriptorSet, 2> writes{};
        for (u32 binding = 0; binding < writes.size(); ++binding) {
            writes[binding] = {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = VK_NULL_HANDLE,
                .dstBinding = binding,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pImageInfo = nullptr,
                .pBufferInfo = &buffers[binding],
                .pTexelBufferView = nullptr,
            };
        }
        const PushConstants constants{
            .source_word = static_cast<u32>((source_offset - source_base) / sizeof(u32)),
            .vertices_per_group = vertices_per_group,
            .max_groups = max_groups,
        };
        cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        cmd.PushDescriptorSetKHR(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline_layout, 0, writes);
        cmd.PushConstants(*pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
        cmd.Dispatch(1, 1, 1);
    }

private:
    const Device& device;
    vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout pipeline_layout;
    vk::ShaderModule module;
    vk::Pipeline pipeline;
};

} // namespace Vulkan
