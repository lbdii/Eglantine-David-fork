// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>

#include "common/common_types.h"

namespace VideoCommon {
// v252 diagnostics (EDEN_NX2_LIST_MISS_LOG=1, logged by DmaPusher::FlushGpuWrittenCommands): why a
// GPU-written command list had no usable copy: unseen page, no copy, stale copy, outside the copy.
inline std::array<std::atomic<u64>, 4> g_nx2_list_miss{};
} // namespace VideoCommon
