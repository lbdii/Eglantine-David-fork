// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <deque>
#include <limits>
#include <type_traits>
#include "common/container/unordered_set.h"
#include <utility>

#include "common/alignment.h"
#include "common/common_types.h"
#include "video_core/buffer_cache/word_manager.h"

namespace VideoCommon {

template <typename DeviceTracker>
class MemoryTrackerBase {
    static constexpr size_t MAX_CPU_PAGE_BITS = 36; // device addresses (MaxwellDeviceTraits)
    static constexpr size_t HIGHER_PAGE_BITS = 22;
    static constexpr size_t HIGHER_PAGE_SIZE = 1ULL << HIGHER_PAGE_BITS;
    static constexpr size_t HIGHER_PAGE_MASK = HIGHER_PAGE_SIZE - 1ULL;
    static constexpr size_t NUM_HIGH_PAGES = 1ULL << (MAX_CPU_PAGE_BITS - HIGHER_PAGE_BITS);
    static constexpr size_t MANAGER_POOL_SIZE = 32;
    static constexpr size_t WORDS_STACK_NEEDED = HIGHER_PAGE_SIZE / BYTES_PER_WORD;
    static constexpr size_t EPOCH_BLOCK_BITS = 26;

    /// v308: counts that only grow, per 4 MiB region and per 64 MiB block. The sum over a range
    /// stays the same exactly while every part of it does.
    struct RegionEpochs {
        std::array<u64, NUM_HIGH_PAGES> regions{};
        std::array<u64, (1ULL << (MAX_CPU_PAGE_BITS - EPOCH_BLOCK_BITS))> blocks{};
        u64 all{};

        [[nodiscard]] u64 Of(VAddr addr, u64 size) const noexcept {
            const size_t first = addr >> HIGHER_PAGE_BITS;
            const size_t last = (addr + size - 1) >> HIGHER_PAGE_BITS;
            if (first == last) [[likely]] {
                return all + regions[first & (NUM_HIGH_PAGES - 1)];
            }
            return OfMany(addr, size);
        }

        void Bump(VAddr addr, u64 size) noexcept {
            if (size == 0) {
                return;
            }
            const VAddr last = addr + size - 1;
            for (size_t i = addr >> HIGHER_PAGE_BITS; i <= last >> HIGHER_PAGE_BITS; ++i) {
                ++regions[i & (NUM_HIGH_PAGES - 1)];
            }
            for (size_t i = addr >> EPOCH_BLOCK_BITS; i <= last >> EPOCH_BLOCK_BITS; ++i) {
                ++blocks[i & (blocks.size() - 1)];
            }
        }

        void BumpAll() noexcept {
            ++all;
        }

    private:
        [[nodiscard]] u64 OfMany(VAddr addr, u64 size) const noexcept {
            u64 sum = all;
            if (size == 0) {
                return sum;
            }
            const VAddr last = addr + size - 1;
            if (size <= 4 * HIGHER_PAGE_SIZE) {
                for (size_t i = addr >> HIGHER_PAGE_BITS; i <= last >> HIGHER_PAGE_BITS; ++i) {
                    sum += regions[i & (NUM_HIGH_PAGES - 1)];
                }
            } else {
                for (size_t i = addr >> EPOCH_BLOCK_BITS; i <= last >> EPOCH_BLOCK_BITS; ++i) {
                    sum += blocks[i & (blocks.size() - 1)];
                }
            }
            return sum;
        }
    };
    using Manager = WordManager<DeviceTracker, WORDS_STACK_NEEDED, HIGHER_PAGE_SIZE>;

public:
    MemoryTrackerBase(DeviceTracker& device_tracker_) : device_tracker{&device_tracker_} {}
    ~MemoryTrackerBase() = default;

    /// Returns the inclusive CPU modified range in a begin end pair
    [[nodiscard]] std::pair<u64, u64> ModifiedCpuRegion(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePairs<true>(query_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            return manager->ModifiedRegion(Type::CPU, offset, size);
        });
    }

