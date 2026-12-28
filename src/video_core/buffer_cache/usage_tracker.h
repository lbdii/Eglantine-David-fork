// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <memory>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "common/common_types.h"

namespace VideoCommon {

/// Which bytes of a buffer the current tick's commands use, by 64-byte granules.
///
/// v261: Reset zeroed the page bitmap from the first to the last page touched, and tracking a
/// multi-megabyte binding filled a word per 4 KiB of it: with Ocarina of Time's 60 MiB buffers,
/// used at both ends, that was ~4% of the GPU back thread. Large ranges are now kept as intervals,
/// and the bitmap (small ranges) remembers which of its chunks hold anything.
class UsageTracker {
    // PAGE_SHIFT is a macro on FreeBSD
    static constexpr size_t BUFFER_BYTES_PER_BITSHIFT = 6;
    static constexpr size_t BUFFER_PAGE_SHIFT = 6 + BUFFER_BYTES_PER_BITSHIFT;
    static constexpr size_t BUFFER_PAGE_BYTES = 1 << BUFFER_PAGE_SHIFT;
    static constexpr size_t ChunkShift = 6; ///< pages a chunk: 512 bytes of bitmap
    static constexpr size_t ChunkPages = size_t{1} << ChunkShift;
    static constexpr size_t MaxIntervals = 8;
    static constexpr u64 LargeRange = u64{64} << 10;

public:
    explicit UsageTracker(size_t size) {
        const size_t num_pages = (size >> BUFFER_PAGE_SHIFT) + 1;
        pages.resize(num_pages, 0ULL);
        chunks.resize((num_pages >> (ChunkShift + 6)) + 1, 0ULL);
        chunk_begin = chunks.size();
    }

    void Reset() noexcept {
        num_intervals = 0;
        if (chunk_begin >= chunk_end) {
            return;
        }
        for (size_t word = chunk_begin; word < chunk_end; ++word) {
            for (u64 bits = std::exchange(chunks[word], 0ULL); bits != 0; bits &= bits - 1) {
                const size_t first = ((word << 6) + std::countr_zero(bits)) << ChunkShift;
                const size_t last = (std::min)(first + ChunkPages, pages.size());
                std::fill(pages.begin() + first, pages.begin() + last, 0ULL);
            }
        }
        chunk_begin = chunks.size();
        chunk_end = 0;
        recent.fill({~u64{0}, 0});
    }

    void Track(u64 offset, u64 size) noexcept {
        if (size == 0) {
            return;
        }
        const size_t page_end = (offset + size) >> BUFFER_PAGE_SHIFT;
        if (offset + size < offset || page_end >= pages.size()) {
            return;
        }
        constexpr u64 granule = u64{1} << BUFFER_BYTES_PER_BITSHIFT;
        const u64 begin = Common::AlignDown(offset, granule);
        const u64 end = Common::AlignUp(offset + size, granule);
        for (size_t i = 0; i < num_intervals; ++i) {
            auto& [interval_begin, interval_end] = intervals[i];
            if (begin <= interval_end && interval_begin <= end) {
                interval_begin = (std::min)(interval_begin, begin);
                interval_end = (std::max)(interval_end, end);
                return;
            }
        }
        // The first range too, whatever its size: most small buffers get no other.
        if (num_intervals == 0 || (size >= LargeRange && num_intervals < MaxIntervals)) {
            intervals[num_intervals++] = {begin, end};
            return;
        }
        TrackBitmap(offset, size);
    }

