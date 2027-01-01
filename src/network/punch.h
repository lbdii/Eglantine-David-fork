// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "common/common_types.h"

struct _ENetHost;

namespace Network {

/// Where something answers.
struct Endpoint {
    std::string ip;
    u16 port{};

    bool operator==(const Endpoint&) const = default;
};

/// Lets two players reach each other without a setting in their routers. A router lets in what comes
/// from where something has just been sent: each side learns how the internet sees it (STUN), is
/// told where the other one is, and sends towards it at the same time.
///
/// Works on the socket of an ENet host, which must live longer. The host has to be serviced for
/// the answers to be read.
class Puncher {
public:
    explicit Puncher(_ENetHost* host);
    ~Puncher();

    /// How the internet sees this socket; none until an answer has come.
    [[nodiscard]] std::optional<Endpoint> Mine() const;
    /// Sends there for some seconds, on a thread of its own.
    void Towards(const Endpoint& other);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

/// For a guest: told how the internet sees it, gives where to go, best first, and the password.
/// May take some seconds. Nowhere to go: `where` empty.
struct Way {
    std::vector<Endpoint> where; ///< By IPv6 too, see SixWay
    std::string password;
};
/// `mine`: by IPv4, `six`: by IPv6.
using Meet =
    std::function<Way(const std::optional<Endpoint>& mine, const std::optional<Endpoint>& six)>;

/// The guest's part before it connects: services the host while it waits for the answers.
[[nodiscard]] std::optional<Endpoint> WaitMine(_ENetHost* host, const Puncher& puncher);

} // namespace Network
