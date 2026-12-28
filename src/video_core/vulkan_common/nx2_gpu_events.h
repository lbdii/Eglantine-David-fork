// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"

namespace Vulkan {
/// What was asked from the driver, counted for Nx2GpuPause.
struct Nx2GpuEvents {
    std::atomic<u64> alloc_bytes{}, allocs{}, frees{}, sparse{}, presents{};
};
inline Nx2GpuEvents g_nx2_gpu_events;
} // namespace Vulkan
