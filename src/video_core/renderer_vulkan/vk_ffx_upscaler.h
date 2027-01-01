// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <string>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class MemoryAllocator;
class Scheduler;

/// AMD FSR SDK 2.4 upscaler through its signed DLLs (amd_fidelityfx_loader_vk.dll and
/// amd_fidelityfx_upscaler_vk.dll next to the executable): FSR 4.1 (machine learning) on Radeon
/// RX 7000/9000, the SDK's FSR 3.1 elsewhere. Windows only; Create returns null when the DLLs are
/// missing or the context cannot be made, and the built-in FSR 3.1 runs instead.
class FfxUpscaler {
public:
    struct Image {
        VkImage image;
        VkFormat format; ///< The host image's format.
        u32 width;       ///< The whole image's size (the frame may fill only a corner).
        u32 height;
    };
    struct Inputs {
        Image color;
        Image depth;
        Image motion_vectors;
        VkExtent2D render_size;
        VkExtent2D upscale_size;
        std::array<f32, 2> jitter;              ///< Render pixels, as the built-in FSR 3.1 takes it.
        std::array<f32, 2> motion_vector_scale; ///< Motion vector -> render pixels.
        f32 frame_time_ms;
        bool reset;
        bool sharpen;
        f32 sharpness; ///< 0 to 1.
        bool hdr = true;            ///< Pokemon Z-A: scene-referred colour; false after a tonemap.
        bool depth_inverted = true; ///< Pokemon Z-A: reversed depth; false for Ocarina of Time.
        bool perceptual = false;    ///< Gamma corrected colour: a finished picture.
    };

    /// The SDK's loader DLL loads and EDEN_NX2_FFX isn't 0 (checked once).
    [[nodiscard]] static bool Available();
    /// v403: FSR 3.1 instead of 4: another maker's card, or one under 7 GiB.
    [[nodiscard]] static bool Prefers31(const Device& device);

    [[nodiscard]] static std::unique_ptr<FfxUpscaler> Create(const Device& device,
                                                             Scheduler& scheduler,
                                                             MemoryAllocator& memory_allocator);
    ~FfxUpscaler();

    /// Makes the context for this size on a thread of its own: the first evaluation, which comes as
    /// the game is loaded, waited 215 ms for it (AMD's loader checks its DLLs' signatures).
    void Prepare(VkExtent2D upscale_size, bool hdr, bool depth_inverted);

    /// Records one evaluation into OutputImage() (RGBA16F at the upscale size, GENERAL layout).
    /// Returns false when the dispatch could not be prepared.
    bool Upscale(const Inputs& inputs);

    [[nodiscard]] VkImage OutputImage() const noexcept {
        return *output;
    }
    [[nodiscard]] VkImageView OutputView() const noexcept {
        return *output_view;
    }
    [[nodiscard]] VkSampler PointSampler() const noexcept {
        return *point_sampler;
    }
    /// "FSR 4.1.2" or the like, for the status bar.
    [[nodiscard]] const std::string& ProviderName() const noexcept {
        return provider_name;
    }

private:
    struct Impl;
    FfxUpscaler(const Device& device, Scheduler& scheduler, MemoryAllocator& memory_allocator);
    bool Recreate(VkExtent2D upscale_size, u32 flags);
    [[nodiscard]] u32 MaxRender(u32 output) const {
        return full_render ? output : (output * 3 + 3) / 4;
    }
    /// A render size over MaxRender was seen.
    bool full_render{};
    bool MakeContext(VkExtent2D upscale_size, u32 flags);

    const Device& device;
    Scheduler& scheduler;
    MemoryAllocator& memory_allocator;
    std::unique_ptr<Impl> impl;
    vk::Image output;
    vk::ImageView output_view;
    vk::Sampler point_sampler;
    VkExtent2D upscale_extent{};
    u32 context_flags{};
    bool output_fresh{};
    std::string provider_name{"FSR SDK"};
};

} // namespace Vulkan
