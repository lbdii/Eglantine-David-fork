// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>

#include "common/parallel_slices.h"
#include "common/thread_worker.h"

namespace Common {
namespace {
// v369: arriving in an area, Ocarina of Time's new textures were copied out of guest memory by the
// GPU back thread alone (42% of a 783 ms frame), while most other cores waited for it.
// A processor with few threads has none to spare: the game's own four are running.
const size_t NumHelpers = std::thread::hardware_concurrency() >= 12  ? 5
                          : std::thread::hardware_concurrency() >= 8 ? 3
                                                                     : 1;

struct Job {
    size_t count;
    const std::function<void(size_t)>* task; ///< Only used by a thread that took a slice.
    std::atomic<size_t> next{0};
    std::atomic<size_t> done{0};

    void Run() {
        size_t finished = 0;
        for (size_t index; (index = next.fetch_add(1, std::memory_order_relaxed)) < count;) {
            (*task)(index);
            ++finished;
        }
        if (finished != 0 &&
            done.fetch_add(finished, std::memory_order_acq_rel) + finished == count) {
            done.notify_all();
        }
    }
};

thread_local bool inside{};
std::mutex helpers_mutex;

ThreadWorker& Helpers() {
    // Never destroyed: a caller may still be running while the process exits.
    static ThreadWorker* const helpers = new ThreadWorker(NumHelpers, "ParallelCopy");
    return *helpers;
}
} // Anonymous namespace

void ParallelSlices(size_t count, const std::function<void(size_t)>& task) {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_PARALLEL_COPY");
        return value == nullptr || value[0] != '0';
    }();
    std::unique_lock lock{helpers_mutex, std::defer_lock};
    if (!enabled || count < 2 || inside || !lock.try_lock()) {
        for (size_t index = 0; index < count; ++index) {
            task(index);
        }
        return;
    }
    // Shared: a helper that wakes up late finds no slice left and only touches the counters.
    const auto job = std::make_shared<Job>();
    job->count = count;
    job->task = &task;
    const size_t helpers = (std::min)(NumHelpers, count - 1);
    for (size_t index = 0; index < helpers; ++index) {
        Helpers().QueueWork([job] {
            inside = true;
            job->Run();
            inside = false;
        });
    }
    inside = true;
    job->Run();
    inside = false;
    for (size_t done; (done = job->done.load(std::memory_order_acquire)) != count;) {
        job->done.wait(done, std::memory_order_acquire);
    }
}

} // namespace Common
