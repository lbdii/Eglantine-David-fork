// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "common/deferred_work.h"
#include "common/common_types.h"
#include "common/multi_level_page_table.h"
#include "common/range_map.h"
#include "common/scratch_buffer.h"
#include "common/sparse_large_vector.h"
#include "video_core/invalidation_accumulator.h"
#include "video_core/cache_types.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/pte_kind.h"

namespace VideoCore {
class RasterizerInterface;
}

namespace Core {
class System;
} // namespace Core

namespace Tegra {

class MemoryManager final {
public:
    explicit MemoryManager(Core::System& system_, u64 address_space_bits_ = 40,
                           GPUVAddr split_address = 1ULL << 34, u64 big_page_bits_ = 16,
                           u64 page_bits_ = 12);
    explicit MemoryManager(Core::System& system_, MaxwellDeviceMemoryManager& memory_,
                           u64 address_space_bits_ = 40, GPUVAddr split_address = 1ULL << 34,
                           u64 big_page_bits_ = 16, u64 page_bits_ = 12);
    ~MemoryManager();

    // Switch 2: GPU address of the read-only syncpoint shim (u32 per syncpoint); 0 = none.
    void SetNativeSyncpointShim(GPUVAddr address);
    [[nodiscard]] GPUVAddr GetNativeSyncpointShim() const noexcept {
        return native_syncpoint_shim.load(std::memory_order_acquire);
    }
    static constexpr u32 NumShimSyncpoints = 192; // Tegra::Host1x::SyncpointManager

    /// Switch 2 lays out block-linear surfaces with the console's GOB swizzle.
    void EnableNativeTiling() {
        native_tiling = true;
    }
    bool UsesNativeTiling() const {
        return native_tiling;
    }
    bool IsShuttingDown() const;

    static constexpr bool HAS_FLUSH_INVALIDATION = true;

    inline size_t GetID() const noexcept {
        return unique_identifier;
    }

    /// Binds a renderer to the memory manager.
    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    [[nodiscard]] std::optional<DAddr> GpuToCpuAddress(GPUVAddr addr) const;

    /// v307: what GpuToCpuAddress returns, NoDevice instead of nothing: two loads from the page
    /// tables, small enough to be inlined where every binding of every draw is translated.
    static constexpr DAddr NoDevice = ~DAddr{0};
    [[nodiscard]] DAddr Translate(GPUVAddr gpu_addr) const noexcept {
        if (gpu_addr >= address_space_size) [[unlikely]] {
            return NoDevice;
        }
        const std::size_t big_page = gpu_addr >> big_page_bits;
        const auto big_entry =
            static_cast<EntryType>((big_entries[big_page / 32] >> (2 * (big_page % 32))) & 3);
        DAddr device;
        if (big_entry == EntryType::Mapped) [[likely]] {
            device = (DAddr{big_page_table_dev[big_page]} << cpu_page_bits) +
                     (gpu_addr & big_page_mask);
        } else {
            const std::size_t page = gpu_addr >> page_bits;
            const auto entry =
                static_cast<EntryType>((entries[page / 32] >> (2 * (page % 32))) & 3);
            if (entry != EntryType::Mapped) {
                return NoDevice;
            }
            device = (DAddr{page_table[page]} << cpu_page_bits) + (gpu_addr & page_mask);
        }
        return (device >> MaxwellDeviceMemoryManager::AS_BITS) == 0 ? device : NoDevice;
    }

    [[nodiscard]] std::optional<DAddr> GpuToCpuAddress(GPUVAddr addr, std::size_t size) const;

    /// v311: brings in what Translate(gpu_addr) reads, whichever page size it is.
    void PrefetchTranslation(GPUVAddr gpu_addr) const noexcept {
        if (gpu_addr >= address_space_size) {
            return;
        }
        const std::size_t big_page = gpu_addr >> big_page_bits;
        const std::size_t page = gpu_addr >> page_bits;
        __builtin_prefetch(&big_entries[big_page / 32]);
        __builtin_prefetch(&big_page_table_dev[big_page]);
        __builtin_prefetch(&entries[page / 32]);
        __builtin_prefetch(&page_table[page]);
    }

