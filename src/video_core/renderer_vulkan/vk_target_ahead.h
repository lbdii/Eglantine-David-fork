// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "common/common_types.h"
#include "video_core/texture_cache/image_allocation_pool.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// Makes depth targets ahead of the GPU back thread, and destroys released ones for it
/// (see nx2_target_ahead.h). Everything but Run is called by the back thread.
class TargetAheadThread {
public:
    using Key = VideoCommon::ImageAllocationKey;
    using Make = std::function<vk::Image(const Key&)>;

    explicit TargetAheadThread(Make make);
    ~TargetAheadThread();

    static bool Enabled();

    /// The image made for `key`, waiting for it if it is being made; empty if there is none.
    vk::Image Take(const Key& key);
    /// The back thread had to make this one itself.
    void NoteMiss(const Key& key);
    /// Destroys them on the helper thread. The host GPU is done with them.
    void Destroy(std::vector<vk::Image>& images);
    void TickFrame();

private:
    struct Slot {
        Key key;
        vk::Image image;
        u64 frame;
        bool ready;
    };
    void Run();
    void Prepare(const Key& key);

    Make make;
    std::mutex mutex;
    std::vector<Slot> slots;
    std::vector<vk::Image> trash;
    std::optional<VideoCore::Surface::PixelFormat> format;
    u64 frame{};
    u64 last_miss{};
    u32 misses{};
    u64 made{};
    u64 taken{};
    u64 waited{};
    u64 unused{};
    std::atomic<bool> stop{false};
    std::thread thread;
};

} // namespace Vulkan
