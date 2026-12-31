// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include "common/thread.h"
#include "video_core/frame_tap.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_frame_reader.h"
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {
namespace {
[[nodiscard]] bool IsSrgb(VkFormat format) {
    return format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_R8G8B8A8_SRGB ||
           format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

[[nodiscard]] VkImageMemoryBarrier Barrier(VkImage image, VkAccessFlags from, VkAccessFlags to,
                                           VkImageLayout before, VkImageLayout after) {
    return {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = from,
        .dstAccessMask = to,
        .oldLayout = before,
        .newLayout = after,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
}
} // Anonymous namespace

FrameReader::FrameReader(MemoryAllocator& allocator_, Scheduler& scheduler_)
    : allocator{allocator_}, scheduler{scheduler_} {}

FrameReader::~FrameReader() {
    if (worker.joinable()) {
        worker.request_stop();
        changed.notify_all();
        worker.join();
    }
}

void FrameReader::Read(const Frame& frame, const Common::Rectangle<u32>& game) {
    const u32 limit = VideoCore::g_frame_tap.Height();
    if (limit == 0 || frame.width < 16 || frame.height < 16) [[likely]] {
        return;
    }
    // 60 a second at most, whatever the screen shows.
    const auto now = std::chrono::steady_clock::now();
    // `last` is when it was due rather than when it came: one a little early isn't left out.
    constexpr std::chrono::microseconds Between{16'667}, Early{5'000};
    if (now + Early < last + Between) {
        return;
    }
    Slot& slot = slots[next];
    {
        std::scoped_lock lock{mutex};
        if (slot.busy) {
            return;
        }
        slot.busy = true;
    }
    last = (std::max)(last + Between, now - Between);
    next = (next + 1) % slots.size();

    Common::Rectangle<u32> from{(std::min)(game.left, frame.width),
                                (std::min)(game.top, frame.height),
                                (std::min)(game.right, frame.width),
                                (std::min)(game.bottom, frame.height)};
    if (from.right < from.left + 16 || from.bottom < from.top + 16) {
        from = {0, 0, frame.width, frame.height};
    }
    const u32 from_wide = from.right - from.left, from_high = from.bottom - from.top;
    const u32 height = (std::min)(limit, from_high) & ~1u;
    const u32 width =
        static_cast<u32>(u64{from_wide} * height / from_high) & ~1u; // The codec wants pairs
    const VkFormat format =
        IsSrgb(frame.format) ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;
    if (slot.width != width || slot.height != height || slot.format != format) {
        // Free: its last work is over, the worker has waited for it.
        slot.image = CreateWrappedImage(allocator, {width, height}, format,
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        slot.buffer =
            CreateWrappedBuffer(allocator, u64{width} * height * 4, MemoryUsage::Download);
        slot.width = width;
        slot.height = height;
        slot.format = format;
    }

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([source = *frame.image, image = *slot.image, buffer = *slot.buffer,
                      left = static_cast<s32>(from.left), top = static_cast<s32>(from.top),
                      right = static_cast<s32>(from.right),
                      bottom = static_cast<s32>(from.bottom), width,
                      height](vk::CommandBuffer cmdbuf) {
        constexpr VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        const std::array before{
            Barrier(source, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL),
            Barrier(image, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, {}, {}, before);
        const VkImageBlit blit{
            .srcSubresource = layers,
            .srcOffsets = {{left, top, 0}, {right, bottom, 1}},
            .dstSubresource = layers,
            .dstOffsets = {{0, 0, 0}, {static_cast<s32>(width), static_cast<s32>(height), 1}},
        };
        cmdbuf.BlitImage(source, VK_IMAGE_LAYOUT_GENERAL, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, blit, VK_FILTER_LINEAR);
        const std::array between{
            Barrier(image, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               {}, {}, between);
        const std::array copy{VkBufferImageCopy{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = layers,
            .imageOffset = {},
            .imageExtent = {width, height, 1},
        }};
        cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, copy);
        const std::array after{VkMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT,
        }};
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                               after, {}, {});
    });
    {
        std::scoped_lock lock{mutex};
        slot.used_width = width;
        slot.used_height = height;
        slot.tick = scheduler.CurrentTick(); // Submitted right after this
        coming.push_back(&slot);
    }
    if (!worker.joinable()) {
        worker = std::jthread([this](std::stop_token stop) { Work(stop); });
    }
    changed.notify_one();
}

void FrameReader::Work(std::stop_token stop) {
    Common::SetCurrentThreadName("FrameReader");
    while (!stop.stop_requested()) {
        Slot* slot;
        {
            std::unique_lock lock{mutex};
            if (!changed.wait(lock, stop, [this] { return !coming.empty(); })) {
                return;
            }
            slot = coming.front();
            coming.pop_front();
        }
        while (!scheduler.IsSubmitted(slot->tick)) {
            if (stop.stop_requested()) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::microseconds{300});
        }
        while (!scheduler.GetMasterSemaphore().WaitFor(slot->tick, 5'000'000)) {
            if (stop.stop_requested()) {
                return;
            }
        }
        slot->buffer.Invalidate();
        VideoCore::g_frame_tap.Give(slot->buffer.Mapped(), slot->used_width, slot->used_height);
        std::scoped_lock lock{mutex};
        slot->busy = false;
    }
}

} // namespace Vulkan
