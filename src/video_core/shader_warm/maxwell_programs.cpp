// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include <zlib.h>
#include <zstd.h>

#include "common/cityhash.h"
#include "video_core/shader_warm/maxwell_programs.h"
#include "video_core/shader_warm/packed_streams.h"
#include "video_core/shader_warm/shader_archives.h"

namespace VideoCommon::ShaderWarm {
namespace {

using Bytes = std::span<const u8>;

constexpr size_t MaxUnpacked = 1ULL << 30;
constexpr u32 CodeMagic = 0x12345678;       ///< In front of a program's code section
constexpr size_t CodeSection = 48;          ///< From it to the shader program header
constexpr size_t HeaderSize = 80;
constexpr size_t MostCode = 512 * 1024;
constexpr size_t MostConstants = 16 * 1024; ///< Compilers keep a few; what follows is not theirs
constexpr u64 SelfBranchA = 0xE2400FFFFF87000FULL;
constexpr u64 SelfBranchB = 0xE2400FFFFF07000FULL;

template <typename T>
T Get(Bytes data, size_t offset) {
    T value{};
    if (offset <= data.size() && sizeof(T) <= data.size() - offset) {
        std::memcpy(&value, data.data() + offset, sizeof(T));
    }
    return value;
}

bool Is(Bytes data, std::string_view text) {
    return data.size() >= text.size() && std::memcmp(data.data(), text.data(), text.size()) == 0;
}

std::optional<std::vector<u8>> UnpackYaz0(Bytes data) {
    if (data.size() < 16) {
        return std::nullopt;
    }
    const size_t size = (size_t{data[4]} << 24) | (size_t{data[5]} << 16) | (size_t{data[6]} << 8) |
                        size_t{data[7]};
    if (size > MaxUnpacked) {
        return std::nullopt;
    }
    std::vector<u8> out(size);
    size_t to = 0, at = 16;
    while (to < size) {
        if (at >= data.size()) {
            return std::nullopt;
        }
        const u8 codes = data[at++];
        for (u32 bit = 0x80; bit != 0 && to < size; bit >>= 1) {
            if (codes & bit) {
                if (at >= data.size()) {
                    return std::nullopt;
                }
                out[to++] = data[at++];
                continue;
            }
            if (at + 2 > data.size()) {
                return std::nullopt;
            }
            const size_t back = (size_t{data[at] & 0x0FU} << 8 | data[at + 1]) + 1;
            size_t count = data[at] >> 4;
            at += 2;
            if (count == 0) {
                if (at >= data.size()) {
                    return std::nullopt;
                }
                count = size_t{data[at++]} + 0x12;
            } else {
                count += 2;
            }
            if (back > to) {
                return std::nullopt;
            }
            count = std::min(count, size - to);
            for (size_t i = 0; i < count; ++i, ++to) {
                out[to] = out[to - back];
            }
        }
    }
    return out;
}

std::optional<std::vector<u8>> UnpackZstd(Bytes data, const ZstdDictionaries* dictionaries) {
    const auto size = ZSTD_getFrameContentSize(data.data(), data.size());
    if (size == ZSTD_CONTENTSIZE_ERROR || size == ZSTD_CONTENTSIZE_UNKNOWN || size > MaxUnpacked) {
        return std::nullopt;
    }
    std::vector<u8> out(static_cast<size_t>(size));
    thread_local const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context{
        ZSTD_createDCtx(), &ZSTD_freeDCtx};
    const unsigned id = ZSTD_getDictID_fromFrame(data.data(), data.size());
    const auto* const dictionary = id != 0 && dictionaries ? dictionaries->Find(id) : nullptr;
    if (id != 0 && dictionary == nullptr) {
        return std::nullopt;
    }
    const size_t got =
        dictionary ? ZSTD_decompress_usingDDict(context.get(), out.data(), out.size(), data.data(),
                                                data.size(), dictionary)
                   : ZSTD_decompressDCtx(context.get(), out.data(), out.size(), data.data(),
                                         data.size());
    if (ZSTD_isError(got) || got != out.size()) {
        return std::nullopt;
    }
    return out;
}

/// Which programs of the BNSH files in `data` are drawn together: by where their code is.
std::unordered_map<size_t, u32> ReadGroups(Bytes data, u32& next_group) {
    std::unordered_map<size_t, u32> groups;
    for (size_t at = 0; at + 0x98 <= data.size(); at += 8) {
        if (Get<u64>(data, at) != 0x48534E42ULL) { // "BNSH" and four zeros
            continue;
        }
        const Bytes file = data.subspan(at);
        if (!Is(file.subspan(0x60), "grsc")) {
            continue;
        }
        const u32 count = Get<u32>(file, 0x7c);
        const u64 table = Get<u64>(file, 0x80);
        if (count > 1'000'000 || table > file.size() || u64{count} * 0x40 > file.size() - table) {
            continue;
        }
        for (u32 i = 0; i < count; ++i, ++next_group) {
            const u64 program = Get<u64>(file, static_cast<size_t>(table) + i * 0x40ULL + 0x10);
            for (const u64 slot : {0x08, 0x10, 0x18, 0x20, 0x28}) {
                const u64 record = Get<u64>(file, static_cast<size_t>(program + slot));
                const u64 code = record != 0 ? Get<u64>(file, static_cast<size_t>(record + 16)) : 0;
                if (program != 0 && code != 0 && code < file.size()) {
                    // Programs are shared between sets: the first one names it.
                    groups.try_emplace(at + static_cast<size_t>(code), next_group);
                }
            }
        }
    }
    return groups;
}

std::optional<MaxwellRecord> ReadProgram(Bytes data, size_t at, size_t end) {
    const size_t start = at + CodeSection;
    if (start + HeaderSize + 16 > end) {
        return std::nullopt;
    }
    const u32 header = Get<u32>(data, start);
    const u32 type = header & 31, stage = (header >> 10) & 15;
    if (stage < 1 || stage > 5 || type != (stage == 5 ? 2U : 1U)) {
        return std::nullopt; // Compute programs have none
    }
    const size_t most = std::min(end - start, MostCode);
    for (size_t size = HeaderSize; size + 16 <= most; size += 8) {
        const u64 instruction = Get<u64>(data, start + size);
        if (instruction != SelfBranchA && instruction != SelfBranchB) {
            continue;
        }
        MaxwellRecord record{.slot = stage - 1};
        const auto code = data.subspan(start, size + 16);
        record.code.assign(code.begin(), code.end());
        record.hash = Common::CityHash64(reinterpret_cast<const char*>(code.data()), size);
        // The constants come next, at a multiple of 256 bytes from the section's start.
        const size_t place = at + ((CodeSection + size + 8 + 255) & ~size_t{255});
        if (place < end) {
            const auto constants = data.subspan(place, std::min(end - place, MostConstants) & ~3ULL);
            record.constants.assign(constants.begin(), constants.end());
        }
        return record;
    }
    return std::nullopt;
}

struct Search {
    const ZstdDictionaries* dictionaries;
    std::stop_token stop;
    size_t starts;
    std::vector<MaxwellRecord> found{};
    u32 next_group{};