    /// Then what the device address, returned or NoDevice, is found in host memory with.
    [[nodiscard]] DAddr PrefetchPointer(GPUVAddr gpu_addr) const noexcept {
        const DAddr device = Translate(gpu_addr);
        if (device != NoDevice) {
            __builtin_prefetch(memory.PointerEntry(device));
        }
        return device;
    }

    /// Then the data itself, up to the end of its page.
    void PrefetchData(DAddr device, u32 size) const noexcept {
        if (const u8* const source = memory.GetPointer<u8>(device)) {
            const u32 page_left = static_cast<u32>(page_size - (device & page_mask));
            const u32 bytes = (std::min)(size, page_left);
            for (u32 offset = 0; offset < bytes; offset += 64) {
                __builtin_prefetch(source + offset);
            }
        }
    }

    template <typename T>
    [[nodiscard]] T Read(GPUVAddr addr) const;

    /// v352: 4 KiB pages as they were earlier, read instead of guest memory by one thread while a
    /// dispatch skipped then runs again (RasterizerVulkan::ReplaySkippedDispatches).
    struct PageOverlay {
        std::vector<std::pair<GPUVAddr, std::unique_ptr<std::array<u8, 0x1000>>>> pages;
        std::thread::id thread;

        [[nodiscard]] u8* Find(GPUVAddr addr) const {
            for (const auto& [page, bytes] : pages) {
                if (page == (addr & ~GPUVAddr{0xfff})) {
                    return bytes->data() + (addr & 0xfff);
                }
            }
            return nullptr;
        }
    };
    void SetPageOverlay(const PageOverlay* overlay) {
        page_overlay.store(overlay, std::memory_order_release);
    }
    /// The overlay's bytes for the address, null without one (or on another thread).
    [[nodiscard]] u8* OverlayPointer(GPUVAddr addr) const {
        const PageOverlay* const overlay = page_overlay.load(std::memory_order_relaxed);
        if (overlay == nullptr) [[likely]] {
            return nullptr;
        }
        return overlay->thread == std::this_thread::get_id() ? overlay->Find(addr) : nullptr;
    }

    /// One 4 KiB page's host pointer for repeated small reads (ReadU32). Valid only while the
    /// mappings cannot change, e.g. within one draw's setup on the GPU thread.
    struct ReadPageCache {
        GPUVAddr page{~GPUVAddr{0}};
        const u8* pointer{};
    };

    /// Read<u32>, translating the address's page only when it differs from the cached one.
    [[nodiscard]] u32 ReadU32(GPUVAddr addr, ReadPageCache& cache) const;

    template <typename T>
    void Write(GPUVAddr addr, T data);

    [[nodiscard]] u8* GetPointer(GPUVAddr addr);
    [[nodiscard]] const u8* GetPointer(GPUVAddr addr) const;

    template <typename T>
    [[nodiscard]] inline T* GetPointer(GPUVAddr addr) noexcept {
        const auto address = GpuToCpuAddress(addr);
        if (!address)
            return {};
        return memory.GetPointer<T>(*address);
    }

    template <typename T>
    [[nodiscard]] inline const T* GetPointer(GPUVAddr addr) const noexcept {
        return GetPointer<T*>(addr);
    }

    /**
     * ReadBlock and WriteBlock are full read and write operations over virtual
     * GPU Memory. It's important to use these when GPU memory may not be continuous
     * in the Host Memory counterpart. Note: This functions cause Host GPU Memory
     * Flushes and Invalidations, respectively to each operation.
     */
    void ReadBlock(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size, VideoCommon::CacheType which = VideoCommon::CacheType::All) const;
    void WriteBlock(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size, VideoCommon::CacheType which = VideoCommon::CacheType::All);
    void CopyBlock(GPUVAddr gpu_dest_addr, GPUVAddr gpu_src_addr, std::size_t size, VideoCommon::CacheType which = VideoCommon::CacheType::All);

    /**
     * ReadBlockUnsafe and WriteBlockUnsafe are special versions of ReadBlock and
     * WriteBlock respectively. In this versions, no flushing or invalidation is actually
     * done and their performance is similar to a memcpy. This functions can be used
     * on either of this 2 scenarios instead of their safe counterpart:
     * - Memory which is sure to never be represented in the Host GPU.
     * - Memory Managed by a Cache Manager. Example: Texture Flushing should use
     * WriteBlockUnsafe instead of WriteBlock since it shouldn't invalidate the texture
     * being flushed.
     */
    void ReadBlockUnsafe(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size) const;

