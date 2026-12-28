// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vector>

/// The short sounds of the home screen, made by the program itself: no sound file to ship.
namespace HomeSounds {

enum class Sound { Move, Edge, Accept, Back, Start, Count };

/// A whole 16-bit mono WAV file.
const std::vector<unsigned char>& Wave(Sound sound);

/// Returns at once; a new sound cuts the one before.
void Play(Sound sound);

} // namespace HomeSounds
