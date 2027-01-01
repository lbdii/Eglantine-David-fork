#include "common/nx2_try.h"
#include "common/nx2_like_ocarina.h"
#include "common/progress_counter.h"
#include "common/nx2_fast_titles.h"
#include <array>
#include <atomic>
// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstdlib>
#include <atomic>
#include <optional>
#include <thread>
#include <map>
#include <vector>
#include <algorithm>
#include <string>

#include "video_core/fast_assert.h"
#include "common/logging.h"
#include "common/nx2_live.h"
#include "common/nx2_sched_trace.h"
#include "common/settings.h"
#include "common/game_ids.h"
#include "core/core.h"
#include "video_core/nx2_perf.h"
#include "video_core/nx2_profile.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/kepler_memory.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/engines/puller.h"
#include "video_core/nx2_render_queue.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_reduction_counters.h"
#include "video_core/rasterizer_interface.h"

namespace Tegra {

std::string Nx2SemaphoreWaiters::Describe(u64 device_address) const {
    static constexpr std::array<const char*, 3> names{"queued", "written", "dropped"};
    const u64 block = device_address & ~u64{0xf};
    const u64 head = history_head.load(std::memory_order_relaxed);
    const u64 now = VideoCommon::Nx2ReadTsc();
    const double elapsed_ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - start_time)
                                  .count();
    const double ms_per_cycle =
        now > start_tsc ? elapsed_ms / static_cast<double>(now - start_tsc) : 0.0;
    std::string text;
    u32 shown = 0;
    for (u64 i = 0; i < history.size() && i < head && shown < 8; ++i) {
        const auto& slot = history[(head - 1 - i) % history.size()];
        const u64 address = slot.address.load(std::memory_order_relaxed);
        if ((address & ~u64{0xf}) != block) {
            continue;
        }
        const u32 event = slot.event.load(std::memory_order_relaxed);
        const u64 tsc = slot.tsc.load(std::memory_order_relaxed);
        text += fmt::format("{}{} {:#x} at +{:#x} {} ms ago", shown == 0 ? "" : "; ",
                            event < names.size() ? names[event] : "?",
                            slot.value.load(std::memory_order_relaxed), address & 0xf,
                            now > tsc ? static_cast<u64>(static_cast<double>(now - tsc) *
                                                         ms_per_cycle)
                                      : 0);
        ++shown;
    }
    return text.empty() ? std::string{"none in the last 512 releases"} : text;
}

} // namespace Tegra

namespace Tegra::Engines {

namespace {

constexpr u32 Gf100BindClassMask = 0xffff;
constexpr u32 Gf100BindValidMask =  0x1f0000 | Gf100BindClassMask;

// Reads a semaphore word, flushing a GPU-written copy out of the buffer cache first.
u32 ReadSemaphoreWord(MemoryManager& memory, VideoCore::RasterizerInterface& rasterizer,
                      GPUVAddr address) {
    if (const auto device = memory.GpuToCpuAddress(address);
        device && rasterizer.MustFlushRegion(*device, sizeof(u32),
                                             VideoCommon::CacheType::BufferCache)) {
        // The flush downloads through the Vulkan scheduler, which the split's back owns.
        VideoCommon::GpuSplit::Get().Run(
            [&rasterizer, device = *device] {
                rasterizer.FlushRegion(device, sizeof(u32), VideoCommon::CacheType::BufferCache);
            },
            VideoCommon::DrainSite::SemaphoreFlush);
    }
    return memory.Read<u32>(address);
}

u32 ReadSemaphoreWord(DmaPusher& dma_pusher, GPUVAddr address) {
    return ReadSemaphoreWord(dma_pusher.memory_manager, *dma_pusher.rasterizer, address);
}

// With the GPU thread split (gpu_split.h) the rasterizer belongs to the back thread: work that
// only feeds it runs there in order; reads of what it wrote first wait for it (DrainBack).
template <typename Func>
void OnBack(const Func& func,
            VideoCommon::GpuSplit::Effect effect = VideoCommon::GpuSplit::Effect::Unknown) {
    if (auto& split = VideoCommon::GpuSplit::Get(); split.Active()) {
        split.Defer(func, effect, VideoCommon::GpuSplit::ThunkBack);
    } else {
        func();
    }
}

// A semaphore release: it writes the payload (and timestamp) at `address` and nothing else.
template <typename Func>
void OnBackRelease(DmaPusher& dma_pusher, GPUVAddr address, u32 payload, bool is_fence,
                    const Func& func) {
    auto& split = VideoCommon::GpuSplit::Get();
    if (!split.Active()) {
        func();
        return;
    }
    split.Defer(func, VideoCommon::GpuSplit::Effect::None, VideoCommon::GpuSplit::ThunkBack);
    if (VideoCommon::GpuSplit::AcquireKnownReleaseEnabled()) {
        split.NoteRelease(dma_pusher.memory_manager, address, is_fence ? 4 : 16, payload,
                          VideoCommon::GpuSplit::PayloadReleaseSynchronous(is_fence));
        return;
    }
    split.NoteWrite(dma_pusher.memory_manager, address, 16, VideoCommon::GpuSplit::WriteKind::Other);
    // Fence releases go through the query cache and can land later than the back runs them:
    // early reads of these bytes wait for the result (lichii #179, 166c21d96c).
    if (const auto device = dma_pusher.memory_manager.GpuToCpuAddress(address)) {
        split.NoteAsyncWrite(*device, 16);
    }
}

// EDEN_NX2_ACQUIRE_STATS=1: why known-release acquires fall through (Mario Kart World).
struct AcquireStats {
    std::array<std::atomic<u64>, 11> reasons{};
    std::atomic<u64> calls{};
    void Note(size_t reason) {
        static const bool enabled = std::getenv("EDEN_NX2_ACQUIRE_STATS") != nullptr;
        if (!enabled) return;
        reasons[reason].fetch_add(1, std::memory_order_relaxed);
        if ((calls.fetch_add(1, std::memory_order_relaxed) + 1) % 8192 == 0) {
            LOG_INFO(HW_GPU,
                     "Acquire known-release: setup {} sparse/unaligned {} mappings {} async-mode {} "
                     "unmapped {} pending-writes {} async-write {} no-release {} met {} unmet {} "
                     "release-blocked {}",
                     reasons[0].load(), reasons[1].load(), reasons[2].load(), reasons[3].load(),
                     reasons[4].load(), reasons[5].load(), reasons[6].load(), reasons[7].load(),
                     reasons[8].load(), reasons[9].load(), reasons[10].load());
        }
    }
};
AcquireStats g_acquire_stats;

// EDEN_NX2_ACQUIRE_STATS=1: which queued entry an early acquire waited for.
struct WaitStats {
    // Read late: nx2_switches.txt is applied after static initialization.
    static bool Enabled() {
        static const bool value = std::getenv("EDEN_NX2_ACQUIRE_STATS") != nullptr;
        return value;
    }
    struct Key {
        int cause;
        int engine;
        u64 word;
        u64 thunk;
        auto operator<=>(const Key&) const = default;
    };
    struct Value {
        u64 count{};
        double ms{};
    };
    std::map<Key, Value> entries;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    std::array<Value, 64> reasons{};
    void Add(DmaPusher& dma_pusher, int cause, const VideoCommon::SplitWriteTracker::Tag* tag,
             std::chrono::steady_clock::duration time, u32 why) {
        ++reasons[why].count;
        reasons[why].ms += std::chrono::duration<double, std::milli>(time).count();
        int engine = -1;
        Key key{cause, -1, 0, 0};
        if (tag) {
            const void* e = tag->engine;
            auto& p = *dma_pusher.channel_state.payload; // NOLINT
            engine = e == nullptr                     ? 9
                     : e == &p.maxwell_3d             ? 0
                     : e == &p.kepler_compute         ? 1
                     : e == &p.maxwell_dma            ? 2
                     : e == &p.fermi_2d               ? 3
                     : e == &p.kepler_memory          ? 4
                                                      : 8;
            key = {cause, engine, tag->word, tag->thunk};
        }
        auto& v = entries[key];
        ++v.count;
        v.ms += std::chrono::duration<double, std::milli>(time).count();
        const auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::seconds(5)) return;
        last = now;
        std::vector<std::pair<Key, Value>> sorted(entries.begin(), entries.end());
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
        static constexpr const char* causes[] = {"unknown", "writer", "slot-write", "other"};
        static constexpr const char* engines[] = {"3d", "compute", "dma", "2d", "inline",
                                                  "?", "?", "?", "other-channel", "none"};
        const auto base = reinterpret_cast<u64>(&VideoCommon::GpuSplit::Get);
        std::string line;
        for (size_t i = 0; i < sorted.size() && i < 12; ++i) {
            const auto& [k, val] = sorted[i];
            line += fmt::format(" | {} {} kind {} method {:#x} thunk {:+#x}: {:.0f} ms / {}",
                                causes[k.cause], k.engine < 0 ? "-" : engines[k.engine],
                                k.word & 0xf, (k.word >> 8) & 0xffff,
                                k.thunk ? static_cast<s64>(k.thunk - base) : 0, val.ms, val.count);
        }
        LOG_INFO(HW_GPU, "Early acquire waits (5 s, base {:#x}):{}", base, line);
        line.clear();
        for (size_t i = 0; i < reasons.size(); ++i) {
            if (reasons[i].count != 0) {
                line += fmt::format(" | {}{}{}{}{}{}: {:.0f} ms / {}", (i & 1) ? "unknown " : "",
                                    (i & 2) ? "slot-write " : "", (i & 4) ? "async-write " : "",
                                    (i & 8) ? "report-pending " : "", (i & 16) ? "met-before " : "",
                                    (i & 32) ? "met-after" : "unmet-after", reasons[i].ms,
                                    reasons[i].count);
            }
        }
        LOG_INFO(HW_GPU, "Early acquire wait reasons (5 s):{}", line);
        reasons = {};
        entries.clear();
    }
};
WaitStats g_wait_stats;

// EDEN_NX2_ACQUIRE_STATS=1: what the full drains for acquires found.
struct DrainStats {
    // index: pre_match | post_match<<1 | gpu_written<<2 | queued<<3 | unknown<<4
    std::array<u64, 32> count{};
    std::array<double, 32> ms{};
    u64 words{};
    u64 drains{};
    std::map<std::pair<int, u64>, u64> unknown_tags;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    void Add(bool pre, bool post, bool gpu_written, bool queued, bool unknown, u64 pending,
             std::chrono::steady_clock::duration time, const VideoCommon::SplitWriteTracker::Tag& tag,
             DmaPusher& dma_pusher) {
        const size_t i = size_t(pre) | size_t(post) << 1 | size_t(gpu_written) << 2 |
                         size_t(queued) << 3 | size_t(unknown) << 4;
        ++count[i];
        ms[i] += std::chrono::duration<double, std::milli>(time).count();
        words += pending;
        ++drains;
        if (unknown) {
            auto& p = *dma_pusher.channel_state.payload;
            const void* e = tag.engine;
            const int engine = e == nullptr ? 9 : e == &p.maxwell_3d ? 0 : e == &p.kepler_compute ? 1
                             : e == &p.maxwell_dma ? 2 : e == &p.fermi_2d ? 3 : e == &p.kepler_memory ? 4 : 8;
            const u64 key = tag.thunk ? (tag.thunk - reinterpret_cast<u64>(&VideoCommon::GpuSplit::Get)) | (u64{1} << 63)
                                      : tag.word;
            ++unknown_tags[{engine, key}];
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::seconds(5)) return;
        last = now;
        std::string line;
        for (size_t k = 0; k < 32; ++k) {
            if (!count[k]) continue;
            line += fmt::format(" | pre {} post {} gpuw {} queued {} unk {}: {} ({:.0f} ms)",
                                k & 1, (k >> 1) & 1, (k >> 2) & 1, (k >> 3) & 1, (k >> 4) & 1,
                                count[k], ms[k]);
        }
        std::vector<std::pair<std::pair<int, u64>, u64>> tags(unknown_tags.begin(), unknown_tags.end());
        std::sort(tags.begin(), tags.end(), [](auto& a, auto& b) { return a.second > b.second; });
        line += " || unknown by:";
        for (size_t k = 0; k < tags.size() && k < 8; ++k) {
            const auto [engine, key] = tags[k].first;
            if (key >> 63) {
                line += fmt::format(" e{} thunk {:+#x} x{}", engine,
                                    static_cast<s64>(key << 1) >> 1, tags[k].second);
            } else {
                line += fmt::format(" e{} kind {} method {:#x} x{}", engine, key & 0xf,
                                    (key >> 8) & 0xffff, tags[k].second);
            }
        }
        LOG_INFO(HW_GPU, "Acquire drains (5 s, avg {} words pending):{}",
                 drains ? words / drains : 0, line);
        count = {};
        ms = {};
        words = drains = 0;
        unknown_tags.clear();
    }
};
DrainStats g_drain_stats;

// v313: Ocarina of Time: draws, dispatches and uploads write no semaphore word, only releases do
// (NVN keeps them in memory of the driver's own). An acquire then depends on the releases queued to
// its word and on nothing else: the front stopped for the back some twenty times a frame, a third
// of its time, for compute launches and draws ahead of the acquire, and the back then ran dry in
// turn. An acquire that nothing queued can meet suspends its channel at once, and the front goes
// on with the others while it watches the word. EDEN_NX2_RELAXED_ACQUIRES=0: as before.
bool RelaxedAcquires() {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_RELAXED_ACQUIRES");
        return value == nullptr || value[0] != '0';
    }();
    return enabled && Common::Nx2Live::Get(Common::Nx2Live::TestD) != 1 &&
           Common::Nx2LikeOcarina::Has(Common::Nx2LikeOcarina::RelaxedAcquires);
}

