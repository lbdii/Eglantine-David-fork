// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <thread>

#ifdef _MSC_VER
#include <intrin.h>
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "common/nx2_regions.h"
#include "common/windows/cpu_layout.h"
#endif
#include <cstring>
#ifdef __GLIBC__
#include <execinfo.h>
#endif
#include <cstdio>
#include <string>

#include "common/logging.h"
#include "common/settings.h"
#include "common/thread.h"
#include "core/core.h"
#include "video_core/engines/engine_interface.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu_split.h"
#include "common/nx2_front_wait.h"
#include "common/nx2_sched_trace.h"
#include "common/nx2_alloc_stats.h"
#include "video_core/nx2_render_queue.h"
#include "video_core/nx2_render_thread.h"
#include "video_core/nx2_render_thread.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_perf.h"
#include "video_core/nx2_profile.h"
#include "video_core/nx2_sampler.h"
#include "video_core/ring_scout.h"

namespace VideoCommon {

namespace {

void Pause() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#else
    std::this_thread::yield();
#endif
}

[[maybe_unused]] std::atomic<u32> g_back_thread_id{};
[[maybe_unused]] std::atomic<s64> g_back_entry_start{};
// EDEN_NX2_STALL_DUMP=1: the back's ring position, stored after each entry (a plain store), and
// whether it is working; a watchdog logs its stack when it works without progress for 25 ms.
std::atomic<u64> g_back_progress{};
// The ring entry the back runs: a plain store.
std::atomic<const u64*> g_back_entry{};
std::atomic<bool> g_back_busy{};
[[maybe_unused]] std::atomic<s64> g_back_wait_start{};
[[maybe_unused]] std::atomic<s64> g_front_wait_start{};

} // Anonymous namespace

void GpuSplit::CheckOwner(const char* where) {
#ifdef _WIN32
    const DWORD thread = GetCurrentThreadId();
    if (Nx2Render::Mode() == 3) {
        // v200: with the render thread, it alone records while it has work; the back records
        // only with the render thread idle (then it drains first); no other thread records.
        auto& queue = Nx2Render::RenderQueue::Get();
        if (Nx2Render::RenderQueue::OnRenderThread()) {
            return;
        }
        if (thread == g_back_thread_id.load(std::memory_order_relaxed)) {
            if (queue.Idle()) {
                return;
            }
            static std::atomic<u32> back_reports{};
            if (back_reports.fetch_add(1) < 12) {
                void* frames[24];
                const USHORT count = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
                std::string stack;
                for (USHORT i = 0; i < count; ++i) {
                    stack += fmt::format(" {:#x}", reinterpret_cast<u64>(frames[i]) -
                                                       reinterpret_cast<u64>(&GpuSplit::Get));
                }
                LOG_ERROR(HW_GPU, "Render thread owner check: {} on the back with the render "
                                  "thread busy (drained); stack (offsets from GpuSplit::Get):{}",
                          where, stack);
            }
            queue.Drain(0);
            return;
        }
        if (queue.render_busy.load(std::memory_order_acquire)) {
            static std::atomic<u32> other_reports{};
            if (other_reports.fetch_add(1) < 12) {
                void* frames[24];
                const USHORT count = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
                std::string stack;
                for (USHORT i = 0; i < count; ++i) {
                    stack += fmt::format(" {:#x}", reinterpret_cast<u64>(frames[i]) -
                                                       reinterpret_cast<u64>(&GpuSplit::Get));
                }
                LOG_ERROR(HW_GPU, "Render thread owner check: {} on thread {} with the render "
                                  "thread busy; stack (offsets from GpuSplit::Get):{}",
                          where, thread, stack);
            }
        }
        return;
    }
    // Also while the back is idle: its idle hook submits (Scheduler::FlushDeferred).
    if (!instance.back_running.load(std::memory_order_acquire)) {
        return;
    }
    if (thread == g_back_thread_id.load(std::memory_order_relaxed)) {
        return;
    }
    static std::atomic<u32> reports{};
    if (reports.fetch_add(1) >= 12) {
        return;
    }
    std::string stack;
    void* frames[40];
    const USHORT count = RtlCaptureStackBackTrace(1, 40, frames, nullptr);
    for (USHORT i = 0; i < count; ++i) {
        HMODULE module{};
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(frames[i]), &module)) {
            GetModuleFileNameA(module, name, sizeof(name));
        }
        const char* base_name = std::strrchr(name, '\\');
        stack += fmt::format(" {}+{:#x}", base_name ? base_name + 1 : name,
                             reinterpret_cast<uintptr_t>(frames[i]) -
                                 reinterpret_cast<uintptr_t>(module));
    }
    LOG_ERROR(HW_GPU, "GPU split owner check: {} on thread {} while the back runs; stack:{}",
              where, thread, stack);
#else
    // Also while the back is idle: its idle hook submits (Scheduler::FlushDeferred).
    if (on_back_thread || !instance.back_running.load(std::memory_order_acquire)) {
        return;
    }
    static std::atomic<u32> reports{};
    if (reports.fetch_add(1) >= 12) {
        return;
    }
    std::string stack;
#ifdef __GLIBC__
    void* frames[40];
    const int count = backtrace(frames, 40);
    if (char** const symbols = backtrace_symbols(frames, count)) {
        for (int i = 1; i < count; ++i) {
            stack += fmt::format("\n  {}", symbols[i]);
        }
        std::free(symbols);
    }
#endif
    LOG_ERROR(HW_GPU, "GPU split owner check: {} on a thread other than the back; stack:{}", where,
              stack);
#endif
}

GpuSplit GpuSplit::instance;

bool GpuSplit::WritePipeEnabled() {
    static constexpr bool enabled = true;
    return enabled && !Nx2Perf::Verify();
}

bool GpuSplit::AcquireKnownReleaseEnabled() {
    static constexpr bool enabled = true;
    return enabled;
}

bool GpuSplit::PayloadReleaseSynchronous(bool is_fence) {
    if (!is_fence) {
        return !Settings::IsGPULevelHigh();
    }
    return Settings::IsGPUFenceBehaviorDefault()
               ? !Settings::IsGPULevelHigh()
               : !Settings::IsGPUFenceBehaviorBalanced() && !Settings::IsGPUFenceBehaviorAccurate();
}

void GpuSplit::MaybeStart(Core::System& system_) {
    static const char mode = [] {
        const char* value = std::getenv("EDEN_NX2_SPLIT");
        return value != nullptr ? value[0] : '2';
    }();
    VideoCommon::Nx2Sampler::Sampler::MaybeStart();
    const bool wanted = mode == '1' || mode == '2';
    if (!wanted || !Tegra::g_nx2_ampere.load(std::memory_order_relaxed)) {
        return;
    }
    // The front reads command lists straight from guest memory; a read that flushes the caches
    // first (safe DMA, accurate GPU) would touch back-owned state. The settings can change
    // mid-game: hand the engines back to the front (and start again when they allow it).
    const bool safe_reads = Settings::IsDMALevelDefault() ? Settings::IsGPULevelHigh()
                                                          : Settings::IsDMALevelSafe();
    const bool allowed = !safe_reads && !Settings::IsGPULevelHigh() &&
                         Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Vulkan;
    if (active && !allowed) {
        Drain();
        Stop();
        LOG_INFO(HW_GPU, "GPU thread split: stopped, the accuracy settings need the caches on the front");
        return;
    }
    if (active || !allowed) {
        return;
    }
    system = &system_;
    check_owner = std::getenv("EDEN_NX2_SPLIT_CHECK") != nullptr || Nx2Render::Mode() == 3;
    {
        const char* const value = std::getenv("EDEN_NX2_RING_LOG2");
        const size_t log2 = value != nullptr ? std::strtoul(value, nullptr, 10) : 20;
        RingWords = size_t{1} << std::clamp<size_t>(log2, 15, 20);
        RingMask = RingWords - 1;
    }
    ring = std::make_unique<u64[]>(RingWords);
    Common::Nx2Regions::Name(ring.get(), RingWords * sizeof(u64), "front to back ring");
    verify_repeats = Nx2Perf::Verify() && Nx2Perf::On(Nx2Perf::Opt::DrawBeginCoalesce);
    back_thread = std::jthread([this](std::stop_token stop_token) { BackLoop(stop_token); });
    active = true;
    eager_publish = Nx2Perf::On(Nx2Perf::Opt::EagerPublish);
#ifdef ARCHITECTURE_x86_64
    // Front macros run compiled (macro_turing_jit.h) only.
    const char* jit = std::getenv("EDEN_NX2_MME_JIT");
    front_macros = mode == '2' && (jit == nullptr || jit[0] != '0');
#endif
    LOG_INFO(HW_GPU, "GPU thread split: engine methods run on a second thread{}",
             front_macros ? ", macros on the first" : "");
}

