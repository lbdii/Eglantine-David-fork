// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>

namespace QtCommon::Compress {

/// All of `folder` into a new zip `file`; for those who don't need the library's headers.
bool ZipFolder(const QString& file, const QString& folder);

/// The other way: true when everything came out.
bool UnzipFolder(const QString& file, const QString& folder);

} // namespace QtCommon::Compress
