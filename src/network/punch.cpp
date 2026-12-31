// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <thread>

#include "common/logging.h"
#include "common/thread.h"
#include "enet/enet.h"
#include "network/punch.h"

namespace Network {
namespace {
using Clock = std::chrono::steady_clock;
constexpr std::array<u8, 4> Hole{0xEE, 'E', 'G', 'L'}; ///< Means nothing to ENet
constexpr std::array<u8, 4> Cookie{0x21, 0x12, 0xA4, 0x42};

std::mutex g_mutex;
std::map<const ENetHost*, std::function<bool(const u8*, size_t)>> g_readers;

int Intercept(ENetHost* host, ENetEvent*) {
    const u8* const data = host->receivedData;
    const size_t size = host->receivedDataLength;
    if (size == Hole.size() && std::memcmp(data, Hole.data(), size) == 0) {
        return 1;
    }
    if (size < 20 || std::memcmp(data + 4, Cookie.data(), 4) != 0) {
        return 0;
    }
    std::scoped_lock lock{g_mutex};
    const auto it = g_readers.find(host);
    return it != g_readers.end() && it->second(data, size) ? 1 : 0;
}

/// Two that don't belong to each other; EDEN_NX2_STUN=address:port for tests.
std::vector<std::pair<std::string, u16>> Services() {
    if (const char* const own = std::getenv("EDEN_NX2_STUN")) {
        const std::string text{own};
        const size_t colon = text.find(':');
        if (colon != std::string::npos) {
            return {{text.substr(0, colon),
                     static_cast<u16>(std::strtoul(text.c_str() + colon + 1, nullptr, 10))}};
        }
    }
    return {{"stun.cloudflare.com", 3478}, {"stun.l.google.com", 19302}};
}

void SendRaw(ENetHost* host, const ENetAddress& to, const u8* data, size_t size) {
    ENetBuffer buffer;
    buffer.data = const_cast<u8*>(data);
    buffer.dataLength = size;
    enet_socket_send(host->socket, &to, &buffer, 1);
}
} // Anonymous namespace

struct Puncher::Impl {
    ENetHost* host{};
    std::array<u8, 12> number{}; ///< Of our questions
    mutable std::mutex mutex;
    std::condition_variable_any changed;
    std::optional<Endpoint> mine;
    struct Target {
        ENetAddress address;
        Clock::time_point until;
    };
    std::vector<Target> targets;
    std::jthread thread;

    bool Read(const u8* data, size_t size) {
        if (data[0] != 0x01 || data[1] != 0x01 ||
            std::memcmp(data + 8, number.data(), number.size()) != 0) {
            return false;
        }
        for (size_t at = 20; at + 4 <= size;) {
            const u32 kind = data[at] << 8 | data[at + 1];
            const size_t length = data[at + 2] << 8 | data[at + 3];
            const u8* const value = data + at + 4;
            if (at + 4 + length > size) {
                break;
            }
            const bool hidden = kind == 0x0020;
            if ((hidden || kind == 0x0001) && length >= 8 && value[1] == 0x01) {
                const auto byte = [&](size_t i, size_t of) {
                    return static_cast<u8>(value[i] ^ (hidden ? Cookie[of] : 0));
                };
                Endpoint found;
                found.port = static_cast<u16>(byte(2, 0) << 8 | byte(3, 1));
                for (size_t i = 0; i < 4; ++i) {
                    found.ip += (i != 0 ? "." : "") + std::to_string(byte(4 + i, i));
                }
                std::scoped_lock lock{mutex};
                if (mine != found) {
                    mine = std::move(found);
                }
                if (hidden) {
                    break;
                }
            }
            at += 4 + (length + 3) / 4 * 4;
        }
        return true;
    }

    void Work(std::stop_token stop) {
        Common::SetCurrentThreadName("Puncher");
        std::vector<ENetAddress> services;
        for (const auto& [name, port] : Services()) {
            ENetAddress address{};
            if (enet_address_set_host(&address, name.c_str()) == 0) {
                address.port = port;
                services.push_back(address);
            }
        }
        std::array<u8, 20> question{0x00, 0x01, 0x00, 0x00};
        std::ranges::copy(Cookie, question.begin() + 4);
        std::ranges::copy(number, question.begin() + 8);
        auto next_question = Clock::now();
        int asked = 0;
        while (!stop.stop_requested()) {
            const auto now = Clock::now();
            if (now >= next_question) {
                for (const ENetAddress& each : services) {
                    SendRaw(host, each, question.data(), question.size());
                }
                // Quickly until one has answered, then to keep the way open.
                const bool known = Mine().has_value();
                next_question = now + (known || ++asked > 12 ? std::chrono::milliseconds{15000}
                                                             : std::chrono::milliseconds{250});
            }
            std::unique_lock lock{mutex};
            std::erase_if(targets, [now](const Target& each) { return each.until < now; });
            for (const Target& each : targets) {
                SendRaw(host, each.address, Hole.data(), Hole.size());
            }
            const auto wait = targets.empty()
                                  ? (std::min)(next_question - now,
                                               Clock::duration{std::chrono::seconds{15}})
                                  : Clock::duration{std::chrono::milliseconds{100}};
            const size_t before = targets.size();
            changed.wait_for(lock, stop, wait, [&] { return targets.size() > before; });
        }
    }

    std::optional<Endpoint> Mine() const {
        std::scoped_lock lock{mutex};
        return mine;
    }
};

Puncher::Puncher(ENetHost* host) : impl{std::make_unique<Impl>()} {
    impl->host = host;
    std::random_device random;
    for (u8& each : impl->number) {
        each = static_cast<u8>(random());
    }
    {
        std::scoped_lock lock{g_mutex};
        g_readers[host] = [this](const u8* data, size_t size) { return impl->Read(data, size); };
    }
    host->intercept = Intercept;
    impl->thread = std::jthread([this](std::stop_token stop) { impl->Work(stop); });
}

Puncher::~Puncher() {
    impl->thread.request_stop();
    impl->changed.notify_all();
    impl->thread.join();
    impl->host->intercept = nullptr;
    std::scoped_lock lock{g_mutex};
    g_readers.erase(impl->host);
}

std::optional<Endpoint> Puncher::Mine() const {
    return impl->Mine();
}

void Puncher::Towards(const Endpoint& other) {
    ENetAddress address{};
    if (other.port == 0 || enet_address_set_host_ip(&address, other.ip.c_str()) != 0) {
        return;
    }
    address.port = other.port;
    {
        std::scoped_lock lock{impl->mutex};
        if (impl->targets.size() >= 16) {
            return;
        }
        impl->targets.push_back({address, Clock::now() + std::chrono::seconds{6}});
    }
    impl->changed.notify_all();
}

std::optional<Endpoint> WaitMine(ENetHost* host, const Puncher& puncher) {
    const auto limit = Clock::now() + std::chrono::milliseconds{2500};
    while (!puncher.Mine() && Clock::now() < limit) {
        ENetEvent event;
        if (enet_host_service(host, &event, 10) > 0 && event.type == ENET_EVENT_TYPE_RECEIVE) {
            enet_packet_destroy(event.packet);
        }
    }
    return puncher.Mine();
}

} // namespace Network
