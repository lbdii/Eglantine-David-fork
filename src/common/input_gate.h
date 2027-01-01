// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <mutex>

/// While a game runs the controllers are read by a thread of their own (sdl_driver.cpp). They used
/// to be by the window's: whatever held it up, a press too short was never seen and the rest came
/// late.
namespace Common::InputGate {

/// Held for each reading, and while what listens to the controllers is made again. Taken before
/// any other lock of theirs.
inline std::recursive_mutex mutex;

/// A game runs: the thread reads. Otherwise the window does, as it always did.
inline std::atomic_bool fast{false};

} // namespace Common::InputGate
