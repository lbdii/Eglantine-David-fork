// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"

/// Shortcuts turned off while a game runs (MCP nx2_try {"mask": n}), to find the one behind a wrong
/// picture without a restart. EDEN_NX2_TRY=<n> from the start.
namespace Common::Nx2Try {
enum Shortcut : u32 {
    OptimisticAcquire = 1,
    NoReadTraps = 2,
    PredictQmd = 4,
    IndirectDispatch = 8,
    AsyncCompute = 16,
};
inline std::atomic<u32> g_off{0};
[[nodiscard]] inline bool Off(Shortcut shortcut) {
    return (g_off.load(std::memory_order_relaxed) & shortcut) != 0;
}
} // namespace Common::Nx2Try
