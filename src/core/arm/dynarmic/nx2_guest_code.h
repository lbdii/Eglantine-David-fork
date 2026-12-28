// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>

#include "common/common_types.h"

// Finds a known piece of a game's code whatever the version: an update moves code without changing
// most of it, so only what depends on where it is (branch and page distances) is left out of the
// comparison. A piece found twice, or not at all, is not used.
namespace Core::Nx2GuestCode {

/// The instruction without its distance.
constexpr u32 Fixed(u32 word) {
    if ((word & 0x7c000000) == 0x14000000) { // b, bl
        return word & 0xfc000000;
    }
    if ((word & 0xff000010) == 0x54000000 || (word & 0x7e000000) == 0x34000000) { // b.cond, cb(n)z
        return word & 0xff00001f;
    }
    if ((word & 0x7e000000) == 0x36000000) { // tb(n)z
        return word & 0xfff8001f;
    }
    if ((word & 0x1f000000) == 0x10000000) { // adr, adrp
        return word & 0x9f00001f;
    }
    return word;
}

/// Where a branch at `offset` goes.
constexpr std::optional<u32> Target(u32 word, u32 offset) {
    s32 distance = 0;
    if ((word & 0x7c000000) == 0x14000000) {
        distance = static_cast<s32>(word << 6) >> 6;
    } else if ((word & 0xff000010) == 0x54000000 || (word & 0x7e000000) == 0x34000000) {
        distance = static_cast<s32>(word << 8) >> 13;
    } else if ((word & 0x7e000000) == 0x36000000) {
        distance = static_cast<s32>(word << 13) >> 18;
    } else {
        return std::nullopt;
    }
    return offset + static_cast<u32>(distance * 4);
}

inline u32 WordAt(std::span<const u8> text, u64 offset) {
    u32 word = 0; // Not an instruction the callers look for.
    if (offset + sizeof(word) <= text.size()) {
        std::memcpy(&word, text.data() + offset, sizeof(word));
    }
    return word;
}

/// The offset of the only copy of `code`, whose instruction at `anchor` has no distance in it.
inline std::optional<u32> Find(std::span<const u8> text, std::span<const u32> code, u32 anchor) {
    std::optional<u32> found;
    const u32 wanted = code[anchor];
    const u64 size = code.size() * 4;
    for (u64 offset = 0; offset + size <= text.size(); offset += 4) {
        u32 word;
        std::memcpy(&word, text.data() + offset + anchor * 4, sizeof(word));
        if (word != wanted) [[likely]] {
            continue;
        }
        bool same = true;
        for (size_t i = 0; same && i < code.size(); ++i) {
            same = Fixed(WordAt(text, offset + i * 4)) == Fixed(code[i]);
        }
        if (same) {
            if (found) {
                return std::nullopt;
            }
            found = static_cast<u32>(offset);
        }
    }
    return found;
}

} // namespace Core::Nx2GuestCode