void GpuSplit::Stop() {
    if (!back_thread.joinable()) {
        return;
    }
    back_thread.request_stop();
    wake.fetch_add(1, std::memory_order_seq_cst);
    Common::Nx2WaitAddress::NotifyAll(wake);
    back_thread.join();
    active = false;
    // The split is static and outlives the emulation session. The next session's back thread
    // starts reading at 0: with the old positions kept it skipped through the new, empty ring a
    // wrap at a time and never reached the old write position (the next game's first GPU work
    // never ran, it waited on its syncpoint forever), and the engines it held were freed.
    ring.reset();
    write_position = 0;
    last_writer_position = 0;
    last_sync_position = 0;
    last_function_position = 0;
    writes.Reset();
    std::ranges::fill(async_writes, u64{0});
    any_async_write = false;
    async_count = 0;
    cb_words.clear();
    cb_words_lost = 0;
    note_memory = nullptr;
    note_page = ~GPUVAddr{0};
    published_local = 0;
    consumed_cache = 0;
    repeat_end = ~u64{0};
    instance_pair_end = ~u64{0};
    publish_every = PublishEvery;
    front_engine = nullptr;
    back_engine = nullptr;
    front_macros = false;
    published.store(0, std::memory_order_relaxed);
    consumed.store(0, std::memory_order_relaxed);
    back_waiting.store(false, std::memory_order_relaxed);
    back_idle.store(false, std::memory_order_relaxed);
    front_waiting.store(false, std::memory_order_relaxed);
}

u64* GpuSplit::ReserveSlow(size_t words) {
    size_t index = write_position & RingMask;
    if (index + words > RingWords) {
        // Entries never wrap: skip to the start of the ring.
        const size_t rest = RingWords - index;
        WaitForSpace(rest);
        ring[index] = static_cast<u64>(Kind::Wrap);
        write_position += rest;
        index = 0;
    }
    WaitForSpace(words);
    return &ring[index];
}

void GpuSplit::WaitForSpace(size_t words) {
    if (write_position + words - consumed_cache <= RingWords) {
        return;
    }
    Publish();
    Nx2Profile::Scope scope{Nx2Profile::Zone::SplitDrain};
    const u64 target = write_position + words - RingWords;
    for (u32 spins = 0;; ++spins) {
        consumed_cache = consumed.load(std::memory_order_acquire);
        if (consumed_cache >= target) {
            return;
        }
        if (spins < 4096) {
            Pause();
        } else {
            SleepForBack(target);
        }
    }
}

void GpuSplit::Publish() {
    if (published_local == write_position) {
        return;
    }
    published_local = write_position;
    publish_every = std::min<size_t>(publish_every * 2, PublishEvery);
    published.store(write_position, std::memory_order_seq_cst);
    NotifyBack();
}

void GpuSplit::RequestIdleHook() {
    hook_requested.store(true, std::memory_order_seq_cst);
    NotifyBack();
}

void GpuSplit::NotifyBack() {
    if (back_waiting.load(std::memory_order_seq_cst)) {
        wake.fetch_add(1, std::memory_order_seq_cst);
        Common::Nx2WaitAddress::NotifyAll(wake);
    }
}

namespace {
// v250: EDEN_NX2_FRONT_HITCH_MS=<n> logs front waits for the back from n ms (default 30).
std::chrono::milliseconds FrontHitchThreshold() {
    static const auto threshold = std::chrono::milliseconds{[] {
        const char* value = std::getenv("EDEN_NX2_FRONT_HITCH_MS");
        return value != nullptr ? std::strtoll(value, nullptr, 10) : 30LL;
    }()};
    return threshold;
}
} // namespace

void GpuSplit::Drain(DrainSite site) {
    if (!active) {
        return;
    }
    consumed_cache = consumed.load(std::memory_order_acquire);
    if (consumed_cache == write_position && BackQuiet()) {
        return;
    }
    struct HitchTimer {
        DrainSite site;
        std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
        ~HitchTimer() {
            const auto took = std::chrono::steady_clock::now() - begin;
            g_nx2_frame.front_wait_ns.fetch_add(static_cast<u64>(took.count()),
                                                std::memory_order_relaxed);
            if (took > FrontHitchThreshold()) {
                LOG_WARNING(HW_GPU, "Hitch (front): drained {:.1f} ms ({})",
                            std::chrono::duration<double, std::milli>(took).count(),
                            drain_site_names[static_cast<size_t>(site)]);
            }
        }
    } hitch_timer{site};
    Publish();
    hook_requested.store(true, std::memory_order_release);
    Nx2Profile::Scope scope{Nx2Profile::Zone::SplitDrain};
    const u64 start = Nx2Profile::Enabled() ? Nx2Profile::Now() : 0;
    // Everything consumed is not enough: the back submits deferred work (Scheduler::DeferFlush)
    // from its idle hook afterwards, and the caller may use the scheduler once this returns.
    bool hook_asked = false;
    for (u32 spins = 0;; ++spins) {
        consumed_cache = consumed.load(std::memory_order_acquire);
        if (consumed_cache == write_position) {
            if (BackQuiet()) {
                publish_every = 8;
                Nx2Profile::AddDrain(site, start);
                return;
            }
            if (!hook_asked) {
                RequestIdleHook();
                hook_asked = true;
            }
            if (consumed_cache == write_position && !hook_requested.load(std::memory_order_relaxed)) {
                hook_requested.store(true, std::memory_order_release);
            }
            if (spins < 16384) {
                Pause();
            } else {
                SleepForBack(write_position, true);
            }
            continue;
        }
        Backoff(spins, write_position);
    }
}

void GpuSplit::WaitForPending(DrainSite site) {
    static constexpr bool ordered = true;
    if (!active) {
        return;
    }
    if (ordered) {
        WaitFor(write_position, site);
    } else {
        Drain(site);
    }
}

bool GpuSplit::WaitForWriters() {
    return WaitFor(std::min(last_writer_position, write_position), DrainSite::ListWriters);
}

bool GpuSplit::WaitForSync() {
    return WaitFor(std::min(last_sync_position, write_position), DrainSite::ListSync);
}

