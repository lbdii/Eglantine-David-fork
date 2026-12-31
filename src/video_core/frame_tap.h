// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <span>
#include <utility>

#include "common/common_types.h"

namespace VideoCore {

/// The pictures shown, for whoever sends them elsewhere (the shared screen).
class FrameTap {
public:
    /// Bytes in the order blue, green, red, nothing; rows without gaps. On a thread of the renderer.
    using Sink = std::function<void(std::span<const u8> pixels, u32 width, u32 height)>;

    /// Starts, for pictures of that height at most (even numbers); a null sink stops.
    void Set(u32 height_, Sink sink_) {
        std::scoped_lock lock{mutex};
        sink = std::move(sink_);
        height = sink ? height_ : 0;
    }
    /// 0 when nobody looks.
    [[nodiscard]] u32 Height() const {
        return height.load(std::memory_order_relaxed);
    }
    void Give(std::span<const u8> pixels, u32 width, u32 picture_height) {
        std::scoped_lock lock{mutex};
        if (sink) {
            sink(pixels, width, picture_height);
        }
    }

private:
    std::mutex mutex;
    Sink sink;
    std::atomic<u32> height{};
};

inline FrameTap g_frame_tap;

} // namespace VideoCore
