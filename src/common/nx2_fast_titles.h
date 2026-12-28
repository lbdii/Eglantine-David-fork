// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// This build: the latency fixes first made for Mario Kart World (optimistic acquires, list
// speculation, read traps off, yield coalescing) also run for Ocarina of Time. Each part is a bit of
// EDEN_NX2_OOT_FAST (default 15): 1 acquires, 2 list speculation, 4 read traps off, 8 yields.
#include <cstdlib>
#include "common/common_types.h"
#include "common/game_ids.h"
#include "common/settings.h"

namespace Common::Nx2Fast {
enum Part : u32 { Acquire = 1, ListSpeculate = 2, ReadTraps = 4, Yield = 8 };

inline bool ForTitle(Part part) {
    const u64 id = Settings::GetCurrentProgramID();
    if (id == Common::GameIds::MarioKartWorldProgramId) {
        return true;
    }
    if (id != Common::GameIds::OcarinaOfTimeProgramId) {
        return false;
    }
    static const u32 mask = [] {
        const char* value = std::getenv("EDEN_NX2_OOT_FAST");
        return value ? static_cast<u32>(std::strtoul(value, nullptr, 0)) : 15U;
    }();
    return (mask & part) != 0;
}
} // namespace Common::Nx2Fast
