// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <future>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QSslSocket>
#include <QHostAddress>
#include <QtEndian>

#include "common/logging.h"
#include "yuzu/home/hub.h"

namespace {
/// The server of this fork; hub.json ("server") or EDEN_NX2_HUB can name another. Empty: none yet.
constexpr const char* DefaultServer =
    "wss://eglantine-salons.eglantine-david-fork.workers.dev";
constexpr int Version = 1;
constexpr qsizetype MostIn = 256 << 10;

QString Clean(const QString& code) {
    QString out;
    for (QChar letter : code.toUpper()) {
        letter = letter == QLatin1Char{'O'} ? QLatin1Char{'0'}
                 : letter == QLatin1Char{'I'} || letter == QLatin1Char{'L'} ? QLatin1Char{'1'}
                                                                            : letter;
        if (letter.isLetterOrNumber()) {
            out += letter;
        }
    }
    return out;
}

/// The same as the server makes from the key.
QString IdOf(const QString& key) {
    const QByteArray digest =
        QCryptographicHash::hash(key.toLatin1(), QCryptographicHash::Sha256);
    QString out;
    for (int i = 0; i < 12; ++i) {
        out += QLatin1Char{"0123456789ABCDEFGHJKMNPQRSTVWXYZ"[digest[i] & 31]};
    }
    return out;
}

QJsonValue ToJson(const Hub::Game& game) {
    if (game.program_id == 0) {
        return QJsonValue::Null;
    }
    return QJsonObject{
        {QStringLiteral("id"),
         QStringLiteral("%1").arg(game.program_id, 16, 16, QLatin1Char{'0'}).toUpper()},
        {QStringLiteral("title"), game.title},
    };
}

Hub::Game GameFrom(const QJsonValue& value) {
    const QJsonObject all = value.toObject();
    return {all[QStringLiteral("title")].toString().left(60),
            all[QStringLiteral("id")].toString().toULongLong(nullptr, 16)};
}

Hub::Kind KindFrom(const QJsonValue& value) {
    return value.toString() == QStringLiteral("share") ? Hub::Kind::Share : Hub::Kind::Room;
}

QJsonValue ToJson(const std::optional<Network::Endpoint>& at) {
    if (!at) {
        return QJsonValue::Null;
    }
    return QJsonObject{{QStringLiteral("ip"), QString::fromStdString(at->ip)},
                       {QStringLiteral("port"), at->port}};
}

std::optional<Network::Endpoint> EndpointFrom(
    const QJsonValue& value,
    QAbstractSocket::NetworkLayerProtocol kind = QAbstractSocket::IPv4Protocol) {
    const QJsonObject all = value.toObject();
    const QHostAddress ip{all[QStringLiteral("ip")].toString()};
    const int port = all[QStringLiteral("port")].toInt();
    if (ip.protocol() != kind || !ip.scopeId().isEmpty() || port < 1 || port > 65535) {
        return std::nullopt;
    }
    return Network::Endpoint{ip.toString().toStdString(), static_cast<u16>(port)};
}
} // Anonymous namespace

