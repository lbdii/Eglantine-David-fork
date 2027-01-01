// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <vector>

#include "common/logging.h"
#include "common/settings.h"
#include "common/upscaler_status.h"
#include "video_core/host_shaders/screen_motion_comp_spv.h"
#include "video_core/renderer_vulkan/present/screen_fsr.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {
namespace {

enum Pass : s32 { Prepare, Shrink, Search, Refine, Choose };

struct PushConstants {
    std::array<f32, 4> crop;
    std::array<f32, 2> size;
    std::array<f32, 2> full;
    s32 pass;
    s32 has_history;
};

void Barrier(vk::CommandBuffer cmdbuf) {
    constexpr VkMemoryBarrier barrier{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
}

} // Anonymous namespace

ScreenFsr::ScreenFsr(const Device& device_, MemoryAllocator& memory_allocator_,
                     Scheduler& scheduler_, size_t image_count_)
    : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_},
      image_count{image_count_} {
    upscaler = FfxUpscaler::Prefers31(device)
                   ? nullptr
                   : FfxUpscaler::Create(device, scheduler, memory_allocator);
    if (!upscaler) {
        failed = true;
        return;
    }
    sampler = CreateBilinearSampler(device, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    shader = CreateWrappedShaderModule(device, SCREEN_MOTION_COMP_SPV);
    set_layout = CreateWrappedDescriptorSetLayout(
        device,
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
        VK_SHADER_STAGE_COMPUTE_BIT);
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushConstants)};
    layout = device.GetLogical().CreatePipelineLayout(VkPipelineLayoutCreateInfo{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = set_layout.address(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    });
    pipeline = CreateWrappedComputePipeline(device, layout, *shader);
    const size_t count = image_count * Passes;
    pool = CreateWrappedDescriptorPool(
        device, count * 3, count,
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE});
    const std::vector<VkDescriptorSetLayout> layouts(count, *set_layout);
    sets = CreateWrappedDescriptorSets(pool, layouts);
}

ScreenFsr::~ScreenFsr() {
    Common::UpscalerStatus::SetScreen({}, 0, 0);
}

ScreenFsr::Picture ScreenFsr::Make(VkExtent2D size, VkFormat format) const {
    Picture picture;
    picture.image = CreateWrappedImage(memory_allocator, size, format);
    picture.view = CreateWrappedImageView(device, picture.image, format);
    picture.size = size;
    return picture;
}

void ScreenFsr::Resize(VkExtent2D render) {
    if (extent.width != 0) {
        scheduler.Finish(); // The old ones may still be read.
    }
    extent = render;
    color = Make(render, VK_FORMAT_R16G16B16A16_SFLOAT);
    depth = Make(render, VK_FORMAT_R32_SFLOAT);
    for (size_t level = 0; level < Levels; ++level) {
        const u32 by = Divisors[level];
        const VkExtent2D size{(render.width + by - 1) / by, (render.height + by - 1) / by};
        for (auto& side : luma) {
            side[level] = Make(size, VK_FORMAT_R16_SFLOAT);
        }
        motion[level] = Make(size, VK_FORMAT_R16G16_SFLOAT);
    }
    fresh = true;
    has_history = false;
}

