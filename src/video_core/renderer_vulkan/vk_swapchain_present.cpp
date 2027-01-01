// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>

#ifdef __ANDROID__
#include <android/api-level.h>
#endif

#include "common/card_state.h"
#include "common/logging.h"
#include "common/settings.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/vulkan_common/vk_enum_string_helper.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

namespace {
u64 g_present_ns{}, g_present_max{}; ///< Present thread only
}

VkResult Swapchain::AcquireNextImage(bool may_flush, bool renderer_paced) {
    if (is_outdated || !swapchain || images.empty()) {
        is_outdated = true;
        return VK_ERROR_OUT_OF_DATE_KHR;
    }

    // The acquire semaphore must have no wait pending: the submission that last waited on it must
    // have run. Only submissions of frames that are not renderer paced record one (for the others
    // the renderer tick below keeps the frames apart).
    if (const u64 tick = present_semaphore_ticks.Pending(frame_index); tick != 0) {
        u64 completed_tick{};
        if (const VkResult result = present_timeline.TryGetCounter(completed_tick);
            result != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "Read present timeline for slot {} failed: {}", frame_index,
                      string_VkResult(result));
            return result;
        }
        if (completed_tick < tick) {
            VkResult result;
            do {
                result = present_timeline.WaitResult(tick);
            } while (result == VK_TIMEOUT);
            if (result != VK_SUCCESS) {
                LOG_ERROR(Render_Vulkan, "Wait for present timeline tick {} in slot {} failed: {}",
                          tick, frame_index, string_VkResult(result));
                return result;
            }
        }
    }
    u32 acquired_index{};
    using Clock = std::chrono::steady_clock;
    // Not from the thread that records (no present thread): it has better to do.
    const vk::Fence* const fence =
        !may_flush && !acquire_fences.empty() ? &acquire_fences[frame_index] : nullptr;
    const auto acquire_begin = Clock::now();
    const VkResult result = device.GetLogical().AcquireNextImageKHR(
        *swapchain, (std::numeric_limits<u64>::max)(), *present_semaphores[frame_index],
        fence != nullptr ? **fence : VK_NULL_HANDLE, &acquired_index);
    const auto acquire_end = Clock::now();
    switch (result) {
    case VK_SUCCESS:
        break;
    case VK_SUBOPTIMAL_KHR:
        is_suboptimal = true;
        break;
    case VK_ERROR_OUT_OF_DATE_KHR:
        is_outdated = true;
        return result;
    default:
        return result;
    }

    if (fence != nullptr) {
        if (const VkResult waited = fence->Wait(); waited != VK_SUCCESS) {
            return waited;
        }
        if (const VkResult reset = fence->TryReset(); reset != VK_SUCCESS) {
            return reset;
        }
    }
    {
        // Present thread only: how long the display kept the images.
        static Clock::time_point report = Clock::now();
        static u64 count{}, acquire_ns{}, fence_ns{}, acquire_max{}, fence_max{};
        const auto now = Clock::now();
        const u64 acquired = static_cast<u64>((acquire_end - acquire_begin).count());
        const u64 waited = static_cast<u64>((now - acquire_end).count());
        ++count;
        acquire_ns += acquired;
        fence_ns += waited;
        acquire_max = (std::max)(acquire_max, acquired);
        fence_max = (std::max)(fence_max, waited);
        if (now - report > std::chrono::seconds{2}) {
            LOG_INFO(Render_Vulkan,
                     "Swapchain: {} images; acquire {:.2f} ms (max {:.1f}), its fence {:.2f} ms "
                     "(max {:.1f}), present {:.2f} ms (max {:.1f})",
                     count, acquire_ns / 1e6 / count, acquire_max / 1e6, fence_ns / 1e6 / count,
                     fence_max / 1e6, g_present_ns / 1e6 / count, g_present_max / 1e6);
            FollowClocks();
            report = now;
            count = acquire_ns = fence_ns = acquire_max = fence_max = 0;
            g_present_ns = g_present_max = 0;
        }
    }

    if (acquired_index >= resource_ticks.size()) {
        LOG_ERROR(Render_Vulkan, "Acquire returned image index {} for {} swapchain images",
                  acquired_index, resource_ticks.size());
        return VK_ERROR_UNKNOWN;
    }
    if (WaitsForRendererTick(renderer_paced, static_cast<bool>(present_timeline))) {
        const VkResult wait_result = WaitForRendererTick(resource_ticks[acquired_index], may_flush);
        if (wait_result != VK_SUCCESS) {
            return wait_result;
        }
        resource_ticks[acquired_index] = scheduler.CurrentTick();
    }
    image_index = acquired_index;
    return result;
}

