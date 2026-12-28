// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/logging.h"
#include <chrono>
#include <cstdlib>
#include <algorithm>
#include <utility>
#include <vector>

#include <fmt/ranges.h>

#include "common/nx2_regions.h"
#include "common/alignment.h"
#include "video_core/fast_assert.h"
#include "common/bit_util.h"
#include "common/common_types.h"
#include "common/literals.h"
#include "common/thread.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/nx2_vram_plan.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {
namespace {

using namespace Common::Literals;

// Maximum potential alignment of a Vulkan buffer
constexpr VkDeviceSize MAX_ALIGNMENT = StagingBufferPool::MAX_ALIGNMENT;

// Stream buffer size in bytes
// *NIX drivers are more sensitive to increased buffers for streaming.
// Windows ones however, can intake bigger buffers and generally do not OOM.
// - GTX 960 on Windows will not OOM with 256mib
// - GT 1030 on ^NIX will OOM with 256mib
#if defined(__FreeBSD__)
constexpr VkDeviceSize MAX_STREAM_BUFFER_SIZE = 128_MiB;
#else
// 128 MiB on Windows too: 256 MiB sat mostly unused in device memory on Switch 2 titles.
constexpr VkDeviceSize MAX_STREAM_BUFFER_SIZE = 128_MiB;
#endif

// Unused space after the end of the stream buffer. Constant buffers are bound from it and the
// shaders declare each one at its full 64 KiB, so Metal checks 64 KiB from the binding offset
// against the end of the buffer ("argument c3[0] ... has space for 26624 bytes, but argument has a
// length(65536)"). The tail is never handed out, so every binding has the full 64 KiB behind it.
constexpr VkDeviceSize STREAM_BUFFER_TAIL = 64_KiB;

size_t GetStreamBufferSize(const Device& device) {
    if (!device.HasDebuggingToolAttached()) {
        if (device.IsIntegrated()) {
            // An integrated GPU's device-local host-visible heap can be no bigger than the stream
            // buffer (Radeon 780M: 256 MiB, 243 MiB budget), which then sat over that budget.
            // Leave a quarter of it free.
            VkDeviceSize heap_size = 0;
            ForEachDeviceLocalHostVisibleHeap(
                device, [&heap_size](size_t, VkMemoryHeap& heap) {
                    heap_size = (std::max)(heap_size, heap.size);
                });
            if (heap_size != 0 && heap_size <= MAX_STREAM_BUFFER_SIZE) {
                return Common::AlignUp(heap_size * 3 / 4, MAX_ALIGNMENT);
            }
        }
        return MAX_STREAM_BUFFER_SIZE;
    }

    VkDeviceSize size{0};
    bool has_device_local_host_visible_heap{};
    ForEachDeviceLocalHostVisibleHeap(device, [&size, &has_device_local_host_visible_heap](
                                                  size_t index, VkMemoryHeap& heap) {
        has_device_local_host_visible_heap = true;
        size = (std::max)(size, heap.size);
    });
    if (has_device_local_host_visible_heap) {
        // If rebar is not supported, cut the max heap size to 40%. This will allow 2 captures to be
        // loaded at the same time in RenderDoc. If rebar is supported, this shouldn't be an issue
        // as the heap will be much larger.
        if (size <= MAX_STREAM_BUFFER_SIZE) {
            size = size * 40 / 100;
        }
    } else {
        size = MAX_STREAM_BUFFER_SIZE;
    }
    return (std::min)(Common::AlignUp(size, MAX_ALIGNMENT), MAX_STREAM_BUFFER_SIZE);
}
} // Anonymous namespace

StagingBufferPool::StagingBufferPool(const Device& device_, MemoryAllocator& memory_allocator_,
                                     Scheduler& scheduler_)
    : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_},
      stream_buffer_size{GetStreamBufferSize(device)}, region_size{stream_buffer_size /
                                                                   StagingBufferPool::NUM_SYNCS} {
    if (const char* value = std::getenv("EDEN_NX2_STAGING_AHEAD"); value && value[0] == '0') {
        return;
    }
    ahead_target = VramPlan::Get().staging_ahead;
    ahead_worker = std::jthread([this](std::stop_token stop) { AheadLoop(stop); });
}

