// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Settings {
class BasicSetting;
}

/// Each console has its own picture and speed settings: what suits one breaks games of the other.
/// The shared values (those a game without its own ones gets) are those of the console in use; the
/// other set waits in config\consoles.ini.
namespace ConsoleSettings {
/// 1 or 2: puts the set of that console in place, keeping the changes made to the other. Only
/// while no game runs.
void Use(int console);
/// The one in use.
int Current();
/// Keeps the set in use as it is now.
void Keep();
/// Changes one setting of the set that waits, where it has one.
void PutInOther(const Settings::BasicSetting& setting, unsigned value);
} // namespace ConsoleSettings
