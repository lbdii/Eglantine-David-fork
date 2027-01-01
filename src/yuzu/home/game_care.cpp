// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <utility>

#include "common/logging.h"
#include "yuzu/home/game_care.h"

namespace {
using Remedy = GameCare::Remedy;
/// From what costs nothing to what can be seen.
constexpr std::array Order{Remedy::TwoThreads, Remedy::QuickReads, Remedy::ShortQueue, Remedy::LighterFsr,
                           Remedy::OwnRate};
} // Anonymous namespace

const char* GameCare::NameOf(Remedy remedy) {
    switch (remedy) {
    case Remedy::TwoThreads:
        return "two_threads";
    case Remedy::QuickReads:
        return "quick_reads";
    case Remedy::ShortQueue:
        return "short_queue";
    case Remedy::LighterFsr:
        return "lighter_fsr";
    case Remedy::OwnRate:
        return "own_rate";
    }
    return "";
}

GameCare::GameCare(Hooks hooks_) : hooks{std::move(hooks_)} {}

std::string GameCare::Key(Remedy remedy) const {
    return title + '/' + NameOf(remedy);
}

void GameCare::Clear() {
    trial.reset();
    fps_sum = bad_sum = 0;
    ticks = bad = 0;
    reads_known = false;
}

void GameCare::Begin(const std::string& title_, bool on) {
    title = title_;
    running = on;
    done.clear();
    Clear();
    if (!on) {
        return;
    }
    for (const Remedy remedy : Order) {
        const std::string known = hooks.read(Key(remedy));
        if (known == "trying") { // The emulator did not end well with it.
            LOG_WARNING(Frontend, "Game care: {} was being tried when the emulator stopped, not again",
                        NameOf(remedy));
            hooks.write(Key(remedy), "no");
        }
        done[remedy] = !known.empty();
        if (known == "yes" && (remedy == Remedy::TwoThreads || remedy == Remedy::QuickReads ||
                               remedy == Remedy::ShortQueue)) {
            LOG_INFO(Frontend, "Game care: {} helped this game before, on", NameOf(remedy));
            hooks.set(remedy, true); // The others are settings, kept with the game's own.
        }
    }
}

void GameCare::End() {
    if (running && trial) { // Cut short: says nothing of it
        hooks.set(trial->remedy, false);
        hooks.write(Key(trial->remedy), {});
    }
    running = false;
    Clear();
}

void GameCare::Look(const Sight& sight) {
    if (!running) {
        return;
    }
    if (sight.still || sight.fps < 1.0 || sight.rate == 0) {
        // Another scene may follow: what was being added up no longer compares.
        ticks = 0;
        fps_sum = 0;
        reads_known = false;
        if (!trial) {
            bad = 0;
            bad_sum = 0;
        }
        return;
    }
    if (!reads_known) {
        reads_before = sight.read_wait_us;
        reads_known = true;
    }
    fps_sum += sight.fps;
    if (++ticks < WindowTicks) {
        return;
    }
    const double fps = fps_sum / ticks;
    const double read_share =
        static_cast<double>(sight.read_wait_us - reads_before) / (ticks * 500'000.0);
    ticks = 0;
    fps_sum = 0;
    reads_known = false;
    Judge(fps, sight, read_share);
}

void GameCare::Judge(double fps, const Sight& sight, double read_share) {
    if (trial) {
        if (++trial->windows == 0) {
            return;
        }
        trial->sum += fps;
        if (trial->windows < TrialWindows) {
            return;
        }
        const double after = trial->sum / trial->windows;
        const Remedy remedy = trial->remedy;
        const double before = trial->before;
        // The game's own rate is not meant to give more pictures, only steady ones.
        const bool helps = remedy == Remedy::OwnRate || after >= before * Gain;
        LOG_INFO(Frontend, "Game care: {} {}, {:.1f} -> {:.1f} frames a second", NameOf(remedy),
                 helps ? "kept" : "taken back", before, after);
        trial.reset();
        hooks.write(Key(remedy), helps ? "yes" : "no");
        if (helps) {
            hooks.kept(remedy, before, after);
        } else {
            hooks.set(remedy, false);
        }
        bad = 0;
        bad_sum = 0;
        return;
    }
    if (fps >= sight.rate * Whole) {
        bad = 0;
        bad_sum = 0;
        return;
    }
    bad_sum += fps;
    if (++bad < BadWindows) {
        return;
    }
    Try(bad_sum / bad, read_share, sight);
    bad = 0;
    bad_sum = 0;
}

void GameCare::Try(double fps, double read_share, const Sight& sight) {
    for (const Remedy remedy : Order) {
        if (done[remedy] || !hooks.usable(remedy)) {
            continue;
        }
        if (remedy != Remedy::TwoThreads && fps >= sight.rate * Enough) {
            continue; // The others are for games that run badly.
        }
        if (remedy == Remedy::QuickReads && read_share < 0.08) {
            continue; // That is not what it waits for, here.
        }
        // A higher rate that gives no more than the game's own did is of no use.
        if (remedy == Remedy::OwnRate &&
            (sight.own_rate == 0 || sight.rate <= sight.own_rate || fps > sight.own_rate * 0.9)) {
            continue;
        }
        LOG_INFO(Frontend,
                 "Game care: {:.1f} frames a second of {}, {:.0f} % of the time waiting for reads: "
                 "trying {}",
                 fps, sight.rate, read_share * 100, NameOf(remedy));
        done[remedy] = true;
        hooks.write(Key(remedy), "trying");
        trial = Trial{.remedy = remedy, .before = fps};
        hooks.set(remedy, true);
        return;
    }
}
