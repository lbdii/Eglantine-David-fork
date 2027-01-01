// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "common/logging.h"
#include "common/thread.h"
#include "network/six.h"

namespace Network {
namespace {
using Clock = std::chrono::steady_clock;
constexpr std::array<char, 4> Hole{static_cast<char>(0xEE), 'E', 'G', 'L'}; ///< See punch.cpp
constexpr size_t MostLines = 24;

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket None = INVALID_SOCKET;
using Length = int;
void Close(Socket s) {
    closesocket(s);
}
void Prepare(Socket s) {
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
    // Without this, a port that isn't open there makes the next read here fail.
    BOOL off = FALSE;
    DWORD bytes = 0;
    WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &off, sizeof(off), nullptr, 0, &bytes, nullptr, nullptr);
}
int Poll(std::vector<WSAPOLLFD>& all, int ms) {
    return WSAPoll(all.data(), static_cast<ULONG>(all.size()), ms);
}
using PollEntry = WSAPOLLFD;
#else
using Socket = int;
constexpr Socket None = -1;
using Length = socklen_t;
void Close(Socket s) {
    close(s);
}
void Prepare(Socket s) {
    fcntl(s, F_SETFL, O_NONBLOCK);
}
int Poll(std::vector<pollfd>& all, int ms) {
    return poll(all.data(), all.size(), ms);
}
using PollEntry = pollfd;
#endif

Socket Open(int family) {
    const Socket s = socket(family, SOCK_DGRAM, IPPROTO_UDP);
    if (s != None) {
        Prepare(s);
        const int room = 1 << 20;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&room), sizeof(room));
        setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&room), sizeof(room));
    }
    return s;
}

std::optional<sockaddr_in6> AddressOf(const Endpoint& from) {
    sockaddr_in6 out{};
    out.sin6_family = AF_INET6;
    out.sin6_port = htons(from.port);
    if (from.port == 0 || inet_pton(AF_INET6, from.ip.c_str(), &out.sin6_addr) != 1) {
        return std::nullopt;
    }
    return out;
}

bool Same(const sockaddr_in6& a, const sockaddr_in6& b) {
    return a.sin6_port == b.sin6_port && std::memcmp(&a.sin6_addr, &b.sin6_addr, 16) == 0;
}

/// The address this computer uses towards the internet: nothing is sent to learn it.
/// EDEN_NX2_SIX, for tests: that one, or 0 for no IPv6.
std::optional<std::string> OwnAddress() {
    if (const char* const own = std::getenv("EDEN_NX2_SIX")) {
        return own[0] == '0' ? std::nullopt : std::optional<std::string>{own};
    }
    const Socket s = Open(AF_INET6);
    if (s == None) {
        return std::nullopt;
    }
    std::optional<std::string> out;
    const auto there = AddressOf({"2606:4700:4700::1111", 443});
    sockaddr_in6 mine{};
    Length size = sizeof(mine);
    if (connect(s, reinterpret_cast<const sockaddr*>(&*there), sizeof(*there)) == 0 &&
        getsockname(s, reinterpret_cast<sockaddr*>(&mine), &size) == 0 &&
        (mine.sin6_addr.s6_addr[0] & 0xE0) == 0x20) { // Not one of the home only
        const u8* const byte = mine.sin6_addr.s6_addr;
        const bool tunnel = (byte[0] == 0x20 && byte[1] == 0x02) || // 6to4, Teredo: they lead nowhere
                            (byte[0] == 0x20 && byte[1] == 0x01 && byte[2] == 0 && byte[3] == 0);
        std::array<char, 64> text{};
        if (!tunnel && inet_ntop(AF_INET6, &mine.sin6_addr, text.data(), text.size()) != nullptr) {
            out = text.data();
        }
    }
    Close(s);
    return out;
}
} // Anonymous namespace

struct SixWay::Impl {
    /// Another player, and the socket that stands for them at this computer's ENet host.
    struct Line {
        sockaddr_in6 there{};
        Socket here{None};
        std::optional<sockaddr_in> enet; ///< Known at once at a host's, by its first word at a guest's
        Clock::time_point heard{};
        bool kept{}; ///< A guest's
    };
    struct Target {
        sockaddr_in6 address;
        Clock::time_point until;
    };

    Endpoint mine;
    Socket six{None};
    u16 enet_port{}; ///< 0 for a guest
    std::mutex mutex;
    std::vector<Line> lines;
    std::vector<Target> targets;
    std::jthread thread;
#ifdef _WIN32
    bool library{};
#endif

    ~Impl() {
        if (thread.joinable()) {
            thread.request_stop();
            thread.join();
        }
        for (const Line& each : lines) {
            Close(each.here);
        }
        if (six != None) {
            Close(six);
        }
#ifdef _WIN32
        if (library) {
            WSACleanup();
        }
#endif
    }

