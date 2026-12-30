// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <numbers>
#include <thread>
#include <span>
#include "audio_core/sink/system_sounds.h"
#include "common/common_types.h"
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
        Make({{0, 880.0, 0.075, 0.12}}),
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

namespace {
/// Mixes the sounds going on into one stream that stays open: each one ends by itself. With
/// PlaySound a new sound cut the one before, and a list gone through fast crackled.
class Mixer {
public:
    void Add(Sound sound) {
        std::scoped_lock lock{mutex};
        const auto now = std::chrono::steady_clock::now();
        float loud = 1.0f;
        if (sound == Sound::Move || sound == Sound::Edge) {
            // A direction held down: a light tick, no more than one each 90 ms.
            const auto since = now - last_move;
            if (since < std::chrono::milliseconds{90}) {
                return;
            }
            run = since < std::chrono::milliseconds{260} ? run + 1 : 0;
            last_move = now;
            loud = run == 0 ? 1.0f : run == 1 ? 0.6f : 0.35f;
            if (sound == Sound::Edge && run > 1) {
                return;
            }
        }
        if (voices.size() >= 8) {
            voices.erase(voices.begin());
        }
        voices.push_back({&Wave(sound), 0, loud});
        wake.notify_one();
        if (!thread.joinable()) {
            thread = std::jthread{[this](std::stop_token stop) { Run(stop); }};
        }
    }

private:
    struct Voice {
        const std::vector<unsigned char>* wave;
        size_t at;
        float loud;
    };

    bool Fill(std::span<s16> out) {
        std::scoped_lock lock{mutex};
        sum.assign(out.size(), 0.0f);
        for (Voice& voice : voices) {
            const size_t count = (voice.wave->size() - 44) / 2;
            for (size_t i = 0; i < sum.size() && voice.at < count; ++i, ++voice.at) {
                std::int16_t sample;
                std::memcpy(&sample, voice.wave->data() + 44 + voice.at * 2, 2);
                sum[i] += sample * voice.loud;
            }
        }
        std::erase_if(voices, [](const Voice& voice) {
            return voice.at >= (voice.wave->size() - 44) / 2;
        });
        for (size_t i = 0; i < out.size(); ++i) {
            out[i] = static_cast<std::int16_t>(std::clamp(sum[i], -32767.0f, 32767.0f));
        }
        return !voices.empty();
    }

    void Run(std::stop_token stop) {
        while (!stop.stop_requested()) {
            {
                std::unique_lock lock{mutex};
                if (!wake.wait(lock, stop, [this] { return !voices.empty(); })) {
                    return;
                }
            }
            // The Windows mixing functions left holes of 9 ms, heard as crackling: they came late
            // for their four buffers of 10 ms. The audio system's own thread asks for these.
            if (!AudioCore::Sink::PlaySystemSounds(
                    [this](std::span<s16> out) { return Fill(out); }, stop)) {
                std::scoped_lock lock{mutex};
                voices.clear();
            }
        }
    }

    std::mutex mutex;
    std::condition_variable_any wake;
    std::vector<Voice> voices;
    std::vector<float> sum;
    std::chrono::steady_clock::time_point last_move{};
    int run{};
    std::jthread thread; ///< Last: it uses the others
};
} // Anonymous namespace

void Play(Sound sound) {
    static auto* const mixer = new Mixer; // Never taken down: its thread plays to the end
    mixer->Add(sound);
}

} // namespace HomeSounds
