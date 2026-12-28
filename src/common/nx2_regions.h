// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Names for the emulator's large pieces of memory, for the page footprint of a frame (live value
// test_g, common/windows/cpu_layout.cpp). The processor's shared cache is small next to what a
// frame of Ocarina of Time goes through: 4 MiB less of it cost 2-6% of the frame rate.

#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace Common::Nx2Regions {

struct Region {
    u64 begin;
    u64 end;
    std::string name;
};

inline std::mutex g_mutex;
inline std::vector<Region> g_regions;

/// Later names win over earlier ones that cover the same bytes.
inline void Name(const void* begin, size_t size, std::string_view name) {
    std::scoped_lock lock{g_mutex};
    const u64 start = reinterpret_cast<u64>(begin);
    g_regions.push_back({start, start + size, std::string{name}});
}

} // namespace Common::Nx2Regions