    /// Returns the inclusive GPU modified range in a begin end pair
    [[nodiscard]] std::pair<u64, u64> ModifiedGpuRegion(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePairs<false>(query_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            return manager->ModifiedRegion(Type::GPU, offset, size);
        });
    }

    /// Returns true if a region has been modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePages<true>(query_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            return manager->IsRegionModified(Type::CPU, offset, size);
        });
    }

    /// Returns true if a region has been modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePages<false>(query_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            return manager->IsRegionModified(Type::GPU, offset, size);
        });
    }

    /// Returns true if a region has been marked as Preflushable
    [[nodiscard]] bool IsRegionPreflushable(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePages<false>(query_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            return manager->IsRegionModified(Type::Preflushable, offset, size);
        });
    }

    /// Nx2Perf bind_memo: moves whenever CPU-modified bits of the range may be set (cpu) and
    /// whenever its GPU-modified bits change (gpu). A binding synced clean stays clean while cpu is
    /// unchanged. v308: per range; one count for all of memory moved with every write anywhere.
    [[nodiscard]] u64 CpuEpoch(VAddr cpu_addr, u64 size) const noexcept {
        return cpu_epochs.Of(cpu_addr, size);
    }
    [[nodiscard]] u64 GpuEpoch(VAddr cpu_addr, u64 size) const noexcept {
        return gpu_epochs.Of(cpu_addr, size);
    }
    void BumpGpuEpoch() noexcept {
        gpu_epochs.BumpAll();
    }
    void BumpGpuEpoch(VAddr cpu_addr, u64 size) noexcept {
        gpu_epochs.Bump(cpu_addr, size);
    }

    /// Mark region as CPU modified, notifying the device_tracker about this change
    void MarkRegionAsCpuModified(VAddr dirty_cpu_addr, u64 query_size) {
        cpu_epochs.Bump(dirty_cpu_addr, query_size);
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::CPU, true, manager->cpu_addr + offset, size);
        });
    }

    /// Unmark region as CPU modified, notifying the device_tracker about this change
    void UnmarkRegionAsCpuModified(VAddr dirty_cpu_addr, u64 query_size) {
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::CPU, false, manager->cpu_addr + offset, size);
        });
    }

    /// Mark region as modified from the host GPU
    void MarkRegionAsGpuModified(VAddr dirty_cpu_addr, u64 query_size) noexcept {
        gpu_epochs.Bump(dirty_cpu_addr, query_size);
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::GPU, true, manager->cpu_addr + offset, size);
        });
    }

    /// Mark region as modified from the host GPU
    void MarkRegionAsPreflushable(VAddr dirty_cpu_addr, u64 query_size) noexcept {
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::Preflushable, true, manager->cpu_addr + offset, size);
        });
    }

    /// Unmark region as modified from the host GPU
    void UnmarkRegionAsGpuModified(VAddr dirty_cpu_addr, u64 query_size) noexcept {
        gpu_epochs.Bump(dirty_cpu_addr, query_size);
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::GPU, false, manager->cpu_addr + offset, size);
        });
    }

    /// Unmark region as modified from the host GPU
    void UnmarkRegionAsPreflushable(VAddr dirty_cpu_addr, u64 query_size) noexcept {
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::Preflushable, false, manager->cpu_addr + offset, size);
        });
    }

    /// Mark region as modified from the CPU
    /// but don't mark it as modified until FlusHCachedWrites is called.
    void CachedCpuWrite(VAddr dirty_cpu_addr, u64 query_size) {
        cpu_epochs.Bump(dirty_cpu_addr, query_size);
        IteratePages<true>(dirty_cpu_addr, query_size, [this](Manager* manager, u64 offset, size_t size) {
            const VAddr cpu_address = manager->cpu_addr + offset;
            manager->ChangeRegionState(Type::CachedCPU, true, cpu_address, size);
            cached_pages.insert(u32(cpu_address >> HIGHER_PAGE_BITS));
        });
    }

    /// Flushes cached CPU writes, and notify the device_tracker about the deltas
    void FlushCachedWrites(VAddr query_cpu_addr, u64 query_size) noexcept {
        cpu_epochs.Bump(query_cpu_addr & ~u64{HIGHER_PAGE_MASK},
                        query_size + (query_cpu_addr & HIGHER_PAGE_MASK));
        IteratePages<false>(query_cpu_addr, query_size, [](Manager* manager, [[maybe_unused]] u64 offset, [[maybe_unused]] size_t size) {
            manager->FlushCachedWrites();
        });
    }

    void FlushCachedWrites() noexcept {
        for (auto id : cached_pages) {
            cpu_epochs.Bump(VAddr{id} << HIGHER_PAGE_BITS, HIGHER_PAGE_SIZE);
            top_tier[id]->FlushCachedWrites();
        }
        cached_pages.clear();
    }

    /// Call 'func' for each CPU modified range and unmark those pages as CPU modified
    template <typename Func>
    void ForEachUploadRange(VAddr query_cpu_range, u64 query_size, Func&& func) {
        IteratePages<true>(query_cpu_range, query_size, [&func](Manager* manager, u64 offset, size_t size) {
            manager->ForEachModifiedRange(Type::CPU, true, manager->cpu_addr + offset, size, func);
        });
    }

    /// Call 'func' for each GPU modified range and unmark those pages as GPU modified
    template <typename Func>
    void ForEachDownloadRange(VAddr query_cpu_range, u64 query_size, bool clear, Func&& func) {
        if (clear) {
            gpu_epochs.Bump(query_cpu_range, query_size);
        }
        IteratePages<false>(query_cpu_range, query_size, [&func, clear](Manager* manager, u64 offset, size_t size) {
            manager->ForEachModifiedRange(Type::GPU, clear, manager->cpu_addr + offset, size, func);
        });
    }

    /// Call 'func' for each range marked Preflushable
    template <typename Func>
    void ForEachPreflushableRange(VAddr query_cpu_range, u64 query_size, Func&& func) {
        IteratePages<false>(query_cpu_range, query_size, [&func](Manager* manager, u64 offset, size_t size) {
            manager->ForEachModifiedRange(Type::Preflushable, false, manager->cpu_addr + offset, size, func);
        });
    }

    template <typename Func>
    void ForEachDownloadRangeAndClear(VAddr query_cpu_range, u64 query_size, Func&& func) {
        gpu_epochs.Bump(query_cpu_range, query_size);
        IteratePages<false>(query_cpu_range, query_size, [&func](Manager* manager, u64 offset, size_t size) {
            manager->ForEachModifiedRange(Type::GPU, true, manager->cpu_addr + offset, size, func);
        });
    }

    /// ForEachUploadRange without the clean words (word_manager.h) at either end of each manager's
    /// part of the range: they have nothing to find or change. A per-word form of PR #161's skip.
    template <typename Func>
    void ForEachDirtyUploadRange(VAddr query_cpu_range, u64 query_size, Func&& func) {
        IteratePages<true>(query_cpu_range, query_size, [&func](Manager* manager, u64 offset, size_t size) {
            const u64 dirty =
                manager->DirtyWords(offset / BYTES_PER_WORD, (offset + size - 1) / BYTES_PER_WORD);
            if (dirty == 0) {
                return;
            }
            const u64 begin = (std::max<u64>)(offset, std::countr_zero(dirty) * BYTES_PER_WORD);
            const u64 end =
                (std::min<u64>)(offset + size, (64 - std::countl_zero(dirty)) * BYTES_PER_WORD);
            manager->ForEachModifiedRange(Type::CPU, true, manager->cpu_addr + begin,
                                          static_cast<s64>(end - begin), func);
        });
    }
    /// Requires the range to be protected and CPU-clean, including at partially covered words.
    [[nodiscard]] bool IsRegionUploadClean(VAddr query_cpu_addr, u64 query_size) {
        return !IteratePages<true>(query_cpu_addr, query_size,
                                  [](Manager* manager, u64 offset, size_t size) {
            return manager->DirtyWords(offset / BYTES_PER_WORD,
                                       (offset + size - 1) / BYTES_PER_WORD) != 0 &&
                   (manager->IsRegionModified(Type::CPU, offset, size) ||
                    manager->IsRegionModified(Type::Untracked, offset, size));
        });
    }

    /// v129: once a frame, volatile pages (word_manager.h) count as CPU-modified again; every
    /// 128 frames their write counts halve; with the switch off, every volatile page ends.
    void RefreshVolatilePages() noexcept {
        const bool on = Nx2Perf::On(Nx2Perf::Opt::VolatilePages);
        const bool decay = (++volatile_frames & 127) == 0;
        size_t pages = 0;
        for (Manager* manager : top_tier) {
            if (manager == nullptr) {
                continue;
            }
            if (!on && !manager->any_volatile) {
                continue;
            }
            if (manager->RefreshVolatile(decay && on, !on)) {
                cpu_epochs.Bump(manager->cpu_addr, HIGHER_PAGE_SIZE);
            }
            if (decay) {
                pages += manager->VolatilePageCount();
            }
        }
        if (decay && on && pages != volatile_page_count.load(std::memory_order_relaxed)) {
            volatile_page_count.store(pages, std::memory_order_relaxed);
            static int logs = 0;
            if (logs++ < 40) {
                LOG_INFO(HW_GPU, "Volatile pages: {} ({} KiB) left unprotected", pages, pages * 4);
            }
        }
    }
    template <typename Func>
    void ForEachVolatilePage(Func&& func) const {
        for (const Manager* manager : top_tier) {
            if (manager != nullptr) {
                manager->ForEachVolatilePage(func);
            }
        }
    }
    inline static std::atomic<size_t> volatile_page_count{};

    /// Verify mode: true when the clean words of the managers over a range match a recount.
    [[nodiscard]] bool CleanWordsHold(VAddr query_cpu_addr, u64 query_size) const noexcept {
        const size_t first = query_cpu_addr >> HIGHER_PAGE_BITS;
        const size_t last = (query_cpu_addr + (std::max<u64>)(query_size, 1) - 1) >> HIGHER_PAGE_BITS;
        for (size_t page_index = first; page_index <= last; ++page_index) {
            if (top_tier[page_index] && !top_tier[page_index]->CleanWordsHold()) {
                return false;
            }
        }
        return true;
    }