bool GpuSplit::WaitFor(u64 target, DrainSite site) {
    consumed_cache = consumed.load(std::memory_order_acquire);
    if (consumed_cache >= target) {
        return false;
    }
    struct HitchTimer {
        DrainSite site;
        std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
        ~HitchTimer() {
            Common::Nx2SchedTrace::NoteGpu(Common::Nx2SchedTrace::Gpu::FrontWaited);
            const auto took = std::chrono::steady_clock::now() - begin;
            g_nx2_frame.front_wait_ns.fetch_add(static_cast<u64>(took.count()),
                                                std::memory_order_relaxed);
            if (took > FrontHitchThreshold()) {
                LOG_WARNING(HW_GPU, "Hitch (front): waited {:.1f} ms for the back ({})",
                            std::chrono::duration<double, std::milli>(took).count(),
                            drain_site_names[static_cast<size_t>(site)]);
            }
        }
    } hitch_timer{site};
    Common::Nx2SchedTrace::NoteGpu(Common::Nx2SchedTrace::Gpu::FrontWait, static_cast<u64>(site));
    wait_target.store(target, std::memory_order_seq_cst);
    Publish();
    const u64 start = Nx2Profile::Enabled() ? Nx2Profile::Now() : 0;
    Common::g_nx2_front_wait_start_ns.store(
        std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
#ifdef _WIN32
    g_front_wait_start.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                             std::memory_order_relaxed);
#endif
    for (u32 spins = 0;; ++spins) {
        consumed_cache = consumed.load(std::memory_order_acquire);
        if (consumed_cache >= target) {
            Common::g_nx2_front_wait_start_ns.store(0, std::memory_order_relaxed);
#ifdef _WIN32
            g_front_wait_start.store(0, std::memory_order_relaxed);
#endif
            wait_target.store(~u64{0}, std::memory_order_relaxed);
            Nx2Profile::AddDrain(site, start);
            return true;
        }
        Backoff(spins, target);
    }
}

void GpuSplit::Backoff(u32 spins, u64 target) {
    if (spins < 16384) {
        Pause();
        return;
    }
    SleepForBack(target);
}

void GpuSplit::SleepForBack(u64 target, bool wait_for_idle) {
    if (!Nx2Perf::On(Nx2Perf::Opt::FrontSleep) || !back_running.load(std::memory_order_acquire)) {
        std::this_thread::yield();
        return;
    }
    // The back checks front_waiting after publishing progress or going quiet. Recheck after
    // registering and taking the wake snapshot so progress before or during registration counts.
    front_waiting.store(true, std::memory_order_seq_cst);
    const u32 seen = front_wake.load(std::memory_order_seq_cst);
    if (back_running.load(std::memory_order_seq_cst) &&
        (consumed.load(std::memory_order_seq_cst) < target ||
         (wait_for_idle && !back_quiet.load(std::memory_order_seq_cst)))) {
        Common::Nx2WaitAddress::Wait(front_wake, seen);
    }
    front_waiting.store(false, std::memory_order_relaxed);
}

void GpuSplit::SwitchEngine(Tegra::Engines::EngineInterface* engine) {
    front_engine = engine;
    u64* const entry = Reserve(2);
    entry[0] = static_cast<u64>(Kind::Engine);
    entry[1] = reinterpret_cast<u64>(engine);
    Commit(2, Effect::None);
}

void GpuSplit::MultiMethod(Tegra::Engines::EngineInterface* engine, u32 method, const u32* words,
                           u32 amount, u32 methods_pending, const GPUVAddr* segment,
                           Effect effect) {
    SelectEngine(engine);
    // Long runs (constant buffer and inline uploads) go in pieces, as when a method's data
    // continues in the next GPFIFO entry.
    while (amount > 0) {
        const u32 piece = std::min(amount, MaxMultiWords);
        const size_t head = segment != nullptr ? 3 : 2;
        const size_t size = head + (piece + 1) / 2;
        u64* const entry = Reserve(size);
        entry[0] = static_cast<u64>(Kind::Multi) | (segment != nullptr ? HasSegment : 0) |
                   (u64{method & 0xffff} << 8) | (u64{piece} << 32);
        entry[1] = methods_pending;
        if (segment != nullptr) {
            entry[2] = *segment;
        }
        entry[size - 1] = 0;
        std::memcpy(entry + head, words, size_t{piece} * sizeof(u32));
        Commit(size, effect);
        words += piece;
        amount -= piece;
        methods_pending -= piece;
    }
}

void GpuSplit::DeferFunction(std::function<void()>&& func) {
    auto* const heap = new std::function<void()>(std::move(func));
    Defer([heap] {
        (*heap)();
        delete heap;
    });
    last_function_position = write_position;
}

bool GpuSplit::NoteWrite(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size,
                         WriteKind kind) {
    if (size == 0 || !Nx2Perf::On(Nx2Perf::Opt::MacroReadEarly)) {
        return false;
    }
    // While a queued function may still change the GPU mappings, the back may translate the
    // address differently. Sparse pages are written through their own backing.
    const bool sparse = address < Tegra::g_nx2_sparse_high.load(std::memory_order_relaxed) &&
                        Tegra::g_nx2_sparse_low.load(std::memory_order_relaxed) < address + size;
    if (last_function_position > consumed_cache || sparse) {
        writes.Entry(Effect::Unknown, write_position);
        writes.unknown_tag = {nullptr, sparse ? 0xfffffdU : 0xfffffeU, 0};
        return false;
    }
    constexpr GPUVAddr page_mask = ~GPUVAddr{0xfff};
    for (GPUVAddr page = address & page_mask; page < address + size; page += 0x1000) {
        if (&memory != note_memory || page != note_page || note_function != last_function_position) {
            const std::optional<DAddr> device = memory.GpuToCpuAddress(page);
            if (!device) {
                note_memory = nullptr;
                // v130 (Nx2Perf unmapped_writes): a write to a page with no mapping lands
                // nowhere, so it is no unknown write for the acquires after it to wait for
                // (Ocarina of Time: ~1000 a second, a fifth of the GPU thread's time waiting).
                // Mappings a queued function may change are handled above.
                if (Nx2Perf::On(Nx2Perf::Opt::UnmappedWrites)) {
                    continue;
                }
                writes.Entry(Effect::Unknown, write_position);
                writes.unknown_tag = {nullptr, 0xfffffcU, 0};
                return false;
            }
            note_memory = &memory;
            note_page = page;
            note_device = *device & page_mask;
            note_function = last_function_position;
        }
        if (kind == WriteKind::Other && size <= 16) {
            // v315: a semaphore release or a report: its own bytes. The driver keeps several
            // semaphores side by side: with the whole page, the release of one held back the
            // acquires of all the others until the back ran it.
            const u64 begin = address > page ? address - page : 0;
            const u64 end = (std::min)(address + size - page, GPUVAddr{0x1000});
            writes.Write(note_device + begin, note_device + end, write_position, kind, true);
            continue;
        }
        writes.Write(note_device, note_device + 0x1000, write_position, kind);
    }
    return true;
}

void GpuSplit::NoteRelease(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size,
                            u32 value, bool synchronous) {
    const bool noted = NoteWrite(memory, address, size, WriteKind::Other);
    if (const auto device = memory.GpuToCpuAddress(address)) {
        Common::Nx2SchedTrace::NoteGpu(Common::Nx2SchedTrace::Gpu::Release, *device,
                                       u64{value} | (size << 32) | (u64{synchronous} << 63));
        if (AcquireKnownReleaseEnabled() && synchronous && noted && (address & 3) == 0) {
            writes.Release(*device, write_position, value);
            if (size >= sizeof(u64)) {
                writes.Release(*device + sizeof(u32), write_position, 0);
            }
        } else {
            NoteAsyncWrite(*device, size);
        }
    }
}

void GpuSplit::NoteMaxRelease(const Tegra::MemoryManager& memory, GPUVAddr address,
                              u32 value) {
    const bool noted = NoteWrite(memory, address, sizeof(u32), WriteKind::Other);
    if (const auto device = memory.GpuToCpuAddress(address)) {
        if (AcquireKnownReleaseEnabled() && noted && (address & 3) == 0) {
            writes.Release(*device, write_position, value, true);
        }
        NoteAsyncWrite(*device, sizeof(u32));
    }
}

