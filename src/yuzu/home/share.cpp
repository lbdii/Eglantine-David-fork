// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QRandomGenerator>
#include <QSaveFile>

#include "audio_core/sink/sound_share.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "video_core/frame_tap.h"
#include "video_core/share/stream_codec.h"
#include "yuzu/home/share.h"

namespace {
using Clock = std::chrono::steady_clock;
using Network::Share::MaxGuests;
constexpr int DefaultPort = 24873; // Odd: Share::IsShare

QString L(const char* english, const char* french) {
    static const bool in_french = QLocale{}.language() == QLocale::French;
    return QString::fromUtf8(in_french ? french : english);
}

struct Quality {
    u32 height, kilobits;
};
/// Goes down when the pictures pile up on the way, up again when all has gone well for a while.
constexpr std::array<Quality, 6> Qualities{{
    {1080, 18000},
    {1080, 12000},
    {720, 8000},
    {720, 5000},
    {540, 3000},
    {360, 1500},
}};
constexpr size_t FirstQuality = 1;
} // Anonymous namespace

/// The host's side: pictures and sound out, controllers in.
struct Share::Sending {
    std::unique_ptr<Network::Share::Host> link;
    std::unique_ptr<AudioCore::Sink::SoundSender> sound;
    Hooks* hooks{};
    std::array<std::atomic<size_t>, MaxGuests> players{}; ///< Controller of each guest, 0 for none
    std::atomic<bool> key{};

    std::mutex mutex;
    std::condition_variable_any changed;
    std::vector<u8> pixels; ///< The newest picture, empty once taken
    u32 width{}, height{};
    std::jthread encoding, shaking;

    ~Sending() {
        Listen(false);
        for (std::jthread* const each : {&encoding, &shaking}) {
            if (each->joinable()) {
                each->request_stop();
                changed.notify_all();
                each->join();
            }
        }
        link->Close();
    }

    void Start() {
        encoding = std::jthread([this](std::stop_token stop) { Encode(stop); });
        shaking = std::jthread([this](std::stop_token stop) { Shake(stop); });
    }

    std::atomic<size_t> quality{FirstQuality};
    std::mutex tap_mutex;
    bool listening{};

    /// Nothing is taken from the game while nobody is there.
    void Listen(bool on) {
        {
            std::scoped_lock lock{tap_mutex};
            listening = on;
        }
        if (!on) {
            VideoCore::g_frame_tap.Set(0, {});
            sound.reset();
            return;
        }
        if (!sound) {
            sound = std::make_unique<AudioCore::Sink::SoundSender>(
                [this](std::span<const u8> packet) { link->SendSound(packet); });
        }
        Tap();
    }

    /// Again whenever the height wanted changes.
    void Tap() {
        std::scoped_lock tap_lock{tap_mutex};
        if (!listening) {
            return;
        }
        VideoCore::g_frame_tap.Set(Qualities[quality].height, [this](std::span<const u8> data,
                                                                     u32 w, u32 h) {
            {
                std::scoped_lock lock{mutex};
                pixels.assign(data.begin(), data.begin() + size_t{w} * h * 4);
                width = w;
                height = h;
            }
            changed.notify_one();
        });
    }

