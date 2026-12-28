// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EDEN_NX2_RENDER_THREAD (default 0): the GPU back thread hands its draws to a render thread,
// "GPURender". Step 1 of splitting the back (draw preparation is ~57% of its busy time):
// 1 = every draw runs on the render thread while the back waits for it (no overlap yet; it checks
// that draws run correctly away from the back and prices the hand-over).

#include <atomic>
#include <cstdlib>
#include <thread>

#include "common/common_types.h"
#include "common/thread.h"

namespace VideoCommon::Nx2Render {

[[nodiscard]] inline int Mode() {
    static const int value = [] {
        const char* env = std::getenv("EDEN_NX2_RENDER_THREAD");
        return env != nullptr ? std::atoi(env) : 0;
    }();
    return value;
}

class RenderThread {
public:
    using Job = void (*)(void*);

    static RenderThread& Get() {
        static RenderThread instance;
        return instance;
    }

    /// Runs `fn` on the render thread and returns once it finished (step 1).
    template <typename F>
    void RunSync(F&& fn) {
        Start();
        struct Thunk {
            static void Call(void* p) {
                (*static_cast<F*>(p))();
            }
        };
        job_arg = &fn;
        job.store(&Thunk::Call, std::memory_order_release);
        const u64 target = posted.fetch_add(1, std::memory_order_acq_rel) + 1;
        posted.notify_one();
        for (u32 spins = 0; done.load(std::memory_order_acquire) < target; ++spins) {
            if (spins < 2048) {
                Pause();
            } else {
                const u64 seen = done.load(std::memory_order_acquire);
                if (seen < target) {
                    done.wait(seen, std::memory_order_acquire);
                }
            }
        }
    }

private:
    static void Pause() {
#if defined(__x86_64__) || defined(_M_X64)
        __builtin_ia32_pause();
#else
        std::this_thread::yield();
#endif
    }

    void Start();

    void Loop(std::stop_token stop);

    std::atomic<Job> job{};
    void* job_arg{};
    alignas(64) std::atomic<u64> posted{};
    alignas(64) std::atomic<u64> done{};
    std::atomic<bool> started{};
    std::jthread thread;
};

} // namespace VideoCommon::Nx2Render
