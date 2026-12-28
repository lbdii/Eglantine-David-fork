// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numbers>
#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#endif
#include "yuzu/home/home_sounds.h"

namespace HomeSounds {
namespace {
constexpr double Rate = 48000;

struct Note {
    double start, pitch, seconds, loud;
};

std::vector<unsigned char> Make(const std::vector<Note>& notes) {
    double length = 0;
    for (const Note& note : notes) {
        length = std::max(length, note.start + note.seconds);
    }
    std::vector<double> mix(static_cast<size_t>(length * Rate));
    for (const Note& note : notes) {
        const size_t first = static_cast<size_t>(note.start * Rate);
        const size_t count = static_cast<size_t>(note.seconds * Rate);
        for (size_t i = 0; i < count && first + i < mix.size(); ++i) {
            const double t = i / Rate;
            // Wood struck softly: a few harmonics, the high ones gone first. The end is brought
            // to zero, a sound cut short clicks.
            const double shape = std::min(1.0, t / 0.002) * std::exp(-5.0 * t / note.seconds) *
                                 std::min(1.0, (note.seconds - t) / 0.008);
            const double w = 2 * std::numbers::pi * note.pitch * t;
            mix[first + i] += note.loud * shape *
                              (std::sin(w) + 0.32 * std::exp(-30 * t) * std::sin(2 * w) +
                               0.14 * std::exp(-60 * t) * std::sin(4 * w));
        }
    }
    const std::uint32_t bytes = static_cast<std::uint32_t>(mix.size() * 2);
    std::vector<unsigned char> wav(44 + bytes);
    const auto put = [&wav](size_t at, auto value) { std::memcpy(&wav[at], &value, sizeof(value)); };
    std::memcpy(&wav[0], "RIFF", 4);
    put(4, std::uint32_t{36 + bytes});
    std::memcpy(&wav[8], "WAVEfmt ", 8);
    put(16, std::uint32_t{16});
    put(20, std::uint16_t{1});
    put(22, std::uint16_t{1});
    put(24, static_cast<std::uint32_t>(Rate));
    put(28, static_cast<std::uint32_t>(Rate * 2));
    put(32, std::uint16_t{2});
    put(34, std::uint16_t{16});
    std::memcpy(&wav[36], "data", 4);
    put(40, bytes);
    for (size_t i = 0; i < mix.size(); ++i) {
        put(44 + 2 * i, static_cast<std::int16_t>(std::clamp(mix[i], -1.0, 1.0) * 32767));
    }
    return wav;
}
} // Anonymous namespace

const std::vector<unsigned char>& Wave(Sound sound) {
    static const std::array<std::vector<unsigned char>, static_cast<size_t>(Sound::Count)> waves{
        Make({{0, 1174.7, 0.070, 0.16}}),
        Make({{0, 196.0, 0.080, 0.22}}),
        Make({{0, 783.99, 0.11, 0.17}, {0.055, 1174.7, 0.18, 0.17}}),
        Make({{0, 783.99, 0.09, 0.15}, {0.050, 523.25, 0.16, 0.16}}),
        Make({{0, 523.25, 0.30, 0.13},
              {0.075, 659.26, 0.32, 0.13},
              {0.150, 783.99, 0.36, 0.13},
              {0.225, 1046.5, 0.60, 0.16}}),
    };
    return waves[static_cast<size_t>(sound)];
}

void Play([[maybe_unused]] Sound sound) {
#ifdef _WIN32
    PlaySoundW(reinterpret_cast<LPCWSTR>(Wave(sound).data()), nullptr,
               SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
#endif
}

} // namespace HomeSounds