    bool Start(u16 port) {
#ifdef _WIN32
        WSADATA data;
        library = WSAStartup(MAKEWORD(2, 2), &data) == 0;
#endif
        const auto address = OwnAddress();
        if (!address) {
            return false;
        }
        six = Open(AF_INET6);
        if (six == None) {
            return false;
        }
        const int on = 1;
        setsockopt(six, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&on), sizeof(on));
        sockaddr_in6 any{};
        any.sin6_family = AF_INET6;
        any.sin6_port = htons(port);
        Length size = sizeof(any);
        if (bind(six, reinterpret_cast<const sockaddr*>(&any), sizeof(any)) != 0 ||
            getsockname(six, reinterpret_cast<sockaddr*>(&any), &size) != 0) {
            return false;
        }
        mine = {*address, ntohs(any.sin6_port)};
        enet_port = port;
        thread = std::jthread([this](std::stop_token stop) { Work(stop); });
        return true;
    }

    /// `mutex` held. Each home gets an address of this computer of its own, always the same: the
    /// rooms put somebody out by the address.
    Line* Add(const sockaddr_in6& there) {
        if (lines.size() >= MostLines) {
            const auto oldest = std::ranges::min_element(lines, {}, &Line::heard);
            if (oldest->kept || Clock::now() - oldest->heard < std::chrono::seconds{10}) {
                return nullptr;
            }
            Close(oldest->here);
            lines.erase(oldest);
        }
        Line line{.there = there, .here = Open(AF_INET), .heard = Clock::now()};
        if (line.here == None) {
            return nullptr;
        }
        sockaddr_in local{};
        local.sin_family = AF_INET;
        u32 mix = 2166136261u;
        for (size_t i = 0; i < 8; ++i) {
            mix = (mix ^ there.sin6_addr.s6_addr[i]) * 16777619u;
        }
        local.sin_addr.s_addr = htonl(enet_port == 0 ? 0x7F000001u
                                                     : 0x7F000000u | (mix % 0xFFFF00u + 0x100u));
        if (bind(line.here, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
            local.sin_addr.s_addr = htonl(0x7F000001u); // Where only this one can be used
            if (bind(line.here, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
                Close(line.here);
                return nullptr;
            }
        }
        if (enet_port != 0) {
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(enet_port);
            to.sin_addr.s_addr = htonl(0x7F000001u);
            line.enet = to;
        }
        lines.push_back(line);
        return &lines.back();
    }

    void Work(std::stop_token stop) {
        Common::SetCurrentThreadName("SixWay");
        std::array<char, 65536> data;
        std::vector<PollEntry> waiting;
        auto next_hole = Clock::now();
        while (!stop.stop_requested()) {
            waiting.clear();
            waiting.push_back({.fd = six, .events = POLLIN, .revents = 0});
            {
                std::scoped_lock lock{mutex};
                for (const Line& each : lines) {
                    waiting.push_back({.fd = each.here, .events = POLLIN, .revents = 0});
                }
            }
            Poll(waiting, 20);
            std::scoped_lock lock{mutex};
            const auto now = Clock::now();
            for (int i = 0; i < 256; ++i) {
                sockaddr_in6 from{};
                Length size = sizeof(from);
                const auto got = recvfrom(six, data.data(), data.size(), 0,
                                          reinterpret_cast<sockaddr*>(&from), &size);
                if (got < 0) {
                    break;
                }
                if (got == Hole.size() && std::memcmp(data.data(), Hole.data(), got) == 0) {
                    continue;
                }
                const auto it = std::ranges::find_if(
                    lines, [&](const Line& each) { return Same(each.there, from); });
                Line* const line = it != lines.end() ? &*it : enet_port != 0 ? Add(from) : nullptr;
                if (line != nullptr && line->enet) {
                    line->heard = now;
                    sendto(line->here, data.data(), got, 0,
                           reinterpret_cast<const sockaddr*>(&*line->enet), sizeof(*line->enet));
                }
            }
            for (Line& line : lines) {
                for (int i = 0; i < 256; ++i) {
                    sockaddr_in from{};
                    Length size = sizeof(from);
                    const auto got = recvfrom(line.here, data.data(), data.size(), 0,
                                              reinterpret_cast<sockaddr*>(&from), &size);
                    if (got < 0) {
                        break;
                    }
                    if (enet_port == 0) {
                        line.enet = from;
                    }
                    sendto(six, data.data(), got, 0,
                           reinterpret_cast<const sockaddr*>(&line.there), sizeof(line.there));
                }
            }
            if (now >= next_hole) {
                next_hole = now + std::chrono::milliseconds{100};
                std::erase_if(targets, [now](const Target& each) { return each.until < now; });
                for (const Target& each : targets) {
                    sendto(six, Hole.data(), Hole.size(), 0,
                           reinterpret_cast<const sockaddr*>(&each.address), sizeof(each.address));
                }
            }
        }
    }
};

SixWay::SixWay(std::unique_ptr<Impl> impl_) : impl{std::move(impl_)} {}

SixWay::~SixWay() = default;

std::unique_ptr<SixWay> SixWay::ForHost(u16 port) {
    auto impl = std::make_unique<Impl>();
    if (!impl->Start(port)) {
        return nullptr;
    }
    LOG_INFO(Network, "IPv6: a way in too");
    return std::unique_ptr<SixWay>{new SixWay{std::move(impl)}};
}

std::unique_ptr<SixWay> SixWay::ForGuest() {
    auto impl = std::make_unique<Impl>();
    return impl->Start(0) ? std::unique_ptr<SixWay>{new SixWay{std::move(impl)}} : nullptr;
}

const Endpoint& SixWay::Mine() const {
    return impl->mine;
}

void SixWay::Towards(const Endpoint& other) {
    const auto address = AddressOf(other);
    std::scoped_lock lock{impl->mutex};
    if (address && impl->targets.size() < 16) {
        impl->targets.push_back({*address, Clock::now() + std::chrono::seconds{6}});
    }
}

std::optional<Endpoint> SixWay::Through(const Endpoint& host) {
    const auto address = AddressOf(host);
    if (!address) {
        return std::nullopt;
    }
    std::scoped_lock lock{impl->mutex};
    Impl::Line* const line = impl->Add(*address);
    if (line == nullptr) {
        return std::nullopt;
    }
    line->kept = true;
    sockaddr_in local{};
    Length size = sizeof(local);
    if (getsockname(line->here, reinterpret_cast<sockaddr*>(&local), &size) != 0) {
        return std::nullopt;
    }
    return Endpoint{"127.0.0.1", ntohs(local.sin_port)};
}

} // namespace Network
