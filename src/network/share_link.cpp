// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>

#include "common/logging.h"
#include "common/thread.h"
#include "enet/enet.h"
#include "network/share_link.h"
#include "network/six.h"

namespace Network::Share {
namespace {
constexpr u32 Magic = 0x53474c45; // "ELGS"
constexpr u8 Version = 1;
constexpr size_t MaxText = 64, MaxPacket = 4u << 20;

enum Channel : u8 { Control, Picture, Sound, Input, Channels };
enum class Kind : u8 { Hello, In, Refused, Title, KeyWanted, Rumble, Player, Waiting };

/// Told with the end of a line: the host closes it on purpose.
constexpr u32 OnPurpose = 1;

/// ENet is started once and for all by whoever comes first; its count allows for more.
struct Library {
    Library() {
        enet_initialize();
    }
    ~Library() {
        enet_deinitialize();
    }
};

class Writer {
public:
    explicit Writer(Kind kind) {
        Put(static_cast<u8>(kind));
    }
    template <typename T>
    Writer& Put(const T& value) {
        const auto* const from = reinterpret_cast<const u8*>(&value);
        data.insert(data.end(), from, from + sizeof(T));
        return *this;
    }
    Writer& Text(std::string text) {
        text.resize((std::min)(text.size(), MaxText));
        Put(static_cast<u8>(text.size()));
        data.insert(data.end(), text.begin(), text.end());
        return *this;
    }
    std::vector<u8> data;
};

/// Everything read is checked: it comes from the internet.
class Reader {
public:
    explicit Reader(std::span<const u8> data_) : data{data_} {}
    template <typename T>
    [[nodiscard]] bool Get(T& value) {
        if (data.size() < sizeof(T)) {
            return false;
        }
        std::memcpy(&value, data.data(), sizeof(T));
        data = data.subspan(sizeof(T));
        return true;
    }
    [[nodiscard]] bool Text(std::string& text) {
        u8 size{};
        if (!Get(size) || size > MaxText || data.size() < size) {
            return false;
        }
        text.assign(reinterpret_cast<const char*>(data.data()), size);
        data = data.subspan(size);
        return true;
    }

private:
    std::span<const u8> data;
};

[[nodiscard]] std::span<const u8> Bytes(const ENetPacket& packet) {
    return {packet.data, packet.dataLength};
}

/// Lost ones are neither sent again nor waited for.
constexpr u32 Loose = ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT;

void Send(ENetPeer* peer, Channel channel, std::span<const u8> data, u32 flags) {
    ENetPacket* const packet = enet_packet_create(data.data(), data.size(), flags);
    if (packet != nullptr && enet_peer_send(peer, channel, packet) < 0) {
        enet_packet_destroy(packet);
    }
}

void NoThrottle(ENetPeer* peer) {
    enet_peer_throttle_configure(peer, ENET_PEER_PACKET_THROTTLE_INTERVAL,
                                 ENET_PEER_PACKET_THROTTLE_SCALE, 0);
    enet_peer_timeout(peer, 0, 4000, 10000);
}
} // Anonymous namespace

struct Host::Impl {
    struct Place {
        ENetPeer* peer{};
        bool in{};
        bool started{}; ///< Has had a picture that needs no other
        u64 id{};
        std::atomic<size_t> behind{};
        std::atomic<u32> ping{};
    };
    struct Out {
        Channel channel;
        u32 flags;
        std::optional<size_t> guest; ///< None: all
        bool key{};
        std::vector<u8> data;
    };

    Library library;
    Events events;
    ENetHost* host{};
    std::unique_ptr<Puncher> puncher;
    std::unique_ptr<SixWay> six;
    std::string password;
    std::array<Place, MaxGuests> places;
    std::atomic<size_t> guests{};
    std::mutex mutex;
    std::deque<Out> outgoing;
    std::string title, waiting;
    std::vector<size_t> put_out;
    std::vector<u64> banned; ///< Of this thread only
    std::jthread thread;

    void Add(Out out) {
        std::scoped_lock lock{mutex};
        if (outgoing.size() < 512) {
            outgoing.push_back(std::move(out));
        }
    }