    /// The host's place of guest memory, page by page (they follow each other nowhere for long).
    struct Paged {
        std::vector<u8*> pages;
        std::size_t skew{}; ///< Of the first byte in its page
        [[nodiscard]] u8* At(std::size_t offset) const noexcept {
            offset += skew;
            return pages[offset >> 12] + (offset & 0xfff);
        }
        /// Bytes that follow `offset` in its page
        [[nodiscard]] std::size_t Left(std::size_t offset) const noexcept {
            return 0x1000 - ((offset + skew) & 0xfff);
        }
    };
    /// A copy made from one place of the guest's memory to another without going through buffers.
    /// False, with nothing done, when a part of either has no memory.
    bool CopyInPlace(GPUVAddr dst, std::size_t dst_size, GPUVAddr src, std::size_t src_size,
                     bool whole, const std::function<void(const Paged&, const Paged&)>& copy);

    using HostPiece = Common::DeferredWork::Piece;
    /// Where [gpu_addr, gpu_addr + size) is in host memory now, in order. The pointers stay valid
    /// (guest memory is never given back while a title runs). False for what needs ReadBlock.
    bool HostPieces(GPUVAddr gpu_addr, std::size_t size, std::vector<HostPiece>& pieces) const;
    void WriteBlockUnsafe(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size);
    /// WriteBlock for megabytes: the bytes are copied by several threads.
    void WriteBlockLarge(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size);

    /// Reads `count` consecutive words as Read<u32> would (Switch 2 syncpoint shim included),
    /// without a translation per word.
    void ReadWordsUnsafe(GPUVAddr gpu_src_addr, u32* dest, std::size_t count) const;
    void WriteBlockCached(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size);
    /// WriteBlockCached of `count` consecutive words within one device page, in a single write.
    void WriteWordsCached(GPUVAddr gpu_dest_addr, const u32* words, std::size_t count);

    /**
     * Checks if a gpu region can be simply read with a pointer.
     */
    [[nodiscard]] bool IsGranularRange(GPUVAddr gpu_addr, std::size_t size) const;

    /**
     * Checks if a gpu region is mapped by a single range of device addresses.
     */
    [[nodiscard]] bool IsContinuousRange(GPUVAddr gpu_addr, std::size_t size) const;

    /**
     * Checks if a gpu region is mapped continuously starting at the exact device address
     * without rebuilding or consulting the MappingSnapshot cache.
     */
    [[nodiscard]] bool IsMappedContinuouslyTo(GPUVAddr gpu_addr, DAddr dev_addr,
                                              std::size_t size) const;

    /**
     * Checks if a gpu region is mapped entirely.
     */
    [[nodiscard]] bool IsFullyMappedRange(GPUVAddr gpu_addr, std::size_t size) const;

    /**
     * Returns a vector with all the subranges of device addresses mapped beneath.
     * if the region is continuous, a single pair will be returned. If it's unmapped, an empty
     * vector will be returned;
     */
    boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> GetSubmappedRange(
        GPUVAddr gpu_addr, std::size_t size) const;

    GPUVAddr Map(GPUVAddr gpu_addr, DAddr dev_addr, std::size_t size,
                 PTEKind kind = PTEKind::INVALID, bool is_big_pages = true);
    GPUVAddr MapSparse(GPUVAddr gpu_addr, std::size_t size, bool is_big_pages = true);
    void Unmap(GPUVAddr gpu_addr, std::size_t size);

    /// Writes the query reports in the range to guest memory, waiting for pending host results.
    void FlushQueryResults(GPUVAddr gpu_addr, size_t size) const;

    /// Publish cached writes before changing the translation or its device backing.
    void PreserveMapping(GPUVAddr gpu_addr, std::size_t size);

    void FlushRegion(GPUVAddr gpu_addr, size_t size,
                     VideoCommon::CacheType which = VideoCommon::CacheType::All) const;

    void InvalidateRegion(GPUVAddr gpu_addr, size_t size,
                          VideoCommon::CacheType which = VideoCommon::CacheType::All) const;

    bool IsMemoryDirty(GPUVAddr gpu_addr, size_t size,
                       VideoCommon::CacheType which = VideoCommon::CacheType::All) const;

