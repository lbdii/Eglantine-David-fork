// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <vector>

#include "common/host_memory.h"
#include "common/alignment.h"
#include "video_core/fast_assert.h"
#include "common/game_ids.h"
#include "common/logging.h"
#include "common/parallel_slices.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "memory_manager.h"
#include "video_core/za_debug.h"
#include "video_core/guest_memory.h"
#include "video_core/host1x/host1x.h"
#include "video_core/invalidation_accumulator.h"
#include <optional>
#include "video_core/memory_manager.h"
#include "video_core/nx2_render_queue.h"
#include "video_core/gpu_split.h"
#include "video_core/nx2_render_thread.h"
#include "video_core/nx2.h"
#include "video_core/nx2_perf.h"
#include "video_core/page_filter.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"
#include "video_core/texture_cache/util.h"

namespace Tegra {
bool MemoryManager::IsShuttingDown() const {
    return system.IsShuttingDown();
}

using Tegra::Memory::GuestMemoryFlags;

std::atomic<size_t> MemoryManager::unique_identifier_generator{};

MemoryManager::MemoryManager(Core::System& system_, MaxwellDeviceMemoryManager& memory_,
                             u64 address_space_bits_, GPUVAddr split_address_, u64 big_page_bits_,
                             u64 page_bits_)
    : system{system_}, memory{memory_}, address_space_bits{address_space_bits_},
      split_address{split_address_}, big_page_bits{big_page_bits_}, entries{}, big_entries{},
      page_table{address_space_bits, address_space_bits + page_bits - 38,
                 page_bits != big_page_bits ? page_bits : 0},
      kind_map{PTEKind::INVALID},
      unique_identifier{unique_identifier_generator.fetch_add(1, std::memory_order_acq_rel)},
      accumulator{} {
    ASSERT(page_bits_ == page_bits);
    address_space_size = 1ULL << address_space_bits;
    big_page_size = 1ULL << big_page_bits;
    big_page_mask = big_page_size - 1ULL;
    const u64 page_table_bits = address_space_bits - page_bits;
    const u64 big_page_table_bits = address_space_bits - big_page_bits;
    const u64 page_table_size = 1ULL << page_table_bits;
    const u64 big_page_table_size = 1ULL << big_page_table_bits;
    page_table_mask = page_table_size - 1;
    big_page_table_mask = big_page_table_size - 1;

    big_page_table_dev.ResizeAndClear(big_page_table_size);
    big_page_table_dev.CommitAll();
    big_entries.resize(big_page_table_size / 32, 0);
    big_page_continuous.resize(big_page_table_size / continuous_bits, 0);
    entries.resize(page_table_size / 32, 0);
}

MemoryManager::MemoryManager(Core::System& system_, u64 address_space_bits_,
                             GPUVAddr split_address_, u64 big_page_bits_, u64 page_bits_)
    : MemoryManager(system_, system_.Host1x().MemoryManager(), address_space_bits_, split_address_,
                    big_page_bits_, page_bits_) {}

void MemoryManager::SetNativeSyncpointShim(GPUVAddr address) {
    native_syncpoint_shim.store(address, std::memory_order_release);
}

MemoryManager::~MemoryManager() = default;

MemoryManager::EntryType MemoryManager::GetEntry(size_t position, bool is_big_page) const {
    if (is_big_page) {
        position = position >> big_page_bits;
        const u64 entry_mask = big_entries[position / 32];
        const size_t sub_index = position % 32;
        return static_cast<EntryType>((entry_mask >> (2 * sub_index)) & 0x03ULL);
    } else {
        position = position >> page_bits;
        const u64 entry_mask = entries[position / 32];
        const size_t sub_index = position % 32;
        return static_cast<EntryType>((entry_mask >> (2 * sub_index)) & 0x03ULL);
    }
}

void MemoryManager::SetEntry(size_t position, MemoryManager::EntryType entry, bool is_big_page) {
    if (is_big_page) {
        position = position >> big_page_bits;
        const u64 entry_mask = big_entries[position / 32];
        const size_t sub_index = position % 32;
        big_entries[position / 32] =
            (~(3ULL << sub_index * 2) & entry_mask) | (static_cast<u64>(entry) << sub_index * 2);
    } else {
        position = position >> page_bits;
        const u64 entry_mask = entries[position / 32];
        const size_t sub_index = position % 32;
        entries[position / 32] =
            (~(3ULL << sub_index * 2) & entry_mask) | (static_cast<u64>(entry) << sub_index * 2);
    }
}

PTEKind MemoryManager::GetPageKind(GPUVAddr gpu_addr) const {
    std::unique_lock<std::mutex> lock(guard);
    return kind_map.GetValueAt(gpu_addr);
}

inline bool MemoryManager::IsBigPageContinuous(size_t big_page_index) const {
    const u64 entry_mask = big_page_continuous[big_page_index / continuous_bits];
    const size_t sub_index = big_page_index % continuous_bits;
    return ((entry_mask >> sub_index) & 0x1ULL) != 0;
}

inline void MemoryManager::SetBigPageContinuous(size_t big_page_index, bool value) {
    const u64 continuous_mask = big_page_continuous[big_page_index / continuous_bits];
    const size_t sub_index = big_page_index % continuous_bits;
    big_page_continuous[big_page_index / continuous_bits] =
        (~(1ULL << sub_index) & continuous_mask) | (value ? 1ULL << sub_index : 0);
}

GPUVAddr MemoryManager::PageTableOp(GPUVAddr gpu_addr, [[maybe_unused]] DAddr dev_addr, size_t size,
                                    PTEKind kind, MemoryManager::EntryType entry_type) {
    if (gpu_addr >= address_space_size || size > address_space_size - gpu_addr) {
        LOG_ERROR(HW_GPU, "GPU range {:#x}+{:#x} past the end of its address space", gpu_addr, size);
        return gpu_addr;
    }
    [[maybe_unused]] u64 remaining_size{size};
    if (entry_type == EntryType::Mapped) {
        page_table.ReserveRange(gpu_addr, size);
    }
    // The caches hear about each run of pages whose entry changed in one call, not page by page
    // (a 1.45 GB Switch 2 region made ~370,000 texture cache scans).
    GPUVAddr modified_start{};
    u64 modified_size{};
    const auto flush_modified = [&] {
        if (modified_size != 0) {
            rasterizer->ModifyGPUMemory(unique_identifier, modified_start, modified_size);
            modified_size = 0;
        }
    };
    for (u64 offset{}; offset < size; offset += page_size) {
        const GPUVAddr current_gpu_addr = gpu_addr + offset;
        [[maybe_unused]] const auto current_entry_type = GetEntry(current_gpu_addr, false);
        SetEntry(current_gpu_addr, entry_type, false);
        const bool changed_backing = entry_type == EntryType::Mapped &&
                                     current_entry_type == EntryType::Mapped &&
                                     page_table[PageEntryIndex(current_gpu_addr, false)] !=
                                         static_cast<u32>((dev_addr + offset) >> cpu_page_bits);
        if (current_entry_type != entry_type || changed_backing) {
            if (modified_size == 0) {
                modified_start = current_gpu_addr;
            }
            modified_size += page_size;
        } else {
            flush_modified();
        }
        if (entry_type == EntryType::Mapped) {
            const DAddr current_dev_addr = dev_addr + offset;
            const auto index = PageEntryIndex(current_gpu_addr, false);
            const u32 sub_value = static_cast<u32>(current_dev_addr >> cpu_page_bits);
            page_table[index] = sub_value;
        }
        remaining_size -= page_size;
    }
    flush_modified();
    {
        std::unique_lock<std::mutex> lock(guard);
        kind_map.Map(gpu_addr, gpu_addr + size, kind);
    }
    if (VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::Bounds)) {
        UpdateContinuousRuns(gpu_addr, size);
    } else {
        map_serial.fetch_add(1, std::memory_order_release);
    }
    return gpu_addr;
}

GPUVAddr MemoryManager::BigPageTableOp(GPUVAddr gpu_addr, [[maybe_unused]] DAddr dev_addr,
                                       size_t size, PTEKind kind,
                                       MemoryManager::EntryType entry_type) {
    if (gpu_addr >= address_space_size || size > address_space_size - gpu_addr) {
        LOG_ERROR(HW_GPU, "GPU range {:#x}+{:#x} past the end of its address space", gpu_addr, size);
        return gpu_addr;
    }
    [[maybe_unused]] u64 remaining_size{size};
    GPUVAddr modified_start{};
    u64 modified_size{};
    const auto flush_modified = [&] {
        if (modified_size != 0) {
            rasterizer->ModifyGPUMemory(unique_identifier, modified_start, modified_size);
            modified_size = 0;
        }
    };
    for (u64 offset{}; offset < size; offset += big_page_size) {
        const GPUVAddr current_gpu_addr = gpu_addr + offset;
        [[maybe_unused]] const auto current_entry_type = GetEntry(current_gpu_addr, true);
        SetEntry(current_gpu_addr, entry_type, true);
        const bool changed_backing = entry_type == EntryType::Mapped &&
                                     current_entry_type == EntryType::Mapped &&
                                     big_page_table_dev[PageEntryIndex(current_gpu_addr, true)] !=
                                         static_cast<u32>((dev_addr + offset) >> cpu_page_bits);
        if (current_entry_type != entry_type || changed_backing) {
            if (modified_size == 0) {
                modified_start = current_gpu_addr;
            }
            modified_size += big_page_size;
        } else {
            flush_modified();
        }
        if (entry_type == EntryType::Mapped) {
            const DAddr current_dev_addr = dev_addr + offset;
            const auto index = PageEntryIndex(current_gpu_addr, true);
            const u32 sub_value = static_cast<u32>(current_dev_addr >> cpu_page_bits);
            big_page_table_dev.Set(index, sub_value);
            const bool is_continuous = ([&] {
                uintptr_t base_ptr{
                    reinterpret_cast<uintptr_t>(memory.GetPointer<u8>(current_dev_addr))};
                if (base_ptr == 0) {
                    return false;
                }
                for (DAddr start_cpu = current_dev_addr + page_size;
                     start_cpu < current_dev_addr + big_page_size; start_cpu += page_size) {
                    base_ptr += page_size;
                    auto next_ptr = reinterpret_cast<uintptr_t>(memory.GetPointer<u8>(start_cpu));
                    if (next_ptr == 0 || base_ptr != next_ptr) {
                        return false;
                    }
                }
                return true;
            })();
            SetBigPageContinuous(index, is_continuous);
        }
        remaining_size -= big_page_size;
    }
    flush_modified();
    {
        std::unique_lock<std::mutex> lock(guard);
        kind_map.Map(gpu_addr, gpu_addr + size, kind);
    }
    if (VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::Bounds)) {
        UpdateContinuousRuns(gpu_addr, size);
    } else {
        map_serial.fetch_add(1, std::memory_order_release);
    }
    return gpu_addr;
}

