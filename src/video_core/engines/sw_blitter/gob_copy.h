// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstring>

#include "common/common_types.h"

namespace Tegra::Engines::Blitter {

/// Part of a block linear surface (one slice), in GOBs: 64 bytes by 8 lines, 512 bytes in a row.
/// Surfaces of any block height hold the same bytes in a GOB, only its place differs.
struct GobSurface {
    u32 stride;       ///< GOBs in a line of the surface
    u32 block_height; ///< log2 of the GOBs a block is high
    u32 first_x;      ///< The copy's first GOB
    u32 first_y;      ///< The same, from the first line of the memory given

    [[nodiscard]] size_t Offset(u32 x, u32 y) const noexcept {
        const u32 gob_y = first_y + y;
        const size_t block_row = gob_y >> block_height;
        const size_t in_block = gob_y & ((1U << block_height) - 1);
        return (((block_row * stride + first_x + x) << block_height) + in_block) * 512;
    }
};

/// Copies the GOB lines [begin, end) of a copy `width` GOBs wide.
inline void CopyGobs(u8* dst, const GobSurface& to, const u8* src, const GobSurface& from,
                     u32 width, u32 begin, u32 end) noexcept {
    const u32 low = (std::min)(to.block_height, from.block_height);
    for (u32 y = begin; y < end;) {
        // Lines of GOBs that follow each other in memory on both sides.
        const u32 mask = (1U << low) - 1;
        const u32 run = (std::min)({end - y, (1U << low) - ((to.first_y + y) & mask),
                                    (1U << low) - ((from.first_y + y) & mask)});
        const size_t dst_step = size_t{512} << to.block_height;
        const size_t src_step = size_t{512} << from.block_height;
        u8* out = dst + to.Offset(0, y);
        const u8* in = src + from.Offset(0, y);
        for (u32 x = 0; x < width; ++x, out += dst_step, in += src_step) {
            std::memcpy(out, in, size_t{run} * 512);
        }
        y += run;
    }
}

/// The first `bytes` bytes of the first `lines` lines of a GOB. Runs of 16 bytes stay together in
/// one; bits 4 and 5 of x are bits 5 and 8 of the place, the bits of y its bits 4, 6 and 7.
inline void CopyPartOfGob(u8* dst, const u8* src, u32 bytes, u32 lines) noexcept {
    for (u32 y = 0; y < lines; ++y) {
        const u32 line = ((y & 1) << 4) | ((y & 6) << 5);
        for (u32 x = 0; x < bytes; x += 16) {
            const u32 at = line | ((x & 16) << 1) | ((x & 32) << 3);
            std::memcpy(dst + at, src + at, (std::min)(bytes - x, 16U));
        }
    }
}

/// CopyGobs for a copy that ends inside a GOB: `last_bytes` of the last GOB of each line (64: all
/// of it) and `last_lines` lines of the last line of GOBs, which is line `height` - 1.
inline void CopyGobsPartial(u8* dst, const GobSurface& to, const u8* src, const GobSurface& from,
                            u32 width, u32 height, u32 last_bytes, u32 last_lines, u32 begin,
                            u32 end) noexcept {
    const u32 whole_width = last_bytes == 64 ? width : width - 1;
    const u32 whole_end = last_lines == 8 ? end : (std::min)(end, height - 1);
    if (whole_width != 0 && begin < whole_end) {
        CopyGobs(dst, to, src, from, whole_width, begin, whole_end);
    }
    if (whole_width != width) {
        for (u32 y = begin; y < whole_end; ++y) {
            CopyPartOfGob(dst + to.Offset(width - 1, y), src + from.Offset(width - 1, y),
                          last_bytes, 8);
        }
    }
    if (whole_end < end) {
        for (u32 x = 0; x < width; ++x) {
            CopyPartOfGob(dst + to.Offset(x, height - 1), src + from.Offset(x, height - 1),
                          x + 1 == width ? last_bytes : 64, last_lines);
        }
    }
}

/// CopyGobsPartial between memory in pages (MemoryManager::Paged), both from the start of a GOB.
template <typename Pages>
void CopyGobPages(const Pages& dst, const GobSurface& to, const Pages& src, const GobSurface& from,
                  u32 width, u32 height, u32 last_bytes, u32 last_lines, u32 begin,
                  u32 end) noexcept {
    const u32 low = (std::min)(to.block_height, from.block_height);
    const u32 mask = (1U << low) - 1;
    for (u32 y = begin; y < end;) {
        const bool part_line = last_lines != 8 && y == height - 1;
        const u32 run = part_line ? 1U
                                  : (std::min)({(last_lines != 8 ? (std::min)(end, height - 1) : end) - y,
                                                (1U << low) - ((to.first_y + y) & mask),
                                                (1U << low) - ((from.first_y + y) & mask)});
        for (u32 x = 0; x < width; ++x) {
            size_t out = to.Offset(x, y);
            size_t in = from.Offset(x, y);
            const u32 bytes = x + 1 == width ? last_bytes : 64;
            if (part_line || bytes != 64) {
                for (u32 i = 0; i < run; ++i) {
                    CopyPartOfGob(dst.At(out + i * 512), src.At(in + i * 512), bytes,
                                  part_line ? last_lines : 8);
                }
                continue;
            }
            for (size_t left = size_t{run} * 512; left != 0;) {
                const size_t piece = (std::min)({left, dst.Left(out), src.Left(in)});
                std::memcpy(dst.At(out), src.At(in), piece);
                out += piece;
                in += piece;
                left -= piece;
            }
        }
        y += run;
    }
}

} // namespace Tegra::Engines::Blitter
