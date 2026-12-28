// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "common/deferred_work.h"
#include "common/game_ids.h"
#include "common/settings.h"
#include "common/logging.h"
#include "common/thread.h"

namespace Common::DeferredWork {
namespace {

using Clock = std::chrono::steady_clock;

struct Pool {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable idle;
    std::deque<std::function<void()>> tasks;
    /// Tasks queued and not finished. Read without the lock by Wait: most submits have none.
    std::atomic<size_t> pending{};
    std::vector<std::thread> threads;

    u64 done{};
    Clock::duration waited{}, longest{};
    Clock::time_point logged{Clock::now()};

    Pool() {
        size_t count = std::clamp<size_t>(std::thread::hardware_concurrency() / 4, 2, 4);
        if (const char* const value = std::getenv("EDEN_NX2_COPY_THREADS")) {
            count = std::clamp<size_t>(std::strtoull(value, nullptr, 10), 1, 16);
        }
        for (size_t i = 0; i < count; ++i) {
            threads.emplace_back([this] {
                SetCurrentThreadName("DeferredCopy");
                std::unique_lock lock{mutex};
                for (;;) {
                    wake.wait(lock, [this] { return !tasks.empty(); });
                    RunOne(lock);
                }
            });
        }
    }

    void RunOne(std::unique_lock<std::mutex>& lock) {
        const auto task = std::move(tasks.front());
        tasks.pop_front();
        lock.unlock();
        task();
        lock.lock();
        ++done;
        if (pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            idle.notify_all();
        }
    }
};

Pool& GetPool() {
    // Never destroyed: a thread may still run while the process exits.
    static Pool* const pool = new Pool;
    return *pool;
}
std::atomic<Pool*> used{};
std::atomic<s64> last_queued{}; ///< Clock ticks

} // Anonymous namespace

bool Enabled() {
    static const int forced = [] {
        const char* const value = std::getenv("EDEN_NX2_DEFER_UPLOADS");
        return value == nullptr ? -1 : value[0] != '0' ? 1 : 0;
    }();
    // Off for Ocarina of Time: about one load in two came up with wrong ambient colours (white,
    // purple or cyan), none in 11 without. The cause is not known yet.
    return forced >= 0 ? forced == 1
                       : Settings::GetCurrentProgramID() != GameIds::OcarinaOfTimeProgramId;
}

void Queue(std::function<void()> task) {
    Pool& pool = GetPool();
    used.store(&pool, std::memory_order_release);
    last_queued.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    {
        std::scoped_lock lock{pool.mutex};
        pool.tasks.push_back(std::move(task));
        pool.pending.fetch_add(1, std::memory_order_acq_rel);
    }
    pool.wake.notify_one();
}

namespace {
/// EDEN_NX2_COPY_PROBE=1: where copies spend their time. One byte of every page of the source is
/// read first, then one of every page of the destination written, then the copy done.
void ProbePieces(const std::vector<Piece>& pieces, u8* to) {
    static std::mutex mutex;
    static u64 bytes{}, source_ns{}, target_ns{}, copy_ns{};
    static Clock::time_point logged{Clock::now()};
    size_t size = 0;
    const auto t0 = Clock::now();
    for (const Piece& piece : pieces) {
        for (size_t at = 0; piece.data != nullptr && at < piece.size; at += 4096) {
            static_cast<void>(*static_cast<const volatile u8*>(piece.data + at));
        }
        size += piece.size;
    }
    const auto t1 = Clock::now();
    for (size_t at = 0; at < size; at += 4096) {
        *static_cast<volatile u8*>(to + at) = 0;
    }
    const auto t2 = Clock::now();
    for (u8* out = to; const Piece& piece : pieces) {
        if (piece.data != nullptr) {
            std::memcpy(out, piece.data, piece.size);
        }
        out += piece.size;
    }
    const auto t3 = Clock::now();
    const auto ns = [](auto d) {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
    };
    std::scoped_lock lock{mutex};
    bytes += size;
    source_ns += ns(t1 - t0);
    target_ns += ns(t2 - t1);
    copy_ns += ns(t3 - t2);
    if (t3 - logged > std::chrono::milliseconds{200} && bytes > (u64{16} << 20)) {
        LOG_INFO(Common, "Copy probe: {} MiB; first touch of the source {:.1f} ms, of the target "
                 "{:.1f} ms, copy {:.1f} ms (all threads together)",
                 bytes >> 20, source_ns / 1e6, target_ns / 1e6, copy_ns / 1e6);
        bytes = source_ns = target_ns = copy_ns = 0;
        logged = t3;
    }
}
} // Anonymous namespace

void Gather(const std::vector<Piece>& pieces, u8* to) {
    static const bool probe = std::getenv("EDEN_NX2_COPY_PROBE") != nullptr;
    if (probe) {
        ProbePieces(pieces, to);
    }
    for (const Piece& piece : pieces) {
        if (piece.data != nullptr) {
            std::memcpy(to, piece.data, piece.size);
        } else {
            std::memset(to, 0, piece.size);
        }
        to += piece.size;
    }
}

void QueueGather(const std::vector<Piece>& pieces, u8* to, std::function<void()> before) {
    constexpr size_t SliceSize = 1024 * 1024;
    std::vector<Piece> slice;
    size_t size = 0;
    const auto queue = [&] {
        if (size != 0) {
            Queue([slice = std::exchange(slice, {}), to, before] {
                if (before) {
                    before();
                }
                Gather(slice, to);
            });
            to += std::exchange(size, 0);
        }
    };
    for (Piece piece : pieces) {
        while (piece.size != 0) {
            const size_t part = std::min(piece.size, SliceSize - size);
            slice.push_back({piece.data, part});
            size += part;
            piece.size -= part;
            piece.data = piece.data != nullptr ? piece.data + part : nullptr;
            if (size == SliceSize) {
                queue();
            }
        }
    }
    queue();
}

bool Loaded() {
    const Pool* const pool = used.load(std::memory_order_acquire);
    return pool != nullptr && pool->pending.load(std::memory_order_relaxed) >= 8;
}

bool Active() {
    const Clock::duration since{Clock::now().time_since_epoch().count() -
                                last_queued.load(std::memory_order_relaxed)};
    return since < std::chrono::milliseconds{100};
}

void Wait() {
    Pool* const pool = used.load(std::memory_order_acquire);
    if (pool == nullptr || pool->pending.load(std::memory_order_acquire) == 0) {
        return;
    }
    const auto begin = Clock::now();
    std::unique_lock lock{pool->mutex};
    while (!pool->tasks.empty()) {
        pool->RunOne(lock);
    }
    pool->idle.wait(lock, [pool] { return pool->pending.load(std::memory_order_acquire) == 0; });
    const auto now = Clock::now();
    pool->waited += now - begin;
    pool->longest = std::max(pool->longest, now - begin);
    if (now - pool->logged > std::chrono::seconds{10}) {
        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
        LOG_INFO(Common, "Deferred copies: {} done, submits waited {:.1f} ms for them, {:.1f} ms max",
                 std::exchange(pool->done, 0), ms(std::exchange(pool->waited, {})),
                 ms(std::exchange(pool->longest, {})));
        pool->logged = now;
    }
}

} // namespace Common::DeferredWork
