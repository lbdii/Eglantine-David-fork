// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QHash>
#include <QTranslator>

/// The French words of the emulator's own windows, kept inside the program (tools/french_strings.py
/// makes them).
class FrenchWords : public QTranslator {
public:
    using QTranslator::QTranslator;
    void Load();

    QString translate(const char* context, const char* source, const char* note = nullptr,
                      int n = -1) const override;
    bool isEmpty() const override {
        return words.isEmpty();
    }

private:
    QHash<QByteArray, QStringList> words; ///< By context and text, and by text alone
};