Hub::Hub(const QString& folder, QObject* parent)
    : QObject{parent}, file{folder + QStringLiteral("/hub.json")} {
    QFile from{file};
    QJsonObject all;
    if (from.open(QIODevice::ReadOnly)) {
        all = QJsonDocument::fromJson(from.readAll()).object();
    }
    QString server = all[QStringLiteral("server")].toString();
    if (const char* const other = std::getenv("EDEN_NX2_HUB")) {
        server = QString::fromUtf8(other);
    }
    url = QUrl{server.isEmpty() ? QString::fromLatin1(DefaultServer) : server};
    if (url.scheme() != QStringLiteral("wss") && url.scheme() != QStringLiteral("ws")) {
        url.clear();
    }
    enabled = all[QStringLiteral("enabled")].toBool();
    key = all[QStringLiteral("key")].toString();
    if (key.size() != 32) {
        std::array<quint32, 4> random;
        QRandomGenerator::system()->fillRange(random.data(), random.size());
        key = QString::fromLatin1(
            QByteArray{reinterpret_cast<const char*>(random.data()), sizeof(random)}.toHex());
    }
    own_id = IdOf(key);
    for (const QJsonValue& value : all[QStringLiteral("friends")].toArray()) {
        const QJsonObject each = value.toObject();
        friends.push_back({.id = each[QStringLiteral("id")].toString(),
                           .name = each[QStringLiteral("name")].toString()});
    }

    again.setSingleShot(true);
    connect(&again, &QTimer::timeout, this, &Hub::Connect);
    ping.setInterval(45'000);
    connect(&ping, &QTimer::timeout, this, [this] {
        Frame(1, "ping"); // Answered without waking the server up
        if (!silent.isActive()) {
            silent.start();
        }
    });
    silent.setSingleShot(true);
    silent.setInterval(20'000);
    connect(&silent, &QTimer::timeout, this, &Hub::Drop);
    look_limit.setSingleShot(true);
    connect(&look_limit, &QTimer::timeout, this, [this] {
        if (const auto then = std::exchange(looking, {})) {
            then({.error = QStringLiteral("silent")});
        }
    });
    if (enabled) {
        again.start(2500);
    }
}

Hub::~Hub() {
    blockSignals(true);
    enabled = false;
    Drop();
}

QString Hub::Spaced(const QString& code) {
    QString out;
    for (qsizetype i = 0; i < code.size(); ++i) {
        if (i != 0 && i % 4 == 0) {
            out += QLatin1Char{'-'};
        }
        out += code[i];
    }
    return out;
}

void Hub::Save() const {
    QJsonArray list;
    for (const Friend& each : friends) {
        list.append(QJsonObject{{QStringLiteral("id"), each.id}, {QStringLiteral("name"), each.name}});
    }
    QFile from{file};
    QJsonObject all;
    if (from.open(QIODevice::ReadOnly)) { // Keeps what isn't ours ("server")
        all = QJsonDocument::fromJson(from.readAll()).object();
        from.close();
    }
    all[QStringLiteral("enabled")] = enabled;
    all[QStringLiteral("key")] = key;
    all[QStringLiteral("friends")] = list;
    QSaveFile to{file};
    if (to.open(QIODevice::WriteOnly)) {
        to.write(QJsonDocument{all}.toJson());
        to.commit();
    }
}

void Hub::Enable(bool on) {
    if (on != enabled) {
        enabled = on;
        Save();
    }
    if (!on) {
        again.stop();
        Drop();
    } else if (socket == nullptr) {
        tries = 0;
        Connect();
    }
}

void Hub::Connect() {
    if (socket != nullptr || !enabled || !Available()) {
        return;
    }
    in.clear();
    pieces.clear();
    upgraded = false;
    socket = new QSslSocket{this};
    const bool safe = url.scheme() == QStringLiteral("wss");
    const auto ask = [this] {
        std::array<quint32, 4> random;
        QRandomGenerator::system()->fillRange(random.data(), random.size());
        const QByteArray nonce =
            QByteArray{reinterpret_cast<const char*>(random.data()), sizeof(random)}.toBase64();
        accept = QCryptographicHash::hash(QByteArray{nonce + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"},
                                          QCryptographicHash::Sha1)
                     .toBase64();
        socket->write("GET /v1 HTTP/1.1\r\nHost: " + url.authority().toUtf8() +
                      "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13"
                      "\r\nUser-Agent: Eglantine\r\nSec-WebSocket-Key: " +
                      nonce + "\r\n\r\n");
    };
    connect(socket, safe ? &QSslSocket::encrypted : &QSslSocket::connected, this, ask);
    connect(socket, &QSslSocket::readyRead, this, &Hub::Read);
    connect(socket, &QSslSocket::disconnected, this, &Hub::Drop, Qt::QueuedConnection);
    connect(socket, &QSslSocket::errorOccurred, this, &Hub::Drop, Qt::QueuedConnection);
    silent.start();
    if (safe) {
        socket->connectToHostEncrypted(url.host(), static_cast<quint16>(url.port(443)));
    } else {
        socket->connectToHost(url.host(), static_cast<quint16>(url.port(80)));
    }
}

void Hub::Drop() {
    if (socket == nullptr) {
        return;
    }
    socket->disconnect(this);
    socket->abort();
    socket->deleteLater();
    socket = nullptr;
    ping.stop();
    silent.stop();
    id.clear();
    room_code.clear();
    rooms.clear();
    for (Friend& each : friends) {
        each = {.id = each.id, .name = each.name};
    }
    if (enabled) { // 5 s, then twice as long each time, up to 5 minutes
        again.start((std::min)(5000 << (std::min)(tries++, 6), 300'000) +
                    static_cast<int>(QRandomGenerator::global()->bounded(2000)));
    }
    emit Changed();
}

void Hub::Read() {
    in += socket->read(MostIn);
    if (!upgraded) {
        const qsizetype end = in.indexOf("\r\n\r\n");
        if (end < 0) {
            return in.size() > 16384 ? Drop() : void();
        }
        const QByteArray head = in.left(end);
        in.remove(0, end + 4);
        if (!head.startsWith("HTTP/1.1 101") || !head.contains(accept)) {
            LOG_WARNING(Frontend, "Rooms: the server doesn't answer as expected ({})",
                        head.left(40).toStdString());
            return Drop();
        }
        upgraded = true;
        silent.stop();
        ping.start();
        QJsonArray ids;
        for (const Friend& each : friends) {
            ids.append(each.id);
        }
        Say({{QStringLiteral("type"), QStringLiteral("hello")},
             {QStringLiteral("v"), Version},
             {QStringLiteral("key"), key},
             {QStringLiteral("name"), name},
             {QStringLiteral("friends"), ids}});
    }
    while (in.size() >= 2) {
        const auto* const data = reinterpret_cast<const quint8*>(in.constData());
        const bool last = (data[0] & 0x80) != 0;
        const int kind = data[0] & 15;
        quint64 size = data[1] & 127;
        qsizetype at_data = 2;
        if (size == 126) {
            if (in.size() < 4) {
                return;
            }
            size = qFromBigEndian<quint16>(data + 2);
            at_data = 4;
        } else if (size == 127) {
            if (in.size() < 10) {
                return;
            }
            size = qFromBigEndian<quint64>(data + 2);
            at_data = 10;
        }
        if ((data[1] & 128) != 0 || size > static_cast<quint64>(MostIn)) {
            return Drop();
        }
        if (in.size() < at_data + static_cast<qsizetype>(size)) {
            return;
        }
        const QByteArray body = in.mid(at_data, static_cast<qsizetype>(size));
        in.remove(0, at_data + static_cast<qsizetype>(size));
        silent.stop(); // Somebody is there.
        if (kind == 8) {
            return Drop();
        }
        if (kind == 9) {
            Frame(10, body);
            continue;
        }
        if (kind > 2) {
            continue;
        }
        pieces += body;
        if (pieces.size() > MostIn) {
            return Drop();
        }
        if (last) {
            const QByteArray whole = std::exchange(pieces, {});
            const QJsonDocument message = QJsonDocument::fromJson(whole);
            if (message.isObject()) {
                Take(message.object());
                if (socket == nullptr) {
                    return;
                }
            }
        }
    }
}

void Hub::Frame(int kind, const QByteArray& data) {
    if (socket == nullptr || !upgraded) {
        return;
    }
    QByteArray out;
    out += static_cast<char>(0x80 | kind);
    if (data.size() < 126) {
        out += static_cast<char>(0x80 | data.size());
    } else {
        out += static_cast<char>(0x80 | 126);
        out += static_cast<char>(data.size() >> 8);
        out += static_cast<char>(data.size());
    }
    std::array<char, 4> mask;
    const quint32 random = QRandomGenerator::global()->generate();
    std::memcpy(mask.data(), &random, 4);
    out.append(mask.data(), 4);
    for (qsizetype i = 0; i < data.size(); ++i) {
        out += static_cast<char>(data[i] ^ mask[static_cast<size_t>(i % 4)]);
    }
    socket->write(out);
}

void Hub::Say(const QJsonObject& message) {
    const QByteArray text = QJsonDocument{message}.toJson(QJsonDocument::Compact);
    if (text.size() < 4096) {
        Frame(1, text);
    }
}

void Hub::Take(const QJsonObject& all) {
    const QString type = all[QStringLiteral("type")].toString();
    const auto text = [&all](const char* what, int most = 60) {
        return all[QLatin1String{what}].toString().left(most);
    };
    const auto friend_from = [this](const QJsonObject& from) {
        const auto it = std::ranges::find(friends, from[QStringLiteral("id")].toString(),
                                          &Friend::id);
        if (it == friends.end()) {
            return;
        }
        it->online = from[QStringLiteral("online")].toBool();
        if (it->online) { // Their name of the day
            it->name = from[QStringLiteral("name")].toString().left(20);
        }
        it->game = GameFrom(from[QStringLiteral("game")]);
        const QJsonObject room = from[QStringLiteral("room")].toObject();
        it->in_room = !room.isEmpty();
        it->kind = KindFrom(room[QStringLiteral("kind")]);
        it->players = room[QStringLiteral("players")].toInt();
        it->most = room[QStringLiteral("most")].toInt();
    };
    if (type == QStringLiteral("welcome")) {
        id = text("id");
        tries = 0;
        LOG_INFO(Frontend, "Rooms: connected to the server");
        for (const QJsonValue& each : all[QStringLiteral("friends")].toArray()) {
            friend_from(each.toObject());
        }
        SayState();
        if (opening) {
            SayOpen();
        }
        Refresh();
    } else if (type == QStringLiteral("seen")) {
        for (Friend& each : friends) {
            each = {.id = each.id, .name = each.name};
        }
        for (const QJsonValue& each : all[QStringLiteral("friends")].toArray()) {
            friend_from(each.toObject());
        }
    } else if (type == QStringLiteral("friend")) {
        friend_from(all[QStringLiteral("friend")].toObject());
        Save();
    } else if (type == QStringLiteral("asked")) {
        const QString who = text("id");
        if (std::ranges::find(friends, who, &Friend::id) != friends.end()) {
            // Both have asked: that is a yes.
            Say({{QStringLiteral("type"), QStringLiteral("answer")}, {QStringLiteral("id"), who}});
            return;
        }
        if (std::ranges::find(asking, who, &Known::id) == asking.end() && asking.size() < 50) {
            asking.push_back({who, text("name", 20), {}, {}});
            emit Asked(who, asking.back().name);
        }
    } else if (type == QStringLiteral("invited")) {
        const Known who{text("id"), text("name", 20), GameFrom(all[QStringLiteral("game")]),
                        KindFrom(all[QStringLiteral("kind")])};
        Forget(who.id);
        invitations.push_back(who);
        emit Invited(who.id, who.name, who.game.title);
    } else if (type == QStringLiteral("opened")) {
        room_code = text("code", 8);
    } else if (type == QStringLiteral("rooms")) {
        rooms.clear();
        for (const QJsonValue& value : all[QStringLiteral("rooms")].toArray()) {
            const QJsonObject each = value.toObject();
            rooms.push_back({each[QStringLiteral("host")].toString(),
                             each[QStringLiteral("name")].toString().left(20),
                             KindFrom(each[QStringLiteral("kind")]),
                             GameFrom(each[QStringLiteral("game")]),
                             each[QStringLiteral("players")].toInt(),
                             each[QStringLiteral("most")].toInt()});
        }
    } else if (type == QStringLiteral("knock")) {
        if (const auto from = EndpointFrom(all[QStringLiteral("at")]); from && opening) {
            emit Knocked(*from);
        }
        if (const auto from =
                EndpointFrom(all[QStringLiteral("six")], QAbstractSocket::IPv6Protocol);
            from && opening) {
            emit Knocked(*from);
        }
        return;
    } else if (type == QStringLiteral("way") || (type == QStringLiteral("error") &&
                                                 text("to") == QStringLiteral("knock"))) {
        const auto then = std::exchange(looking, {});
        look_limit.stop();
        if (!then) {
            return;
        }
        Found found;
        if (type == QStringLiteral("error")) {
            found.error = text("why");
            return then(found);
        }
        found.kind = KindFrom(all[QStringLiteral("kind")]);
        found.name = text("name", 20);
        found.host = text("host", 12);
        found.way.password = text("word", 32).toStdString();
        const auto port = static_cast<u16>(all[QStringLiteral("port")].toInt());
        for (const QJsonValue& each : all[QStringLiteral("home")].toArray()) {
            const QHostAddress address{each.toString()};
            if (address.protocol() == QAbstractSocket::IPv4Protocol) {
                found.way.where.push_back({address.toString().toStdString(), port});
            }
        }
        if (const auto there = EndpointFrom(all[QStringLiteral("at")])) {
            found.way.where.push_back(*there);
        }
        if (const auto there =
                EndpointFrom(all[QStringLiteral("six")], QAbstractSocket::IPv6Protocol)) {
            found.way.where.push_back(*there);
        }
        return then(found);
    } else if (type == QStringLiteral("error")) {
        LOG_WARNING(Frontend, "Rooms: the server says \"{}\"", text("why").toStdString());
        if (text("why") == QStringLiteral("version")) { // Until the next version of the emulator
            enabled = false;
            Drop();
        }
        return;
    }
    emit Changed();
}

void Hub::SetName(const QString& now) {
    if (now != name) {
        name = now;
        SayState();
    }
}

void Hub::SetGame(const Game& now) {
    if (now.program_id != game.program_id) {
        game = now;
        SayState();
    }
}

void Hub::SayState() {
    if (!Connected()) {
        return;
    }
    Say({{QStringLiteral("type"), QStringLiteral("state")},
         {QStringLiteral("name"), name},
         {QStringLiteral("game"), ToJson(game)},
         {QStringLiteral("players"), opening ? opening->players : 1},
         {QStringLiteral("at"), ToJson(at)},
         {QStringLiteral("six"), ToJson(six)}});
}

void Hub::SayOpen() {
    QJsonArray home;
    for (const QString& each : opening->home) {
        home.append(each);
    }
    Say({{QStringLiteral("type"), QStringLiteral("open")},
         {QStringLiteral("kind"), opening->kind == Kind::Share ? QStringLiteral("share")
                                                               : QStringLiteral("room")},
         {QStringLiteral("public"), opening->open},
         {QStringLiteral("code"), room_code},
         {QStringLiteral("at"), ToJson(at)},
         {QStringLiteral("six"), ToJson(six)},
         {QStringLiteral("home"), home},
         {QStringLiteral("port"), opening->port},
         {QStringLiteral("word"), opening->word},
         {QStringLiteral("players"), opening->players},
         {QStringLiteral("most"), opening->most},
         {QStringLiteral("game"), ToJson(game)}});
}

void Hub::Open(const Opening& what) {
    opening = what;
    at.reset();
    six.reset();
    room_code.clear();
    if (Connected()) {
        SayOpen();
    }
}

void Hub::SetPlayers(int players) {
    if (opening && opening->players != players) {
        opening->players = players;
        SayState();
    }
}

void Hub::SetAt(const Network::Endpoint& now) {
    if (opening && at != now) {
        at = now;
        SayState();
    }
}

void Hub::SetSix(const std::optional<Network::Endpoint>& now) {
    if (opening && six != now) {
        six = now;
        SayState();
    }
}

void Hub::Close() {
    if (!opening) {
        return;
    }
    opening.reset();
    at.reset();
    six.reset();
    room_code.clear();
    if (Connected()) {
        Say({{QStringLiteral("type"), QStringLiteral("close")}});
    }
}

void Hub::Refresh() {
    if (Connected()) {
        Say({{QStringLiteral("type"), QStringLiteral("list")}});
    }
}

void Hub::Add(const QString& text, const QString& friend_name) {
    const QString who = Clean(text);
    if (who.size() != 12 || who == own_id) {
        return;
    }
    const bool asked = std::erase_if(asking, [&](const Known& each) { return each.id == who; }) > 0;
    if (std::ranges::find(friends, who, &Friend::id) == friends.end()) {
        friends.push_back({.id = who, .name = friend_name.left(20)});
        Save();
    }
    if (Connected()) {
        QJsonArray ids;
        for (const Friend& each : friends) {
            ids.append(each.id);
        }
        Say({{QStringLiteral("type"), QStringLiteral("friends")}, {QStringLiteral("friends"), ids}});
        if (asked) {
            Say({{QStringLiteral("type"), QStringLiteral("answer")}, {QStringLiteral("id"), who}});
        } else {
            Say({{QStringLiteral("type"), QStringLiteral("ask")}, {QStringLiteral("to"), who}});
        }
    }
    emit Changed();
}

void Hub::Remove(const QString& who) {
    std::erase_if(friends, [&](const Friend& each) { return each.id == who; });
    Save();
    QJsonArray ids;
    for (const Friend& each : friends) {
        ids.append(each.id);
    }
    if (Connected()) {
        Say({{QStringLiteral("type"), QStringLiteral("friends")}, {QStringLiteral("friends"), ids}});
    }
    emit Changed();
}

void Hub::Refuse(const QString& who) {
    std::erase_if(asking, [&](const Known& each) { return each.id == who; });
    if (Connected()) {
        Say({{QStringLiteral("type"), QStringLiteral("answer")}, {QStringLiteral("id"), who}});
    }
    emit Changed();
}

void Hub::Invite(const QString& who) {
    if (Connected()) {
        Say({{QStringLiteral("type"), QStringLiteral("invite")}, {QStringLiteral("id"), who}});
    }
}

void Hub::Forget(const QString& who) {
    std::erase_if(invitations, [&](const Known& each) { return each.id == who; });
}

void Hub::Look(const Target& target, const std::optional<Network::Endpoint>& mine,
               const std::optional<Network::Endpoint>& mine_six,
               std::function<void(const Found&)> then) {
    if (const auto before = std::exchange(looking, {})) {
        before({.error = QStringLiteral("silent")});
    }
    if (!Connected()) {
        return then({.error = QStringLiteral("silent")});
    }
    looking = std::move(then);
    look_limit.start(6000);
    QJsonObject message{{QStringLiteral("type"), QStringLiteral("knock")},
                        {QStringLiteral("at"), ToJson(mine)},
                        {QStringLiteral("six"), ToJson(mine_six)}};
    if (target.host.isEmpty()) {
        message[QStringLiteral("code")] = Clean(target.code);
    } else {
        message[QStringLiteral("host")] = target.host;
    }
    Say(message);
}

Network::Meet Hub::MeetAt(const Target& target) {
    return [hub = QPointer<Hub>{this}, target](const std::optional<Network::Endpoint>& mine,
                                                const std::optional<Network::Endpoint>& six) {
        auto answer = std::make_shared<std::promise<Network::Way>>();
        auto future = answer->get_future();
        if (hub == nullptr) {
            return Network::Way{};
        }
        QMetaObject::invokeMethod(
            hub.data(),
            [hub, target, mine, six, answer] {
                if (hub == nullptr) {
                    return answer->set_value({});
                }
                hub->Look(target, mine, six,
                          [answer](const Found& found) { answer->set_value(found.way); });
            },
            Qt::QueuedConnection);
        if (future.wait_for(std::chrono::seconds{8}) != std::future_status::ready) {
            return Network::Way{};
        }
        return future.get();
    };
}