    void Work(std::stop_token stop) {
        Common::SetCurrentThreadName("ShareHost");
        std::deque<Out> now;
        while (!stop.stop_requested()) {
            ENetEvent event;
            int have = enet_host_service(host, &event, 1);
            while (have > 0) {
                Take(event);
                have = enet_host_check_events(host, &event);
            }
            std::vector<size_t> gone;
            {
                std::scoped_lock lock{mutex};
                now.swap(outgoing);
                gone.swap(put_out);
            }
            for (const size_t each : gone) {
                Place& place = places[each];
                if (place.peer == nullptr) {
                    continue;
                }
                if (place.id != 0) {
                    banned.push_back(place.id);
                }
                Send(place.peer, Control,
                     Writer{Kind::Refused}.Put(static_cast<u8>(Guest::End::Closed)).data,
                     ENET_PACKET_FLAG_RELIABLE);
                enet_peer_disconnect_later(place.peer, OnPurpose);
                place.peer = nullptr;
                place.in = place.started = false;
                --guests;
                events.left(each);
            }
            for (const Out& out : now) {
                for (size_t i = 0; i < places.size(); ++i) {
                    if (places[i].in && (!out.guest || *out.guest == i)) {
                        Pass(places[i], out);
                    }
                }
            }
            if (!now.empty()) {
                enet_host_flush(host);
                now.clear();
            }
            for (Place& place : places) {
                if (place.peer != nullptr) {
                    place.ping = place.peer->roundTripTime;
                }
            }
        }
        for (Place& place : places) {
            if (place.peer != nullptr) {
                enet_peer_disconnect_now(place.peer, OnPurpose);
                place.peer = nullptr;
            }
        }
        enet_host_flush(host);
    }

    void Pass(Place& place, const Out& out) {
        if (out.channel != Picture) {
            return Send(place.peer, out.channel, out.data, out.flags);
        }
        if (!place.started && !out.key) {
            return; // It could not be shown.
        }
        place.started = true;
        ENetPacket* const packet =
            enet_packet_create(out.data.data(), out.data.size(), out.flags);
        if (packet == nullptr) {
            return;
        }
        // Counted until the guest has all of it.
        place.behind += packet->dataLength;
        packet->userData = &place;
        packet->freeCallback = [](ENetPacket* gone) {
            static_cast<Place*>(gone->userData)->behind -= gone->dataLength;
        };
        if (enet_peer_send(place.peer, Picture, packet) < 0) {
            enet_packet_destroy(packet);
        }
    }

    [[nodiscard]] Place* Of(const ENetPeer* peer) {
        const auto it = std::ranges::find(places, peer, &Place::peer);
        return it == places.end() ? nullptr : &*it;
    }

    void Take(ENetEvent& event) {
        switch (event.type) {
        case ENET_EVENT_TYPE_CONNECT:
            NoThrottle(event.peer);
            return;
        case ENET_EVENT_TYPE_DISCONNECT:
            if (Place* const place = Of(event.peer)) {
                place->peer = nullptr;
                place->in = place->started = false;
                --guests;
                events.left(static_cast<size_t>(place - places.data()));
            }
            return;
        case ENET_EVENT_TYPE_RECEIVE:
            Read(event);
            enet_packet_destroy(event.packet);
            return;
        case ENET_EVENT_TYPE_NONE:
            return;
        }
    }

