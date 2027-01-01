// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cfloat>
#include <cstdlib>
#include <future>
#include <string>
#include <vector>
#include <string_view>

#include "common/logging.h"
#include "video_core/renderer_vulkan/vk_ffx_upscaler.h"
#include "video_core/vulkan_common/nx2_vram_plan.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifndef _WINDOWS
#define _WINDOWS
#endif
#include "video_core/renderer_vulkan/ffx/api/include/ffx_api.h"
#include "video_core/renderer_vulkan/ffx/api/include/ffx_api_loader.h"
#include "video_core/renderer_vulkan/ffx/api/include/vk/ffx_api_vk.h"
#include "video_core/renderer_vulkan/ffx/upscalers/include/ffx_upscale.h"
#endif

namespace Vulkan {

#ifdef _WIN32

namespace {

void FfxMessage(uint32_t type, const wchar_t* message) {
    std::string text;
    for (const wchar_t* c = message; c && *c; ++c) {
        text.push_back(*c < 0x80 ? static_cast<char>(*c) : '?');
    }
    if (type == FFX_API_MESSAGE_TYPE_ERROR) {
        LOG_ERROR(Render_Vulkan, "AMD FSR SDK: {}", text);
    } else {
        LOG_WARNING(Render_Vulkan, "AMD FSR SDK: {}", text);
    }
}

FfxApiResource Resource(const FfxUpscaler::Image& image, VkImageUsageFlags usage, uint32_t state) {
    const VkImageCreateInfo create_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = image.format,
        .extent = {image.width, image.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    return ffxApiGetResourceVK(reinterpret_cast<void*>(image.image),
                               ffxApiGetImageResourceDescriptionVK(image.image, create_info, 0),
                               state);
}

} // Anonymous namespace

struct FfxUpscaler::Impl {
    HMODULE module{};
    ffxFunctions functions{};
    ffxContext context{};
    bool dispatch_failed{};
    std::future<bool> preparing; ///< Prepare: `context`, for the size and flags below.
    VkExtent2D prepared_size{};
    u32 prepared_flags{};
};

namespace {
u32 ContextFlags(bool hdr, bool depth_inverted, bool perceptual = false) {
    u32 flags = FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    if (hdr) {
        flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    }
    if (depth_inverted) {
        flags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    }
    if (perceptual) {
        flags |= FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
    }
    return flags;
}
} // Anonymous namespace

FfxUpscaler::FfxUpscaler(const Device& device_, Scheduler& scheduler_,
                         MemoryAllocator& memory_allocator_)
    : device{device_}, scheduler{scheduler_}, memory_allocator{memory_allocator_},
      impl{std::make_unique<Impl>()} {}

FfxUpscaler::~FfxUpscaler() {
    if (impl && impl->preparing.valid()) {
        impl->preparing.wait();
    }
    if (impl && impl->context) {
        scheduler.Finish();
        impl->functions.DestroyContext(&impl->context, nullptr);
    }
}

std::unique_ptr<FfxUpscaler> FfxUpscaler::Create(const Device& device, Scheduler& scheduler,
                                                 MemoryAllocator& memory_allocator) {
    // EDEN_NX2_FFX=0 keeps the built-in FSR 3.1.
    if (const char* value = std::getenv("EDEN_NX2_FFX"); value && std::string_view{value} == "0") {
        return nullptr;
    }
    HMODULE module = LoadLibraryW(L"amd_fidelityfx_loader_vk.dll");
    if (!module) {
        LOG_INFO(Render_Vulkan, "AMD FSR SDK: amd_fidelityfx_loader_vk.dll not found, using the "
                                "built-in FSR 3.1");
        return nullptr;
    }
    std::unique_ptr<FfxUpscaler> upscaler{new FfxUpscaler(device, scheduler, memory_allocator)};
    upscaler->impl->module = module;
    ffxLoadFunctions(&upscaler->impl->functions, module);
    const auto& f = upscaler->impl->functions;
    if (!f.CreateContext || !f.DestroyContext || !f.Query || !f.Dispatch) {
        LOG_ERROR(Render_Vulkan, "AMD FSR SDK: the loader lacks its entry points");
        return nullptr;
    }
    upscaler->point_sampler = device.GetLogical().CreateSampler(VkSamplerCreateInfo{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .mipLodBias = 0.0f,
        .anisotropyEnable = VK_FALSE,
        .maxAnisotropy = 1.0f,
        .compareEnable = VK_FALSE,
        .compareOp = VK_COMPARE_OP_NEVER,
        .minLod = 0.0f,
        .maxLod = 0.0f,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
        .unnormalizedCoordinates = VK_FALSE,
    });
    return upscaler;
}

bool FfxUpscaler::Available() {
    static const bool available = [] {
        if (const char* value = std::getenv("EDEN_NX2_FFX"); value && std::string_view{value} == "0") {
            return false;
        }
        return LoadLibraryW(L"amd_fidelityfx_loader_vk.dll") != nullptr;
    }();
    return available;
}

bool FfxUpscaler::Prefers31(const Device& device) {
    // EDEN_NX2_FFX=31 asks for FSR 3.1 on any card, =1 for the newest one the SDK offers.
    if (const char* value = std::getenv("EDEN_NX2_FFX"); value && *value) {
        return std::string_view{value} == "31";
    }
    // FSR 4 is for AMD's cards, and its context keeps ~680 MiB of video memory.
    const VkDriverId driver = device.GetDriverID();
    const bool amd = driver == VK_DRIVER_ID_AMD_PROPRIETARY ||
                     driver == VK_DRIVER_ID_AMD_OPEN_SOURCE || driver == VK_DRIVER_ID_MESA_RADV;
    return !amd || std::string_view{VramPlan::Get().name} == "small";
}

void FfxUpscaler::Prepare(VkExtent2D upscale_size, bool hdr, bool depth_inverted) {
    impl->prepared_size = upscale_size;
    impl->prepared_flags = ContextFlags(hdr, depth_inverted);
    impl->preparing = std::async(std::launch::async, [this] {
        return MakeContext(impl->prepared_size, impl->prepared_flags);
    });
}

bool FfxUpscaler::MakeContext(VkExtent2D upscale_size, u32 flags) {

    ffxCreateBackendVKDesc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backend.header.pNext = nullptr;
    backend.deviceContext.vkDevice = *device.GetLogical();
    backend.deviceContext.vkPhysicalDevice = device.GetPhysical();
    backend.deviceContext.vkDeviceProcAddr = device.GetDispatchLoader().vkGetDeviceProcAddr;

    ffxCreateContextDescUpscale desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    desc.header.pNext = &backend.header;
    desc.flags = flags;
    // v392: the games render at three quarters of the output at most (1080p for 1440p): sized for
    // the output itself, FSR 4 kept 680 MiB. A larger input makes the context again, at full size.
    desc.maxRenderSize = {(std::min)(upscale_size.width, MaxRender(upscale_size.width)),
                          (std::min)(upscale_size.height, MaxRender(upscale_size.height))};
    desc.maxUpscaleSize = {upscale_size.width, upscale_size.height};
    desc.fpMessage = FfxMessage;
    ffxOverrideVersion wanted{};
    if (Prefers31(device)) {
        u64 count = 0;
        ffxQueryDescGetVersions query{};
        query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        query.device = &backend.deviceContext;
        query.outputCount = &count;
        if (impl->functions.Query(nullptr, &query.header) == FFX_API_RETURN_OK && count != 0) {
            std::vector<uint64_t> ids(count);
            std::vector<const char*> names(count);
            query.versionIds = ids.data();
            query.versionNames = names.data();
            if (impl->functions.Query(nullptr, &query.header) == FFX_API_RETURN_OK) {
                for (size_t i = 0; i < count && wanted.versionId == 0; ++i) {
                    if (names[i] && std::string_view{names[i]}.starts_with("3.")) {
                        wanted.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
                        wanted.versionId = ids[i];
                        backend.header.pNext = &wanted.header;
                        LOG_INFO(Render_Vulkan, "AMD FSR SDK: version {} chosen for this card",
                                 names[i]);
                    }
                }
            }
        }
        if (wanted.versionId == 0) {
            LOG_WARNING(Render_Vulkan, "AMD FSR SDK: no FSR 3 among its {} versions", count);
        }
    }
    const ffxReturnCode_t created = impl->functions.CreateContext(&impl->context, &desc.header,
                                                                  nullptr);
    if (created != FFX_API_RETURN_OK || !impl->context) {
        LOG_ERROR(Render_Vulkan, "AMD FSR SDK: ffxCreateContext failed ({})", created);
        impl->context = nullptr;
        return false;
    }
    return true;
}

bool FfxUpscaler::Recreate(VkExtent2D upscale_size, u32 flags) {
    const bool prepared = impl->preparing.valid() && impl->preparing.get() &&
                          impl->prepared_size.width == upscale_size.width &&
                          impl->prepared_size.height == upscale_size.height &&
                          impl->prepared_flags == flags;
    if (!prepared) {
        if (impl->context) {
            scheduler.Finish(); // the old context's resources may still be in use
            impl->functions.DestroyContext(&impl->context, nullptr);
            impl->context = nullptr;
        }
        if (!MakeContext(upscale_size, flags)) {
            return false;
        }
    }
    ffxQueryGetProviderVersion version{};
    version.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (impl->functions.Query(&impl->context, &version.header) == FFX_API_RETURN_OK &&
        version.versionName) {
        LOG_INFO(Render_Vulkan, "AMD FSR SDK upscaler: {} ({}x{})", version.versionName,
                 upscale_size.width, upscale_size.height);
        // "4.1.2" -> "FSR 4.1"
        std::string name{version.versionName};
        if (const auto second_dot = name.find('.', name.find('.') + 1); second_dot != std::string::npos) {
            name.resize(second_dot);
        }
        provider_name = "FSR " + name;
    }
    output = memory_allocator.CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .extent = {upscale_size.width, upscale_size.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    output_view = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *output,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .components{},
        .subresourceRange{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    });
    upscale_extent = upscale_size;
    context_flags = flags;
    output_fresh = true;
    return true;
}

bool FfxUpscaler::Upscale(const Inputs& in) {
    if (impl->dispatch_failed) {
        return false;
    }
    const u32 flags = ContextFlags(in.hdr, in.depth_inverted, in.perceptual);
    // (While Prepare's thread runs, only it touches the context: Recreate waits for it.)
    if (impl->preparing.valid() || !impl->context || in.upscale_size.width != upscale_extent.width ||
        in.upscale_size.height != upscale_extent.height || flags != context_flags ||
        (!full_render && (in.render_size.width > MaxRender(in.upscale_size.width) ||
                          in.render_size.height > MaxRender(in.upscale_size.height)))) {
        if (in.render_size.width > MaxRender(in.upscale_size.width) ||
            in.render_size.height > MaxRender(in.upscale_size.height)) {
            if (impl->preparing.valid()) {
                impl->preparing.get(); // sized for a smaller input
            }
            full_render = true;
        }
        if (!Recreate(in.upscale_size, flags)) {
            impl->dispatch_failed = true;
            return false;
        }
    }
    const FfxUpscaler::Image output_image{*output, VK_FORMAT_R16G16B16A16_SFLOAT,
                                          upscale_extent.width, upscale_extent.height};
    ffxDispatchDescUpscale desc{};
    desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    desc.header.pNext = nullptr;
    // Everything the emulator hands over stays in the GENERAL layout.
    desc.color = Resource(in.color, VK_IMAGE_USAGE_SAMPLED_BIT, FFX_API_RESOURCE_STATE_COMMON);
    desc.depth = Resource(in.depth, VK_IMAGE_USAGE_SAMPLED_BIT, FFX_API_RESOURCE_STATE_COMMON);
    desc.motionVectors =
        Resource(in.motion_vectors, VK_IMAGE_USAGE_SAMPLED_BIT, FFX_API_RESOURCE_STATE_COMMON);
    desc.output = Resource(output_image, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                           FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    desc.jitterOffset = {in.jitter[0], in.jitter[1]};
    desc.motionVectorScale = {in.motion_vector_scale[0], in.motion_vector_scale[1]};
    desc.renderSize = {in.render_size.width, in.render_size.height};
    desc.upscaleSize = {in.upscale_size.width, in.upscale_size.height};
    desc.enableSharpening = in.sharpen;
    desc.sharpness = in.sharpness;
    desc.frameTimeDelta = in.frame_time_ms;
    desc.preExposure = 1.0f;
    desc.reset = in.reset;
    // Reversed infinite depth (Pokemon Z-A) or a standard one (Ocarina of Time).
    desc.cameraNear = in.depth_inverted ? 0.1f : 0.1f;
    desc.cameraFar = in.depth_inverted ? FLT_MAX : 10000.0f;
    desc.cameraFovAngleVertical = 0.7f;
    desc.viewSpaceToMetersFactor = 1.0f;
    desc.flags = 0;

    const bool fresh = output_fresh;
    output_fresh = false;
    const VkImage out = *output;
    Impl* const state = impl.get();
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([state, desc, fresh, out](vk::CommandBuffer cmdbuf) {
        // The inputs were just drawn by the game; FSR reads them from compute shaders.
        constexpr VkMemoryBarrier all{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, all);
        if (fresh) {
            cmdbuf.PipelineBarrier(
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                VkImageMemoryBarrier{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = 0,
                    .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = out,
                    .subresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                });
        }
        ffxDispatchDescUpscale dispatch = desc;
        dispatch.commandList = reinterpret_cast<void*>(*cmdbuf);
        const ffxReturnCode_t result =
            state->functions.Dispatch(&state->context, &dispatch.header);
        if (result != FFX_API_RETURN_OK && !state->dispatch_failed) {
            LOG_ERROR(Render_Vulkan, "AMD FSR SDK: ffxDispatch failed ({})", result);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, all);
    });
    return true;
}

#else

struct FfxUpscaler::Impl {};

FfxUpscaler::FfxUpscaler(const Device& device_, Scheduler& scheduler_,
                         MemoryAllocator& memory_allocator_)
    : device{device_}, scheduler{scheduler_}, memory_allocator{memory_allocator_} {}

FfxUpscaler::~FfxUpscaler() = default;

std::unique_ptr<FfxUpscaler> FfxUpscaler::Create(const Device&, Scheduler&, MemoryAllocator&) {
    return nullptr;
}

bool FfxUpscaler::Available() {
    return false;
}

bool FfxUpscaler::Prefers31(const Device&) {
    return false;
}

void FfxUpscaler::Prepare(VkExtent2D, bool, bool) {}

bool FfxUpscaler::Recreate(VkExtent2D, u32) {
    return false;
}

bool FfxUpscaler::Upscale(const Inputs&) {
    return false;
}

#endif

} // namespace Vulkan