    size_t MaxContinuousRange(GPUVAddr gpu_addr, size_t size) const;

    /// MaxContinuousRange by walking the page tables (the answer with Nx2Perf off).
    size_t MaxContinuousRangeUncached(GPUVAddr gpu_addr, size_t size) const;

    /// GetSubmappedRange by walking the page tables.
    boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> GetSubmappedRangeUncached(
        GPUVAddr gpu_addr, std::size_t size) const;

    bool IsWithinGPUAddressRange(GPUVAddr gpu_addr) const {
        return gpu_addr < address_space_size;
    }

    PTEKind GetPageKind(GPUVAddr gpu_addr) const;

    size_t GetMemoryLayoutSize(GPUVAddr gpu_addr,
                               size_t max_size = (std::numeric_limits<size_t>::max)()) const;

    [[nodiscard]] u64 GetMapSerial() const noexcept {
        return map_serial.load(std::memory_order_acquire);
    }

    /// GetMemoryLayoutSize from the kind map under its lock (the answer with Nx2Perf off).
    size_t GetMemoryLayoutSizeUncached(GPUVAddr gpu_addr) const;

    /// Hands the caches the ranges the GPU's cached writes left behind (WriteBlockCached...).
    void FlushCaching() {
        // v307: most draws' constant buffer writes leave none (WriteCachedShort).
        if (accumulator.Empty() && device_invalidations.empty() && !Nx2AccumLocking()) [[likely]] {
            return;
        }
        FlushCachingSlow();
    }

    /// Leaves the caches' invalidation of a range already written for the next FlushCaching
    /// (before every draw, dispatch, clear and copy), merged with neighbouring ranges.
    void AccumulateInvalidation(GPUVAddr gpu_addr, std::size_t size) {
        NoteDeferredCodeWrite(gpu_addr, size);
        Nx2AccumLock lock{accum_lock};
        accumulator.Add(gpu_addr, size);
    }
    /// Nx2Perf MacroReadWriterSet: an invalidation left for FlushCaching reaches proven code.
    void NoteDeferredCodeWrite(GPUVAddr gpu_addr, std::size_t size) const;

    const u8* GetSpan(const GPUVAddr src_addr, const std::size_t size) const;
    u8* GetSpan(const GPUVAddr src_addr, const std::size_t size);

private:
    std::atomic<const PageOverlay*> page_overlay{};
    void FlushCachingSlow();
    /// v307: WriteBlockCached within one 4 KiB page of plain memory. False: not such a write,
    /// nothing done.
    bool WriteCachedShort(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size);

    template <typename FuncMapped, typename FuncReserved, typename FuncUnmapped>
    inline void MemoryOperation(GPUVAddr gpu_src_addr, std::size_t size, bool is_big_page, FuncMapped&& func_mapped, FuncReserved&& func_reserved, FuncUnmapped&& func_unmapped) const;

    /// Immutable copy of the device-contiguous runs and the kind map that readers query without
    /// a lock; each thread swaps its copy when map_serial changes.
    struct MappingSnapshot {
        struct Run {
            GPUVAddr begin;
            GPUVAddr end;
            DAddr device_addr;
        };
        std::vector<Run> runs;
        std::vector<std::pair<s64, PTEKind>> kinds;
    };

    /// The segments GetSubmappedRangeImpl walks to, from the snapshot's runs: each run is one
    /// segment, clipped to the range. Returns false if Bounds opt is off or out of range.
    template <bool is_gpu_address, typename Result>
    bool SubmappedRangeFromRuns(GPUVAddr gpu_addr, std::size_t size, Result& result) const;

    /// Rebuilds the runs through the big pages a page table operation touched.
    void UpdateContinuousRuns(GPUVAddr gpu_addr, size_t size);
    const MappingSnapshot& CurrentSnapshot() const;

    void ReadBlockImpl(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size, VideoCommon::CacheType which, bool unsafe) const;
    void WriteBlockImpl(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size, VideoCommon::CacheType which, bool unsafe);

    [[nodiscard]] std::size_t PageEntryIndex(GPUVAddr gpu_addr, bool is_big_page) const {
        if (is_big_page) {
            return (gpu_addr >> big_page_bits) & big_page_table_mask;
        } else {
            return (gpu_addr >> page_bits) & page_table_mask;
        }
    }