std::optional<bool> AcquireKnownRelease(DmaPusher& dma_pusher, GPUVAddr address,
                                        const auto& matches, bool gequal = false) {
    using VideoCommon::GpuSplit;
    if (!GpuSplit::AcquireKnownReleaseEnabled()) {
        return std::nullopt;
    }
    auto& split = GpuSplit::Get();
    const u64 consumed = split.RetireWrites();
    const auto& writes = split.Writes();
    if (!split.FrontMacros() || !VideoCommon::Nx2Perf::On(
                                   VideoCommon::Nx2Perf::Opt::MacroReadEarly)) {
        g_acquire_stats.Note(0);
        return std::nullopt;
    }
    if ((address & 3) != 0 ||
        (address < Tegra::g_nx2_sparse_high.load(std::memory_order_relaxed) &&
         Tegra::g_nx2_sparse_low.load(std::memory_order_relaxed) < address + sizeof(u32))) {
        g_acquire_stats.Note(1);
        return std::nullopt;
    }
    if (!split.MappingsSettled(consumed)) {
        g_acquire_stats.Note(2);
        return std::nullopt;
    }
    if (!GpuSplit::PayloadReleaseSynchronous(true)) {
        g_acquire_stats.Note(3);
        return std::nullopt;
    }
    const auto device = dma_pusher.memory_manager.GpuToCpuAddress(address);
    if (!device) {
        g_acquire_stats.Note(4);
        return std::nullopt;
    }
    const bool writer_set =
        VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::MacroReadWriterSet);
    const bool relaxed = RelaxedAcquires();
    if (!relaxed && writer_set && writes.LastGpu() > consumed &&
        (!writes.DrawsValid(consumed, Tegra::g_nx2_code_epoch.load(std::memory_order_acquire)) ||
         writes.AnyPendingWrite(consumed, writes.LastGpu(), [](u64 begin, u64 end) {
             return Tegra::Nx2IsProvenCode(begin, end - begin);
         }))) {
        g_acquire_stats.Note(5);
        return std::nullopt;
    }
    const u64 slot = *device & ~u64{0xf};
    // A word that ADD reductions advance: with no noted write to it pending, the queued
    // increments bound what it will hold (Nx2ReductionCounters).
    if (gequal && (relaxed ? writes.LastWriteTo(*device, *device + sizeof(u32))
                           : writes.LastWriteTo(slot, slot + 16)) <= consumed) {
        if (const auto bound = Tegra::Nx2ReductionCounters::Get().LowerBound(
                *device, [&] { return dma_pusher.memory_manager.Read<u32>(address); });
            bound && *bound <= 0xffffffffULL) {
            if (matches(static_cast<u32>(*bound))) {
                g_acquire_stats.Note(8);
                static std::atomic<u64> met_reductions{};
                if ((met_reductions.fetch_add(1, std::memory_order_relaxed) + 1) % 4096 == 0) {
                    LOG_INFO(HW_GPU, "Acquire met by queued reductions: {}",
                             met_reductions.load());
                }
                return true;
            }
        }
    }
    if (const auto bound = writes.ReleaseTo(*device, consumed, writer_set, relaxed);
        bound && bound->at_least) {
        // A max release lands after a fence, but the newest write to the word leaves it at
        // `value` or more: a GEQ acquire it meets needs no read.
        if (gequal && matches(bound->value)) {
            g_acquire_stats.Note(8);
            static std::atomic<u64> met_bound{};
            if ((met_bound.fetch_add(1, std::memory_order_relaxed) + 1) % 4096 == 0) {
                LOG_INFO(HW_GPU, "Acquire met by a predicted max release: {}", met_bound.load());
            }
            return true;
        }
        g_acquire_stats.Note(10);
        return std::nullopt;
    }
    if ((split.HasAsyncWrite(slot, 16) > consumed || !Tegra::Nx2AsyncReportsSettled(slot, 16)) &&
        (!relaxed || split.RecentAsyncWriteTo(*device, *device + sizeof(u32)))) {
        g_acquire_stats.Note(6);
        return std::nullopt;
    }
    const auto release = writes.ReleaseTo(*device, consumed, writer_set, relaxed);
    if (!release) {
        g_acquire_stats.Note(writes.HasReleaseTo(*device, consumed) ? 10 : 7);
        return std::nullopt;
    }
    const bool met = matches(release->value);
    g_acquire_stats.Note(met ? 8 : 9);
    return met;
}

