// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdlib>

#include "common/common_types.h"
#include "common/game_ids.h"
#include "common/settings.h"

/// What was made and measured for Ocarina of Time, that another title may take too: a bit each, in
/// EDEN_NX2_LIKE_OOT (hexadecimal) for the title that runs. None is on for another title until it
/// has been measured there.
namespace Common::Nx2LikeOcarina {

enum Part : u32 {
    RelaxedAcquires = 1u << 0,  ///< An acquire depends on the releases queued to its word alone
    ParkTargets = 1u << 1,      ///< Transient render targets keep their GPU memory
    NoVertexRepack = 1u << 2,   ///< No look for 69-byte vertices before every draw
    ListsInPlace = 1u << 3,     ///< Command lists parsed as they are, not from a copy
    NoResnapshot = 1u << 4,     ///< Copies of the lists are not made again
    OptimisticReads = 1u << 5,  ///< See video_core/nx2_optimistic_reads.h
    DeferCpuWrites = 1u << 6,   ///< Guest writes under a busy cache wait for the next fence
    BackWait = 1u << 7,         ///< A present waits for the back thread, not for the GPU
    AsyncAll = 1u << 8,         ///< No draw waits for its pipeline
    MeshAsync = 1u << 9,        ///< Nor a mesh draw
    TaskEmulation = 1u << 10,   ///< Task shaders by compute (AMD)
    StartsEmpty = 1u << 11,     ///< Large new images without contents are cleared, not uploaded
};

/// The bits another title takes by default.
[[nodiscard]] constexpr u32 DefaultFor(u64 /*program_id*/) noexcept {
    return 0;
}

/// The bits that helped the game that runs when they were tried on it (yuzu/home/game_care.h).
inline std::atomic<u32> learned{0};

[[nodiscard]] inline bool Has(Part part) {
    const u64 id = Settings::GetCurrentProgramID();
    if (id == GameIds::OcarinaOfTimeProgramId) {
        return true;
    }
    static const u32 forced = [] {
        const char* const value = std::getenv("EDEN_NX2_LIKE_OOT");
        return value != nullptr ? static_cast<u32>(std::strtoul(value, nullptr, 16)) : ~0u;
    }();
    return ((forced != ~0u ? forced
                            : DefaultFor(id) | learned.load(std::memory_order_relaxed)) &
            part) != 0;
}

} // namespace Common::Nx2LikeOcarina
