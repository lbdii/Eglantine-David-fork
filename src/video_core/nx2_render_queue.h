// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// v181 (EDEN_NX2_RENDER_THREAD=3): the GPU back thread posts its rasterizer calls (with the state
// changes since the previous one) to "GPURender", in order, and goes on with the next commands.
// Calls that return something or touch guest memory the back reads drain the queue first.

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon::Nx2Render {

class RenderQueue {
public:
    static RenderQueue& Get();

    /// GPU back thread: queues `job`; batches go out every few jobs.
    void Post(std::function<void()>&& job, const char* who = __builtin_FUNCTION()) {
        // v204: a job that posts (caches marked "on the back" run on the render thread too)
        // runs in place, already in order; touching the back's batch from here raced.
        if (OnRenderThread()) {
            job();
            return;
        }
        NoteForeignPost(who);
        if (!light_ops.empty()) {
            EmitLight();
        }
        batch.push_back(std::move(job));
        if (batch.size() >= 16) {
            Flush();
        }
    }
    /// GPU back thread: hands the jobs gathered so far to the render thread.
    void Flush();
    /// v204: logs (once) a post from a thread that is neither the back nor the render thread.
    void NoteForeignPost(const char* who);
    /// v207: counts the proxy calls that drain (back only), split busy (a real wait) / idle.
    void NoteSyncCaller(const char* who);
    std::array<u64, 8> wait_ns{};
    std::vector<std::pair<const char*, u64>> post_callers;
    /// GPU back thread: returns once every job posted so far ran. `site` counts why (log).
    void Drain(u32 site = 0);
    std::array<u64, 8> drain_sites{};
    /// Whether every posted job ran (the back's view).
    [[nodiscard]] bool Idle() const {
        return batch.empty() && light_ops.empty() && done.load(std::memory_order_acquire) == posted;
    }
    [[nodiscard]] static bool OnRenderThread();

    /// Bounds of guest (GPU virtual) memory written by queued jobs not yet run, for the back's
    /// reads (MemoryManager): a read inside drains first.
    void NotePendingWrite(u64 begin, u64 end) {
        pending_begin = pending_begin == 0 ? begin : std::min(pending_begin, begin);
        pending_end = std::max(pending_end, end);
    }
    /// v215: small ordered operations kept in one arena and run as one job ahead of the next
    /// posted job (they were ~550k std::function jobs/s: constant buffer writes and uniform
    /// buffer binds). GPU back thread only; the render thread runs them in place.
    enum class LightKind : u8 { CbWords, CbBlock, BindUniform };
    void PostCbWords(void* memory_manager, u64 address, const u32* words, u32 count);
    void PostCbBlock(void* memory_manager, u64 address, const u32* words, u32 count);
    void PostBindUniform(void* rasterizer, u32 stage, u32 index, u64 address, u32 size);
    [[nodiscard]] bool MayOverlapPending(u64 begin, u64 end) const {
        return pending_end != 0 && begin < pending_end && end > pending_begin;
    }

    u64 drains{};
    /// What the render thread runs now (hang diagnosis) and why the back last drained.
    std::atomic<const char*> current_job{""};
    const char* drain_reason{""};
    std::atomic<u32> render_thread_id{};
    /// The render thread runs a batch (for the owner check of other threads).
    std::atomic<bool> render_busy{};
    u64 jobs{};
    u64 work_ns{};

private:
    struct LightOp {
        LightKind kind;
        u8 stage;
        u32 count;
        u64 address;
        void* target;
        u32 offset;
    };
    void EmitLight();
    std::vector<LightOp> light_ops;
    std::vector<u32> light_arena;

    void Start();
    void Loop(std::stop_token stop);

    std::vector<std::function<void()>> batch;
    std::mutex mutex;
    /// v265: counts Flush calls, for the render thread's native wait (common/nx2_wait_address.h).
    alignas(64) std::atomic<u32> batch_signal{};
    std::atomic<bool> sleeping{};
    std::deque<std::vector<std::function<void()>>> batches;
    u64 posted{};
    alignas(64) std::atomic<u64> done{};
    u64 pending_begin{};
    u64 pending_end{};
    bool started{};
    std::jthread thread;
};

/// Mode 3 and on the GPU back thread: rasterizer calls and constant buffer writes go to the queue.
[[nodiscard]] bool Queueing();

} // namespace VideoCommon::Nx2Render