    [[nodiscard]] bool IsUsed(u64 offset, u64 size) const noexcept {
        if (size == 0) {
            return false;
        }
        const size_t page = offset >> BUFFER_PAGE_SHIFT;
        const size_t page_end = (offset + size) >> BUFFER_PAGE_SHIFT;
        if (page_end < page || page_end >= pages.size()) {
            return false;
        }
        for (size_t i = 0; i < num_intervals; ++i) {
            if (offset < intervals[i].second && intervals[i].first < offset + size) {
                return true;
            }
        }
        if (chunk_begin >= chunk_end) {
            return false;
        }
        if (IsPageUsed(page, offset, size)) {
            return true;
        }
        if (page == page_end) {
            return false;
        }
        for (size_t i = page + 1; i < page_end;) {
            const size_t chunk = i >> ChunkShift;
            const size_t next = (std::min)((chunk + 1) << ChunkShift, page_end);
            if (((chunks[chunk >> 6] >> (chunk & 63)) & 1) != 0) {
                for (; i < next; ++i) {
                    if (pages[i] != 0) {
                        return true;
                    }
                }
            }
            i = next;
        }
        const size_t offset_end = offset + size;
        const size_t offset_end_page_aligned = Common::AlignDown(offset_end, BUFFER_PAGE_BYTES);
        return offset_end > offset_end_page_aligned &&
               IsPageUsed(page_end, offset_end_page_aligned, offset_end - offset_end_page_aligned);
    }

private:
    void TrackBitmap(u64 offset, u64 size) noexcept {
        // Tracking is idempotent until Reset: skip ranges tracked just before.
        for (const auto& [recent_offset, recent_size] : recent) {
            if (recent_offset == offset && recent_size == size) {
                return;
            }
        }
        recent[recent_cursor++ % recent.size()] = {offset, size};
        const size_t page = offset >> BUFFER_PAGE_SHIFT;
        const size_t page_end = (offset + size) >> BUFFER_PAGE_SHIFT;
        const size_t last_chunk = page_end >> ChunkShift;
        for (size_t chunk = page >> ChunkShift; chunk <= last_chunk; ++chunk) {
            chunks[chunk >> 6] |= u64{1} << (chunk & 63);
        }
        chunk_begin = (std::min)(chunk_begin, page >> (ChunkShift + 6));
        chunk_end = (std::max)(chunk_end, (last_chunk >> 6) + 1);
        TrackPage(page, offset, size);
        if (page == page_end) {
            return;
        }
        std::fill(pages.begin() + page + 1, pages.begin() + page_end, ~u64{0});
        const size_t offset_end = offset + size;
        const size_t offset_end_page_aligned = Common::AlignDown(offset_end, BUFFER_PAGE_BYTES);
        if (offset_end > offset_end_page_aligned) {
            TrackPage(page_end, offset_end_page_aligned, offset_end - offset_end_page_aligned);
        }
    }

    [[nodiscard]] static u64 PageMask(u64 offset, u64 size) noexcept {
        if (size == 0) {
            return 0;
        }
        const size_t offset_in_page = offset % BUFFER_PAGE_BYTES;
        const size_t end_in_page = std::min<size_t>(BUFFER_PAGE_BYTES, offset_in_page + size);
        const size_t first_bit = offset_in_page >> BUFFER_BYTES_PER_BITSHIFT;
        const size_t end_bit =
            (end_in_page + (size_t{1} << BUFFER_BYTES_PER_BITSHIFT) - 1) >> BUFFER_BYTES_PER_BITSHIFT;
        const size_t num_bits = end_bit - first_bit;
        if (num_bits == 0) {
            return 0;
        }
        const u64 mask = num_bits >= 64 ? ~u64{0} : ((u64{1} << num_bits) - 1);
        return mask << first_bit;
    }

    void TrackPage(u64 page, u64 offset, u64 size) noexcept {
        pages[page] |= PageMask(offset, size);
    }

    bool IsPageUsed(u64 page, u64 offset, u64 size) const noexcept {
        return (pages[page] & PageMask(offset, size)) != 0;
    }

private:
    std::vector<u64> pages;  ///< one bit per granule
    std::vector<u64> chunks; ///< one bit per chunk of `pages` that may be non-zero
    size_t chunk_begin{};    ///< words of `chunks` in use
    size_t chunk_end{};
    std::array<std::pair<u64, u64>, MaxIntervals> intervals{}; ///< [begin, end), may overlap
    size_t num_intervals{};
    /// Ranges put in the bitmap last, (offset, size).
    std::array<std::pair<u64, u64>, 4> recent{
        {{~u64{0}, 0}, {~u64{0}, 0}, {~u64{0}, 0}, {~u64{0}, 0}}};
    size_t recent_cursor{};
};

/// v310: the ranges of a buffer used by the current tick's commands, and which of them since the
/// last render pass ended, as a plain list. A draw adds its index and vertex ranges with a few
/// instructions; only the uploads into a buffer, far fewer, read the list. It took two
/// UsageTracker::Track calls before, each into bitmaps to be cleared again (2.5% of the GPU back
/// thread in Ocarina of Time's market). A list that grows too long goes into UsageTrackers.
class UsageLog {
    static constexpr u32 GranuleShift = 6;
    static constexpr size_t MaxRanges = 2048;

