// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/logging.h"
#include "common/thread.h"
#include "video_core/vulkan_common/nx2_vram_plan.h"
#include "video_core/vulkan_common/nx2_vram_stash.h"

namespace Vulkan::VramStash {
namespace {

using Clock = std::chrono::steady_clock;
constexpr VkDeviceSize Smallest = 32ULL << 20, Largest = 128ULL << 20;

size_t Wanted() {
    return VramPlan::Get().stash;
}

struct Kind { // What makes two allocations interchangeable
    VkDeviceSize size{};
    u32 type{};
    VkMemoryAllocateFlags flags{};
    bool has_flags{}, has_priority{};
    float priority{};
    bool operator==(const Kind&) const = default;
};

struct Stock {
    Kind kind;
    std::vector<VkDeviceMemory> ready;
    Clock::time_point last_use{};
    Clock::time_point last_take{};
};

struct State {
    std::mutex mutex;
    std::condition_variable_any condition;
    VkDevice device{};
    PFN_vkAllocateMemory allocate{};
    PFN_vkFreeMemory free{};
    Room room;
    u32 device_types{}; ///< The memory types on the card, a bit each
    bool roomy{};       ///< Plenty of memory left on the card, as last looked at
    std::vector<Stock> stocks;
    std::unordered_map<VkDeviceMemory, Kind> out; ///< Blocks the allocator holds
    std::vector<VkDeviceMemory> surplus;
    u64 taken{}, missed{}, given{}, filled{}, slow{}, refused{};
    double slowest_ms{};
    std::jthread worker;
};
State& Get() {
    static State state;
    return state;
}

std::optional<Kind> KindOf(const VkMemoryAllocateInfo& info) {
    if (info.allocationSize < Smallest || info.allocationSize > Largest) {
        return std::nullopt;
    }
    Kind kind{.size = info.allocationSize, .type = info.memoryTypeIndex};
    for (auto* next = static_cast<const VkBaseInStructure*>(info.pNext); next != nullptr;
         next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) {
            const auto* flags = reinterpret_cast<const VkMemoryAllocateFlagsInfo*>(next);
            if (flags->deviceMask != 0) {
                return std::nullopt;
            }
            kind.has_flags = true;
            kind.flags = flags->flags;
        } else if (next->sType == VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT) {
            kind.has_priority = true;
            kind.priority = reinterpret_cast<const VkMemoryPriorityAllocateInfoEXT*>(next)->priority;
        } else {
            return std::nullopt; // Dedicated to one image, exported...
        }
    }
    return kind;
}

bool OnCard(const State& state, const Kind& kind) {
    return ((state.device_types >> kind.type) & 1) != 0;
}

/// 128 MiB blocks (render targets) come rarely: one is enough.
/// And one of each at rest: a kind not asked for in 20 s. v523: only of the card's memory, when it
/// is short. An area of Ocarina of Time took several at once after minutes without any, and asked
/// the driver for the second: 79 ms.
size_t Target(const State& state, const Stock& stock) {
    const bool rest = Clock::now() - stock.last_use > std::chrono::seconds{20};
    if (Wanted() == 0 || (rest && OnCard(state, stock.kind) && !state.roomy)) {
        return (std::min)(Wanted(), size_t{1});
    }
    return stock.kind.size > (64ULL << 20) ? VramPlan::Get().stash_big : Wanted();
}

VkDeviceMemory Allocate(State& state, const Kind& kind, double& ms) {
    VkMemoryPriorityAllocateInfoEXT priority{
        .sType = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT,
        .pNext = nullptr,
        .priority = kind.priority,
    };
    VkMemoryAllocateFlagsInfo flags{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .pNext = kind.has_priority ? &priority : nullptr,
        .flags = kind.flags,
        .deviceMask = 0,
    };
    const VkMemoryAllocateInfo info{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = kind.has_flags      ? static_cast<const void*>(&flags)
                 : kind.has_priority ? static_cast<const void*>(&priority)
                                     : nullptr,
        .allocationSize = kind.size,
        .memoryTypeIndex = kind.type,
    };
    VkDeviceMemory memory{};
    const auto begin = Clock::now();
    const VkResult result = state.allocate(state.device, &info, nullptr, &memory);
    ms = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    return result == VK_SUCCESS ? memory : VK_NULL_HANDLE;
}

/// Whether to ask the driver for a block now: not in the middle of a burst, where it would hold the
/// driver against the thread that draws, unless there is none left.
bool ToFill(const State& state, const Stock& stock) {
    return stock.ready.size() < Target(state, stock) &&
           (stock.ready.empty() || Clock::now() - stock.last_take > std::chrono::milliseconds{250});
}

void Run(std::stop_token stop) {
    Common::SetCurrentThreadName("VramStash");
    State& state = Get();
    auto next_report = Clock::now() + std::chrono::seconds{10};
    std::unique_lock lock{state.mutex};
    while (!stop.stop_requested()) {
        state.condition.wait_for(lock, stop, std::chrono::milliseconds{250}, [&] {
            return !state.surplus.empty() ||
                   std::ranges::any_of(state.stocks, [&](const Stock& stock) {
                       return ToFill(state, stock);
                   });
        });
        if (stop.stop_requested()) {
            break;
        }
        const auto now = Clock::now();
        // One step at a time, the lock released around the driver.
        if (!state.surplus.empty()) {
            const VkDeviceMemory memory = state.surplus.back();
            state.surplus.pop_back();
            lock.unlock();
            state.free(state.device, memory, nullptr);
            lock.lock();
            continue;
        }
        lock.unlock();
        const s64 room = state.room();
        lock.lock();
        state.roomy = room > (s64{3} << 30);
        bool full = false;
        std::optional<Kind> wanted;
        for (Stock& stock : state.stocks) {
            const size_t target = Target(state, stock);
            const bool on_card = OnCard(state, stock.kind);
            if (stock.ready.size() < target) {
                if (!ToFill(state, stock)) {
                    continue;
                }
                if (!on_card || room > static_cast<s64>(stock.kind.size + (384ULL << 20))) {
                    wanted = stock.kind;
                    break;
                }
                full = true;
            } else if (!stock.ready.empty() &&
                       ((stock.ready.size() > target && now - stock.last_use > std::chrono::seconds{3}) ||
                        (on_card && room < s64{128} << 20))) {
                state.surplus.push_back(stock.ready.back());
                stock.ready.pop_back();
            }
        }
        if (wanted) {
            const Kind kind = *wanted;
            lock.unlock();
            double ms = 0;
            const VkDeviceMemory memory = Allocate(state, kind, ms);
            lock.lock();
            if (memory != VK_NULL_HANDLE) {
                ++state.filled;
                state.slow += ms > 20.0 ? 1 : 0;
                state.slowest_ms = (std::max)(state.slowest_ms, ms);
                const auto it = std::ranges::find(state.stocks, kind, &Stock::kind);
                it->ready.push_back(memory);
            } else {
                full = true;
            }
        }
        if (now >= next_report) {
            next_report = now + std::chrono::seconds{10};
            if (state.taken + state.missed + state.given != 0) {
                size_t ready = 0;
                for (const Stock& stock : state.stocks) {
                    ready += stock.ready.size();
                }
                LOG_INFO(Render_Vulkan,
                         "VRAM stash: {} blocks taken at once, {} asked of the driver, {} given "
                         "back; {} filled aside ({} over 20 ms, slowest {:.1f} ms), {} refused; {} "
                         "ready, room {} MiB",
                         state.taken, state.missed, state.given, state.filled, state.slow,
                         state.slowest_ms, state.refused, ready, room >> 20);
                state.taken = state.missed = state.given = state.filled = state.slow = 0;
                state.refused = 0;
                state.slowest_ms = 0;
            }
        }
        if (full) {
            ++state.refused;
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            lock.lock();
        }
    }
}

} // Anonymous namespace

