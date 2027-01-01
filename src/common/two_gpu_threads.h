// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"

/// The accurate GPU keeps all of a Switch 2 game's drawing on one thread (video_core/gpu_split.cpp).
/// Where nothing shows the difference, the second one is worth ten frames a second and more: Mario
/// Tennis Fever's courts went from 51 to 60, and the game then gives a sharper picture by itself.
namespace Common::TwoGpuThreads {

/// On for the game that runs, whatever the accuracy set for all games.
inline std::atomic<bool> on{false};

/// The games it was compared on, picture against picture.
[[nodiscard]] constexpr bool ByDefault(u64 program_id) noexcept {
    return (program_id & ~0xFFFULL) == 0x0400D4201C6EA000ULL; // Mario Tennis Fever
}

} // namespace Common::TwoGpuThreads