// Most Ampere acquires wait on words the guest CPU released long before (OoT: ~88% are met in
// memory with no release to them queued), yet each drained the whole back first. Here the front
// waits only for the queued entries that could write the word: unknown-effect entries, noted
// writes to its 16 bytes and draws/dispatches not proven to write no memory (as the early MME DMA
// read does, Maxwell3D::FrontDmaReadEarly). Then a page no GPU work ever wrote cannot have a newer
// copy in the buffer cache, and with no pending query result for the word, memory holds what a
// drained read would see. Returns true when the word meets the acquire; false falls back to the
// drained check (which then also covers an unmet word).
// `unmet`: set when the word does not meet the acquire and nothing queued for the back is known to
// write it (EDEN_NX2_ACQUIRE_SUSPEND): the release is still to come, from the CPU or from a list
// not read yet, and waiting for the back would not bring it.
bool AcquireEarly(DmaPusher& dma_pusher, GPUVAddr address, const auto& matches,
                  bool may_wait = true, bool* unmet = nullptr) {
    auto& split = VideoCommon::GpuSplit::Get();
    if (!split.FrontMacros() ||
        !VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::MacroReadEarly) ||
        (address & 3) != 0) {
        return false;
    }
    // Deferred maps must run before translating the semaphore, as for early MME reads.
    split.SettleWrites();
    if (address < Tegra::g_nx2_sparse_high.load(std::memory_order_relaxed) &&
        Tegra::g_nx2_sparse_low.load(std::memory_order_relaxed) < address + sizeof(u32)) {
        return false;
    }
    const auto device = dma_pusher.memory_manager.GpuToCpuAddress(address);
    if (!device) {
        return false;
    }
    // v321, relaxed acquires: a page GPU work wrote once (OoT's NVN keeps the semaphores of its
    // frame starts beside such data) is read like any other while the buffer cache holds nothing
    // newer for the word itself. The front stopped here for everything queued, once a frame, and
    // the back then ran dry while the front started the next lists from nothing.
    // EDEN_NX2_RELAXED_GPU_PAGES=0: as before.
    static const bool relaxed_gpu_pages = [] {
        const char* const value = std::getenv("EDEN_NX2_RELAXED_GPU_PAGES");
        return value == nullptr || value[0] != '0';
    }();
    const bool word_only = relaxed_gpu_pages && unmet != nullptr && RelaxedAcquires();
    const auto gpu_written_word = [&] {
        if (!Tegra::Nx2IsGpuWrittenRegion(*device) && !Tegra::Nx2IsGpuWritten(*device)) {
            return false;
        }
        return !word_only || dma_pusher.rasterizer->MustFlushRegion(
                                 *device, sizeof(u32), VideoCommon::CacheType::BufferCache);
    };
    if (gpu_written_word()) {
        return false;
    }
    const u64 slot_begin = *device & ~u64{0xf};
    const u64 slot_end = slot_begin + 0x10;
    const bool writer_set =
        VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::MacroReadWriterSet);
    const bool relaxed = RelaxedAcquires();
    const u64 target = relaxed      ? split.Writes().SemaphoreTarget(*device, *device + sizeof(u32))
                       : writer_set ? split.Writes().WriterReadTarget(slot_begin, slot_end)
                                    : split.ReadTarget(slot_begin, slot_end);
    if (relaxed && unmet != nullptr && split.ConsumedNow() >= target &&
        ((split.HasAsyncWrite(slot_begin, slot_end - slot_begin) <= split.ConsumedNow() &&
          Tegra::Nx2AsyncReportsSettled(slot_begin, slot_end - slot_begin)) ||
         !split.RecentAsyncWriteTo(*device, *device + sizeof(u32)))) {
        const bool met = matches(dma_pusher.memory_manager.Read<u32>(address));
        *unmet = !met;
        return met;
    }
    if (!may_wait && split.ConsumedNow() < target) {
        return false; // EDEN_NX2_DEFER_ACQUIRE: checked in order on the back instead
    }
    // EDEN_NX2_ACQUIRE_SKIP_WRITER=1 (Mario Kart World): when only draws/dispatches that may
    // write guest memory stand between the front and the back (no unknown entry, no noted write
    // to the semaphore's 16 bytes), a word no shader ever wrote that already meets the acquire is
    // taken as it is instead of waiting for them: they write their storage buffers, not
    // semaphores. Every early acquire waited ~0.5 s/s on compute launches (inline QMD, 0x107).
    static const bool skip_writer_env = [] {
        const char* value = std::getenv("EDEN_NX2_ACQUIRE_SKIP_WRITER");
        return value != nullptr && value[0] == '1';
    }();
    // v131: also Nx2Perf acquire_skip_writer (live switch), every title.
    if (skip_writer_env ||
        VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::AcquireSkipWriter)) {
        const u64 consumed = split.ConsumedNow();
        const auto& writes = split.Writes();
        if (consumed < target && writes.UnknownEnd() <= consumed &&
            writes.LastWriteTo(slot_begin, slot_end) <= consumed &&
            split.HasAsyncWrite(slot_begin, slot_end - slot_begin) <= consumed &&
            Tegra::Nx2AsyncReportsSettled(slot_begin, slot_end - slot_begin)) {
            static std::atomic<u64> skipped{}, not_met{};
            if (matches(dma_pusher.memory_manager.Read<u32>(address))) {
                if ((skipped.fetch_add(1, std::memory_order_relaxed) + 1) % 16384 == 0) {
                    LOG_INFO(HW_GPU, "Acquire skip-writer: {} taken without waiting, {} unmet",
                             skipped.load(), not_met.load());
                }
                return true;
            }
            not_met.fetch_add(1, std::memory_order_relaxed);
            if (unmet != nullptr) {
                *unmet = true;
                return false;
            }
        }
    }
    if (WaitStats::Enabled() && split.ConsumedNow() < target) {
        const auto& writes = split.Writes();
        const u64 slot_write = writes.LastWriteTo(slot_begin, slot_end);
        int cause;
        const VideoCommon::SplitWriteTracker::Tag* tag = nullptr;
        if (target == writes.UnknownEnd()) {
            cause = 0;
            tag = &writes.unknown_tag;
        } else if (target == (writer_set ? writes.WriterEnd() : writes.GpuEnd())) {
            cause = 1;
            tag = &writes.writer_tag;
        } else if (target == slot_write) {
            cause = 2;
        } else {
            cause = 3;
        }
        // What kept it from being taken or left at once, and whether waiting changed the word.
        const u64 before = split.ConsumedNow();
        const u32 why = (writes.UnknownEnd() > before ? 1U : 0U) | (slot_write > before ? 2U : 0U) |
                        (split.HasAsyncWrite(slot_begin, slot_end - slot_begin) > before ? 4U : 0U) |
                        (Tegra::Nx2AsyncReportsSettled(slot_begin, slot_end - slot_begin) ? 0U : 8U) |
                        (matches(dma_pusher.memory_manager.Read<u32>(address)) ? 16U : 0U);
        if (static u32 shown = 0; (why & 18U) == 18U && split.ConsumedNow() > 200'000'000 / 8 &&
                                  shown < 60) {
            ++shown;
            std::string text;
            writes.ForEachWriteTo(slot_begin, slot_end, before,
                                  [&](u64 begin, u64 end, u64 position, auto kind) {
                                      text += fmt::format(" [{:#x}-{:#x} at +{} kind {}]", begin, end,
                                                          position - before, static_cast<u32>(kind));
                                  });
            LOG_INFO(HW_GPU,
                     "Acquire behind a write: device {:#x} now {:#x}, known release {}, opaque +{}, "
                     "queue {}:{}",
                     *device, dma_pusher.memory_manager.Read<u32>(address),
                     writes.HasReleaseTo(*device, before),
                     static_cast<s64>(writes.OpaqueEnd() - before), split.WritePosition() - before,
                     text);
        }
        const auto start = std::chrono::steady_clock::now();
        split.WaitUntil(target, VideoCommon::DrainSite::AcquireTrigger);
        const bool after = matches(dma_pusher.memory_manager.Read<u32>(address));
        g_wait_stats.Add(dma_pusher, cause, tag,
                         std::chrono::steady_clock::now() - start, why | (after ? 32U : 0U));
    } else {
        split.WaitUntil(target, VideoCommon::DrainSite::AcquireTrigger);
    }
    const u64 consumed_now = split.ConsumedNow();
    if (!relaxed && writer_set && split.Writes().LastGpu() > consumed_now) {
        const u64 epoch = Tegra::g_nx2_code_epoch.load(std::memory_order_acquire);
        if (!split.Writes().DrawsValid(consumed_now, epoch) ||
            split.Writes().AnyPendingWrite(consumed_now, split.Writes().LastGpu(),
                                          [](u64 begin, u64 end) {
                                              return Tegra::Nx2IsProvenCode(begin, end - begin);
                                          })) {
            return false;
        }
    }
    if (gpu_written_word() || split.HasAsyncWrite(slot_begin, slot_end - slot_begin) > consumed_now ||
        !Tegra::Nx2AsyncReportsSettled(slot_begin, slot_end - slot_begin)) {
        return false;
    }
    const bool met = matches(dma_pusher.memory_manager.Read<u32>(address));
    if (!met && unmet != nullptr) {
        *unmet = true; // Every possible writer ran: not one of them met it
    }
    return met;
}

