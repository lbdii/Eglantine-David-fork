// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Tunables read again every second from nx2_live.txt ("name=value" lines, beside nx2_switches.txt)
// when EDEN_NX2_LAYOUT_LIVE=1, to compare values without a restart. -1: not set.

#include <array>
#include <atomic>
#include <string>
#include <string_view>

#include "common/common_types.h"

namespace Common::Nx2Live {

struct Value {
    std::string_view name;
    std::atomic<s64> value{-1};
};

enum Id : size_t {
    IdleSpinUs,    ///< how long an idle emulated core watches for work before it sleeps
    ShortSleepUs,  ///< Ocarina of Time: longest guest sleep of those of at most 100 us
    PollSleepUs,   ///< Ocarina of Time: the presentation thread's 1 ms sleeps
    PresentBoost,  ///< Ocarina of Time: priority steps for the presentation thread
    TestA,
    TestB,
    TestC,
    TestD,
    TestE,
    TestF,
    TestG,
    TestH,
    WorkerPlace, ///< Equal cores: which hardware threads the Vulkan worker and the rest use
    Count,
};

inline std::array<Value, Count> g_values{
    Value{"idle_spin_us"}, Value{"short_sleep_us"}, Value{"poll_sleep_us"}, Value{"present_boost"},
    Value{"test_a"},       Value{"test_b"},         Value{"test_c"},        Value{"test_d"},
    Value{"test_e"},       Value{"test_f"},         Value{"test_g"},        Value{"test_h"},
    Value{"worker_place"}};

/// Frames composited since the start (RendererVulkan::Composite).
inline std::atomic<u64> g_frames{};

[[nodiscard]] inline s64 Get(Id id) {
    return g_values[id].value.load(std::memory_order_relaxed);
}
/// The live value when set, `other` else.
[[nodiscard]] inline s64 Get(Id id, s64 other) {
    const s64 value = Get(id);
    return value >= 0 ? value : other;
}

} // namespace Common::Nx2Live
