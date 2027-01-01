// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <vector>
#include <QImage>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include "yuzu/home/hub.h"
#include "network/share_link.h"
#include "yuzu/home/online_code.h"
#include "yuzu/home/port_opener.h"

/// Two to four players on one game, as on one console, without being in the same place. The game
/// runs at the host's only: the others get its picture and sound, and hold controllers 2 to 4.
class Share : public QObject {
    Q_OBJECT

public:
    using Pad = Network::Share::Pad;
    enum class State { Off, Opening, Hosting, Joining, Joined };

    /// What ties it to the emulator. `player` from 1 for controller 2. The first two on this
    /// object's thread, the others on threads of the share.
    struct Hooks {
        std::function<bool(size_t player)> free;             ///< Nobody holds it here
        std::function<void(size_t player, bool in)> connect; ///< A guest takes or leaves it
        std::function<bool()> playing;                       ///< A game is running
        std::function<void(size_t player, const Pad&)> press;
        std::function<std::array<float, 2>(size_t player)> rumble; ///< What the game makes it do
        std::function<Pad()> read;                                 ///< A guest's own controller
        std::function<void(float low, float high)> shake;
    };
    struct Player {
        QString name;
        size_t player{}; ///< From 1
        quint32 ping{};
        quint64 id{}; ///< Of the player, see Network::Share::Host::Events
    };

    /// `folder`: where share.json is kept.
    explicit Share(const QString& folder, Hooks hooks, Hub* hub, QObject* parent = nullptr);
    ~Share() override;

    void Host(bool open); ///< `open`: anybody may come, else those who have the code
    void Join(const QString& code, const QString& name);
    void JoinThrough(const Hub::Target& target, const QString& name); ///< Found by the server
    void Leave();
    /// The game being played, shown to the guests; empty for none.
    void SetTitle(const QString& title);

    [[nodiscard]] State Now() const {
        return state;
    }
    [[nodiscard]] QString Code() const {
        return state == State::Hosting && !hub->Code().isEmpty() ? hub->Code() : code;
    }
    [[nodiscard]] QString Warning() const { ///< The server shows the way in where a router wouldn't
        return hub->Connected() && seen ? QString{} : warning;
    }
    [[nodiscard]] QString Title() const {
        return title;
    }
    [[nodiscard]] std::vector<Player> Players() const; ///< The host's guests
    /// Those who went away in the middle of a game, whom it waits for: the host's game must be held
    /// meanwhile. Their controllers stay with the game, which would stop for a missing one.
    [[nodiscard]] QStringList Missing() const;
    void PutOut(size_t player); ///< Its guest goes, and can't come back to this game
    void GoOn(); ///< Without them. They can still come back to their place.
    /// At a guest's: whom the host waits for.
    [[nodiscard]] QString Waiting() const {
        return waiting;
    }
    /// At a guest's: the line was cut, and is being taken up again.
    [[nodiscard]] bool Returning() const {
        return returning > 0;
    }
    [[nodiscard]] size_t Me() const {                  ///< A guest's controller, from 1
        return me;
    }
    [[nodiscard]] quint32 Ping() const;
    /// The newest picture, a guest's.
    [[nodiscard]] QImage Picture() const;

    /// A code of this kind, rather than of a room where each has the game.
    [[nodiscard]] static bool IsShare(const OnlineCode& code) {
        return code.port % 2 != 0;
    }

    PortOpener opener;

signals:
    void Changed();
    void Failed(const QString& why);
    void NewPicture();
    void PlayerCame(size_t player, const QString& name);
    void PlayerLeft(size_t player, const QString& name);

private:
    struct Sending;
    struct Receiving;
    void Set(State state);
    void Begin(Network::Meet meet, const QString& name);
    void Came(size_t guest, const QString& name, quint64 id);
    void Left(size_t guest);
    void Ended(Network::Share::Guest::End why);
    void TellWaiting();
    void FreeAway(); ///< Those who went away lose their places
    void Retry();

    struct Away {
        Player player;
        bool awaited{true};
    };

    QString file;
    Hooks hooks;
    Hub* hub;
    QTimer look; ///< At how the internet sees the host
    bool seen{};
    State state{State::Off};
    QString code, warning, title;
    int port{};
    std::array<u8, 3> secret{};
    std::array<Player, Network::Share::MaxGuests> guests; ///< player 0: nobody
    std::vector<Away> away;
    size_t me{};
    QString waiting;
    std::function<Network::Meet()> way_back; ///< A guest's, to the same game
    QString my_name;
    quint64 my_id{};
    int returning{}; ///< Tries since the line was cut
    static constexpr int MostReturns = 12;
    int session{}; ///< What comes late from the one before is not for this one.
    std::unique_ptr<Sending> sending;
    std::unique_ptr<Receiving> receiving;
};