// v132: the back's side of an acquire the front passed (Nx2Perf acquire_back_wait).
template <typename Acquire>
void BackWaitAcquire(const Acquire& acquire, MemoryManager& memory,
                     VideoCore::RasterizerInterface& rasterizer) {
    static std::atomic<u64> met_now{}, met_later{}, timeouts{};
    static std::atomic<u64> waited_ns{};
    const auto report = [] {
        const u64 total = met_now.load() + met_later.load() + timeouts.load();
        if (total % 16384 == 0) {
            LOG_INFO(HW_GPU,
                     "Acquire back waits: {} met at once, {} met after a wait ({:.1f} ms in all), "
                     "{} timed out",
                     met_now.load(), met_later.load(), waited_ns.load() / 1e6, timeouts.load());
        }
    };
    // v226 (render thread mode 3): the releases and fences ahead of this point run on the render
    // thread; wait for them there (the back's queued jobs were never flushed while it polled,
    // so every wait ran to its 8 ms limit).
    const auto render_drain = [] {
        if (VideoCommon::Nx2Render::Queueing()) {
            VideoCommon::Nx2Render::RenderQueue::Get().Drain(0);
        }
    };
    render_drain();
    if (acquire.Matches(ReadSemaphoreWord(memory, rasterizer, acquire.address))) {
        met_now.fetch_add(1, std::memory_order_relaxed);
        report();
        return;
    }
    static const auto limit = std::chrono::microseconds([] {
        const char* value = std::getenv("EDEN_NX2_ACQUIRE_BACK_WAIT_MS");
        return value ? static_cast<long>(std::strtod(value, nullptr) * 1000.0) : 8000L;
    }());
    const auto start = std::chrono::steady_clock::now();
    rasterizer.ReleaseFences(true);
    render_drain();
    bool flushed = false;
    for (;;) {
        if (acquire.Matches(ReadSemaphoreWord(memory, rasterizer, acquire.address))) {
            met_later.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - start > limit) {
            const u64 count = timeouts.fetch_add(1, std::memory_order_relaxed);
            if (count < 16) {
                LOG_WARNING(HW_GPU, "Acquire back wait timed out: {:#x} op {} want {:#x} has {:#x}",
                            acquire.address, acquire.operation, acquire.value,
                            memory.Read<u32>(acquire.address));
            }
            break;
        }
        if (!flushed) {
            // Work the release depends on may still be recorded only.
            rasterizer.FlushCommands();
            flushed = true;
        }
        Common::CpuRelax(); // not a yield (gpu_thread.cpp)
        rasterizer.ReleaseFences(true);
        render_drain();
    }
    waited_ns.fetch_add(static_cast<u64>((std::chrono::steady_clock::now() - start).count()),
                        std::memory_order_relaxed);
    report();
}

void DrainBack(VideoCommon::DrainSite site = VideoCommon::DrainSite::Acquire) {
    VideoCommon::GpuSplit::Get().WaitForPending(site);
}

// The fence manager records into the scheduler and downloads the CPU's writes over GPU data:
// the back's state, which a drained back still uses from its idle hook (it submits).
void ReleaseFences(DmaPusher& dma_pusher) {
    VideoCommon::GpuSplit::Get().Run(
        [rasterizer = dma_pusher.rasterizer] { rasterizer->ReleaseFences(); },
        VideoCommon::DrainSite::FenceRelease);
}

// Scheduler trace: an acquire suspended its channel.
void NoteAcquire(DmaPusher& dma_pusher, const auto& acquire) {
    if (Common::Nx2SchedTrace::On()) [[unlikely]] {
        Common::Nx2SchedTrace::NoteGpu(
            Common::Nx2SchedTrace::Gpu::Acquire,
            dma_pusher.memory_manager.GpuToCpuAddress(acquire.address).value_or(0), acquire.value);
    }
}
// Scheduler trace: an acquire let its channel go on (`how`: see Gpu::AcquirePass).
void NoteAcquirePass(DmaPusher& dma_pusher, const auto& acquire, u32 how) {
    if (Common::Nx2SchedTrace::On()) [[unlikely]] {
        Common::Nx2SchedTrace::NoteGpu(
            Common::Nx2SchedTrace::Gpu::AcquirePass,
            dma_pusher.memory_manager.GpuToCpuAddress(acquire.address).value_or(0),
            u64{acquire.value} |
                (u64{dma_pusher.memory_manager.template Read<u32>(acquire.address)} << 32),
            how);
    }
}

} // Anonymous namespace

bool Puller::PendingAcquire::Matches(u32 current) const {
    switch (static_cast<GpuSemaphoreOperation>(operation)) {
    case GpuSemaphoreOperation::AcquireEqual:
        return current == value;
    case GpuSemaphoreOperation::AcquireGequal:
        return current >= value;
    case GpuSemaphoreOperation::AcquireMask:
        return (current & value) != 0;
    default:
        return true;
    }
}

bool Puller::CanResumeAcquire(DmaPusher& dma_pusher) {
    if (!pending_acquire) {
        return true;
    }
    namespace Profile = VideoCommon::Nx2Profile;
    Profile::Add(Profile::Counter::AcquirePolls, 1);
    const bool met = PollAcquire(dma_pusher);
    if (met) {
        Profile::Add(Profile::Counter::AcquirePollsMet, 1);
        if (Nx2PendingWake::verify_resume) [[unlikely]] {
            // pending_wake (Verify): a resume after a wake must still be met or latched.
            DrainBack(VideoCommon::DrainSite::AcquirePoll);
            const u32 word = ReadSemaphoreWord(dma_pusher, pending_acquire->address);
            if (!pending_acquire->Matches(word) && !Nx2SemaphoreWaiters::Get().Latched(this)) {
                const u64 count = Nx2PendingWake::verify_unmet.fetch_add(1) + 1;
                if (count <= 64) {
                    LOG_ERROR(HW_GPU,
                              "Nx2Perf pending_wake: resumed unmet: channel {} semaphore {:#x} "
                              "(op {}, {:#x}, now {:#x}) ({} differences)",
                              dma_pusher.channel_state.bind_id, pending_acquire->address,
                              pending_acquire->operation, pending_acquire->value, word, count);
                }
            }
        }
    }
    return met;
}

