// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdlib>

#include "common/common_types.h"
#include "common/logging.h"
#include "common/settings.h"
#include "video_core/nx2_knobs.h"

/// v278, Ocarina of Time: the front waits for the GPU to finish the work that writes a command
/// list (culling arguments, ~40 lists a frame). When the GPU is late, those waits held the front
/// 20 to 30 ms while the back had nothing to do. The waits of a frame's time share a budget; past
/// it, a list is parsed with the words read at its address a moment ago.
/// EDEN_NX2_LIST_BUDGET_US (0: off, waits as before); debug knob 8 turns it off, or on at 5000.
/// Front thread only.
namespace VideoCommon::Nx2ListBudget {

using Clock = std::chrono::steady_clock;

struct State {
    s64 left_ns{};
    Clock::time_point refilled = Clock::now();
    bool allowed{}; ///< The list being read has recent words to fall back on.
    u64 waits{}, late{}, indirect{}, wait_ns{}, longest_ns{};
    Clock::time_point report = Clock::now();
};
inline State g_state;

[[nodiscard]] inline s64 BudgetNs() {
    static const s64 start = [] {
        const char* const value = std::getenv("EDEN_NX2_LIST_BUDGET_US");
        return value != nullptr ? std::strtoll(value, nullptr, 10) * 1000 : s64{0};
    }();
    if (!Settings::GetDebugKnobAt(Nx2Knob::ListBudget)) {
        return start;
    }
    return start != 0 ? 0 : 5'000'000;
}

/// How long the next wait may take; negative: as long as it needs.
[[nodiscard]] inline s64 Allowance() {
    const s64 budget = BudgetNs();
    if (budget == 0 || !g_state.allowed) {
        return -1;
    }
    const auto now = Clock::now();
    const s64 passed = (now - g_state.refilled).count();
    g_state.refilled = now;
    // The budget comes back over the time of a 60 Hz frame.
    g_state.left_ns = (std::min)(budget, g_state.left_ns + passed * (budget / 1000) / 16'667);
    return (std::max)(g_state.left_ns, s64{0});
}

inline void Note(Clock::time_point begin, bool late) {
    const auto now = Clock::now();
    const s64 took = (now - begin).count();
    g_state.left_ns -= took;
    ++g_state.waits;
    g_state.late += late;
    g_state.wait_ns += static_cast<u64>(took);
    g_state.longest_ns = (std::max)(g_state.longest_ns, static_cast<u64>(took));
    if (now - g_state.report > std::chrono::seconds{5}) {
        LOG_INFO(HW_GPU,
                 "GPU list waits ({:.1f} s): {} waits, {:.1f} ms, longest {:.1f} ms; {} lists late, "
                 "{} of them drawn from the GPU's count (budget {} us)",
                 std::chrono::duration<double>(now - g_state.report).count(), g_state.waits,
                 g_state.wait_ns / 1e6, g_state.longest_ns / 1e6, g_state.late, g_state.indirect,
                 BudgetNs() / 1000);
        g_state.report = now;
        g_state.waits = g_state.late = g_state.indirect = g_state.wait_ns = g_state.longest_ns = 0;
    }
}

} // namespace VideoCommon::Nx2ListBudget
