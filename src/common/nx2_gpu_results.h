// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstring>
#include "common/common_types.h"

/// Small results of the GPU the game sets to zero as it reads them (Ocarina of Time's light
/// measurements). A result that comes back while the game writes its zero is older than that write
/// for the buffer cache, which rightly leaves it out: the game then read zeros for seconds. Seen
/// here as it comes back, it is given to the game all the same.
namespace Common::Nx2GpuResults {
struct Watched {
    std::atomic<const u8*> place{}; ///< In the host's memory
    std::atomic<u32> value{};
    std::atomic<u32> count{};
};
inline std::array<Watched, 3> g_watched;
inline std::atomic<bool> g_any{};

/// `memory`: where the piece belongs, `data`: what came back.
inline void Note(const u8* memory, const u8* data, size_t size) {
    for (Watched& each : g_watched) {
        const u8* const place = each.place.load(std::memory_order_relaxed);
        if (place != nullptr && place >= memory && place + sizeof(u32) <= memory + size) {
            u32 value;
            std::memcpy(&value, data + (place - memory), sizeof(value));
            if ((value & 0x7fffffff) != 0) {
                each.value.store(value, std::memory_order_relaxed);
                each.count.fetch_add(1, std::memory_order_release);
            }
        }
    }
}
} // namespace Common::Nx2GpuResults