VkImageView ScreenFsr::Draw(size_t image_index, VkImageView source, VkExtent2D render,
                            const Common::Rectangle<f32>& crop, VkExtent2D output) {
    if (failed) {
        return VK_NULL_HANDLE;
    }
    // What is shown of the game's picture.
    // (Negative sizes: turned over, which the copy undoes.)
    const f32 left = crop.left, top = crop.top;
    const f32 width = crop.right - crop.left, height = crop.bottom - crop.top;
    render.width = static_cast<u32>(static_cast<f32>(render.width) * std::abs(width) + 0.5f);
    render.height = static_cast<u32>(static_cast<f32>(render.height) * std::abs(height) + 0.5f);
    if (render.width < 320 || render.height < 180 || output.width > 7680 ||
        output.height > 4320) {
        has_history = false;
        return VK_NULL_HANDLE;
    }
    if (render.width != extent.width || render.height != extent.height) {
        Resize(render);
    }
    const auto time = std::chrono::steady_clock::now();
    const f32 elapsed = std::chrono::duration<f32, std::milli>(time - last).count();
    last = time;
    if (elapsed > 500.0f) { // After a pause or a loading, the last picture says nothing.
        has_history = false;
    }

    struct Step {
        Pass pass;
        VkImageView first, second, coarser, out_luma, out_motion;
        VkExtent2D size;
    };
    const auto& mine = luma[now];
    const auto& before = luma[now ^ 1];
    std::array<Step, Passes> steps;
    size_t count = 0;
    // What a pass doesn't use has to be a valid image all the same.
    const auto add = [&](Pass pass, VkImageView first, VkImageView second, VkImageView coarser,
                         VkImageView out_luma, VkImageView out_motion, VkExtent2D size) {
        steps[count++] = {pass, first, second, coarser, out_luma, out_motion, size};
    };
    add(Prepare, source, source, *motion[3].view, *mine[0].view, *motion[3].view, render);
    for (size_t level = 1; level < Levels; ++level) {
        add(Shrink, *mine[level - 1].view, *mine[level - 1].view, *motion[3].view,
            *mine[level].view, *motion[3].view, mine[level].size);
    }
    add(Search, *mine[3].view, *before[3].view, *motion[2].view, *mine[0].view, *motion[3].view,
        motion[3].size);
    for (size_t level = Levels - 2; level >= 1; --level) {
        add(Refine, *mine[level].view, *before[level].view, *motion[level + 1].view,
            *mine[0].view, *motion[level].view, motion[level].size);
    }
    add(Choose, *mine[0].view, *before[0].view, *motion[1].view, *mine[3].view, *motion[0].view,
        render);

    const size_t base = (image_index % image_count) * Passes;
    for (size_t i = 0; i < count; ++i) {
        const Step& step = steps[i];
        const auto info = [this](VkImageView view, bool sampled) {
            return VkDescriptorImageInfo{
                .sampler = sampled ? *sampler : VkSampler{},
                .imageView = view,
                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            };
        };
        const std::array infos{info(step.first, true),        info(step.second, true),
                               info(step.coarser, true),      info(*color.view, false),
                               info(step.out_luma, false),    info(step.out_motion, false)};
        std::array<VkWriteDescriptorSet, 6> writes;
        for (u32 binding = 0; binding < writes.size(); ++binding) {
            writes[binding] = {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = sets[base + i],
                .dstBinding = binding,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = binding < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                              : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                .pImageInfo = &infos[binding],
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr,
            };
        }
        device.GetLogical().UpdateDescriptorSets(writes, {});
    }

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([this, steps, count, base, render, history = has_history,
                      first_use = std::exchange(fresh, false),
                      area = std::array<f32, 4>{left, top, width, height}](
                         vk::CommandBuffer cmdbuf) {
        if (first_use) {
            const auto clear = [&cmdbuf](const Picture& picture, f32 value) {
                TransitionImageLayout(cmdbuf, *picture.image, VK_IMAGE_LAYOUT_GENERAL,
                                      VK_IMAGE_LAYOUT_UNDEFINED);
                const VkClearColorValue flat{.float32 = {value, value, value, value}};
                constexpr std::array<VkImageSubresourceRange, 1> whole{
                    {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}}};
                cmdbuf.ClearColorImage(*picture.image, VK_IMAGE_LAYOUT_GENERAL, flat, whole);
            };
            clear(color, 0.0f);
            clear(depth, 0.5f);
            for (size_t level = 0; level < Levels; ++level) {
                clear(luma[0][level], 0.0f);
                clear(luma[1][level], 0.0f);
                clear(motion[level], 0.0f);
            }
        }
        // The game's picture was drawn or written just before.
        constexpr VkMemoryBarrier drawn{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, drawn);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        for (size_t i = 0; i < count; ++i) {
            const Step& step = steps[i];
            const PushConstants constants{
                .crop = area,
                .size = {static_cast<f32>(step.size.width), static_cast<f32>(step.size.height)},
                .full = {static_cast<f32>(render.width), static_cast<f32>(render.height)},
                .pass = step.pass,
                .has_history = history ? 1 : 0,
            };
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, sets[base + i],
                                      {});
            cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
            cmdbuf.Dispatch((step.size.width + 7) / 8, (step.size.height + 7) / 8, 1);
            Barrier(cmdbuf);
        }
    });

    const auto image = [](const Picture& picture, VkFormat format) {
        return FfxUpscaler::Image{*picture.image, format, picture.size.width,
                                  picture.size.height};
    };
    const bool done = upscaler->Upscale({
        .color = image(color, VK_FORMAT_R16G16B16A16_SFLOAT),
        .depth = image(depth, VK_FORMAT_R32_SFLOAT),
        .motion_vectors = image(motion[0], VK_FORMAT_R16G16_SFLOAT),
        .render_size = render,
        .upscale_size = output,
        .jitter = {0.0f, 0.0f},
        .motion_vector_scale = {1.0f, 1.0f},
        .frame_time_ms = std::clamp(elapsed, 1.0f, 100.0f),
        .reset = !has_history,
        .sharpen = true,
        .sharpness = 0.3f,
        .hdr = false,
        .depth_inverted = false,
        .perceptual = true,
    });
    if (!done || upscaler->ProviderName().starts_with("FSR 3")) {
        LOG_INFO(Render_Vulkan, "FSR 4 of the whole picture: not available on this card");
        failed = true;
        Common::UpscalerStatus::SetScreen({}, 0, 0);
        return VK_NULL_HANDLE;
    }
    has_history = true;
    now ^= 1;
    Common::UpscalerStatus::SetScreen(upscaler->ProviderName(), render.height, output.height);
    return upscaler->OutputView();
}

} // namespace Vulkan
