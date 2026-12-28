// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
#include <immintrin.h>
#include <x86intrin.h>
#endif
#include "common/nx2_fast_titles.h"
#include "common/nx2_live.h"
#include <chrono>
#include <cstdlib>
#include <array>
#include <string>
#include <vector>
#include <algorithm>
#include <unordered_map>
#include <mutex>
#include <thread>

#include "common/scope_exit.h"
#include "common/game_ids.h"
#include "common/settings.h"
#include "common/cpu_features.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_hardware_timer.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/svc.h"
#include "core/memory.h"
#include "core/arm/arm_interface.h"
#include "core/hle/kernel/k_scheduler.h"

namespace Kernel::Svc {
namespace {

constexpr bool IsValidVirtualCoreId(int32_t core_id) {
    return (0 <= core_id && core_id < static_cast<int32_t>(Core::Hardware::NUM_CPU_CORES));
}

// Switch 2 hardware has eight cores. Six are emulated (the most an application is given), so
// fold any id past them back onto the low cores, both in core ids and in affinity masks.
constexpr int32_t FoldExtraCoreId(int32_t core_id) {
    constexpr auto num_cores = static_cast<int32_t>(Core::Hardware::NUM_CPU_CORES);
    return core_id >= num_cores && core_id < 2 * num_cores ? core_id - num_cores : core_id;
}

constexpr u64 FoldExtraCoreMask(u64 mask) {
    constexpr u64 low = (1ULL << Core::Hardware::NUM_CPU_CORES) - 1;
    return (mask & low) | ((mask >> Core::Hardware::NUM_CPU_CORES) & low);
}

} // Anonymous namespace

/// Creates a new thread
Result CreateThread(Core::System& system, Handle* out_handle, u64 entry_point, u64 arg,
                    u64 stack_bottom, s32 priority, s32 core_id) {
    LOG_DEBUG(Kernel_SVC,
              "called entry_point={:#08x}, arg={:#08x}, stack_bottom={:#08x}, "
              "priority={:#08x}, core_id={:#08x}",
              entry_point, arg, stack_bottom, priority, core_id);

    // Adjust core id, if it's the default magic.
    auto& kernel = system.Kernel();
    auto& process = GetCurrentProcess(kernel);
    if (core_id == IdealCoreUseProcessValue) {
        core_id = process.GetIdealCoreId();
    }
    core_id = FoldExtraCoreId(core_id);

    // Validate arguments.
    R_UNLESS(IsValidVirtualCoreId(core_id), ResultInvalidCoreId);
    R_UNLESS(((1ull << core_id) & process.GetCoreMask()) != 0, ResultInvalidCoreId);

    R_UNLESS(HighestThreadPriority <= priority && priority <= LowestThreadPriority,
             ResultInvalidPriority);
    R_UNLESS(process.CheckThreadPriority(priority), ResultInvalidPriority);

    // Reserve a new thread from the process resource limit (waiting up to 100ms).
    KScopedResourceReservation thread_reservation(system.Kernel(), std::addressof(process),
                                                  LimitableResource::ThreadCountMax, 1,
                                                  kernel.HardwareTimer().GetTick() + 100000000);
    R_UNLESS(thread_reservation.Succeeded(), ResultLimitReached);

    // Create the thread.
    KThread* thread = KThread::Create(kernel);
    R_UNLESS(thread != nullptr, ResultOutOfResource)
    SCOPE_EXIT {
        thread->Close(system.Kernel());
    };

    // Initialize the thread.
    {
        KScopedLightLock lk{process.GetStateLock()};
        R_TRY(KThread::InitializeUserThread(system, thread, entry_point, arg, stack_bottom,
                                            priority, core_id, std::addressof(process)));
    }

    // Commit the thread reservation.
    thread_reservation.Commit();

    // Clone the current fpu status to the new thread.
    thread->CloneFpuStatus(system.Kernel());

    // Register the new thread.
    KThread::Register(kernel, thread);

    // Add the thread to the handle table.
    R_TRY(process.GetHandleTable().Add(system.Kernel(), out_handle, thread));

    // Pass the thread handle to the thread local region.
    process.GetMemory().Write32(GetInteger(thread->GetTlsAddress()) + 0x110, *out_handle);

    R_SUCCEED();
}

/// Starts the thread for the provided handle
Result StartThread(Core::System& system, Handle thread_handle) {
    LOG_DEBUG(Kernel_SVC, "called thread={:#08x}", thread_handle);

    // Get the thread from its handle.
    KScopedAutoObject thread = GetCurrentProcess(system.Kernel()).GetHandleTable().GetObject<KThread>(system.Kernel(), thread_handle);
    R_UNLESS(thread.IsNotNull(), ResultInvalidHandle);

    // Try to start the thread.
    R_TRY(thread->Run(system.Kernel()));

    // On hardware a started thread that can run begins within microseconds. An emulated core takes
    // longer (wake-up, JIT), so let the thread reach its first SVC before the caller carries on.
    // Mario Tennis Fever's boot stub reuses the stack arguments it gave its threads right after
    // starting them.
    auto& kernel = system.Kernel();
    const s32 core = thread->GetActiveCore();
    if (core == GetCurrentCoreId(kernel) || !kernel.IsMulticore()) {
        // Sleeping lets this core run the new thread; in single-core mode the idle core passes
        // control to the next one.
        for (int i = 0; i < 10 && !thread->HasEnteredKernel() && !thread->IsTerminationRequested();
             ++i) {
            const s64 timeout = kernel.HardwareTimer().GetTick() + 100'000 + 2;
            static_cast<void>(GetCurrentThread(kernel).Sleep(kernel, timeout));
        }
    } else if (core >= 0 && core < static_cast<s32>(Core::Hardware::NUM_CPU_CORES)) {
        const KThread* const running = kernel.Scheduler(core).GetSchedulerCurrentThread();
        const bool preempts = running == nullptr || running == thread.GetPointerUnsafe() ||
                              running == kernel.Scheduler(core).GetIdleThread() ||
                              thread->GetPriority() < running->GetPriority();
        if (preempts) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
            while (!thread->HasEnteredKernel() && !thread->IsTerminationRequested() &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
            }
        }
    }

