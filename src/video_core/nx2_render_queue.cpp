// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_core/nx2_render_queue.h"

#include <algorithm>
#include <string>
#include <fmt/format.h>
#include "common/logging.h"
#include "common/nx2_wait_address.h"
#include "common/thread.h"
#ifdef _WIN32
#include <windows.h>
#include "common/windows/cpu_layout.h"
#endif
#include "video_core/gpu_split.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/nx2_render_thread.h"

namespace VideoCommon::Nx2Render {

namespace {
thread_local bool t_render_thread = false;
}

RenderQueue& RenderQueue::Get() {
    static RenderQueue instance;
    return instance;
}

bool RenderQueue::OnRenderThread() {
    return t_render_thread;
}

bool Queueing() {
    return Mode() == 3 && !t_render_thread && GpuSplit::OnBackThread();
}

void RenderQueue::Start() {
    if (started) {
        return;
    }
    started = true;
    thread = std::jthread([this](std::stop_token stop) { Loop(stop); });
}

void RenderQueue::NoteForeignPost(const char* who) {
    if (GpuSplit::OnBackThread()) [[likely]] {
        // v214: count posts by caller (logged with the sync callers).
        for (auto& e : post_callers) {
            if (e.first == who) {
                ++e.second;
                return;
            }
        }
        post_callers.emplace_back(who, 1);
        return;
    }
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1) < 4) {
        LOG_ERROR(Render_Vulkan, "Render queue: post from a foreign thread");
#ifdef _WIN32
        Common::Windows::LogThreadStack(GetCurrentThreadId(), "foreign post");
#endif
    }
}

