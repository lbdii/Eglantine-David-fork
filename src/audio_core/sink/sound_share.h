// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "common/common_types.h"

/// The game's sound for the players of the shared screen: Opus, a packet every 10 ms.
namespace AudioCore::Sink {

/// While one lives, what the game plays here goes to it as well.
class SoundSender {
public:
    struct Impl;
    /// `send` is called on an audio thread.
    explicit SoundSender(std::function<void(std::span<const u8>)> send);
    ~SoundSender();

    /// From the streams that play. Costs nothing when nobody listens.
    static void Give(const void* stream, std::span<const s16> samples, size_t channels) {
        if (active.load(std::memory_order_acquire)) [[unlikely]] {
            GiveSlow(stream, samples, channels);
        }
    }

private:
    static void GiveSlow(const void* stream, std::span<const s16> samples, size_t channels);

    std::unique_ptr<Impl> impl;
    static std::atomic<bool> active;
};

/// Plays what comes from a sender: some 40 ms are kept for packets that come late.
class SoundReceiver {
public:
    /// `device`: false plays nothing by itself, Fill gives the samples (tests).
    explicit SoundReceiver(bool device = true);
    ~SoundReceiver();

    void Take(std::span<const u8> packet);
    /// 48 kHz, left and right.
    void Fill(std::span<s16> out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace AudioCore::Sink
