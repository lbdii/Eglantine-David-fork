// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <filesystem>
#include <optional>
#include <span>
#include <string>

#include "common/common_types.h"
#include "core/fps_patch.h"

namespace Core {
class System;
}

/// The patch of the game that runs (fps_patch.h).
namespace Core::FpsPatch {

/// Where those of a game are kept, one file for each of its versions: "<build id>.yaml".
[[nodiscard]] std::filesystem::path Folder(u64 title_id);

/// A page for the patch's variables, after the program's own data.
constexpr u32 DataSize = 0x1000;

/// The application about to be loaded, 0 for none: the layout of its programs is worked out before
/// the process is told. Forgets the patch of the one before.
void Loading(u64 title_id);

/// The text of the patch of this version, if the player asked for a rate and it is there.
[[nodiscard]] std::optional<std::string> Find(std::span<const u8> build_id);

/// Writes the patch into the program before it starts. `base`: where the program will be.
void Start(const std::string& text, std::span<u8> program, const Room& room, u64 text_end, u64 base,
           bool is_64bit);

/// Once a frame.
void OnFrame(System& system);

} // namespace Core::FpsPatch