bool Enabled() {
    return Wanted() != 0;
}

u64 ReadyBytes() {
    State& state = Get();
    std::scoped_lock lock{state.mutex};
    u64 bytes = 0;
    for (const Stock& stock : state.stocks) {
        bytes += stock.kind.size * stock.ready.size();
    }
    return bytes;
}

void Start(VkDevice device, PFN_vkAllocateMemory allocate, PFN_vkFreeMemory free, Room room,
           u32 device_types) {
    State& state = Get();
    std::scoped_lock lock{state.mutex};
    if (!Enabled() || state.device != VK_NULL_HANDLE) {
        return;
    }
    state.device = device;
    state.allocate = allocate;
    state.free = free;
    state.room = std::move(room);
    state.device_types = device_types;
    state.worker = std::jthread(Run);
}

void Stop(VkDevice device) {
    State& state = Get();
    {
        std::scoped_lock lock{state.mutex};
        if (state.device != device || device == VK_NULL_HANDLE) {
            return;
        }
    }
    state.worker.request_stop();
    if (state.worker.joinable()) {
        state.worker.join();
    }
    std::scoped_lock lock{state.mutex};
    for (Stock& stock : state.stocks) {
        for (const VkDeviceMemory memory : stock.ready) {
            state.free(device, memory, nullptr);
        }
    }
    for (const VkDeviceMemory memory : state.surplus) {
        state.free(device, memory, nullptr);
    }
    state.stocks.clear();
    state.surplus.clear();
    state.out.clear();
    state.device = VK_NULL_HANDLE;
}

