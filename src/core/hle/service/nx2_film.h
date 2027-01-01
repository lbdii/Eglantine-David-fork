// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common/common_types.h"
#include "core/core.h"
#include "core/frontend/framebuffer_layout.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"

namespace Service {

/// Tests: a game filmed against the clock, to see whether it keeps its speed at another number of
/// frames a second. A file "film" that holds N, in the folder EDEN_NX2_FRAME_CAPTURE names: N
/// pictures of 640x360, 33 ms or more apart, then film.bin there (for each, u64 microseconds and
/// the BGRA pixels). For both consoles.
class Nx2Film {
public:
    static void OnPresent(Core::System& system) {
        static const char* const directory = std::getenv("EDEN_NX2_FRAME_CAPTURE");
        if (directory == nullptr) {
            return;
        }
        static Nx2Film film;
        film.Present(system, directory);
    }

private:
    static constexpr u32 Width = 640, Height = 360;
    static constexpr size_t FrameBytes = 8 + size_t{Width} * Height * 4;
    struct Reel {
        std::vector<u8> data;
        u32 wanted{};
        std::atomic<u32> frames{};
        std::atomic<bool> busy{};
    };
    std::shared_ptr<Reel> reel;
    u64 presents{};
    std::chrono::steady_clock::time_point last{};

    void Present(Core::System& system, const char* directory) {
        const auto now = std::chrono::steady_clock::now();
        if (reel == nullptr) {
            if (++presents % 15 != 0) {
                return;
            }
            const auto order = std::filesystem::path{directory} / "film";
            std::FILE* const file = std::fopen(order.string().c_str(), "r");
            if (file == nullptr) {
                return;
            }
            unsigned count = 0;
            const bool good = std::fscanf(file, "%u", &count) == 1 && count > 0;
            std::fclose(file);
            std::error_code ec;
            std::filesystem::remove(order, ec);
            if (!good) {
                return;
            }
            reel = std::make_shared<Reel>();
            reel->wanted = std::min(count, 600U);
            reel->data.resize(FrameBytes * reel->wanted);
        }
        if (reel->busy.load() || now - last < std::chrono::microseconds{32'500}) {
            return;
        }
        if (reel->frames.load() >= reel->wanted) {
            std::thread{[done = std::move(reel),
                         path = std::filesystem::path{directory} / "film.bin"] {
                auto part = path;
                part += ".part";
                if (std::FILE* const file = std::fopen(part.string().c_str(), "wb")) {
                    std::fwrite(done->data.data(), 1, done->data.size(), file);
                    std::fclose(file);
                    std::error_code ec;
                    std::filesystem::rename(part, path, ec);
                }
            }}.detach();
            reel.reset();
            return;
        }
        last = now;
        u8* const frame = reel->data.data() + FrameBytes * reel->frames.load();
        const u64 time = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
        std::memcpy(frame, &time, sizeof(time));
        reel->busy.store(true);
        system.GPU().Renderer().RequestScreenshot(
            frame + 8,
            [now_on = reel](bool) {
                now_on->frames.fetch_add(1);
                now_on->busy.store(false);
            },
            Layout::DefaultFrameLayout(Width, Height));
    }
};

} // namespace Service
