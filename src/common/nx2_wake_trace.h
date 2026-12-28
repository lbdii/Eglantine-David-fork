// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EDEN_NX2_WAKE_TRACE=1 (diagnostic): remembers the last guest threads that woke after a long wait,
// with what they waited for and which host thread woke them, so a spike frame can say what the game
// was waiting for.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"

namespace Common::Nx2WakeTrace {

struct Wake {
    u64 time_ns;
    u64 waited_ns;
    u32 thread;       ///< guest thread id
    u32 waker_thread; ///< guest thread id of the waker (a host thread's is a dummy one)
    u32 waker_tid;    ///< host thread id of the waker
    u32 reason;       ///< Kernel::ThreadWaitReasonForDebugging
    s32 priority;
    s32 core;
};

inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_WAKE_TRACE");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

inline u64 Now() {
    return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
}

inline std::array<std::atomic<u64>, 4096> g_wait_begin{};
inline std::array<Wake, 4096> g_wakes{};
inline std::atomic<u64> g_count{};

inline void NoteWait(u32 thread) {
    g_wait_begin[thread % g_wait_begin.size()].store(Now(), std::memory_order_relaxed);
}

/// Under the kernel's scheduler lock.
inline void NoteWake(u32 thread, u32 waker_thread, u32 waker_tid, u32 reason, s32 priority,
                     s32 core) {
    const u64 now = Now();
    const u64 begin = g_wait_begin[thread % g_wait_begin.size()].load(std::memory_order_relaxed);
    if (begin == 0 || now - begin < 3'000'000) {
        return;
    }
    const u64 index = g_count.load(std::memory_order_relaxed);
    g_wakes[index % g_wakes.size()] = {now,       now - begin, thread,   waker_thread,
                                       waker_tid, reason,      priority, core};
    g_count.store(index + 1, std::memory_order_release);
}

/// The wakes of the last `window_ns`, oldest first.
inline std::vector<Wake> Recent(u64 window_ns) {
    std::vector<Wake> result;
    const u64 now = Now();
    const u64 count = g_count.load(std::memory_order_acquire);
    for (u64 i = count; i != 0 && count - i < g_wakes.size() / 2; --i) {
        const Wake wake = g_wakes[(i - 1) % g_wakes.size()];
        if (wake.time_ns + window_ns < now) {
            break;
        }
        result.push_back(wake);
    }
    std::ranges::reverse(result);
    return result;
}

inline std::string Describe(const std::vector<Wake>& wakes, u64 now) {
    static constexpr std::array names{"none",   "sleep",       "ipc",      "sync",
                                      "condvar", "arbitration", "suspended"};
    std::string text;
    for (const Wake& wake : wakes) {
        text += fmt::format(" [-{:.1f}ms t{} p{} c{} after {:.1f}ms {} by t{}/{}]",
                            static_cast<double>(now - wake.time_ns) / 1e6, wake.thread,
                            wake.priority, wake.core, static_cast<double>(wake.waited_ns) / 1e6,
                            wake.reason < names.size() ? names[wake.reason] : "?",
                            wake.waker_thread, wake.waker_tid);
    }
    return text;
}

} // namespace Common::Nx2WakeTrace
