// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include "common/common_types.h"
// v220 diagnostics: who tracks and untracks guest pages (EDEN_NX2_CACHE_STATS).
namespace Common::Nx2CacheStats {
inline std::atomic<u64> image_track[2]{};   ///< [0] untrack, [1] track: calls
inline std::atomic<u64> image_bytes[2]{};
inline std::atomic<u64> buffer_ranges[2]{}; ///< word manager batches: ranges
inline std::atomic<u64> buffer_bytes[2]{};
inline std::atomic<u64> flap_hist[8]{};    ///< NoteVolatileFlaps: flap count reached (1..7+)
inline std::atomic<u64> volatile_kept{};   ///< uploads that left volatile pages unprotected
}
