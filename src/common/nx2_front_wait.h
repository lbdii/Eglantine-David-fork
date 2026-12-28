// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

namespace Common {
/// v256: steady_clock ns since the GPU front started waiting for the back (0: not waiting).
inline std::atomic<long long> g_nx2_front_wait_start_ns{0};
/// The last spike frame, in microseconds, and how many there were (the sampler's timeline).
inline std::atomic<unsigned> g_nx2_spike_us{0};
inline std::atomic<unsigned> g_nx2_spike_count{0};
/// v277: the same for the back without anything to run (0: it runs).
inline std::atomic<long long> g_nx2_back_wait_start_ns{0};
} // namespace Common
