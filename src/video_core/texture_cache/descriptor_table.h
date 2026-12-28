// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <cstdlib>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "common/common_types.h"
#include "common/div_ceil.h"
#include "video_core/fast_assert.h"
#include "core/memory.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace VideoCommon {

/// A vector of zeros whose memory is only touched where it is used: a table holds 16 MiB of
/// descriptors, of which a game reads a few thousand. Clearing it all took 7 ms of a frame.
template <typename T>
class LazyZeros {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    LazyZeros() = default;
    ~LazyZeros() {
        std::free(data);
    }
    LazyZeros(const LazyZeros&) = delete;
    LazyZeros& operator=(const LazyZeros&) = delete;
    LazyZeros(LazyZeros&& other) noexcept
        : data{std::exchange(other.data, nullptr)}, count{std::exchange(other.count, 0)},
          room{std::exchange(other.room, 0)} {}
    LazyZeros& operator=(LazyZeros&& other) noexcept {
        std::swap(data, other.data);
        std::swap(count, other.count);
        std::swap(room, other.room);
        return *this;
    }

    /// As std::vector's: what is kept keeps its value, what is new is zero.
    void resize(size_t wanted) {
        if (wanted > room) {
            // Fresh pages from the system are zero already, calloc knows it.
            T* const fresh = static_cast<T*>(std::calloc(wanted, sizeof(T)));
            if (fresh == nullptr) {
                throw std::bad_alloc{};
            }
            if (count != 0) {
                std::memcpy(static_cast<void*>(fresh), data, count * sizeof(T));
            }
            std::free(data);
            data = fresh;
            room = wanted;
        } else if (wanted > count) {
            std::memset(static_cast<void*>(data + count), 0, (wanted - count) * sizeof(T));
        }
        count = wanted;
    }
    [[nodiscard]] size_t size() const noexcept {
        return count;
    }
    [[nodiscard]] T* begin() noexcept {
        return data;
    }
    [[nodiscard]] T* end() noexcept {
        return data + count;
    }
    [[nodiscard]] T& operator[](size_t index) noexcept {
        return data[index];
    }
    [[nodiscard]] const T& operator[](size_t index) const noexcept {
        return data[index];
    }

private:
    T* data = nullptr;
    size_t count = 0;
    size_t room = 0;
};

template <typename T, typename Id = u32>
class DescriptorTable {
public:
    [[nodiscard]] bool Synchronize(GPUVAddr gpu_addr, u32 limit) noexcept {
        bool ret = !(current_gpu_addr == gpu_addr && current_limit == limit);
        if (ret) {
            Refresh(gpu_addr, limit);
        }
        return ret;
    }

    void Invalidate() noexcept {
        // Cleared on the next read: the texture cache invalidates every channel's tables for
        // each image it deletes, dozens of times a frame while its collector runs.
        invalidated = true;
        ++binding_generation;
    }

    template <class MemoryManager>
    [[nodiscard]] std::pair<T, bool> Read(const MemoryManager& gpu_memory, u32 index) noexcept {
        DEBUG_ASSERT(index <= current_limit);
        if (invalidated) {
            ClearReadDescriptors();
            invalidated = false;
        }
        const GPUVAddr gpu_addr = current_gpu_addr + index * sizeof(T);
        const u64 page_offset = gpu_addr & Core::Memory::YUZU_PAGEMASK;
        std::pair<T, bool> result;
        // This runs for every texture and sampler of every draw. An entry within one page is
        // contiguous in host memory, so cache the host page pointer across descriptors in the
        // same 4 KiB page while the GPU page table mapping serial is unchanged.
        if (page_offset + sizeof(T) <= Core::Memory::YUZU_PAGESIZE) [[likely]] {
            if constexpr (requires {
                              gpu_memory.GetID();
                              gpu_memory.GetMapSerial();
                          }) {
                const GPUVAddr page_addr = gpu_addr - page_offset;
                const size_t memory_id = gpu_memory.GetID();
                const u64 map_serial = gpu_memory.GetMapSerial();
                auto& cache_entry =
                    page_cache[(page_addr >> Core::Memory::YUZU_PAGEBITS) & (PageCacheSize - 1)];
                const u8* page_ptr = nullptr;
                if (cache_entry.page_addr == page_addr && cache_entry.memory_id == memory_id &&
                    cache_entry.map_serial == map_serial && cache_entry.host_ptr != nullptr)
                    [[likely]] {
                    page_ptr = cache_entry.host_ptr;
                } else if (const u8* const resolved = gpu_memory.GetPointer(page_addr)) {
                    cache_entry.page_addr = page_addr;
                    cache_entry.memory_id = memory_id;
                    cache_entry.map_serial = map_serial;
                    cache_entry.host_ptr = resolved;
                    page_ptr = resolved;
                }
                if (page_ptr != nullptr) [[likely]] {
                    std::memcpy(std::addressof(result.first), page_ptr + page_offset, sizeof(T));
                } else {
                    gpu_memory.ReadBlockUnsafe(gpu_addr, std::addressof(result.first), sizeof(T));
                }
            } else if (const u8* const host_ptr = gpu_memory.GetPointer(gpu_addr)) {
                std::memcpy(std::addressof(result.first), host_ptr, sizeof(T));
            } else {
                gpu_memory.ReadBlockUnsafe(gpu_addr, std::addressof(result.first), sizeof(T));
            }
        } else {
            gpu_memory.ReadBlockUnsafe(gpu_addr, std::addressof(result.first), sizeof(T));
        }
        if ((read_descriptors[index / 64] & (1ULL << (index % 64))) != 0) {
            result.second = result.first != descriptors[index];
        } else {
            read_descriptors[index / 64] |= 1ULL << (index % 64);
            result.second = true;
        }
        if (result.second) {
            descriptors[index] = result.first;
        }
        return result;
    }

