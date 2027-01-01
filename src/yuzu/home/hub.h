// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <vector>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>

#include "network/punch.h"

class QSslSocket;

/// The directory of the rooms (server/ in the sources): public rooms, friends who are there,
/// invitations, and the way from a player to another. No game goes through it.
class Hub : public QObject {
    Q_OBJECT

public:
    enum class Kind { Room, Share }; ///< Each with the game, or one screen for all
    struct Game {
        QString title;
        quint64 program_id{};
    };
    struct Friend {
        QString id, name;
        bool online{};
        Game game;
        bool in_room{}; ///< That can be joined
        Kind kind{};
        int players{}, most{};
    };
    struct Room {
        QString host, name;
        Kind kind{};
        Game game;
        int players{}, most{};
    };
    struct Known { ///< Asks to be a friend, or invites
        QString id, name;
        Game game;
        Kind kind{};
    };
    /// What a host opens.
    struct Opening {
        Kind kind{};
        bool open{}; ///< In the public list
        quint16 port{};
        QStringList home;
        QString word;
        int players{1}, most{4};
    };
    /// Whose room: a code, or a player's id.
    struct Target {
        QString code, host;
    };
    struct Found {
        QString error; ///< Empty when all is well: "nobody", "full", "silent"
        Kind kind{};
        QString name, host;
        Network::Way way;
    };

    /// `folder`: where hub.json is kept.
    explicit Hub(const QString& folder, QObject* parent = nullptr);
    ~Hub() override;

    /// There is a server at all.
    [[nodiscard]] bool Available() const {
        return url.isValid();
    }
    /// The player wants to be seen there; kept for the next time.
    void Enable(bool on);
    [[nodiscard]] bool Enabled() const {
        return enabled;
    }
    [[nodiscard]] bool Connected() const {
        return !id.isEmpty();
    }
    [[nodiscard]] QString Id() const { ///< Given to friends, in groups of four
        return Spaced(own_id);
    }
    [[nodiscard]] static QString Spaced(const QString& code);

    void SetName(const QString& name);
    void SetGame(const Game& game);

    void Open(const Opening& what);
    void SetPlayers(int players);
    void SetAt(const Network::Endpoint& at); ///< How the internet sees the room
    void SetSix(const std::optional<Network::Endpoint>& six); ///< Its way by IPv6
    void Close();
    [[nodiscard]] QString Code() const { ///< Of the room, empty until the server has it
        return Spaced(room_code);
    }
    [[nodiscard]] bool IsPublic() const {
        return opening && opening->open;
    }

    void Refresh(); ///< Rooms()
    [[nodiscard]] const std::vector<Room>& Rooms() const {
        return rooms;
    }
    [[nodiscard]] const std::vector<Friend>& Friends() const {
        return friends;
    }
    void Add(const QString& id, const QString& name); ///< Asks, or says yes
    void Remove(const QString& id);
    [[nodiscard]] const std::vector<Known>& Asking() const {
        return asking;
    }
    void Refuse(const QString& id);
    void Invite(const QString& id);
    [[nodiscard]] const std::vector<Known>& Invitations() const {
        return invitations;
    }
    void Forget(const QString& id); ///< An invitation

    /// Finds a room. `mine`: where this player is seen, for the host to let them in; without it
    /// only says what the room is. `then` is called on this object's thread.
    void Look(const Target& target, const std::optional<Network::Endpoint>& mine,
              const std::optional<Network::Endpoint>& mine_six,
              std::function<void(const Found&)> then);
    /// The same for the thread of a connection, which waits (see Network::Meet).
    [[nodiscard]] Network::Meet MeetAt(const Target& target);

signals:
    void Changed();
    void Knocked(const Network::Endpoint& from); ///< Somebody is coming: send towards them
    void Asked(const QString& id, const QString& name);
    void Invited(const QString& id, const QString& name, const QString& game);

private:
    void Connect();
    void Drop();
    void Read();
    void Say(const QJsonObject& message);
    void Frame(int kind, const QByteArray& data);
    void Take(const QJsonObject& message);
    void SayOpen();
    void SayState();
    void Save() const;

    QString file;
    QUrl url;
    bool enabled{};
    QString key, own_id;
    QString id; ///< While connected
    QString name;
    Game game;
    std::vector<Friend> friends;
    std::vector<Known> asking, invitations;
    std::vector<Room> rooms;

    QSslSocket* socket{};
    QByteArray in, pieces;
    bool upgraded{};
    QByteArray accept;
    QTimer again, ping, silent;
    int tries{};

    std::optional<Opening> opening;
    std::optional<Network::Endpoint> at, six;
    QString room_code;

    std::function<void(const Found&)> looking;
    QTimer look_limit;
};
