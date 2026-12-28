// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#include <chrono>
#include <cstdlib>
#ifdef _WIN32
#include <intrin.h>
#endif

namespace Common::SpinWait {
#ifdef _WIN32
/// WaitOnAddress for at most 1 ms while *address == held, and WakeByAddressSingle
/// (common/windows/cpu_layout.cpp).
void WaitBounded(void* address, std::uint32_t held);
void WakeOne(void* address);
/// Every other thread's stores so far are visible, and its later loads see this one's.
void FlushOthers();
/// Times a thread took a lock another one had for itself (SpinRecursiveMutex's bias), and times a
/// lock was given to one thread.
inline std::atomic<std::uint64_t> g_revoked{0}, g_biased{0};
/// Locks in a row by one thread before the lock is its own; 0: never (EDEN_NX2_BIAS_LOCK).
inline std::atomic<std::uint32_t> g_bias_after{64};
/// EDEN_NX2_LOCK_DUMP=1: a thread waited `waited_ms` for a lock owned by Windows thread `owner`:
/// log the owner's stack (common/windows/cpu_layout.cpp, rate limited).
void ReportLongWait(std::uint32_t owner, std::uint32_t waited_ms);
[[nodiscard]] bool LongWaitReports();
/// EDEN_NX2_LOCK_STATS=1: adds up how long threads waited for a contended lock by the thread that
/// owned it, and logs the totals every 10 s (common/windows/cpu_layout.cpp).
[[nodiscard]] bool LockStats();
void NoteLockWait(std::uint32_t owner, std::uint64_t cycles);
#endif
} // namespace Common::SpinWait

