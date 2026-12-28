// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EDEN_NX2_STALL_SAMPLE=1 (diagnostic): while one emulated core works and the others have waited for
// a few milliseconds, sample what that one core runs (common/windows/cpu_layout.cpp).

#include <array>
#include <atomic>
#include <cstdlib>

namespace Common::Nx2CoreIdle {

inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_STALL_SAMPLE");
        return value != nullptr && (value[0] == '1' || value[0] == '2');
    }();
    return enabled;
}

/// Set while the emulated core waits for a guest thread to run (PhysicalCore::Idle).
inline std::array<std::atomic<bool>, 8> g_idle{};

} // namespace Common::Nx2CoreIdle
