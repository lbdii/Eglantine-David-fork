// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>

#include "common/common_types.h"

/// What a player gives to the others for them to come: where the room is and its password, as 18
/// letters and digits in groups of six. It stays the same as long as the address of the home does.
struct OnlineCode {
    std::array<u8, 4> address{}; ///< On the internet
    u16 port{};
    u8 inside{};                 ///< Last number of the address in the home, for a player there
    std::array<u8, 3> secret{};

    static constexpr std::string_view Letters = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    static constexpr size_t Bytes = 11, Length = 18;

    [[nodiscard]] static u8 Check(const std::array<u8, Bytes>& data) {
        u8 crc = 0x5A;
        for (size_t i = 0; i + 1 < Bytes; ++i) {
            crc ^= data[i];
            for (int bit = 0; bit < 8; ++bit) {
                crc = static_cast<u8>((crc << 1) ^ ((crc & 0x80) != 0 ? 0x07 : 0));
            }
        }
        return crc;
    }

    [[nodiscard]] std::string Text() const {
        std::array<u8, Bytes> data{address[0], address[1], address[2], address[3],
                                   static_cast<u8>(port >> 8), static_cast<u8>(port), inside,
                                   secret[0], secret[1], secret[2], 0};
        data[Bytes - 1] = Check(data);
        std::string out;
        for (size_t i = 0; i < Length; ++i) {
            u32 five = 0;
            for (size_t bit = i * 5; bit < i * 5 + 5; ++bit) {
                five = five << 1 |
                       (bit < Bytes * 8 ? (data[bit / 8] >> (7 - bit % 8)) & 1u : 0u);
            }
            if (i != 0 && i % 6 == 0) {
                out += '-';
            }
            out += Letters[five];
        }
        return out;
    }

    /// Whatever the case and the separators; O is taken for 0, I and L for 1. None when a letter is
    /// wrong or missing.
    [[nodiscard]] static std::optional<OnlineCode> From(std::string_view text) {
        std::array<u8, Bytes> data{};
        size_t count = 0;
        for (char letter : text) {
            if (letter == '-' || letter == ' ' || letter == '\n' || letter == '\r' ||
                letter == '\t') {
                continue;
            }
            if (letter >= 'a' && letter <= 'z') {
                letter = static_cast<char>(letter - 'a' + 'A');
            }
            letter = letter == 'O' ? '0' : letter == 'I' || letter == 'L' ? '1' : letter;
            const size_t five = Letters.find(letter);
            if (five == std::string_view::npos || count == Length) {
                return std::nullopt;
            }
            for (size_t bit = 0; bit < 5; ++bit) {
                const size_t at = count * 5 + bit;
                if (at < Bytes * 8 && ((five >> (4 - bit)) & 1) != 0) {
                    data[at / 8] |= static_cast<u8>(1u << (7 - at % 8));
                }
            }
            ++count;
        }
        if (count != Length || Check(data) != data[Bytes - 1]) {
            return std::nullopt;
        }
        return OnlineCode{{data[0], data[1], data[2], data[3]},
                          static_cast<u16>(data[4] << 8 | data[5]),
                          data[6],
                          {data[7], data[8], data[9]}};
    }

    [[nodiscard]] std::string Password() const {
        std::string out;
        for (const u8 byte : secret) {
            out += "0123456789abcdef"[byte >> 4];
            out += "0123456789abcdef"[byte & 15];
        }
        return out;
    }
};
