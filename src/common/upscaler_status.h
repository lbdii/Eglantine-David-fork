// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <mutex>
#include <string>

namespace Common {

/// What replaces the game's own DLSS (shown in the status bar): empty when nothing does.
class UpscalerStatus {
public:
    static void Set(std::string name) {
        std::scoped_lock lock{Mutex()};
        if (Name() != name) {
            Name() = std::move(name);
            Generation().fetch_add(1, std::memory_order_relaxed);
        }
    }
    static std::string Get() {
        std::scoped_lock lock{Mutex()};
        return Name();
    }
    static unsigned GetGeneration() {
        return Generation().load(std::memory_order_relaxed);
    }

    /// The sizes the game asked the replaced upscaler for (render -> output).
    static void SetSizes(unsigned in_width, unsigned in_height, unsigned out_width,
                         unsigned out_height) {
        const unsigned long long packed =
            (static_cast<unsigned long long>(in_height) << 32) | out_height;
        (void)in_width;
        (void)out_width;
        if (Sizes().exchange(packed, std::memory_order_relaxed) != packed) {
            Generation().fetch_add(1, std::memory_order_relaxed);
        }
    }
    /// Render and output heights, 0 when unknown.
    static unsigned InHeight() {
        return static_cast<unsigned>(Sizes().load(std::memory_order_relaxed) >> 32);
    }
    static unsigned OutHeight() {
        return static_cast<unsigned>(Sizes().load(std::memory_order_relaxed) & 0xffffffffu);
    }

    /// The status bar button turned the replacement off: the game's own anti-aliasing (or the
    /// temporal stand-in) runs instead.
    static bool UserOff() {
        return UserOffFlag().load(std::memory_order_relaxed);
    }
    static void SetUserOff(bool off) {
        if (UserOffFlag().exchange(off, std::memory_order_relaxed) != off) {
            Toggles().fetch_add(1, std::memory_order_relaxed);
            Generation().fetch_add(1, std::memory_order_relaxed);
        }
    }
    /// Counts on/off switches: the upscaler restarts its history after one.
    static unsigned ToggleCount() {
        return Toggles().load(std::memory_order_relaxed);
    }

    /// A new game: nothing replaced yet.
    static void Reset() {
        {
            std::scoped_lock lock{Mutex()};
            Name().clear();
        }
        Sizes().store(0, std::memory_order_relaxed);
        // Each game starts with the replacement on.
        UserOffFlag().store(false, std::memory_order_relaxed);
        Generation().fetch_add(1, std::memory_order_relaxed);
    }

private:
    static std::mutex& Mutex() {
        static std::mutex mutex;
        return mutex;
    }
    static std::string& Name() {
        static std::string name;
        return name;
    }
    static std::atomic<unsigned long long>& Sizes() {
        static std::atomic<unsigned long long> sizes{0};
        return sizes;
    }
    static std::atomic<bool>& UserOffFlag() {
        static std::atomic<bool> off{false};
        return off;
    }
    static std::atomic<unsigned>& Toggles() {
        static std::atomic<unsigned> toggles{0};
        return toggles;
    }
    static std::atomic<unsigned>& Generation() {
        static std::atomic<unsigned> generation{0};
        return generation;
    }
};

} // namespace Common
