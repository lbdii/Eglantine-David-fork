// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>

namespace Common::Windows {

/// Watches the pictures of a running game (Nx2Live::g_frames). When none came for 10 s, writes
/// once what every thread of the program is waiting for to `file` (kept next to the log), so that
/// a rare freeze can be explained afterwards.
void StartHangReport(const std::filesystem::path& file);

/// Whether a game runs and is not paused: only then are pictures expected.
void ExpectFrames(bool expected);

/// Whether the game was asked to close and has not yet: written to the same file after 6 s.
void ExpectEnd(bool expected);

} // namespace Common::Windows