    void Read(const ENetEvent& event) {
        Reader reader{Bytes(*event.packet)};
        Place* const place = Of(event.peer);
        if (event.channelID == Input) {
            Pad pad;
            if (place != nullptr && reader.Get(pad)) {
                for (float& each : pad.gyro) {
                    each = std::isfinite(each) ? each : 0.0f;
                }
                for (float& each : pad.accel) {
                    each = std::isfinite(each) ? each : 0.0f;
                }
                events.pad(static_cast<size_t>(place - places.data()), pad);
            }
            return;
        }
        Kind kind{};
        if (event.channelID != Control || !reader.Get(kind)) {
            return;
        }
        if (kind == Kind::KeyWanted && place != nullptr) {
            return events.key_wanted();
        }
        if (kind != Kind::Hello || place != nullptr) {
            return;
        }
        u32 magic{};
        u8 version{};
        std::string word, name;
        const auto refuse = [&](Guest::End why) {
            Send(event.peer, Control, Writer{Kind::Refused}.Put(static_cast<u8>(why)).data,
                 ENET_PACKET_FLAG_RELIABLE);
            enet_peer_disconnect_later(event.peer, 0);
        };
        if (!reader.Get(magic) || magic != Magic || !reader.Get(version)) {
            return enet_peer_reset(event.peer);
        }
        if (version != Version) {
            return refuse(Guest::End::OldVersion);
        }
        if (!reader.Text(word) || !reader.Text(name) || word != password) {
            return refuse(Guest::End::Refused);
        }
        u64 id{};
        if (!reader.Get(id)) { // A version before the players could come back
            id = 0;
        }
        if (id != 0 && std::ranges::find(banned, id) != banned.end()) {
            return refuse(Guest::End::Closed);
        }
        // Back before this side saw that the line was cut: the one before is dead.
        for (Place& old : places) {
            if (old.peer != nullptr && id != 0 && old.id == id) {
                enet_peer_reset(old.peer);
                old.peer = nullptr;
                old.in = old.started = false;
                --guests;
                events.left(static_cast<size_t>(&old - places.data()));
            }
        }
        const auto it = std::ranges::find(places, nullptr, &Place::peer);
        if (it == places.end()) {
            return refuse(Guest::End::Full);
        }
        it->peer = event.peer;
        it->in = true;
        it->started = false;
        it->id = id;
        ++guests;
        const auto index = static_cast<size_t>(it - places.begin());
        std::string now, whom;
        {
            std::scoped_lock lock{mutex};
            now = title;
            whom = waiting;
        }
        Send(event.peer, Control,
             Writer{Kind::In}.Text(now).data,
             ENET_PACKET_FLAG_RELIABLE);
        if (!whom.empty()) {
            Send(event.peer, Control, Writer{Kind::Waiting}.Text(whom).data,
                 ENET_PACKET_FLAG_RELIABLE);
        }
        events.came(index, name, id);
        events.key_wanted();
    }
};

Host::Host(Events events) : impl{std::make_unique<Impl>()} {
    impl->events = std::move(events);
}

Host::~Host() {
    Close();
}

bool Host::Open(u16 port, const std::string& password) {
    Close();
    const ENetAddress address{.host = ENET_HOST_ANY, .port = port};
    impl->host = enet_host_create(&address, MaxGuests + 9, Channels, 0, 0);
    if (impl->host == nullptr) {
        return false;
    }
    impl->host->maximumPacketSize = MaxPacket; // For what goes out too
    // Only words and controllers come in.
    impl->host->maximumWaitingData = 64u << 10;
    impl->password = password;
    impl->puncher = std::make_unique<Puncher>(impl->host);
    impl->six = SixWay::ForHost(port);
    impl->thread = std::jthread([this](std::stop_token stop) { impl->Work(stop); });
    return true;
}

void Host::Close() {
    if (impl->thread.joinable()) {
        impl->thread.request_stop();
        impl->thread.join();
    }
    impl->puncher.reset();
    impl->six.reset();
    if (impl->host != nullptr) {
        enet_host_destroy(impl->host);
        impl->host = nullptr;
    }
    for (Impl::Place& place : impl->places) {
        place.peer = nullptr;
        place.in = place.started = false;
        place.behind = 0;
    }
    impl->guests = 0;
    impl->put_out.clear();
    impl->banned.clear();
    impl->outgoing.clear();
}

std::optional<Endpoint> Host::Mine() const {
    return impl->puncher ? impl->puncher->Mine() : std::nullopt;
}

std::optional<Endpoint> Host::MineSix() const {
    return impl->six ? std::optional{impl->six->Mine()} : std::nullopt;
}

void Host::Towards(const Endpoint& guest) {
    if (IsSix(guest)) {
        if (impl->six) {
            impl->six->Towards(guest);
        }
        return;
    }
    if (impl->puncher) {
        impl->puncher->Towards(guest);
    }
}

void Host::SendPicture(std::span<const u8> data, bool key) {
    std::vector<u8> all;
    all.reserve(data.size() + 1);
    all.push_back(key ? 1 : 0);
    all.insert(all.end(), data.begin(), data.end());
    impl->Add({Picture, ENET_PACKET_FLAG_RELIABLE, {}, key, std::move(all)});
}

void Host::SendSound(std::span<const u8> data) {
    impl->Add({Sound, Loose, {}, false, {data.begin(), data.end()}});
}

void Host::SendRumble(size_t guest, float low, float high) {
    impl->Add({Control, Loose, guest, false, Writer{Kind::Rumble}.Put(low).Put(high).data});
}

void Host::PutOut(size_t guest) {
    std::scoped_lock lock{impl->mutex};
    if (guest < impl->places.size()) {
        impl->put_out.push_back(guest);
    }
}

void Host::SetPlayer(size_t guest, size_t player) {
    impl->Add({Control, ENET_PACKET_FLAG_RELIABLE, guest, false,
               Writer{Kind::Player}.Put(static_cast<u8>(player)).data});
}

void Host::SetTitle(const std::string& title) {
    {
        std::scoped_lock lock{impl->mutex};
        impl->title = title;
    }
    impl->Add({Control, ENET_PACKET_FLAG_RELIABLE, {}, false, Writer{Kind::Title}.Text(title).data});
}

void Host::SetWaiting(const std::string& names) {
    {
        std::scoped_lock lock{impl->mutex};
        impl->waiting = names;
    }
    impl->Add({Control, ENET_PACKET_FLAG_RELIABLE, {}, false,
               Writer{Kind::Waiting}.Text(names).data});
}

size_t Host::Guests() const {
    return impl->guests;
}

size_t Host::Behind() const {
    size_t most = 0;
    for (const Impl::Place& place : impl->places) {
        most = (std::max)(most, place.behind.load());
    }
    return most;
}

u32 Host::Ping(size_t guest) const {
    return guest < impl->places.size() ? impl->places[guest].ping.load() : 0;
}

struct Guest::Impl {
    Library library;
    Events events;
    std::mutex mutex;
    std::optional<Pad> pad; ///< The newest one is enough.
    std::atomic<bool> key{};
    std::atomic<u32> ping{};
    std::jthread thread;
    u64 id{};

