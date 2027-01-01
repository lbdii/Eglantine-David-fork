// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <cstdio>

/// Small files that must outlive a power cut. Written over in place, one came back full of zeros:
/// the emulator then started with its default settings and wrote an empty list of games.
namespace Common::FS {

/// Not empty and without zeros, as text is.
[[nodiscard]] bool IsSoundText(const std::filesystem::path& path);

/// Puts the copy of before ("<name>.bak") back where the file was lost. Before it is read.
void RestoreIfLost(const std::filesystem::path& path);

/// Writes beside the file, waits for the disk to have it, and only then takes the file's place. The
/// one of before becomes the copy.
bool ReplaceSafely(const std::filesystem::path& path, const std::function<bool(std::FILE*)>& write);

} // namespace Common::FS
