// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <optional>

#include "network/punch.h"

namespace Network {

/// The way by IPv6, for the providers who share one IPv4 address between homes: there nobody can
/// come in by IPv4, while each computer has an IPv6 address of its own. ENet only knows IPv4: the
/// datagrams go through a socket of this computer, on a thread of their own.
class SixWay {
public:
    ~SixWay();

    /// What comes by IPv6 on `port` goes to the ENet host that listens on the same port. Null
    /// without IPv6.
    [[nodiscard]] static std::unique_ptr<SixWay> ForHost(u16 port);
    /// Null without IPv6.
    [[nodiscard]] static std::unique_ptr<SixWay> ForGuest();

    /// Where the others find it.
    [[nodiscard]] const Endpoint& Mine() const;
    /// Sends there for some seconds: a router lets in what comes from where something went.
    void Towards(const Endpoint& other);
    /// A guest's: where its ENet host has to connect to, for that host.
    [[nodiscard]] std::optional<Endpoint> Through(const Endpoint& host);

private:
    struct Impl;
    explicit SixWay(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl;
};

[[nodiscard]] inline bool IsSix(const Endpoint& endpoint) {
    return endpoint.ip.find(':') != std::string::npos;
}

} // namespace Network