    void Encode(std::stop_token stop) {
        Common::SetCurrentThreadName("ShareEncode");
        std::unique_ptr<VideoCore::Share::Encoder> encoder;
        std::vector<u8> now;
        size_t encoder_quality{};
        size_t best = 0; ///< No higher than this
        std::optional<Clock::time_point> behind_since;
        Clock::time_point calm_since = Clock::now(), last_key{};
        u32 taken = 0, left_out = 0;
        double spent = 0.0, worst = 0.0;
        auto told = Clock::now();
        std::chrono::seconds calm{15}; // Longer each time the way up was wrong
        // Another quality needs another encoder, which AMD's driver takes 0.4 s to make: the one in
        // use goes on meanwhile.
        std::future<std::unique_ptr<VideoCore::Share::Encoder>> making;
        size_t next_quality = 0;
        Clock::time_point settled{}; ///< Pictures of the size before may still come until then
        const auto change = [&](size_t to, u32 w, u32 h) {
            next_quality = to;
            // A window lower than that is sent as it is.
            const u32 aim = Qualities[to].height, was = Qualities[quality].height;
            const u32 to_h = aim == was || (aim > was && h < was) ? h
                             : aim < was                          ? (std::min)(aim, h)
                                                                  : aim;
            const u32 to_w = to_h == h ? w : (w * to_h / h) & ~1u;
            making = std::async(std::launch::async, [=] {
                return VideoCore::Share::Encoder::Create(to_w, to_h, Qualities[to].kilobits);
            });
        };
        while (!stop.stop_requested()) {
            u32 w, h;
            {
                std::unique_lock lock{mutex};
                if (!changed.wait(lock, stop, [this] { return !pixels.empty(); })) {
                    return;
                }
                now.swap(pixels);
                pixels.clear();
                w = width;
                h = height;
            }
            const auto time = Clock::now();
            bool renewed = false;
            if (making.valid() &&
                making.wait_for(std::chrono::seconds{0}) == std::future_status::ready) {
                auto made = making.get();
                const bool other_size = Qualities[next_quality].height != Qualities[quality].height;
                quality = next_quality;
                if (made) {
                    encoder = std::move(made);
                    encoder_quality = quality;
                    renewed = true;
                }
                if (other_size) {
                    settled = time + std::chrono::milliseconds{300};
                    Tap();
                }
            }
            if (encoder && time < settled && (encoder->Width() != w || encoder->Height() != h)) {
                key = true;
                continue;
            }
            const Quality aim = Qualities[quality];
            // What the line takes in 120 ms, at least two pictures.
            const size_t most = (std::max)(size_t{aim.kilobits} * 1000 / 8 * 120 / 1000,
                                           size_t{40'000});
            if (link->Behind() > most) {
                calm_since = time;
                if (!behind_since) {
                    behind_since = time;
                } else if (time - *behind_since > std::chrono::milliseconds{250} &&
                           quality + 1 < Qualities.size() && !making.valid()) {
                    change(quality + 1, w, h);
                    behind_since.reset();
                    calm = (std::min)(calm * 2, std::chrono::seconds{240});
                    LOG_INFO(Frontend, "Shared screen: down to {}p at {} kbit/s",
                             Qualities[next_quality].height, Qualities[next_quality].kilobits);
                }
                ++left_out;
                key = key.load() || renewed;
                continue; // This one is left out: the next one will be right on time.
            }
            if (behind_since && time - *behind_since > std::chrono::seconds{1}) {
                behind_since.reset();
            }
            if (quality > best && time - calm_since > calm && !making.valid()) {
                change(quality - 1, w, h);
                calm_since = time;
                LOG_INFO(Frontend, "Shared screen: up to {}p at {} kbit/s",
                         Qualities[next_quality].height, Qualities[next_quality].kilobits);
            }
            bool want_key = key.load();
            if (!encoder || encoder->Width() != w || encoder->Height() != h ||
                encoder_quality != quality) {
                encoder.reset();
                encoder_quality = quality;
                encoder = VideoCore::Share::Encoder::Create(w, h, Qualities[quality].kilobits);
                if (!encoder) {
                    return;
                }
                if (encoder->Name() == "libx264" && quality < 2) {
                    // By the processor, which the game needs too.
                    best = 2;
                    quality = best;
                    Tap();
                }
                want_key = true;
            }
            // Those lost come in groups: one key picture is enough for them all.
            if (renewed) {
                want_key = true;
                last_key = {};
            }
            if (want_key && time - last_key < std::chrono::milliseconds{250}) {
                want_key = false;
            } else if (want_key) {
                key = false;
                last_key = time;
            }
            for (const auto& packet : encoder->Encode(now, want_key)) {
                link->SendPicture(packet.data, packet.key);
            }
            const auto end = Clock::now();
            const double ms = std::chrono::duration<double, std::milli>(end - time).count();
            ++taken;
            spent += ms;
            worst = (std::max)(worst, ms);
            if (end - told > std::chrono::seconds{10}) {
                LOG_INFO(Frontend,
                         "Shared screen: {:.1f} pictures/s {}x{} by {}, {:.1f} ms each (max {:.1f}), "
                         "{} left out, ping {} ms",
                         taken / std::chrono::duration<double>(end - told).count(), w, h,
                         encoder->Name(), spent / taken, worst, left_out, link->Ping(0));
                taken = left_out = 0;
                spent = worst = 0.0;
                told = end;
            }
        }
    }

    void Shake(std::stop_token stop) {
        Common::SetCurrentThreadName("ShareRumble");
        std::array<std::array<float, 2>, MaxGuests> before{};
        while (!stop.stop_requested()) {
            for (size_t i = 0; i < MaxGuests; ++i) {
                const size_t player = players[i];
                const std::array<float, 2> now =
                    player != 0 ? hooks->rumble(player) : std::array<float, 2>{};
                if (now != before[i]) {
                    link->SendRumble(i, now[0], now[1]);
                    before[i] = now;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{12});
        }
    }
};

/// A guest's side.
struct Share::Receiving {
    std::unique_ptr<Network::Share::Guest> link;
    std::unique_ptr<AudioCore::Sink::SoundReceiver> sound;
    Hooks* hooks{};
    std::function<void()> shown;

    struct Coming {
        std::vector<u8> data;
        bool key{};
    };
    std::mutex mutex;
    std::condition_variable_any changed;
    std::deque<Coming> coming;
    mutable std::mutex picture_mutex;
    QImage picture;
    std::jthread decoding, reading;

    ~Receiving() {
        link->Leave();
        for (std::jthread* const each : {&decoding, &reading}) {
            if (each->joinable()) {
                each->request_stop();
                changed.notify_all();
                each->join();
            }
        }
    }

    void Start() {
        decoding = std::jthread([this](std::stop_token stop) { Decode(stop); });
        reading = std::jthread([this](std::stop_token stop) { Read(stop); });
    }

    void Take(std::span<const u8> data, bool key) {
        {
            std::scoped_lock lock{mutex};
            if (key) { // Whatever still waits is of no use any more.
                coming.clear();
            }
            coming.push_back({{data.begin(), data.end()}, key});
        }
        changed.notify_one();
    }

    void Decode(std::stop_token stop) {
        Common::SetCurrentThreadName("ShareDecode");
        VideoCore::Share::Decoder decoder;
        VideoCore::Share::Decoder::Picture out;
        bool lost = true; ///< Nothing can be shown before a key picture
        // What this side saw, for the reports.
        auto told = Clock::now();
        auto last_shown = told;
        u32 seen = 0, asked = 0, skipped = 0;
        double longest = 0.0;
        const auto tell = [&](Clock::time_point time, bool always) {
            const double seconds = std::chrono::duration<double>(time - told).count();
            if (seconds < 10.0 && !(always && seen != 0)) {
                return;
            }
            LOG_INFO(Frontend,
                     "Shared screen: {:.1f} pictures/s shown {}x{}, longest wait {:.0f} ms, {} "
                     "skipped, {} new starts asked for, ping {} ms",
                     seen / (std::max)(seconds, 0.001), out.width, out.height, longest, skipped,
                     asked, link->Ping());
            seen = asked = skipped = 0;
            longest = 0.0;
            told = time;
        };
        SCOPE_EXIT {
            tell(Clock::now(), true);
        };
        while (!stop.stop_requested()) {
            Coming now;
            size_t left;
            {
                std::unique_lock lock{mutex};
                if (!changed.wait(lock, stop, [this] { return !coming.empty(); })) {
                    return;
                }
                now = std::move(coming.front());
                coming.pop_front();
                left = coming.size();
            }
            if (left > 60) { // This computer can't follow: begin again from a new one.
                std::scoped_lock lock{mutex};
                coming.clear();
                lost = true;
                ++asked;
                link->WantKey();
            }
            if (lost && !now.key) {
                continue;
            }
            const bool show = left < 2;
            if (!decoder.Decode(now.data, out, show)) {
                lost = true;
                ++asked;
                link->WantKey();
                continue;
            }
            lost = false;
            if (!show) {
                ++skipped;
                continue;
            }
            const auto time = Clock::now();
            if (seen != 0 || time - told > std::chrono::seconds{1}) {
                longest = (std::max)(
                    longest, std::chrono::duration<double, std::milli>(time - last_shown).count());
            }
            last_shown = time;
            ++seen;
            tell(time, false);
            const QImage view{out.pixels.data(), static_cast<int>(out.width),
                              static_cast<int>(out.height), QImage::Format_RGB32};
            QImage own = view.copy();
            {
                std::scoped_lock lock{picture_mutex};
                picture = std::move(own);
            }
            shown();
        }
    }

    void Read(std::stop_token stop) {
        Common::SetCurrentThreadName("SharePad");
        Pad before{};
        auto last = Clock::now();
        const auto start = last;
        while (!stop.stop_requested()) {
            Pad now = hooks->read();
            const auto time = Clock::now();
            // A lost one is made up for by the next: one goes every 40 ms even without a change.
            if (std::memcmp(&now, &before, sizeof(Pad)) != 0 ||
                time - last > std::chrono::milliseconds{40}) {
                before = now;
                last = time;
                now.time = static_cast<u32>(
                    std::chrono::duration_cast<std::chrono::microseconds>(time - start).count());
                link->SendPad(now);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{4});
        }
    }
};

Share::Share(const QString& folder, Hooks hooks_, Hub* hub_, QObject* parent)
    : QObject{parent}, file{folder + QStringLiteral("/share.json")}, hooks{std::move(hooks_)},
      hub{hub_} {
    connect(hub, &Hub::Knocked, this, [this](const Network::Endpoint& from) {
        if (sending) {
            sending->link->Towards(from);
        }
    });
    connect(&look, &QTimer::timeout, this, [this] {
        if (sending) {
            hub->SetSix(sending->link->MineSix());
        }
        const auto mine = sending ? sending->link->Mine() : std::nullopt;
        if (mine) {
            hub->SetAt(*mine);
            if (!std::exchange(seen, true)) {
                look.setInterval(10'000);
                LOG_INFO(Frontend, "Rooms: seen from the internet, port {}", mine->port);
                emit Changed();
            }
        }
    });
    QFile from{file};
    QJsonObject all;
    if (from.open(QIODevice::ReadOnly)) {
        all = QJsonDocument::fromJson(from.readAll()).object();
    }
    port = all[QStringLiteral("port")].toInt(DefaultPort);
    if (port < 1025 || port > 65535 || port % 2 == 0) {
        port = DefaultPort;
    }
    const QByteArray kept =
        QByteArray::fromHex(all[QStringLiteral("secret")].toString().toLatin1());
    if (kept.size() == 3) {
        std::ranges::copy(kept, secret.begin());
        return;
    }
    const quint32 random = QRandomGenerator::system()->generate();
    secret = {static_cast<u8>(random), static_cast<u8>(random >> 8),
              static_cast<u8>(random >> 16)};
    const QByteArray bytes{reinterpret_cast<const char*>(secret.data()), 3};
    QSaveFile to{file};
    if (to.open(QIODevice::WriteOnly)) {
        to.write(QJsonDocument{QJsonObject{{QStringLiteral("port"), port},
                                           {QStringLiteral("secret"),
                                            QString::fromLatin1(bytes.toHex())}}}
                     .toJson());
        to.commit();
    }
}

Share::~Share() {
    blockSignals(true);
    Leave();
}

void Share::Set(State next) {
    state = next;
    emit Changed();
}

void Share::Host(bool open) {
    if (state != State::Off) {
        return;
    }
    OnlineCode target;
    target.port = static_cast<u16>(port);
    target.secret = secret;
    const int now = ++session;
    const auto here = [this, now](auto what) {
        QMetaObject::invokeMethod(
            this,
            [this, now, what] {
                if (now == session) {
                    what();
                }
            },
            Qt::QueuedConnection);
    };
    auto next = std::make_unique<Sending>();
    Sending* const s = next.get();
    s->hooks = &hooks;
    s->link = std::make_unique<Network::Share::Host>(Network::Share::Host::Events{
        .came =
            [this, here](size_t guest, const std::string& name, u64 id) {
                here([this, guest, name, id] { Came(guest, QString::fromStdString(name), id); });
            },
        .left = [this, here](size_t guest) { here([this, guest] { Left(guest); }); },
        .pad =
            [this, s](size_t guest, const Pad& pad) {
                if (const size_t player = s->players[guest]) {
                    hooks.press(player, pad);
                }
            },
        .key_wanted = [s] { s->key = true; },
    });
    if (!s->link->Open(target.port, target.Password())) {
        emit Failed(L("The game can't be shared: port %1 is taken on this computer.",
                      "Impossible de partager : le port %1 est déjà pris sur cet ordinateur.")
                        .arg(port));
        return;
    }
    s->link->SetTitle(title.toStdString());
    s->Start();
    sending = std::move(next);
    code.clear();
    warning.clear();
    seen = false;
    look.start(300);
    QStringList home;
    for (const QHostAddress& each : PortOpener::Addresses()) {
        home << each.toString();
    }
    hub->Open({.kind = Hub::Kind::Share,
               .open = open,
               .port = target.port,
               .home = home,
               .word = QString::fromStdString(target.Password())});
    Set(State::Opening);
    opener.Open(target.port, [this, now, target](const PortOpener::Result& result) mutable {
        if (now != session) {
            return;
        }
        const quint32 home = result.home.toIPv4Address();
        target.inside = static_cast<u8>(result.local.toIPv4Address());
        target.address = {static_cast<u8>(home >> 24), static_cast<u8>(home >> 16),
                          static_cast<u8>(home >> 8), static_cast<u8>(home)};
        code = QString::fromStdString(target.Text());
        if (home == 0) {
            warning = L("No internet: only the players of this home can come.",
                        "Pas d'internet : seuls les joueurs de ce logement peuvent venir.");
        } else if (result.shared) {
            warning = L("Your internet provider shares your address with others: nobody can come "
                        "to you. Let a friend share the game instead.",
                        "Votre fournisseur partage votre adresse avec d'autres abonnés : personne "
                        "ne peut venir chez vous. Laissez plutôt un ami partager le jeu.");
        } else if (!result.opened) {
            warning = L("Your router didn't open the way (UPnP is off?). In its settings, send UDP "
                        "port %1 to %2.",
                        "Votre box n'a pas ouvert le passage (UPnP désactivé ?). Dans ses "
                        "réglages, redirigez le port UDP %1 vers %2.")
                          .arg(port)
                          .arg(result.local.toString());
        }
        Set(State::Hosting);
    });
}

void Share::Came(size_t guest, const QString& name, quint64 id) {
    size_t player = 0;
    // Back in their place; or somebody else takes it.
    if (!away.empty()) {
        auto it = std::ranges::find_if(
            away, [&](const Away& each) { return id != 0 && each.player.id == id; });
        if (it == away.end()) {
            it = std::ranges::find_if(away, [&](const Away& each) {
                return each.player.name == name.trimmed().left(20);
            });
        }
        if (it == away.end()) {
            it = away.begin();
        }
        player = it->player.player;
        away.erase(it);
    }
    for (size_t each = 1; each < 8 && player == 0; ++each) {
        const bool taken = std::ranges::any_of(
            guests, [each](const Player& other) { return other.player == each; });
        if (!taken && hooks.free(each)) {
            player = each;
        }
    }
    sending->Listen(true);
    if (player == 0) {
        return; // Watches only.
    }
    guests[guest] = {name.trimmed().left(20), player, 0, id};
    hooks.connect(player, true);
    sending->players[guest] = player;
    sending->link->SetPlayer(guest, player);
    hub->SetPlayers(1 + static_cast<int>(Players().size()));
    LOG_INFO(Frontend, "Shared screen: a guest holds controller {}", player + 1);
    emit PlayerCame(player, guests[guest].name);
    TellWaiting();
    emit Changed();
}

void Share::Left(size_t guest) {
    const Player gone = std::exchange(guests[guest], {});
    if (sending) {
        sending->players[guest] = 0;
        if (sending->link->Guests() == 0) {
            sending->Listen(false);
        }
    }
    if (gone.player == 0) {
        return;
    }
    hooks.press(gone.player, {}); // Nothing stays held down
    if (sending && state != State::Off && hooks.playing()) {
        LOG_INFO(Frontend, "Shared screen: the guest of controller {} went away", gone.player + 1);
        away.push_back({gone});
        hub->SetPlayers(1 + static_cast<int>(Players().size()));
        TellWaiting();
        emit Changed();
        return;
    }
    hooks.connect(gone.player, false);
    hub->SetPlayers(1 + static_cast<int>(Players().size()));
    emit PlayerLeft(gone.player, gone.name);
    emit Changed();
}

QStringList Share::Missing() const {
    QStringList names;
    for (const Away& each : away) {
        if (each.awaited) {
            names << each.player.name;
        }
    }
    return names;
}

void Share::TellWaiting() {
    if (sending) {
        sending->link->SetWaiting(Missing().join(QStringLiteral(", ")).toStdString());
    }
}

void Share::PutOut(size_t player) {
    const auto it = std::ranges::find(guests, player, &Player::player);
    if (player == 0 || !sending || it == guests.end()) {
        return;
    }
    const Player gone = std::exchange(*it, {}); // Left() then waits for nobody
    const auto guest = static_cast<size_t>(it - guests.begin());
    sending->players[guest] = 0;
    sending->link->PutOut(guest);
    hooks.press(player, {});
    hooks.connect(player, false);
    hub->SetPlayers(1 + static_cast<int>(Players().size()));
    emit PlayerLeft(player, gone.name);
    emit Changed();
}

void Share::GoOn() {
    for (Away& each : away) {
        each.awaited = false;
    }
    TellWaiting();
    emit Changed();
}

void Share::FreeAway() {
    for (const Away& each : std::exchange(away, {})) {
        hooks.connect(each.player.player, false);
        emit PlayerLeft(each.player.player, each.player.name);
    }
    TellWaiting();
}

void Share::Join(const QString& text, const QString& name) {
    if (state != State::Off) {
        return;
    }
    const auto target = OnlineCode::From(text.toStdString());
    if (!target) {
        emit Failed(L("This code isn't right: a letter is wrong or missing.",
                      "Ce code n'est pas bon : une lettre est fausse ou manque."));
        return;
    }
    Network::Way way{.password = target->Password()};
    const auto dotted = [](quint32 address) {
        return QHostAddress{address}.toString().toStdString();
    };
    auto& addresses = way.where;
    const u16 there = target->port;
    const quint32 home = quint32{target->address[0]} << 24 | quint32{target->address[1]} << 16 |
                         quint32{target->address[2]} << 8 | target->address[3];
    if (home != 0) {
        addresses.push_back({dotted(home), there});
    }
    for (const QHostAddress& each : PortOpener::Addresses()) { // As if in the same home
        const Network::Endpoint near{
            dotted((each.toIPv4Address() & 0xffffff00u) | target->inside), there};
        if (std::ranges::find(addresses, near) == addresses.end()) {
            addresses.push_back(near);
        }
    }
    code = QString::fromStdString(target->Text());
    way_back = [way] { return Network::Meet{[way](const auto&, const auto&) { return way; }}; };
    returning = 0;
    Begin(way_back(), name);
}

void Share::JoinThrough(const Hub::Target& target, const QString& name) {
    if (state == State::Off) {
        code.clear();
        way_back = [this, target] { return hub->MeetAt(target); };
        returning = 0;
        Begin(way_back(), name);
    }
}

void Share::Begin(Network::Meet meet, const QString& name) {
    my_name = name;
    const int now = ++session;
    const auto here = [this, now](auto what) {
        QMetaObject::invokeMethod(
            this,
            [this, now, what] {
                if (now == session) {
                    what();
                }
            },
            Qt::QueuedConnection);
    };
    receiving = std::make_unique<Receiving>();
    Receiving* const r = receiving.get();
    r->hooks = &hooks;
    r->shown = [this] { emit NewPicture(); };
    r->sound = std::make_unique<AudioCore::Sink::SoundReceiver>();
    r->link = std::make_unique<Network::Share::Guest>(Network::Share::Guest::Events{
        .in =
            [this, here](const std::string& playing) {
                here([this, playing] {
                    title = QString::fromStdString(playing);
                    returning = 0;
                    Set(State::Joined);
                });
            },
        .player =
            [this, here](size_t player) {
                here([this, player] {
                    me = player;
                    emit Changed();
                });
            },
        .title =
            [this, here](const std::string& playing) {
                here([this, playing] {
                    title = QString::fromStdString(playing);
                    emit Changed();
                });
            },
        .waiting =
            [this, here](const std::string& names) {
                here([this, names] {
                    waiting = QString::fromStdString(names);
                    emit Changed();
                });
            },
        .picture = [r](std::span<const u8> data, bool key) { r->Take(data, key); },
        .sound = [r](std::span<const u8> data) { r->sound->Take(data); },
        .rumble = [this](float low, float high) { hooks.shake(low, high); },
        .end = [this, here](Network::Share::Guest::End why) { here([this, why] { Ended(why); }); },
    });
    r->Start();
    title.clear();
    Set(State::Joining);
    while (my_id == 0) {
        my_id = QRandomGenerator::system()->generate64();
    }
    r->link->Join(std::move(meet), name.toStdString(), my_id);
}

void Share::Ended(Network::Share::Guest::End why) {
    using End = Network::Share::Guest::End;
    // A line that was cut is taken up again: the place is kept, and the host's game waits.
    if ((why == End::Lost || (why == End::NoAnswer && returning > 0)) &&
        returning < MostReturns) {
        return Retry();
    }
    QString text;
    switch (why) {
    case End::NoAnswer:
        text = L("Nobody answers: the game isn't shared any more, or its router lets nobody in.",
                 "Personne ne répond : la partie n'est plus partagée, ou sa box ne laisse entrer "
                 "personne.");
        break;
    case End::Refused:
        text = L("This code is an old one: ask for the new one.",
                 "Ce code est ancien : demandez le nouveau.");
        break;
    case End::OldVersion:
        text = L("You don't have the same version of Eglantine: update both.",
                 "Vous n'avez pas la même version d'Eglantine : mettez les deux à jour.");
        break;
    case End::Full:
        text = L("There are four players already.", "Il y a déjà quatre joueurs.");
        break;
    case End::Lost:
    case End::Closed:
        text = L("The game isn't shared any more.", "La partie n'est plus partagée.");
        break;
    }
    Leave();
    emit Failed(text);
}

void Share::Retry() {
    ++returning;
    const int now = ++session; // Nothing more from the line that was cut
    LOG_INFO(Frontend, "Shared screen: the line was cut, try {} to come back", returning);
    receiving.reset();
    hooks.shake(0.0f, 0.0f);
    waiting.clear();
    Set(State::Joining);
    QTimer::singleShot(returning == 1 ? 300 : 2000, this, [this, now] {
        if (now == session && way_back) {
            const QString playing = title;
            Begin(way_back(), my_name);
            title = playing;
        }
    });
}

void Share::Leave() {
    if (state == State::Off) {
        return;
    }
    ++session;
    opener.Close();
    look.stop();
    returning = 0;
    way_back = {};
    waiting.clear();
    if (sending) {
        hub->Close();
        state = State::Off; // Nobody is waited for any more.
        for (size_t i = 0; i < guests.size(); ++i) {
            Left(i);
        }
        FreeAway();
        sending.reset();
    }
    if (receiving) {
        receiving.reset();
        hooks.shake(0.0f, 0.0f);
        title.clear();
    }
    me = 0;
    code.clear();
    warning.clear();
    Set(State::Off);
}

void Share::SetTitle(const QString& now) {
    if (receiving || now == title) {
        return;
    }
    title = now;
    if (sending) {
        sending->link->SetTitle(title.toStdString());
        if (title.isEmpty() && !away.empty()) { // The game they left is over.
            FreeAway();
            emit Changed();
        }
    }
}

std::vector<Share::Player> Share::Players() const {
    std::vector<Player> out;
    for (size_t i = 0; i < guests.size(); ++i) {
        if (guests[i].player != 0) {
            out.push_back(guests[i]);
            out.back().ping = sending ? sending->link->Ping(i) : 0;
        }
    }
    return out;
}

quint32 Share::Ping() const {
    return receiving ? receiving->link->Ping() : 0;
}

QImage Share::Picture() const {
    if (!receiving) {
        return {};
    }
    std::scoped_lock lock{receiving->picture_mutex};
    return receiving->picture;
}