    template <class MemoryManager>
    [[nodiscard]] std::pair<const T&, bool> ReadReference(const MemoryManager& gpu_memory,
                                                        u32 index, bool graphics) noexcept {
        static_assert(sizeof(T) == sizeof(std::declval<T>().raw));
        static constexpr bool enabled = true;
        if (!enabled || !graphics) {
            const auto result = Read(gpu_memory, index);
            return {descriptors[index], result.second};
        }
        DEBUG_ASSERT(index <= current_limit);
        if (invalidated) {
            ClearReadDescriptors();
            invalidated = false;
        }
        const GPUVAddr gpu_addr = current_gpu_addr + index * sizeof(T);
        const u64 page_offset = gpu_addr & Core::Memory::YUZU_PAGEMASK;
        const u8* source = nullptr;
        if (page_offset + sizeof(T) <= Core::Memory::YUZU_PAGESIZE) [[likely]] {
            if constexpr (requires { gpu_memory.GetID(); gpu_memory.GetMapSerial(); }) {
                const GPUVAddr page_addr = gpu_addr - page_offset;
                auto& entry =
                    page_cache[(page_addr >> Core::Memory::YUZU_PAGEBITS) & (PageCacheSize - 1)];
                const size_t memory_id = gpu_memory.GetID();
                const u64 map_serial = gpu_memory.GetMapSerial();
                if (entry.page_addr != page_addr || entry.memory_id != memory_id ||
                    entry.map_serial != map_serial || entry.host_ptr == nullptr) {
                    entry = {page_addr, memory_id, map_serial, gpu_memory.GetPointer(page_addr)};
                }
                if (entry.host_ptr != nullptr) {
                    source = entry.host_ptr + page_offset;
                }
            } else {
                source = gpu_memory.GetPointer(gpu_addr);
            }
        }
        T fallback;
        if (source == nullptr) {
            gpu_memory.ReadBlockUnsafe(gpu_addr, &fallback, sizeof(T));
            source = reinterpret_cast<const u8*>(&fallback);
        }
        const u64 bit = u64{1} << (index % 64);
        u64& seen = read_descriptors[index / 64];
        static constexpr bool word_reads = true;
        if (word_reads) {
            static_assert(sizeof(T) == 4 * sizeof(u64));
            std::array<u64, 4> words;
            std::memcpy(&words[0], source, sizeof(u64));
            std::memcpy(&words[1], source + sizeof(u64), sizeof(u64));
            std::memcpy(&words[2], source + 2 * sizeof(u64), sizeof(u64));
            std::memcpy(&words[3], source + 3 * sizeof(u64), sizeof(u64));
            T& cached = descriptors[index];
            const bool changed = (seen & bit) == 0 || words[0] != cached.raw[0] ||
                                 words[1] != cached.raw[1] || words[2] != cached.raw[2] ||
                                 words[3] != cached.raw[3];
            if (changed) {
                cached.raw[0] = words[0];
                cached.raw[1] = words[1];
                cached.raw[2] = words[2];
                cached.raw[3] = words[3];
                seen |= bit;
            }
            return {cached, changed};
        }
        const bool changed = (seen & bit) == 0 ||
                             std::memcmp(source, &descriptors[index], sizeof(T)) != 0;
        if (changed) {
            std::memcpy(&descriptors[index], source, sizeof(T));
            seen |= bit;
        }
        return {descriptors[index], changed};
    }

    void Refresh(GPUVAddr gpu_addr, u32 limit) noexcept {
        ++binding_generation;
        current_gpu_addr = gpu_addr;
        current_limit = limit;
        // Mario Brothership reallocates a lot of times, so use aggressive pre-alloc sizes
        // std::vector<T> by default uses quadratic growth, but that isn't even enough to satisfy brothership
        const size_t num_descriptors = ((limit + 0x80000) & (~0x7ffff)) + 1;
        read_descriptors.resize(Common::DivCeil(num_descriptors, 64U));
        ClearReadDescriptors();
        invalidated = false;
        //
        descriptors.resize(num_descriptors);
        bound_ids.resize(num_descriptors);
    }

    std::vector<u64> read_descriptors;
    LazyZeros<T> descriptors;
    LazyZeros<Id> bound_ids;
    GPUVAddr current_gpu_addr{};
    u32 current_limit{};
    u64 binding_generation{};
    bool invalidated{}; ///< read_descriptors is to be cleared before the next read

private:
    static constexpr size_t PageCacheSize = 16;
    struct PageCacheEntry {
        GPUVAddr page_addr{~GPUVAddr{0}};
        size_t memory_id{~size_t{0}};
        u64 map_serial{};
        const u8* host_ptr{};
    };
    std::array<PageCacheEntry, PageCacheSize> page_cache{};

    void ClearReadDescriptors() noexcept {
        page_cache = {};
        // Reserved capacity is not addressable. A later limit increase clears its new range.
        const size_t words = (std::min)(read_descriptors.size(), size_t{current_limit} / 64 + 1);
        // An id is only set for a descriptor that was read: the others are zero already. Clearing
        // them all wrote megabytes each time an image was deleted.
        for (size_t word = 0; word < words; ++word) {
            for (u64 seen = std::exchange(read_descriptors[word], 0); seen != 0; seen &= seen - 1) {
                const size_t index = word * 64 + static_cast<size_t>(std::countr_zero(seen));
                if (index < bound_ids.size()) {
                    bound_ids[index] = Id{0};
                }
            }
        }
    }
};

} // namespace VideoCommon