void GpuSplit::NoteConstBufferWrite(const Tegra::MemoryManager& memory, GPUVAddr address,
                                    const u32* words, u32 count, u32 stored) {
    const bool noted =
        NoteWrite(memory, address, u64{count} * sizeof(u32), WriteKind::ConstantBuffer);
    // Not noted by range: an unknown write, which early reads wait for anyway.
    if (!noted || stored == 0 || !Nx2Perf::On(Nx2Perf::Opt::MacroReadCbOverlay)) {
        return;
    }
    if ((address & 3) != 0 || cb_words.size() + stored > MaxConstBufferWords) {
        cb_words_lost = write_position;
        return;
    }
    // NoteWrite translated these pages with no queued function pending: as the back will.
    constexpr GPUVAddr page_mask = ~GPUVAddr{0xfff};
    GPUVAddr page = ~GPUVAddr{0};
    u64 device_page = 0;
    for (u32 i = 0; i < stored; ++i) {
        const GPUVAddr word_address = address + u64{i} * sizeof(u32);
        if ((word_address & page_mask) != page) {
            page = word_address & page_mask;
            if (&memory == note_memory && page == note_page) {
                device_page = note_device;
            } else if (const std::optional<DAddr> device = memory.GpuToCpuAddress(page)) {
                device_page = *device & page_mask;
            } else {
                cb_words_lost = write_position;
                return;
            }
        }
        cb_words.push_back({device_page + (word_address & 0xfff), write_position, words[i]});
    }
}

void GpuSplit::OverlayConstBufferWords(u64 consumed_position, u64 begin, u64 size,
                                       u8* out) const {
    const u64 end = begin + size;
    for (const ConstBufferWord& word : cb_words) {
        if (word.position <= consumed_position) {
            continue;
        }
        const u64 low = (std::max)(word.device, begin);
        const u64 high = (std::min)(word.device + sizeof(u32), end);
        if (low < high) {
            std::memcpy(out + (low - begin),
                        reinterpret_cast<const u8*>(&word.value) + (low - word.device),
                        high - low);
        }
    }
}

u64 GpuSplit::SettleWrites() {
    WaitFor((std::min)(last_function_position, write_position), DrainSite::Map);
    return RetireWrites();
}

u64 GpuSplit::RetireWrites() {
    consumed_cache = consumed.load(std::memory_order_acquire);
    writes.Retire(consumed_cache);
    while (!cb_words.empty() && cb_words.front().position <= consumed_cache) {
        cb_words.pop_front();
    }
    return consumed_cache;
}

void GpuSplit::ExecuteRepeated(u64 head) {
    // Only Maxwell3D's draw.begin is sent with a count (Maxwell3D::FrontWrite), without a
    // segment. Every path below would consume the sink and call it, once per entry.
    using Tegra::Engines::Maxwell3D;
    auto* const maxwell3d = static_cast<Maxwell3D*>(back_engine);
    Nx2Profile::Scope method_scope{Nx2Profile::Zone::Method};
    maxwell3d->ConsumeSink(*system);
    maxwell3d->CallMethod(*system, static_cast<u32>((head >> 8) & 0xffff),
                          static_cast<u32>(head >> 32), (head & IsLast) != 0);
    maxwell3d->draw_manager.AddInstances(*maxwell3d,
                                         static_cast<u32>((head & RepeatMask) >> 24));
}

void GpuSplit::VerifyRepeat(u64 head) {
    const u64 word = head & ~Repeatable;
    if ((head & Repeatable) != 0) {
        ++verify_mergeable;
        if (verify_previous != word) {
            static std::atomic<u64> differences{};
            const u64 count = differences.fetch_add(1, std::memory_order_relaxed) + 1;
            ++verify_mismatches;
            if (count <= 64) {
                LOG_ERROR(HW_GPU,
                          "Nx2Perf draw_begin_coalesce: mergeable entry {:#x} after {:#x}, not "
                          "the same draw.begin ({} so far)",
                          head, verify_previous, count);
            }
        }
        if ((verify_mergeable & 1023) == 0) {
            const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now().time_since_epoch())
                                                 .count());
            if (verify_report_ns == 0) {
                verify_report_ns = now;
            } else if (now - verify_report_ns >= 1'000'000'000) {
                const double seconds = static_cast<double>(now - verify_report_ns) / 1e9;
                LOG_INFO(HW_GPU,
                         "Nx2Perf draw_begin_coalesce: {:.0f} mergeable draw.begin entries/s, {} "
                         "not after the same one",
                         static_cast<double>(verify_mergeable) / seconds, verify_mismatches);
                verify_report_ns = now;
                verify_mergeable = 0;
                verify_mismatches = 0;
            }
        }
    }
    verify_previous = word;
}

GpuSplit::Kind GpuSplit::MethodKind(const Tegra::Engines::EngineInterface* engine, u32 method,
                                    bool has_segment) {
    static constexpr bool tag_state = true;
    static constexpr bool tag_maxwell = true;
    using Tegra::Engines::Maxwell3D;
    if (tag_state && engine->fast_maxwell3d && !has_segment && method < Maxwell3D::Regs::NUM_REGS &&
        !engine->execution_mask[method] && !Nx2Perf::Verify()) {
        return Kind::StateMethod;
    }
    if (tag_maxwell && engine->fast_maxwell3d && !has_segment &&
        method < Maxwell3D::Regs::NUM_REGS && engine->execution_mask[method] &&
        !Nx2Perf::Verify()) {
        return Kind::MaxwellMethod;
    }
    return Kind::Method;
}

void GpuSplit::StateMethodRun(Tegra::Engines::EngineInterface* engine, u32 method,
                              const u32* arguments, u32 count, Effect effect) {
    if (count == 0) {
        return;
    }
    DEBUG_ASSERT(count <= 64);
    if (count < 4 || !WritePipeEnabled() ||
        MethodKind(engine, method, false) != Kind::StateMethod) {
        for (u32 i = 0; i < count; ++i) {
            Method(engine, method + i, arguments[i], true, nullptr, effect);
        }
        return;
    }
    VideoCore::TargetAhead::NoteRegisters(method, arguments, count);
    SelectEngine(engine);
    const size_t words = 1 + (count + 1) / 2;
    u64* const entry = Reserve(words);
    entry[0] = static_cast<u64>(Kind::StateBlock) | (u64{method} << 8) | (u64{count} << 32);
    entry[words - 1] = 0;
    std::memcpy(entry + 1, arguments, size_t{count} * sizeof(u32));
    Commit(words, effect);
}

Nx2EntryHistogram g_nx2_entry_hist;

