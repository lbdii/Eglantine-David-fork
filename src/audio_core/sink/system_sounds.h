// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <span>
#include <stop_token>

#include "common/common_types.h"

namespace AudioCore::Sink {

/// Plays what `fill` writes (48 kHz, one channel, on the audio system's own thread) until it has
/// returned false, for silence, during three seconds. Returns false when no device opens.
bool PlaySystemSounds(std::function<bool(std::span<s16>)> fill, std::stop_token stop);

/// The same with left and right, until told to stop.
bool PlaySystemStream(std::function<void(std::span<s16>)> fill, std::stop_token stop);

} // namespace AudioCore::Sink
