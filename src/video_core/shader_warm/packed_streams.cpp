// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>

#include <zlib.h>
#include <zstd.h>

#include "video_core/shader_warm/packed_streams.h"

namespace VideoCommon::ShaderWarm {
namespace {

using Bytes = std::span<const u8>;

constexpr size_t MostUnpacked = 512ULL << 20;
constexpr size_t LeastUnpacked = 256; ///< No shader fits in less.

u32 Little(Bytes data, size_t at) {
    u32 value{};
    if (at <= data.size() && data.size() - at >= 4) {
        std::memcpy(&value, data.data() + at, 4);
    }
    return value;
}

/// Unity's bundles are big endian.
u64 Big(Bytes data, size_t at, size_t size) {
    if (at > data.size() || data.size() - at < size) {
        return 0;
    }
    u64 value = 0;
    for (size_t i = 0; i < size; ++i) {
        value = value << 8 | data[at + i];
    }
    return value;
}

/// Appends an LZ4 block. It may refer to what `out` holds already, as the blocks of a frame do.
bool AppendLz4(Bytes packed, std::vector<u8>& out, size_t most) {
    size_t at = 0;
    const auto length = [&](size_t value) -> std::optional<size_t> {
        if (value != 15) {
            return value;
        }
        for (;;) {
            if (at >= packed.size()) {
                return std::nullopt;
            }
            const u8 more = packed[at++];
            value += more;
            if (more != 255) {
                return value;
            }
        }
    };
    while (at < packed.size()) {
        const u8 token = packed[at++];
        const auto literals = length(token >> 4);
        if (!literals || *literals > packed.size() - at || *literals > most - out.size()) {
            return false;
        }
        out.insert(out.end(), packed.begin() + static_cast<std::ptrdiff_t>(at),
                   packed.begin() + static_cast<std::ptrdiff_t>(at + *literals));
        at += *literals;
        if (at == packed.size()) {
            return true; // The last sequence has literals only.
        }
        if (packed.size() - at < 2) {
            return false;
        }
        const size_t back = size_t{packed[at]} | size_t{packed[at + 1]} << 8;
        at += 2;
        const auto match = length(token & 15);
        if (!match || back == 0 || back > out.size() || *match + 4 > most - out.size()) {
            return false;
        }
        const size_t from = out.size() - back, count = *match + 4;
        out.resize(out.size() + count);
        u8* const to = out.data() + out.size() - count;
        const u8* const source = out.data() + from;
        for (size_t i = 0; i < count; ++i) { // They may overlap.
            to[i] = source[i];
        }
    }
    return false;
}

struct Unpacker {
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> zstd{ZSTD_createDCtx(), &ZSTD_freeDCtx};
    z_stream zlib{};
    bool zlib_ready{};
    /// What came out of places that turned out to be none. Regular data, as in some textures, can
    /// look like an endless stream from every one of its bytes.
    u64 wasted{};
    static constexpr u64 MostWasted = 1ULL << 30;
    std::vector<u8> out;

    ~Unpacker() {
        if (zlib_ready) {
            inflateEnd(&zlib);
        }
    }

    /// Each returns the packed size, 0 when there is no such stream here.
    size_t Zstd(Bytes data) {
        const size_t packed = ZSTD_findFrameCompressedSize(data.data(), data.size());
        if (ZSTD_isError(packed) || ZSTD_getDictID_fromFrame(data.data(), packed) != 0) {
            return 0;
        }
        const u64 size = ZSTD_getFrameContentSize(data.data(), packed);
        if (size == ZSTD_CONTENTSIZE_ERROR) {
            return 0;
        }
        if (size != ZSTD_CONTENTSIZE_UNKNOWN) {
            if (size > MostUnpacked) {
                return 0;
            }
            out.resize(static_cast<size_t>(size));
            const size_t got =
                ZSTD_decompressDCtx(zstd.get(), out.data(), out.size(), data.data(), packed);
            return ZSTD_isError(got) || got != out.size() ? 0 : packed;
        }
        ZSTD_DCtx_reset(zstd.get(), ZSTD_reset_session_only);
        out.clear();
        ZSTD_inBuffer in{data.data(), packed, 0};
        for (size_t left = 1; left != 0;) {
            const size_t had = out.size();
            if (had >= MostUnpacked) {
                return 0;
            }
            out.resize(had + std::max<size_t>(had, 256 * 1024));
            ZSTD_outBuffer to{out.data() + had, out.size() - had, 0};
            const size_t before = in.pos;
            left = ZSTD_decompressStream(zstd.get(), &to, &in);
            out.resize(had + to.pos);
            if (ZSTD_isError(left) || (left != 0 && to.pos == 0 && in.pos == before)) {
                return 0;
            }
        }
        return packed;
    }

    size_t Zlib(Bytes data) {
        if (wasted > MostWasted) {
            return 0;
        }
        const size_t packed = TryZlib(data);
        wasted += packed == 0 ? out.size() : 0;
        return packed;
    }