void MemoryManager::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
}

void MemoryManager::PreserveMapping(GPUVAddr gpu_addr, std::size_t size) {
    if (!UsesNativeTiling() || rasterizer == nullptr || size == 0) {
        return;
    }
    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> ranges;
    GetSubmappedRangeImpl<false>(gpu_addr, size, ranges);
    for (const auto& [address, bytes] : ranges) {
        rasterizer->FlushRegion(address, bytes, VideoCommon::CacheType::All);
    }
}

GPUVAddr MemoryManager::Map(GPUVAddr gpu_addr, DAddr dev_addr, std::size_t size, PTEKind kind,
                            bool is_big_pages) {
    if (UsesNativeTiling() && rasterizer != nullptr && size != 0 &&
        !IsMappedContinuouslyTo(gpu_addr, dev_addr, size)) {
        const auto begin = std::chrono::steady_clock::now();
        SCOPE_EXIT {
            if (size >= (16ULL << 20)) {
                LOG_INFO(HW_GPU, "Pool mapped: {:#x} -> {:#x}, {} MiB, flushes took {:.1f} ms",
                         gpu_addr, dev_addr, size >> 20,
                         std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - begin)
                             .count());
            }
        };
        PreserveMapping(gpu_addr, size);
        // Another virtual view can own the newest image contents at this device address.
        // Publish it while its translation is valid, then make sampled aliases reload it.
        rasterizer->FlushRegion(dev_addr, size, VideoCommon::CacheType::All);
        rasterizer->InvalidateRegion(dev_addr, size, VideoCommon::CacheType::TextureCache);
    }
    if (is_big_pages)
        return BigPageTableOp(gpu_addr, dev_addr, size, kind, EntryType::Mapped);
    return PageTableOp(gpu_addr, dev_addr, size, kind, EntryType::Mapped);
}

GPUVAddr MemoryManager::MapSparse(GPUVAddr gpu_addr, std::size_t size, bool is_big_pages) {
    PreserveMapping(gpu_addr, size);
    if (is_big_pages)
        return BigPageTableOp(gpu_addr, 0, size, PTEKind::INVALID, EntryType::Reserved);
    return PageTableOp(gpu_addr, 0, size, PTEKind::INVALID, EntryType::Reserved);
}

void MemoryManager::Unmap(GPUVAddr gpu_addr, std::size_t size) {
    if (size == 0) {
        return;
    }
    // v357: Ocarina of Time unmaps its scene pools (288 and 32 MiB) on the way to another area. What
    // the GPU drew there was downloaded first, 220-360 ms in one frame, for memory the game gives
    // up. Smaller ranges are kept as before (tiles moved between addresses keep their contents).
    // EDEN_NX2_UNMAP_KEEP=1 downloads always.
    constexpr std::size_t PoolSize = 16ULL << 20;
    static const bool keep_all = [] {
        const char* const value = std::getenv("EDEN_NX2_UNMAP_KEEP");
        return value != nullptr && value[0] == '1';
    }();
    const bool pool = size >= PoolSize && UsesNativeTiling();
    const auto begin = std::chrono::steady_clock::now();
    const bool drop = pool && !keep_all &&
                      Settings::GetCurrentProgramID() == Common::GameIds::OcarinaOfTimeProgramId;
    if (!drop) {
        PreserveMapping(gpu_addr, size);
    }
    if (pool) {
        LOG_INFO(HW_GPU, "Pool unmapped: {:#x}, {} MiB, {} in {:.1f} ms", gpu_addr, size >> 20,
                 drop ? "GPU contents dropped" : "GPU contents downloaded",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
                     .count());
    }
    GetSubmappedRangeImpl<false>(gpu_addr, size, page_stash);

    for (const auto& [map_addr, map_size] : page_stash) {
        rasterizer->UnmapMemory(map_addr, map_size);
    }
    page_stash.clear();

    BigPageTableOp(gpu_addr, 0, size, PTEKind::INVALID, EntryType::Free);
    PageTableOp(gpu_addr, 0, size, PTEKind::INVALID, EntryType::Free);
}

std::optional<DAddr> MemoryManager::GpuToCpuAddress(GPUVAddr gpu_addr) const {
    // v307: straight from the page tables (Translate). The thread-local caches used before took
    // some 25 instructions and 64 KiB of the first cache levels to save two loads.
    const DAddr device = Translate(gpu_addr);
    if (device == NoDevice) [[unlikely]] {
        if (IsWithinGPUAddressRange(gpu_addr) &&
            (GetEntry(gpu_addr, true) == EntryType::Mapped ||
             GetEntry(gpu_addr, false) == EntryType::Mapped)) {
            LOG_ERROR(HW_GPU, "GPU address {:#x} maps outside the device space", gpu_addr);
        }
        return std::nullopt;
    }
    return device;
}

std::optional<DAddr> MemoryManager::GpuToCpuAddress(GPUVAddr addr, std::size_t size) const {
    size_t page_index{addr >> page_bits};
    const size_t page_last{(addr + size + page_size - 1) >> page_bits};
    while (page_index < page_last) {
        const auto page_addr{GpuToCpuAddress(page_index << page_bits)};
        if (page_addr) {
            return page_addr;
        }
        ++page_index;
    }
    return std::nullopt;
}

namespace {
// v181 (EDEN_NX2_RENDER_THREAD=3): a read on the GPU back thread of memory a queued constant
// buffer write targets waits for the render thread to run it.
inline void Nx2BackWrite() {
    if (VideoCommon::Nx2Render::Mode() == 3) [[unlikely]] {
        if (VideoCommon::Nx2Render::Queueing()) {
            VideoCommon::Nx2Render::RenderQueue::Get().Drain(3);
        }
    }
}
inline void Nx2BackRead(u64 begin, u64 size) {
    if (VideoCommon::Nx2Render::Mode() == 3) [[unlikely]] {
        if (VideoCommon::Nx2Render::Queueing()) {
            auto& queue = VideoCommon::Nx2Render::RenderQueue::Get();
            if (queue.MayOverlapPending(begin, begin + size)) {
                queue.Drain(2);
            }
        }
    }
}
} // Anonymous namespace

template <typename T>
T MemoryManager::Read(GPUVAddr addr) const {
    Nx2BackRead(addr, sizeof(T));
    if constexpr (sizeof(T) == sizeof(u32)) {
        const auto shim = native_syncpoint_shim.load(std::memory_order_acquire);
        if (shim && addr >= shim && addr - shim < NumShimSyncpoints * sizeof(u32) &&
            Common::IsAligned(addr - shim, sizeof(u32))) {
            return static_cast<T>(system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(
                static_cast<u32>((addr - shim) / sizeof(u32))));
        }
    }

    if (auto page_pointer{GetPointer(addr)}; page_pointer) {
        // NOTE: Avoid adding any extra logic to this fast-path block
        T value;
        std::memcpy(&value, page_pointer, sizeof(T));
        return value;
    }

    static std::atomic<u32> reported{};
    if (reported.fetch_add(1) < 16) {
        LOG_ERROR(HW_GPU, "Read{} of unmapped GPU address {:#x}", sizeof(T) * 8, addr);
    }

    return {};
}

u32 MemoryManager::ReadU32(GPUVAddr addr, ReadPageCache& cache) const {
    Nx2BackRead(addr, sizeof(u32));
    const auto shim = native_syncpoint_shim.load(std::memory_order_acquire);
    if (shim && addr >= shim && addr - shim < NumShimSyncpoints * sizeof(u32)) {
        return Read<u32>(addr);
    }
    const GPUVAddr offset = addr & (page_size - 1);
    if (offset > page_size - sizeof(u32)) {
        return Read<u32>(addr); // Crosses into the next page
    }
    const GPUVAddr page = addr - offset;
    if (page != cache.page) {
        cache.page = page;
        cache.pointer = GetPointer(page);
    }
    if (cache.pointer == nullptr) {
        return Read<u32>(addr); // Unmapped or sparse: Read logs and handles it
    }
    u32 value;
    std::memcpy(&value, cache.pointer + offset, sizeof(value));
    return value;
}

