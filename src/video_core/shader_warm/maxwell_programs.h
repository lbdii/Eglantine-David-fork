// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon::ShaderWarm {

class ZstdDictionaries;

/// Added to the stage of a program of the first Switch in the graphics precache file.
constexpr u32 MaxwellProgram = 0x100;

/// A graphics program of a Switch 1 title, as the game file has it.
struct MaxwellRecord {
    u32 slot{};                ///< 0 vertex, 1 and 2 tessellation, 3 geometry, 4 fragment
    u32 group{};               ///< Same number: drawn together. ~0: the file doesn't say
    u64 hash{};                ///< Of a pipeline key (GenericEnvironment::Analyze)
    std::vector<u8> code;      ///< As the disk cache keeps it: from the header to past the end
    std::vector<u8> constants; ///< The compiler's own (constant buffer 1)
};

/// False for what never holds shaders: sounds, films, texts.
[[nodiscard]] bool MayHoldMaxwellPrograms(std::string_view path);

/// Every graphics program inside a game file, whatever its format: the NVN library's shaders start
/// with a magic number wherever they are. Unpacks zstd, Yaz0, the archives inside archives, and
/// what ForEachPackedStream finds. Groups are unique within a call. Damaged parts are left out.
/// `starts`: for one part of a file too large to be held, streams that begin later belong to the
/// next part. `trinity`: a .trpak (ListTrinityPacks).
std::vector<MaxwellRecord> FindMaxwellPrograms(std::vector<u8> data,
                                               const ZstdDictionaries* dictionaries,
                                               std::stop_token stop,
                                               size_t starts = ~size_t{0}, bool trinity = false);

} // namespace VideoCommon::ShaderWarm
