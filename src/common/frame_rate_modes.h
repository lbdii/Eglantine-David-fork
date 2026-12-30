// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"
#include "common/game_ids.h"
#include "common/settings.h"

/// Frames a second the player asks for, without the game running faster or slower. That only holds
/// where the game moves by the time that passed, not by the frame: a title is listed here once its
/// speed has been measured in that mode, and the choice is not offered for any other.
namespace Common::FrameRateModes {

enum Mode : u32 {
    Game = 0, ///< As the game does
    Thirty = 30,
    Ninety = 90,
};

/// Lets a mode through for a title that is not listed (measuring it: MCP nx2_speed "fps").
inline std::atomic<bool> unlisted_allowed{false};

/// Not Donkey Kong Bananza (half speed at 30, v553), nor Ocarina of Time (seen slower, v554).
[[nodiscard]] constexpr bool KeepsSpeed(u64 program_id, u32 mode) noexcept {
    switch (program_id) {
    case Common::GameIds::MarioKartWorldProgramId: // Its own 30 fps mode, set as it loads
        return mode == Game || mode == Thirty;
    default:
        return mode == Game;
    }
}

/// The game itself is changed as it loads: another choice waits for its next start, and nothing
/// may be held back in the meantime.
[[nodiscard]] constexpr bool AtLoad(u64 program_id) noexcept {
    return program_id == Common::GameIds::MarioKartWorldProgramId;
}

/// The mode in force for the title that runs.
[[nodiscard]] inline u32 Current(u64 program_id) noexcept {
    const u32 asked = Settings::values.nx2_frame_rate.GetValue();
    return KeepsSpeed(program_id, asked) || unlisted_allowed.load(std::memory_order_relaxed)
               ? asked
               : static_cast<u32>(Game);
}

} // namespace Common::FrameRateModes