template <typename T>
void MemoryManager::Write(GPUVAddr addr, T data) {
    if (auto page_pointer{GetPointer(addr)}; page_pointer) {
        // NOTE: Avoid adding any extra logic to this fast-path block
        std::memcpy(page_pointer, &data, sizeof(T));
        return;
    }
    // A Switch 2 sparse block nobody wrote yet gets its memory now.
    Tegra::Nx2BackSparseWrite(addr, sizeof(T), &data);
    if (auto page_pointer{GetPointer(addr)}; page_pointer) {
        std::memcpy(page_pointer, &data, sizeof(T));
        return;
    }

    static std::atomic<u32> reported{};
    if (reported.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_ERROR(HW_GPU, "Write{} of unmapped GPU address {:#x}", sizeof(T) * 8, addr);
    }
}

template u8 MemoryManager::Read<u8>(GPUVAddr addr) const;
template u16 MemoryManager::Read<u16>(GPUVAddr addr) const;
template u32 MemoryManager::Read<u32>(GPUVAddr addr) const;
template u64 MemoryManager::Read<u64>(GPUVAddr addr) const;
template void MemoryManager::Write<u8>(GPUVAddr addr, u8 data);
template void MemoryManager::Write<u16>(GPUVAddr addr, u16 data);
template void MemoryManager::Write<u32>(GPUVAddr addr, u32 data);
template void MemoryManager::Write<u64>(GPUVAddr addr, u64 data);

u8* MemoryManager::GetPointer(GPUVAddr gpu_addr) {
    if (u8* const kept = OverlayPointer(gpu_addr)) [[unlikely]] {
        return kept;
    }
    const auto address{GpuToCpuAddress(gpu_addr)};
    if (!address) {
        return {};
    }

    return memory.GetPointer<u8>(*address);
}

const u8* MemoryManager::GetPointer(GPUVAddr gpu_addr) const {
    if (u8* const kept = OverlayPointer(gpu_addr)) [[unlikely]] {
        return kept;
    }
    const auto address{GpuToCpuAddress(gpu_addr)};
    if (!address) {
        return {};
    }

    return memory.GetPointer<u8>(*address);
}

#if defined(_MSC_VER) && !defined(__clang__) // no need for gcc / clang but msvc's compiler is more
                                             // conservative with inlining.
#pragma inline_recursion(on)
#endif

template <typename FuncMapped, typename FuncReserved, typename FuncUnmapped>
inline void MemoryManager::MemoryOperation(GPUVAddr gpu_src_addr, std::size_t size,
                                           bool is_big_page, FuncMapped&& func_mapped,
                                           FuncReserved&& func_reserved,
                                           FuncUnmapped&& func_unmapped) const {
    if (!IsWithinGPUAddressRange(gpu_src_addr) || size > address_space_size - gpu_src_addr) {
        return;
    }
    using FuncMappedReturn =
        typename std::invoke_result<FuncMapped, std::size_t, std::size_t, std::size_t>::type;
    using FuncReservedReturn =
        typename std::invoke_result<FuncReserved, std::size_t, std::size_t, std::size_t>::type;
    using FuncUnmappedReturn =
        typename std::invoke_result<FuncUnmapped, std::size_t, std::size_t, std::size_t>::type;
    static constexpr bool BOOL_BREAK_MAPPED = std::is_same_v<FuncMappedReturn, bool>;
    static constexpr bool BOOL_BREAK_RESERVED = std::is_same_v<FuncReservedReturn, bool>;
    static constexpr bool BOOL_BREAK_UNMAPPED = std::is_same_v<FuncUnmappedReturn, bool>;
    u64 used_page_size;
    u64 used_page_mask;
    u64 used_page_bits;
    if (is_big_page) {
        used_page_size = big_page_size;
        used_page_mask = big_page_mask;
        used_page_bits = big_page_bits;
    } else {
        used_page_size = page_size;
        used_page_mask = page_mask;
        used_page_bits = page_bits;
    }
    std::size_t remaining_size{size};
    std::size_t page_index{gpu_src_addr >> used_page_bits};
    std::size_t page_offset{gpu_src_addr & used_page_mask};
    GPUVAddr current_address = gpu_src_addr;

    while (remaining_size > 0) {
        const std::size_t copy_amount{
            (std::min)(static_cast<std::size_t>(used_page_size) - page_offset, remaining_size)};
        auto entry = GetEntry(current_address, is_big_page);
        if (entry == EntryType::Mapped) [[likely]] {
            if constexpr (BOOL_BREAK_MAPPED) {
                if (func_mapped(page_index, page_offset, copy_amount)) {
                    return;
                }
            } else {
                func_mapped(page_index, page_offset, copy_amount);
            }

        } else if (entry == EntryType::Reserved) {
            if constexpr (BOOL_BREAK_RESERVED) {
                if (func_reserved(page_index, page_offset, copy_amount)) {
                    return;
                }
            } else {
                func_reserved(page_index, page_offset, copy_amount);
            }

        } else [[unlikely]] {
            if constexpr (BOOL_BREAK_UNMAPPED) {
                if (func_unmapped(page_index, page_offset, copy_amount)) {
                    return;
                }
            } else {
                func_unmapped(page_index, page_offset, copy_amount);
            }
        }
        page_index++;
        page_offset = 0;
        remaining_size -= copy_amount;
        current_address += copy_amount;
    }
}