void RenderQueue::NoteSyncCaller(const char* who) {
    struct Entry {
        const char* who;
        u64 busy;
        u64 idle;
    };
    static std::vector<Entry> entries;
    static auto last = std::chrono::steady_clock::now();
    const bool idle = Idle();
    auto it = std::find_if(entries.begin(), entries.end(), [who](const Entry& e) { return e.who == who; });
    if (it == entries.end()) {
        entries.push_back({who, 0, 0});
        it = entries.end() - 1;
    }
    (idle ? it->idle : it->busy)++;
    const auto now = std::chrono::steady_clock::now();
    if (now - last > std::chrono::seconds{10}) {
        last = now;
        std::sort(entries.begin(), entries.end(),
                  [](const Entry& a, const Entry& b) { return a.busy + a.idle > b.busy + b.idle; });
        std::string text;
        for (size_t i = 0; i < std::min<size_t>(entries.size(), 10); ++i) {
            text += fmt::format(" {}={}/{}", entries[i].who, entries[i].busy, entries[i].idle);
        }
        LOG_INFO(Render_Vulkan, "Render sync callers (busy/idle, 10 s):{}; wait ms by site: {} {} {} {} {} {} {} {}",
                 text, wait_ns[0] / 1000000, wait_ns[1] / 1000000, wait_ns[2] / 1000000,
                 wait_ns[3] / 1000000, wait_ns[4] / 1000000, wait_ns[5] / 1000000,
                 wait_ns[6] / 1000000, wait_ns[7] / 1000000);
        std::sort(post_callers.begin(), post_callers.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string posts;
        for (size_t i = 0; i < std::min<size_t>(post_callers.size(), 12); ++i) {
            posts += fmt::format(" {}={}", post_callers[i].first, post_callers[i].second);
        }
        LOG_INFO(Render_Vulkan, "Render posts by caller (10 s):{}", posts);
        post_callers.clear();
        entries.clear();
        wait_ns = {};
    }
}

void RenderQueue::PostCbWords(void* mm, u64 address, const u32* words, u32 count) {
    if (OnRenderThread()) {
        static_cast<Tegra::MemoryManager*>(mm)->WriteWordsCached(address, words, count);
        return;
    }
    const u32 offset = static_cast<u32>(light_arena.size());
    light_arena.insert(light_arena.end(), words, words + count);
    light_ops.push_back({LightKind::CbWords, 0, count, address, mm, offset});
    if (light_ops.size() >= 512) {
        EmitLight();
    }
}

void RenderQueue::PostCbBlock(void* mm, u64 address, const u32* words, u32 count) {
    if (OnRenderThread()) {
        static_cast<Tegra::MemoryManager*>(mm)->WriteBlockCached(address, words, count * sizeof(u32));
        return;
    }
    const u32 offset = static_cast<u32>(light_arena.size());
    light_arena.insert(light_arena.end(), words, words + count);
    light_ops.push_back({LightKind::CbBlock, 0, count, address, mm, offset});
    if (light_ops.size() >= 512) {
        EmitLight();
    }
}

void RenderQueue::PostBindUniform(void* rasterizer, u32 stage, u32 index, u64 address, u32 size) {
    if (OnRenderThread()) {
        static_cast<VideoCore::RasterizerInterface*>(rasterizer)
            ->BindGraphicsUniformBuffer(stage, index, address, size);
        return;
    }
    light_ops.push_back({LightKind::BindUniform, static_cast<u8>(stage), size, address, rasterizer,
                         index});
    if (light_ops.size() >= 512) {
        EmitLight();
    }
}

void RenderQueue::EmitLight() {
    if (light_ops.empty()) {
        return;
    }
    // Moved into the job; the next ones start from fresh buffers (one allocation per draw or so).
    batch.push_back([ops = std::move(light_ops), arena = std::move(light_arena)] {
        RenderQueue::Get().current_job.store("light ops", std::memory_order_relaxed);
        for (const LightOp& op : ops) {
            switch (op.kind) {
            case LightKind::CbWords:
                static_cast<Tegra::MemoryManager*>(op.target)
                    ->WriteWordsCached(op.address, arena.data() + op.offset, op.count);
                break;
            case LightKind::CbBlock:
                static_cast<Tegra::MemoryManager*>(op.target)
                    ->WriteBlockCached(op.address, arena.data() + op.offset, op.count * sizeof(u32));
                break;
            case LightKind::BindUniform:
                static_cast<VideoCore::RasterizerInterface*>(op.target)
                    ->BindGraphicsUniformBuffer(op.stage, op.offset, op.address, op.count);
                break;
            }
        }
    });
    light_ops = {};
    light_arena = {};
    light_ops.reserve(64);
    light_arena.reserve(1024);
    if (batch.size() >= 16) {
        Flush();
    }
}

void RenderQueue::Flush() {
    if (OnRenderThread()) {
        return;
    }
    if (!light_ops.empty()) {
        EmitLight();
    }
    if (batch.empty()) {
        return;
    }
    Start();
    posted += batch.size();
    jobs += batch.size();
    {
        std::scoped_lock lock{mutex};
        batches.push_back(std::move(batch));
    }
    batch = {};
    batch.reserve(16);
    batch_signal.fetch_add(1, std::memory_order_seq_cst);
    if (sleeping.load(std::memory_order_seq_cst)) {
        Common::Nx2WaitAddress::NotifyAll(batch_signal);
    }
}

void RenderQueue::Drain(u32 site) {
    if (OnRenderThread()) {
        return;
    }
    Flush();
    ++drains;
    ++drain_sites[site & 7];
    std::chrono::steady_clock::time_point wait_start{};
    const bool waits = done.load(std::memory_order_acquire) < posted;
    const auto t0 = waits ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    for (u32 spins = 0; done.load(std::memory_order_acquire) < posted; ++spins) {
        if (spins < 4096) {
#if defined(__x86_64__) || defined(_M_X64)
            __builtin_ia32_pause();
#endif
            continue;
        }
        if (spins == 4096) {
            wait_start = std::chrono::steady_clock::now();
        }
        std::this_thread::yield();
        // v210: log a long wait every 5 s (no stack dump: suspending the render thread while it
        // held the heap or log lock froze the whole process).
        if ((spins & 1023) == 0) {
            const auto waited = std::chrono::steady_clock::now() - wait_start;
            if (waited > std::chrono::seconds{2}) {
                static auto last_log = std::chrono::steady_clock::time_point{};
                const auto now = std::chrono::steady_clock::now();
                if (now - last_log > std::chrono::seconds{5}) {
                    last_log = now;
                    LOG_ERROR(Render_Vulkan,
                              "Render queue drain stuck {} ms: posted {} done {}, site {}, render thread in: {}",
                              std::chrono::duration_cast<std::chrono::milliseconds>(waited).count(),
                              posted, done.load(), site, current_job.load());
                }
            }
        }
    }
    if (waits) {
        wait_ns[site & 7] += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();
    }
    pending_begin = 0;
    pending_end = 0;
}

void RenderQueue::Loop(std::stop_token stop) {
    Common::SetCurrentThreadName("GPURender");
    t_render_thread = true;
#ifdef _WIN32
    render_thread_id.store(static_cast<u32>(GetCurrentThreadId()));
#endif
    // The caches' "on the back" paths (GpuSplit::Run and the like) run inline here.
    GpuSplit::MarkRenderThreadAsBack();
    std::stop_callback wake{stop, [this] {
                                batch_signal.fetch_add(1, std::memory_order_seq_cst);
                                Common::Nx2WaitAddress::NotifyAll(batch_signal);
                            }};
    u64 last_log_jobs = 0;
    auto last_log = std::chrono::steady_clock::now();
    while (!stop.stop_requested()) {
        std::vector<std::function<void()>> work;
        {
            std::unique_lock lock{mutex};
            if (batches.empty()) {
                const u32 seen = batch_signal.load(std::memory_order_seq_cst);
                lock.unlock();
                // Spin before sleeping: batches come every few microseconds.
                bool ready = false;
                for (int i = 0; i < 4000 && !ready; ++i) {
#if defined(__x86_64__) || defined(_M_X64)
                    __builtin_ia32_pause();
#endif
                    ready = batch_signal.load(std::memory_order_acquire) != seen;
                }
                if (!ready) {
                    sleeping.store(true, std::memory_order_seq_cst);
                    if (!stop.stop_requested()) {
                        Common::Nx2WaitAddress::Wait(batch_signal, seen);
                    }
                    sleeping.store(false, std::memory_order_relaxed);
                }
                continue;
            }
            work = std::move(batches.front());
            batches.pop_front();
        }
        render_busy.store(true, std::memory_order_release);
        const auto work_start = std::chrono::steady_clock::now();
        for (auto& job : work) {
            job();
        }
        work_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now() - work_start)
                       .count();
        render_busy.store(false, std::memory_order_release);
        current_job.store("idle", std::memory_order_relaxed);
        done.fetch_add(work.size(), std::memory_order_release);
        const auto now = std::chrono::steady_clock::now();
        if (now - last_log > std::chrono::seconds{10}) {
            last_log = now;
            LOG_INFO(Render_Vulkan,
                     "Render thread (10 s): {} ms in jobs, {} jobs, {} drains (sync {} call {} read {} write {} "
                     "flushcaching {} channel {} compute {} inline {})",
                     work_ns / 1000000, jobs - last_log_jobs, drains, drain_sites[0], drain_sites[1], drain_sites[2],
                     drain_sites[3], drain_sites[4], drain_sites[5], drain_sites[6], drain_sites[7]);
            drain_sites = {};
            work_ns = 0;
            last_log_jobs = jobs;
            drains = 0;
        }
    }
}

} // namespace VideoCommon::Nx2Render