bool Puller::PollAcquire(DmaPusher& dma_pusher) {
    if (pending_acquire->registration_position > VideoCommon::GpuSplit::Get().ConsumedNow()) {
        return false;
    }
    // A latched release resumes the channel whatever the word holds now: only the log below
    // reads it, so drain for it only while that log is still printing.
    static std::atomic<u32> rescued{};
    if (Nx2SemaphoreWaiters::Get().Latched(this) &&
        (pending_acquire->deferred_check || rescued.load(std::memory_order_relaxed) >= 64)) {
        return true;
    }
    if (!Nx2SemaphoreWaiters::Get().Latched(this) &&
        VideoCommon::GpuSplit::Get().Active()) {
        if (const auto known = AcquireKnownRelease(
                dma_pusher, pending_acquire->address,
                [this](u32 word) { return pending_acquire->Matches(word); },
                pending_acquire->operation ==
                    static_cast<u32>(GpuSemaphoreOperation::AcquireGequal))) {
            return *known;
        }
    }
    if (VideoCommon::GpuSplit::Get().Active()) {
        // A latched release met it, whatever the word holds now: no shortcut for that one.
        const bool may_stay = RelaxedAcquires() && !Nx2SemaphoreWaiters::Get().Latched(this);
        bool unmet = false;
        if (AcquireEarly(dma_pusher, pending_acquire->address,
                         [this](u32 word) { return pending_acquire->Matches(word); }, true,
                         may_stay ? &unmet : nullptr)) {
            return true;
        }
        // Still to come. Long waits take the complete path below, with its report.
        if (unmet && std::chrono::steady_clock::now() - pending_acquire->since <
                         std::chrono::milliseconds{100}) {
            return false;
        }
    }
    // The release may still be queued for the split GPU thread's back half (and the caches
    // ReadSemaphoreWord asks are its state).
    DrainBack(VideoCommon::DrainSite::AcquirePoll);
    const u32 current = ReadSemaphoreWord(dma_pusher, pending_acquire->address);
    if (Nx2SemaphoreWaiters::Get().Latched(this)) {
        if (!pending_acquire->Matches(current) && rescued.fetch_add(1) < 64) {
            LOG_INFO(HW_GPU, "Channel {} met semaphore {:#x} value {:#x} at its release (now {:#x})",
                     dma_pusher.channel_state.bind_id, pending_acquire->address,
                     pending_acquire->value, current);
        }
        return true;
    }
    if (pending_acquire->Matches(current)) {
        return true;
    }
    // With delayed fence operations (Balanced or Accurate fences, accurate GPU), a release
    // queued after the acquire released the fences waits in the caches for the next fence. With
    // every channel waiting none comes: release them again now and then while waiting.
    const bool delayed = Settings::IsGPUFenceBehaviorDefault()
                             ? Settings::IsGPULevelHigh()
                             : Settings::IsGPUFenceBehaviorBalanced() ||
                                   Settings::IsGPUFenceBehaviorAccurate();
    if (const auto now = std::chrono::steady_clock::now();
        delayed && now - pending_acquire->last_fences >= std::chrono::milliseconds{1}) {
        pending_acquire->last_fences = now;
        ReleaseFences(dma_pusher);
        if (Nx2SemaphoreWaiters::Get().Latched(this) ||
            pending_acquire->Matches(ReadSemaphoreWord(dma_pusher, pending_acquire->address))) {
            return true;
        }
    }
    if (!pending_acquire->reported &&
        std::chrono::steady_clock::now() - pending_acquire->since > std::chrono::seconds{2}) {
        pending_acquire->reported = true;
        const auto device = dma_pusher.memory_manager.GpuToCpuAddress(pending_acquire->address);
        LOG_WARNING(HW_GPU, "Channel {} waits on semaphore {:#x} (op {}, {:#x}, now {:#x}) for 2 s; "
                    "device {:#x}, buffer cache holds GPU data: {}, words {:08x} {:08x} {:08x} {:08x}",
                    dma_pusher.channel_state.bind_id, pending_acquire->address,
                    pending_acquire->operation, pending_acquire->value, current, device.value_or(0),
                    device && dma_pusher.rasterizer->MustFlushRegion(*device, 16, VideoCommon::CacheType::All),
                    dma_pusher.memory_manager.Read<u32>(pending_acquire->address & ~GPUVAddr{0xf}),
                    dma_pusher.memory_manager.Read<u32>((pending_acquire->address & ~GPUVAddr{0xf}) + 4),
                    dma_pusher.memory_manager.Read<u32>((pending_acquire->address & ~GPUVAddr{0xf}) + 8),
                    dma_pusher.memory_manager.Read<u32>((pending_acquire->address & ~GPUVAddr{0xf}) + 12));
        if (device) {
            // A release queued but never written waits on a host fence; none queued was never
            // issued (or went another way); a dropped one was invalidated before its write.
            LOG_WARNING(HW_GPU, "  recent releases there: {}",
                        Nx2SemaphoreWaiters::Get().Describe(*device));
        }
    }
    return false;
}

bool Puller::ResumeAcquire(DmaPusher& dma_pusher) {
    if (!CanResumeAcquire(dma_pusher)) {
        return false;
    }
    // Only a resume from a suspension counts: DmaPusher::Step calls this before every entry, and
    // counting those made the count odd ("suspended") at random, so submit-time snapshots were
    // thrown away for about half of all entries (CommandList::snapshot_suspensions).
    if (pending_acquire) {
        NoteAcquirePass(dma_pusher, *pending_acquire, 5);
        // The guest CPU may have released it: what it wrote before that must be seen after it
        // (gpu_thread.cpp, CpuWritesBeforeLists).
        if (g_nx2_ampere.load(std::memory_order_relaxed)) {
            OnBack([rasterizer = dma_pusher.rasterizer] { rasterizer->InvalidateGPUCache(); },
                   VideoCommon::GpuSplit::Effect::None);
        }
        pending_acquire.reset();
        dma_pusher.suspensions.fetch_add(1, std::memory_order_release);
        Nx2SemaphoreWaiters::Get().Remove(this);
    }
    return true;
}

void Puller::ProcessBindMethod(DmaPusher& dma_pusher, const MethodCall& method_call) {
    LOG_DEBUG(HW_GPU, "Binding subchannel {} to engine {:#x}", method_call.subchannel, method_call.argument);
    u32 engine = method_call.argument;
    if ((engine & ~Gf100BindClassMask) != 0 && (engine & ~Gf100BindValidMask) == 0) {
        engine &= Gf100BindClassMask;
    }
    // Switch 2 binds Ampere classes; run them on the Maxwell engines (same method layout for
    // most state). Class 0 unbinds the subchannel.
    switch (engine & 0xFFFF) {
    case 0xC797: // AMPERE_B
        engine = static_cast<u32>(EngineID::MAXWELL_B);
        break;
    case 0xC7C0: // AMPERE_COMPUTE_B
        engine = static_cast<u32>(EngineID::KEPLER_COMPUTE_B);
        break;
    case 0xC7B5: // AMPERE_DMA_COPY_B
        engine = static_cast<u32>(EngineID::MAXWELL_DMA_COPY_A);
        break;
    case 0x0:
        if (g_nx2_ampere) {
            LOG_DEBUG(HW_GPU, "Switch 2 unbinds subchannel {}", method_call.subchannel);
            return;
        }
        break;
    default:
        break;
    }

    const auto engine_id = static_cast<EngineID>(engine);
    bound_engines[method_call.subchannel] = engine_id;
    switch (engine_id) {
    case EngineID::FERMI_TWOD_A:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->fermi_2d, method_call.subchannel, EngineTypes::Fermi2D);
        break;
    case EngineID::MAXWELL_B:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->maxwell_3d, method_call.subchannel, EngineTypes::Maxwell3D);
        break;
    case EngineID::KEPLER_COMPUTE_B:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->kepler_compute, method_call.subchannel, EngineTypes::KeplerCompute);
        break;
    case EngineID::MAXWELL_DMA_COPY_A:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->maxwell_dma, method_call.subchannel, EngineTypes::MaxwellDMA);
        break;
    case EngineID::KEPLER_INLINE_TO_MEMORY_B:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->kepler_memory, method_call.subchannel, EngineTypes::KeplerMemory);
        break;
    case EngineID::NV01_TIMER:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->nv01_timer, method_call.subchannel, EngineTypes::Nv01Timer);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented engine {:04X}", engine_id);
        break;
    }
}

void Puller::ProcessFenceActionMethod(DmaPusher& dma_pusher) {
    switch (regs.fence_action.op) {
    case Puller::FenceOperation::Acquire:
        // UNIMPLEMENTED_MSG("Channel Scheduling pending.");
        // WaitFence(regs.fence_action.syncpoint_id, regs.fence_value);
        OnBack([rasterizer = dma_pusher.rasterizer] { rasterizer->ReleaseFences(); },
               VideoCommon::GpuSplit::Effect::None);
        VideoCommon::GpuSplit::Get().NoteSync();
        break;
    case Puller::FenceOperation::Increment:
        OnBack(
            [rasterizer = dma_pusher.rasterizer,
             id = static_cast<u32>(regs.fence_action.syncpoint_id.Value())] {
                rasterizer->SignalSyncPoint(id);
            },
            VideoCommon::GpuSplit::Effect::None);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented operation {}", regs.fence_action.op.Value());
        break;
    }
}