void MemoryManager::ReadBlockImpl(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size,
                                  [[maybe_unused]] VideoCommon::CacheType which,
                                  bool unsafe) const {
    Nx2BackRead(gpu_src_addr, size);
    if (!IsWithinGPUAddressRange(gpu_src_addr) || size > address_space_size - gpu_src_addr) {
        std::memset(dest_buffer, 0, size);
        return;
    }
    auto set_to_zero = [&]([[maybe_unused]] std::size_t page_index,
                           [[maybe_unused]] std::size_t offset, std::size_t copy_amount) {
        std::memset(dest_buffer, 0, copy_amount);
        dest_buffer = static_cast<u8*>(dest_buffer) + copy_amount;
    };
    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (DAddr(page_table[page_index]) << cpu_page_bits) + offset;
        if (!unsafe) {
            rasterizer->FlushRegion(dev_addr_base, copy_amount, which);
        }
        // A device page without memory (a sparse block nobody wrote yet) reads zero.
        if (const u8* physical = memory.GetPointer<u8>(dev_addr_base)) [[likely]] {
            std::memcpy(dest_buffer, physical, copy_amount);
        } else {
            std::memset(dest_buffer, 0, copy_amount);
        }
        dest_buffer = static_cast<u8*>(dest_buffer) + copy_amount;
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (DAddr(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if (!unsafe) {
            rasterizer->FlushRegion(dev_addr_base, copy_amount, which);
        }
        // A continuous big page may still have no host memory (a Switch 2 region backed as it is
        // written, while its backing is pending): the per-page copy handles that.
        u8* const physical =
            IsBigPageContinuous(page_index) ? memory.GetPointer<u8>(dev_addr_base) : nullptr;
        if (physical != nullptr) [[likely]] {
            std::memcpy(dest_buffer, physical, copy_amount);
        } else {
            memory.ReadBlockUnsafe(dev_addr_base, dest_buffer, copy_amount);
        }
        dest_buffer = static_cast<u8*>(dest_buffer) + copy_amount;
    };
    auto read_short_pages = [&](std::size_t page_index, std::size_t offset,
                                std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation(base, copy_amount, false, mapped_normal, set_to_zero, set_to_zero);
    };
    MemoryOperation(gpu_src_addr, size, true, mapped_big, set_to_zero, read_short_pages);
}

bool MemoryManager::HostPieces(GPUVAddr gpu_addr, std::size_t size,
                               std::vector<HostPiece>& pieces) const {
    pieces.clear();
    if (!IsWithinGPUAddressRange(gpu_addr) || size > address_space_size - gpu_addr) {
        return false;
    }
    if (const auto shim = native_syncpoint_shim.load(std::memory_order_acquire);
        shim && gpu_addr < shim + NumShimSyncpoints * sizeof(u32) && gpu_addr + size > shim) {
        return false;
    }
    Nx2BackRead(gpu_addr, size);
    const auto add = [&](const u8* data, std::size_t bytes) {
        if (!pieces.empty()) {
            HostPiece& last = pieces.back();
            if (data == nullptr ? last.data == nullptr
                                : last.data != nullptr && last.data + last.size == data) {
                last.size += bytes;
                return;
            }
        }
        pieces.push_back({data, bytes});
    };
    const auto zero = [&](std::size_t, std::size_t, std::size_t bytes) { add(nullptr, bytes); };
    const auto normal = [&](std::size_t page, std::size_t offset, std::size_t bytes) {
        add(memory.GetPointer<u8>((DAddr(page_table[page]) << cpu_page_bits) + offset), bytes);
    };
    const auto big = [&](std::size_t page, std::size_t offset, std::size_t bytes) {
        const DAddr base = (DAddr(big_page_table_dev[page]) << cpu_page_bits) + offset;
        const u8* const data =
            IsBigPageContinuous(page) ? memory.GetPointer<u8>(base) : nullptr;
        if (data != nullptr) {
            add(data, bytes);
            return;
        }
        for (std::size_t at = 0; at < bytes;) {
            const std::size_t part = (std::min<std::size_t>)(
                bytes - at, Core::DEVICE_PAGESIZE - ((base + at) & Core::DEVICE_PAGEMASK));
            add(memory.GetPointer<u8>(base + at), part);
            at += part;
        }
    };
    const auto short_pages = [&](std::size_t page, std::size_t offset, std::size_t bytes) {
        MemoryOperation((page << big_page_bits) + offset, bytes, false, normal, zero, zero);
    };
    MemoryOperation(gpu_addr, size, true, big, zero, short_pages);
    return true;
}

void MemoryManager::ReadBlock(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size,
                              VideoCommon::CacheType which) const {
    // v380: textures the GPU decodes were still read here by one thread (27% of a 305 ms frame):
    // what the GPU wrote comes back first, then the copy is split.
    constexpr std::size_t FlushFirstMin = 0x4000;
    if (size >= FlushFirstMin) {
        FlushRegion(gpu_src_addr, size, which);
        ReadBlockUnsafe(gpu_src_addr, dest_buffer, size);
        return;
    }
    ReadBlockImpl(gpu_src_addr, dest_buffer, size, which, false);
}

void MemoryManager::ReadBlockUnsafe(GPUVAddr gpu_src_addr, void* dest_buffer,
                                    const std::size_t size) const {
    // Small reads within one 4 KiB page (texture and sampler descriptors, several per draw): one
    // translation and a copy, as Read<T> does, instead of the page walk (~3% of the GPU thread
    // in title 1). Anything else, unmapped or sparse pages included, takes the full path.
    constexpr std::size_t SmallPage = 0x1000;
    if (size <= SmallPage && (gpu_src_addr & (SmallPage - 1)) + size <= SmallPage) {
        if (const u8* const pointer = GetPointer(gpu_src_addr)) {
            std::memcpy(dest_buffer, pointer, size);
            return;
        }
    }
    // Large reads (textures) on several threads. Counted: their speed tells whether the host is
    // finding pages (3 to 5 GB/s) or only copying (10 and more).
    const bool large = size >= 0x40000;
    const auto begin_time = large ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
    SCOPE_EXIT {
        if (large) {
            static std::atomic<u64> bytes_read{}, nanoseconds{}, reads{};
            static std::atomic<s64> logged{};
            const auto now = std::chrono::steady_clock::now();
            bytes_read += size;
            nanoseconds += static_cast<u64>((now - begin_time).count());
            ++reads;
            const s64 second =
                std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
            s64 last = logged.load(std::memory_order_relaxed);
            if (second - last >= 2 && logged.compare_exchange_strong(last, second)) {
                const u64 ns = (std::max<u64>)(nanoseconds.exchange(0), 1);
                const u64 total = bytes_read.exchange(0);
                LOG_INFO(HW_GPU, "Large reads: {} of {} MiB in {} ms ({:.1f} GB/s)",
                         reads.exchange(0), total >> 20, ns / 1000000,
                         static_cast<double>(total) / static_cast<double>(ns));
            }
        }
    };
    if (size >= 0x10000 && Common::MemoryWasLow()) [[unlikely]] {
        Common::PageInBatch batch;
        for (GPUVAddr at = gpu_src_addr; at < gpu_src_addr + size;) {
            const size_t part = (std::min<size_t>)(SmallPage - (at & (SmallPage - 1)),
                                                   gpu_src_addr + size - at);
            if (const u8* const pointer = GetPointer(at)) {
                batch.Add(pointer, part);
            }
            at += part;
        }
    }
    Common::ParallelBytes(size, [&](size_t begin, size_t bytes) {
        ReadBlockImpl(gpu_src_addr + begin, static_cast<u8*>(dest_buffer) + begin, bytes,
                      VideoCommon::CacheType::None, true);
    });
}

void MemoryManager::ReadWordsUnsafe(GPUVAddr gpu_src_addr, u32* dest, std::size_t count) const {
    Nx2BackRead(gpu_src_addr, count * sizeof(u32));
    const std::size_t size = count * sizeof(u32);
    const auto shim = native_syncpoint_shim.load(std::memory_order_acquire);
    if (shim && gpu_src_addr < shim + NumShimSyncpoints * sizeof(u32) &&
        gpu_src_addr + size > shim) {
        for (std::size_t i = 0; i < count; ++i) {
            dest[i] = Read<u32>(gpu_src_addr + i * sizeof(u32));
        }
        return;
    }
    ReadBlockUnsafe(gpu_src_addr, dest, size);
}

void MemoryManager::WriteBlockImpl(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size,
                                   [[maybe_unused]] VideoCommon::CacheType which, bool unsafe) {
    Nx2BackWrite();
    if (false) {
        // v184 (off: froze at boot): the caches see writes on the render thread, in order.
        auto& queue = VideoCommon::Nx2Render::RenderQueue::Get();
        queue.NotePendingWrite(gpu_dest_addr, gpu_dest_addr + size);
        std::vector<u8> bytes(static_cast<const u8*>(src_buffer),
                              static_cast<const u8*>(src_buffer) + size);
        queue.Post([this, gpu_dest_addr, which, bytes = std::move(bytes)] {
            WriteBlockImpl(gpu_dest_addr, bytes.data(), bytes.size(), which, false);
        });
        return;
    }
    VideoCommon::ZaDebug::NoteWrite(gpu_dest_addr, src_buffer, size);
    // Give Switch 2 sparse pages the write lands on their memory first (otherwise it is dropped).
    Tegra::Nx2BackSparseWrite(gpu_dest_addr, size, src_buffer);
    auto just_advance = [&]([[maybe_unused]] std::size_t page_index,
                            [[maybe_unused]] std::size_t offset, std::size_t copy_amount) {
        src_buffer = static_cast<const u8*>(src_buffer) + copy_amount;
    };
    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (DAddr(page_table[page_index]) << cpu_page_bits) + offset;
        if (!unsafe) {
            rasterizer->PrepareRegionWrite(dev_addr_base, copy_amount, which);
        }
        if (u8* physical = memory.GetPointer<u8>(dev_addr_base)) [[likely]] {
            std::memcpy(physical, src_buffer, copy_amount);
        }
        // After the copy: the buffer cache may upload the written bytes from guest memory.
        if (!unsafe) {
            rasterizer->InvalidateRegion(dev_addr_base, copy_amount, which);
        }
        src_buffer = static_cast<const u8*>(src_buffer) + copy_amount;
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (DAddr(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if (!unsafe) {
            rasterizer->PrepareRegionWrite(dev_addr_base, copy_amount, which);
        }
        u8* const physical =
            IsBigPageContinuous(page_index) ? memory.GetPointer<u8>(dev_addr_base) : nullptr;
        if (physical != nullptr) [[likely]] {
            std::memcpy(physical, src_buffer, copy_amount);
        } else {
            memory.WriteBlockUnsafe(dev_addr_base, src_buffer, copy_amount);
        }
        if (!unsafe) {
            rasterizer->InvalidateRegion(dev_addr_base, copy_amount, which);
        }
        src_buffer = static_cast<const u8*>(src_buffer) + copy_amount;
    };
    auto write_short_pages = [&](std::size_t page_index, std::size_t offset,
                                 std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation(base, copy_amount, false, mapped_normal, just_advance, just_advance);
    };
    MemoryOperation(gpu_dest_addr, size, true, mapped_big, just_advance, write_short_pages);
}

void MemoryManager::WriteBlock(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size,
                               VideoCommon::CacheType which) {
    WriteBlockImpl(gpu_dest_addr, src_buffer, size, which, false);
}

void MemoryManager::WriteBlockLarge(GPUVAddr gpu_dest_addr, const void* src_buffer,
                                    std::size_t size) {
    constexpr std::size_t Slice = 0x40000;
    if (size < Slice * 4) {
        WriteBlock(gpu_dest_addr, src_buffer, size);
        return;
    }
    // The steps of WriteBlockImpl, each for the whole range before the next.
    Nx2BackWrite();
    VideoCommon::ZaDebug::NoteWrite(gpu_dest_addr, src_buffer, size);
    Tegra::Nx2BackSparseWrite(gpu_dest_addr, size, src_buffer);
    struct Part {
        DAddr address;
        const u8* data;
        std::size_t size;
    };
    std::vector<Part> parts;
    const u8* data = static_cast<const u8*>(src_buffer);
    const auto add = [&](DAddr address, std::size_t bytes) {
        if (!parts.empty() && parts.back().address + parts.back().size == address &&
            parts.back().data + parts.back().size == data) {
            parts.back().size += bytes;
        } else {
            parts.push_back({address, data, bytes});
        }
        data += bytes;
    };
    const auto skip = [&](std::size_t, std::size_t, std::size_t bytes) { data += bytes; };
    const auto normal = [&](std::size_t page, std::size_t offset, std::size_t bytes) {
        add((DAddr(page_table[page]) << cpu_page_bits) + offset, bytes);
    };
    const auto big = [&](std::size_t page, std::size_t offset, std::size_t bytes) {
        add((DAddr(big_page_table_dev[page]) << cpu_page_bits) + offset, bytes);
    };
    const auto short_pages = [&](std::size_t page, std::size_t offset, std::size_t bytes) {
        MemoryOperation((page << big_page_bits) + offset, bytes, false, normal, skip, skip);
    };
    MemoryOperation(gpu_dest_addr, size, true, big, skip, short_pages);
    std::vector<Part> slices;
    for (const Part& part : parts) {
        rasterizer->PrepareRegionWrite(part.address, part.size, VideoCommon::CacheType::All);
        for (std::size_t at = 0; at < part.size; at += Slice) {
            slices.push_back({part.address + at, part.data + at, (std::min)(Slice, part.size - at)});
        }
    }
    Common::ParallelSlices(slices.size(), [&](std::size_t index) {
        const Part& slice = slices[index];
        memory.WriteBlockUnsafe(slice.address, slice.data, slice.size);
    });
    for (const Part& part : parts) {
        rasterizer->InvalidateRegion(part.address, part.size, VideoCommon::CacheType::All);
    }
}

bool MemoryManager::CopyInPlace(GPUVAddr dst, std::size_t dst_size, GPUVAddr src,
                                std::size_t src_size, bool whole,
                                const std::function<void(const Paged&, const Paged&)>& copy) {
    if (dst < src + src_size && src < dst + dst_size) {
        return false;
    }
    // Kept between copies: this runs a hundred times in the frames that load a piece of a world.
    static thread_local Paged out, in;
    static thread_local std::vector<std::pair<DAddr, std::size_t>> parts;
    const auto look = [this](Paged& view, GPUVAddr address, std::size_t size, bool note) {
        view.pages.clear();
        view.skew = address & 0xfff;
        const GPUVAddr end = address + size;
        for (GPUVAddr page = address & ~GPUVAddr{0xfff}; page < end; page += 0x1000) {
            u8* const pointer = GetPointer(page);
            if (pointer == nullptr) {
                return false;
            }
            view.pages.push_back(pointer);
            if (note) {
                const auto device = GpuToCpuAddress(page);
                if (!device) {
                    return false;
                }
                const GPUVAddr from = (std::max)(page, address);
                const DAddr at = *device + (from - page);
                const std::size_t bytes = (std::min)(page + 0x1000, end) - from;
                if (!parts.empty() && parts.back().first + parts.back().second == at) {
                    parts.back().second += bytes;
                } else {
                    parts.emplace_back(at, bytes);
                }
            }
        }
        return true;
    };
    parts.clear();
    if (!look(out, dst, dst_size, true) || !look(in, src, src_size, false)) {
        return false;
    }
    FlushRegion(src, src_size, VideoCommon::CacheType::All);
    if (!whole) { // What the GPU wrote around the copy stays
        FlushRegion(dst, dst_size, VideoCommon::CacheType::All);
    }
    Nx2BackWrite();
    for (const auto& [address, bytes] : parts) {
        rasterizer->PrepareRegionWrite(address, bytes, VideoCommon::CacheType::All);
    }
    copy(out, in);
    for (const auto& [address, bytes] : parts) {
        rasterizer->InvalidateRegion(address, bytes, VideoCommon::CacheType::All);
    }
    return true;
}

void MemoryManager::WriteBlockUnsafe(GPUVAddr gpu_dest_addr, const void* src_buffer,
                                     std::size_t size) {
    static constexpr bool short_write = true;
    if (short_write && size != 0 && size <= page_size - (gpu_dest_addr & page_mask) &&
        (gpu_dest_addr + size <= Tegra::g_nx2_sparse_low.load(std::memory_order_relaxed) ||
         gpu_dest_addr >= Tegra::g_nx2_sparse_high.load(std::memory_order_relaxed))) {
        if (u8* const pointer = GetPointer(gpu_dest_addr)) {
            std::memcpy(pointer, src_buffer, size);
            return;
        }
    }
    WriteBlockImpl(gpu_dest_addr, src_buffer, size, VideoCommon::CacheType::None, true);
}

void MemoryManager::NoteDeferredCodeWrite(GPUVAddr gpu_addr, std::size_t size) const {
    if (size == 0 || !Tegra::g_nx2_has_proven_code.load(std::memory_order_acquire)) {
        return;
    }
    constexpr GPUVAddr code_page = GPUVAddr{1} << Tegra::Nx2WrittenPageBits;
    const GPUVAddr end = gpu_addr + size;
    for (GPUVAddr begin = gpu_addr; begin < end;) {
        const GPUVAddr page_end = (std::min)((begin & ~(code_page - 1)) + code_page, end);
        if (const auto device = GpuToCpuAddress(begin)) {
            Tegra::Nx2NoteDeferredCodeWrite(*device, page_end - begin);
        }
        begin = page_end;
    }
}

namespace {
/// A copy of a few words to a few hundred bytes, without a call.
inline void CopyShort(u8* dest, const u8* src, std::size_t size) {
    const auto copy = [&]<std::size_t N>(std::size_t at, std::integral_constant<std::size_t, N>) {
        std::memcpy(dest + at, src + at, N);
    };
    if (size >= 32) {
        std::size_t at = 0;
        for (; at + 32 <= size; at += 32) {
            copy(at, std::integral_constant<std::size_t, 32>{});
        }
        if (at != size) {
            copy(size - 32, std::integral_constant<std::size_t, 32>{});
        }
    } else if (size >= 16) {
        copy(0, std::integral_constant<std::size_t, 16>{});
        copy(size - 16, std::integral_constant<std::size_t, 16>{});
    } else if (size >= 8) {
        copy(0, std::integral_constant<std::size_t, 8>{});
        copy(size - 8, std::integral_constant<std::size_t, 8>{});
    } else if (size >= 4) {
        copy(0, std::integral_constant<std::size_t, 4>{});
        copy(size - 4, std::integral_constant<std::size_t, 4>{});
    } else {
        for (std::size_t at = 0; at < size; ++at) {
            dest[at] = src[at];
        }
    }
}
} // Anonymous namespace

bool MemoryManager::WriteCachedShort(GPUVAddr gpu_dest_addr, const void* src_buffer,
                                     std::size_t size) {
    // The general path walked two page table levels, translated the address again for the shader
    // proofs and left a GPU range that FlushCaching sorted, translated and showed to three caches'
    // filters: some 1,000 instructions for each of the 5 constant buffer writes of a draw, though
    // no cache holds anything on those pages.
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_SHORT_CB_WRITE");
        return (value == nullptr || value[0] != '0') && !VideoCommon::ZaDebug::Enabled() &&
               !Nx2AccumLocking();
    }();
    if (!enabled || size > page_size - (gpu_dest_addr & page_mask) ||
        (gpu_dest_addr + size > Tegra::g_nx2_sparse_low.load(std::memory_order_relaxed) &&
         gpu_dest_addr < Tegra::g_nx2_sparse_high.load(std::memory_order_relaxed))) {
        return false;
    }
    const DAddr device = Translate(gpu_dest_addr);
    if (device == NoDevice) [[unlikely]] {
        return false;
    }
    u8* const host = memory.GetPointer<u8>(device);
    if (host == nullptr) [[unlikely]] {
        return false;
    }
    CopyShort(host, static_cast<const u8*>(src_buffer), size);
    if (Tegra::g_nx2_has_proven_code.load(std::memory_order_acquire)) {
        const u64 code_page = device >> Tegra::Nx2WrittenPageBits; // One: `size` stays within it
        if (((Tegra::g_nx2_proven_code_pages[code_page / 64].load(std::memory_order_acquire) >>
              (code_page % 64)) &
             1) != 0) [[unlikely]] {
            Tegra::Nx2BumpCodeEpoch();
        }
    }
    const auto* const filter =
        VideoCommon::g_inner_invalidation_filter.load(std::memory_order_relaxed);
    if (filter != nullptr && !filter->AnyInPage(device)) [[likely]] {
        // Nothing cached there now; what a cache makes of this memory later reads the new bytes.
        return true;
    }
    // As InvalidationAccumulator: whole 32-byte units, merged with the range before.
    constexpr DAddr unit_mask = 31;
    const DAddr begin = device & ~unit_mask;
    const DAddr end = (device + size + unit_mask) & ~unit_mask;
    if (!device_invalidations.empty()) {
        auto& last = device_invalidations.back();
        const DAddr last_end = last.first + last.second;
        if (begin <= last_end && end >= last.first) {
            last.first = (std::min)(last.first, begin);
            last.second = (std::max)(last_end, end) - last.first;
            return true;
        }
    }
    device_invalidations.emplace_back(begin, end - begin);
    return true;
}

void MemoryManager::WriteBlockCached(GPUVAddr gpu_dest_addr, const void* src_buffer,
                                     std::size_t size) {
    if (WriteCachedShort(gpu_dest_addr, src_buffer, size)) [[likely]] {
        return;
    }
    Nx2BackWrite();
    if (false) {
        auto& queue = VideoCommon::Nx2Render::RenderQueue::Get();
        queue.NotePendingWrite(gpu_dest_addr, gpu_dest_addr + size);
        std::vector<u8> bytes(static_cast<const u8*>(src_buffer),
                              static_cast<const u8*>(src_buffer) + size);
        queue.Post([this, gpu_dest_addr, bytes = std::move(bytes)] {
            WriteBlockCached(gpu_dest_addr, bytes.data(), bytes.size());
        });
        return;
    }
    WriteBlockImpl(gpu_dest_addr, src_buffer, size, VideoCommon::CacheType::None, true);
    NoteDeferredCodeWrite(gpu_dest_addr, size);
    Nx2AccumLock lock{accum_lock};
    accumulator.Add(gpu_dest_addr, size);
}

void MemoryManager::WriteWordsCached(GPUVAddr gpu_dest_addr, const u32* words, std::size_t count) {
    if (WriteCachedShort(gpu_dest_addr, words, count * sizeof(u32))) [[likely]] {
        return;
    }
    Nx2BackWrite();
    if (false) {
        auto& queue = VideoCommon::Nx2Render::RenderQueue::Get();
        queue.NotePendingWrite(gpu_dest_addr, gpu_dest_addr + count * sizeof(u32));
        std::vector<u32> copy(words, words + count);
        queue.Post([this, gpu_dest_addr, copy = std::move(copy)] {
            WriteWordsCached(gpu_dest_addr, copy.data(), copy.size());
        });
        return;
    }
    const std::size_t size = count * sizeof(u32);
    // Words on Switch 2 sparse memory go one at a time, as Nx2BackSparseWrite saw them.
    if (gpu_dest_addr + size > Tegra::g_nx2_sparse_low.load(std::memory_order_relaxed) &&
        gpu_dest_addr < Tegra::g_nx2_sparse_high.load(std::memory_order_relaxed)) {
        for (std::size_t i = 0; i < count; ++i) {
            WriteBlockCached(gpu_dest_addr + i * sizeof(u32), words + i, sizeof(u32));
        }
        return;
    }
    WriteBlockImpl(gpu_dest_addr, words, size, VideoCommon::CacheType::None, true);
    NoteDeferredCodeWrite(gpu_dest_addr, size);
    // The accumulator merges word by word differently from one range, so the first word goes in
    // alone: every word after it extends the range that word is in, as the whole run does at once
    // (Ocarina of Time: 640,000 words a frame).
    Nx2AccumLock lock{accum_lock};
    if (count != 0) {
        accumulator.Add(gpu_dest_addr, sizeof(u32));
        accumulator.Add(gpu_dest_addr, size);
    }
}

void MemoryManager::FlushQueryResults(GPUVAddr gpu_addr, size_t size) const {
    constexpr GPUVAddr flush_page = 0x1000;
    const GPUVAddr end = gpu_addr + size;
    for (GPUVAddr begin = gpu_addr; begin < end;) {
        const GPUVAddr page_end = (std::min)((begin & ~(flush_page - 1)) + flush_page, end);
        if (const auto device = GpuToCpuAddress(begin)) {
            rasterizer->FlushQueryResults(*device, page_end - begin);
        }
        begin = page_end;
    }
}

void MemoryManager::FlushRegion(GPUVAddr gpu_addr, size_t size,
                                VideoCommon::CacheType which) const {
    // v399: pages that follow each other in device memory are flushed together. A texture in 4 KiB
    // pages took both cache locks once a page (10 % of the back thread as an area loads).
    DAddr run_begin = 0;
    DAddr run_end = 0;
    const auto add = [&](DAddr begin, std::size_t bytes) {
        if (begin != run_end || run_end == 0) {
            if (run_end != run_begin) {
                rasterizer->FlushRegion(run_begin, run_end - run_begin, which);
            }
            run_begin = begin;
        }
        run_end = begin + bytes;
    };
    auto do_nothing = [&]([[maybe_unused]] std::size_t page_index,
                          [[maybe_unused]] std::size_t offset,
                          [[maybe_unused]] std::size_t copy_amount) {};

    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (DAddr(page_table[page_index]) << cpu_page_bits) + offset;
        add(dev_addr_base, copy_amount);
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (DAddr(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        add(dev_addr_base, copy_amount);
    };
    auto flush_short_pages = [&](std::size_t page_index, std::size_t offset,
                                 std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation(base, copy_amount, false, mapped_normal, do_nothing, do_nothing);
    };
    MemoryOperation(gpu_addr, size, true, mapped_big, do_nothing, flush_short_pages);
    if (run_end != run_begin) {
        rasterizer->FlushRegion(run_begin, run_end - run_begin, which);
    }
}

bool MemoryManager::IsMemoryDirty(GPUVAddr gpu_addr, size_t size,
                                  VideoCommon::CacheType which) const {
    bool result = false;
    auto do_nothing = [&]([[maybe_unused]] std::size_t page_index,
                          [[maybe_unused]] std::size_t offset,
                          [[maybe_unused]] std::size_t copy_amount) { return false; };

    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        result |= rasterizer->MustFlushRegion(dev_addr_base, copy_amount, which);
        return result;
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        result |= rasterizer->MustFlushRegion(dev_addr_base, copy_amount, which);
        return result;
    };
    auto check_short_pages = [&](std::size_t page_index, std::size_t offset,
                                 std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation(base, copy_amount, false, mapped_normal, do_nothing, do_nothing);
        return result;
    };
    MemoryOperation(gpu_addr, size, true, mapped_big, do_nothing, check_short_pages);
    return result;
}

size_t MemoryManager::MaxContinuousRange(GPUVAddr gpu_addr, size_t size) const {
    // Native storage buffers ask this for up to 8 MiB on each bind, ~90,000 times a second in
    // Ocarina of Time: answer from the runs kept at map time instead of walking pages.
    if (!VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::Bounds)) {
        return MaxContinuousRangeUncached(gpu_addr, size);
    }
    size_t result = 0;
    if (IsWithinGPUAddressRange(gpu_addr) && size <= address_space_size - gpu_addr) {
        const auto& runs = CurrentSnapshot().runs;
        struct RunHint {
            const std::vector<MappingSnapshot::Run>* runs{};
            size_t index{};
        };
        thread_local RunHint hint{};
        if (hint.runs == &runs && hint.index < runs.size() && runs[hint.index].begin <= gpu_addr &&
            gpu_addr < runs[hint.index].end) [[likely]] {
            result = (std::min<size_t>)(size, runs[hint.index].end - gpu_addr);
        } else {
            const auto it = std::upper_bound(runs.begin(), runs.end(), gpu_addr,
                                             [](GPUVAddr address, const MappingSnapshot::Run& run) {
                                                 return address < run.begin;
                                             });
            if (it != runs.begin() && gpu_addr < std::prev(it)->end) {
                const auto run_it = std::prev(it);
                hint = {&runs, static_cast<size_t>(std::distance(runs.begin(), run_it))};
                result = (std::min<size_t>)(size, run_it->end - gpu_addr);
            }
        }
    }
    if (VideoCommon::Nx2Perf::Verify()) {
        const size_t expected = MaxContinuousRangeUncached(gpu_addr, size);
        static std::atomic<u32> logged{};
        if (expected != result && logged.fetch_add(1, std::memory_order_relaxed) < 64) {
            LOG_ERROR(HW_GPU,
                      "Nx2Perf mapping runs: MaxContinuousRange({:#x}, {:#x}) = {:#x}, walk {:#x}",
                      gpu_addr, size, result, expected);
        }
        return expected;
    }
    return result;
}

