// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <string_view>

#include "common/common_types.h"
#include "common/game_ids.h"
#include "common/settings.h"

/// Frames a second the player asks for. The emulation never runs faster or slower for it: only how
/// often the game's pictures are shown, and the vertical blanks it waits for, change. Whether the
/// game itself keeps its speed is up to the game. One that moves by the time that passed does; one
/// that moves by the frame needs an add-on made for it ("60 FPS"). So nothing changes unless the
/// player asks for it for that game, and what is known of each is told.
namespace Common::FrameRateModes {

enum Mode : u32 {
    Game = 0, ///< As the game does
    Thirty = 30,
    Sixty = 60,
    Ninety = 90,
    HundredTwenty = 120,
};
constexpr std::array<u32, 5> Modes{Game, Thirty, Sixty, Ninety, HundredTwenty};

/// Lets a mode through for a title whatever is known of it (measuring: MCP nx2_speed "fps").
inline std::atomic<bool> unlisted_allowed{false};

/// Frames a second the game that runs asks for by itself, 0 before it is known.
inline std::atomic<u32> game_rate{0};

/// A patch made for this version of the game keeps its speed at any rate (core/fps_patch.h).
inline std::atomic<bool> patched{false};
/// One is there, but the game started without it: the choice waits for the next start.
inline std::atomic<bool> patch_waits{false};
/// The rate the patch holds the game to for now, 0 for none: a film in the game.
inline std::atomic<u32> held{0};

enum class Known : u8 {
    No,   ///< Not seen yet
    Good, ///< Measured: the game keeps its speed
    Bad,  ///< Measured: it runs faster or slower
};

[[nodiscard]] constexpr Known What(u64 program_id, u32 mode) noexcept {
    if (mode == Game) {
        return Known::Good;
    }
    switch (program_id) {
    case Common::GameIds::MarioKartWorldProgramId: // Its own 30 fps mode, set as it loads
        return mode == Thirty ? Known::Good : Known::Bad;
    case Common::GameIds::OcarinaOfTimeProgramId: // Seen slower at 30 (v554)
    case 0x040074A01BF12000ULL: // Donkey Kong Bananza: half speed at 30 (v553)
        return mode == Thirty ? Known::Bad : Known::No;
    case 0x010015100B514000ULL: // Super Mario Bros. Wonder: half speed at 30, double at 120 (v615)
        return mode == Sixty ? Known::Good : Known::Bad;
    case 0x0100000000010000ULL: // Super Mario Odyssey: half speed at 30, right at 120 (v615)
        return mode == Thirty ? Known::Bad : Known::No;
    default:
        return Known::No;
    }
}

/// Measured to keep its speed.
[[nodiscard]] constexpr bool KeepsSpeed(u64 program_id, u32 mode) noexcept {
    return What(program_id, mode) == Known::Good;
}

/// The game itself is changed as it loads: another choice waits for its next start, and nothing
/// may be held back in the meantime.
[[nodiscard]] constexpr bool AtLoad(u64 program_id) noexcept {
    return program_id == Common::GameIds::MarioKartWorldProgramId;
}

/// The mode in force for the title that runs. One chosen for all the games only counts where it is
/// known to be right; one chosen for a game is the player's.
[[nodiscard]] inline u32 Current(u64 program_id) noexcept {
    const auto& setting = Settings::values.nx2_frame_rate;
    const u32 asked = setting.GetValue();
    if (patched.load(std::memory_order_relaxed)) {
        // These are made for games of 30 frames a second.
        const u32 now = held.load(std::memory_order_relaxed);
        return now != 0 ? now : asked == Game ? static_cast<u32>(Thirty) : asked;
    }
    if (patch_waits.load(std::memory_order_relaxed)) {
        return Game;
    }
    if (asked == Game || unlisted_allowed.load(std::memory_order_relaxed)) {
        return asked;
    }
    const Known known = What(program_id, asked);
    const bool own = !setting.UsingGlobal() && !AtLoad(program_id);
    return known == Known::Good || own ? asked : static_cast<u32>(Game);
}

/// How the pictures of a game are paced: one each `interval` vertical blanks, `refresh` of them a
/// second.
struct Pace {
    u32 refresh;
    u32 interval;
    friend constexpr bool operator==(const Pace&, const Pace&) = default;
};
[[nodiscard]] constexpr Pace Paced(u32 mode, Pace asked) noexcept {
    if (mode == Game || asked.interval == 0) {
        return asked;
    }
    return mode <= Sixty ? Pace{Sixty, Sixty / mode} : Pace{mode, 1};
}
static_assert(Paced(Game, {60, 2}) == Pace{60, 2});
static_assert(Paced(Thirty, {60, 1}) == Pace{60, 2});
static_assert(Paced(Sixty, {60, 2}) == Pace{60, 1});
static_assert(Paced(HundredTwenty, {60, 2}) == Pace{120, 1});

/// Vertical blanks a second while the title runs.
[[nodiscard]] inline u32 Refresh(u64 program_id) noexcept {
    return AtLoad(program_id) ? static_cast<u32>(Sixty)
                              : Paced(Current(program_id), {Sixty, 1}).refresh;
}

/// The rate an add-on's name speaks of ("60 FPS", "60fps mod", "FPS 60"), 0 for none.
[[nodiscard]] constexpr u32 RateOfAddon(std::string_view name) noexcept {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto skip = [](char c) { return c == ' ' || c == '-' || c == '_' || c == ':'; };
    for (size_t at = 0; at + 3 <= name.size(); ++at) {
        if (lower(name[at]) != 'f' || lower(name[at + 1]) != 'p' || lower(name[at + 2]) != 's') {
            continue;
        }
        size_t end = at;
        while (end > 0 && skip(name[end - 1])) {
            --end;
        }
        size_t begin = end;
        while (begin > 0 && digit(name[begin - 1])) {
            --begin;
        }
        if (begin == end) { // After it
            begin = at + 3;
            while (begin < name.size() && skip(name[begin])) {
                ++begin;
            }
            end = begin;
            while (end < name.size() && digit(name[end])) {
                ++end;
            }
        }
        u32 rate = 0;
        for (size_t i = begin; i < end && end - begin <= 3; ++i) {
            rate = rate * 10 + static_cast<u32>(name[i] - '0');
        }
        for (const u32 mode : Modes) {
            if (mode != Game && mode == rate) {
                return rate;
            }
        }
    }
    return 0;
}
static_assert(RateOfAddon("60 FPS") == 60 && RateOfAddon("Dynamic 60fps mod") == 60);
static_assert(RateOfAddon("FPS 120") == 120 && RateOfAddon("1080p") == 0);
static_assert(RateOfAddon("fps unlock") == 0 && RateOfAddon("Max Resolution (built-in)") == 0);

} // namespace Common::FrameRateModes