    R_SUCCEED();
}

/// Called when a thread exits
void ExitThread(Core::System& system) {
    auto* const current_thread = GetCurrentThreadPointer(system.Kernel());
    system.GlobalSchedulerContext().RemoveThread(current_thread);
    current_thread->Exit(system.Kernel());
}

/// Sleep the current thread
namespace {
// EDEN_NX2_SLEEP_STATS=1 (Mario Kart World stutter): what svcSleepThread asks for, how long
// positive sleeps really take, and where the calls come from (sampled return addresses, with
// the code before the hottest ones).
struct SleepStats {
    std::mutex mutex;
    std::array<u64, 8> count{};
    std::array<double, 8> actual_us{};
    std::unordered_map<u64, u64> callers;
    struct Long {
        u64 count{};
        double requested_us{};
        double real_us{};
        u64 lr{};
    };
    std::unordered_map<u64, Long> long_sleeps; // by guest thread id
    u64 calls{};
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    static size_t Bucket(s64 ns) {
        if (ns == 0) return 0;
        if (ns == -1) return 1;
        if (ns == -2) return 2;
        if (ns < 0) return 3;
        if (ns <= 10'000) return 4;
        if (ns <= 100'000) return 5;
        if (ns <= 1'000'000) return 6;
        return 7;
    }
    void Log(Core::System& system) {
        static constexpr std::array<const char*, 8> names{
            "yield(0)", "yield(-1)", "yield(-2)", "yield(other)", "<=10us", "<=100us",
            "<=1ms", ">1ms"};
        std::string text;
        for (size_t i = 0; i < count.size(); ++i) {
            if (count[i] == 0) continue;
            text += fmt::format(" | {} x{}", names[i], count[i]);
            if (i >= 4) {
                text += fmt::format(" (real {:.0f} us avg)", actual_us[i] / count[i]);
            }
        }
        std::vector<std::pair<u64, u64>> top(callers.begin(), callers.end());
        std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.second > b.second; });
        std::string where;
        auto& memory = GetCurrentProcess(system.Kernel()).GetMemory();
        for (size_t i = 0; i < top.size() && i < 6; ++i) {
            where += fmt::format(" {:#x} x{}", top[i].first, top[i].second);
        }
        std::string longs;
        for (const auto& [id, l] : long_sleeps) {
            longs += fmt::format(" thread {} x{} asked {:.0f} us got {:.0f} us (lr {:#x})", id,
                                 l.count, l.requested_us / l.count, l.real_us / l.count, l.lr);
        }
        LOG_INFO(Kernel_SVC, "Sleep stats (10 s):{} || callers (sampled):{} || sleeps over 1 ms:{}",
                 text, where, longs);
        long_sleeps.clear();
        static std::unordered_map<u64, bool> dumped;
        for (size_t i = 0; i < top.size() && i < 3; ++i) {
            const u64 lr = top[i].first;
            if (dumped[lr]) continue;
            dumped[lr] = true;
            std::string code;
            for (u64 a = lr - 0x100; a < lr + 0x40; a += 4) {
                if (!memory.IsValidVirtualAddress(a)) break;
                code += fmt::format(" {:08x}", memory.Read32(a));
            }
            LOG_INFO(Kernel_SVC, "Sleep caller {:#x} code from {:#x}:{}", lr, lr - 0x100, code);
        }
        count = {};
        actual_us = {};
        callers.clear();
    }
};
SleepStats g_sleep_stats;
bool SleepStatsEnabled() {
    static const bool enabled = std::getenv("EDEN_NX2_SLEEP_STATS") != nullptr;
    return enabled;
}
void NoteSleep(Core::System& system, s64 ns, double actual_us) {
    auto& kernel = system.Kernel();
    u64 lr = 0;
    const bool sample = (g_sleep_stats.calls++ & 31) == 0;
    if (sample) {
        Svc::ThreadContext ctx{};
        if (auto* arm = GetCurrentProcess(kernel).GetArmInterface(GetCurrentCoreId(kernel))) {
            arm->GetContext(ctx);
            lr = ctx.lr;
        }
    }
    std::scoped_lock lock{g_sleep_stats.mutex};
    const size_t b = SleepStats::Bucket(ns);
    ++g_sleep_stats.count[b];
    g_sleep_stats.actual_us[b] += actual_us;
    if (sample && lr != 0) {
        ++g_sleep_stats.callers[lr];
    }
    if (b == 7 || b == 6) {
        auto& l = g_sleep_stats.long_sleeps[GetCurrentThread(kernel).GetThreadId()];
        ++l.count;
        l.requested_us += static_cast<double>(ns) / 1000.0;
        l.real_us += actual_us;
        if (l.lr == 0) {
            Svc::ThreadContext ctx{};
            if (auto* arm = GetCurrentProcess(kernel).GetArmInterface(GetCurrentCoreId(kernel))) {
                arm->GetContext(ctx);
                l.lr = ctx.lr;
            }
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - g_sleep_stats.last >= std::chrono::seconds(10)) {
        g_sleep_stats.last = now;
        g_sleep_stats.Log(system);
    }
}
} // namespace

static void SleepThreadImpl(Core::System& system, s64 ns) {
    auto& kernel = system.Kernel();
    const auto yield_type = static_cast<Svc::YieldType>(ns);

    LOG_TRACE(Kernel_SVC, "called nanoseconds={}", ns);

    // When the input tick is positive, sleep.
    if (ns > 0) {
        // Convert the timeout from nanoseconds to ticks.
        // NOTE: Nintendo does not use this conversion logic in WaitSynchronization...
        s64 timeout;

        const s64 offset_tick(ns);
        if (offset_tick > 0) {
            timeout = kernel.HardwareTimer().GetTick() + offset_tick + 2;
            if (timeout <= 0) {
                timeout = (std::numeric_limits<s64>::max)();
            }
        } else {
            timeout = (std::numeric_limits<s64>::max)();
        }

        // Sleep.
        // NOTE: Nintendo does not check the result of this sleep.
        static_cast<void>(GetCurrentThread(kernel).Sleep(kernel, timeout));
    } else if (yield_type == Svc::YieldType::WithoutCoreMigration) {
        KScheduler::YieldWithoutCoreMigration(kernel);
    } else if (yield_type == Svc::YieldType::WithCoreMigration) {
        KScheduler::YieldWithCoreMigration(kernel);
    } else if (yield_type == Svc::YieldType::ToAnyThread) {
        KScheduler::YieldToAnyThread(kernel);
    } else {
        // Nintendo does nothing at all if an otherwise invalid value is passed.
    }
}

// EDEN_NX2_YIELD_COALESCE=<n> (Mario Kart World): its idle job workers yield ~500,000 times a
// second while they poll for work. Each yield took the kernel's one scheduler lock, shared by
// every core, and often kicked the other cores out of guest code: the workers that had work
// waited behind it. A yield within 50 us of the same thread's previous one is only a short host
// pause, except every n-th, which runs the real yield (other threads still get the core).
#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
__attribute__((target("waitpkg"))) static void YieldTpause(u64 ticks) {
    // C0.1 (control 1) until the TSC deadline; the OS may cut it shorter.
    _tpause(1, __rdtsc() + ticks);
}
// v410: the same on AMD: nothing writes the line it watches, the timer ends the wait.
__attribute__((target("mwaitx"))) static void YieldMwaitx(u64 ticks) {
    alignas(64) static thread_local u64 line = 0;
    const u32 hint = Common::Nx2Live::Get(Common::Nx2Live::TestC, 1) != 0 ? 0xf0 : 0; // C0, or C1
    _mm_monitorx(&line, 0, 0);
    _mm_mwaitx(2, hint, static_cast<u32>(ticks));
}
#endif

bool CoalesceYield(Core::System& system, s64 ns) {
    static const u32 every = [] {
        const char* value = std::getenv("EDEN_NX2_YIELD_COALESCE");
        return value != nullptr ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 0U;
    }();
    if (every <= 1 || ns > 0 || ns < -2 ||
        !Common::Nx2Fast::ForTitle(Common::Nx2Fast::Yield)) {
        return false;
    }
    KThread& thread = GetCurrentThread(system.Kernel());
    if (thread.nx2_yield_real) {
        // Decided in the JIT's SVC callback (DynarmicCallbacks64::CallSVC): run it.
        thread.nx2_yield_real = false;
        return false;
    }
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    const bool recent = now - thread.nx2_last_yield_ns < 50'000;
    thread.nx2_last_yield_ns = now;
    if (!recent || ++thread.nx2_yield_skips >= every) {
        thread.nx2_yield_skips = 0;
        thread.nx2_yield_real = true; // the SVC that follows runs the real yield
        return false;
    }
#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
    // v165: a guest thread yielding in a loop waits for another thread's work (OoT: 10-28k
    // yields in a 50-120 ms frame while one worker ran a long job). TPAUSE for a few
    // microseconds instead of 16 PAUSEs: the waiting core goes idle (C0.1) and the other
    // hardware thread of the physical core, often that busy worker, gets the whole core.
    // EDEN_NX2_YIELD_PAUSE_US: the pause (default 8 us; 0 = the PAUSE loop).
    static const u64 pause_ticks = [] {
        const char* value = std::getenv("EDEN_NX2_YIELD_PAUSE_US");
        const u64 us = value != nullptr ? std::strtoull(value, nullptr, 10) : 8ULL;
        return Common::g_cpu_caps.waitpkg || Common::g_cpu_caps.monitorx
                   ? us * Common::g_wall_clock.NsToTicks(std::chrono::microseconds{1})
                   : 0ULL;
    }();
    if (pause_ticks != 0 && (Common::g_cpu_caps.waitpkg ||
                             Common::Nx2Live::Get(Common::Nx2Live::TestD, 1) != 0)) {
        Common::g_cpu_caps.waitpkg ? YieldTpause(pause_ticks) : YieldMwaitx(pause_ticks);
        return true;
    }
#endif
    for (int i = 0; i < 16; ++i) {
#if defined(_MSC_VER) || defined(__x86_64__) || defined(_M_X64)
        __builtin_ia32_pause();
#endif
    }
    return true;
}

// v233 (Ocarina of Time): its job workers poll for work with svcSleepThread of ~20 us between
// scans (~10,000 sleeps a second, 25 us each): a job posted to an idle worker waits for the end
// of that sleep. EDEN_NX2_OOT_SHORT_SLEEP_US=<n>: sleeps of at most 100 us last at most n us
// (0 = a yield to threads of the same priority instead).
static s64 Nx2ShortenSleep(s64 ns) {
    static const long long limit_setting = [] {
        const char* value = std::getenv("EDEN_NX2_OOT_SHORT_SLEEP_US");
        return value != nullptr && value[0] != 0 ? std::strtoll(value, nullptr, 10) : -1LL;
    }();
    const s64 limit_us = Common::Nx2Live::Get(Common::Nx2Live::ShortSleepUs, limit_setting);
    // The presentation thread asks "has the GPU finished this frame?" and sleeps a whole
    // millisecond between two questions.
    static const long long poll_setting = [] {
        const char* value = std::getenv("EDEN_NX2_OOT_POLL_SLEEP_US");
        return value != nullptr && value[0] != 0 ? std::strtoll(value, nullptr, 10) : -1LL;
    }();
    if (ns == 1'000'000) {
        const s64 poll_us = Common::Nx2Live::Get(Common::Nx2Live::PollSleepUs, poll_setting);
        return poll_us >= 0 &&
                       Settings::GetCurrentProgramID() == Common::GameIds::OcarinaOfTimeProgramId
                   ? (std::min)(ns, poll_us * 1000)
                   : ns;
    }
    if (limit_us < 0 || ns <= 0 || ns > 100'000 ||
        Settings::GetCurrentProgramID() != Common::GameIds::OcarinaOfTimeProgramId) {
        return ns;
    }
    return (std::min)(ns, static_cast<s64>(limit_us) * 1000);
}

void SleepThread(Core::System& system, s64 ns) {
    ns = Nx2ShortenSleep(ns);
    if (CoalesceYield(system, ns)) {
        return;
    }
    GetCurrentThread(system.Kernel()).nx2_yield_real = false;
    if (!SleepStatsEnabled()) [[likely]] {
        SleepThreadImpl(system, ns);
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    SleepThreadImpl(system, ns);
    NoteSleep(system, ns,
              std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start)
                  .count());
}

/// Gets the thread context
Result GetThreadContext3(Core::System& system, u64 out_context, Handle thread_handle) {
    LOG_DEBUG(Kernel_SVC, "called, out_context={:#08x}, thread_handle={:#x}", out_context, thread_handle);

    // Get the thread from its handle.
    KScopedAutoObject thread = GetCurrentProcess(system.Kernel()).GetHandleTable().GetObject<KThread>(system.Kernel(), thread_handle);
    R_UNLESS(thread.IsNotNull(), ResultInvalidHandle);

    // Require the handle be to a non-current thread in the current process.
    R_UNLESS(thread->GetOwnerProcess() == GetCurrentProcessPointer(system.Kernel()), ResultInvalidHandle);
    R_UNLESS(thread.GetPointerUnsafe() != GetCurrentThreadPointer(system.Kernel()), ResultBusy);

    // Get the thread context.
    Svc::ThreadContext context{};
    R_TRY(thread->GetThreadContext3(system.Kernel(), std::addressof(context)));

    // Copy the thread context to user space.
    R_UNLESS(
        GetCurrentMemory(system.Kernel()).WriteBlock(out_context, std::addressof(context), sizeof(context)),
        ResultInvalidPointer);

    R_SUCCEED();
}

/// Gets the priority for the specified thread
Result GetThreadPriority(Core::System& system, s32* out_priority, Handle handle) {
    LOG_TRACE(Kernel_SVC, "called");

    // Get the thread from its handle.
    KScopedAutoObject thread = GetCurrentProcess(system.Kernel()).GetHandleTable().GetObject<KThread>(system.Kernel(), handle);
    R_UNLESS(thread.IsNotNull(), ResultInvalidHandle);

    // Get the thread's priority.
    *out_priority = thread->GetPriority();
    R_SUCCEED();
}

/// Sets the priority for the specified thread
Result SetThreadPriority(Core::System& system, Handle thread_handle, s32 priority) {
    // Get the current process.
    KProcess& process = GetCurrentProcess(system.Kernel());

    // Validate the priority.
    R_UNLESS(HighestThreadPriority <= priority && priority <= LowestThreadPriority,
             ResultInvalidPriority);
    R_UNLESS(process.CheckThreadPriority(priority), ResultInvalidPriority);

    // Get the thread from its handle.
    KScopedAutoObject thread = process.GetHandleTable().GetObject<KThread>(system.Kernel(), thread_handle);
    R_UNLESS(thread.IsNotNull(), ResultInvalidHandle);

    // Set the thread priority.
    thread->SetBasePriority(system.Kernel(), priority);
    R_SUCCEED();
}

Result GetThreadList(Core::System& system, s32* out_num_threads, u64 out_thread_ids,
                     s32 out_thread_ids_size, Handle debug_handle) {
    // TODO: Handle this case when debug events are supported.
    UNIMPLEMENTED_IF(debug_handle != InvalidHandle);

    LOG_DEBUG(Kernel_SVC, "called. out_thread_ids={:#016x}, out_thread_ids_size={}",
              out_thread_ids, out_thread_ids_size);

    // If the size is negative or larger than INT32_MAX / sizeof(u64)
    if ((out_thread_ids_size & 0xF0000000) != 0) {
        LOG_ERROR(Kernel_SVC, "Supplied size outside [0, 0x0FFFFFFF] range. size={}",
                  out_thread_ids_size);
        R_THROW(ResultOutOfRange);
    }

    auto* const current_process = GetCurrentProcessPointer(system.Kernel());
    const auto total_copy_size = out_thread_ids_size * sizeof(u64);

    if (out_thread_ids_size > 0 &&
        !current_process->GetPageTable().Contains(out_thread_ids, total_copy_size)) {
        LOG_ERROR(Kernel_SVC, "Address range outside address space. begin={:#016x}, end={:#016x}",
                  out_thread_ids, out_thread_ids + total_copy_size);
        R_THROW(ResultInvalidCurrentMemory);
    }

    auto& memory = GetCurrentMemory(system.Kernel());
    const auto& thread_list = current_process->GetThreadList();
    const auto num_threads = thread_list.size();
    const auto copy_amount = (std::min)(static_cast<std::size_t>(out_thread_ids_size), num_threads);

    auto list_iter = thread_list.cbegin();
    for (std::size_t i = 0; i < copy_amount; ++i, ++list_iter) {
        memory.Write64(out_thread_ids, list_iter->GetThreadId());
        out_thread_ids += sizeof(u64);
    }

    *out_num_threads = static_cast<u32>(num_threads);
    R_SUCCEED();
}

Result GetThreadCoreMask(Core::System& system, s32* out_core_id, u64* out_affinity_mask,
                         Handle thread_handle) {
    LOG_TRACE(Kernel_SVC, "called, handle={:#08x}", thread_handle);

    // Get the thread from its handle.
    KScopedAutoObject thread = GetCurrentProcess(system.Kernel()).GetHandleTable().GetObject<KThread>(system.Kernel(), thread_handle);
    R_UNLESS(thread.IsNotNull(), ResultInvalidHandle);

    // Get the core mask.
    R_RETURN(thread->GetCoreMask(system.Kernel(), out_core_id, out_affinity_mask));
}

Result SetThreadCoreMask(Core::System& system, Handle thread_handle, s32 core_id,
                         u64 affinity_mask) {
    // Determine the core id/affinity mask.
    if (core_id == IdealCoreUseProcessValue) {
        core_id = GetCurrentProcess(system.Kernel()).GetIdealCoreId();
        affinity_mask = (1ULL << core_id);
    } else {
        // Validate the affinity mask.
        const u64 process_core_mask = GetCurrentProcess(system.Kernel()).GetCoreMask();
        R_UNLESS((affinity_mask | process_core_mask) == process_core_mask, ResultInvalidCoreId);
        R_UNLESS(affinity_mask != 0, ResultInvalidCombination);

        // Validated against the real mask above; fold to the emulated cores from here on.
        affinity_mask = FoldExtraCoreMask(affinity_mask);
        core_id = FoldExtraCoreId(core_id);

        // Validate the core id.
        if (IsValidVirtualCoreId(core_id)) {
            R_UNLESS(((1ULL << core_id) & affinity_mask) != 0, ResultInvalidCombination);
        } else {
            R_UNLESS(core_id == IdealCoreNoUpdate || core_id == IdealCoreDontCare,
                     ResultInvalidCoreId);
        }
    }

    // Get the thread from its handle.
    KScopedAutoObject thread =
        GetCurrentProcess(system.Kernel()).GetHandleTable().GetObject<KThread>(system.Kernel(), thread_handle);
    R_UNLESS(thread.IsNotNull(), ResultInvalidHandle);

    // Set the core mask.
    R_RETURN(thread->SetCoreMask(system.Kernel(), core_id, affinity_mask));
}

/// Get the ID for the specified thread.
Result GetThreadId(Core::System& system, u64* out_thread_id, Handle thread_handle) {
    // Get the thread from its handle.
    KScopedAutoObject thread = GetCurrentProcess(system.Kernel()).GetHandleTable().GetObject<KThread>(system.Kernel(), thread_handle);
    R_UNLESS(thread.IsNotNull(), ResultInvalidHandle);

    // Get the thread's id.
    *out_thread_id = thread->GetId();
    R_SUCCEED();
}

Result CreateThread64(Core::System& system, Handle* out_handle, uint64_t func, uint64_t arg,
                      uint64_t stack_bottom, int32_t priority, int32_t core_id) {
    R_RETURN(CreateThread(system, out_handle, func, arg, stack_bottom, priority, core_id));
}

Result StartThread64(Core::System& system, Handle thread_handle) {
    R_RETURN(StartThread(system, thread_handle));
}

void ExitThread64(Core::System& system) {
    return ExitThread(system);
}

void SleepThread64(Core::System& system, int64_t ns) {
    return SleepThread(system, ns);
}

Result GetThreadPriority64(Core::System& system, int32_t* out_priority, Handle thread_handle) {
    R_RETURN(GetThreadPriority(system, out_priority, thread_handle));
}

Result SetThreadPriority64(Core::System& system, Handle thread_handle, int32_t priority) {
    R_RETURN(SetThreadPriority(system, thread_handle, priority));
}

Result GetThreadCoreMask64(Core::System& system, int32_t* out_core_id, uint64_t* out_affinity_mask,
                           Handle thread_handle) {
    R_RETURN(GetThreadCoreMask(system, out_core_id, out_affinity_mask, thread_handle));
}

Result SetThreadCoreMask64(Core::System& system, Handle thread_handle, int32_t core_id,
                           uint64_t affinity_mask) {
    R_RETURN(SetThreadCoreMask(system, thread_handle, core_id, affinity_mask));
}

Result GetThreadId64(Core::System& system, uint64_t* out_thread_id, Handle thread_handle) {
    R_RETURN(GetThreadId(system, out_thread_id, thread_handle));
}

Result GetThreadContext364(Core::System& system, uint64_t out_context, Handle thread_handle) {
    R_RETURN(GetThreadContext3(system, out_context, thread_handle));
}

Result GetThreadList64(Core::System& system, int32_t* out_num_threads, uint64_t out_thread_ids,
                       int32_t max_out_count, Handle debug_handle) {
    R_RETURN(GetThreadList(system, out_num_threads, out_thread_ids, max_out_count, debug_handle));
}

Result CreateThread64From32(Core::System& system, Handle* out_handle, uint32_t func, uint32_t arg,
                            uint32_t stack_bottom, int32_t priority, int32_t core_id) {
    R_RETURN(CreateThread(system, out_handle, func, arg, stack_bottom, priority, core_id));
}

Result StartThread64From32(Core::System& system, Handle thread_handle) {
    R_RETURN(StartThread(system, thread_handle));
}

void ExitThread64From32(Core::System& system) {
    return ExitThread(system);
}

void SleepThread64From32(Core::System& system, int64_t ns) {
    return SleepThread(system, ns);
}

Result GetThreadPriority64From32(Core::System& system, int32_t* out_priority,
                                 Handle thread_handle) {
    R_RETURN(GetThreadPriority(system, out_priority, thread_handle));
}

Result SetThreadPriority64From32(Core::System& system, Handle thread_handle, int32_t priority) {
    R_RETURN(SetThreadPriority(system, thread_handle, priority));
}

Result GetThreadCoreMask64From32(Core::System& system, int32_t* out_core_id,
                                 uint64_t* out_affinity_mask, Handle thread_handle) {
    R_RETURN(GetThreadCoreMask(system, out_core_id, out_affinity_mask, thread_handle));
}

Result SetThreadCoreMask64From32(Core::System& system, Handle thread_handle, int32_t core_id,
                                 uint64_t affinity_mask) {
    R_RETURN(SetThreadCoreMask(system, thread_handle, core_id, affinity_mask));
}

Result GetThreadId64From32(Core::System& system, uint64_t* out_thread_id, Handle thread_handle) {
    R_RETURN(GetThreadId(system, out_thread_id, thread_handle));
}

Result GetThreadContext364From32(Core::System& system, uint32_t out_context, Handle thread_handle) {
    R_RETURN(GetThreadContext3(system, out_context, thread_handle));
}

Result GetThreadList64From32(Core::System& system, int32_t* out_num_threads,
                             uint32_t out_thread_ids, int32_t max_out_count, Handle debug_handle) {
    R_RETURN(GetThreadList(system, out_num_threads, out_thread_ids, max_out_count, debug_handle));
}

} // namespace Kernel::Svc
