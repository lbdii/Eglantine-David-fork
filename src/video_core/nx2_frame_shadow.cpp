// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "common/logging.h"
#include "video_core/nx2_frame_shadow.h"

namespace VideoCommon::Nx2FrameShadow {

namespace {

constexpr u64 PageBits = 12;
constexpr u64 PageSize = u64{1} << PageBits;
constexpr u32 MaxPages = 1024;
constexpr u32 Rings = 3;
constexpr u32 TableSize = 4096;
constexpr u64 NoEpoch = ~u64{0};
constexpr u64 UnusedFrames = 300;

struct Ring {
    std::unique_ptr<u8[]> data;
    std::atomic<u64> epoch{NoEpoch};
    u32 count{};
};

struct State {
    std::mutex mutex; ///< The page list, against the copy made at a present.
    std::array<u64, MaxPages> pages{};
    u32 count{};
    std::array<Ring, Rings> rings;
    std::atomic<u64> copy_ns{}, copied{};

    // Back thread only.
    std::array<u64, TableSize> table{}; ///< page << 16 | slot + 1
    std::array<u64, MaxPages> last_use{};
    std::vector<u64> found;
    std::vector<std::pair<u64, u32>> later;
    std::vector<std::pair<u64, u32>> applying;
    u64 list_epoch{};
    u64 frames{};
    // Statistics
    u64 uploads{}, later_pages{}, no_copy{}, patched{}, units{}, reapplied{}, dropped{};
};

State& Get() {
    static State* const state = new State;
    return *state;
}

u32 Hash(u64 page) {
    return static_cast<u32>((page * 0x9e3779b97f4a7c15ULL) >> 40) & (TableSize - 1);
}

int FindSlot(const State& s, u64 page) {
    for (u32 i = Hash(page);; i = (i + 1) & (TableSize - 1)) {
        const u64 entry = s.table[i];
        if (entry == 0) {
            return -1;
        }
        if ((entry >> 16) == page) {
            return static_cast<int>(entry & 0xffff) - 1;
        }
    }
}

void Insert(State& s, u64 page, u32 slot) {
    u32 i = Hash(page);
    while (s.table[i] != 0) {
        i = (i + 1) & (TableSize - 1);
    }
    s.table[i] = (page << 16) | (slot + 1);
}

void AddFound(State& s) {
    const bool clean = s.frames % UnusedFrames == 0;
    if (s.found.empty() && !clean) {
        return;
    }
    std::scoped_lock lock{s.mutex};
    if (clean) {
        s.table.fill(0);
        u32 kept = 0;
        for (u32 slot = 0; slot < s.count; ++slot) {
            if (s.last_use[slot] + UnusedFrames >= s.list_epoch) {
                s.pages[kept] = s.pages[slot];
                s.last_use[kept] = s.last_use[slot];
                Insert(s, s.pages[kept], kept);
                ++kept;
            }
        }
        if (kept != s.count) {
            // The slots moved: the copies made so far no longer match them.
            for (Ring& ring : s.rings) {
                ring.epoch.store(NoEpoch, std::memory_order_release);
            }
        }
        s.dropped += s.count - kept;
        s.count = kept;
    }
    for (const u64 page : s.found) {
        if (s.count == MaxPages) {
            break;
        }
        if (FindSlot(s, page) < 0) {
            s.pages[s.count] = page;
            s.last_use[s.count] = s.list_epoch;
            Insert(s, page, s.count);
            ++s.count;
        }
    }
    s.found.clear();
}

bool UseCopy() {
    const bool start = Mode() != 3;
    return start != Settings::GetDebugKnobAt(4);
}

/// The page's bytes as they were when frame `epoch` was presented; null when unknown.
const u8* PageCopy(State& s, u64 page, u64 epoch) {
    const int slot = FindSlot(s, page);
    if (slot < 0) {
        return nullptr;
    }
    s.last_use[slot] = s.list_epoch;
    const Ring& ring = s.rings[epoch % Rings];
    if (ring.epoch.load(std::memory_order_acquire) != epoch ||
        static_cast<u32>(slot) >= ring.count) {
        return nullptr;
    }
    return ring.data.get() + (static_cast<u64>(slot) << PageBits);
}

/// Bit per 64-byte unit of the page that the guest CPU wrote after frame `epoch`'s present.
u64 LaterUnits(u64 page, u64 epoch) {
    const u64 first = page << (PageBits - 6);
    u64* const entries = &g_stamps[first & ((u64{1} << StampBits) - 1)];
    const u64 list = epoch & StampEpochMask;
    u64 mask = 0;
    for (u64 i = 0; i < 64; ++i) {
        const u64 entry = std::atomic_ref<u64>{entries[i]}.load(std::memory_order_relaxed);
        if ((entry >> 24) == first + i && (entry & StampEpochMask) > list) {
            mask |= u64{1} << i;
        }
    }
    return mask;
}

void Report(State& s) {
    const u64 copied = s.copied.exchange(0);
    LOG_INFO(HW_GPU,
             "Frame shadow (600 frames): {} page uploads, {} with later bytes ({} without a copy), "
             "{} patched ({} units), {} applied later; {} pages known, {} dropped, copy {} us a "
             "frame",
             s.uploads, s.later_pages, s.no_copy, s.patched, s.units, s.reapplied, s.count,
             s.dropped, copied != 0 ? s.copy_ns.exchange(0) / copied / 1000 : 0);
    s.uploads = s.later_pages = s.no_copy = s.patched = s.units = s.reapplied = s.dropped = 0;
}

} // Anonymous namespace

void OnPresent(u64 epoch, const u8* (*pointer)(void* user, u64 page_address), void* user) {
    if (Mode() == 0) {
        return;
    }
    State& s = Get();
    const auto start = std::chrono::steady_clock::now();
    std::scoped_lock lock{s.mutex};
    Ring& ring = s.rings[epoch % Rings];
    ring.epoch.store(NoEpoch, std::memory_order_release);
    if (ring.data == nullptr) {
        ring.data = std::make_unique<u8[]>(MaxPages * PageSize);
    }
    for (u32 slot = 0; slot < s.count; ++slot) {
        const u8* const bytes = pointer(user, s.pages[slot] << PageBits);
        if (bytes == nullptr) {
            return; // Unmapped: no copy for this frame.
        }
        std::memcpy(ring.data.get() + (static_cast<u64>(slot) << PageBits), bytes, PageSize);
    }
    ring.count = s.count;
    ring.epoch.store(epoch, std::memory_order_release);
    s.copy_ns += static_cast<u64>((std::chrono::steady_clock::now() - start).count());
    ++s.copied;
}

void OnListEpoch(u64 epoch,
                 void (*reapply)(void* user, u64 address, u64 size, const u8* bytes), void* user) {
    State& s = Get();
    if (epoch == s.list_epoch) {
        return;
    }
    s.list_epoch = epoch;
    ++s.frames;
    s.applying.swap(s.later);
    s.reapplied += s.applying.size();
    for (const auto& [address, size] : s.applying) {
        // The guest may be a frame further still: this frame's bytes if they were copied.
        const u8* const copy = PageCopy(s, address >> PageBits, epoch);
        reapply(user, address, size,
                copy != nullptr ? copy + (address & (PageSize - 1)) : nullptr);
    }
    s.applying.clear();
    AddFound(s);
    if (Mode() >= 2 && s.frames % 600 == 0) {
        Report(s);
    }
}

void PatchUploadSlow(u64 addr, u8* dst, u64 size) {
    State& s = Get();
    if (size > 1024 * 1024 ||
        ::Core::g_nx2_present_count.load(std::memory_order_acquire) <= s.list_epoch) {
        return;
    }
    const u64 end = addr + size;
    for (u64 begin = addr; begin < end;) {
        const u64 page = begin >> PageBits;
        const u64 page_end = (std::min)((page + 1) << PageBits, end);
        ++s.uploads;
        if (u64 mask = LaterUnits(page, s.list_epoch); mask != 0) [[unlikely]] {
            ++s.later_pages;
            const u8* const copy = PageCopy(s, page, s.list_epoch);
            if (copy == nullptr) {
                ++s.no_copy;
                if (FindSlot(s, page) < 0 && s.found.size() < MaxPages) {
                    s.found.push_back(page);
                }
            } else if (UseCopy()) {
                u64 low = ~u64{0};
                u64 high = 0;
                while (mask != 0) {
                    const u64 unit = (page << PageBits) + (static_cast<u64>(std::countr_zero(mask)) << 6);
                    mask &= mask - 1;
                    const u64 from = (std::max)(unit, begin);
                    const u64 to = (std::min)(unit + 64, page_end);
                    if (from >= to) {
                        continue;
                    }
                    std::memcpy(dst + (from - addr), copy + (from & (PageSize - 1)), to - from);
                    low = (std::min)(low, from);
                    high = (std::max)(high, to);
                    ++s.units;
                }
                if (high > low) {
                    ++s.patched;
                    s.later.emplace_back(low, static_cast<u32>(high - low));
                }
            }
        }
        begin = page_end;
    }
}

} // namespace VideoCommon::Nx2FrameShadow