void MemoryManager::UpdateContinuousRuns(GPUVAddr gpu_addr, size_t size) {
    // Every entry the operation set lies in these big pages; the walk reads nothing else there.
    const GPUVAddr begin = gpu_addr & ~big_page_mask;
    const GPUVAddr end =
        (std::min)(Common::AlignUp(gpu_addr + size, big_page_size), address_space_size);
    if (size == 0 || begin >= end) {
        map_serial.fetch_add(1, std::memory_order_release);
        return;
    }
    std::vector<std::pair<GPUVAddr, ContinuousRun>> rebuilt;
    const auto add = [&](GPUVAddr address, u64 length, DAddr device_addr) {
        if (!rebuilt.empty()) {
            auto& [run_begin, run] = rebuilt.back();
            if (run.end == address && run.device_addr + (run.end - run_begin) == device_addr) {
                run.end += length;
                return;
            }
        }
        rebuilt.push_back({address, {address + length, device_addr}});
    };
    std::scoped_lock lock{runs_guard};
    // Runs that overlap or touch [begin, end) are cut at its edges and merged again.
    auto it = continuous_runs.lower_bound(begin);
    if (it != continuous_runs.begin() && std::prev(it)->second.end >= begin) {
        --it;
    }
    if (it != continuous_runs.end() && it->first < begin) {
        add(it->first, begin - it->first, it->second.device_addr);
    }
    std::optional<std::pair<GPUVAddr, ContinuousRun>> tail;
    while (it != continuous_runs.end() && it->first <= end) {
        if (it->second.end > end) {
            tail = {end, {it->second.end, it->second.device_addr + (end - it->first)}};
        }
        it = continuous_runs.erase(it);
    }
    for (GPUVAddr page = begin; page < end; page += big_page_size) {
        const EntryType big_entry = GetEntry(page, true);
        if (big_entry == EntryType::Mapped) {
            add(page, big_page_size,
                DAddr(big_page_table_dev[PageEntryIndex(page, true)]) << cpu_page_bits);
        } else if (big_entry == EntryType::Free) {
            for (GPUVAddr small = page; small < page + big_page_size; small += page_size) {
                if (GetEntry(small, false) == EntryType::Mapped) {
                    add(small, page_size,
                        DAddr(page_table[PageEntryIndex(small, false)]) << cpu_page_bits);
                }
            }
        }
    }
    if (tail) {
        add(tail->first, tail->second.end - tail->first, tail->second.device_addr);
    }
    for (const auto& run : rebuilt) {
        continuous_runs.insert(it, run);
    }
    map_serial.fetch_add(1, std::memory_order_release);
}

