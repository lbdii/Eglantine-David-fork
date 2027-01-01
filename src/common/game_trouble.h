// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>

#include "common/common_types.h"

/// What goes wrong in the game that runs, counted where it happens and read by the one who looks
/// for a remedy (yuzu/home/game_care.h).
namespace Common::GameTrouble {

/// Times the game's own code stopped on an instruction that says "this can't be". A console would
/// end the game there; here it goes on.
inline std::atomic<u64> traps{0};
/// Time its processors waited for the graphics card to read what it wrote.
inline std::atomic<u64> read_wait_us{0};
/// Since when the closing waits for the system's services, in milliseconds, 0: it doesn't.
inline std::atomic<s64> closing_since{0};

[[nodiscard]] inline s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// Counts a trap. Whether it should be written down in full: writing one takes 80 ms, and a game
/// that met one or two each frame fell to 2 frames a second for that alone (Luigi's Mansion 3).
[[nodiscard]] inline bool NewTrap(u64 pc) {
    static std::array<std::atomic<u64>, 64> known{};
    traps.fetch_add(1, std::memory_order_relaxed);
    for (auto& each : known) {
        u64 now = each.load(std::memory_order_relaxed);
        if (now == 0 && each.compare_exchange_strong(now, pc, std::memory_order_relaxed)) {
            return true;
        }
        if (now == pc) {
            return false;
        }
    }
    return false;
}

} // namespace Common::GameTrouble
