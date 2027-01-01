// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>

#include "common/common_types.h"

/// Looks after the game that runs. When it stays below its own rate, the remedies that helped other
/// games are tried on it one at a time, for as long as it takes to measure them: one that helps
/// stays, for the next starts too, one that doesn't is taken back and not tried again. One that was
/// being tried when the emulator stopped short is never tried again either.
///
/// Only remedies that change nothing of the picture or check themselves are among them. What a game
/// needs and isn't here (a missing effect, a crash of its own) is still for a person to find.
class GameCare {
public:
    enum class Remedy {
        TwoThreads,  ///< The drawing on two threads (Switch 2): common/two_gpu_threads.h
        QuickReads,  ///< Reads of what the GPU wrote don't wait where that never changed them
        ShortQueue,  ///< A picture waits for the back thread, not for the GPU (Switch 2)
        LighterFsr,  ///< FSR 1 in place of FSR 4 over the finished picture
        OwnRate,     ///< Back to the game's own rate
    };

    /// How the rest of the program does it.
    struct Hooks {
        std::function<bool(Remedy)> usable; ///< Makes sense for this game, and not on already
        std::function<void(Remedy, bool)> set;
        std::function<std::string(const std::string&)> read;
        std::function<void(const std::string&, const std::string&)> write; ///< Empty: forget
        std::function<void(Remedy, double, double)> kept; ///< Frames a second before and after
    };

    /// What was seen over the last half second.
    struct Sight {
        double fps{};
        unsigned rate{};      ///< Asked of the game now, 0 unknown
        unsigned own_rate{};  ///< The game's own
        u64 read_wait_us{};   ///< Common::GameTrouble, since the start
        bool still{};         ///< Paused, loading, shaders being built: says nothing
    };

    explicit GameCare(Hooks hooks);

    /// Before a game starts: puts on what helped it before. `on` false: nothing is.
    void Begin(const std::string& title, bool on);
    void Look(const Sight& sight);
    void End();

    [[nodiscard]] static const char* NameOf(Remedy remedy);

private:
    static constexpr int WindowTicks = 20;   ///< Ten seconds
    static constexpr int BadWindows = 2;     ///< In a row, before anything is tried
    static constexpr int TrialWindows = 2;
    static constexpr double Enough = 0.85;   ///< Of its rate
    static constexpr double Whole = 0.96;    ///< Under it, TwoThreads is worth a try already
    static constexpr double Gain = 1.05;

    struct Trial {
        Remedy remedy;
        double before{};
        double sum{};
        int windows{-1}; ///< The first one only lets it settle
    };
    void Judge(double fps, const Sight& sight, double read_share);
    void Try(double fps, double read_share, const Sight& sight);
    [[nodiscard]] std::string Key(Remedy remedy) const;
    void Clear();

    Hooks hooks;
    std::string title;
    bool running{};
    std::optional<Trial> trial;
    std::map<Remedy, bool> done; ///< Tried in this session, or known
    double fps_sum{};
    int ticks{}, bad{};
    double bad_sum{};
    u64 reads_before{};
    bool reads_known{};
};