    void Work(std::stop_token stop, const Meet& meet, const std::string& name) {
        Common::SetCurrentThreadName("ShareGuest");
        ENetHost* const host =
            enet_host_create(nullptr, 8, Channels, 0, 0);
        if (host == nullptr) {
            return events.end(End::NoAnswer);
        }
        host->maximumPacketSize = MaxPacket;
        host->maximumWaitingData = MaxPacket * 2;
        End why = End::NoAnswer;
        {
            Puncher puncher{host};
            const auto six = SixWay::ForGuest();
            const auto mine = WaitMine(host, puncher);
            const Way way = meet(mine, six ? std::optional{six->Mine()} : std::nullopt);
            if (!stop.stop_requested()) {
                std::vector<Endpoint> where;
                for (const Endpoint& each : way.where) {
                    if (!IsSix(each)) {
                        puncher.Towards(each);
                        where.push_back(each);
                    } else if (six) {
                        six->Towards(each);
                        if (const auto through = six->Through(each)) {
                            where.push_back(*through);
                        }
                    }
                }
                Stay(stop, host, where, way.password, name, why);
            }
        }
        enet_host_destroy(host);
        if (!stop.stop_requested()) {
            events.end(why);
        }
    }

    /// All the addresses at once: the first that answers is the one.
    void Stay(std::stop_token stop, ENetHost* host, const std::vector<Endpoint>& addresses,
              const std::string& password, const std::string& name, End& why) {
        std::vector<ENetPeer*> asked;
        for (const Endpoint& each : addresses) {
            ENetAddress address{};
            address.port = each.port;
            if (enet_address_set_host(&address, each.ip.c_str()) != 0) {
                continue;
            }
            if (ENetPeer* const one = enet_host_connect(host, &address, Channels, 0)) {
                asked.push_back(one);
            }
        }
        if (asked.empty()) {
            return;
        }
        ENetPeer* peer{};
        const auto start = std::chrono::steady_clock::now();
        while (!stop.stop_requested()) {
            ENetEvent event;
            int have = enet_host_service(host, &event, 1);
            for (; have > 0; have = enet_host_check_events(host, &event)) {
                if (event.type == ENET_EVENT_TYPE_CONNECT) {
                    if (peer != nullptr) {
                        enet_peer_reset(event.peer);
                        continue;
                    }
                    peer = event.peer;
                    for (ENetPeer* const other : asked) {
                        if (other != peer) {
                            enet_peer_reset(other);
                        }
                    }
                    why = End::Lost;
                    NoThrottle(peer);
                    Send(peer, Control,
                         Writer{Kind::Hello}.Put(Magic).Put(Version).Text(password).Text(name).Put(id).data,
                         ENET_PACKET_FLAG_RELIABLE);
                } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
                    if (peer != nullptr) {
                        if (event.data == OnPurpose && why == End::Lost) {
                            why = End::Closed;
                        }
                        return;
                    }
                } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                    Read(event, why);
                    enet_packet_destroy(event.packet);
                }
            }
            if (peer == nullptr) {
                if (std::chrono::steady_clock::now() - start > std::chrono::seconds{8}) {
                    return;
                }
                continue;
            }
            std::optional<Pad> now;
            {
                std::scoped_lock lock{mutex};
                now.swap(pad);
            }
            if (now) {
                Send(peer, Input, {reinterpret_cast<const u8*>(&*now), sizeof(Pad)}, Loose);
            }
            if (key.exchange(false)) {
                Send(peer, Control, Writer{Kind::KeyWanted}.data, ENET_PACKET_FLAG_RELIABLE);
            }
            enet_host_flush(host);
            ping = peer->roundTripTime;
        }
        if (peer != nullptr) {
            enet_peer_disconnect_now(peer, 0);
            enet_host_flush(host);
        }
    }

    void Read(const ENetEvent& event, End& why) {
        const auto data = Bytes(*event.packet);
        if (event.channelID == Picture) {
            if (data.size() > 1) {
                events.picture(data.subspan(1), data[0] != 0);
            }
            return;
        }
        if (event.channelID == Sound) {
            return events.sound(data);
        }
        Reader reader{data};
        Kind kind{};
        if (event.channelID != Control || !reader.Get(kind)) {
            return;
        }
        u8 value{};
        std::string text;
        float low{}, high{};
        switch (kind) {
        case Kind::In:
            if (reader.Text(text)) {
                events.in(text);
            }
            break;
        case Kind::Player:
            if (reader.Get(value) && value < 8) {
                events.player(value);
            }
            break;
        case Kind::Refused:
            if (reader.Get(value) && value <= static_cast<u8>(End::Closed)) {
                why = static_cast<End>(value);
            }
            break;
        case Kind::Title:
            if (reader.Text(text)) {
                events.title(text);
            }
            break;
        case Kind::Waiting:
            if (reader.Text(text)) {
                events.waiting(text);
            }
            break;
        case Kind::Rumble:
            if (reader.Get(low) && reader.Get(high) && std::isfinite(low) && std::isfinite(high)) {
                events.rumble(std::clamp(low, 0.0f, 1.0f), std::clamp(high, 0.0f, 1.0f));
            }
            break;
        default:
            break;
        }
    }
};

Guest::Guest(Events events) : impl{std::make_unique<Impl>()} {
    impl->events = std::move(events);
}

Guest::~Guest() {
    Leave();
}

void Guest::Join(std::vector<std::string> addresses, u16 port, const std::string& password,
                 const std::string& name) {
    Way way{.password = password};
    for (std::string& each : addresses) {
        way.where.push_back({std::move(each), port});
    }
    Join([way = std::move(way)](const auto&, const auto&) { return way; }, name);
}

void Guest::Join(Meet meet, const std::string& name, u64 id) {
    Leave();
    impl->id = id;
    impl->thread = std::jthread([this, meet = std::move(meet), name](std::stop_token stop) {
        impl->Work(stop, meet, name);
    });
}

void Guest::Leave() {
    if (impl->thread.joinable()) {
        impl->thread.request_stop();
        impl->thread.join();
    }
}

void Guest::SendPad(const Pad& pad) {
    std::scoped_lock lock{impl->mutex};
    impl->pad = pad;
}

void Guest::WantKey() {
    impl->key = true;
}

u32 Guest::Ping() const {
    return impl->ping;
}

} // namespace Network::Share