    size_t TryZlib(Bytes data) {
        if (!zlib_ready) {
            if (inflateInit(&zlib) != Z_OK) {
                return 0;
            }
            zlib_ready = true;
        } else if (inflateReset(&zlib) != Z_OK) {
            return 0;
        }
        out.clear();
        size_t given = 0;
        for (int result = Z_OK; result != Z_STREAM_END;) {
            if (zlib.avail_in == 0 || given == 0) {
                const size_t part = std::min<size_t>(data.size() - given, 1ULL << 30);
                if (part == 0) {
                    return 0;
                }
                zlib.next_in = const_cast<Bytef*>(data.data() + given);
                zlib.avail_in = static_cast<uInt>(part);
                given += part;
            }
            const size_t had = out.size();
            if (had >= MostUnpacked) {
                return 0;
            }
            // Most places that look like one fail within some bytes: little is made ready for them.
            out.resize(had + std::clamp<size_t>(had, 4096, 16ULL << 20));
            zlib.next_out = out.data() + had;
            zlib.avail_out = static_cast<uInt>(out.size() - had);
            result = inflate(&zlib, Z_NO_FLUSH);
            out.resize(out.size() - zlib.avail_out);
            if (result != Z_OK && result != Z_STREAM_END) {
                return 0;
            }
        }
        return given - zlib.avail_in;
    }

    size_t Lz4Frame(Bytes data) {
        if (data.size() < 11) {
            return 0;
        }
        const u8 flags = data[4];
        if (flags >> 6 != 1 || (flags & 2) != 0 || (data[5] & 0x8F) != 0) {
            return 0;
        }
        size_t at = 6 + ((flags & 8) != 0 ? 8 : 0) + ((flags & 1) != 0 ? 4 : 0) + 1;
        out.clear();
        for (;;) {
            if (at > data.size() || data.size() - at < 4) {
                return 0;
            }
            const u32 word = Little(data, at);
            at += 4;
            if (word == 0) {
                break;
            }
            const size_t size = word & 0x7FFFFFFF;
            if (size > data.size() - at || size > (4U << 20)) {
                return 0;
            }
            const Bytes block = data.subspan(at, size);
            if ((word >> 31) != 0) {
                out.insert(out.end(), block.begin(), block.end());
            } else if (!AppendLz4(block, out, MostUnpacked)) {
                return 0;
            }
            at += size + ((flags & 16) != 0 ? 4 : 0);
        }
        at += (flags & 4) != 0 ? 4 : 0;
        return at <= data.size() ? at : 0;
    }

    /// The blocks of a bundle in one piece, which is how its files are laid out.
    size_t Unity(Bytes data) {
        const u64 version = Big(data, 8, 4);
        size_t at = 12;
        for (int i = 0; i < 2; ++i) { // The versions of the player and of the engine
            const size_t end = std::min(data.size(), at + 64);
            while (at < end && data[at] != 0) {
                ++at;
            }
            if (at >= end) {
                return 0;
            }
            ++at;
        }
        const u64 whole = Big(data, at, 8);
        const u64 packed_info = Big(data, at + 8, 4), info_size = Big(data, at + 12, 4);
        const u64 flags = Big(data, at + 16, 4);
        at += 20;
        if (version < 6 || version > 8 || whole > data.size() || whole < at ||
            packed_info > whole || info_size > (64U << 20)) {
            return 0;
        }
        if (version >= 7) {
            at = (at + 15) & ~size_t{15};
        }
        const auto unpack = [this](Bytes packed, u64 size, u32 kind, std::vector<u8>& to) {
            const size_t before = to.size();
            if (kind == 0) {
                to.insert(to.end(), packed.begin(), packed.end());
            } else if (kind == 2 || kind == 3) {
                // Each block by itself.
                part.clear();
                if (!AppendLz4(packed, part, static_cast<size_t>(size))) {
                    return false;
                }
                to.insert(to.end(), part.begin(), part.end());
            } else {
                return false; // LZMA: for downloads, not for what a cartridge holds
            }
            return to.size() - before == size;
        };
        const bool info_last = (flags & 0x80) != 0;
        const size_t info_at = info_last ? static_cast<size_t>(whole - packed_info) : at;
        if (info_at > whole || packed_info > whole - info_at) {
            return 0;
        }
        std::vector<u8> info;
        if (!unpack(data.subspan(info_at, static_cast<size_t>(packed_info)), info_size,
                    static_cast<u32>(flags & 0x3F), info)) {
            return 0;
        }
        if (!info_last) {
            at += static_cast<size_t>(packed_info);
        }
        if ((flags & 0x200) != 0) {
            at = (at + 15) & ~size_t{15};
        }
        const u64 blocks = Big(info, 16, 4);
        if (blocks > info.size() / 10) {
            return 0;
        }
        out.clear();
        for (u64 i = 0; i < blocks; ++i) {
            const size_t entry = 20 + static_cast<size_t>(i) * 10;
            const u64 size = Big(info, entry, 4), packed = Big(info, entry + 4, 4);
            const u32 kind = static_cast<u32>(Big(info, entry + 8, 2) & 0x3F);
            if (at > whole || packed > whole - at || out.size() + size > MostUnpacked ||
                !unpack(data.subspan(at, static_cast<size_t>(packed)), size, kind, out)) {
                return 0;
            }
            at += static_cast<size_t>(packed);
        }
        return static_cast<size_t>(whole);
    }

