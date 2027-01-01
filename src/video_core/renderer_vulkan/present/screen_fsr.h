// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <memory>

#include "common/math_util.h"
#include "video_core/renderer_vulkan/vk_ffx_upscaler.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;

/// AMD's FSR 4 (FfxUpscaler) over the finished picture of any game, from its own size to the
/// window's. Games with a DLSS of their own hand it their motion, depth and jitter, which is
/// better: see the texture cache. Here the motion is measured between two pictures
/// (screen_motion.comp), the depth is flat and there is no jitter. Without jitter FSR 3.1 did worse
/// than a plain filter (v611, 1067x600 to 1600x900: 25.3 dB for 27.4, broken thin lines), so cards
/// that get that one are refused: FSR 1, which is made for finished pictures, serves them.
class ScreenFsr {
public:
    ScreenFsr(const Device& device, MemoryAllocator& memory_allocator, Scheduler& scheduler,
              size_t image_count);
    ~ScreenFsr();

    /// The picture at `output` size, or null when it can't be made: shown as it is then.
    /// The caller has waited for the last use of `image_index`.
    VkImageView Draw(size_t image_index, VkImageView source, VkExtent2D render,
                     const Common::Rectangle<f32>& crop, VkExtent2D output);

    /// This card can't: see above.
    [[nodiscard]] bool Failed() const noexcept {
        return failed;
    }

private:
    static constexpr size_t Levels = 4;
    static constexpr std::array<u32, Levels> Divisors{1, 4, 8, 16};
    static constexpr size_t Passes = 1 + (Levels - 1) + 1 + (Levels - 2) + 1;

    struct Picture {
        vk::Image image;
        vk::ImageView view;
        VkExtent2D size{};
    };

    void Resize(VkExtent2D render);
    Picture Make(VkExtent2D size, VkFormat format) const;

    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    size_t image_count;

    std::unique_ptr<FfxUpscaler> upscaler;
    bool failed{};

    vk::Sampler sampler;
    vk::ShaderModule shader;
    vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout layout;
    vk::Pipeline pipeline;
    vk::DescriptorPool pool;
    vk::DescriptorSets sets; ///< Passes of them for each image index

    VkExtent2D extent{};
    Picture color, depth;
    std::array<std::array<Picture, Levels>, 2> luma; ///< This picture's and the last one's
    std::array<Picture, Levels> motion;
    size_t now{};
    bool fresh{};       ///< New images: no layout yet
    bool has_history{};
    std::chrono::steady_clock::time_point last{};
};

} // namespace Vulkan