size_t GpuSplit::Execute(const u64* entry, size_t words) {
    if (verify_repeats) [[unlikely]] {
        VerifyRepeat(entry[0]);
    }
    const size_t size = ExecuteImpl(entry, words);
    if (g_nx2_entry_hist.on.load(std::memory_order_relaxed)) [[unlikely]] {
        const u64 head = entry[0];
        const u32 kind = static_cast<u32>(head & 0xf);
        auto& h = g_nx2_entry_hist;
        h.kind_entries[kind & 7].fetch_add(1, std::memory_order_relaxed);
        h.kind_words[kind & 7].fetch_add(size, std::memory_order_relaxed);
        if (kind == static_cast<u32>(Kind::Call)) {
            const u64 fn = entry[1];
            const size_t slot = (fn >> 4) % Nx2EntryHistogram::CallSlots;
            h.call_fn[slot].store(fn, std::memory_order_relaxed);
            h.call_count[slot].fetch_add(1, std::memory_order_relaxed);
        } else if (kind >= 2) {
            const u32 method = static_cast<u32>((head >> 8) & 0xffff) & 0xfff;
            h.method_count[method].fetch_add(1, std::memory_order_relaxed);
            // Runs: count the methods consumed in this entry too.
            if (kind == static_cast<u32>(Kind::StateMethod) || kind == static_cast<u32>(Kind::Method) ||
                kind == static_cast<u32>(Kind::MaxwellMethod)) {
                for (size_t i = 1; i < size && i < words; ++i) {
                    const u32 m = static_cast<u32>((entry[i] >> 8) & 0xffff) & 0xfff;
                    h.method_count[m].fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    return size;
}

YUZU_NO_INLINE size_t GpuSplit::ExecuteImpl(const u64* entry, size_t words) {
    const u64 head = entry[0];
    switch (static_cast<Kind>(head & 0xf)) {
    case Kind::Wrap:
        return 0;
    case Kind::Engine:
        back_engine = reinterpret_cast<Tegra::Engines::EngineInterface*>(entry[1]);
        return 2;
    case Kind::StateBlock: {
        const u32 method = static_cast<u32>((head >> 8) & 0xffff);
        const u32 count = static_cast<u32>(head >> 32);
        auto* const maxwell3d = static_cast<Tegra::Engines::Maxwell3D*>(back_engine);
        maxwell3d->ConsumeSink(*system);
        maxwell3d->CallStateMethodBlock(method, reinterpret_cast<const u32*>(entry + 1), count);
        return 1 + (count + 1) / 2;
    }
    case Kind::StateMethod: {
        auto* const maxwell3d = static_cast<Tegra::Engines::Maxwell3D*>(back_engine);
        maxwell3d->ConsumeSink(*system);
        return maxwell3d->CallStateMethodRun(entry, words, true);
    }
    case Kind::Method: {
        if ((head & RepeatMask) != 0) [[unlikely]] {
            ExecuteRepeated(head);
            return 1;
        }
        const u32 method = static_cast<u32>((head >> 8) & 0xffff);
        const u32 argument = static_cast<u32>(head >> 32);
        auto* const engine = back_engine;
        if (engine->native_compute &&
            method == KEPLER_COMPUTE_REG_INDEX(data_upload) &&
            (head & (HasSegment | RepeatMask)) == 0 && (head & IsLast) != 0) {
            static constexpr bool batch_inline = true;
            if (batch_inline) {
                auto* const compute = static_cast<Tegra::Engines::KeplerCompute*>(engine);
                compute->ConsumeSink(*system);
                // Consecutive data words of one linear transfer, with no intervening observer.
                size_t count = 1;
                while (count < 64 && count < words &&
                       static_cast<u32>(entry[count]) == static_cast<u32>(head) &&
                       compute->CanBatchInlineData(count + 1)) {
                    ++count;
                }
                if (count > 1) {
                    Nx2Profile::Scope method_scope{Nx2Profile::Zone::Method};
                    for (size_t i = 0; i < count; ++i) {
                        compute->CallMethod(*system, method, static_cast<u32>(entry[i] >> 32),
                                            i + 1 == count);
                    }
                    return count;
                }
            }
        }
        if (!engine->fast_maxwell3d) {
            if ((head & Direct) != 0) {
                static const bool method_fast = [] {
                    const char* value = std::getenv("EDEN_NX2_METHOD_FAST");
                    return value == nullptr || value[0] != '0';
                }();
                Nx2Profile::Scope method_scope{Nx2Profile::Zone::Method};
                if (!engine->method_sink.empty()) {
                    engine->ConsumeSink(*system);
                }
                if (method_fast && !engine->execution_mask[method]) {
                    engine->CallStateMethod(*system, method, argument);
                } else {
                    engine->CallMethod(*system, method, argument, true);
                }
            } else if (!engine->execution_mask[method]) {
                engine->method_sink.emplace_back(method, argument);
            } else {
                Nx2Profile::Scope method_scope{Nx2Profile::Zone::Method};
                engine->ConsumeSink(*system);
                if ((head & HasSegment) != 0) {
                    engine->current_dma_segment = entry[1];
                }
                engine->CallMethod(*system, method, argument, (head & IsLast) != 0);
            }
            return (head & HasSegment) != 0 ? 2 : 1;
        }
        [[fallthrough]];
    }
    case Kind::MaxwellMethod: {
        const u32 method = static_cast<u32>((head >> 8) & 0xffff);
        const u32 argument = static_cast<u32>(head >> 32);
        auto* const engine = back_engine;
        // Nx2Perf: as below without the profile zones (off with fast_maxwell3d) and the
        // virtual call.
        using Tegra::Engines::Maxwell3D;
        auto* const maxwell3d = static_cast<Maxwell3D*>(engine);
        constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
        if (method - cb_data < 16 && (head & HasSegment) == 0 &&
            Nx2Perf::On(Nx2Perf::Opt::CbBatch)) {
            // Single constant buffer words in a row (macros write them one by one) go up in
            // one write. They are executable: each entry would only consume the sink first.
            u32 count = 1;
            while (count < Maxwell3D::MaxConstBufferBatch && count < words) {
                const u64 next = entry[count];
                const u32 next_method = static_cast<u32>((next >> 8) & 0xffff);
                if ((static_cast<Kind>(next & 0xf) != Kind::Method &&
                     static_cast<Kind>(next & 0xf) != Kind::MaxwellMethod) ||
                    (next & HasSegment) != 0 || next_method - cb_data >= 16) {
                    break;
                }
                ++count;
            }
            maxwell3d->ConsumeSink(*system);
            if (count == 1) {
                maxwell3d->CallMethod(*system, method, argument, true);
            } else {
                maxwell3d->ReplayConstBufferWords(*system, std::span{entry, count});
            }
            return count;
        }
        if (!maxwell3d->execution_mask[method] && (head & HasSegment) == 0 &&
            method < Maxwell3D::Regs::NUM_REGS && !Nx2Perf::Verify()) {
            if (!maxwell3d->method_sink.empty()) [[unlikely]] {
                maxwell3d->ConsumeSink(*system);
            }
            return maxwell3d->CallStateMethodRun(entry, words);
        }
        if ((head & Direct) != 0) {
            maxwell3d->ConsumeSink(*system);
            maxwell3d->CallMethod(*system, method, argument, true);
        } else if (!maxwell3d->execution_mask[method]) {
            maxwell3d->method_sink.emplace_back(method, argument);
        } else {
            maxwell3d->ConsumeSink(*system);
            if ((head & HasSegment) != 0) {
                maxwell3d->current_dma_segment = entry[1];
            }
            maxwell3d->CallMethod(*system, method, argument, (head & IsLast) != 0);
        }
        return (head & HasSegment) != 0 ? 2 : 1;
    }
    case Kind::Multi: {
        const u32 method = static_cast<u32>((head >> 8) & 0xffff);
        const u32 amount = static_cast<u32>(head >> 32);
        const size_t data = (head & HasSegment) != 0 ? 3 : 2;
        auto* const engine = back_engine;
        Nx2Profile::Scope method_scope{Nx2Profile::Zone::Method};
        engine->ConsumeSink(*system);
        if ((head & HasSegment) != 0) {
            engine->current_dma_segment = entry[2];
        }
        engine->CallMultiMethod(*system, method, reinterpret_cast<const u32*>(entry + data),
                                amount, static_cast<u32>(entry[1]));
        return data + (amount + 1) / 2;
    }
    case Kind::Call: {
        const size_t payload = static_cast<size_t>((head >> 8) & 0xffffff);
        const auto thunk = reinterpret_cast<void (*)(const u64*)>(entry[1]);
        if (Nx2Render::Mode() == 3) [[unlikely]] {
            const u64 thunk_class = (head >> 32) & 3;
            if (thunk_class == ThunkRender) {
                std::vector<u64> words(entry + 2, entry + 2 + payload);
                Nx2Render::RenderQueue::Get().Post([thunk, words = std::move(words)] {
                    Nx2Render::RenderQueue::Get().current_job.store("render thunk",
                                                                    std::memory_order_relaxed);
                    thunk(words.data());
                });
                return 2 + payload;
            }
            if (thunk_class == ThunkDrain) {
                Nx2Render::RenderQueue::Get().Drain(1);
            }
        }
        thunk(entry + 2);
        return 2 + payload;
    }
    }
    return 1;
}

void GpuSplit::PublishConsumed(u64 position) {
    if (Nx2Render::Mode() == 3) {
        // v181: the front's waits mean "its effects happened": the render thread runs them.
        Nx2Render::RenderQueue::Get().Post([this, position] {
            Nx2Render::RenderQueue::Get().current_job.store("publish consumed",
                                                            std::memory_order_relaxed);
            consumed.store(position, std::memory_order_seq_cst);
            NotifyFront();
        });
        return;
    }
    consumed.store(position, std::memory_order_seq_cst);
    NotifyFront();
}

void GpuSplit::RunIdleHook() {
    if (Nx2Render::Queueing()) {
        // v202: the hook submits the Vulkan scheduler. Only run it when the render
        // thread is idle with nothing queued; otherwise the render thread is busy and
        // will flush on its own, so skip (posting it flooded the queue: 6 fps).
        auto& q = Nx2Render::RenderQueue::Get();
        if (!q.Idle()) {
            return;
        }
    }
    Nx2Profile::Scope scope{Nx2Profile::Zone::BackIdleHook};
    idle_hook(idle_argument);
}

void GpuSplit::BackLoop(std::stop_token stop_token) {
    using Tegra::Engines::Maxwell3D;
    Common::SetCurrentThreadName("GPUBack");
    Common::Nx2Alloc::TrackThisThread("GPUBack");
    on_back_thread = true;
    back_running.store(true, std::memory_order_release);
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
    Common::SetCurrentThreadToPerformanceCores();
    system->RegisterHostThread();
#ifdef _WIN32
    g_back_thread_id.store(GetCurrentThreadId(), std::memory_order_relaxed);
    static const bool stall_dump = [] {
        const char* value = std::getenv("EDEN_NX2_STALL_DUMP");
        return value != nullptr && value[0] == '1';
    }();
    if (stall_dump) {
        static std::jthread stall_watchdog([](std::stop_token stop) {
            u64 last_progress = ~u64{0};
            int stalled_ms = 0;
            bool reported = false;
            int dumps = 0;
            int others_dumps = 0;
            // Not during boot and loading (the first 90 s used all the dumps up before).
            const auto started = std::chrono::steady_clock::now();
            while (!stop.stop_requested() && dumps < 200) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                const u64 progress = g_back_progress.load(std::memory_order_relaxed);
                const bool busy = g_back_busy.load(std::memory_order_relaxed);
                if (!busy || progress != last_progress) {
                    if (reported) {
                        LOG_WARNING(HW_GPU, "Back stall ended after {} ms in one entry",
                                    stalled_ms);
                    }
                    last_progress = progress;
                    stalled_ms = 0;
                    reported = false;
                    continue;
                }
                stalled_ms += 2;
                // v123: 10 ms (the wall-jump hitch had no single 25 ms entry), only the back's
                // own stack (suspending every thread froze the game), others only past 60 ms.
                if (stalled_ms >= 10 && !reported &&
                    std::chrono::steady_clock::now() - started > std::chrono::seconds(60)) {
                    reported = true;
                    ++dumps;
                    // Stalled in it: the entry is still in the ring.
                    const u64* const entry = g_back_entry.load(std::memory_order_relaxed);
                    const u64 head = entry != nullptr ? entry[0] : 0;
                    const u64 fn = static_cast<Kind>(head & 0xf) == Kind::Call ? entry[1] : 0;
                    const u64 base = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
                    LOG_WARNING(HW_GPU,
                                "Back stalled in entry: kind {} method {:#x}, call offset {:#x}",
                                static_cast<u32>(head & 0xf), (head >> 8) & 0xffff,
                                fn >= base ? fn - base : fn);
                    Common::Windows::LogThreadStack(
                        g_back_thread_id.load(std::memory_order_relaxed),
                        "back stalled 10 ms in one entry");
                }
                if (stalled_ms == 60 && others_dumps < 8) {
                    ++others_dumps;
                    Common::Windows::LogOtherThreadStacks("while the back is stalled 60 ms");
                }
            }
        });
    }
#endif
    static constexpr bool direct_loop = true;
    static constexpr bool short_spin = true;
    // EDEN_NX2_BACK_SPIN: pauses before the back sleeps (default 256). With the back on its own
    // core (EDEN_NX2_CPU_LAYOUT), a longer spin spares the front most wake-up system calls.
    const u32 spin_limit = [] {
        const char* value = std::getenv("EDEN_NX2_BACK_SPIN");
        return value != nullptr ? static_cast<u32>(std::strtoul(value, nullptr, 10))
                                : (short_spin ? 256U : 8192U);
    }();
    const u64* const ring_data = ring.get();
    const char* const stats_env = std::getenv("EDEN_NX2_REPLAY_STATS");
    const bool collect_stats = stats_env != nullptr && stats_env[0] == '1';
    struct ReplayStats {
        u64 entries{};
        u64 words{};
        u64 state_runs{};
        u64 state_words{};
        u64 state_blocks{};
        u64 state_block_methods{};
        u64 cb_runs{};
        u64 cb_words{};
        std::array<u64, Maxwell3D::Regs::NUM_REGS> methods{};

        void Record(u64 head, size_t size, bool maxwell) {
            const auto kind = static_cast<Kind>(head & 0xf);
            ++entries;
            words += size;
            if (kind == Kind::StateMethod) {
                ++state_runs;
                state_words += size;
            } else if (kind == Kind::StateBlock) {
                ++state_blocks;
                state_block_methods += head >> 32;
            } else if (maxwell && (kind == Kind::MaxwellMethod || kind == Kind::Method)) {
                const u32 method = static_cast<u32>((head >> 8) & 0xffff);
                constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
                if (method - cb_data < 16 && (head & HasSegment) == 0) {
                    ++cb_runs;
                    cb_words += size;
                }
                if (method < methods.size()) {
                    ++methods[method];
                }
            }
        }

        void Report() {
            std::string top;
            for (size_t i = 0; i < 10; ++i) {
                const auto it = std::ranges::max_element(methods);
                if (*it == 0) {
                    break;
                }
                top += fmt::format(" {:#x}={}", it - methods.begin(), *it);
                *it = 0;
            }
            LOG_INFO(HW_GPU,
                     "nx2 replay: {} entries, {} ring words; {} state runs/{} words, "
                     "{} state blocks/{} methods, {} constant-buffer runs/{} words; "
                     "most replayed Maxwell methods:{}",
                     entries, words, state_runs, state_words, state_blocks, state_block_methods,
                     cb_runs, cb_words, top);
            *this = {};
        }
    } stats;
    auto next_report = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    u32 report_batches = 0;
    u64 read_position = 0;
    static_assert(static_cast<u64>(Kind::StateBlock) == RingScout::StateBlock &&
                  static_cast<u64>(Kind::Method) == RingScout::Method &&
                  static_cast<u64>(Kind::Call) == RingScout::Call);
    const RingScout::Format ScoutFormat{.mask = RingMask, .has_segment = HasSegment};
    RingScout scout;
    // EDEN_NX2_RING_SCOUT=1: prefetches ahead of the draws. Off: 4.24 us a draw with them, 4.12
    // without (market, 40 s each). EDEN_NX2_HITCH=1 times each entry.
    static const bool use_scout = [] {
        const char* value = std::getenv("EDEN_NX2_RING_SCOUT");
        return value != nullptr && value[0] == '1';
    }();
    const bool fast_run = [&] {
        const char* value = std::getenv("EDEN_NX2_HITCH");
        return (value == nullptr || value[0] != '1') && !collect_stats;
    }();
#ifdef _WIN32
    // Black box: the front has waited 150 ms for the back, which is stuck in something (seen once
    // for 12 s, with the whole desktop frozen): log what every thread does, again after 1 s and
    // 4 s. At most 12 times. Off since v485 (EDEN_NX2_BLACK_BOX=1): walking the stack of a thread
    // stopped in game code ended the emulator while Pokemon Legends: Z-A started.
    static const bool black_box = [] {
        const char* value = std::getenv("EDEN_NX2_BLACK_BOX");
        return value != nullptr && value[0] == '1';
    }();
    if (black_box) {
        static std::jthread watcher([](std::stop_token stop) {
            constexpr std::array<s64, 3> Steps{150, 1000, 4000};
            s64 seen = 0;
            size_t step = 0;
            int dumps = 0;
            while (!stop.stop_requested() && dumps < 12) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                const s64 start = g_front_wait_start.load(std::memory_order_relaxed);
                if (start != seen) {
                    seen = start;
                    step = 0;
                }
                if (start == 0 || step == Steps.size()) {
                    continue;
                }
                const s64 waited =
                    (std::chrono::steady_clock::now().time_since_epoch().count() - start) / 1'000'000;
                if (waited >= Steps[step]) {
                    LOG_WARNING(HW_GPU, "Black box: front waiting {} ms for the back", waited);
                    Common::Windows::LogOtherThreadStacks("black box");
                    ++step;
                    ++dumps;
                }
            }
        });
    }
#endif
    while (!stop_token.stop_requested()) {
        Nx2Profile::Report("GPU back thread");
        u64 available = published.load(std::memory_order_acquire);
        if (available == read_position) {
            Nx2Profile::Scope scope{Nx2Profile::Zone::SplitWait};
#ifdef _WIN32
            // EDEN_NX2_IDLE_DUMP=1: the back starved for 40 ms (a spike frame where neither GPU
            // thread works): log what the front, the emulated cores and the Vulkan threads do.
            static const bool idle_dump = [] {
                const char* value = std::getenv("EDEN_NX2_IDLE_DUMP");
                return value != nullptr && value[0] == '1';
            }();
            if (idle_dump) [[unlikely]] {
                g_back_wait_start.store(
                    std::chrono::steady_clock::now().time_since_epoch().count(),
                    std::memory_order_relaxed);
                static std::jthread idle_watchdog([](std::stop_token stop) {
                    // v123b: 25 ms (the recurring 35-40 ms hitches are the back starving: the
                    // front or the game was late), after the first 60 s, and the end logged.
                    s64 reported = 0;
                    int dumps = 0;
                    const auto started = std::chrono::steady_clock::now();
                    while (!stop.stop_requested() && dumps < 40) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                        const s64 start = g_back_wait_start.load(std::memory_order_relaxed);
                        const s64 now =
                            std::chrono::steady_clock::now().time_since_epoch().count();
                        if (reported != 0 && start != reported) {
                            LOG_WARNING(HW_GPU, "Back starve ended after {} ms",
                                        (now - reported) / 1'000'000);
                            reported = 0;
                        }
                        // v251: the front waited 12 ms for the back (spike frames at the
                        // market): what the back is doing.
                        static s64 front_reported = 0;
                        const s64 front_start = g_front_wait_start.load(std::memory_order_relaxed);
                        static const auto dump_after = std::chrono::seconds{[] {
                            const char* value = std::getenv("EDEN_NX2_IDLE_DUMP_AFTER");
                            return value != nullptr ? std::strtoll(value, nullptr, 10) : 60LL;
                        }()};
                        if (front_start != 0 && front_start != front_reported &&
                            now - front_start > 12'000'000 &&
                            std::chrono::steady_clock::now() - started > dump_after) {
                            front_reported = front_start;
                            ++dumps;
                            LOG_WARNING(HW_GPU, "Front waited 12 ms for the back: stacks follow");
                            Common::Windows::LogOtherThreadStacks("front waits");
                        }
                        if (start != 0 && start != reported && reported == 0 &&
                            now - start > 25'000'000 &&
                            std::chrono::steady_clock::now() - started >
                                std::chrono::seconds(60)) {
                            reported = start;
                            ++dumps;
                            LOG_WARNING(HW_GPU, "Back starved for 25 ms: stacks follow");
                            Common::Windows::LogOtherThreadStacks("back starved");
                        }
                    }
                });
            }
#endif
            g_back_busy.store(false, std::memory_order_relaxed);
            struct WaitClock {
                std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
                WaitClock() {
                    Common::Nx2SchedTrace::NoteGpu(Common::Nx2SchedTrace::Gpu::BackIdle);
                    Common::g_nx2_back_wait_start_ns.store(begin.time_since_epoch().count(),
                                                           std::memory_order_relaxed);
                }
                ~WaitClock() {
                    Common::Nx2SchedTrace::NoteGpu(Common::Nx2SchedTrace::Gpu::BackBusy);
                    Common::g_nx2_back_wait_start_ns.store(0, std::memory_order_relaxed);
                    g_back_busy.store(true, std::memory_order_relaxed);
#ifdef _WIN32
                    g_back_wait_start.store(0, std::memory_order_relaxed);
#endif
                    // Only the back adds: a plain add, not a locked one.
                    const auto add = [](std::atomic<u64>& value, u64 amount) {
                        value.store(value.load(std::memory_order_relaxed) + amount,
                                    std::memory_order_relaxed);
                    };
                    const u64 took =
                        static_cast<u64>((std::chrono::steady_clock::now() - begin).count());
                    add(g_nx2_frame.back_wait_ns, took);
                    const size_t bucket = took < 20'000 ? 0 : took < 100'000 ? 1 : took < 1'000'000 ? 2 : 3;
                    add(g_nx2_frame.gap_count[bucket], 1);
                    add(g_nx2_frame.gap_ns[bucket], took);
                }
            } wait_clock;
            back_idle.store(true, std::memory_order_relaxed);
            // The front usually sends more within microseconds: spin briefly before sleeping.
            for (u32 spins = 0; spins < spin_limit && available == read_position &&
                                !hook_requested.load(std::memory_order_relaxed);
                 ++spins) {
                Pause();
                available = published.load(std::memory_order_acquire);
            }
            if (available == read_position) {
                const bool requested = hook_requested.exchange(false, std::memory_order_seq_cst);
                // The front may already see everything consumed: Drain() waits for back_quiet
                // too, so the deferred submit can't overlap whatever the front does next.
                if (requested || !back_quiet.load(std::memory_order_relaxed)) {
                    if (idle_hook != nullptr) {
                        RunIdleHook();
                    }
                    back_quiet.store(true, std::memory_order_seq_cst);
                    NotifyFront();
                }
                available = published.load(std::memory_order_acquire);
            }
            if (available == read_position) {
                // Publish and RequestIdleHook bump `wake` when they see back_waiting.
                // Read it before checking both work sources to avoid losing a notification.
                back_waiting.store(true, std::memory_order_seq_cst);
                for (;;) {
                    const u32 seen = wake.load(std::memory_order_seq_cst);
                    available = published.load(std::memory_order_seq_cst);
                    if (available != read_position ||
                        hook_requested.load(std::memory_order_seq_cst) ||
                        stop_token.stop_requested()) {
                        break;
                    }
                    Common::Nx2WaitAddress::Wait(wake, seen);
                }
                back_waiting.store(false, std::memory_order_seq_cst);
                back_idle.store(false, std::memory_order_relaxed);
                continue;
            }
            back_idle.store(false, std::memory_order_relaxed);
        }
        u64 last_store = read_position;
        // Before any entry runs, so a front that sees these entries consumed also sees this.
        back_quiet.store(false, std::memory_order_seq_cst);
        const bool plain_replay = direct_loop && !verify_repeats;
        u64 batch_entries = 0;
        scout.due = 0;
        while (read_position != available) {
            if (plain_replay && fast_run && !Nx2Profile::Enabled()) [[likely]] {
                // v311: entry after entry, with only what each one needs, until the ring space has
                // to be handed back or the front asks for something.
                const u64 run_end = (std::min)(available, last_store + 4096);
                do {
                    const size_t index = read_position & RingMask;
                    const u64* const entry = ring_data + index;
                    g_back_entry.store(entry, std::memory_order_relaxed);
                    if (read_position >= scout.due) {
                        const auto* const engine = back_engine;
                        if (use_scout && engine != nullptr && engine->fast_maxwell3d) {
                            scout.Advance(ring_data, ScoutFormat, read_position, available,
                                          *static_cast<const Tegra::Engines::Maxwell3D*>(engine));
                        }
                    }
                    const size_t size = ExecuteImpl(
                        entry, std::min<u64>(available - read_position, RingWords - index));
                    read_position += size != 0 ? size : RingWords - index;
                    g_back_progress.store(read_position, std::memory_order_relaxed);
                    ++batch_entries;
                } while (read_position < run_end &&
                         !hook_requested.load(std::memory_order_relaxed) &&
                         read_position < wait_target.load(std::memory_order_relaxed));
                if (hook_requested.load(std::memory_order_relaxed) &&
                    idle_hook != nullptr) [[unlikely]] {
                    hook_requested.store(false, std::memory_order_seq_cst);
                    RunIdleHook();
                }
                if (read_position != available &&
                    (read_position - last_store >= 4096 ||
                     read_position >= wait_target.load(std::memory_order_relaxed))) {
                    if (idle_hook != nullptr &&
                        read_position >= wait_target.load(std::memory_order_relaxed)) {
                        RunIdleHook();
                    }
                    PublishConsumed(read_position);
                    last_store = read_position;
                }
                continue;
            }
            ++batch_entries;
            const size_t index = read_position & RingMask;
            const u64 head = collect_stats ? ring_data[index] : 0;
            const auto kind = static_cast<Kind>(head & 0xf);
            const bool maxwell = collect_stats &&
                                 (kind == Kind::MaxwellMethod || kind == Kind::Method) &&
                                 back_engine != nullptr && back_engine->fast_maxwell3d;
            size_t size;
            static const bool hitch_log = [] {
                const char* value = std::getenv("EDEN_NX2_HITCH");
                return value != nullptr && value[0] == '1';
            }();
            if (hitch_log) [[unlikely]] {
                const u64 entry_head = ring_data[index];
                const auto hitch_begin = std::chrono::steady_clock::now();
#ifdef _WIN32
                g_back_entry_start.store(hitch_begin.time_since_epoch().count() + 1,
                                         std::memory_order_relaxed);
                static std::jthread watchdog([](std::stop_token stop) {
                    s64 reported = 0;
                    while (!stop.stop_requested()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(3));
                        const s64 start = g_back_entry_start.load(std::memory_order_relaxed);
                        const s64 now =
                            std::chrono::steady_clock::now().time_since_epoch().count();
                        if (start != 0 && start != reported &&
                            now - start > 25'000'000) { // 25 ms into one entry
                            reported = start;
                            Common::Windows::LogThreadStack(
                                g_back_thread_id.load(std::memory_order_relaxed),
                                "back entry over 25 ms");
                            static int dumps = 0;
                            if (dumps++ < 40) {
                                Common::Windows::LogOtherThreadStacks("while the back waits");
                            }
                        }
                    }
                });
#endif
                size = ExecuteImpl(ring_data + index,
                                   std::min<u64>(available - read_position, RingWords - index));
#ifdef _WIN32
                g_back_entry_start.store(0, std::memory_order_relaxed);
#endif
                const auto took = std::chrono::steady_clock::now() - hitch_begin;
                if (took > std::chrono::milliseconds(8)) {
                    const auto entry_kind = static_cast<Kind>(entry_head & 0xf);
                    const u64 fn = entry_kind == Kind::Call ? ring_data[index + 1] : 0;
                    LOG_WARNING(HW_GPU,
                                "Hitch (back): {:.1f} ms in one entry: kind {} method {:#x} "
                                "call {:#x} (base {:#x})",
                                std::chrono::duration<double, std::milli>(took).count(),
                                static_cast<u32>(entry_kind), (entry_head >> 8) & 0xffff,
                                fn, reinterpret_cast<u64>(&GpuSplit::Get));
                }
            } else if (plain_replay && !Nx2Profile::Enabled()) {
                g_back_entry.store(ring_data + index, std::memory_order_relaxed);
                size = ExecuteImpl(ring_data + index,
                                   std::min<u64>(available - read_position, RingWords - index));
            } else {
                Nx2Profile::Scope replay_scope{Nx2Profile::Zone::BackReplay};
                size = Execute(&ring[index],
                               std::min<u64>(available - read_position, RingWords - index));
            }
            if (collect_stats) [[unlikely]] {
                stats.Record(head, size, maxwell);
            }
            read_position += size != 0 ? size : RingWords - index;
            g_back_progress.store(read_position, std::memory_order_relaxed);
            if (hook_requested.load(std::memory_order_relaxed) &&
                idle_hook != nullptr) [[unlikely]] {
                hook_requested.store(false, std::memory_order_seq_cst);
                RunIdleHook();
            }
            // Hand ring space back now and then while working through a long batch, and at once
            // when the front waits for this position (WaitForWriters).
            if ((read_position - last_store >= 4096 ||
                 read_position >= wait_target.load(std::memory_order_relaxed)) &&
                read_position != available) {
                if (idle_hook != nullptr &&
                    read_position >= wait_target.load(std::memory_order_relaxed)) {
                    RunIdleHook();
                }
                PublishConsumed(read_position);
                last_store = read_position;
            }
        }
        g_nx2_frame.back_entries.fetch_add(batch_entries, std::memory_order_relaxed);
        const bool flush_for_front =
            read_position >= wait_target.load(std::memory_order_acquire) ||
            hook_requested.load(std::memory_order_acquire);
        if (idle_hook != nullptr && flush_for_front) {
            hook_requested.store(false, std::memory_order_seq_cst);
            RunIdleHook();
        }
        PublishConsumed(read_position);
        if (Nx2Render::Mode() == 3) {
            Nx2Render::RenderQueue::Get().Flush();
        }
        if (collect_stats && (++report_batches & 0xff) == 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= next_report) {
                stats.Report();
                next_report = now + std::chrono::seconds{10};
            }
        }
    }
    back_running.store(false, std::memory_order_seq_cst);
    front_wake.fetch_add(1, std::memory_order_seq_cst);
    Common::Nx2WaitAddress::NotifyAll(front_wake);
}

} // namespace VideoCommon

