// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// v177: maps a host address in JIT-compiled code to the guest PC of its block, for the sampling
// profiler (EDEN_NX2_JIT_MAP=1; the JIT fills it, common/windows/cpu_layout.cpp reads it).

#include <algorithm>
#include <vector>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <utility>
#include <mutex>
#include "common/common_types.h"

namespace Common::JitGuestMap {

[[nodiscard]] inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_JIT_MAP");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

/// Where the guest's x30 and x29 are from the compiled code's state pointer, r15 (A64JitState).
inline constexpr s64 StateLinkOffset = 112;
inline constexpr s64 StateFrameOffset = 104;

struct Entry {
    u64 end;
    u64 guest_pc;
};

inline std::mutex& Mutex() {
    static std::mutex mutex;
    return mutex;
}
inline std::map<u64, Entry>& Blocks() {
    static std::map<u64, Entry> blocks;
    return blocks;
}

inline void Register(u64 start, u64 end, u64 guest_pc) {
    std::scoped_lock lock{Mutex()};
    Blocks().insert_or_assign(start, Entry{end, guest_pc});
    // EDEN_NX2_JIT_DUMP=<dir>: every block's host code, one file per guest PC (first compile),
    // for comparing the translation with the guest code.
    // EDEN_NX2_JIT_DUMP_PCS: comma-separated hex guest PCs to dump (all blocks would be
    // hundreds of thousands of files).
    static const char* const dump_dir = std::getenv("EDEN_NX2_JIT_DUMP");
    static const std::vector<u64> dump_pcs = [] {
        std::vector<u64> pcs;
        const char* text = std::getenv("EDEN_NX2_JIT_DUMP_PCS");
        while (text != nullptr && *text != 0) {
            char* next{};
            pcs.push_back(std::strtoull(text, &next, 16));
            text = (next != nullptr && *next == ',') ? next + 1 : nullptr;
        }
        return pcs;
    }();
    if (dump_dir != nullptr && end > start && end - start < (1u << 20) &&
        std::find(dump_pcs.begin(), dump_pcs.end(), guest_pc) != dump_pcs.end()) {
        char path[512];
        std::snprintf(path, sizeof(path), "%s/%llx.bin", dump_dir,
                      static_cast<unsigned long long>(guest_pc));
        if (std::FILE* f = std::fopen(path, "wbx")) {
            std::fwrite(reinterpret_cast<const void*>(start), 1, end - start, f);
            std::fclose(f);
        }
    }
}

/// Host code of the block compiled for `guest_pc` (the most recent), written to `path`.
inline bool DumpBlock(u64 guest_pc, const char* path) {
    std::scoped_lock lock{Mutex()};
    u64 start = 0, end = 0;
    for (const auto& [s, e] : Blocks()) {
        if (e.guest_pc == guest_pc) {
            start = s;
            end = e.end;
        }
    }
    if (start == 0 || end <= start || end - start >= (1u << 20)) {
        return false;
    }
    std::FILE* f = std::fopen(path, "wb");
    if (f == nullptr) {
        return false;
    }
    std::fwrite(reinterpret_cast<const void*>(start), 1, end - start, f);
    std::fclose(f);
    return true;
}

/// Guest PC of the block holding `host`, or 0.
[[nodiscard]] inline u64 Lookup(u64 host) {
    std::scoped_lock lock{Mutex()};
    auto& blocks = Blocks();
    auto it = blocks.upper_bound(host);
    if (it == blocks.begin()) {
        return 0;
    }
    --it;
    return host < it->second.end ? it->second.guest_pc : 0;
}

/// Host start of the block holding `host` and its guest PC, or {0, 0}.
[[nodiscard]] inline std::pair<u64, u64> LookupWithStart(u64 host) {
    std::scoped_lock lock{Mutex()};
    auto& blocks = Blocks();
    auto it = blocks.upper_bound(host);
    if (it == blocks.begin()) {
        return {0, 0};
    }
    --it;
    return host < it->second.end ? std::pair<u64, u64>{it->first, it->second.guest_pc}
                                 : std::pair<u64, u64>{0, 0};
}

/// Host end of the block starting at `start`, or 0.
[[nodiscard]] inline u64 EndOf(u64 start) {
    std::scoped_lock lock{Mutex()};
    const auto it = Blocks().find(start);
    return it != Blocks().end() ? it->second.end : 0;
}

} // namespace Common::JitGuestMap
