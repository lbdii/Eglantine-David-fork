// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "common/common_types.h"
#include "common/math_util.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

struct Frame;
class Scheduler;

/// Brings the pictures shown back from the graphics card for VideoCore::g_frame_tap, without ever
/// waiting on the thread that draws: when its few pictures are all on their way, one is left out.
class FrameReader {
public:
    explicit FrameReader(MemoryAllocator& allocator, Scheduler& scheduler);
    ~FrameReader();

    /// The frame is drawn (its image is in the general layout) and not submitted yet.
    /// `game`: the part of it that isn't a black border.
    void Read(const Frame& frame, const Common::Rectangle<u32>& game);

private:
    struct Slot {
        vk::Image image;
        vk::Buffer buffer;
        VkFormat format{};
        u32 width{}, height{}; ///< What it can hold
        u32 used_width{}, used_height{};
        u64 tick{};
        bool busy{};
    };
    void Work(std::stop_token stop);

    MemoryAllocator& allocator;
    Scheduler& scheduler;
    std::array<Slot, 3> slots;
    size_t next{};
    std::chrono::steady_clock::time_point last{};
    std::mutex mutex;
    std::condition_variable_any changed;
    std::deque<Slot*> coming;
    std::jthread worker; ///< Started with the first picture asked for
};

} // namespace Vulkan
