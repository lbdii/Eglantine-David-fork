// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vector>
#include <QImage>
#include <QString>

namespace Core {
class System;
}

/// Pictures for the users who have none of their own, drawn here for Eglantine.
namespace Avatars {

struct Avatar {
    const char* english;
    const char* french;
};

[[nodiscard]] const std::vector<Avatar>& All();
/// Square, `side` pixels.
[[nodiscard]] QImage Draw(int index, int side = 256);
/// Those of the firmware that the player has installed, none without it. Read again each time.
[[nodiscard]] std::vector<QImage> FromFirmware(Core::System& system);
/// Any picture as the console keeps it: 256x256, its middle.
[[nodiscard]] QImage Fit(const QImage& picture);

} // namespace Avatars
