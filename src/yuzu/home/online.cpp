// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <thread>
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QMetaObject>
#include <QRandomGenerator>
#include <QSaveFile>

#include "common/logging.h"
#include "yuzu/home/online.h"

namespace {
std::atomic<bool> g_working{};

QString L(const char* english, const char* french) {
    const bool in_french = QLocale{}.language() == QLocale::French;
    return QString::fromUtf8(in_french ? french : english);
}
constexpr int MostPlayers = 8; ///< Consoles in a local game
} // Anonymous namespace

bool Online::Working() {
    return g_working.load(std::memory_order_relaxed);
}

QString Online::NameFor(const QString& name) {
    QString out;
    for (const QChar each : name.normalized(QString::NormalizationForm_D)) {
        if (each.unicode() < 128 && (each.isLetterOrNumber() || QStringLiteral(" ._-").contains(each))) {
            out += each;
        }
    }
    out = out.trimmed().left(16);
    if (out.size() < 4) {
        out += QStringLiteral("%1").arg(QRandomGenerator::global()->bounded(1000, 9999));
    }
    return out;
}

Online::Online(const QString& folder, Hub* hub_, QObject* parent)
    : QObject{parent}, hub{hub_}, file{folder + QStringLiteral("/online.json")} {
    Load();
    connect(hub, &Hub::Knocked, this, [this](const Network::Endpoint& from) {
        if (const auto room = Network::GetRoom().lock(); room && hosting) {
            room->Towards(from);
        }
    });
    connect(&look, &QTimer::timeout, this, [this] {
        const auto room = Network::GetRoom().lock();
        if (room && hosting) {
            hub->SetSix(room->MineSix());
        }
        const auto mine = room && hosting ? room->Mine() : std::nullopt;
        if (mine) {
            hub->SetAt(*mine);
            if (!std::exchange(seen, true)) {
                look.setInterval(10'000);
                LOG_INFO(Frontend, "Rooms: seen from the internet, port {}", mine->port);
                emit Changed();
            }
        }
    });
    if (const auto member = Network::GetRoomMember().lock()) {
        // Called from the room's own thread.
        state_handle = member->BindOnStateChanged([this](const Network::RoomMember::State& now) {
            QMetaObject::invokeMethod(this, [this, now] { OnState(static_cast<int>(now)); },
                                      Qt::QueuedConnection);
        });
        error_handle = member->BindOnError([this](const Network::RoomMember::Error& error) {
            QMetaObject::invokeMethod(this, [this, error] { OnError(static_cast<int>(error)); },
                                      Qt::QueuedConnection);
        });
        room_handle = member->BindOnRoomInformationChanged(
            [this](const Network::RoomInformation&) {
                QMetaObject::invokeMethod(
                    this,
                    [this] {
                        if (hosting) {
                            hub->SetPlayers(static_cast<int>(Members().size()));
                        }
                        OnMembers();
                        emit Changed();
                    },
                    Qt::QueuedConnection);
            });
        chat_handle = member->BindOnChatMessageReceived([this](const Network::ChatEntry& entry) {
            static constexpr std::string_view Mark = "eglantine:";
            if (!entry.message.starts_with(Mark) || entry.message.size() != Mark.size() + 1) {
                return;
            }
            const int phrase = entry.message.back() - '0';
            QMetaObject::invokeMethod(
                this,
                [this, phrase, who = QString::fromStdString(entry.nickname).left(20)] {
                    const qint64 now = QDateTime::currentMSecsSinceEpoch();
                    if (state != State::Off && phrase >= 0 && phrase < Phrases().size() &&
                        now - std::exchange(spoke[who], now) > 1000) {
                        emit Spoke(who, Phrases()[phrase]);
                    }
                },
                Qt::QueuedConnection);
        });
    }
}

Online::~Online() {
    if (const auto member = Network::GetRoomMember().lock()) {
        member->Unbind(state_handle);
        member->Unbind(error_handle);
        member->Unbind(room_handle);
        member->Unbind(chat_handle);
    }
}

QStringList Online::Phrases() {
    return {L("Hello!", "Salut !"),
            L("Ready?", "Prêts ?"),
            L("I'm ready!", "Je suis prêt !"),
            L("I have made the group in the game: come in.",
              "J'ai créé le groupe dans le jeu : venez."),
            L("Wait for me, please.", "Attendez-moi, s'il vous plaît."),
            L("Another round?", "On refait une partie ?"),
            L("Well played!", "Bien joué !"),
            L("I have to go, thank you!", "Je dois partir, merci !")};
}

void Online::Speak(int phrase) {
    const auto member = Network::GetRoomMember().lock();
    if (member && member->IsConnected() && phrase >= 0 && phrase < Phrases().size()) {
        member->SendChatMessage("eglantine:" + std::to_string(phrase));
    }
}

void Online::PutOut(const QString& member) {
    if (const auto room = Network::GetRoom().lock(); room && hosting) {
        room->PutOut(member.toStdString());
    }
}

void Online::OnMembers() {
    QStringList now;
    for (const Member& each : Members()) {
        if (!each.me) {
            now << each.name;
        }
    }
    const QStringList before = std::exchange(around, now);
    if (state != State::Hosting && state != State::Joined) {
        return;
    }
    for (const QString& each : now) {
        if (!before.contains(each)) {
            emit Came(each);
        }
    }
    for (const QString& each : before) {
        if (!now.contains(each)) {
            emit Gone(each);
        }
    }
}

void Online::Set(State next) {
    state = next;
    g_working = next != State::Off;
    emit Changed();
}

void Online::Host(const QString& wanted, bool open) {
    if (state != State::Off) {
        return;
    }
    const auto room = Network::GetRoom().lock();
    if (!room) {
        return;
    }
    name = NameFor(wanted);
    target = {};
    target.secret = secret;
    target.port = static_cast<u16>(port);
    code.clear();
    warning.clear();
    names_tried = 0;
    if (!room->Create(name.toStdString(), "", "", target.port, target.Password(), MostPlayers,
                      name.toStdString())) {
        emit Failed(L("The room can't be opened: port %1 is taken on this computer.",
                      "Impossible d'ouvrir le salon : le port %1 est déjà pris sur cet ordinateur.")
                        .arg(port));
        return;
    }
    hosting = true;
    through.reset();
    seen = false;
    look.start(300);
    QStringList home;
    for (const QHostAddress& each : PortOpener::Addresses()) {
        home << each.toString();
    }
    hub->Open({.kind = Hub::Kind::Room,
               .open = open,
               .port = target.port,
               .home = home,
               .word = QString::fromStdString(target.Password()),
               .most = MostPlayers});
    Set(State::Opening);
    addresses = {QStringLiteral("127.0.0.1")};
    Try();
    opener.Open(target.port, [this](const PortOpener::Result& result) {
        if (!hosting) {
            return;
        }
        const quint32 local = result.local.toIPv4Address();
        target.inside = static_cast<u8>(local);
        const quint32 home = result.home.toIPv4Address();
        target.address = {static_cast<u8>(home >> 24), static_cast<u8>(home >> 16),
                          static_cast<u8>(home >> 8), static_cast<u8>(home)};
        code = QString::fromStdString(target.Text());
        if (home == 0) {
            warning = L("No internet: only the players of this home can come.",
                        "Pas d'internet : seuls les joueurs de ce logement peuvent venir.");
        } else if (result.shared) {
            warning = L("Your internet provider shares your address with others: nobody can come "
                        "to you. Join a friend's room instead.",
                        "Votre fournisseur partage votre adresse avec d'autres abonnés : personne "
                        "ne peut venir chez vous. Rejoignez plutôt le salon d'un ami.");
        } else if (!result.opened) {
            warning = L("Your router didn't open the way (UPnP is off?). In its settings, send UDP "
                        "port %1 to %2, or join a friend's room instead.",
                        "Votre box n'a pas ouvert le passage (UPnP désactivé ?). Dans ses "
                        "réglages, redirigez le port UDP %1 vers %2, ou rejoignez plutôt le salon "
                        "d'un ami.")
                          .arg(port)
                          .arg(result.local.toString());
        }
        LOG_INFO(Frontend, "Online: room open, router {}, shared address {}", result.opened,
                 result.shared);
        emit Changed();
    });
}

void Online::Join(const QString& text, const QString& wanted) {
    if (state != State::Off) {
        return;
    }
    const auto found = OnlineCode::From(text.toStdString());
    if (!found) {
        emit Failed(L("This code isn't right: a letter is wrong or missing.",
                      "Ce code n'est pas bon : une lettre est fausse ou manque."));
        return;
    }
    target = *found;
    through.reset();
    name = NameFor(wanted);
    names_tried = 0;
    warning.clear();
    code = QString::fromStdString(target.Text());
    addresses.clear();
    if (target.address != std::array<u8, 4>{}) {
        addresses << QHostAddress{static_cast<quint32>(target.address[0]) << 24 |
                                  static_cast<quint32>(target.address[1]) << 16 |
                                  static_cast<quint32>(target.address[2]) << 8 | target.address[3]}
                         .toString();
    }
    // Then as if the room were in the same home.
    for (const QHostAddress& each : PortOpener::Addresses()) {
        addresses << QHostAddress{(each.toIPv4Address() & 0xffffff00u) | target.inside}.toString();
    }
    addresses.removeDuplicates();
    Set(State::Joining);
    Try();
}

void Online::JoinThrough(const Hub::Target& to, const QString& wanted) {
    if (state != State::Off) {
        return;
    }
    through = to;
    name = NameFor(wanted);
    names_tried = 0;
    warning.clear();
    code.clear();
    addresses.clear();
    Set(State::Joining);
    Try();
}

void Online::Try() {
    const auto member = Network::GetRoomMember().lock();
    if (through && member) {
        std::thread{[member, meet = hub->MeetAt(*through), nick = name.toStdString()] {
            member->Leave();
            member->JoinThrough(nick, meet);
        }}.detach();
        return;
    }
    if (addresses.empty() || !member) {
        return;
    }
    // Waits for the room for some seconds.
    std::thread{[member, address = addresses.front().toStdString(), nick = name.toStdString(),
                 to = target.port, password = target.Password()] {
        member->Leave(); // Its only line is busy after an attempt nobody answered.
        member->Join(nick, address.c_str(), to, 0, Network::NoPreferredIP, password);
    }}.detach();
}

void Online::OnState(int now) {
    using Member = Network::RoomMember::State;
    const auto reached = static_cast<Member>(now);
    if (state == State::Off) {
        // Given up while it was still asking.
        if (const auto member = Network::GetRoomMember().lock();
            member && (reached == Member::Joined || reached == Member::Moderator)) {
            member->Leave();
        }
        return;
    }
    if (reached == Member::Joined || reached == Member::Moderator) {
        if (!hosting) {
            PlayedWith(code);
        }
        Set(hosting ? State::Hosting : State::Joined);
    }
}

void Online::OnError(int value) {
    using Error = Network::RoomMember::Error;
    if (state == State::Off) {
        return;
    }
    const auto error = static_cast<Error>(value);
    if (error == Error::NameCollision && names_tried < 3) {
        ++names_tried;
        name = name.left(17) + QStringLiteral("-%1").arg(names_tried + 1);
        Try();
        return;
    }
    if (error == Error::CouldNotConnect && addresses.size() > 1) {
        addresses.removeFirst();
        Try();
        return;
    }
    QString why;
    switch (error) {
    case Error::CouldNotConnect:
    case Error::UnknownError:
        why = L("Nobody answers: the room is closed, or its router lets nobody in.",
                "Personne ne répond : le salon est fermé, ou sa box ne laisse entrer personne.");
        break;
    case Error::LostConnection:
        why = L("The room is gone.", "Le salon s'est arrêté.");
        break;
    case Error::RoomIsFull:
        why = L("The room is full.", "Le salon est complet.");
        break;
    case Error::WrongVersion:
        why = L("The other player has another version of the emulator.",
                "L'autre joueur a une autre version de l'émulateur.");
        break;
    case Error::WrongPassword:
        why = L("This code is an old one: ask for the new one.",
                "Ce code est ancien : demandez le nouveau.");
        break;
    case Error::HostKicked:
    case Error::HostBanned:
        why = L("The host has put you out.", "L'hôte vous a fait sortir.");
        break;
    default:
        why = L("The room can't be joined.", "Impossible de rejoindre le salon.");
        break;
    }
    Leave();
    emit Failed(why);
}

void Online::Leave() {
    if (state == State::Off) {
        return;
    }
    const auto member = Network::GetRoomMember().lock();
    const bool was_hosting = hosting;
    hosting = false;
    look.stop();
    if (was_hosting) {
        hub->Close();
    }
    opener.Close();
    if (member && member->GetState() != Network::RoomMember::State::Joining) {
        member->Leave();
    }
    if (const auto room = Network::GetRoom().lock(); room && was_hosting) {
        room->Destroy();
    }
    code.clear();
    warning.clear();
    around.clear();
    Set(State::Off);
}

std::vector<Online::Member> Online::Members() const {
    std::vector<Member> out;
    const auto member = Network::GetRoomMember().lock();
    if (!member || !member->IsConnected()) {
        return out;
    }
    const std::string me = member->GetNickname();
    for (const auto& each : member->GetMemberInformation()) {
        out.push_back({QString::fromStdString(each.nickname),
                       QString::fromStdString(each.game_info.name), each.game_info.id,
                       QString::fromStdString(each.game_info.version),
                       each.nickname == me});
    }
    return out;
}

void Online::KeepFriend(const QString& text, const QString& friend_name) {
    const auto found = OnlineCode::From(text.toStdString());
    if (!found) {
        emit Failed(L("This code isn't right: a letter is wrong or missing.",
                      "Ce code n'est pas bon : une lettre est fausse ou manque."));
        return;
    }
    const QString clean = QString::fromStdString(found->Text());
    // A friend whose address has changed keeps the same secret.
    const auto same = std::ranges::find_if(friends, [&](const Friend& each) {
        const auto known = OnlineCode::From(each.code.toStdString());
        return known && known->secret == found->secret;
    });
    if (same != friends.end()) {
        same->code = clean;
        if (!friend_name.isEmpty()) {
            same->name = friend_name;
        }
    } else {
        friends.push_back({friend_name, clean, 0});
    }
    Save();
    emit Changed();
}

void Online::PlayedWith(const QString& with) {
    for (Friend& each : friends) {
        if (each.code == with) {
            each.last = QDateTime::currentSecsSinceEpoch();
            Save();
        }
    }
}

void Online::ForgetFriend(const QString& gone) {
    std::erase_if(friends, [&](const Friend& each) { return each.code == gone; });
    Save();
    emit Changed();
}

void Online::Load() {
    QFile from{file};
    QJsonObject all;
    if (from.open(QIODevice::ReadOnly)) {
        all = QJsonDocument::fromJson(from.readAll()).object();
    }
    const QByteArray kept = QByteArray::fromHex(all[QStringLiteral("secret")].toString().toLatin1());
    if (kept.size() == 3) {
        std::copy(kept.begin(), kept.end(), secret.begin());
    } else {
        const quint32 random = QRandomGenerator::system()->generate();
        secret = {static_cast<u8>(random), static_cast<u8>(random >> 8),
                  static_cast<u8>(random >> 16)};
    }
    port = all[QStringLiteral("port")].toInt(Network::DefaultRoomPort);
    for (const auto& value : all[QStringLiteral("friends")].toArray()) {
        const QJsonObject each = value.toObject();
        friends.push_back({each[QStringLiteral("name")].toString(),
                           each[QStringLiteral("code")].toString(),
                           static_cast<qint64>(each[QStringLiteral("last")].toDouble())});
    }
    if (kept.size() != 3) {
        Save();
    }
}

void Online::Save() const {
    QJsonArray list;
    for (const Friend& each : friends) {
        list.append(QJsonObject{{QStringLiteral("name"), each.name},
                                {QStringLiteral("code"), each.code},
                                {QStringLiteral("last"), static_cast<double>(each.last)}});
    }
    const QByteArray kept{reinterpret_cast<const char*>(secret.data()),
                          static_cast<qsizetype>(secret.size())};
    const QJsonObject all{{QStringLiteral("secret"), QString::fromLatin1(kept.toHex())},
                          {QStringLiteral("port"), port},
                          {QStringLiteral("friends"), list}};
    QSaveFile to{file};
    if (to.open(QIODevice::WriteOnly)) {
        to.write(QJsonDocument{all}.toJson());
        to.commit();
    }
}
