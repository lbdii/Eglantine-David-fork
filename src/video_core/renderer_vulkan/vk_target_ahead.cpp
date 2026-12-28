// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <utility>

#include "common/logging.h"
#include "common/nx2_wait_address.h"
#include "common/thread.h"
#include "video_core/nx2_target_ahead.h"
#include "video_core/renderer_vulkan/vk_target_ahead.h"
#include "video_core/surface.h"

namespace Vulkan {
using namespace VideoCore::TargetAhead;
using VideoCore::Surface::SurfaceType;

bool TargetAheadThread::Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_TARGET_AHEAD");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

TargetAheadThread::TargetAheadThread(Make make_) : make{std::move(make_)} {
    thread = std::thread([this] { Run(); });
}

TargetAheadThread::~TargetAheadThread() {
    g_wanted.store(false);
    stop.store(true);
    Wake();
    thread.join();
}

vk::Image TargetAheadThread::Take(const Key& key) {
    const auto start = std::chrono::steady_clock::now();
    while (true) {
        {
            std::scoped_lock lock{mutex};
            const auto it = std::ranges::find_if(
                slots, [&](const Slot& slot) { return slot.key == key; });
            if (it == slots.end()) {
                return {};
            }
            if (it->ready) {
                vk::Image image = std::move(it->image);
                slots.erase(it);
                ++taken;
                last_miss = frame;
                return image;
            }
        }
        ++waited;
        if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds{20}) {
            return {}; // The helper does not get to run: make another.
        }
        for (int i = 0; i < 64; ++i) {
            __builtin_ia32_pause();
        }
    }
}

void TargetAheadThread::NoteMiss(const Key& key) {
    if (VideoCore::Surface::GetFormatType(key.format) != SurfaceType::Depth &&
        VideoCore::Surface::GetFormatType(key.format) != SurfaceType::DepthStencil) {
        return;
    }
    std::scoped_lock lock{mutex};
    format = key.format;
    last_miss = frame;
    if (++misses >= 8) {
        g_wanted.store(true, std::memory_order_relaxed);
    }
}

void TargetAheadThread::Destroy(std::vector<vk::Image>& images) {
    if (images.empty()) {
        return;
    }
    {
        std::scoped_lock lock{mutex};
        std::ranges::move(images, std::back_inserter(trash));
    }
    images.clear();
    Wake();
}

void TargetAheadThread::TickFrame() {
    bool wake = false;
    {
        std::scoped_lock lock{mutex};
        ++frame;
        for (auto it = slots.begin(); it != slots.end();) {
            // The back thread runs a frame or two behind the front one.
            if (it->ready && frame - it->frame > 30) {
                trash.push_back(std::move(it->image));
                it = slots.erase(it);
                ++unused;
                wake = true;
            } else {
                ++it;
            }
        }
        if (frame - last_miss > 300) {
            misses = 0;
            g_wanted.store(false, std::memory_order_relaxed);
        }
        if (frame % 900 == 0 && made != 0) {
            LOG_INFO(Render_Vulkan,
                     "Depth targets ahead: {} made, {} used, {} waits, {} unused, {} ready", made,
                     taken, waited, unused, slots.size());
        }
    }
    if (wake) {
        Wake();
    }
}

void TargetAheadThread::Prepare(const Key& key) {
    {
        std::scoped_lock lock{mutex};
        if (slots.size() >= 32 ||
            std::ranges::any_of(slots, [&](const Slot& slot) { return slot.key == key; })) {
            return;
        }
        slots.push_back({key, vk::Image{}, frame, false});
        ++made;
    }
    vk::Image image;
    try {
        image = make(key);
    } catch (const vk::Exception& exception) {
        LOG_WARNING(Render_Vulkan, "Depth target ahead: {}", exception.what());
    }
    std::scoped_lock lock{mutex};
    const auto it = std::ranges::find_if(slots, [&](const Slot& slot) { return slot.key == key; });
    it->image = std::move(image);
    it->ready = true;
}

void TargetAheadThread::Run() {
    Common::SetCurrentThreadName("TargetAhead");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    u32 read = g_sizes.head.load(std::memory_order_acquire);
    while (true) {
        const u32 seen = g_signal.load(std::memory_order_seq_cst);
        if (stop.load()) {
            return;
        }
        for (u32 head = g_sizes.head.load(std::memory_order_acquire); read != head;
             head = g_sizes.head.load(std::memory_order_acquire)) {
            if (head - read > g_sizes.ring.size()) {
                read = head - 1;
            }
            const u64 size = g_sizes.ring[read++ % g_sizes.ring.size()].load(
                std::memory_order_relaxed);
            const u32 width = static_cast<u32>(size);
            const u32 height = static_cast<u32>(size >> 32);
            std::optional<VideoCore::Surface::PixelFormat> target;
            {
                std::scoped_lock lock{mutex};
                target = format;
            }
            // The game's moving shadow maps are square, but for the width a target needs (16).
            if (!target || height < 64 || width < height || width >= height + 16 || width > 4096) {
                continue;
            }
            Prepare({*target, {width, height, 1}});
            if (width != height) {
                Prepare({*target, {height, height, 1}});
            }
        }
        std::vector<vk::Image> dropped;
        {
            std::scoped_lock lock{mutex};
            dropped.swap(trash);
        }
        if (!dropped.empty()) {
            continue; // Destroyed here
        }
        Common::Nx2WaitAddress::Wait(g_signal, seen);
    }
}

} // namespace Vulkan
