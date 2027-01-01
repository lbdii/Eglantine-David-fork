// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <functional>
#include <vector>
#include <QHash>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QStringList>

#include "network/network.h"
#include "yuzu/home/hub.h"
#include "yuzu/home/online_code.h"
#include "yuzu/home/port_opener.h"

/// Playing with others over the internet. The games think that the consoles are in the same place
/// (their local wireless mode), and a room carries what they say to each other. A player opens a
/// room at home and gives its code; it is the friend code too, as it doesn't change.
class Online : public QObject {
    Q_OBJECT

public:
    enum class State { Off, Opening, Hosting, Joining, Joined };
    struct Friend {
        QString name;
        QString code;
        qint64 last{}; ///< Last played with, seconds since 1970
    };
    struct Member {
        QString name;
        QString game;
        quint64 program_id{};
        QString version; ///< Of the game
        bool me{};
    };

    /// `folder`: where online.json is kept.
    explicit Online(const QString& folder, Hub* hub, QObject* parent = nullptr);
    ~Online() override;

    void Host(const QString& name, bool open); ///< `open`: anybody may come
    void JoinThrough(const Hub::Target& target, const QString& name); ///< Found by the server
    void Join(const QString& code, const QString& name);
    void Leave();
    void PutOut(const QString& member); ///< By the host, for as long as the room is open

    /// Short messages to all in the room. Only their numbers go around: everybody reads them in
    /// their own language, and nobody can write anything else.
    [[nodiscard]] static QStringList Phrases();
    void Speak(int phrase);

    [[nodiscard]] State Now() const {
        return state;
    }
    [[nodiscard]] QString Code() const { ///< Of the room hosted, empty when not known
        return hosting && !hub->Code().isEmpty() ? hub->Code() : code;
    }
    /// What keeps the others out, empty when all is well.
    [[nodiscard]] QString Warning() const {
        return hub->Connected() && seen ? QString{} : warning; // The server shows the way in
    }
    [[nodiscard]] std::vector<Member> Members() const;

    [[nodiscard]] const std::vector<Friend>& Friends() const {
        return friends;
    }
    void KeepFriend(const QString& code, const QString& name);
    void ForgetFriend(const QString& code);
    void PlayedWith(const QString& code); ///< Now, if it is a friend's

    /// A name the rooms take: 4 to 20 plain letters.
    [[nodiscard]] static QString NameFor(const QString& name);
    /// Rooms are worked from the home: the old windows keep quiet.
    [[nodiscard]] static bool Working();

    PortOpener opener;

signals:
    void Changed();
    void Spoke(const QString& name, const QString& phrase);
    void Came(const QString& name);
    void Gone(const QString& name);
    void Failed(const QString& why);

private:
    void OnState(int state);
    void OnError(int error);
    void OnMembers();
    void Try(); ///< The next of `addresses`
    void Set(State state);
    void Load();
    void Save() const;

    Hub* hub;
    QTimer look; ///< At how the internet sees the room
    bool seen{};
    std::optional<Hub::Target> through;
    QString file;
    State state{State::Off};
    QString code, warning, name;
    std::array<u8, 3> secret{};
    std::vector<Friend> friends;

    QStringList addresses;
    OnlineCode target;
    QHash<QString, qint64> spoke; ///< When, to keep out a flood of them
    QStringList around; ///< Told of already
    int names_tried{};
    bool hosting{};
    int port{Network::DefaultRoomPort};

    Network::RoomMember::CallbackHandle<Network::RoomMember::State> state_handle;
    Network::RoomMember::CallbackHandle<Network::RoomMember::Error> error_handle;
    Network::RoomMember::CallbackHandle<Network::RoomInformation> room_handle;
    Network::RoomMember::CallbackHandle<Network::ChatEntry> chat_handle;
};