    struct Range {
        u32 begin; ///< In granules
        u32 end;
    };

public:
    explicit UsageLog(size_t size_) : size{size_} {}

    void Mark(u64 tick, u64 pass, u64 offset, u64 bytes) {
        if (tick != current_tick) {
            Reset();
            current_tick = tick;
            current_pass = pass;
        } else if (pass != current_pass) {
            pass_begin = ranges.size();
            pass_folded = false;
            current_pass = pass;
        }
        if (bytes == 0 || offset >= size) {
            return;
        }
        bytes = (std::min)(bytes, size - offset);
        const Range range{static_cast<u32>(offset >> GranuleShift),
                          static_cast<u32>((offset + bytes + (1U << GranuleShift) - 1) >>
                                           GranuleShift)};
        if (ranges.size() > pass_begin && ranges.back().begin <= range.begin &&
            range.end <= ranges.back().end) {
            return;
        }
        if (ranges.size() >= MaxRanges) [[unlikely]] {
            Fold();
        }
        ranges.push_back(range);
    }

    void Reset() noexcept {
        ranges.clear();
        pass_begin = 0;
        tick_folded = false;
        pass_folded = false;
    }

    [[nodiscard]] bool UsedInTick(u64 tick, u64 offset, u64 bytes) const noexcept {
        return tick == current_tick && bytes != 0 &&
               (Overlaps(0, offset, bytes) || (tick_folded && tick_map->IsUsed(offset, bytes)));
    }

    [[nodiscard]] bool UsedInPass(u64 pass, u64 offset, u64 bytes) const noexcept {
        return pass == current_pass && bytes != 0 &&
               (Overlaps(pass_begin, offset, bytes) ||
                (pass_folded && pass_map->IsUsed(offset, bytes)));
    }

private:
    [[nodiscard]] bool Overlaps(size_t first, u64 offset, u64 bytes) const noexcept {
        // As UsageTracker: a granule is used as a whole.
        const u32 begin = static_cast<u32>(offset >> GranuleShift);
        const u32 end = static_cast<u32>((offset + bytes + (1U << GranuleShift) - 1) >> GranuleShift);
        const Range* const data = ranges.data();
        const size_t count = ranges.size();
        while (first < count) {
            const size_t last = (std::min)(first + 32, count);
            u32 any = 0;
            for (size_t i = first; i < last; ++i) {
                any |= static_cast<u32>(data[i].begin < end) & static_cast<u32>(begin < data[i].end);
            }
            if (any != 0) {
                return true;
            }
            first = last;
        }
        return false;
    }

    void Fold() {
        const auto add = [this](std::unique_ptr<UsageTracker>& map, bool& folded, size_t first) {
            if (!map) {
                map = std::make_unique<UsageTracker>(size);
            } else if (!folded) {
                map->Reset();
            }
            folded = true;
            for (size_t i = first; i < ranges.size(); ++i) {
                map->Track(u64{ranges[i].begin} << GranuleShift,
                           u64{ranges[i].end - ranges[i].begin} << GranuleShift);
            }
        };
        add(tick_map, tick_folded, 0);
        add(pass_map, pass_folded, pass_begin);
        ranges.clear();
        pass_begin = 0;
    }

    size_t size;
    std::vector<Range> ranges;
    size_t pass_begin{}; ///< First range of the current pass
    u64 current_tick{};
    u64 current_pass{};
    bool tick_folded{};
    bool pass_folded{};
    std::unique_ptr<UsageTracker> tick_map; ///< Ranges of the tick no longer in the list
    std::unique_ptr<UsageTracker> pass_map; ///< Those of the pass
};

} // namespace VideoCommon