const MemoryManager::MappingSnapshot& MemoryManager::CurrentSnapshot() const {
    struct View {
        size_t owner;
        u64 serial;
        std::shared_ptr<const MappingSnapshot> snapshot;
    };
    thread_local std::array<View, 4> views{};
    View& view = views[unique_identifier % views.size()];
    u64 serial = map_serial.load(std::memory_order_acquire);
    if (view.owner == unique_identifier + 1 && view.serial == serial) {
        return *view.snapshot;
    }
    std::scoped_lock lock{runs_guard};
    serial = map_serial.load(std::memory_order_acquire);
    if (!snapshot || snapshot_serial != serial) {
        auto next = std::make_shared<MappingSnapshot>();
        next->runs.reserve(continuous_runs.size());
        for (const auto& [begin, run] : continuous_runs) {
            next->runs.push_back({begin, run.end, run.device_addr});
        }
        {
            std::unique_lock<std::mutex> kind_lock(guard);
            kind_map.ForEachRange(
                [&](s64 start, PTEKind kind) { next->kinds.emplace_back(start, kind); });
        }
        snapshot = std::move(next);
        snapshot_serial = serial;
    }
    view = {unique_identifier + 1, serial, snapshot};
    return *view.snapshot;
}

size_t MemoryManager::MaxContinuousRangeUncached(GPUVAddr gpu_addr, size_t size) const {
    std::optional<DAddr> old_page_addr{};
    size_t range_so_far = 0;
    bool result{false};
    auto fail = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset,
                    std::size_t copy_amount) {
        result = true;
        return true;
    };
    auto short_check = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr && *old_page_addr != dev_addr_base) {
            result = true;
            return true;
        }
        range_so_far += copy_amount;
        old_page_addr = {dev_addr_base + copy_amount};
        return false;
    };
    auto big_check = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr && *old_page_addr != dev_addr_base) {
            return true;
        }
        range_so_far += copy_amount;
        old_page_addr = {dev_addr_base + copy_amount};
        return false;
    };
    auto check_short_pages = [&](std::size_t page_index, std::size_t offset,
                                 std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation(base, copy_amount, false, short_check, fail, fail);
        return result;
    };
    MemoryOperation(gpu_addr, size, true, big_check, fail, check_short_pages);
    return range_so_far;
}

