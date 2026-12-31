// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "audio_core/sink/system_sounds.h"
#include "common/logging.h"

#ifdef _WIN32
#include <objbase.h>
#endif
#ifdef HAVE_CUBEB
#include <cubeb/cubeb.h>
#endif

namespace AudioCore::Sink {

#ifdef HAVE_CUBEB
namespace {
constexpr u32 Rate = 48000;

struct Playing {
    std::function<bool(std::span<s16>)> fill;
    std::vector<s16> mono;
    std::atomic<u32> quiet{}; ///< Samples since the last sound
    std::atomic<bool> failed{};
    std::function<void(std::span<s16>)> fill_both; ///< Left and right, without an end
};

long Data(cubeb_stream*, void* user, const void*, void* out, long frames) {
    auto& playing = *static_cast<Playing*>(user);
    if (playing.fill_both) {
        playing.fill_both({static_cast<s16*>(out), static_cast<size_t>(frames) * 2});
        return frames;
    }
    playing.mono.assign(static_cast<size_t>(frames), 0);
    if (playing.fill(playing.mono)) {
        playing.quiet = 0;
    } else {
        playing.quiet += static_cast<u32>(frames);
    }
    auto* const to = static_cast<s16*>(out);
    for (long i = 0; i < frames; ++i) {
        to[i * 2] = to[i * 2 + 1] = playing.mono[static_cast<size_t>(i)];
    }
    return frames;
}

void State(cubeb_stream*, void* user, cubeb_state state) {
    if (state == CUBEB_STATE_ERROR) {
        static_cast<Playing*>(user)->failed = true;
    }
}

bool Play(std::function<bool(std::span<s16>)> fill, std::function<void(std::span<s16>)> fill_both,
          std::stop_token stop) {
#ifdef _WIN32
    // cubeb needs it on the thread that calls it.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
    bool played = false;
    cubeb* context{};
    if (cubeb_init(&context, "Eglantine", nullptr) == CUBEB_OK) {
        cubeb_stream_params params{};
        params.rate = Rate;
        params.channels = 2;
        params.format = CUBEB_SAMPLE_S16LE;
        params.layout = CUBEB_LAYOUT_STEREO;
        params.prefs = CUBEB_STREAM_PREF_NONE;
        u32 latency{};
        if (cubeb_get_min_latency(context, &params, &latency) != CUBEB_OK) {
            latency = Rate / 100;
        }
        latency = (std::max)(latency, Rate / 40); // 25 ms: heard with the press, and never late
        Playing playing{std::move(fill), {}, {}, {}, std::move(fill_both)};
        playing.mono.reserve(Rate / 10);
        cubeb_stream* stream{};
        if (cubeb_stream_init(context, &stream, "Home", nullptr, nullptr, nullptr, &params, latency,
                              &Data, &State, &playing) == CUBEB_OK) {
            played = cubeb_stream_start(stream) == CUBEB_OK;
            // An open stream keeps the computer from sleeping: closed once nothing plays.
            while (played && !stop.stop_requested() && !playing.failed &&
                   playing.quiet < Rate * 3) {
                std::this_thread::sleep_for(std::chrono::milliseconds{50});
            }
            cubeb_stream_stop(stream);
            cubeb_stream_destroy(stream);
        }
        cubeb_destroy(context);
    }
#ifdef _WIN32
    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
#endif
    if (!played) {
        LOG_WARNING(Audio_Sink, "The home's sounds have no device");
    }
    return played;
}
} // Anonymous namespace

bool PlaySystemSounds(std::function<bool(std::span<s16>)> fill, std::stop_token stop) {
    return Play(std::move(fill), {}, stop);
}

bool PlaySystemStream(std::function<void(std::span<s16>)> fill, std::stop_token stop) {
    return Play({}, std::move(fill), stop);
}
#else
bool PlaySystemStream(std::function<void(std::span<s16>)>, std::stop_token) {
    return false;
}


bool PlaySystemSounds(std::function<bool(std::span<s16>)>, std::stop_token) {
    return false;
}
#endif

} // namespace AudioCore::Sink