namespace VideoCommon {
void GpuSplit::RegisterRenderThread() {
    if (instance.system != nullptr) {
        instance.system->RegisterHostThread();
    }
}
} // namespace VideoCommon

namespace VideoCommon::Nx2Render {
void RenderThread::Start() {
    if (started.load(std::memory_order_acquire)) {
        return;
    }
    started.store(true, std::memory_order_release);
    thread = std::jthread([this](std::stop_token stop) { Loop(stop); });
}

void RenderThread::Loop(std::stop_token stop) {
    Common::SetCurrentThreadName("GPURender");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
    GpuSplit::MarkRenderThreadAsBack();
    GpuSplit::RegisterRenderThread();
    LOG_INFO(HW_GPU, "Render thread started (EDEN_NX2_RENDER_THREAD={}): the back's draws run "
                     "here",
             Mode());
    u64 handled = 0;
    while (!stop.stop_requested()) {
        u64 now = posted.load(std::memory_order_acquire);
        for (u32 spins = 0; now == handled && spins < 4096; ++spins) {
            Pause();
            now = posted.load(std::memory_order_acquire);
        }
        if (now == handled) {
            posted.wait(handled, std::memory_order_acquire);
            continue;
        }
        const Job fn = job.load(std::memory_order_acquire);
        fn(job_arg);
        ++handled;
        done.store(handled, std::memory_order_release);
        done.notify_one();
    }
}
} // namespace VideoCommon::Nx2Render

#ifdef EDEN_PGO_GEN
extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_reset_counters(void);
extern "C" void __llvm_profile_set_filename(const char*);
#endif
namespace VideoCommon {
int Nx2PgoControl(bool reset) {
#ifdef EDEN_PGO_GEN
    if (reset) {
        __llvm_profile_reset_counters();
        return 1;
    }
    // A name of its own each time, without %m: a profile already there would be merged into the
    // live counters. Nothing else writes them (a periodic writer spoiled the profile of v306).
    static int written = 0;
    const std::string name = fmt::format("eglantine-pgo-{}.profraw", ++written);
    __llvm_profile_set_filename(name.c_str());
    return __llvm_profile_write_file() == 0 ? 1 : -1;
#else
    (void)reset;
    return 0;
#endif
}
} // namespace VideoCommon
