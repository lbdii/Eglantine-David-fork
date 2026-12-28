// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <memory>

#include "common/common_types.h"

namespace VideoCommon {

/// The 4 KiB device pages a cache has ever registered objects on. Bits are never cleared, so a
/// clear bit proves the cache holds nothing there and an invalidation of those pages does nothing.
class PageFilter {
public:
    PageFilter() : words{std::make_unique<std::atomic<u64>[]>(NumWords)} {}

    void Mark(u64 address, u64 size) {
        if (size == 0) {
            return;
        }
        if (parent != nullptr) {
            parent->Mark(address, size);
        }
        const u64 first = address >> PageBits;
        const u64 last = (address + size - 1) >> PageBits;
        if (last >= NumWords * 64) {
            overflow.store(true, std::memory_order_relaxed);
            return;
        }
        for (u64 page = first; page <= last;) {
            const u64 bit = page % 64;
            const u64 count = (std::min<u64>)(64 - bit, last - page + 1);
            const u64 mask = (count == 64 ? ~u64{0} : (u64{1} << count) - 1) << bit;
            auto& word = words[page / 64];
            if ((word.load(std::memory_order_relaxed) & mask) != mask) {
                word.fetch_or(mask, std::memory_order_relaxed);
            }
            page += count;
        }
    }

    /// Whether the cache may hold objects on [address, address + size).
    [[nodiscard]] bool Any(u64 address, u64 size) const {
        if (size == 0) {
            return false;
        }
        const u64 first = address >> PageBits;
        const u64 last = (address + size - 1) >> PageBits;
        if (last >= NumWords * 64 || overflow.load(std::memory_order_relaxed)) {
            return true;
        }
        for (u64 page = first; page <= last;) {
            const u64 bit = page % 64;
            const u64 count = (std::min<u64>)(64 - bit, last - page + 1);
            const u64 mask = (count == 64 ? ~u64{0} : (u64{1} << count) - 1) << bit;
            if (words[page / 64].load(std::memory_order_relaxed) & mask) {
                return true;
            }
            page += count;
        }
        return false;
    }

    /// Any() for a range within one page.
    [[nodiscard]] bool AnyInPage(u64 address) const {
        const u64 page = address >> PageBits;
        if (page >= NumWords * 64 || overflow.load(std::memory_order_relaxed)) [[unlikely]] {
            return true;
        }
        return ((words[page / 64].load(std::memory_order_relaxed) >> (page % 64)) & 1) != 0;
    }

    /// v307: from now on `filter` holds every page of this one too.
    void SetParent(PageFilter& filter) {
        parent = &filter;
        for (u64 word = 0; word < NumWords; ++word) {
            if (const u64 bits = words[word].load(std::memory_order_relaxed); bits != 0) {
                filter.words[word].fetch_or(bits, std::memory_order_relaxed);
            }
        }
        if (overflow.load(std::memory_order_relaxed)) {
            filter.overflow.store(true, std::memory_order_relaxed);
        }
    }

private:
    static constexpr u64 PageBits = 12;
    static constexpr u64 NumWords = (u64{1} << (36 - PageBits)) / 64; // 2 MiB of bits
    std::unique_ptr<std::atomic<u64>[]> words;
    std::atomic<bool> overflow{};
    PageFilter* parent{};
};

/// v307: the pages where InnerInvalidation has anything to do, when it leaves the buffer cache out
/// (the "skip CPU inner invalidation" setting): those of the texture cache, the shader cache and
/// the buffers the GPU wrote. Null: any page. The GPU's constant buffer writes (several per draw)
/// leave no invalidation behind elsewhere.
inline std::atomic<const PageFilter*> g_inner_invalidation_filter{nullptr};

} // namespace VideoCommon