void Puller::ProcessSemaphoreTriggerMethod(DmaPusher& dma_pusher) {
    const auto semaphoreOperationMask = 0xF;
    const auto op = GpuSemaphoreOperation(regs.semaphore_trigger & semaphoreOperationMask);
    // EDEN_NX2_SEM_WATCH=<gpu address>: log every release/acquire on the 16 bytes there.
    static const GPUVAddr watch = [] {
        const char* value = std::getenv("EDEN_NX2_SEM_WATCH");
        return value ? GPUVAddr{std::strtoull(value, nullptr, 16)} : GPUVAddr{};
    }();
    if (watch != 0 && (regs.semaphore_address.SemaphoreAddress() & ~GPUVAddr{0xf}) == watch) {
        LOG_INFO(HW_GPU, "Semaphore watch: channel {} as {} device {:#x} op {} {:#x} value {:#x} (now {:#x})",
                 dma_pusher.channel_state.bind_id, dma_pusher.memory_manager.GetID(),
                 dma_pusher.memory_manager.GpuToCpuAddress(regs.semaphore_address.SemaphoreAddress()).value_or(0),
                 static_cast<u32>(op),
                 regs.semaphore_address.SemaphoreAddress(), regs.semaphore_sequence,
                 dma_pusher.memory_manager.Read<u32>(regs.semaphore_address.SemaphoreAddress()));
    }
    if (op == GpuSemaphoreOperation::WriteLong) {
        const GPUVAddr sequence_address{regs.semaphore_address.SemaphoreAddress()};
        const u32 payload = regs.semaphore_sequence;
        // RELEASE_SIZE selects a 4-byte payload instead of a 16-byte timestamped release.
        const auto properties = (regs.semaphore_trigger & (1U << 24)) != 0
                                    ? VideoCommon::QueryPropertiesFlags::IsAFence
                                    : VideoCommon::QueryPropertiesFlags::HasTimeout;
        const u64 release_size =
            True(properties & VideoCommon::QueryPropertiesFlags::IsAFence) ? 4 : 16;
        // This release's own words first: a later release into the second page must not copy
        // over them, also before the back has run this one.
        if (g_nx2_ampere && Nx2NoteSemaphoreRelease(sequence_address, release_size)) {
            LOG_INFO(HW_GPU,
                     "Switch 2 semaphore {:#x} has releases of its own: no mirror copies into it",
                     sequence_address);
        }
        const GPUVAddr mirror =
            g_nx2_ampere ? Nx2SemaphoreMirror(sequence_address, release_size) : 0;
        if (mirror != 0) {
            LOG_DEBUG(HW_GPU, "Switch 2 semaphore {:#x}={:#x} mirrored to {:#x}", sequence_address, payload, mirror);
            if (!VideoCommon::GpuSplit::AcquireKnownReleaseEnabled()) {
                VideoCommon::GpuSplit::Get().NoteWrite(
                    dma_pusher.memory_manager, mirror, 16, VideoCommon::GpuSplit::WriteKind::Other);
            }
        }
        OnBackRelease(dma_pusher, sequence_address, payload,
                      True(properties & VideoCommon::QueryPropertiesFlags::IsAFence),
                      [rasterizer = dma_pusher.rasterizer, sequence_address, mirror, properties, payload,
                       release_size] {
                          rasterizer->Query(sequence_address, VideoCommon::QueryType::Payload, properties, payload, 0);
                          // Other engines' releases are marked as the back runs them: one queued
                          // ahead of this release may have marked the copy's words since the front
                          // chose it.
                          if (mirror != 0 && Nx2SemaphoreMirror(sequence_address, release_size) == mirror) {
                              g_nx2_writing_mirror = true;
                              rasterizer->Query(mirror, VideoCommon::QueryType::Payload, properties, payload, 0);
                              g_nx2_writing_mirror = false;
                          }
                      });
        // After the release's entry was sent, so its position covers it.
        if (auto& split = VideoCommon::GpuSplit::Get(); mirror != 0 && split.Active()) {
            if (VideoCommon::GpuSplit::AcquireKnownReleaseEnabled()) {
                const bool is_fence = True(properties & VideoCommon::QueryPropertiesFlags::IsAFence);
                split.NoteRelease(dma_pusher.memory_manager, mirror, is_fence ? 4 : 16, payload,
                                  VideoCommon::GpuSplit::PayloadReleaseSynchronous(
                                      is_fence));
            } else if (const auto device = dma_pusher.memory_manager.GpuToCpuAddress(mirror)) {
                split.NoteAsyncWrite(*device, 16);
            }
        }
    } else {
        // Allow the CPU or another channel to satisfy this wait before reading further commands.
        PendingAcquire acquire{
            .address = regs.semaphore_address.SemaphoreAddress(),
            .value = regs.semaphore_sequence,
            .operation = static_cast<u32>(op),
            .since = std::chrono::steady_clock::now(),
            .last_fences = std::chrono::steady_clock::now(),
            .reported = false,
        };
        if (op != GpuSemaphoreOperation::AcquireEqual && op != GpuSemaphoreOperation::AcquireGequal &&
            op != GpuSemaphoreOperation::AcquireMask) {
            LOG_ERROR(HW_GPU, "Invalid semaphore operation {}", static_cast<u32>(op));
            return;
        }
        VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::AcquireChecks, 1);
        // v132 (Nx2Perf acquire_back_wait): the front does not wait for an acquire it cannot
        // settle at once; the back waits for it, in order, before anything after it runs. The
        // draws after the acquire still see what its release guards (the CPU's data), and the
        // front keeps parsing meanwhile. A release that never comes (one only a later entry
        // would bring) ends the back's wait after EDEN_NX2_ACQUIRE_BACK_WAIT_MS (default 8).
        if (auto& split = VideoCommon::GpuSplit::Get();
            split.Active() && split.FrontMacros() &&
            VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::AcquireBackWait)) {
            const auto matcher = [&acquire](u32 word) { return acquire.Matches(word); };
            const auto known = AcquireKnownRelease(dma_pusher, acquire.address, matcher,
                                                   op == GpuSemaphoreOperation::AcquireGequal);
            if (known && *known) {
                return;
            }
            if (!known && AcquireEarly(dma_pusher, acquire.address, matcher, false)) {
                return;
            }
            split.Defer(
                [acquire, memory = &dma_pusher.memory_manager,
                 rasterizer = dma_pusher.rasterizer] {
                    BackWaitAcquire(acquire, *memory, *rasterizer);
                },
                VideoCommon::GpuSplit::Effect::None);
            return;
        }
        if (VideoCommon::GpuSplit::Get().Active()) {
            if (const auto known = AcquireKnownRelease(
                    dma_pusher, acquire.address,
                    [&acquire](u32 word) { return acquire.Matches(word); },
                    op == GpuSemaphoreOperation::AcquireGequal)) {
                if (*known) {
                    NoteAcquirePass(dma_pusher, acquire, 1);
                    return;
                }
                pending_acquire = acquire;
                NoteAcquire(dma_pusher, acquire);
                dma_pusher.suspensions.fetch_add(1, std::memory_order_release);
                VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::AcquireWaits, 1);
                auto& split = VideoCommon::GpuSplit::Get();
                const auto device = dma_pusher.memory_manager.GpuToCpuAddress(acquire.address);
                // Register after the predicted write, so older releases cannot latch this wait.
                split.Defer(
                    [this, device, value = acquire.value, operation = acquire.operation,
                     rasterizer = dma_pusher.rasterizer] {
                        if (device) {
                            Nx2SemaphoreWaiters::Get().Add(this, *device, value, operation);
                        }
                        rasterizer->ReleaseFences();
                    },
                    VideoCommon::GpuSplit::Effect::None);
                pending_acquire->registration_position = split.WritePosition();
                split.Publish();
                return;
            }
        }
        // EDEN_NX2_ACQUIRE_OPTIMISTIC=1 (Mario Kart World): the front doesn't wait for the
        // back at all. The work before the acquire runs first on the back and on the one Vulkan
        // queue anyway; only a release that the CPU or a later submission writes could be passed
        // early. The back checks the word when it gets there and counts the acquires it found
        // unmet (logged), without blocking.
        static const bool optimistic = [] {
            const char* value = std::getenv("EDEN_NX2_ACQUIRE_OPTIMISTIC");
            return value && value[0] == '1';
        }();
        if (optimistic && !Common::Nx2Try::Off(Common::Nx2Try::OptimisticAcquire) &&
            Common::Nx2Fast::ForTitle(Common::Nx2Fast::Acquire) &&
            VideoCommon::GpuSplit::Get().Active() &&
            VideoCommon::GpuSplit::Get().FrontMacros()) {
            auto& split = VideoCommon::GpuSplit::Get();
            split.Defer([acquire, memory = &dma_pusher.memory_manager,
                         rasterizer = dma_pusher.rasterizer] {
                static u64 checked{}, unmet{};
                ++checked;
                const u32 word = ReadSemaphoreWord(*memory, *rasterizer, acquire.address);
                if (!acquire.Matches(word)) {
                    ++unmet;
                    if (unmet <= 16) {
                        LOG_INFO(HW_GPU,
                                 "Optimistic acquire unmet on the back: {:#x} op {} want {:#x} "
                                 "has {:#x}",
                                 acquire.address, acquire.operation, acquire.value, word);
                    }
                }
                if (checked % 16384 == 0) {
                    LOG_INFO(HW_GPU, "Optimistic acquires: {} checked on the back, {} unmet there",
                             checked, unmet);
                }
            });
            return;
        }
        static const bool defer_acquires = [] {
            const char* value = std::getenv("EDEN_NX2_DEFER_ACQUIRE");
            return value && value[0] == '1';
        }();
        bool unmet = false;
        if (VideoCommon::GpuSplit::Get().Active() &&
            AcquireEarly(dma_pusher, acquire.address,
                         [&acquire](u32 word) { return acquire.Matches(word); },
                         !defer_acquires, RelaxedAcquires() ? &unmet : nullptr)) {
            NoteAcquirePass(dma_pusher, acquire, 2);
            return;
        }
        if (unmet) {
            auto& split = VideoCommon::GpuSplit::Get();
            // No release of the word is queued: any that meets it from here on counts, even if a
            // later one overwrites it.
            if (const auto device = dma_pusher.memory_manager.GpuToCpuAddress(acquire.address)) {
                Nx2SemaphoreWaiters::Get().Add(this, *device, acquire.value, acquire.operation);
            }
            split.Defer([rasterizer = dma_pusher.rasterizer] { rasterizer->ReleaseFences(); },
                        VideoCommon::GpuSplit::Effect::None);
            pending_acquire = acquire;
                NoteAcquire(dma_pusher, acquire);
            dma_pusher.suspensions.fetch_add(1, std::memory_order_release);
            VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::AcquireWaits, 1);
            split.Publish();
            return;
        }
        static const bool defer_check = [] {
            const char* value = std::getenv("EDEN_NX2_DEFER_ACQUIRE");
            return value && value[0] == '1';
        }();
        auto& split = VideoCommon::GpuSplit::Get();
        // Every acquire operation: Matches() and the waiters handle equal and mask too (Mario Kart
        // World's acquires drained the back ~1300 times a second, the front idle meanwhile).
        if (defer_check && split.Active() && split.FrontMacros() &&
            split.ConsumedNow() < split.WritePosition()) {
            // Check the word in order on the back. The front can feed other channels meanwhile.
            acquire.deferred_check = true;
            split.Defer([this, acquire, memory = &dma_pusher.memory_manager,
                         rasterizer = dma_pusher.rasterizer] {
                const bool met = acquire.Matches(ReadSemaphoreWord(*memory, *rasterizer,
                                                                    acquire.address));
                const auto device = memory->GpuToCpuAddress(acquire.address);
                if (device || met) {
                    Nx2SemaphoreWaiters::Get().Add(this, device.value_or(0), acquire.value,
                                                  acquire.operation, met);
                }
                if (!met) {
                    rasterizer->ReleaseFences();
                }
            });
            acquire.registration_position = split.WritePosition();
            pending_acquire = acquire;
                NoteAcquire(dma_pusher, acquire);
            dma_pusher.suspensions.fetch_add(1, std::memory_order_release);
            VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::AcquireWaits, 1);
            split.Publish();
            return;
        }
        const bool drain_stats = WaitStats::Enabled() && split.Active();
        bool pre_match = false, gpu_written = false, queued = false, unknown_pending = false;
        u64 pending_words = 0;
        std::chrono::steady_clock::time_point drain_start;
        if (drain_stats) {
            const auto device = dma_pusher.memory_manager.GpuToCpuAddress(acquire.address);
            pre_match = acquire.Matches(dma_pusher.memory_manager.Read<u32>(acquire.address));
            const u64 consumed = split.ConsumedNow();
            if (device) {
                gpu_written = Tegra::Nx2IsGpuWrittenRegion(*device) || Tegra::Nx2IsGpuWritten(*device);
                queued = split.Writes().HasReleaseTo(*device, consumed);
            }
            unknown_pending = split.Writes().UnknownEnd() > consumed;
            pending_words = split.WritePosition() - consumed;
            drain_start = std::chrono::steady_clock::now();
        }
        if (Common::Nx2SchedTrace::On()) [[unlikely]] {
            Common::Nx2SchedTrace::NoteGpu(
                Common::Nx2SchedTrace::Gpu::AcquireDrain,
                dma_pusher.memory_manager.GpuToCpuAddress(acquire.address).value_or(0),
                acquire.value);
        }
        DrainBack(VideoCommon::DrainSite::AcquireTrigger);
        const u32 drained = ReadSemaphoreWord(dma_pusher, acquire.address);
        if (drain_stats) {
            g_drain_stats.Add(pre_match, acquire.Matches(drained), gpu_written, queued,
                              unknown_pending, pending_words,
                              std::chrono::steady_clock::now() - drain_start,
                              split.Writes().unknown_tag, dma_pusher);
        }
        if (acquire.Matches(drained)) {
            NoteAcquirePass(dma_pusher, acquire, 3);
            return;
        }
        // Registered before the fences run, so a release among them that meets the value counts
        // even if a later one overwrites it.
        auto& waiters = Nx2SemaphoreWaiters::Get();
        if (const auto device = dma_pusher.memory_manager.GpuToCpuAddress(acquire.address)) {
            waiters.Add(this, *device, acquire.value, acquire.operation);
        }
        ReleaseFences(dma_pusher);
        if (!waiters.Latched(this) && !acquire.Matches(ReadSemaphoreWord(dma_pusher, acquire.address))) {
            pending_acquire = acquire;
                NoteAcquire(dma_pusher, acquire);
            dma_pusher.suspensions.fetch_add(1, std::memory_order_release);
            VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::AcquireWaits, 1);
        } else {
            waiters.Remove(this);
            NoteAcquirePass(dma_pusher, acquire, 4);
        }
    }
}

