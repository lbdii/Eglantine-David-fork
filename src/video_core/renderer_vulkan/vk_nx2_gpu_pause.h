// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>

#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/vulkan_common/nx2_gpu_events.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// v283, EDEN_NX2_GPU_PAUSE=1 (diagnostic): the GPU stopped between two submissions although the
/// second had been submitted long before. Every submission's start and end on the GPU, beside the
/// time it was submitted; each pause over EDEN_NX2_GPU_PAUSE_MS (default 5) is logged with what was
/// asked from the driver in between.
class Nx2GpuPause {
public:
    static constexpr Nx2GpuEvents& events = g_nx2_gpu_events;

    static Nx2GpuPause& Get() {
        static Nx2GpuPause instance;
        return instance;
    }
    static bool Enabled() {
        static const bool enabled = [] {
            const char* const value = std::getenv("EDEN_NX2_GPU_PAUSE");
            return value != nullptr && value[0] == '1';
        }();
        return enabled;
    }

    void Init(const Device& device_) {
        if (!Enabled() || pool || !device_.IsHostQueryResetSupported()) {
            return;
        }
        device = &device_;
        period_ns = device_.GetTimestampPeriod();
        pool = device_.GetLogical().CreateQueryPool(VkQueryPoolCreateInfo{
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = Slots * 3,
            .pipelineStatistics = 0,
        });
        device_.GetLogical().ResetQueryPool(*pool, 0, Slots * 3);
    }

    // All on the thread that submits.

    void Begin(vk::CommandBuffer& cmdbuf) {
        if (pool) {
            cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, *pool, Slot(next) * 3 + 1);
        }
    }
    void BeginUpload(vk::CommandBuffer& cmdbuf) {
        if (pool) {
            cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, *pool, Slot(next) * 3);
            upload = true;
        }
    }
    void End(vk::CommandBuffer& cmdbuf) {
        if (pool) {
            cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *pool, Slot(next) * 3 + 2);
        }
    }

    void NoteLock(std::chrono::steady_clock::time_point begin,
                  std::chrono::steady_clock::time_point locked) {
        lock_ns = (locked - begin).count();
    }

    template <typename IsFree>
    void Submitted(u64 tick, std::chrono::steady_clock::time_point begin, IsFree&& is_free) {
        if (!pool) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        Entry& entry = entries[Slot(next)];
        entry = {
            .tick = tick,
            .submit_ns = begin.time_since_epoch().count(),
            .call_ns = (now - begin).count(),
            .upload = upload,
            .alloc_bytes = events.alloc_bytes.load(std::memory_order_relaxed),
            .allocs = events.allocs.load(std::memory_order_relaxed),
            .frees = events.frees.load(std::memory_order_relaxed),
            .sparse = events.sparse.load(std::memory_order_relaxed),
            .presents = events.presents.load(std::memory_order_relaxed),
        };
        upload = false;
        slowest_call = (std::max)(slowest_call, entry.call_ns);
        slow_calls += entry.call_ns > 4'000'000;
        if (entry.call_ns > 4'000'000 && calls_logged < 300) {
            ++calls_logged;
            LOG_INFO(Render_Vulkan, "Slow submit: {:.1f} ms, {:.1f} of them for the lock ({} presents)",
                     entry.call_ns / 1e6, lock_ns / 1e6, entry.presents);
        }
        ++next;
        while (oldest + 1 < next && is_free(entries[Slot(oldest)].tick)) {
            Read(entries[Slot(oldest)]);
            ++oldest;
        }
        if (now - report > std::chrono::seconds{5}) {
            if (pauses != 0 || slow_calls != 0) {
                LOG_INFO(Render_Vulkan,
                         "GPU pauses ({:.1f} s): {} over {} ms with work waiting, {:.0f} ms in all; "
                         "{} submit calls over 4 ms, slowest {:.1f} ms",
                         std::chrono::duration<double>(now - report).count(), pauses,
                         limit_ns / 1'000'000, paused_ns / 1e6, slow_calls, slowest_call / 1e6);
            }
            report = now;
            pauses = 0;
            paused_ns = slowest_call = 0;
            slow_calls = 0;
        }
    }

private:
    static constexpr u32 Slots = 4096;
    struct Entry {
        u64 tick{};
        s64 submit_ns{};
        s64 call_ns{};
        bool upload{};
        u64 alloc_bytes{}, allocs{}, frees{}, sparse{}, presents{};
    };
    static u32 Slot(u64 number) {
        return static_cast<u32>(number % Slots);
    }

    void Read(const Entry& entry) {
        const u32 first = Slot(oldest) * 3 + (entry.upload ? 0 : 1);
        const u32 count = entry.upload ? 3 : 2;
        std::array<u64, 6> data{};
        const VkResult result = device->GetLogical().GetQueryResults(
            *pool, first, count, data.size() * sizeof(u64), data.data(), sizeof(u64) * 2,
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        const bool ready = (result == VK_SUCCESS || result == VK_NOT_READY) && data[1] != 0 &&
                           data[(count - 1) * 2 + 1] != 0;
        device->GetLogical().ResetQueryPool(*pool, Slot(oldest) * 3, 3);
        if (!ready) {
            last_end = 0;
            last = entry;
            return;
        }
        const s64 begin = static_cast<s64>(static_cast<double>(data[0]) * period_ns);
        const s64 end = static_cast<s64>(static_cast<double>(data[(count - 1) * 2]) * period_ns);
        // The clocks' offset: the shortest time a submission took to start. It drifts slowly.
        offset = offset == 0 ? begin - entry.submit_ns
                             : (std::min)(offset + 200, begin - entry.submit_ns);
        const s64 waited = begin - offset - entry.submit_ns;
        if (last_end != 0) {
            const s64 pause = (std::min)(begin - last_end, waited);
            if (pause > limit_ns) {
                ++pauses;
                paused_ns += pause;
                if (logged < 400) {
                    ++logged;
                    LOG_INFO(Render_Vulkan,
                             "GPU pause {:.1f} ms before tick {} (submitted {:.1f} ms before it "
                             "started, call {:.2f} ms, uploads {}): since the last one {} "
                             "allocations {} MiB, {} frees, {} sparse binds, {} presents; the one "
                             "before ran {:.1f} ms, this one {:.1f} ms",
                             pause / 1e6, entry.tick, waited / 1e6, entry.call_ns / 1e6, entry.upload,
                             entry.allocs - last.allocs, (entry.alloc_bytes - last.alloc_bytes) >> 20,
                             entry.frees - last.frees, entry.sparse - last.sparse,
                             entry.presents - last.presents, (last_end - last_begin) / 1e6,
                             (end - begin) / 1e6);
                }
            }
        }
        last_begin = begin;
        last_end = end;
        last = entry;
    }

    const s64 limit_ns = [] {
        const char* const value = std::getenv("EDEN_NX2_GPU_PAUSE_MS");
        return (value != nullptr ? std::strtoll(value, nullptr, 10) : 5LL) * 1'000'000;
    }();
    const Device* device{};
    vk::QueryPool pool;
    float period_ns{1.0f};
    std::array<Entry, Slots> entries{};
    u64 next{}, oldest{};
    bool upload{};
    Entry last{};
    s64 last_begin{}, last_end{}, offset{};
    u64 pauses{}, logged{};
    s64 paused_ns{}, slowest_call{}, lock_ns{};
    u64 slow_calls{}, calls_logged{};
    std::chrono::steady_clock::time_point report = std::chrono::steady_clock::now();
};

} // namespace Vulkan
