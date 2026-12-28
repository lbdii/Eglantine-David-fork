// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include "common/common_types.h"

#if defined(__x86_64__) || defined(_M_X64)
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#define EDEN_NX2_HAS_TSC 1
#endif

namespace VideoCommon {

/// The processor's cycle counter, 0 where there is none. Neither waits for the loads before it nor
/// holds back those after it, unlike Common::X64::FencedRDTSC.
[[nodiscard]] inline u64 Nx2ReadTsc() noexcept {
#ifdef EDEN_NX2_HAS_TSC
    return __rdtsc();
#else
    return 0;
#endif
}

/// v308: a clock read very often by one thread (Ocarina of Time's market has the GPU write ~1,700
/// timestamps a frame, each a fenced TSC read that empties the pipeline). `read` is asked again
/// every MAX_CYCLES; in between the time comes from the cycle counter alone. Never goes back.
class Nx2RelaxedTicks {
public:
    template <typename Read>
    [[nodiscard]] u64 Get(Read&& read) {
#ifdef EDEN_NX2_HAS_TSC
        const u64 tsc = Nx2ReadTsc();
        const u64 elapsed = tsc - base_tsc;
        if (elapsed < MAX_CYCLES && ticks_per_cycle > 0.0) [[likely]] {
            const u64 now =
                base_ticks + static_cast<u64>(static_cast<double>(elapsed) * ticks_per_cycle);
            last = (std::max)(last, now);
            return last;
        }
        const u64 ticks = read();
        // From one real reading to the next; a pause or a changed clock gives a ratio far off the
        // last one, which then only serves until the next reading.
        if (base_tsc != 0 && ticks > base_ticks && elapsed >= MAX_CYCLES) {
            ticks_per_cycle = static_cast<double>(ticks - base_ticks) / static_cast<double>(elapsed);
        } else {
            ticks_per_cycle = 0.0;
        }
        const bool went_back = ticks < base_ticks;
        base_tsc = tsc;
        base_ticks = ticks;
        last = went_back ? ticks : (std::max)(last, ticks);
        return last;
#else
        return read();
#endif
    }

private:
    static constexpr u64 MAX_CYCLES = 1U << 21; ///< About half a millisecond

    u64 base_tsc{};
    u64 base_ticks{};
    u64 last{};
    double ticks_per_cycle{};
};

} // namespace VideoCommon
