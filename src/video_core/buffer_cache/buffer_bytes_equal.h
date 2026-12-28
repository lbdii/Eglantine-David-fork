// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdlib>
#include <cstring>

#include "common/common_types.h"
#include "common/cpu_features.h"

#if defined(ARCHITECTURE_x86_64)
#include <immintrin.h>
#endif

namespace VideoCommon {

#if defined(ARCHITECTURE_x86_64)
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
__attribute__((target("avx2"), noinline))
#endif
inline bool BufferBytesEqualAvx2(const u8* left, const u8* right, size_t size) noexcept {
    while (size >= 128) {
        const auto diff0 = _mm256_xor_si256(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right)));
        const auto diff1 = _mm256_xor_si256(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + 32)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + 32)));
        const auto diff2 = _mm256_xor_si256(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + 64)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + 64)));
        const auto diff3 = _mm256_xor_si256(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + 96)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + 96)));
        const auto diff = _mm256_or_si256(_mm256_or_si256(diff0, diff1),
                                        _mm256_or_si256(diff2, diff3));
        if (!_mm256_testz_si256(diff, diff)) {
            return false;
        }
        left += 128;
        right += 128;
        size -= 128;
    }
    // v150: the tail in 32-byte steps, the last one overlapping (the call was ucrt memcmp).
    while (size >= 32) {
        const auto diff = _mm256_xor_si256(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right)));
        if (!_mm256_testz_si256(diff, diff)) {
            return false;
        }
        left += 32;
        right += 32;
        size -= 32;
    }
    if (size == 0) {
        return true;
    }
    // Called with 128 bytes or more: the 32 bytes ending here are in range.
    const auto diff = _mm256_xor_si256(
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + size - 32)),
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + size - 32)));
    return _mm256_testz_si256(diff, diff) != 0;
}

/// v150: copies `size` bytes (32 or more) with 32-byte loads and stores, the last overlapping;
/// for uniform uploads into the mapped stream buffer (a ucrt memcpy call each).
__attribute__((target("avx2"))) inline void CopyBytesAvx2(u8* dst, const u8* src,
                                                          size_t size) noexcept {
    const size_t last = size - 32;
    size_t i = 0;
    for (; i + 64 <= size; i += 64) {
        const auto a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
        const auto b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i + 32));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), a);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 32), b);
    }
    if (i + 32 <= size) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i)));
        i += 32;
    }
    if (i < size) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + last),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + last)));
    }
}

/// v307: whether 32 to 127 bytes are equal: the ends overlap in the middle.
__attribute__((target("avx2"))) inline bool BytesEqual32To127Avx2(const u8* left, const u8* right,
                                                                  size_t size) noexcept {
    const auto differ = [&](size_t at) __attribute__((target("avx2"))) {
        return _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + at)),
                                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + at)));
    };
    auto diff = _mm256_or_si256(differ(0), differ(size - 32));
    if (size > 64) {
        diff = _mm256_or_si256(diff, _mm256_or_si256(differ(32), differ(size - 64)));
    }
    return _mm256_testz_si256(diff, diff) != 0;
}
#endif

/// v307: 4 to 31 bytes with two overlapping moves of a constant size (ucrt calls before).
template <typename Word>
inline void CopyEnds(u8* dst, const u8* src, size_t size) noexcept {
    Word first, last;
    std::memcpy(&first, src, sizeof(Word));
    std::memcpy(&last, src + size - sizeof(Word), sizeof(Word));
    std::memcpy(dst, &first, sizeof(Word));
    std::memcpy(dst + size - sizeof(Word), &last, sizeof(Word));
}

template <typename Word>
[[nodiscard]] inline bool EqualEnds(const u8* left, const u8* right, size_t size) noexcept {
    Word a, b, c, d;
    std::memcpy(&a, left, sizeof(Word));
    std::memcpy(&b, right, sizeof(Word));
    std::memcpy(&c, left + size - sizeof(Word), sizeof(Word));
    std::memcpy(&d, right + size - sizeof(Word), sizeof(Word));
    return ((a ^ b) | (c ^ d)) == 0;
}

/// memcpy for small uploads: inline AVX2 from 32 bytes up to 4 KiB.
inline void CopyBytes(u8* dst, const u8* src, size_t size) noexcept {
#if defined(ARCHITECTURE_x86_64)
    if (size >= 32 && size <= 4096 && Common::g_cpu_caps.avx2) {
        CopyBytesAvx2(dst, src, size);
        return;
    }
#endif
    if (size < 32 && size >= 4) {
        if (size >= 16) {
            struct Pair {
                u64 low;
                u64 high;
            };
            CopyEnds<Pair>(dst, src, size);
        } else if (size >= 8) {
            CopyEnds<u64>(dst, src, size);
        } else {
            CopyEnds<u32>(dst, src, size);
        }
        return;
    }
    std::memcpy(dst, src, size);
}

[[nodiscard]] inline bool BufferBytesEqual(const u8* left, const u8* right, size_t size) noexcept {
#if defined(ARCHITECTURE_x86_64)
    if (Common::g_cpu_caps.avx2 && size >= 32) {
        return size >= 128 ? BufferBytesEqualAvx2(left, right, size)
                           : BytesEqual32To127Avx2(left, right, size);
    }
#endif
    if (size >= 8 && size < 32) {
        return size >= 16 ? EqualEnds<u64>(left, right, 16) &&
                                EqualEnds<u64>(left + size - 16, right + size - 16, 16)
                          : EqualEnds<u64>(left, right, size);
    }
    if (size >= 4 && size < 8) {
        return EqualEnds<u32>(left, right, size);
    }
    return std::memcmp(left, right, size) == 0;
}

} // namespace VideoCommon
