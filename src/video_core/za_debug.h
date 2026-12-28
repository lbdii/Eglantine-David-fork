// SPDX-License-Identifier: GPL-3.0-or-later
// Pokemon Z-A debugging: watch the guest writes to one word (EDEN_NX2_ZA_WATCH=<file>,
// EDEN_NX2_ZA_WATCH_ADDR=<gpu address, hex>).

#pragma once

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "common/common_types.h"

namespace VideoCommon::ZaDebug {

inline std::atomic<u64> frame{0};
inline thread_local const char* writer = "mm";

struct Watch {
    std::FILE* file{};
    u64 addr{};
    u64 lines{};
    std::mutex mutex;
};

inline Watch& GetWatch() {
    static Watch* watch = [] {
        auto* value = new Watch;
        if (const char* path = std::getenv("EDEN_NX2_ZA_WATCH"); path && *path) {
            value->file = std::fopen(path, "w");
            const char* addr = std::getenv("EDEN_NX2_ZA_WATCH_ADDR");
            value->addr = addr ? std::strtoull(addr, nullptr, 16) : 0x138b1bd120ULL;
        }
        return value;
    }();
    return *watch;
}

inline bool Enabled() {
    return GetWatch().file != nullptr;
}

inline void Line(const char* kind, u64 dst, u64 size, u32 value) {
    Watch& watch = GetWatch();
    std::scoped_lock lock{watch.mutex};
    if (watch.lines++ > 4'000'000) {
        return;
    }
    std::fprintf(watch.file, "%llu,%s,%#llx,%llu,%#x\n",
                 static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), kind,
                 static_cast<unsigned long long>(dst), static_cast<unsigned long long>(size), value);
    if (watch.lines % 256 == 0) {
        std::fflush(watch.file);
    }
}

inline void NoteWrite(u64 dst, const void* src, u64 size) {
    Watch& watch = GetWatch();
    if (!watch.file || watch.addr < dst || watch.addr + 4 > dst + size) {
        return;
    }
    u32 value;
    std::memcpy(&value, static_cast<const u8*>(src) + (watch.addr - dst), sizeof(value));
    Line(writer, dst, size, value);
}

} // namespace VideoCommon::ZaDebug
