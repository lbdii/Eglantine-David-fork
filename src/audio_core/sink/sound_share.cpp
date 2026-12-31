// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include <opus.h>

#include "audio_core/sink/sound_share.h"
#include "audio_core/sink/system_sounds.h"
#include "common/logging.h"

namespace AudioCore::Sink {
namespace {
constexpr size_t Rate = 48000, Frames = Rate / 100; ///< Of a packet
using Clock = std::chrono::steady_clock;

std::mutex g_mutex; ///< Of the sender below
} // Anonymous namespace

std::atomic<bool> SoundSender::active{};

struct SoundSender::Impl {
    struct Stream {
        const void* key{};
        std::deque<s16> samples;
        Clock::time_point last{};
    };
    std::function<void(std::span<const u8>)> send;
    OpusEncoder* encoder{};
    std::vector<Stream> streams;
    u16 number{};

    void Emit() {
        std::array<s32, Frames * 2> sum{};
        for (Stream& each : streams) {
            const size_t have = (std::min)(each.samples.size(), sum.size());
            for (size_t i = 0; i < have; ++i) {
                sum[i] += each.samples[i];
            }
            each.samples.erase(each.samples.begin(),
                               each.samples.begin() + static_cast<ptrdiff_t>(have));
        }
        std::array<s16, Frames * 2> mix;
        std::ranges::transform(sum, mix.begin(), [](s32 value) {
            return static_cast<s16>(std::clamp(value, -32768, 32767));
        });
        std::array<u8, 2 + 1000> packet;
        std::memcpy(packet.data(), &number, 2);
        ++number;
        const int size = opus_encode(encoder, mix.data(), Frames, packet.data() + 2, 1000);
        if (size > 0) {
            send({packet.data(), static_cast<size_t>(size) + 2});
        }
    }
};

static SoundSender::Impl* g_sender = nullptr;

SoundSender::SoundSender(std::function<void(std::span<const u8>)> send)
    : impl{std::make_unique<Impl>()} {
    impl->send = std::move(send);
    int error{};
    impl->encoder = opus_encoder_create(Rate, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error);
    if (impl->encoder == nullptr) {
        LOG_ERROR(Audio_Sink, "Shared sound: no encoder ({})", error);
        return;
    }
    opus_encoder_ctl(impl->encoder, OPUS_SET_BITRATE(128000));
    opus_encoder_ctl(impl->encoder, OPUS_SET_COMPLEXITY(5));
    std::scoped_lock lock{g_mutex};
    g_sender = impl.get();
    active = true;
}

SoundSender::~SoundSender() {
    {
        std::scoped_lock lock{g_mutex};
        if (g_sender == impl.get()) {
            active = false;
            g_sender = nullptr;
        }
    }
    if (impl->encoder != nullptr) {
        opus_encoder_destroy(impl->encoder);
    }
}

void SoundSender::GiveSlow(const void* stream, std::span<const s16> samples, size_t channels) {
    std::scoped_lock lock{g_mutex};
    if (g_sender == nullptr || channels == 0) {
        return;
    }
    auto& streams = g_sender->streams;
    const auto now = Clock::now();
    std::erase_if(streams, [&](const Impl::Stream& each) {
        return each.key != stream && now - each.last > std::chrono::milliseconds{100};
    });
    auto it = std::ranges::find(streams, stream, &Impl::Stream::key);
    if (it == streams.end()) {
        it = streams.insert(streams.end(), Impl::Stream{stream, {}, {}});
    }
    it->last = now;
    for (size_t i = 0; i + channels <= samples.size(); i += channels) {
        s32 left = samples[i], right = samples[i + (channels > 1 ? 1 : 0)];
        if (channels >= 6) { // The middle, then those behind
            left += (samples[i + 2] + samples[i + 4]) * 7 / 10;
            right += (samples[i + 2] + samples[i + 5]) * 7 / 10;
        }
        it->samples.push_back(static_cast<s16>(std::clamp(left, -32768, 32767)));
        it->samples.push_back(static_cast<s16>(std::clamp(right, -32768, 32767)));
    }
    // A packet as soon as each stream has its part, or when one has waited for the others 30 ms.
    while (std::ranges::all_of(streams, [](const Impl::Stream& each) {
               return each.samples.size() >= Frames * 2;
           }) || std::ranges::any_of(streams, [](const Impl::Stream& each) {
               return each.samples.size() >= Frames * 2 * 4;
           })) {
        g_sender->Emit();
    }
}

struct SoundReceiver::Impl {
    static constexpr size_t Wanted = Rate / 25 * 2, Most = Rate / 8 * 2; ///< 40 ms, 125 ms
    OpusDecoder* decoder{};
    std::mutex mutex;
    std::deque<s16> samples;
    bool playing{};
    bool first{true};
    u16 expected{};
    std::jthread device;
};

SoundReceiver::SoundReceiver(bool device) : impl{std::make_unique<Impl>()} {
    int error{};
    impl->decoder = opus_decoder_create(Rate, 2, &error);
    if (device) {
        impl->device = std::jthread([this](std::stop_token stop) {
            PlaySystemStream([this](std::span<s16> out) { Fill(out); }, stop);
        });
    }
}

SoundReceiver::~SoundReceiver() {
    if (impl->device.joinable()) {
        impl->device.request_stop();
        impl->device.join();
    }
    if (impl->decoder != nullptr) {
        opus_decoder_destroy(impl->decoder);
    }
}

void SoundReceiver::Take(std::span<const u8> packet) {
    if (impl->decoder == nullptr || packet.size() < 3 || packet.size() > 4000) {
        return;
    }
    u16 number{};
    std::memcpy(&number, packet.data(), 2);
    const s16 gap = static_cast<s16>(number - impl->expected);
    if (!impl->first && gap < 0 && gap > -100) {
        return; // Too late
    }
    std::array<s16, Frames * 2 * 6> out;
    const auto keep = [&](int frames) {
        if (frames > 0) {
            std::scoped_lock lock{impl->mutex};
            impl->samples.insert(impl->samples.end(), out.begin(), out.begin() + frames * 2);
        }
    };
    // The decoder makes up for some lost ones.
    for (s16 i = 0; !impl->first && gap > 0 && gap <= 5 && i < gap; ++i) {
        keep(opus_decode(impl->decoder, nullptr, 0, out.data(), Frames, 0));
    }
    impl->first = false;
    impl->expected = static_cast<u16>(number + 1);
    keep(opus_decode(impl->decoder, packet.data() + 2, static_cast<int>(packet.size() - 2),
                     out.data(), static_cast<int>(out.size() / 2), 0));
    std::scoped_lock lock{impl->mutex};
    if (impl->samples.size() > Impl::Most) { // Late by too much: straight to the newest
        impl->samples.erase(impl->samples.begin(),
                            impl->samples.end() - static_cast<ptrdiff_t>(Impl::Wanted));
    }
}

void SoundReceiver::Fill(std::span<s16> out) {
    std::scoped_lock lock{impl->mutex};
    std::ranges::fill(out, s16{0});
    if (!impl->playing) {
        if (impl->samples.size() < Impl::Wanted) {
            return;
        }
        impl->playing = true;
    }
    // The two computers don't count the time quite alike: a sample left out now and then.
    if (impl->samples.size() > Impl::Wanted * 3 / 2 + out.size()) {
        impl->samples.erase(impl->samples.begin(), impl->samples.begin() + 2);
    }
    const size_t have = (std::min)(out.size(), impl->samples.size());
    std::copy_n(impl->samples.begin(), have, out.begin());
    impl->samples.erase(impl->samples.begin(),
                        impl->samples.begin() + static_cast<ptrdiff_t>(have));
    impl->playing = have == out.size();
}

} // namespace AudioCore::Sink
