// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>
#include <map>
#include <chrono>
#include <string>
#include <vector>
#include <algorithm>
#include <atomic>
#include <array>
#include <cstdlib>
#include <thread>
#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
#include <immintrin.h>
#include <x86intrin.h>
#endif
#include "common/nx2_core_idle.h"
#include "common/nx2_live.h"
#include "common/nx2_wait_address.h"
#include "common/progress_counter.h"
#include "common/cpu_features.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/arm/jit_warm.h"
#include "core/debugger/debugger.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/physical_core.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/nvn/bridge.h"
#include "core/hle/nvn/thunk_encoding.h"
#include "common/logging.h"

namespace Kernel {

namespace {
// EDEN_NX2_CPU_STATS=1 (Mario Kart World stutter): where the emulated cores' time goes: guest
// code (JIT), kernel SVCs by number and NVN HLE calls by function, logged every 10 s.
struct CpuStats {
    std::atomic<u64> jit_ns{}, jit_runs{};
    std::array<std::atomic<u64>, 256> svc_ns{}, svc_count{};
    std::array<std::atomic<u64>, Core::NvnHle::Thunk::SlotCount> nvn_ns{}, nvn_count{};
    std::atomic<s64> last_report{};
    static bool Enabled() {
        static const bool enabled = std::getenv("EDEN_NX2_CPU_STATS") != nullptr;
        return enabled;
    }
    static u64 Now() {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
    }
    void MaybeReport() {
        const s64 now = static_cast<s64>(Now());
        s64 last = last_report.load(std::memory_order_relaxed);
        if (last == 0) {
            last_report.compare_exchange_strong(last, now);
            return;
        }
        if (now - last < 10'000'000'000LL ||
            !last_report.compare_exchange_strong(last, now)) {
            return;
        }
        const double seconds = static_cast<double>(now - last) / 1e9;
        std::vector<std::pair<u64, u32>> svcs, nvns;
        u64 svc_total = 0, nvn_total = 0;
        for (u32 i = 0; i < svc_ns.size(); ++i) {
            const u64 v = svc_ns[i].exchange(0);
            svc_total += v;
            if (v) svcs.emplace_back(v, i);
        }
        std::array<u64, 256> svc_counts{};
        for (u32 i = 0; i < 256; ++i) svc_counts[i] = svc_count[i].exchange(0);
        std::vector<u64> nvn_counts(nvn_count.size());
        for (u32 i = 0; i < nvn_ns.size(); ++i) {
            const u64 v = nvn_ns[i].exchange(0);
            nvn_counts[i] = nvn_count[i].exchange(0);
            nvn_total += v;
            if (v) nvns.emplace_back(v, i);
        }
        std::sort(svcs.rbegin(), svcs.rend());
        std::sort(nvns.rbegin(), nvns.rend());
        const u64 jit = jit_ns.exchange(0);
        const u64 runs = jit_runs.exchange(0);
        std::string text = fmt::format(
            "guest code {:.0f} ms/s ({:.0f} runs/s), kernel SVCs {:.0f} ms/s, NVN HLE {:.0f} ms/s",
            jit / 1e6 / seconds, runs / seconds, svc_total / 1e6 / seconds,
            nvn_total / 1e6 / seconds);
        text += " | SVCs:";
        for (size_t i = 0; i < svcs.size() && i < 8; ++i) {
            text += fmt::format(" {:#x} {:.1f} ms/s x{:.0f}/s", svcs[i].second,
                                svcs[i].first / 1e6 / seconds, svc_counts[svcs[i].second] / seconds);
        }
        text += " | NVN:";
        auto& bridge = Core::NvnHle::Bridge::Instance();
        for (size_t i = 0; i < nvns.size() && i < 14; ++i) {
            text += fmt::format(" {} {:.1f} ms/s x{:.0f}/s", bridge.SlotName(nvns[i].second),
                                nvns[i].first / 1e6 / seconds, nvn_counts[nvns[i].second] / seconds);
        }
        LOG_INFO(Core, "Emulated CPU time (all cores): {}", text);
    }
};
CpuStats g_cpu_stats;

// v235 EDEN_NX2_BUSY_STATS=1: share of wall time with 0..6 emulated cores out of Idle (running
// guest code or the kernel), logged every 10 s. Throughput-bound frames keep all cores busy;
// latency-bound ones (a serial main thread, waits on the GPU) show long stretches with few.
struct BusyStats {
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    int level = 6;
    u64 last_ns = 0;
    u64 report_ns = 0;
    std::array<u64, 8> at{};
    u64 idle_entries = 0;
    static bool Enabled() {
        static const bool enabled = [] {
            const char* v = std::getenv("EDEN_NX2_BUSY_STATS");
            return v != nullptr && v[0] == '1';
        }();
        return enabled;
    }
    // v246: while a single core is busy, which guest thread runs there (thread id -> ns).
    u32 busy_mask = 0x3f;
    u64 serial_thread = 0;
    std::map<u64, u64> serial_ns;
    std::map<u64, u64> zero_ns;
    u64 zero_start_ns = 0;
    void Change(int delta, size_t core, KernelCore& kernel) {
        const u64 now = CpuStats::Now();
        while (lock.test_and_set(std::memory_order_acquire)) {
            _mm_pause();
        }
        const int previous_level = level;
        if (last_ns != 0) {
            at[static_cast<size_t>(level)] += now - last_ns;
            if (level == 1) {
                serial_ns[serial_thread] += now - last_ns;
            }
        } else {
            report_ns = now;
        }
        last_ns = now;
        level = std::clamp(level + delta, 0, 6);
        if (delta < 0) {
            busy_mask &= ~(1U << core);
        } else {
            busy_mask |= 1U << core;
        }
        if (previous_level == 0 && delta > 0 && last_ns != 0) {
            // The thread whose wake ended a stretch with every core idle: what the game waited on.
            const KThread* woken = kernel.Scheduler(core).Nx2HighestPriorityThread();
            zero_ns[woken != nullptr ? woken->GetThreadId() : 0] += now - zero_start_ns;
        }
        if (level == 0) {
            zero_start_ns = now;
        }
        if (level == 1 && busy_mask != 0) {
            const auto busy_core = static_cast<size_t>(std::countr_zero(busy_mask));
            const KThread* running = kernel.Scheduler(busy_core).GetSchedulerCurrentThread();
            serial_thread = running != nullptr ? running->GetThreadId() : 0;
        }
        idle_entries += delta < 0 ? 1 : 0;
        std::string text;
        if (now - report_ns >= 10'000'000'000ULL) {
            const double total = static_cast<double>(now - report_ns);
            double mean = 0;
            for (size_t i = 0; i <= 6; ++i) {
                text += fmt::format(" {}:{:.1f}%", i, 100.0 * static_cast<double>(at[i]) / total);
                mean += static_cast<double>(i) * static_cast<double>(at[i]) / total;
            }
            text += fmt::format(" | mean {:.2f} cores busy, {:.0f} idle entries/s", mean,
                                static_cast<double>(idle_entries) / (total / 1e9));
            std::vector<std::pair<u64, u64>> serial(serial_ns.begin(), serial_ns.end());
            std::sort(serial.begin(), serial.end(),
                      [](const auto& a, const auto& b) { return a.second > b.second; });
            text += " | alone:";
            for (size_t i = 0; i < std::min<size_t>(serial.size(), 6); ++i) {
                text += fmt::format(" thread {} {:.1f}%", serial[i].first,
                                    100.0 * static_cast<double>(serial[i].second) / total);
            }
            serial_ns.clear();
            std::vector<std::pair<u64, u64>> zero(zero_ns.begin(), zero_ns.end());
            std::sort(zero.begin(), zero.end(),
                      [](const auto& a, const auto& b) { return a.second > b.second; });
            text += " | all idle until:";
            for (size_t i = 0; i < std::min<size_t>(zero.size(), 6); ++i) {
                text += fmt::format(" thread {} {:.1f}%", zero[i].first,
                                    100.0 * static_cast<double>(zero[i].second) / total);
            }
            zero_ns.clear();
            at = {};
            idle_entries = 0;
            report_ns = now;
        }
        lock.clear(std::memory_order_release);
        if (!text.empty()) {
            LOG_INFO(Core, "Busy emulated cores (share of time):{}", text);
        }
    }
};
BusyStats g_busy_stats;
} // namespace

PhysicalCore::PhysicalCore(KernelCore& kernel, std::size_t core_index)
    : m_core_index{core_index}
{
    m_is_single_core = !kernel.IsMulticore();
}
PhysicalCore::~PhysicalCore() = default;

void PhysicalCore::RunThread(KernelCore& kernel, Kernel::KThread* thread) {
    auto* process = thread->GetOwnerProcess();
    auto& system = kernel.System();
    auto* interface = process->GetArmInterface(m_core_index);

    interface->Initialize();

    const auto EnterContext = [&]() {
        // Lock the core context.
        std::scoped_lock lk{m_guard};

        // Check if we are already interrupted. If we are, we can just stop immediately.
        if (m_is_interrupted) {
            return false;
        }

        // Mark that we are running.
        m_arm_interface = interface;
        m_current_thread = thread;

        // Acquire the lock on the thread parameters.
        // This allows us to force synchronization with Interrupt.
        interface->LockThread(thread);

        return true;
    };

    const auto ExitContext = [&]() {
        // Save the JIT context back to the thread so the debugger can
        // read the current register state. Debug halt paths (step,
        // breakpoint, watchpoint) return from RunThread without going
        // through the scheduler's Unload/SaveContext.
        if (system.DebuggerEnabled()) {
            interface->GetContext(thread->GetContext());
        }

        // Unlock the thread.
        interface->UnlockThread(thread);

        // Lock the core context.
        std::scoped_lock lk{m_guard};

        // On exit, we no longer are running.
        m_arm_interface = nullptr;
        m_current_thread = nullptr;
    };

    while (true) {
        // If the thread is scheduled for termination, exit.
        if (thread->HasDpc() && thread->IsTerminationRequested()) {
            thread->Exit(kernel);
        }

        // Notify the debugger and go to sleep if a step was performed
        // and this thread has been scheduled again.
        if (thread->GetStepState() == StepState::StepPerformed) {
            system.GetDebugger().NotifyThreadStopped(thread);
            thread->RequestSuspend(kernel, SuspendType::Debug);
            return;
        }

        // Otherwise, run the thread.
        Core::HaltReason hr{};
        {
            // If we were interrupted, exit immediately.
            if (!EnterContext()) {
                return;
            }

            if (thread->GetStepState() == StepState::StepPending) {
                hr = interface->StepThread(thread);

                if (True(hr & Core::HaltReason::StepThread)) {
                    thread->SetStepState(StepState::StepPerformed);
                }
            } else if (CpuStats::Enabled()) [[unlikely]] {
                const u64 start = CpuStats::Now();
                hr = interface->RunThread(thread);
                g_cpu_stats.jit_ns.fetch_add(CpuStats::Now() - start, std::memory_order_relaxed);
                g_cpu_stats.jit_runs.fetch_add(1, std::memory_order_relaxed);
            } else {
                hr = interface->RunThread(thread);
            }

            ExitContext();
        }

        // Determine why we stopped.
        // If a step completed successfully, skip other halt reason handlers
        // the step takes priority (e.g. step may also set InstructionBreakpoint
        // if the next instruction happens to be a breakpoint).
        const bool step_completed = True(hr & Core::HaltReason::StepThread)
                                    && thread->GetStepState() == StepState::StepPerformed;
        const bool supervisor_call = !step_completed && True(hr & Core::HaltReason::SupervisorCall);
        const bool prefetch_abort = !step_completed && True(hr & Core::HaltReason::PrefetchAbort);
        const bool breakpoint = !step_completed && True(hr & Core::HaltReason::InstructionBreakpoint);
        const bool data_abort = !step_completed && True(hr & Core::HaltReason::DataAbort);
        const bool interrupt = !step_completed && True(hr & Core::HaltReason::BreakLoop);

        // Since scheduling may occur here, we cannot use any cached
        // state after returning from calls we make.

        // Notify the debugger and go to sleep if a breakpoint was hit,
        // or if the thread is unable to continue for any reason.
        if (breakpoint || prefetch_abort || True(hr & Core::HaltReason::CodeGenerationFailure)) {
            if (breakpoint) {
                interface->RewindBreakpointInstruction();
                // RewindBreakpointInstruction sets the JIT state to the
                // saved breakpoint context. Update the thread context to
                // match, since ExitContext already saved the post-execution
                // state.
                interface->GetContext(thread->GetContext());
            }
            if (system.DebuggerEnabled()) {
                system.GetDebugger().NotifyThreadStopped(thread);
            } else {
                interface->LogBacktrace(process);
            }
            thread->RequestSuspend(kernel, SuspendType::Debug);
            return;
        }

        // Notify the debugger and go to sleep on data abort.
        if (data_abort) {
            if (system.DebuggerEnabled()) {
                system.GetDebugger().NotifyThreadWatchpoint(thread, *interface->HaltedWatchpoint());
            }
            thread->RequestSuspend(kernel, SuspendType::Debug);
            return;
        }

        // Handle system calls.
        if (supervisor_call) {
            // Perform call.
            const u32 svc = interface->GetSvcNumber();
            const bool stats = CpuStats::Enabled();
            const u64 start = stats ? CpuStats::Now() : 0;
            // NVN bridge thunk SVCs (0x8000+) are handled on the host; anything else is a kernel SVC.
            if (svc >= Core::NvnHle::Thunk::SvcBase) {
                if (Core::NvnHle::Bridge::Handle(system, thread, *interface, svc)) {
                    if (stats) [[unlikely]] {
                        const u32 slot = svc - Core::NvnHle::Thunk::SvcBase;
                        if (slot < Core::NvnHle::Thunk::SlotCount) {
                            g_cpu_stats.nvn_ns[slot].fetch_add(CpuStats::Now() - start,
                                                              std::memory_order_relaxed);
                            g_cpu_stats.nvn_count[slot].fetch_add(1, std::memory_order_relaxed);
                        }
                        g_cpu_stats.MaybeReport();
                    }
                    return;
                }
            }
            Svc::Call(system, svc);
            if (stats) [[unlikely]] {
                g_cpu_stats.svc_ns[svc & 0xff].fetch_add(CpuStats::Now() - start,
                                                         std::memory_order_relaxed);
                g_cpu_stats.svc_count[svc & 0xff].fetch_add(1, std::memory_order_relaxed);
                g_cpu_stats.MaybeReport();
            }
            return;
        }

        // Handle external interrupt sources.
        if (interrupt || m_is_single_core) {
            return;
        }
    }
}

void PhysicalCore::LoadContext(const KThread* thread) {
    auto* const process = thread->GetOwnerProcess();
    if (!process) {
        // Kernel threads do not run on emulated CPU cores.
        return;
    }

    auto* interface = process->GetArmInterface(m_core_index);
    if (interface) {
        interface->SetContext(thread->GetContext());
        interface->SetTpidrroEl0(GetInteger(thread->GetTlsAddress()));
        interface->SetWatchpointArray(&process->GetWatchpoints());
    }
}

void PhysicalCore::LoadSvcArguments(const KProcess& process, std::span<const uint64_t, 8> args) {
    process.GetArmInterface(m_core_index)->SetSvcArguments(args);
}

void PhysicalCore::SaveContext(KThread* thread) const {
    auto* const process = thread->GetOwnerProcess();
    if (!process) {
        // Kernel threads do not run on emulated CPU cores.
        return;
    }

    auto* interface = process->GetArmInterface(m_core_index);
    if (interface) {
        interface->GetContext(thread->GetContext());
    }
}

void PhysicalCore::SaveSvcArguments(KProcess& process, std::span<uint64_t, 8> args) const {
    process.GetArmInterface(m_core_index)->GetSvcArguments(args);
}

void PhysicalCore::CloneFpuStatus(KThread* dst) const {
    auto* process = dst->GetOwnerProcess();

    Svc::ThreadContext ctx{};
    process->GetArmInterface(m_core_index)->GetContext(ctx);

    dst->GetContext().fpcr = ctx.fpcr;
    dst->GetContext().fpsr = ctx.fpsr;
}

void PhysicalCore::LogBacktrace(KernelCore& kernel) {
    auto* process = GetCurrentProcessPointer(kernel);
    if (!process) {
        return;
    }

    auto* interface = process->GetArmInterface(m_core_index);
    if (interface) {
        interface->LogBacktrace(process);
    }
}

#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
__attribute__((target("waitpkg"))) void PhysicalCore::IdleWaitUmwait(
    std::chrono::microseconds spin) {
    const u64 start = __rdtsc();
    // The TSC rate from the wall clock (ticks per microsecond).
    static const u64 ticks_per_us =
        (std::max<u64>)(Common::g_wall_clock.NsToTicks(std::chrono::microseconds{1}), 1);
    const u64 deadline = start + static_cast<u64>(spin.count()) * ticks_per_us;
    while (!m_is_interrupted.load(std::memory_order_acquire)) {
        _umonitor(const_cast<bool*>(reinterpret_cast<const volatile bool*>(&m_is_interrupted)));
        if (m_is_interrupted.load(std::memory_order_acquire)) {
            break;
        }
        const u64 now = __rdtsc();
        if (now >= deadline) {
            break;
        }
        // C0.1 (control 1): the faster wake-up. The OS caps the wait (IA32_UMWAIT_CONTROL).
        _umwait(1, deadline);
    }
}
#endif

#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
// v410: the same on AMD (MONITORX and MWAITX with a timer): the PAUSE loop ran at full speed beside
// the threads that share the core, and from the same power budget on a laptop.
__attribute__((target("mwaitx"))) void PhysicalCore::IdleWaitMwaitx(
    std::chrono::microseconds spin) {
    static const u64 ticks_per_us =
        (std::max<u64>)(Common::g_wall_clock.NsToTicks(std::chrono::microseconds{1}), 1);
    const u64 start = __rdtsc();
    const u64 length = static_cast<u64>(spin.count()) * ticks_per_us;
    // Hint 0: C1; 0xf0: C0, wakes sooner and saves less.
    const u32 hint = Common::Nx2Live::Get(Common::Nx2Live::TestA, 0) != 0 ? 0xf0 : 0;
    while (!m_is_interrupted.load(std::memory_order_acquire)) {
        _mm_monitorx(const_cast<bool*>(reinterpret_cast<const volatile bool*>(&m_is_interrupted)), 0,
                     0);
        if (m_is_interrupted.load(std::memory_order_acquire)) {
            break;
        }
        const u64 elapsed = __rdtsc() - start;
        if (elapsed >= length) {
            break;
        }
        _mm_mwaitx(2, hint, static_cast<u32>(length - elapsed));
    }
}
#endif

namespace {
bool NativeIdle() {
#ifdef _WIN32
    static const bool native = [] {
        const char* value = std::getenv("EDEN_NX2_NATIVE_IDLE");
        return value == nullptr || value[0] != '0';
    }();
    return native;
#else
    return false;
#endif
}
} // namespace

void PhysicalCore::Idle(KernelCore& kernel) {
    if (Common::Nx2CoreIdle::Enabled()) [[unlikely]] {
        Common::Nx2CoreIdle::g_idle[m_core_index & 7].store(true, std::memory_order_relaxed);
    }
    SCOPE_EXIT {
        if (Common::Nx2CoreIdle::Enabled()) [[unlikely]] {
            Common::Nx2CoreIdle::g_idle[m_core_index & 7].store(false, std::memory_order_relaxed);
        }
    };
    const bool busy_stats = BusyStats::Enabled();
    if (busy_stats) {
        g_busy_stats.Change(-1, m_core_index, kernel);
    }
    SCOPE_EXIT {
        if (busy_stats) {
            g_busy_stats.Change(+1, m_core_index, kernel);
        }
    };
    // Compile ahead the guest code blocks the last run needed (jit_warm.h), while nothing runs.
    if (KProcess* process = kernel.ApplicationProcess();
        process != nullptr && !m_is_interrupted.load(std::memory_order_acquire) &&
        !kernel.System().IsShuttingDown()) {
        const u64 program = process->GetProgramId();
        const u64 code_base = GetInteger(process->GetEntryPoint());
        if (const std::vector<u64>* warm = Core::JitWarm::List(program, code_base, process->GetStaticCodeSize())) {
            if (m_warm_program != (program ^ code_base)) {
                m_warm_program = program ^ code_base;
                m_warm_index = 0;
            }
            if (Core::ArmInterface* arm = process->GetArmInterface(m_core_index)) {
                // A game closed at its loading screen would otherwise wait for the whole list.
                while (m_warm_index < warm->size() && !kernel.System().IsShuttingDown() &&
                       !m_is_interrupted.load(std::memory_order_acquire)) {
                    const std::size_t next = arm->Precompile(warm->data(), warm->size(),
                                                             m_warm_index, &m_is_interrupted,
                                                             2'000'000);
                    if (next == m_warm_index) {
                        break;
                    }
                    m_warm_index = next;
                    if (m_warm_index == warm->size()) {
                        LOG_INFO(Core_ARM, "JIT warm-up: core {} compiled the last run's {} blocks",
                                 m_core_index, warm->size());
                    }
                }
            }
        }
    }
    // Guest job systems hand work between cores many times per frame; blocking at once adds the
    // host's thread wake-up latency to every handoff. EDEN_NX2_IDLE_SPIN_US=<n>: poll for that
    // many microseconds before blocking. Switch 2 titles poll 100 us by default outside Android
    // (title 1's frames: 42 ms without, 35 ms with 50 us, 34 ms with 100 us, 36 ms with 300 us).
    static const long long spin_setting = [] {
        const char* text = std::getenv("EDEN_NX2_IDLE_SPIN_US");
        return text ? std::strtoll(text, nullptr, 10) : -1LL;
    }();
    long long spin_us = spin_setting;
    if (spin_us < 0) {
#ifdef __ANDROID__
        spin_us = 0;
#else
        const KProcess* process = kernel.ApplicationProcess();
        spin_us = process != nullptr && process->IsSwitch2() ? 100 : 0;
#endif
    }
    spin_us = Common::Nx2Live::Get(Common::Nx2Live::IdleSpinUs, spin_us);
    const auto spin = std::chrono::microseconds{spin_us};
#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
    // v160: with WAITPKG (Alder Lake), wait on the interrupt flag with UMONITOR/UMWAIT instead of
    // a PAUSE loop: the core wakes as soon as Interrupt() writes the flag, and the other
    // hardware thread of the physical core (another emulated core or the Vulkan worker) gets the
    // whole core meanwhile. EDEN_NX2_IDLE_UMWAIT=0 keeps the PAUSE loop.
    static const bool umwait = [] {
        const char* text = std::getenv("EDEN_NX2_IDLE_UMWAIT");
        return Common::g_cpu_caps.waitpkg && (text == nullptr || text[0] != '0');
    }();
    if (spin.count() > 0 && umwait) {
        IdleWaitUmwait(spin);
    } else if (static const bool mwaitx = [] {
                   const char* text = std::getenv("EDEN_NX2_IDLE_UMWAIT");
                   return Common::g_cpu_caps.monitorx && (text == nullptr || text[0] != '0');
               }();
               spin.count() > 0 && mwaitx && Common::Nx2Live::Get(Common::Nx2Live::TestB, 1) != 0) {
        IdleWaitMwaitx(spin);
    } else
#endif
    if (spin.count() > 0) {
        static constexpr bool idle_pause = true;
        const KProcess* process = kernel.ApplicationProcess();
        const bool pause = idle_pause && process != nullptr && process->IsSwitch2();
        const auto deadline = std::chrono::steady_clock::now() + spin;
        while (!m_is_interrupted.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            if (pause) {
                Common::CpuRelax();
            } else {
                std::this_thread::yield();
            }
        }
    }
    // v263: WaitOnAddress wakes a core sooner than winpthread's condition variable (see
    // common/nx2_wait_address.h). EDEN_NX2_NATIVE_IDLE=0 goes back.
    if (NativeIdle()) {
        while (!m_is_interrupted.load(std::memory_order_acquire)) {
            Common::Nx2WaitAddress::Wait(m_is_interrupted, false);
        }
        return;
    }
    std::unique_lock lk{m_guard};
    m_on_interrupt.wait(lk, [this] { return m_is_interrupted.load(); });
}

bool PhysicalCore::IsInterrupted() const {
    return m_is_interrupted;
}

void PhysicalCore::Interrupt() {
    // Lock core context.
    std::scoped_lock lk{m_guard};

    // Load members.
    auto* arm_interface = m_arm_interface;
    auto* thread = m_current_thread;

    // Add interrupt flag.
    m_is_interrupted = true;

    // Interrupt ourselves.
    if (NativeIdle()) {
        Common::Nx2WaitAddress::NotifyAll(m_is_interrupted);
    } else {
        m_on_interrupt.notify_one();
    }

    // If there is no thread running, we are done.
    if (arm_interface == nullptr) {
        return;
    }

    // Interrupt the CPU.
    arm_interface->SignalInterrupt(thread);
}

void PhysicalCore::ClearInterrupt() {
    std::scoped_lock lk{m_guard};
    m_is_interrupted = false;
}

} // namespace Kernel
