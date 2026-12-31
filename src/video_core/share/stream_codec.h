// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"

/// H.264 for the shared screen: each picture comes out as soon as it is in, none waits for another.
namespace VideoCore::Share {

class Encoder {
public:
    /// On the graphics card when it can, by the processor else. Null when nothing works. `only`: the
    /// one encoder to try (tests).
    [[nodiscard]] static std::unique_ptr<Encoder> Create(u32 width, u32 height, u32 kilobits,
                                                         const std::string& only = {});
    ~Encoder();

    struct Packet {
        std::vector<u8> data;
        bool key{};
    };
    /// Pixels: blue, green, red, nothing. `key`: a picture that needs no other.
    [[nodiscard]] std::vector<Packet> Encode(std::span<const u8> pixels, bool key);

    [[nodiscard]] const std::string& Name() const {
        return name;
    }
    [[nodiscard]] u32 Width() const {
        return width;
    }
    [[nodiscard]] u32 Height() const {
        return height;
    }

private:
    Encoder() = default;
    struct Impl;
    std::unique_ptr<Impl> impl;
    std::string name;
    u32 width{}, height{};
};

class Decoder {
public:
    Decoder();
    ~Decoder();

    struct Picture {
        std::vector<u8> pixels; ///< Blue, green, red, 255
        u32 width{}, height{};
    };
    /// False when no picture has come out. A damaged one gives nothing: ask for a key picture.
    /// `show`: false when it only serves the next ones (it is late), `out` is left alone.
    [[nodiscard]] bool Decode(std::span<const u8> data, Picture& out, bool show = true);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace VideoCore::Share