    void Scan(Bytes data) {
        // The next one ends each: programs are at multiples of 256 bytes, the magic number alone
        // could be anything.
        std::vector<size_t> places;
        for (size_t at = 0; at + CodeSection + HeaderSize <= data.size(); at += 4) {
            u32 word;
            std::memcpy(&word, data.data() + at, 4);
            if (word == CodeMagic) {
                places.push_back(at);
            }
        }
        if (places.empty() || stop.stop_requested()) {
            return;
        }
        const auto groups = ReadGroups(data, next_group);
        for (size_t i = 0; i < places.size(); ++i) {
            const size_t end = i + 1 < places.size() ? places[i + 1] : data.size();
            auto record = ReadProgram(data, places[i], end);
            if (!record) {
                continue;
            }
            const auto group = groups.find(places[i]);
            record->group = group == groups.end() ? ~u32{0} : group->second;
            found.push_back(std::move(*record));
        }
    }

    /// An archive's members may be packed themselves, or read at once with it.
    void Walk(Bytes data, int depth) {
        if (depth > 6 || stop.stop_requested()) {
            return;
        }
        if (Is(data, "\x28\xb5\x2f\xfd")) {
            if (const auto inner = UnpackZstd(data, dictionaries)) {
                Walk(*inner, depth + 1);
            }
            return;
        }
        if (Is(data, "Yaz0")) {
            if (const auto inner = UnpackYaz0(data)) {
                Walk(*inner, depth + 1);
            }
            return;
        }
        if (Is(data, "SARC") && data.size() > 0x20 && data[6] == 0xff && data[7] == 0xfe) {
            const size_t files = Get<u32>(data, 12), table = Get<u16>(data, 4);
            const size_t count = Get<u16>(data, table + 6);
            const size_t nodes = table + Get<u16>(data, table + 4);
            for (size_t i = 0; i < count; ++i) {
                const size_t begin = files + Get<u32>(data, nodes + i * 16 + 8);
                const size_t end = files + Get<u32>(data, nodes + i * 16 + 12);
                if (begin < end && end <= data.size()) {
                    const Bytes member = data.subspan(begin, end - begin);
                    if (Is(member, "\x28\xb5\x2f\xfd") || Is(member, "Yaz0") || Is(member, "SARC")) {
                        Walk(member, depth + 1);
                    }
                }
            }
        }
        Scan(data);
        // Archives of the game's own, and Unity's.
        if (depth <= 2) {
            ForEachPackedStream(data, depth == 0 ? starts : data.size(), stop,
                                [&](Bytes inner) { Walk(inner, depth + 1); });
        }
        ForEachUnityProgram(data, stop, [&](Bytes inner) { Scan(inner); });
    }
};

} // Anonymous namespace

bool MayHoldMaxwellPrograms(std::string_view path) {
    std::string lower(path);
    std::ranges::transform(lower, lower.begin(), [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    });
    for (const std::string_view pack : {".zs", ".szs", ".zst"}) {
        if (lower.ends_with(pack)) {
            lower.resize(lower.size() - pack.size());
            break;
        }
    }
    for (const std::string_view no :
         {".mp4",    ".webm",  ".bwav",   ".bars",  ".bfstm", ".bfwav",  ".bfstp",   ".wem",
          ".bnk",    ".wav",   ".ogg",    ".opus",  ".lopus", ".dspadpcm", ".adpcm", ".barslist",
          ".bfevfl", ".byml",  ".byaml",  ".bcsv",  ".msbt",  ".msbp",   ".bdli",    ".bclyt",
          ".bflyt",  ".bflan", ".kcl",    ".bnvib", ".bntx",  ".ttf",    ".otf",     ".bfttf",
          ".bffnt",  ".txt",   ".json",   ".xml",   ".csv",   ".gba",    ".nro",     ".nrr",
          ".png",    ".jpg",   ".jpeg",   ".dds",   ".tga",   ".lua",    ".bfsar",   ".webp"}) {
        if (lower.ends_with(no)) {
            return false;
        }
    }
    return true;
}

std::vector<MaxwellRecord> FindMaxwellPrograms(std::vector<u8> data,
                                               const ZstdDictionaries* dictionaries,
                                               std::stop_token stop, size_t starts,
                                               bool trinity) {
    Search search{dictionaries, std::move(stop), starts};
    if (!trinity) {
        search.Walk(data, 0);
        return std::move(search.found);
    }
    try {
        for (const auto& file : ParseTrpak(data)) {
            search.Walk(file, 1);
        }
    } catch (const ArchiveError&) { // What was read before stays.
    }
    return std::move(search.found);
}

} // namespace VideoCommon::ShaderWarm
