// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <QHostAddress>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <QUrl>

class QNetworkAccessManager;
class QUdpSocket;

/// Asks the home's router (UPnP) to let the other players reach a UDP port of this computer, and
/// what the address of the home is on the internet.
class PortOpener : public QObject {
    Q_OBJECT

public:
    struct Result {
        bool opened{};      ///< The router said yes
        bool shared{};      ///< The router itself is behind another one: nobody can come in
        QHostAddress home;  ///< On the internet; null when not known
        QHostAddress local; ///< This computer, in the home
    };

    explicit PortOpener(QObject* parent = nullptr);
    ~PortOpener() override;

    /// `done` is called once, within some 8 seconds.
    void Open(quint16 port, std::function<void(const Result&)> done);
    /// Takes the opening back.
    void Close();
    /// Those of this computer in its networks, the one towards the internet first.
    [[nodiscard]] static QList<QHostAddress> Addresses();

    /// Tests: a router's description asked here instead of being searched for.
    QUrl known_router;
    /// Who tells the address of the home when the router doesn't; empty for nobody.
    QUrl address_service{QStringLiteral("https://api.ipify.org")};

private:
    void Search();
    void ReadRouter(const QUrl& description);
    void AskOpening(int seconds);
    void AskAddress();
    void AskService();
    void Finish();
    void Order(const QString& action, const QString& arguments,
               std::function<void(int status, const QByteArray& answer)> done);

    QNetworkAccessManager* network;
    QUdpSocket* search{};
    QTimer limit, renew;
    QSet<QString> seen;
    QUrl control;    ///< Where the router takes orders; empty for none found
    QString service; ///< The kind of connection it has
    quint16 port{};
    Result result;
    std::function<void(const Result&)> done;
};