StagingBufferPool::~StagingBufferPool() = default;

void StagingBufferPool::EnsureStreamBuffer() {
    if (stream_buffer) {
        return;
    }
    VkBufferCreateInfo stream_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = stream_buffer_size + STREAM_BUFFER_TAIL,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (device.IsExtTransformFeedbackSupported()) {
        stream_ci.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        stream_ci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    stream_buffer = memory_allocator.CreateBuffer(stream_ci, MemoryUsage::Stream);
    if (device.HasDebuggingToolAttached()) {
        stream_buffer.SetObjectNameEXT("Stream Buffer");
    }
    if (device.IsBufferDeviceAddressSupported()) {
        stream_buffer_address = device.GetLogical().GetBufferDeviceAddress(*stream_buffer);
    }
    stream_pointer = stream_buffer.Mapped();
    ASSERT_MSG(!stream_pointer.empty(), "Stream buffer must be host visible!");
    Common::Nx2Regions::Name(stream_pointer.data(), stream_pointer.size(), "stream buffer");
}

StagingBufferRef StagingBufferPool::Request(size_t size, MemoryUsage usage, bool deferred) {
    if (!deferred && usage == MemoryUsage::Upload && size <= region_size) {
        return GetStreamBuffer(size);
    }
    return GetStagingBuffer(size, usage, deferred);
}

void StagingBufferPool::FreeDeferred(StagingBufferRef& ref) {
    auto& level = GetCache(ref.usage)[ref.log2_level];
    auto& entries = level.entries;
    // Entries are appended with increasing ids and erased in place: sorted by id.
    auto it = std::lower_bound(entries.begin(), entries.end(), ref.index,
                               [](const StagingBuffer& entry, u64 index) {
                                   return entry.index < index;
                               });
    ASSERT(it != entries.end() && it->index == ref.index);
    ASSERT(it->deferred);
    it->tick = scheduler.CurrentTick();
    it->deferred = false;
    level.free_ticks[std::distance(entries.begin(), it)] = it->tick;
}

void StagingBufferPool::TickFrame() {
    ++frame_count;
    current_delete_level = (current_delete_level + 1) % NUM_LEVELS;
    if (frame_count % 600 == 0) {
        LOG_INFO(Render_Vulkan,
                 "Staging buffers: {} created in 600 frames; {} MiB upload, {} download, {} device",
                 created, cache_bytes_[2] >> 20, cache_bytes_[1] >> 20, cache_bytes_[0] >> 20);
        created = 0;
    }

    if (ahead_worker.joinable() && frame_count % 16 == 0 &&
        !ahead_failed.load(std::memory_order_relaxed)) {
        {
            std::scoped_lock lock{ahead.mutex};
            for (u32 i = 0; i < AHEAD_LEVELS; ++i) {
                const size_t held = upload_cache[AHEAD_FIRST + i].entries.size();
                ahead.wanted[i] = held < ahead_target[i] ? ahead_target[i] - u32(held) : 0;
            }
        }
        ahead.condition.notify_one();
    }

    ReleaseCache(MemoryUsage::DeviceLocal);
    ReleaseCache(MemoryUsage::Upload);
    ReleaseCache(MemoryUsage::Download);
}

StagingBufferRef StagingBufferPool::GetStreamBuffer(size_t size) {
    EnsureStreamBuffer();
    stream_limit = 0;
    if (AreRegionsActive(Region(free_iterator) + 1,
                         (std::min)(Region(iterator + size) + 1, NUM_SYNCS))) {
        // Avoid waiting for the previous usages to be free
        return GetStagingBuffer(size, MemoryUsage::Upload);
    }
    const u64 current_tick = scheduler.CurrentTick();
    std::fill(sync_ticks.begin() + Region(used_iterator), sync_ticks.begin() + Region(iterator),
              current_tick);
    used_iterator = iterator;
    free_iterator = (std::max)(free_iterator, iterator + size);

    if (iterator + size >= stream_buffer_size) {
        std::fill(sync_ticks.begin() + Region(used_iterator), sync_ticks.begin() + NUM_SYNCS,
                  current_tick);
        used_iterator = 0;
        iterator = 0;
        free_iterator = size;

        if (AreRegionsActive(0, Region(size) + 1)) {
            // Avoid waiting for the previous usages to be free
            return GetStagingBuffer(size, MemoryUsage::Upload);
        }
    }
    const size_t offset = iterator;
    iterator = Common::AlignUp(iterator + size, MAX_ALIGNMENT);
    if (Region(used_iterator) == Region(iterator)) {
        stream_limit = (std::min)((Region(iterator) + 1) * region_size, stream_buffer_size);
    }
    return StagingBufferRef{
        .buffer = *stream_buffer,
        .device_address = stream_buffer_address,
        .offset = static_cast<VkDeviceSize>(offset),
        .mapped_span = stream_pointer.subspan(offset, size),
        .usage{},
        .log2_level{},
        .index{},
    };
}

bool StagingBufferPool::AreRegionsActive(size_t region_begin, size_t region_end) const {
    const u64 gpu_tick = scheduler.GetMasterSemaphore().KnownGpuTick();
    return std::any_of(sync_ticks.begin() + region_begin, sync_ticks.begin() + region_end,
                       [gpu_tick](u64 sync_tick) { return gpu_tick < sync_tick; });
};

StagingBufferRef StagingBufferPool::GetStagingBuffer(size_t size, MemoryUsage usage,
                                                     bool deferred) {
    if (const std::optional<StagingBufferRef> ref = TryGetReservedBuffer(size, usage, deferred)) {
        return *ref;
    }
    return CreateStagingBuffer(size, usage, deferred);
}

std::optional<StagingBufferRef> StagingBufferPool::TryGetReservedBuffer(size_t size,
                                                                        MemoryUsage usage,
                                                                        bool deferred) {
    StagingBuffers& cache_level = GetCache(usage)[Common::Log2Ceil(size)];

    // Free: not deferred (free_ticks holds the maximum then) and the GPU passed its tick.
    const u64 gpu_tick = scheduler.GetMasterSemaphore().KnownGpuTick();
    const auto is_free = [gpu_tick](u64 tick) { return tick <= gpu_tick; };
    auto& ticks = cache_level.free_ticks;
    const auto hint_it = ticks.begin() + cache_level.iterate_index;
    auto tick_it = std::find_if(hint_it, ticks.end(), is_free);
    if (tick_it == ticks.end()) {
        tick_it = std::find_if(ticks.begin(), hint_it, is_free);
        if (tick_it == hint_it) {
            return std::nullopt;
        }
    }
    const size_t position = static_cast<size_t>(std::distance(ticks.begin(), tick_it));
    StagingBuffer& entry = cache_level.entries[position];
    cache_level.iterate_index = position + 1;
    entry.tick = deferred ? (std::numeric_limits<u64>::max)() : scheduler.CurrentTick();
    entry.used_frame = frame_count;
    ASSERT(!entry.deferred);
    entry.deferred = deferred;
    *tick_it = entry.tick;
    return entry.Ref();
}

VkBufferCreateInfo StagingBufferPool::StagingBufferInfo(u32 log2_size) const {
    VkBufferCreateInfo buffer_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = 1ULL << log2_size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, // mesh emulation dispatch and draw arguments
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (device.IsExtTransformFeedbackSupported()) {
        buffer_ci.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        buffer_ci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    return buffer_ci;
}

void StagingBufferPool::Dispose(std::shared_ptr<void> object) {
    if (!ahead_worker.joinable()) {
        return;
    }
    {
        std::scoped_lock lock{ahead.mutex};
        ahead.garbage.push_back(std::move(object));
    }
    ahead.condition.notify_one();
}

void StagingBufferPool::AheadLoop(std::stop_token stop) {
    Common::SetCurrentThreadName("StagingAhead");
    std::unique_lock lock{ahead.mutex};
    const auto missing = [this] {
        for (u32 i = 0; i < AHEAD_LEVELS; ++i) {
            if (ahead.ready[i].size() < ahead.wanted[i]) {
                return i;
            }
        }
        return AHEAD_LEVELS;
    };
    while (!stop.stop_requested()) {
        ahead.condition.wait(lock, stop, [&] {
            return !ahead.garbage.empty() || missing() != AHEAD_LEVELS;
        });
        if (stop.stop_requested()) {
            return;
        }
        if (!ahead.garbage.empty()) {
            auto garbage = std::exchange(ahead.garbage, {});
            lock.unlock();
            garbage.clear();
            lock.lock();
            continue;
        }
        const u32 level = missing();
        lock.unlock();
        vk::Buffer buffer;
        try {
            buffer = memory_allocator.CreateBuffer(StagingBufferInfo(AHEAD_FIRST + level),
                                                   MemoryUsage::Upload);
        } catch (const vk::Exception& e) {
            LOG_WARNING(Render_Vulkan, "No staging buffers ahead: {}", e.what());
            lock.lock();
            ahead.wanted = {};
            ahead_failed.store(true, std::memory_order_relaxed);
            continue;
        }
        lock.lock();
        ahead.ready[level].push_back(std::move(buffer));
    }
}

StagingBufferRef StagingBufferPool::CreateStagingBuffer(size_t size, MemoryUsage usage, bool deferred) {
    auto const log2_size = Common::Log2Ceil<u32>(u32(size));
    const auto begin = std::chrono::steady_clock::now();
    vk::Buffer buffer;
    bool made_ahead = false;
    if (usage == MemoryUsage::Upload && log2_size >= AHEAD_FIRST &&
        log2_size < AHEAD_FIRST + AHEAD_LEVELS) {
        std::scoped_lock lock{ahead.mutex};
        if (auto& ready = ahead.ready[log2_size - AHEAD_FIRST]; !ready.empty()) {
            buffer = std::move(ready.back());
            ready.pop_back();
            made_ahead = true;
            // Not replaced: it stays in the cache. Making another right then held the driver, and
            // the GPU back thread with it, for 84 ms (Mario Kart World).
            u32& wanted = ahead.wanted[log2_size - AHEAD_FIRST];
            wanted -= wanted != 0 ? 1 : 0;
        }
    }
    if (!made_ahead) {
        buffer = memory_allocator.CreateBuffer(StagingBufferInfo(log2_size), usage);
    }
    if (log2_size >= 22) {
        LOG_INFO(Render_Vulkan, "Staging buffer of {} MiB, usage {}: {} in {:.1f} ms",
                 (1ULL << log2_size) >> 20, static_cast<u32>(usage),
                 made_ahead ? "made ahead" : "created",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
                     .count());
    }
    if (device.HasDebuggingToolAttached()) {
        ++buffer_index;
        buffer.SetObjectNameEXT(fmt::format("Staging Buffer {}", buffer_index).c_str());
    }
    const std::span<u8> mapped_span = buffer.Mapped();
    const VkDeviceAddress buffer_address =
        device.IsBufferDeviceAddressSupported()
            ? device.GetLogical().GetBufferDeviceAddress(*buffer)
            : VkDeviceAddress{};
    StagingBuffers& level = GetCache(usage)[log2_size];
    StagingBuffer& entry = level.entries.emplace_back(StagingBuffer{
        .buffer = std::move(buffer),
        .device_address = buffer_address,
        .mapped_span = mapped_span,
        .usage = usage,
        .log2_level = log2_size,
        .index = unique_ids++,
        .tick = deferred ? (std::numeric_limits<u64>::max)() : scheduler.CurrentTick(),
        .used_frame = frame_count,
        .deferred = deferred,
    });
    level.free_ticks.push_back(entry.tick);
    CacheBytes(usage) += 1ULL << log2_size;
    ++created;
    return entry.Ref();
}

u64& StagingBufferPool::CacheBytes(MemoryUsage usage) {
    return usage == MemoryUsage::DeviceLocal ? cache_bytes_[0]
           : usage == MemoryUsage::Download  ? cache_bytes_[1]
                                             : cache_bytes_[2];
}

StagingBufferPool::StagingBuffersCache& StagingBufferPool::GetCache(MemoryUsage usage) {
    switch (usage) {
    case MemoryUsage::DeviceLocal:
        return device_local_cache;
    case MemoryUsage::Upload:
        return upload_cache;
    case MemoryUsage::Download:
        return download_cache;
    default:
        ASSERT_MSG(false, "Invalid memory usage={}", usage);
        return upload_cache;
    }
}

void StagingBufferPool::ReleaseCache(MemoryUsage usage) {
    ReleaseLevel(usage, current_delete_level);
}

void StagingBufferPool::ReleaseLevel(MemoryUsage usage, size_t log2) {
    constexpr size_t deletions_per_tick = 16;
    auto& staging = GetCache(usage)[log2];
    auto& entries = staging.entries;
    const size_t old_size = entries.size();

    // Free, and unused for ~10 s of frames: buffers freed at once were created again a moment
    // later by the next burst of uploads (ASTC transcodes, texture loads), a gigabyte of VRAM
    // allocated and freed within two seconds in Ocarina of Time, with a freeze.
    static constexpr u64 KeepFrames = 600;
    // v360: and a reserve is kept whatever its age: textures come in bursts further apart than that
    // (walking across Hyrule Field), and each burst created its buffers again on the GPU thread,
    // up to a twentieth of its time just when it had the most to do. EDEN_NX2_STAGING_KEEP_MIB
    // sets it for each kind of memory (0: none).
    u64 keep_bytes = u64{VramPlan::Get().staging_mib} << 20;
    if (usage == MemoryUsage::Upload) { // Or those made ahead would go and be made again
        u64 ahead_bytes = 0;
        for (u32 i = 0; i < AHEAD_LEVELS; ++i) {
            ahead_bytes += u64{ahead_target[i]} << (AHEAD_FIRST + i);
        }
        keep_bytes = (std::max)(keep_bytes, ahead_bytes);
    }
    u64& cache_bytes = CacheBytes(usage);
    const u64 buffer_bytes = 1ULL << log2;
    const auto is_deletable = [&](const StagingBuffer& entry) {
        if (!scheduler.IsFree(entry.tick) || frame_count - entry.used_frame <= KeepFrames ||
            cache_bytes < keep_bytes + buffer_bytes) {
            return false;
        }
        cache_bytes -= buffer_bytes;
        return true;
    };
    const size_t begin_offset = (std::min)(staging.delete_index, old_size);
    const size_t end_offset = (std::min)(begin_offset + deletions_per_tick, old_size);
    // Compact entries and free_ticks together.
    size_t out = begin_offset;
    for (size_t i = begin_offset; i < end_offset; ++i) {
        if (is_deletable(entries[i])) {
            if (log2 >= 22 && ahead_worker.joinable()) {
                Dispose(std::make_shared<vk::Buffer>(std::move(entries[i].buffer)));
            }
            continue;
        }
        if (out != i) {
            entries[out] = std::move(entries[i]);
            staging.free_ticks[out] = staging.free_ticks[i];
        }
        ++out;
    }
    entries.erase(entries.begin() + out, entries.begin() + end_offset);
    staging.free_ticks.erase(staging.free_ticks.begin() + out,
                             staging.free_ticks.begin() + end_offset);

    const size_t new_size = entries.size();
    staging.delete_index += deletions_per_tick;
    if (staging.delete_index >= new_size) {
        staging.delete_index = 0;
    }
    if (staging.iterate_index > new_size) {
        staging.iterate_index = 0;
    }
}

} // namespace Vulkan
