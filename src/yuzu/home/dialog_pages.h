// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>

class HomeView;
class QDialog;

/// Shows a settings window of the desktop interface as pages of the console home: its categories,
/// its tabs, then every switch, choice and level found in them, worked with a controller. The
/// window itself stays out of sight and keeps doing the reading and the writing.
namespace DialogPages {

/// In place of QDialog::exec(): returns once the player is out of its pages, what was changed
/// accepted. The window itself is shown when the home is not on screen.
int Run(HomeView* view, QDialog& dialog, const QString& title);

/// From then on, while the home is on screen, the questions and the small windows of the desktop
/// interface (preparing a game, installing, about, progress) are shown by the home itself.
void TakeWindows(HomeView* view);

} // namespace DialogPages
