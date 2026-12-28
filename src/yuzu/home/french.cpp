// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include "yuzu/home/french.h"

void FrenchWords::Load() {
    QFile file{QStringLiteral(":/home/french.json")};
    if (!words.isEmpty() || !file.open(QIODevice::ReadOnly)) {
        return;
    }
    const QJsonObject all = QJsonDocument::fromJson(file.readAll()).object();
    for (auto context = all.begin(); context != all.end(); ++context) {
        const QJsonObject texts = context->toObject();
        for (auto it = texts.begin(); it != texts.end(); ++it) {
            QStringList forms;
            for (const auto& form : it->toArray()) {
                forms << form.toString();
            }
            if (forms.isEmpty()) {
                forms << it->toString();
            }
            const QByteArray text = it.key().toUtf8();
            words.insert(context.key().toUtf8() + '\0' + text, forms);
            words.insert('\0' + text, forms);
        }
    }
}

QString FrenchWords::translate(const char* context, const char* source, const char*,
                               int n) const {
    const QByteArray text = QByteArray{1, '\0'} + source;
    auto it = words.constFind(context + text);
    if (it == words.cend()) {
        it = words.constFind(text);
    }
    if (it == words.cend()) {
        return {};
    }
    QString found = n > 1 ? it->last() : it->first();
    if (n >= 0) {
        found.replace(QStringLiteral("%n"), QString::number(n));
    }
    return found;
}
