// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QUrl>

class QNetworkAccessManager;

/// New versions of this fork, from its releases on GitHub. Only the program's own files are
/// replaced: games, saves, play time, users and settings are never touched. The files replaced are
/// kept in "_ancienne_version", beside the program.
class ForkUpdater : public QObject {
    Q_OBJECT

public:
    explicit ForkUpdater(QObject* parent = nullptr);

    /// Found or Nothing answers.
    void Check();
    /// Progress, then Ready or Failed.
    void Download();
    /// The number of a version's name ("v560"), 0 for another kind of name.
    static int NumberOf(const QString& tag);
    /// To call at the very end of the program.
    static void RestartIfAsked();
    static void AskRestart();

signals:
    void Found(const QString& tag, const QString& notes, qint64 size);
    void Nothing(bool reached); ///< `reached`: GitHub answered
    void Progress(int percent);
    void Ready();
    void Failed(const QString& why);

private:
    bool Install(const QString& archive, QString& why);

    QNetworkAccessManager* network;
    QUrl address;
    QByteArray digest; ///< SHA-256, in hexadecimal
    QString tag;
};
