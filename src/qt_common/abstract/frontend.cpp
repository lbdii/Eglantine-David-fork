// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "frontend.h"

namespace QtCommon::Frontend {

std::function<bool(const QString&, const QString&, const QString&, bool, QString&)> g_picker;

const QString GetOpenFileName(const QString& title, const QString& dir, const QString& filter,
                              QString* selectedFilter) {
    if (QString chosen; g_picker && g_picker(title, dir, filter, false, chosen)) {
        return chosen;
    }
    return QFileDialog::getOpenFileName(rootObject, title, dir, filter, selectedFilter);
}

const QStringList GetOpenFileNames(const QString& title, const QString& dir, const QString& filter,
                                   QString* selectedFilter) {
    return QFileDialog::getOpenFileNames(rootObject, title, dir, filter, selectedFilter);
}

const QString GetSaveFileName(const QString& title, const QString& dir, const QString& filter,
                              QString* selectedFilter) {
    return QFileDialog::getSaveFileName(rootObject, title, dir, filter, selectedFilter);
}

const QString GetExistingDirectory(const QString& caption, const QString& dir) {
    if (QString chosen; g_picker && g_picker(caption, dir, {}, true, chosen)) {
        return chosen;
    }
    return QFileDialog::getExistingDirectory(rootObject, caption, dir);
}

} // namespace QtCommon::Frontend