void Puller::ProcessSemaphoreRelease(DmaPusher& dma_pusher) {
    const GPUVAddr sequence_address{regs.semaphore_address.SemaphoreAddress()};
    const u32 payload = regs.semaphore_release;
    OnBackRelease(dma_pusher, sequence_address, payload, true,
                  [rasterizer = dma_pusher.rasterizer, sequence_address, payload] {
                      rasterizer->Query(sequence_address, VideoCommon::QueryType::Payload,
                                        VideoCommon::QueryPropertiesFlags::IsAFence, payload, 0);
                  });
}

void Puller::ProcessSemaphoreAcquire(DmaPusher& dma_pusher) {
    DrainBack();
    u32 word = dma_pusher.memory_manager.Read<u32>(regs.semaphore_address.SemaphoreAddress());
    const auto value = regs.semaphore_acquire;
    while (word != value) {
        regs.acquire_active = true;
        regs.acquire_value = value;
        ReleaseFences(dma_pusher);
        word = dma_pusher.memory_manager.Read<u32>(regs.semaphore_address.SemaphoreAddress());
        // TODO(kemathe73) figure out how to do the acquire_timeout
        regs.acquire_mode = false;
        regs.acquire_source = false;
    }
}

// Ampere SEM_EXECUTE (method 0x1B): operation in bits 2:0 on the semaphore at
// SEM_ADDR_HI:SEM_ADDR_LO (methods 0x18/0x17) with payload SEM_PAYLOAD_LO (0x19).
void Puller::ProcessSemaphoreExecute(DmaPusher& dma_pusher, u32 argument) {
    const GPUVAddr address = (GPUVAddr{regs.reg_array[0x18] & 0x1FFFFFF} << 32) |
                             (regs.reg_array[0x17] & ~3U);
    const u32 payload = regs.reg_array[0x19];
    const u32 operation = argument & 7;
    if (operation == 1) { // RELEASE
        OnBackRelease(dma_pusher, address, payload, true, [rasterizer = dma_pusher.rasterizer, address, payload] {
            rasterizer->Query(address, VideoCommon::QueryType::Payload,
                              VideoCommon::QueryPropertiesFlags::IsAFence, payload, 0);
        });
        return;
    }
    // Acquires: check once after flushing pending fences; never block the GPU thread on them.
    // The check only feeds the warning below: drain for it during the first checks only.
    static std::atomic<u32> reported{};
    static std::atomic<u32> checks{};
    if (reported.load(std::memory_order_relaxed) >= 8 ||
        checks.fetch_add(1, std::memory_order_relaxed) >= 256) {
        return;
    }
    DrainBack();
    ReleaseFences(dma_pusher);
    const u32 word = dma_pusher.memory_manager.Read<u32>(address);
    const bool ready = operation == 0   ? word == payload
                       : operation == 2 ? word >= payload
                       : operation == 3 ? static_cast<s32>(word - payload) >= 0
                       : operation == 4 ? (word & payload) != 0
                       : operation == 5 ? (word & payload) == 0
                                        : true;
    if (!ready) {
        if (reported.fetch_add(1) < 8) {
            LOG_WARNING(HW_GPU, "SEM_EXECUTE op {} at {:#x}: {:#x} vs {:#x} not met, continuing",
                        operation, address, word, payload);
        }
    }
}

