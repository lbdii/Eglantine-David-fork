// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>

#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/textures/texture.h"

/// EDEN_NX2_FRAME_SIGNATURE=<file> (diagnostic): what each frame draws and dispatches, by program:
/// how many times, how much, and a sum of the texture handles read. For each frame: its present
/// number (u64), the number of entries (u64), then the entries. From the GPU thread only.
namespace Core {
extern std::atomic<u64> g_nx2_present_count; // core.h
}

namespace VideoCommon::Nx2FrameSignature {

struct Entry {
    u64 program, count, amount, handles;
};

inline std::unordered_map<u64, Entry> g_entries;
inline Entry* g_current{};
inline bool g_constants{};

[[nodiscard]] inline bool Enabled() {
    static const bool enabled = std::getenv("EDEN_NX2_FRAME_SIGNATURE") != nullptr;
    return enabled;
}

inline u64 Mix(u64 value) {
    value = (value ^ (value >> 31)) * 0x7fb5d329728ea185ULL;
    return value ^ (value >> 27);
}

inline void Begin(u64 program, u64 amount) {
    Entry& entry = g_entries[program];
    entry.program = program;
    ++entry.count;
    entry.amount += amount;
    g_current = &entry;
}

/// A texture the draw or dispatch begun last reads.
inline void Handle(u64 handle) {
    if (g_current != nullptr) {
        g_current->handles += Mix(handle + 1);
    }
}

inline void Frame(u64 present) {
    if (present % 16 == 0) {
        std::FILE* const on =
            std::fopen((std::string{std::getenv("EDEN_NX2_FRAME_SIGNATURE")} + ".on").c_str(), "rb");
        g_constants = on != nullptr;
        if (on != nullptr) {
            std::fclose(on);
        }
    }
    static std::FILE* const file = std::fopen(std::getenv("EDEN_NX2_FRAME_SIGNATURE"), "wb");
    if (file != nullptr) {
        const u64 head[2]{present, g_entries.size()};
        std::fwrite(head, sizeof(head), 1, file);
        for (const auto& [program, entry] : g_entries) {
            std::fwrite(&entry, sizeof(entry), 1, file);
        }
        std::fflush(file);
    }
    g_current = nullptr;
    g_entries.clear();
}

/// While a file <signature>.on exists: the constants of the first draw or dispatch of each program
/// in each frame, to <signature>.cb: present, program, buffer (u64s), bytes (u64), the bytes.
[[nodiscard]] inline bool WantsConstants() {
    static const bool wanted = std::getenv("EDEN_NX2_SIGNATURE_CONSTANTS") != nullptr;
    return wanted && g_constants && g_current != nullptr && g_current->count == 1;
}

/// While <signature>.on exists: where the textures and targets of the first draw or dispatch of
/// each program are, to <signature>.tex: present, program, kind (u64s), count (u64), addresses.
[[nodiscard]] inline bool WantsPlaces() {
    return g_constants && g_current != nullptr && g_current->count == 1;
}
inline void Places(u64 kind, const std::vector<u64>& places) {
    static std::FILE* const file =
        std::fopen((std::string{std::getenv("EDEN_NX2_FRAME_SIGNATURE")} + ".tex").c_str(), "wb");
    if (file != nullptr) {
        const u64 head[4]{Core::g_nx2_present_count.load(std::memory_order_relaxed),
                          g_current->program, kind, places.size()};
        std::fwrite(head, sizeof(head), 1, file);
        std::fwrite(places.data(), sizeof(u64), places.size(), file);
    }
}
inline void Constants(u64 buffer, const void* data, u64 bytes) {
    static std::FILE* const file =
        std::fopen((std::string{std::getenv("EDEN_NX2_FRAME_SIGNATURE")} + ".cb").c_str(), "wb");
    if (file != nullptr) {
        const u64 head[4]{Core::g_nx2_present_count.load(std::memory_order_relaxed),
                          g_current->program, buffer, bytes};
        std::fwrite(head, sizeof(head), 1, file);
        std::fwrite(data, 1, bytes, file);
    }
}

/// EDEN_NX2_SIGNATURE_WATCH=<hex>,<hex>: the programs whose textures are logged when they change.
[[nodiscard]] inline bool Watched() {
    static const std::string list = [] {
        const char* const value = std::getenv("EDEN_NX2_SIGNATURE_WATCH");
        return std::string{value != nullptr ? value : ""};
    }();
    return g_current != nullptr && (WantsPlaces() || !list.empty()) &&
           (WantsPlaces() ||
            list.find(fmt::format("{:016x}", g_current->program)) != std::string::npos);
}

struct WatchedTexture {
    WatchedTexture(u32 handle_, u32 bank_, u32 offset_)
        : handle{handle_}, bank{bank_}, offset{offset_} {}
    u32 handle, bank, offset;
    std::array<u64, 4> header{};
    bool operator==(const WatchedTexture&) const = default;
};

inline void NoteTextures(const std::vector<WatchedTexture>& textures, u64 present) {
    if (WantsPlaces()) {
        std::vector<u64> places;
        for (const auto& texture : textures) {
            const auto& tic = reinterpret_cast<const Tegra::Texture::TICEntry&>(texture.header);
            places.push_back(tic.Address());
        }
        Places(1, places);
        return;
    }
    static std::unordered_map<u64, std::vector<WatchedTexture>> last;
    auto& before = last[g_current->program];
    for (size_t i = 0; i < textures.size(); ++i) {
        if (i < before.size() && before[i] == textures[i]) {
            continue;
        }
        const auto& t = textures[i];
        LOG_INFO(HW_GPU, "Signature {} {:016x} texture {} (c{}+{:#x}) = {:#x}: {:016x} {:016x} {:016x} {:016x}",
                 present, g_current->program, i, t.bank, t.offset, t.handle, t.header[0],
                 t.header[1], t.header[2], t.header[3]);
    }
    before = textures;
}

} // namespace VideoCommon::Nx2FrameSignature
