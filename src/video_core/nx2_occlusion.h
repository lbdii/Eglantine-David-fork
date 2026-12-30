// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// EDEN_NX2_OCCLUSION_VISIBLE (Ocarina of Time only, on unless =0; idea from Fritchii's
// FRITCHII_OCCLUSION_VISIBLE, after DahBard's Blitchii): OoT tests objects with two sample count
// reports and its 0xe2c macro reads them back (MME DMA read of six words). Each read made the
// back wait for the GPU's occlusion query results, serializing the CPU and the GPU. With the
// switch on, every tested object is visible: the front gets made-up words that say "differ", the
// back writes sample reports at once as payload reports of a growing count, sample counter
// resets are dropped and the host sample counter stays stopped (no occlusion queries).
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include "common/common_types.h"
#include "common/game_ids.h"
#include "common/settings.h"

namespace VideoCommon::Nx2Occlusion {

/// v127: a mode set live (bridge command nx2_occlusion); -1 = the variable's.
inline std::atomic<int> g_mode_override{-1};

/// 0 off, 1 every sample report made up (no host queries), 2 only OoT's 0xe2c reads answered
/// "visible" on the front: the sample reports stay real for every other reader (CPU, shaders).
/// 3 (v127): real host queries, and OoT's 0xe2c reads answered on the front from whatever
/// results already landed in memory (a frame or two old), without waiting; nothing landed yet
/// (zero counts) reads as visible.
[[nodiscard]] inline int Mode() {
    // Not cached for the process: another title may run first in the same session.
    if (Settings::GetCurrentProgramID() != Common::GameIds::OcarinaOfTimeProgramId) {
        // v583: Mario Party reads its counts back at once too: 136 of the 176 stalls recorded in a
        // game were the back waiting for the GPU there, 30 to 160 ms each. (The counts that had
        // landed, without a wait, were empty: everything but the nearest objects was hidden.)
        if (!Common::GameIds::IsMarioParty(Settings::GetCurrentProgramID())) {
            return 0;
        }
        const int live = g_mode_override.load(std::memory_order_relaxed);
        return live >= 0 ? live : 1;
    }
    if (const int forced = g_mode_override.load(std::memory_order_relaxed); forced >= 0)
        [[unlikely]] {
        return forced;
    }
    static const int value = [] {
        const char* env = std::getenv("EDEN_NX2_OCCLUSION_VISIBLE");
        if (env == nullptr) {
            return 1; // mode 2 measured 14 FPS (AMD host occlusion queries) and still flickered
        }
        return env[0] == '0' ? 0 : env[0] == '1' ? 1 : env[0] == '3' ? 3 : 2;
    }();
    return value;
}

/// Sample reports made up (mode 1).
[[nodiscard]] inline bool Visible() {
    return Mode() == 1;
}

/// OoT's 0xe2c reads answered on the front (modes 1, 2 and 3).
[[nodiscard]] inline bool FrontVisible() {
    return Mode() != 0 &&
           Settings::GetCurrentProgramID() == Common::GameIds::OcarinaOfTimeProgramId;
}

/// Mode 3: the front answers from the results already in memory.
[[nodiscard]] inline bool Lagged() {
    return Mode() == 3;
}

/// v128: occlusion test draws (sample counting on) while mode 1 makes the counts up: they write
/// no color, depth or stencil and the count is ignored, so with g_skip_tests they are dropped
/// before any buffer or texture work (bridge nx2_occlusion {"skip_tests": true}).
inline std::atomic<bool> g_skip_tests{false};
inline std::atomic<u64> g_test_draws{};
inline std::atomic<u64> g_test_draws_skipped{};
inline std::atomic<u64> g_test_draws_kept{};

/// v135 draw census (bridge nx2_occlusion): 0 direct, 1 indexed, 2 zero count, 3 zero instances,
/// 4 indirect, 5 mesh, 6 same pipeline as the previous draw, 7 clears.
inline std::array<std::atomic<u64>, 8> g_draw_census{};
inline void Census(size_t i) {
    g_draw_census[i].store(g_draw_census[i].load(std::memory_order_relaxed) + 1,
                           std::memory_order_relaxed);
}

/// Mode 3 counters (bridge nx2_occlusion reports them).
inline std::atomic<u64> g_lagged_visible{};
inline std::atomic<u64> g_lagged_hidden{};
inline std::atomic<u64> g_lagged_unknown{};

inline std::atomic<u32> g_count{};

/// A growing, never zero count: any two reports differ (visible).
[[nodiscard]] inline u32 NextCount() {
    // Only the GPU back thread counts: a locked add stalled it until its pending stores drained
    // (2.6% of the thread in Kokiri Forest).
    u32 value = g_count.load(std::memory_order_relaxed) + 4096;
    if (value == 0) {
        value = 4096;
    }
    g_count.store(value, std::memory_order_relaxed);
    return value;
}

} // namespace VideoCommon::Nx2Occlusion
