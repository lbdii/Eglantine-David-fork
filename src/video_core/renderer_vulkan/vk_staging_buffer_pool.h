// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <thread>
#include <vector>

#include "common/common_types.h"

#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;

struct StagingBufferRef {
    VkBuffer buffer;
    VkDeviceAddress device_address;
    VkDeviceSize offset;
    std::span<u8> mapped_span;
    MemoryUsage usage;
    u32 log2_level;
    u64 index;
};

class StagingBufferPool {
public:
    static constexpr size_t NUM_SYNCS = 16;
    static constexpr size_t MAX_ALIGNMENT = 256;

    explicit StagingBufferPool(const Device& device, MemoryAllocator& memory_allocator,
                               Scheduler& scheduler);
    ~StagingBufferPool();

    StagingBufferRef Request(size_t size, MemoryUsage usage, bool deferred = false);

    /// v312: a piece of the stream buffer when only the cursor has to move, as for nearly all of
    /// the sixteen thousand small uniform buffers a frame binds; `mapped` is null otherwise and the
    /// caller goes through Request(size, MemoryUsage::Upload).
    struct StreamSlice {
        VkBuffer buffer{};
        VkDeviceAddress device_address{};
        size_t offset{};
        u8* mapped{};
    };
    [[nodiscard]] StreamSlice RequestStream(size_t size) noexcept {
        const size_t offset = iterator;
        const size_t end = offset + size;
        if (end >= stream_limit) [[unlikely]] {
            return {};
        }
        used_iterator = offset;
        free_iterator = (std::max)(free_iterator, end);
        iterator = (end + MAX_ALIGNMENT - 1) & ~(MAX_ALIGNMENT - 1);
        return {*stream_buffer, stream_buffer_address, offset, stream_pointer.data() + offset};
    }
    void FreeDeferred(StagingBufferRef& ref);

    [[nodiscard]] VkBuffer StreamBuf() const noexcept {
        return stream_buffer ? *stream_buffer : VK_NULL_HANDLE;
    }

    void TickFrame();

    /// v510: drops `object` (Vulkan objects the GPU is done with) on another thread: freeing the
    /// memory of a few large ones took up to 38 ms of the GPU back thread as an area started.
    void Dispose(std::shared_ptr<void> object);

private:
    /// v510: large upload buffers made ahead by another thread. Windows takes about 1 ms for each
    /// MiB of new memory: two of them held the GPU back thread for 113 ms as an area started.
    /// EDEN_NX2_STAGING_AHEAD=0: none.
    static constexpr u32 AHEAD_FIRST = 24, AHEAD_LEVELS = 4; ///< 16, 32, 64 and 128 MiB
    struct AheadState {
        std::mutex mutex;
        std::condition_variable_any condition;
        std::array<std::vector<vk::Buffer>, AHEAD_LEVELS> ready;
        std::array<u32, AHEAD_LEVELS> wanted{}; ///< Of ready ones, updated each frame
        std::vector<std::shared_ptr<void>> garbage;
    };
    void AheadLoop(std::stop_token stop);
    VkBufferCreateInfo StagingBufferInfo(u32 log2_size) const;
    struct StreamBufferCommit {
        size_t upper_bound;
        u64 tick;
    };

    void EnsureStreamBuffer();

    struct StagingBuffer {
        vk::Buffer buffer;
        VkDeviceAddress device_address;
        std::span<u8> mapped_span;
        MemoryUsage usage;
        u32 log2_level;
        u64 index;
        u64 tick = 0;
        u64 used_frame = 0; ///< frame_count when last handed out
        bool deferred{};

        StagingBufferRef Ref() const noexcept {
            return {
                .buffer = *buffer,
                .device_address = device_address,
                .offset = 0,
                .mapped_span = mapped_span,
                .usage = usage,
                .log2_level = log2_level,
                .index = index,
            };
        }
    };

    struct StagingBuffers {
        std::vector<StagingBuffer> entries;
        /// entries[i].tick, or the maximum while entries[i] is deferred: searching for a free
        /// entry reads only this array (a download level can hold thousands of entries).
        std::vector<u64> free_ticks;
        size_t delete_index = 0;
        size_t iterate_index = 0;
    };

    static constexpr size_t NUM_LEVELS = sizeof(size_t) * CHAR_BIT;
    using StagingBuffersCache = std::array<StagingBuffers, NUM_LEVELS>;

    StagingBufferRef GetStreamBuffer(size_t size);

    bool AreRegionsActive(size_t region_begin, size_t region_end) const;

    StagingBufferRef GetStagingBuffer(size_t size, MemoryUsage usage, bool deferred = false);

    std::optional<StagingBufferRef> TryGetReservedBuffer(size_t size, MemoryUsage usage,
                                                         bool deferred);

    StagingBufferRef CreateStagingBuffer(size_t size, MemoryUsage usage, bool deferred);

    StagingBuffersCache& GetCache(MemoryUsage usage);

    void ReleaseCache(MemoryUsage usage);

    void ReleaseLevel(MemoryUsage usage, size_t log2);

    /// Bytes of the buffers a cache holds.
    u64& CacheBytes(MemoryUsage usage);

    size_t Region(size_t iter) const noexcept {
        return iter / region_size;
    }

    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;

    vk::Buffer stream_buffer;
    VkDeviceAddress stream_buffer_address{};
    std::span<u8> stream_pointer;
    VkDeviceSize stream_buffer_size;
    VkDeviceSize region_size;

    size_t iterator = 0;
    /// v312: allocations that end before this only move the cursor: they stay in the region the
    /// last one was in. 0 when the next one has to go through GetStreamBuffer.
    size_t stream_limit = 0;
    size_t used_iterator = 0;
    size_t free_iterator = 0;
    std::array<u64, NUM_SYNCS> sync_ticks{};

    StagingBuffersCache device_local_cache;
    StagingBuffersCache upload_cache;
    StagingBuffersCache download_cache;

    size_t current_delete_level = 0;
    u64 frame_count = 0; ///< TickFrame calls: free buffers are kept KeepFrames after their last use
    u64 buffer_index = 0;
    std::array<u64, 3> cache_bytes_{}; ///< Device local, download, upload
    u64 created = 0;                   ///< Buffers created since the last report
    u64 unique_ids{};

    AheadState ahead;
    std::array<u32, AHEAD_LEVELS> ahead_target{}; ///< Of buffers, those in the cache included
    std::atomic<bool> ahead_failed{};
    std::jthread ahead_worker;                    ///< Last: joined before the rest goes
};

} // namespace Vulkan