private:
    template <bool create_region_on_fail, typename Func>
    bool IteratePages(VAddr cpu_address, size_t size, Func&& func) {
        using FuncReturn = typename std::invoke_result<Func, Manager*, u64, size_t>::type;
        static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
        std::size_t remaining_size{size};
        std::size_t page_index{cpu_address >> HIGHER_PAGE_BITS};
        u64 page_offset{cpu_address & HIGHER_PAGE_MASK};
        while (remaining_size > 0) {
            const std::size_t copy_amount{
                std::min<std::size_t>(HIGHER_PAGE_SIZE - page_offset, remaining_size)};
            auto* manager{top_tier[page_index]};
            if (manager) {
                if constexpr (BOOL_BREAK) {
                    if (func(manager, page_offset, copy_amount)) {
                        return true;
                    }
                } else {
                    func(manager, page_offset, copy_amount);
                }
            } else if constexpr (create_region_on_fail) {
                CreateRegion(page_index);
                manager = top_tier[page_index];
                if constexpr (BOOL_BREAK) {
                    if (func(manager, page_offset, copy_amount)) {
                        return true;
                    }
                } else {
                    func(manager, page_offset, copy_amount);
                }
            }
            page_index++;
            page_offset = 0;
            remaining_size -= copy_amount;
        }
        return false;
    }

    template <bool create_region_on_fail, typename Func>
    std::pair<u64, u64> IteratePairs(VAddr cpu_address, size_t size, Func&& func) {
        std::size_t remaining_size{size};
        std::size_t page_index{cpu_address >> HIGHER_PAGE_BITS};
        u64 page_offset{cpu_address & HIGHER_PAGE_MASK};
        u64 begin = (std::numeric_limits<u64>::max)();
        u64 end = 0;
        while (remaining_size > 0) {
            const std::size_t copy_amount{
                std::min<std::size_t>(HIGHER_PAGE_SIZE - page_offset, remaining_size)};
            auto* manager{top_tier[page_index]};
            const auto execute = [&] {
                auto [new_begin, new_end] = func(manager, page_offset, copy_amount);
                if (new_begin != 0 || new_end != 0) {
                    const u64 base_address = page_index << HIGHER_PAGE_BITS;
                    begin = (std::min)(new_begin + base_address, begin);
                    end = (std::max)(new_end + base_address, end);
                }
            };
            if (manager) {
                execute();
            } else if constexpr (create_region_on_fail) {
                CreateRegion(page_index);
                manager = top_tier[page_index];
                execute();
            }
            page_index++;
            page_offset = 0;
            remaining_size -= copy_amount;
        }
        if (begin < end) {
            return std::make_pair(begin, end);
        } else {
            return std::make_pair(0ULL, 0ULL);
        }
    }

    void CreateRegion(std::size_t page_index) {
        const VAddr base_cpu_addr = page_index << HIGHER_PAGE_BITS;
        // A new manager starts with every page CPU-modified
        cpu_epochs.Bump(base_cpu_addr, HIGHER_PAGE_SIZE);
        top_tier[page_index] = GetNewManager(base_cpu_addr);
    }

    Manager* GetNewManager(VAddr base_cpu_address) {
        if (free_managers.empty()) {
            manager_pool.emplace_back();
            auto& last_pool = manager_pool.back();
            for (size_t i = 0; i < MANAGER_POOL_SIZE; i++) {
                new (&last_pool[i]) Manager(0, *device_tracker);
                free_managers.push_back(&last_pool[i]);
            }
        }
        Manager* new_manager = free_managers.front();
        new_manager->cpu_addr = base_cpu_address;
        free_managers.pop_front();
        return new_manager;
    }

    std::array<Manager*, NUM_HIGH_PAGES> top_tier{};
    std::deque<std::array<Manager, MANAGER_POOL_SIZE>> manager_pool;
    std::deque<Manager*> free_managers;
    ::Common::unordered_set<u32> cached_pages;
    DeviceTracker* device_tracker = nullptr;
    RegionEpochs cpu_epochs;
    RegionEpochs gpu_epochs;
    u64 volatile_frames{};
};

} // namespace VideoCommon