size_t MemoryManager::GetMemoryLayoutSize(GPUVAddr gpu_addr,
                                          [[maybe_unused]] size_t max_size) const {
    if (!VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::Bounds)) {
        return GetMemoryLayoutSizeUncached(gpu_addr);
    }
    // RangeMap::GetContinuousSizeFrom on the snapshot's copy of the kind map, without its lock.
    size_t result = 0;
    const s64 address = static_cast<s64>(gpu_addr);
    const auto& kinds = CurrentSnapshot().kinds;
    struct KindHint {
        const std::vector<std::pair<s64, PTEKind>>* kinds{};
        size_t index{};
    };
    thread_local KindHint hint{};
    if (address >= 0 && hint.kinds == &kinds && hint.index < kinds.size() &&
        kinds[hint.index].first <= address &&
        (hint.index + 1 == kinds.size() || address < kinds[hint.index + 1].first)) [[likely]] {
        if (kinds[hint.index].second != PTEKind::INVALID) {
            result = hint.index + 1 == kinds.size()
                         ? static_cast<size_t>((std::numeric_limits<s64>::max)() - address)
                         : static_cast<size_t>(kinds[hint.index + 1].first - address);
        }
    } else {
        auto it = std::upper_bound(kinds.begin(), kinds.end(), address,
                                   [](s64 key, const auto& range) { return key < range.first; });
        if (address >= 0 && it != kinds.begin()) {
            const auto kind_it = std::prev(it);
            hint = {&kinds, static_cast<size_t>(std::distance(kinds.begin(), kind_it))};
            if (kind_it->second != PTEKind::INVALID) {
                result = it == kinds.end()
                             ? static_cast<size_t>((std::numeric_limits<s64>::max)() - address)
                             : static_cast<size_t>(it->first - address);
            }
        }
    }
    if (VideoCommon::Nx2Perf::Verify()) {
        const size_t expected = GetMemoryLayoutSizeUncached(gpu_addr);
        static std::atomic<u32> logged{};
        if (expected != result && logged.fetch_add(1, std::memory_order_relaxed) < 64) {
            LOG_ERROR(HW_GPU,
                      "Nx2Perf mapping runs: GetMemoryLayoutSize({:#x}) = {:#x}, kind map {:#x}",
                      gpu_addr, result, expected);
        }
        return expected;
    }
    return result;
}

size_t MemoryManager::GetMemoryLayoutSizeUncached(GPUVAddr gpu_addr) const {
    std::unique_lock<std::mutex> lock(guard);
    return kind_map.GetContinuousSizeFrom(gpu_addr);
}

void MemoryManager::InvalidateRegion(GPUVAddr gpu_addr, size_t size,
                                     VideoCommon::CacheType which) const {
    auto do_nothing = [&]([[maybe_unused]] std::size_t page_index,
                          [[maybe_unused]] std::size_t offset,
                          [[maybe_unused]] std::size_t copy_amount) {};

    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (DAddr(page_table[page_index]) << cpu_page_bits) + offset;
        rasterizer->InvalidateRegion(dev_addr_base, copy_amount, which);
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (DAddr(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        rasterizer->InvalidateRegion(dev_addr_base, copy_amount, which);
    };
    auto invalidate_short_pages = [&](std::size_t page_index, std::size_t offset,
                                      std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation(base, copy_amount, false, mapped_normal, do_nothing, do_nothing);
    };
    MemoryOperation(gpu_addr, size, true, mapped_big, do_nothing, invalidate_short_pages);
}

void MemoryManager::CopyBlock(GPUVAddr gpu_dest_addr, GPUVAddr gpu_src_addr, std::size_t size,
                              VideoCommon::CacheType which) {
    Tegra::Memory::GpuGuestMemoryScoped<u8, GuestMemoryFlags::SafeReadWrite> data(
        *this, gpu_src_addr, size);
    data.SetAddressAndSize(gpu_dest_addr, size);
    FlushRegion(gpu_dest_addr, size, which);
}

bool MemoryManager::IsGranularRange(GPUVAddr gpu_addr, std::size_t size) const {
    if (!IsWithinGPUAddressRange(gpu_addr) || size > address_space_size - gpu_addr) {
        return false;
    }
    if (GetEntry(gpu_addr, true) == EntryType::Mapped) [[likely]] {
        size_t page_index = gpu_addr >> big_page_bits;
        if (IsBigPageContinuous(page_index)) [[likely]] {
            const std::size_t page{(page_index & big_page_mask) + size};
            return page <= big_page_size;
        }
        const std::size_t page{(gpu_addr & Core::DEVICE_PAGEMASK) + size};
        return page <= Core::DEVICE_PAGESIZE;
    }
    if (GetEntry(gpu_addr, false) != EntryType::Mapped) {
        return false;
    }
    const std::size_t page{(gpu_addr & Core::DEVICE_PAGEMASK) + size};
    return page <= Core::DEVICE_PAGESIZE;
}

bool MemoryManager::IsContinuousRange(GPUVAddr gpu_addr, std::size_t size) const {
    if (!IsWithinGPUAddressRange(gpu_addr) || size > address_space_size - gpu_addr) {
        return false;
    }
    std::optional<DAddr> old_page_addr{};
    bool result{true};
    auto fail = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset,
                    std::size_t copy_amount) {
        result = false;
        return true;
    };
    auto short_check = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr && *old_page_addr != dev_addr_base) {
            result = false;
            return true;
        }
        old_page_addr = {dev_addr_base + copy_amount};
        return false;
    };
    auto big_check = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr && *old_page_addr != dev_addr_base) {
            result = false;
            return true;
        }
        old_page_addr = {dev_addr_base + copy_amount};
        return false;
    };
    auto check_short_pages = [&](std::size_t page_index, std::size_t offset,
                                 std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation(base, copy_amount, false, short_check, fail, fail);
        return !result;
    };
    MemoryOperation(gpu_addr, size, true, big_check, fail, check_short_pages);
    return result;
}

bool MemoryManager::IsMappedContinuouslyTo(GPUVAddr gpu_addr, DAddr dev_addr,
                                           std::size_t size) const {
    if (!IsWithinGPUAddressRange(gpu_addr) || size > address_space_size - gpu_addr ||
        (dev_addr >> MaxwellDeviceMemoryManager::AS_BITS) != 0) {
        return false;
    }
    if (size == 0) {
        if (GetEntry(gpu_addr, true) == EntryType::Mapped) {
            const DAddr base = DAddr(big_page_table_dev[PageEntryIndex(gpu_addr, true)])
                               << cpu_page_bits;
            return base + (gpu_addr & big_page_mask) == dev_addr;
        }
        if (GetEntry(gpu_addr, false) == EntryType::Mapped) {
            const DAddr base = DAddr(page_table[PageEntryIndex(gpu_addr, false)]) << cpu_page_bits;
            return base + (gpu_addr & page_mask) == dev_addr;
        }
        return false;
    }
    DAddr expected_dev_addr = dev_addr;
    bool result{true};
    auto fail = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset,
                    [[maybe_unused]] std::size_t copy_amount) {
        result = false;
        return true;
    };
    auto short_check = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        if (dev_addr_base != expected_dev_addr) {
            result = false;
            return true;
        }
        expected_dev_addr += copy_amount;
        return false;
    };
    auto big_check = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if (dev_addr_base != expected_dev_addr) {
            result = false;
            return true;
        }
        expected_dev_addr += copy_amount;
        return false;
    };
    auto check_short_pages = [&](std::size_t page_index, std::size_t offset,
                                 std::size_t copy_amount) {
        const GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation(base, copy_amount, false, short_check, fail, fail);
        return !result;
    };
    MemoryOperation(gpu_addr, size, true, big_check, fail, check_short_pages);
    return result;
}

bool MemoryManager::IsFullyMappedRange(GPUVAddr gpu_addr, std::size_t size) const {
    if (!IsWithinGPUAddressRange(gpu_addr) || size > address_space_size - gpu_addr) {
        return false;
    }
    bool result{true};
    auto fail = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset,
                    [[maybe_unused]] std::size_t copy_amount) {
        result = false;
        return true;
    };
    auto pass = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset,
                    [[maybe_unused]] std::size_t copy_amount) { return false; };
    auto check_short_pages = [&](std::size_t page_index, std::size_t offset,
                                 std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation(base, copy_amount, false, pass, pass, fail);
        return !result;
    };
    MemoryOperation(gpu_addr, size, true, pass, fail, check_short_pages);
    return result;
}