namespace Common {

/// A recursive mutex that spins briefly before sleeping. The GPU caches' locks are taken tens of
/// thousands of times a second by the GPU thread, the fencing thread and CPU write traps, and
/// held for microseconds: std::recursive_mutex put a waiting thread to sleep at once, and its
/// wake-up took longer than the critical section (title 1's GPU thread spent ~8% asleep there).
class SpinRecursiveMutex {
#ifdef _WIN32
    // v307: the thread id Windows keeps in the thread's own block, one instruction away.
    // std::this_thread::get_id() goes through winpthread's pthread_self (0.5% of the GPU back
    // thread, for a lock taken with every draw).
    using ThreadId = std::uint32_t;
    static ThreadId Self() noexcept {
        return __readgsdword(0x48);
    }
#else
    using ThreadId = std::thread::id;
    static ThreadId Self() noexcept {
        return std::this_thread::get_id();
    }
#endif

public:
    void lock() {
        const ThreadId self = Self();
        if (owner.load(std::memory_order_relaxed) == self) {
            ++depth;
            return;
        }
        if (TakeBiased(self)) [[likely]] {
            return;
        }
        if (starving.load(std::memory_order_relaxed) != 0) [[unlikely]] {
            GiveWay();
        }
        std::uint32_t expected = 0;
        if (!state.compare_exchange_strong(expected, 1, std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
            LockContended();
        }
        NoteTaken(self);
        owner.store(self, std::memory_order_relaxed);
        depth = 1;
    }

    bool try_lock() {
        const ThreadId self = Self();
        if (owner.load(std::memory_order_relaxed) == self) {
            ++depth;
            return true;
        }
        if (TakeBiased(self)) [[likely]] {
            return true;
        }
        if (starving.load(std::memory_order_relaxed) != 0) [[unlikely]] {
            return false;
        }
        std::uint32_t expected = 0;
        if (!state.compare_exchange_strong(expected, 1, std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
            return false;
        }
        NoteTaken(self);
        owner.store(self, std::memory_order_relaxed);
        depth = 1;
        return true;
    }

    void unlock() {
        if (--depth != 0) {
            return;
        }
        owner.store(ThreadId{}, std::memory_order_relaxed);
        if (taken_biased) {
            taken_biased = false;
            bias_busy.store(0, std::memory_order_release);
            return;
        }
        if (!PlainUnlock()) {
            if (state.exchange(0, std::memory_order_release) == 2) {
                state.notify_one();
            }
            return;
        }
        // A plain store: a locked exchange stalls the owner until all of its pending stores
        // (the whole critical section's) have drained, about 5% of the GPU back thread. A sleeper
        // that registers while this store is still buffered can miss the wake below; its wait is
        // bounded, so that costs at most about a millisecond.
        state.store(0, std::memory_order_release);
        if (sleepers.load(std::memory_order_relaxed) != 0) [[unlikely]] {
            WakeOne();
        }
    }

    /// The owner (at depth 1) lets a waiting thread in: unlock, and when another thread waits,
    /// give it up to ~1 ms to take the lock before locking again. Unlock then lock at once let
    /// the owner win every time: a sleeping waiter wakes too late (the GPU back thread never got
    /// the buffer cache between the fencing thread's slices).
    void HandOff() {
        unlock();
        if (waiters.load(std::memory_order_relaxed) != 0) {
            const auto begin = std::chrono::steady_clock::now();
            while (state.load(std::memory_order_relaxed) == 0 &&
                   waiters.load(std::memory_order_relaxed) != 0 &&
                   std::chrono::steady_clock::now() - begin < std::chrono::milliseconds(1)) {
                Pause();
            }
        }
        lock();
    }

private:
    /// v412: almost all of the locks are the GPU back thread's, one for each cache with every draw,
    /// and a locked exchange waits for all the stores before it: 6% of that thread. After
    /// g_bias_after locks in a row by one thread, the lock is that thread's: it takes and leaves it
    /// with plain stores to `bias_busy`. Another thread that wants it takes `state` as before, then
    /// says so in `revoke` and makes every processor finish its stores (FlushOthers): the first
    /// thread either has the lock (bias_busy is seen) or will see `revoke` when it next takes it,
    /// and takes the usual path again.
    bool TakeBiased([[maybe_unused]] ThreadId self) noexcept {
#ifdef _WIN32
        if (bias.load(std::memory_order_relaxed) != self) {
            return false;
        }
        bias_busy.store(1, std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        if (revoke.load(std::memory_order_acquire) == 0) [[likely]] {
            taken_biased = true;
            owner.store(self, std::memory_order_relaxed);
            depth = 1;
            return true;
        }
        // In this order: once `bias` is 0 another thread may make it its own, with its bias_busy.
        bias_busy.store(0, std::memory_order_release);
        bias.store(0, std::memory_order_release);
#endif
        return false;
    }
    /// The thread has just taken `state`.
    void NoteTaken([[maybe_unused]] ThreadId self) noexcept {
#ifdef _WIN32
        if (bias.load(std::memory_order_acquire) != 0) [[unlikely]] {
            // Another thread's: `self` gave its own up in TakeBiased.
            if (revoke.load(std::memory_order_relaxed) == 0) {
                revoke.store(1, std::memory_order_seq_cst);
                SpinWait::FlushOthers();
                SpinWait::g_revoked.fetch_add(1, std::memory_order_relaxed);
            }
            for (int spin = 0; bias_busy.load(std::memory_order_acquire) != 0; ++spin) {
                if (spin < SpinCount * 4) {
                    Pause();
                } else {
                    SpinWait::WaitBounded(&bias_busy, 1); // At most a millisecond.
                }
            }
        }
        if (last_owner != self) {
            last_owner = self;
            streak = 0;
            return;
        }
        const std::uint32_t after = SpinWait::g_bias_after.load(std::memory_order_relaxed);
        if (++streak >= after && after != 0 && bias.load(std::memory_order_relaxed) == 0) {
            streak = 0;
            // Nobody else is between taking `state` and here. The next lock is the first plain one.
            revoke.store(0, std::memory_order_relaxed);
            bias.store(self, std::memory_order_release);
            SpinWait::g_biased.fetch_add(1, std::memory_order_relaxed);
        }
#endif
    }

    // About 10 microseconds of spinning before sleeping.
    static constexpr int SpinCount = 1024;

    static void Pause() {
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
        _mm_pause();
#elif defined(__aarch64__)
        asm volatile("yield");
#endif
    }

    /// v264: a thread has waited for this lock for some 30 microseconds while others kept taking
    /// it: let it have the next turn. The GPU back thread unlocks and locks again within
    /// nanoseconds, thousands of times a frame: an emulated core reading memory the GPU caches lost
    /// that race for milliseconds, with the game's other cores waiting for it.
    void GiveWay() {
        for (int spin = 0; spin < SpinCount * 2; ++spin) {
            if (starving.load(std::memory_order_relaxed) == 0) {
                return;
            }
            Pause();
        }
    }

    static bool Fair() {
        static const bool enabled = [] {
            const char* value = std::getenv("EDEN_NX2_FAIR_LOCK");
            return value == nullptr || value[0] != '0';
        }();
        return enabled;
    }

    void LockContended() {
        waiters.fetch_add(1, std::memory_order_relaxed);
        struct Leave {
            std::atomic<std::uint32_t>& count;
            ~Leave() {
                count.fetch_sub(1, std::memory_order_relaxed);
            }
        } leave{waiters};
#ifdef _WIN32
        struct Stats {
            bool on;
            std::uint32_t owner;
            std::uint64_t start;
            ~Stats() {
                if (on) [[unlikely]] {
                    SpinWait::NoteLockWait(owner, __rdtsc() - start);
                }
            }
        } stats{SpinWait::LockStats(), owner.load(std::memory_order_relaxed), __rdtsc()};
#endif
        // v265: ask for the next turn after ~5 microseconds instead of ~40 (measured: an emulated
        // core waited 88 us on average, for a lock held a few microseconds at a time).
        const int first_spins = Fair() ? SpinCount / 8 : SpinCount;
        for (int spin = 0; spin < first_spins; ++spin) {
            Pause();
            if (state.load(std::memory_order_relaxed) == 0) {
                std::uint32_t expected = 0;
                if (state.compare_exchange_weak(expected, 1, std::memory_order_acquire,
                                                std::memory_order_relaxed)) {
                    return;
                }
            }
        }
        if (Fair()) {
            // Stay awake: the owner's next lock() waits until this thread has had its turn. Only an
            // owner that keeps the lock for long (about a millisecond) sends it to sleep below.
            starving.fetch_add(1, std::memory_order_relaxed);
            for (int spin = 0; spin < SpinCount * 32; ++spin) {
                if (state.load(std::memory_order_relaxed) == 0) {
                    std::uint32_t expected = 0;
                    if (state.compare_exchange_weak(expected, 1, std::memory_order_acquire,
                                                    std::memory_order_relaxed)) {
                        starving.fetch_sub(1, std::memory_order_relaxed);
                        return;
                    }
                }
                Pause();
            }
            starving.fetch_sub(1, std::memory_order_relaxed);
        }
        if (PlainUnlock()) {
            sleepers.fetch_add(1, std::memory_order_seq_cst);
#ifdef _WIN32
            const bool report = SpinWait::LongWaitReports();
            const auto wait_begin = report ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
            bool reported = false;
#endif
            for (;;) {
                std::uint32_t expected = 0;
                if (state.compare_exchange_strong(expected, 1, std::memory_order_acquire,
                                                  std::memory_order_relaxed)) {
                    break;
                }
                WaitBounded();
#ifdef _WIN32
                if (report && !reported) {
                    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - wait_begin);
                    if (waited.count() >= 20) {
                        reported = true;
                        SpinWait::ReportLongWait(owner.load(std::memory_order_relaxed),
                                                 static_cast<std::uint32_t>(waited.count()));
                    }
                }
#endif
            }
            sleepers.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        // 2: held with (possible) sleepers; taken this way it stays marked, so its unlock wakes
        // the next sleeper.
        while (state.exchange(2, std::memory_order_acquire) != 0) {
            state.wait(2, std::memory_order_relaxed);
        }
    }

    /// EDEN_NX2_PLAIN_UNLOCK=0 restores the locked-exchange unlock.
    static bool PlainUnlock() {
        static const bool enabled = [] {
            const char* value = std::getenv("EDEN_NX2_PLAIN_UNLOCK");
            return value == nullptr || value[0] != '0';
        }();
        return enabled;
    }

    void WaitBounded() {
#ifdef _WIN32
        SpinWait::WaitBounded(&state, 1);
#else
        std::this_thread::sleep_for(std::chrono::microseconds(50));
#endif
    }

    void WakeOne() {
#ifdef _WIN32
        SpinWait::WakeOne(&state);
#endif
    }

    std::atomic<std::uint32_t> state{0}; ///< 0 free, 1 held, 2 held with sleepers
    std::atomic<ThreadId> owner{};
    std::uint32_t depth{}; ///< Recursion depth, touched only by the owner
#ifdef _WIN32
    bool taken_biased{};        ///< By the owner: through `bias`, not `state`
    std::uint32_t streak{};     ///< Locks in a row by `last_owner` (with `state` held)
    ThreadId last_owner{};
    std::atomic<ThreadId> bias{0};
    std::atomic<std::uint32_t> bias_busy{0};
    std::atomic<std::uint32_t> revoke{0};
#endif
    std::atomic<std::uint32_t> sleepers{0}; ///< Threads in WaitBounded (plain unlock mode)
    std::atomic<std::uint32_t> starving{0}; ///< Threads the next lock() gives way to
    std::atomic<std::uint32_t> waiters{0};  ///< Threads in LockContended (spinning or asleep)
};

} // namespace Common
