// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "network/punch.h"

/// The way between a player who shares the screen and those who play on it from elsewhere: picture
/// and sound go to them, their controllers come back.
namespace Network::Share {

inline constexpr size_t MaxGuests = 3;

/// What a guest's controller does; sent whenever it changes and some times a second.
struct Pad {
    u64 buttons{};               ///< Core::HID::NpadButton
    std::array<s16, 4> sticks{}; ///< Left x, y, right x, y
    std::array<float, 3> gyro{}, accel{};
    u32 time{}; ///< Microseconds
};
static_assert(sizeof(Pad) == 48);

class Host {
public:
    /// All called on the link's own thread.
    struct Events {
        /// `id`: the same for the same player who comes back after the line was cut, 0 unknown.
        std::function<void(size_t guest, const std::string& name, u64 id)> came;
        std::function<void(size_t guest)> left;
        std::function<void(size_t guest, const Pad&)> pad;
        std::function<void()> key_wanted;
    };
    Host(Events events);
    ~Host();

    /// False when the port is taken.
    [[nodiscard]] bool Open(u16 port, const std::string& password);
    void Close();

    /// How the internet sees the host, and the way opened for a guest (Network::Puncher).
    [[nodiscard]] std::optional<Endpoint> Mine() const;
    [[nodiscard]] std::optional<Endpoint> MineSix() const; ///< By IPv6
    void Towards(const Endpoint& guest);

    void SendPicture(std::span<const u8> data, bool key);
    void SendSound(std::span<const u8> data);
    void SendRumble(size_t guest, float low, float high);
    /// This guest goes, and can't come back until Close.
    void PutOut(size_t guest);
    /// Tells a guest which controller it holds.
    void SetPlayer(size_t guest, size_t player);
    /// What is played, shown by the guests while there is no picture.
    void SetTitle(const std::string& title);
    /// Whom the paused game waits for, empty when it goes on.
    void SetWaiting(const std::string& names);

    [[nodiscard]] size_t Guests() const;
    /// Bytes of pictures on their way to the slowest guest.
    [[nodiscard]] size_t Behind() const;
    /// Milliseconds to that guest and back.
    [[nodiscard]] u32 Ping(size_t guest) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

class Guest {
public:
    /// Closed: by the host. Lost: the line was cut.
    enum class End { NoAnswer, Refused, OldVersion, Full, Closed, Lost };
    struct Events {
        std::function<void(const std::string& title)> in;
        std::function<void(size_t player)> player; ///< Its controller, from 1 for controller 2
        std::function<void(const std::string& title)> title;
        std::function<void(const std::string& names)> waiting; ///< See Host::SetWaiting
        std::function<void(std::span<const u8> data, bool key)> picture;
        std::function<void(std::span<const u8> data)> sound;
        std::function<void(float low, float high)> rumble;
        std::function<void(End why)> end;
    };
    Guest(Events events);
    ~Guest();

    /// Asks at all the addresses at once, for some seconds.
    void Join(std::vector<std::string> addresses, u16 port, const std::string& password,
              const std::string& name);
    /// Finds its way with the host's help, see Network::Puncher.
    void Join(Meet meet, const std::string& name, u64 id = 0);
    void Leave();

    void SendPad(const Pad& pad);
    void WantKey();
    [[nodiscard]] u32 Ping() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Network::Share
