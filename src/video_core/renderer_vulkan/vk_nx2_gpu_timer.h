// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// EDEN_NX2_GPU_TIMER=1 (diagnostic): GPU time per draw / dispatch / clear, from bottom-of-pipe
// timestamps written before each of them in one frame out of 30. The time between two marks of
// the same submission goes to the command after the first mark (with the uploads and barriers it
// recorded). Every 10 s: GPU time per sampled frame by kind and the top programs.

#include <algorithm>
#include <array>
#include <cstdlib>
#include <mutex>
#include <string>
#include <map>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Nx2GpuTimer {
public:
    enum Kind : u32 { Draw = 0, Dispatch = 1, Clear = 2, End = 3, Other = 4, Count = 5 };

    static Nx2GpuTimer& Get() {
        static Nx2GpuTimer timer;
        return timer;
    }

    static bool Enabled() {
        static const bool enabled = [] {
            const char* value = std::getenv("EDEN_NX2_GPU_TIMER");
            return value && value[0] == '1';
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
            .queryCount = CAPACITY,
            .pipelineStatistics = 0,
        });
        device_.GetLogical().ResetQueryPool(*pool, 0, CAPACITY);
        LOG_INFO(Render_Vulkan, "GPU timer on (period {} ns)", period_ns);
    }

    /// Before a command is recorded (or before a submission ends, kind End).
    template <typename SchedulerT>
    void Mark(SchedulerT& scheduler, Kind kind, u64 key) {
        if (!sampling) {
            return;
        }
        std::scoped_lock lock{mutex};
        if (!sampling || used >= CAPACITY) {
            return;
        }
        const u32 index = used++;
        labels[index] = Label{kind, key, scheduler.CurrentTick()};
        const VkQueryPool handle = *pool;
        scheduler.Record([handle, index](vk::CommandBuffer cmdbuf) {
            cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, handle, index);
        });
    }

    /// Once per frame on the thread that records (TickFrame).
    void TickFrame() {
        if (!pool) {
            return;
        }
        ++frame;
        std::scoped_lock lock{mutex};
        if (sampling) {
            sampling = false;
            collect_at = frame + 8;
            return;
        }
        if (collect_at != 0 && frame >= collect_at) {
            Collect();
            collect_at = 0;
            device->GetLogical().ResetQueryPool(*pool, 0, CAPACITY);
            used = 0;
        }
        if (collect_at == 0 && frame % 12 == 0) {
            sampling = true;
        }
    }

private:
    static constexpr u32 CAPACITY = 16384;
    struct Label {
        Kind kind;
        u64 key;
        u64 tick;
    };

    void Collect() {
        if (used < 2) {
            return;
        }
        std::vector<u64> data(size_t{used} * 2);
        const VkResult result = device->GetLogical().GetQueryResults(
            *pool, 0, used, data.size() * sizeof(u64), data.data(), sizeof(u64) * 2,
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (result != VK_SUCCESS && result != VK_NOT_READY) {
            return;
        }
        double frame_ns = 0;
        std::array<double, Count> by_kind{};
        u64 submissions = 0;
        u64 first = 0, last = 0;
        // v278: the longest command and the longest gap between two submissions.
        double long_ns = 0, gap_ns = 0;
        u32 long_index = 0;
        for (u32 i = 0; i + 1 < used; ++i) {
            if (!data[i * 2 + 1] || !data[(i + 1) * 2 + 1]) {
                continue;
            }
            const u64 a = data[i * 2], b = data[(i + 1) * 2];
            if (first == 0 || a < first) first = a;
            if (b > last) last = b;
            if (labels[i].tick != labels[i + 1].tick) {
                ++submissions;
                if (b > a) {
                    gap_ns = (std::max)(gap_ns, static_cast<double>(b - a) * period_ns);
                }
                continue;
            }
            if (b < a) {
                continue;
            }
            const double ns = static_cast<double>(b - a) * period_ns;
            frame_ns += ns;
            if (ns > long_ns) {
                long_ns = ns;
                long_index = i;
            }
            by_kind[labels[i].kind] += ns;
            auto& entry = totals[{static_cast<u32>(labels[i].kind), labels[i].key}];
            entry.first += ns;
            entry.second += 1;
        }
        LOG_INFO(Render_Vulkan,
                 "GPU frame: busy {:.2f} ms of {:.2f} ms, {} submissions (longest gap {:.2f} ms), "
                 "draws {:.2f} dispatches {:.2f} other {:.2f}; longest kind {} {:#x} {:.2f} ms",
                 frame_ns / 1e6, last > first ? (last - first) * period_ns / 1e6 : 0.0, submissions,
                 gap_ns / 1e6, by_kind[Draw] / 1e6, by_kind[Dispatch] / 1e6,
                 (by_kind[Clear] + by_kind[End] + by_kind[Other]) / 1e6,
                 static_cast<u32>(labels[long_index].kind), labels[long_index].key, long_ns / 1e6);
        ++samples;
        sum_busy += frame_ns;
        sum_span += last > first ? static_cast<double>(last - first) * period_ns : 0.0;
        sum_submissions += submissions;
        sum_marks += used;
        for (size_t k = 0; k < Count; ++k) {
            sum_kind[k] += by_kind[k];
        }
        if (samples < 10) {
            return;
        }
        static constexpr std::array<const char*, Count> names{"draw", "dispatch", "clear", "end",
                                                              "other"};
        std::string kinds;
        for (size_t k = 0; k < Count; ++k) {
            kinds += fmt::format(" {} {:.2f}", names[k], sum_kind[k] / samples / 1e6);
        }
        std::vector<std::pair<std::pair<u32, u64>, std::pair<double, u64>>> top(totals.begin(),
                                                                          totals.end());
        std::sort(top.begin(), top.end(),
                  [](auto& x, auto& y) { return x.second.first > y.second.first; });
        std::string top_text;
        for (size_t i = 0; i < top.size() && i < 16; ++i) {
            top_text += fmt::format(" | {} {:#x}: {:.2f} ms x{:.1f}",
                                    names[std::min<u32>(top[i].first.first, Count - 1)],
                                    top[i].first.second,
                                    top[i].second.first / samples / 1e6,
                                    static_cast<double>(top[i].second.second) / samples);
        }
        LOG_INFO(Render_Vulkan,
                 "GPU timer ({} frames): busy {:.2f} ms of a {:.2f} ms span, {:.1f} submissions, "
                 "{:.0f} marks; by kind:{}{}",
                 samples, sum_busy / samples / 1e6, sum_span / samples / 1e6,
                 static_cast<double>(sum_submissions) / samples,
                 static_cast<double>(sum_marks) / samples, kinds, top_text);
        samples = 0;
        sum_busy = sum_span = 0;
        sum_submissions = sum_marks = 0;
        sum_kind = {};
        totals.clear();
    }

    const Device* device{};
    vk::QueryPool pool;
    float period_ns{1.0f};
    std::mutex mutex;
    bool sampling{};
    u32 used{};
    u64 frame{};
    u64 collect_at{};
    std::array<Label, CAPACITY> labels{};
    std::map<std::pair<u32, u64>, std::pair<double, u64>> totals;
    u64 samples{};
    double sum_busy{}, sum_span{};
    u64 sum_submissions{}, sum_marks{};
    std::array<double, Count> sum_kind{};
};

} // namespace Vulkan
