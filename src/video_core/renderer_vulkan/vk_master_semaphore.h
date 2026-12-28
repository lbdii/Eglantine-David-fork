// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <queue>

#include "common/common_types.h"
#include "common/polyfill_thread.h"
#include "video_core/renderer_vulkan/vk_nx2_sync.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;

class MasterSemaphore {
    using Waitable = std::pair<u64, vk::Fence>;

public:
    explicit MasterSemaphore(const Device& device);
    ~MasterSemaphore();

    /// Returns the current logical tick.
    [[nodiscard]] u64 CurrentTick() const noexcept {
        return current_tick.load(std::memory_order_acquire);
    }

    /// Returns the last known GPU tick.
    [[nodiscard]] u64 KnownGpuTick() const noexcept {
        return gpu_tick.load(std::memory_order_acquire);
    }

    /// Returns true when a tick has been hit by the GPU.
    [[nodiscard]] bool IsFree(u64 tick) const noexcept {
        return KnownGpuTick() >= tick;
    }

    /// Advance to the logical tick and return the old one
    [[nodiscard]] u64 NextTick() noexcept {
        return current_tick.fetch_add(1, std::memory_order_release);
    }

    /// Refresh the known GPU tick
    void Refresh() { vk::Check(TryRefresh()); }
    [[nodiscard]] VkResult TryRefresh();

    /// Waits for a tick to be hit on the GPU
    void Wait(u64 tick) { vk::Check(TryWait(tick)); }

    /// Waits at most `timeout_ns`: whether the GPU is done with the tick.
    [[nodiscard]] bool WaitFor(u64 tick, u64 timeout_ns) {
        if (IsFree(tick)) {
            return true;
        }
        if (!semaphore) {
            Wait(tick);
            return true;
        }
        vk::Check(TryRefresh());
        if (IsFree(tick)) {
            return true;
        }
        if (timeout_ns != 0) {
            const VkResult result = semaphore.WaitResult(tick, timeout_ns);
            if (result != VK_SUCCESS && result != VK_TIMEOUT) {
                vk::Check(result);
            }
            vk::Check(TryRefresh());
        }
        return IsFree(tick);
    }
    [[nodiscard]] VkResult TryWait(u64 tick);

    Nx2Sync::ImportWarmup& HostImportWarmup() {
        return import_warmup;
    }

    /// Submits the device graphics queue, updating the tick as necessary
    /// Binds sparse memory on the graphics queue. The next submit waits for it on the host GPU, so
    /// the caller goes on at once (the binds of Mario Kart World's terrain textures took 30 to
    /// 150 ms, the wait for them on the CPU more than the binds). The caller holds the scheduler's
    /// submit mutex. EDEN_NX2_SPARSE_ASYNC=0: returns once they are bound.
    VkResult BindSparse(VkBindSparseInfo info);

    /// Waits on the CPU for every sparse bind so far, before memory they replaced is freed.
    void WaitSparse();

    VkResult SubmitQueue(vk::CommandBuffer& cmdbuf, vk::CommandBuffer& upload_cmdbuf,
                         VkSemaphore signal_semaphore, VkSemaphore wait_semaphore, u64 host_tick);

private:
    VkResult SubmitQueueTimeline(vk::CommandBuffer& cmdbuf, vk::CommandBuffer& upload_cmdbuf,
                                 VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                                 u64 host_tick);
    VkResult SubmitQueueFence(vk::CommandBuffer& cmdbuf, vk::CommandBuffer& upload_cmdbuf,
                              VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                              u64 host_tick);

    void WaitThread(std::stop_token token);

    [[nodiscard]] VkResult GetFreeFence(vk::Fence& fence);

private:
    Nx2Sync::ImportWarmup import_warmup;
    Nx2Sync::TimelineWaits timeline_waits;
    const Device& device;             ///< Device.
    vk::Semaphore semaphore;          ///< Timeline semaphore.
    vk::Semaphore sparse_semaphore;   ///< Timeline signalled by the sparse binds.
    std::atomic<u64> sparse_value{};  ///< Its value once the last bind is done (submit mutex).
    u64 sparse_waited{};              ///< The value the last submit waited for.
    std::atomic<u64> gpu_tick{0};     ///< Current known GPU tick.
    std::atomic<u64> current_tick{1}; ///< Current logical tick.
    std::mutex wait_mutex;
    std::mutex free_mutex;
    std::condition_variable_any wait_cv;
    std::condition_variable fence_cv;
    VkResult fence_failure{VK_SUCCESS};
    std::queue<Waitable> wait_queue;  ///< Queue for the fences to be waited on by the wait thread.
    std::deque<vk::Fence> free_queue; ///< Holds available fences for submission.
    std::jthread debug_thread;        ///< Debug thread to workaround validation layer bugs.
    std::jthread wait_thread;         ///< Helper thread that waits for submitted fences.
};

} // namespace Vulkan
