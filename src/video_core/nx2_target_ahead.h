// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <utility>

#include "common/common_types.h"
#include "common/nx2_wait_address.h"

/// v414: render targets made ahead of the GPU back thread. Ocarina of Time gives a shadow map
/// another size each frame while its light moves (672x660, 640x639, 624x619...): the texture cache
/// makes an image of that size, then one of the size the map is sampled at (660x660...), and the
/// next frame drops both. Binding a depth image's memory is a call into the kernel on NVIDIA, over
/// a millisecond of the thread that bounds the frame. The front thread sees the size long before.
namespace VideoCore::TargetAhead {

/// New depth target sizes the front thread met (one writer), for the helper thread.
struct Sizes {
    std::array<std::atomic<u64>, 64> ring{};
    std::atomic<u32> head{0};
};
inline Sizes g_sizes;
inline std::atomic<bool> g_wanted{false}; ///< A helper runs and depth targets were missed lately.
inline std::atomic<u32> g_signal{0};      ///< What the helper sleeps on.

inline void Wake() {
    g_signal.fetch_add(1, std::memory_order_seq_cst);
    Common::Nx2WaitAddress::NotifyAll(g_signal);
}

inline void NoteDepthSize(u32 width, u32 height) {
    if (!g_wanted.load(std::memory_order_relaxed)) {
        return;
    }
    // The front thread only. Sizes met lately have their images already.
    static std::array<std::pair<u64, u64>, 48> known{};
    static u64 clock = 0;
    const u64 size = u64{height} << 32 | width;
    size_t oldest = 0;
    ++clock;
    for (size_t i = 0; i < known.size(); ++i) {
        if (known[i].first == size) {
            known[i].second = clock;
            return;
        }
        if (known[i].second < known[oldest].second) {
            oldest = i;
        }
    }
    known[oldest] = {size, clock};
    const u32 head = g_sizes.head.load(std::memory_order_relaxed);
    g_sizes.ring[head % g_sizes.ring.size()].store(size, std::memory_order_relaxed);
    g_sizes.head.store(head + 1, std::memory_order_release);
    Wake();
}

/// A front thread's write of registers [method, method + count).
inline void NoteRegisters(u32 method, const u32* arguments, u32 count) {
    constexpr u32 WidthMethod = 0x48A;
    static u32 width = 0;
    if (method > WidthMethod + 1 || method + count <= WidthMethod) [[likely]] {
        return;
    }
    if (method <= WidthMethod) {
        width = arguments[WidthMethod - method];
    }
    if (method + count > WidthMethod + 1) {
        NoteDepthSize(width, arguments[WidthMethod + 1 - method]);
    }
}

} // namespace VideoCore::TargetAhead