/// Calls a GPU puller method.
void Puller::CallPullerMethod(DmaPusher& dma_pusher, const MethodCall& method_call) {
    static const bool nx2_trace = std::getenv("EDEN_NX2_PULLER_TRACE") != nullptr;
    if (nx2_trace) {
        LOG_INFO(HW_GPU, "nx2 puller sub={} method={:#x} arg={:#x}", method_call.subchannel,
                 method_call.method, method_call.argument);
    }
    regs.reg_array[method_call.method] = method_call.argument;
    const auto method = static_cast<BufferMethods>(method_call.method);

    switch (method) {
    case BufferMethods::BindObject: {
        ProcessBindMethod(dma_pusher, method_call);
        break;
    }
    case BufferMethods::Nop:
    case BufferMethods::SemaphoreAddressHigh:
    case BufferMethods::SemaphoreAddressLow:
    case BufferMethods::SemaphoreSequencePayload:
    case BufferMethods::SyncpointPayload:
    case BufferMethods::WrcacheFlush:
        break;
    case BufferMethods::RefCnt:
        OnBack([rasterizer = dma_pusher.rasterizer] { rasterizer->SignalReference(); },
               VideoCommon::GpuSplit::Effect::None);
        break;
    case BufferMethods::SyncpointOperation:
        ProcessFenceActionMethod(dma_pusher);
        break;
    case BufferMethods::WaitForIdle:
        OnBack([rasterizer = dma_pusher.rasterizer] { rasterizer->WaitForIdle(); },
               VideoCommon::GpuSplit::Effect::None);
        VideoCommon::GpuSplit::Get().NoteSync();
        break;
    case BufferMethods::SemaphoreOperation: {
        ProcessSemaphoreTriggerMethod(dma_pusher);
        break;
    }
    case BufferMethods::NonStallInterrupt: {
        LOG_ERROR(HW_GPU, "Special puller engine method NonStallInterrupt not implemented");
        break;
    }
    case BufferMethods::MemOpA: {
        LOG_TRACE(HW_GPU, "Memory Operation A");
        break;
    }
    case BufferMethods::MemOpB: {
        // Implement this better.
        OnBack([rasterizer = dma_pusher.rasterizer] { rasterizer->InvalidateGPUCache(); },
               VideoCommon::GpuSplit::Effect::None);
        break;
    }
    case BufferMethods::MemOpC:
    case BufferMethods::MemOpD: {
        LOG_TRACE(HW_GPU, "Memory Operation C,D");
        break;
    }
    case BufferMethods::SemaphoreAcquire: {
        // On Ampere host classes 0x17..0x1A are SEM_ADDR_LO/HI and SEM_PAYLOAD_LO/HI.
        if (!g_nx2_ampere) {
            ProcessSemaphoreAcquire(dma_pusher);
        }
        break;
    }
    case BufferMethods::SemaphoreRelease: {
        if (g_nx2_ampere) {
            ProcessSemaphoreExecute(dma_pusher, method_call.argument);
        } else {
            ProcessSemaphoreRelease(dma_pusher);
        }
        break;
    }
    case BufferMethods::Yield: {
        // TODO(Kmather73): Research and implement this method.
        LOG_ERROR(HW_GPU, "Special puller engine method Yield not implemented");
        break;
    }
    default:
        if (g_nx2_ampere && method_call.method >= 0x17 && method_call.method <= 0x19) {
            break; // Address and payload, kept above for SEM_EXECUTE.
        }
        LOG_ERROR(HW_GPU, "Special puller engine method {:X} not implemented", method);
        if (static bool dumped = false; g_nx2_ampere && !dumped) {
            dumped = true;
            dma_pusher.DumpCurrentEntry("unknown host method");
        }
        break;
    }
}

/// Calls a GPU engine method.
static bool Nx2MethodTrace() {
    static const bool trace = std::getenv("EDEN_NX2_METHOD_TRACE") != nullptr;
    return trace;
}

void Puller::CallEngineMethod(DmaPusher& dma_pusher, const MethodCall& method_call) {
    const EngineID engine = bound_engines[method_call.subchannel];
    if (Nx2MethodTrace()) {
        LOG_INFO(HW_GPU, "nx2 method sub={} engine={:04X} method={:#x} arg={:#x}",
                 method_call.subchannel, static_cast<u32>(engine), method_call.method,
                 method_call.argument);
    }
    switch (engine) {
    case EngineID::FERMI_TWOD_A:
        dma_pusher.channel_state.payload->fermi_2d.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    case EngineID::MAXWELL_B:
        dma_pusher.channel_state.payload->maxwell_3d.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    case EngineID::KEPLER_COMPUTE_B:
        dma_pusher.channel_state.payload->kepler_compute.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    case EngineID::MAXWELL_DMA_COPY_A:
        dma_pusher.channel_state.payload->maxwell_dma.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    case EngineID::KEPLER_INLINE_TO_MEMORY_B:
        dma_pusher.channel_state.payload->kepler_memory.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    case EngineID::NV01_TIMER:
        dma_pusher.channel_state.payload->nv01_timer.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented engine");
        break;
    }
}

/// Calls a GPU engine multivalue method.
void Puller::CallEngineMultiMethod(DmaPusher& dma_pusher, u32 method, u32 subchannel, const u32* base_start, u32 amount, u32 methods_pending) {
    const EngineID engine = bound_engines[subchannel];
    if (Nx2MethodTrace()) {
        LOG_INFO(HW_GPU, "nx2 multimethod sub={} engine={:04X} method={:#x} amount={} first={:#x}",
                 subchannel, static_cast<u32>(engine), method, amount, base_start[0]);
    }
    switch (engine) {
    case EngineID::FERMI_TWOD_A:
        dma_pusher.channel_state.payload->fermi_2d.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    case EngineID::MAXWELL_B:
        dma_pusher.channel_state.payload->maxwell_3d.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    case EngineID::KEPLER_COMPUTE_B:
        dma_pusher.channel_state.payload->kepler_compute.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    case EngineID::MAXWELL_DMA_COPY_A:
        dma_pusher.channel_state.payload->maxwell_dma.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    case EngineID::KEPLER_INLINE_TO_MEMORY_B:
        dma_pusher.channel_state.payload->kepler_memory.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    case EngineID::NV01_TIMER:
        dma_pusher.channel_state.payload->nv01_timer.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented engine");
        break;
    }
}

/// Calls a GPU method.
void Puller::CallMethod(DmaPusher& dma_pusher, const MethodCall& method_call) {
    LOG_TRACE(HW_GPU, "Processing method {:08X} on subchannel {}", method_call.method, method_call.subchannel);
    ASSERT(method_call.subchannel < bound_engines.size());

    if (ExecuteMethodOnEngine(dma_pusher, method_call.method)) {
        CallEngineMethod(dma_pusher, method_call);
    } else {
        CallPullerMethod(dma_pusher, method_call);
    }
}

/// Calls a GPU multivalue method.
void Puller::CallMultiMethod(DmaPusher& dma_pusher, u32 method, u32 subchannel, const u32* base_start, u32 amount, u32 methods_pending) {
    LOG_TRACE(HW_GPU, "Processing method {:08X} on subchannel {}", method, subchannel);
    ASSERT(subchannel < bound_engines.size());
    if (ExecuteMethodOnEngine(dma_pusher, method)) {
        CallEngineMultiMethod(dma_pusher, method, subchannel, base_start, amount, methods_pending);
    } else {
        for (u32 i = 0; i < amount; i++) {
            CallPullerMethod(dma_pusher, MethodCall{
                method,
                base_start[i],
                subchannel,
                methods_pending - i,
            });
        }
    }
}

/// Determines where the method should be executed.
[[nodiscard]] bool Puller::ExecuteMethodOnEngine(DmaPusher& dma_pusher, u32 method) {
    const auto buffer_method = BufferMethods(method);
    return buffer_method >= BufferMethods::NonPullerMethods;
}

} // namespace Tegra::Engines
