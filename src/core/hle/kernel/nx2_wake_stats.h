// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// v178 (EDEN_NX2_WAKE_STATS=1): how long guest threads stay runnable after a wait ends before a
// core runs them (the wake latency of synchronization: futexes, events, mutexes), every 10 s.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include "common/common_types.h"
#include "common/logging.h"

namespace Kernel {

[[nodiscard]] inline bool Nx2WakeStatsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_WAKE_STATS");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

inline void Nx2NoteWake(u64 ready_ns, s32 core) {
    // Buckets: <2, <5, <10, <20, <50, <100, <500, >=500 microseconds.
    static std::array<std::atomic<u64>, 8> buckets{};
    static std::array<std::atomic<u64>, 8> per_core_ns{};
    static std::atomic<u64> total_ns{}, count{};
    static std::atomic<u64> last_log{};
    const u64 now = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
    const u64 ns = now > ready_ns ? now - ready_ns : 0;
    const u64 us = ns / 1000;
    const size_t b = us < 2 ? 0 : us < 5 ? 1 : us < 10 ? 2 : us < 20 ? 3 : us < 50 ? 4 : us < 100 ? 5 : us < 500 ? 6 : 7;
    buckets[b].fetch_add(1, std::memory_order_relaxed);
    if (core >= 0 && core < 8) {
        per_core_ns[core].fetch_add(ns, std::memory_order_relaxed);
    }
    total_ns.fetch_add(ns, std::memory_order_relaxed);
    count.fetch_add(1, std::memory_order_relaxed);
    u64 last = last_log.load(std::memory_order_relaxed);
    if (last == 0) {
        last_log.compare_exchange_strong(last, now);
        return;
    }
    if (now - last < 10'000'000'000ULL || !last_log.compare_exchange_strong(last, now)) {
        return;
    }
    std::array<u64, 8> b_now{};
    for (size_t i = 0; i < 8; ++i) {
        b_now[i] = buckets[i].exchange(0, std::memory_order_relaxed);
    }
    std::array<u64, 8> c_now{};
    for (size_t i = 0; i < 8; ++i) {
        c_now[i] = per_core_ns[i].exchange(0, std::memory_order_relaxed);
    }
    const u64 n = count.exchange(0, std::memory_order_relaxed);
    const u64 t = total_ns.exchange(0, std::memory_order_relaxed);
    LOG_INFO(Kernel,
             "Wake latency (10 s): {} wakes, mean {:.1f} us, total {:.1f} ms/s; <2us {} <5 {} "
             "<10 {} <20 {} <50 {} <100 {} <500 {} >=500 {}; per core ms/s {:.1f} {:.1f} {:.1f} "
             "{:.1f} {:.1f} {:.1f}",
             n, n ? t / 1000.0 / n : 0.0, t / 1e6 / 10.0, b_now[0], b_now[1], b_now[2], b_now[3],
             b_now[4], b_now[5], b_now[6], b_now[7], c_now[0] / 1e7, c_now[1] / 1e7,
             c_now[2] / 1e7, c_now[3] / 1e7, c_now[4] / 1e7, c_now[5] / 1e7);
}

} // namespace Kernel