void Swapchain::FollowClocks() {
    if (!device.IsNvLowLatency2Supported()) {
        return;
    }
    // EDEN_NX2_CARD_BOOST=1. Off: on an RTX 3060 Laptop the clock went from 1050 to 1700 MHz and the
    // power from 28 to 38 W, out of what the processor shares, for the same 58 frames a second. The
    // driver raises the clocks by itself where the card is what holds the game back.
    static const bool allowed = [] {
        const char* const value = std::getenv("EDEN_NX2_CARD_BOOST");
        return value != nullptr && value[0] == '1';
    }();
    const int asked = Common::card_boost.load(std::memory_order_relaxed);
    const bool wanted = asked >= 0 ? asked != 0 : allowed && !Common::OnBattery();
    if (wanted == clocks_hinted) {
        return;
    }
    const VkResult result = swapchain.HintHigherClocks(wanted);
    LOG_INFO(Render_Vulkan, "Graphics card: higher clocks {} ({})", wanted ? "asked for" : "let go",
             static_cast<int>(result));
    clocks_hinted = wanted;
}

VkResult Swapchain::WaitForRendererTick(u64 tick, bool may_flush) {
#ifdef __ANDROID__
    if (android_get_device_api_level() >= 30) {
        return scheduler.TryWait(tick, 0.0, may_flush);
    }
#endif
    double target_fps = 0.0;
    switch (Settings::values.frame_pacing_mode.GetValue()) {
    case Settings::FramePacingMode::Target_Auto:
        break;
    case Settings::FramePacingMode::Target_30:
        target_fps = 30.0;
        break;
    case Settings::FramePacingMode::Target_60:
        target_fps = 60.0;
        break;
    case Settings::FramePacingMode::Target_90:
        target_fps = 90.0;
        break;
    case Settings::FramePacingMode::Target_120:
        target_fps = 120.0;
        break;
    }
    return scheduler.TryWait(tick, target_fps, may_flush);
}

VkResult Swapchain::Present(VkSemaphore render_semaphore) {
    const auto present_queue{device.GetPresentQueue()};
    const VkPresentInfoKHR present_info{
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .pNext = nullptr,
        .waitSemaphoreCount = render_semaphore ? 1U : 0U,
        .pWaitSemaphores = &render_semaphore,
        .swapchainCount = 1,
        .pSwapchains = swapchain.address(),
        .pImageIndices = &image_index,
        .pResults = nullptr,
    };
    std::scoped_lock lock{device.HasSeparatePresentQueue() ? device.PresentQueueMutex()
                                                           : scheduler.submit_mutex};
    const auto present_begin = std::chrono::steady_clock::now();
    const VkResult result = present_queue.Present(present_info);
    const u64 present_took =
        static_cast<u64>((std::chrono::steady_clock::now() - present_begin).count());
    g_present_ns += present_took;
    g_present_max = (std::max)(g_present_max, present_took);
    switch (result) {
    case VK_SUCCESS:
        break;
    case VK_SUBOPTIMAL_KHR:
        LOG_DEBUG(Render_Vulkan, "Suboptimal swapchain");
        break;
    case VK_ERROR_OUT_OF_DATE_KHR:
        is_outdated = true;
        break;
    default:
        return result;
    }
    ++frame_index;
    if (frame_index >= image_count) {
        frame_index = 0;
    }
    return result;
}

} // namespace Vulkan