    inline bool IsBigPageContinuous(size_t big_page_index) const;
    inline void SetBigPageContinuous(size_t big_page_index, bool value);

    template <bool is_gpu_address, typename Result>
    void GetSubmappedRangeImpl(GPUVAddr gpu_addr, std::size_t size, Result& result) const;

    std::atomic<GPUVAddr> native_syncpoint_shim{};
    Core::System& system;
    MaxwellDeviceMemoryManager& memory;

    const u64 address_space_bits;
    GPUVAddr split_address;
    static constexpr size_t page_bits{12};
    static constexpr size_t page_size{1ULL << page_bits};
    static constexpr size_t page_mask{page_size - 1ULL};
    u64 address_space_size;
    u64 page_table_mask;
    static constexpr u64 cpu_page_bits{12};

    const u64 big_page_bits;
    u64 big_page_size;
    u64 big_page_mask;
    u64 big_page_table_mask;

    VideoCore::RasterizerInterface* rasterizer = nullptr;

    enum class EntryType : u64 {
        Free = 0,
        Reserved = 1,
        Mapped = 2,
    };

    std::vector<u64> entries;
    std::vector<u64> big_entries;

    GPUVAddr PageTableOp(GPUVAddr gpu_addr, [[maybe_unused]] DAddr dev_addr, size_t size, PTEKind kind, EntryType entry_type);
    GPUVAddr BigPageTableOp(GPUVAddr gpu_addr, [[maybe_unused]] DAddr dev_addr, size_t size, PTEKind kind, EntryType entry_type);

    inline EntryType GetEntry(size_t position, bool is_big_page) const;
    inline void SetEntry(size_t position, EntryType entry, bool is_big_page);

    Common::MultiLevelPageTable<u32> page_table;
    mutable Common::RangeMap<GPUVAddr, PTEKind> kind_map;
    Common::SparseLargeVector<u32> big_page_table_dev;

    std::vector<u64> big_page_continuous;
    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> page_stash{};
    // v307: a plain vector: FlushCaching hands it over and takes its storage back (swapping
    // small_vectors copied 32 elements and allocated, with every draw).
    std::vector<std::pair<DAddr, std::size_t>> page_stash2{};

    bool native_tiling{};
    mutable std::mutex guard;
    /// Bumped after each page table change; readers keep their MappingSnapshot until then.
    std::atomic<u64> map_serial{};

    struct ContinuousRun {
        GPUVAddr end;
        DAddr device_addr;
    };
    /// Maximal GPU ranges, keyed by their start, that are mapped to one device range: what
    /// MaxContinuousRangeUncached walks to. Kept only with Nx2Perf on.
    std::map<GPUVAddr, ContinuousRun> continuous_runs;
    mutable std::shared_ptr<const MappingSnapshot> snapshot;
    mutable u64 snapshot_serial{};
    mutable std::mutex runs_guard;

    static constexpr size_t continuous_bits = 64;

    const size_t unique_identifier;
    /// v203: the back (writes) and the render thread (FlushCaching) share the accumulator in
    /// render-thread mode 3; an uncontended spin lock costs a few ns.
    /// v228: only in mode 3 (it cost ~0.7% of the back in mode 0, where one thread owns it).
    static bool Nx2AccumLocking() {
        static const bool locking = [] {
            const char* value = std::getenv("EDEN_NX2_RENDER_THREAD");
            return value != nullptr && value[0] == '3';
        }();
        return locking;
    }
    struct Nx2AccumLock {
        explicit Nx2AccumLock(std::atomic_flag& f_) : f{f_}, active{Nx2AccumLocking()} {
            if (!active) [[likely]] {
                return;
            }
            while (f.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(_M_X64)
                __builtin_ia32_pause();
#endif
            }
        }
        ~Nx2AccumLock() {
            if (active) {
                f.clear(std::memory_order_release);
            }
        }
        std::atomic_flag& f;
        bool active;
    };
    mutable std::atomic_flag accum_lock{};
    VideoCommon::InvalidationAccumulator accumulator;
    /// What WriteCachedShort left for FlushCaching: device ranges.
    std::vector<std::pair<DAddr, std::size_t>> device_invalidations;

    static std::atomic<size_t> unique_identifier_generator;

    Common::ScratchBuffer<u8> tmp_buffer;
};

} // namespace Tegra