VkDeviceMemory Take(VkDevice device, const VkMemoryAllocateInfo& info) {
    const auto kind = KindOf(info);
    if (!kind || !Enabled()) {
        return VK_NULL_HANDLE;
    }
    State& state = Get();
    std::scoped_lock lock{state.mutex};
    if (state.device != device) {
        return VK_NULL_HANDLE;
    }
    const auto it = std::ranges::find(state.stocks, *kind, &Stock::kind);
    if (it == state.stocks.end() || it->ready.empty()) {
        ++state.missed;
        return VK_NULL_HANDLE;
    }
    const VkDeviceMemory memory = it->ready.back();
    it->ready.pop_back();
    it->last_use = it->last_take = Clock::now();
    state.out.emplace(memory, *kind);
    ++state.taken;
    state.condition.notify_one();
    return memory;
}

void NoteAllocated(VkDevice device, const VkMemoryAllocateInfo& info, VkDeviceMemory memory) {
    const auto kind = KindOf(info);
    if (!kind || !Enabled()) {
        return;
    }
    State& state = Get();
    std::scoped_lock lock{state.mutex};
    if (state.device != device) {
        return;
    }
    state.out.emplace(memory, *kind);
    if (std::ranges::find(state.stocks, *kind, &Stock::kind) == state.stocks.end()) {
        state.stocks.push_back({.kind = *kind, .ready = {}, .last_use = Clock::now()});
    }
    state.condition.notify_one();
}

bool Give(VkDevice device, VkDeviceMemory memory) {
    if (memory == VK_NULL_HANDLE || !Enabled()) {
        return false;
    }
    State& state = Get();
    std::scoped_lock lock{state.mutex};
    if (state.device != device) {
        return false;
    }
    const auto it = state.out.find(memory);
    if (it == state.out.end()) {
        return false;
    }
    const auto stock = std::ranges::find(state.stocks, it->second, &Stock::kind);
    state.out.erase(it);
    ++state.given;
    if (stock != state.stocks.end() && stock->ready.size() < Target(state, *stock) * 2) {
        stock->ready.push_back(memory);
        stock->last_use = Clock::now();
    } else {
        state.surplus.push_back(memory);
        state.condition.notify_one();
    }
    return true;
}

} // namespace Vulkan::VramStash