    std::vector<u8> part;
};

bool Is(Bytes data, size_t at, std::string_view text) {
    return data.size() - at >= text.size() &&
           std::memcmp(data.data() + at, text.data(), text.size()) == 0;
}

} // Anonymous namespace

void ForEachPackedStream(Bytes data, size_t starts, std::stop_token stop,
                         const std::function<void(Bytes)>& on_unpacked) {
    Unpacker unpacker;
    starts = std::min(starts, data.size());
    for (size_t at = 0; at < starts && data.size() - at >= 16;) {
        if ((at & 0xFFFF) == 0 && stop.stop_requested()) {
            return;
        }
        size_t packed = 0;
        switch (data[at]) {
        case 0x28:
            if (Is(data, at, "\x28\xb5\x2f\xfd")) {
                packed = unpacker.Zstd(data.subspan(at));
            }
            break;
        case 0x78: {
            const u8 next = data[at + 1];
            if (next == 0x01 || next == 0x5E || next == 0x9C || next == 0xDA) {
                packed = unpacker.Zlib(data.subspan(at));
            }
            break;
        }
        case 0x04:
            if (Is(data, at, "\x04\x22\x4d\x18")) {
                packed = unpacker.Lz4Frame(data.subspan(at));
            }
            break;
        case 'U':
            if (Is(data, at, std::string_view{"UnityFS\0", 8})) {
                packed = unpacker.Unity(data.subspan(at));
            }
            break;
        default:
            break;
        }
        if (packed == 0) {
            ++at;
            continue;
        }
        at += packed;
        if (stop.stop_requested()) {
            return;
        }
        if (unpacker.out.size() >= LeastUnpacked) {
            on_unpacked(unpacker.out);
        }
    }
}

void ForEachUnityProgram(Bytes data, std::stop_token stop,
                         const std::function<void(Bytes)>& on_unpacked) {
    // platforms: u32 count, then that many numbers; offsets, packed and unpacked sizes: for each
    // platform one number (up to 2019.2) or u32 count and as many numbers; u32 size, the blob.
    constexpr u32 Switch = 19, MostPlatforms = 4, MostSegments = 4096;
    std::vector<u8> out;
    for (size_t at = 0; at + 32 <= data.size(); at += 4) {
        const u32 platforms = Little(data, at);
        if (platforms == 0 || platforms > MostPlatforms) {
            continue;
        }
        if ((at & 0xFFFFF) == 0 && stop.stop_requested()) {
            return;
        }
        u32 mine = platforms;
        bool likely = true;
        for (u32 i = 0; i < platforms; ++i) {
            const u32 platform = Little(data, at + 4 + i * 4);
            likely &= platform < 64;
            mine = platform == Switch ? i : mine;
        }
        if (!likely || mine == platforms) {
            continue;
        }
        for (const bool nested : {true, false}) {
            size_t place = at + 4 + platforms * size_t{4};
            std::array<std::vector<u32>, 3> tables;
            bool good = true;
            for (auto& table : tables) {
                good &= Little(data, place) == platforms;
                place += 4;
                for (u32 i = 0; good && i < platforms; ++i) {
                    u32 count = 1;
                    if (nested) {
                        count = Little(data, place);
                        place += 4;
                    }
                    good &= count <= MostSegments && place <= data.size() &&
                            count * size_t{4} <= data.size() - place;
                    for (u32 j = 0; good && j < count; ++j, place += 4) {
                        if (i == mine) {
                            table.push_back(Little(data, place));
                        }
                    }
                }
                if (!good) {
                    break;
                }
            }
            if (!good || tables[0].empty() || tables[0].size() != tables[1].size() ||
                tables[0].size() != tables[2].size() || place + 4 > data.size()) {
                continue;
            }
            const size_t size = Little(data, place);
            place += 4;
            if (size > data.size() - place) {
                continue;
            }
            const Bytes blob = data.subspan(place, size);
            bool any = false;
            for (size_t i = 0; i < tables[0].size() && !stop.stop_requested(); ++i) {
                const size_t offset = tables[0][i], packed = tables[1][i], whole = tables[2][i];
                if (offset > size || packed > size - offset || packed == 0 ||
                    whole > MostUnpacked) {
                    continue;
                }
                out.clear();
                if (packed == whole) {
                    const auto part = blob.subspan(offset, packed);
                    out.assign(part.begin(), part.end());
                } else if (!AppendLz4(blob.subspan(offset, packed), out, whole) ||
                           out.size() != whole) {
                    continue;
                }
                any = true;
                on_unpacked(out);
            }
            if (any) {
                at = (place + size - 4) & ~size_t{3};
                break;
            }
        }
    }
}

} // namespace VideoCommon::ShaderWarm