template <bool is_gpu_address, typename Result>
bool MemoryManager::SubmappedRangeFromRuns(GPUVAddr gpu_addr, std::size_t size,
                                           Result& result) const {
    if (!VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::Bounds) ||
        !IsWithinGPUAddressRange(gpu_addr) || size > address_space_size - gpu_addr) {
        return false;
    }
    if (size == 0) {
        return true;
    }
    // A run is a maximal GPU range mapped to one device range, so the page walk ends a segment
    // exactly where a run ends: at an unmapped page or where the device address jumps.
    const GPUVAddr end = gpu_addr + size;
    const auto& runs = CurrentSnapshot().runs;
    auto it = std::upper_bound(
        runs.begin(), runs.end(), gpu_addr,
        [](GPUVAddr address, const MappingSnapshot::Run& run) { return address < run.begin; });
    if (it != runs.begin() && std::prev(it)->end > gpu_addr) {
        --it;
    }
    for (; it != runs.end() && it->begin < end; ++it) {
        const GPUVAddr begin = (std::max)(it->begin, gpu_addr);
        const GPUVAddr run_end = (std::min)(it->end, end);
        if (begin >= run_end) {
            continue;
        }
        if constexpr (is_gpu_address) {
            result.emplace_back(begin, static_cast<std::size_t>(run_end - begin));
        } else {
            result.emplace_back(it->device_addr + (begin - it->begin),
                                static_cast<std::size_t>(run_end - begin));
        }
    }
    return true;
}

boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32>
MemoryManager::GetSubmappedRange(GPUVAddr gpu_addr, std::size_t size) const {
    boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> result{};
    if (!SubmappedRangeFromRuns<true>(gpu_addr, size, result)) {
        GetSubmappedRangeImpl<true>(gpu_addr, size, result);
        return result;
    }
    if (VideoCommon::Nx2Perf::Verify()) {
        auto expected = GetSubmappedRangeUncached(gpu_addr, size);
        static std::atomic<u32> logged{};
        if (expected != result && logged.fetch_add(1, std::memory_order_relaxed) < 64) {
            LOG_ERROR(HW_GPU,
                      "Nx2Perf mapping runs: GetSubmappedRange({:#x}, {:#x}) mismatch", gpu_addr,
                      size);
        }
        return expected;
    }
    return result;
}

boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32>
MemoryManager::GetSubmappedRangeUncached(GPUVAddr gpu_addr, std::size_t size) const {
    boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> result{};
    GetSubmappedRangeImpl<true>(gpu_addr, size, result);
    return result;
}

template <bool is_gpu_address, typename Result>
void MemoryManager::GetSubmappedRangeImpl(GPUVAddr gpu_addr, std::size_t size,
                                          Result& result) const {
    std::optional<std::pair<std::conditional_t<is_gpu_address, GPUVAddr, DAddr>, std::size_t>>
        last_segment{};
    std::optional<DAddr> old_page_addr{};
    const auto split = [&last_segment, &result]([[maybe_unused]] std::size_t page_index,
                                                [[maybe_unused]] std::size_t offset,
                                                [[maybe_unused]] std::size_t copy_amount) {
        if (last_segment) {
            result.push_back(*last_segment);
            last_segment = std::nullopt;
        }
    };
    const auto extend_size_big = [this, &split, &old_page_addr,
                                  &last_segment](std::size_t page_index, std::size_t offset,
                                                 std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr) {
            if (*old_page_addr != dev_addr_base) {
                split(0, 0, 0);
            }
        }
        old_page_addr = {dev_addr_base + copy_amount};
        if (!last_segment) {
            if constexpr (is_gpu_address) {
                const GPUVAddr new_base_addr = (page_index << big_page_bits) + offset;
                last_segment = {new_base_addr, copy_amount};
            } else {
                last_segment = {dev_addr_base, copy_amount};
            }
        } else {
            last_segment->second += copy_amount;
        }
    };
    const auto extend_size_short = [this, &split, &old_page_addr,
                                    &last_segment](std::size_t page_index, std::size_t offset,
                                                   std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr) {
            if (*old_page_addr != dev_addr_base) {
                split(0, 0, 0);
            }
        }
        old_page_addr = {dev_addr_base + copy_amount};
        if (!last_segment) {
            if constexpr (is_gpu_address) {
                const GPUVAddr new_base_addr = (page_index << page_bits) + offset;
                last_segment = {new_base_addr, copy_amount};
            } else {
                last_segment = {dev_addr_base, copy_amount};
            }
        } else {
            last_segment->second += copy_amount;
        }
    };
    auto do_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation(base, copy_amount, false, extend_size_short, split, split);
    };
    MemoryOperation(gpu_addr, size, true, extend_size_big, split, do_short_pages);
    split(0, 0, 0);
}

void MemoryManager::FlushCachingSlow() {
    bool post_invalidation = false;
    if (VideoCommon::Nx2Render::Mode() == 3 && VideoCommon::Nx2Render::Queueing()) [[unlikely]] {
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) % 20000 == 0) {
            LOG_INFO(HW_GPU, "FlushCaching on the back from {:#x} / {:#x}",
                     reinterpret_cast<u64>(__builtin_return_address(0)) -
                         reinterpret_cast<u64>(&VideoCommon::GpuSplit::Get),
                     reinterpret_cast<u64>(__builtin_extract_return_addr(__builtin_return_address(0))));
        }
        // v202: nothing accumulated, nothing to order against the render thread.
        {
            Nx2AccumLock peek{accum_lock};
            if (accumulator.Empty()) {
                return;
            }
        }
        // v206: posting InnerInvalidation deadlocked (the job waits for a cache lock the back
        // holds while it drains elsewhere); drain only when there is something to invalidate.
        VideoCommon::Nx2Render::RenderQueue::Get().Drain(4);
    }
    // v203: page_stash2 and the accumulator are shared with the other GPU thread in mode 3.
    static constexpr bool short_range = true;
    std::optional<Nx2AccumLock> lock{std::in_place, accum_lock};
    // Flush from the invalidate accumulator
    bool any = accumulator.InvalidateAll([this](GPUVAddr addr, size_t size) {
            if (short_range && size != 0 && size <= page_size - (addr & page_mask)) {
                if (const auto device = GpuToCpuAddress(addr)) {
                    page_stash2.emplace_back(*device, size);
                    return;
                }
            }
            if (!SubmappedRangeFromRuns<false>(addr, size, page_stash2)) {
                GetSubmappedRangeImpl<false>(addr, size, page_stash2);
            }
        });
    if (!device_invalidations.empty()) {
        page_stash2.insert(page_stash2.end(), device_invalidations.begin(),
                           device_invalidations.end());
        device_invalidations.clear();
        any = true;
    }
    if (any) {
        static constexpr bool coalesce = true;
        if (coalesce && page_stash2.size() > 1) {
            static constexpr bool check_sorted = true;
            // By address only: overlapping ranges merge below whatever their sizes.
            const auto by_address = [](const auto& lhs, const auto& rhs) {
                return lhs.first < rhs.first;
            };
            if (!check_sorted ||
                !std::is_sorted(page_stash2.begin(), page_stash2.end(), by_address)) {
                std::sort(page_stash2.begin(), page_stash2.end(), by_address);
            }
            size_t count = 0;
            for (const auto& range : page_stash2) {
                if (count != 0 &&
                    range.first <= page_stash2[count - 1].first + page_stash2[count - 1].second) {
                    auto& previous = page_stash2[count - 1];
                    previous.second =
                        (std::max)(previous.first + previous.second, range.first + range.second) -
                        previous.first;
                } else {
                    page_stash2[count++] = range;
                }
            }
            page_stash2.resize(count);
        }
        // Never hold the lock into the caches: they may write guest memory (Add) again.
        std::vector<std::pair<DAddr, std::size_t>> ranges = std::move(page_stash2);
        page_stash2.clear();
        lock.reset();
        if (post_invalidation) [[unlikely]] {
            // v202: run the invalidation on the render thread, in order with the draws, instead
            // of draining it (FlushCaching from DMA/2D was ~10k drains/s).
            VideoCommon::Nx2Render::RenderQueue::Get().Post(
                [rast = rasterizer, ranges = std::move(ranges)]() mutable { rast->InnerInvalidation(ranges); });
            return;
        }
        rasterizer->InnerInvalidation(ranges);
        lock.emplace(accum_lock);
        if (page_stash2.capacity() < ranges.capacity() && page_stash2.empty()) {
            ranges.clear();
            page_stash2 = std::move(ranges);
        }
    }
}

const u8* MemoryManager::GetSpan(const GPUVAddr src_addr, const std::size_t size) const {
    if (!IsContinuousRange(src_addr, size)) {
        return nullptr;
    }
    auto dev_addr = GpuToCpuAddress(src_addr);
    if (dev_addr) {
        return memory.GetSpan(*dev_addr, size);
    }
    return nullptr;
}

u8* MemoryManager::GetSpan(const GPUVAddr src_addr, const std::size_t size) {
    if (!IsContinuousRange(src_addr, size)) {
        return nullptr;
    }
    auto dev_addr = GpuToCpuAddress(src_addr);
    if (dev_addr) {
        return memory.GetSpan(*dev_addr, size);
    }
    return nullptr;
}

} // namespace Tegra
