// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/icl/interval_set.hpp>
#include "common/assert.h"
#include "common/jit_guest_map.h"
#include "common/logging.h"
#include "common/nx2_large_pages.h"
#include "common/nx2_regions.h"
#include "common/nx2_sched_trace.h"
#include "common/thread.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/llvm_disassemble.h"
#include <bit>

#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/jitstate_info.h"
#include "dynarmic/common/atomic.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/jit_stats.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opt_passes.h"

namespace Dynarmic::A64 {

using namespace Backend::X64;

static RunCodeCallbacks GenRunCodeCallbacks(CodePtr (*LookupBlock)(void* lookup_block_arg), const A64::UserConfig& conf) {
    constexpr s32 callbacks = A64_STATE(nx2_core.callbacks);
    return RunCodeCallbacks{
        ArgCallback(LookupBlock, 0).Nx2FromState(A64_STATE(nx2_core.lookup_argument)),
        Devirtualize<&A64::UserCallbacks::AddTicks>(conf.callbacks).Nx2FromState(callbacks),
        Devirtualize<&A64::UserCallbacks::GetTicksRemaining>(conf.callbacks).Nx2FromState(callbacks),
        conf.enable_cycle_counting,
    };
}

static std::function<void(BlockOfCode&)> GenRCP(const A64::UserConfig& conf) {
    return [conf](BlockOfCode& code) {
        // (A64JitState::SecondBias. Nothing else uses rbp: blocks have no frame, and the register
        // allocator leaves it alone.)
        code.lea(code.rbp, code.ptr[code.r15 + static_cast<s32>(A64JitState::SecondBias - A64JitState::Bias)]);
        if (conf.page_table) {
            code.mov(code.r14, std::bit_cast<u64>(conf.page_table));
        }
        if (conf.fastmem_pointer) {
            code.mov(code.r13, *conf.fastmem_pointer);
        }
    };
}

static Optimization::PolyfillOptions GenPolyfillOptions(const BlockOfCode& code) {
    return Optimization::PolyfillOptions{
        .sha256 = !code.HasHostFeature(HostFeature::SHA),
        .vector_multiply_widen = true,
    };
}

// (The sampling profiler reads them.)
static_assert(A64RegDisp(30) == ::Common::JitGuestMap::StateLinkOffset && A64RegDisp(29) == ::Common::JitGuestMap::StateFrameOffset);

/// Eglantine v337: compiled code, run by the Jit that made it or by all those of a process that
/// asked for the same (UserConfig::nx2_share_key). The emulated cores of Ocarina of Time ran six
/// copies of tens of megabytes of code; the processor's shared cache (20 MiB) held them beside
/// everything else, and 4 MiB less of it cost 40% of the frame rate.
///
/// Nothing in the code depends on the core (A64JitState::Nx2Core). `emitter.nx2_mutex` is held to
/// look up, emit, link and drop blocks, never to run them: links are changed with one store, and
/// dropped code stays where it is until no core uses this object.
struct Nx2Code {
    Nx2Code(const UserConfig& conf, CodePtr (*lookup_block)(void*))
        : block_of_code(GenRunCodeCallbacks(lookup_block, conf), JitStateInfo{A64JitState{}}, conf.code_cache_size, GenRCP(conf))
        , emitter(block_of_code, conf)
        , polyfill_options(GenPolyfillOptions(block_of_code)) {
        static const bool wanted = [] {
            const char* value = std::getenv("EDEN_NX2_JIT_PROMOTE");
            return value == nullptr || value[0] != '0';
        }();
        if (wanted && conf.nx2_read_code && emitter.Nx2Compact()) {
            emitter.nx2_run_slots = static_cast<u32*>(block_of_code.Nx2ReserveData(A64EmitX64::Nx2RunSlots * sizeof(u32)));
        }
        ::Common::Nx2Regions::Name(block_of_code.getCode(), block_of_code.GetTotalCodeSize(), "compiled guest code");
        if (conf.fastmem_pointer) {
            ::Common::Nx2Regions::Name(std::bit_cast<const void*>(*conf.fastmem_pointer), size_t{1} << (std::min)(conf.page_table_address_space_bits, 39u), "guest memory (fast access)");
        }
        if (conf.page_table != nullptr) {
            ::Common::Nx2Regions::Name(conf.page_table, size_t{8} << (conf.page_table_address_space_bits - 12), "guest page table");
        }
    }

    ~Nx2Code() {
        StopPromoting();
    }

    /// Several cores can only run code whose links are changed with one store.
    [[nodiscard]] bool Shareable() const {
        return emitter.Nx2Compact();
    }

    enum class Mode {
        Run,     ///< A core is about to run the block
        Ahead,   ///< It may, some day (Precompile)
        Promote, ///< It did (Promote)
    };

    /// Compiles a block. `lock` holds emitter.nx2_mutex, released while the guest's code is
    /// translated. nullptr: failed, or nothing left to do.
    template<typename ReadCode>
    CodePtr Compile(IR::Block& ir_block, IR::LocationDescriptor descriptor, Mode mode, const UserConfig& conf, const ReadCode& read_code, std::unique_lock<std::mutex>& lock) {
        const auto compile_start = std::chrono::steady_clock::now();
        const ::Common::Nx2SchedTrace::HoldScope hold{::Common::Nx2SchedTrace::Hold::Jit, descriptor.Value()};
        // LocationDescriptor ctor() does important ops (like tflags) do not skip
        auto const arch_descriptor = A64::LocationDescriptor{descriptor};
        for (;;) {
            // Other cores can compile meanwhile.
            const u64 before = invalidations.load(std::memory_order_relaxed);
            lock.unlock();
            ir_block.Reset(arch_descriptor);
            A64::Translate(ir_block, arch_descriptor, read_code, {conf.define_unpredictable_behaviour, conf.wall_clock_cntpct});
            Optimization::Optimize(ir_block, conf, polyfill_options);
            lock.lock();
            if (failed.load(std::memory_order_relaxed)) {
                return nullptr;
            }
            const auto* const block = emitter.Nx2FindBlock(descriptor);
            if (mode == Mode::Promote ? block == nullptr || !block->ahead : block != nullptr) {
                return block != nullptr ? block->entrypoint : nullptr;
            }
            if (invalidations.load(std::memory_order_relaxed) == before) {
                break;
            }
        }
        if (block_of_code.SpaceRemaining() < MINIMUM_REMAINING_CODESIZE) {
            // The other cores filled it while this one translated: full, not failed.
            full.store(true, std::memory_order_relaxed);
            return nullptr;
        }
        if (!block_of_code.EnsureMemoryCommitted(MINIMUM_REMAINING_CODESIZE)) {
            Fail(descriptor, Xbyak::ERR_CANT_ALLOC);
            return nullptr;
        }
        CodePtr entrypoint{};
        emitter.nx2_ahead = mode == Mode::Ahead && emitter.nx2_run_slots != nullptr;
        const int error = emitter.Emit(ir_block, entrypoint);
        emitter.nx2_ahead = false;
        if (error != 0) {
            Fail(descriptor, error);
            return nullptr;
        }
        if (mode == Mode::Promote) {
            emitter.Nx2ForgetTarget(descriptor);
            g_jit_stats.blocks_promoted.fetch_add(1, std::memory_order_relaxed);
            return entrypoint;
        }
        g_jit_stats.blocks_compiled.fetch_add(1, std::memory_order_relaxed);
        if (g_block_recorder.enabled.load(std::memory_order_relaxed) &&
            !arch_descriptor.SingleStepping()) {
            std::scoped_lock recorder_lock{g_block_recorder.mutex};
            g_block_recorder.compiled.push_back(descriptor.Value());
        }
        const std::uint64_t compile_took = std::uint64_t(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - compile_start)
                .count());
        g_jit_stats.compile_ns.fetch_add(compile_took, std::memory_order_relaxed);
        if (compile_took > g_jit_stats.max_compile_ns.load(std::memory_order_relaxed)) {
            g_jit_stats.max_compile_ns.store(compile_took, std::memory_order_relaxed);
        }
        return entrypoint;
    }

    void Fail(IR::LocationDescriptor where, int error) {
        // A failed emission can have partially patched the code cache.
        failed.store(true, std::memory_order_relaxed);
        LOG_CRITICAL(Core_ARM, "Dynarmic A64 code generation failed at PC {:#x}: {}",
                     A64::LocationDescriptor{where}.PC(), Xbyak::ConvertErrorToString(error));
    }

    // Eglantine v345: the blocks earlier runs needed (865,000 in Ocarina of Time, 76 MiB) are
    // compiled ahead, or each new place froze the game while it was compiled. A frame runs a
    // twentieth of them, scattered over 7,300 pages: more than the processor has translations
    // for. So those compiled ahead go to cold code, where they say that they run; those that keep
    // running are compiled again side by side, in the order they ran, by a thread of their own.
    // The cores have nothing to do for it: a link to a block changes from one copy to the other,
    // and both do the same.

    /// (Before blocks are compiled ahead.)
    void StartPromoting() {
        std::scoped_lock lock{emitter.nx2_mutex};
        if (emitter.nx2_run_slots != nullptr && !promoter.joinable() && !stopped) {
            promoter = std::jthread([this](std::stop_token stop) { Promote(stop); });
        }
    }

    void StopPromoting() {
        std::jthread thread;
        {
            std::scoped_lock lock{emitter.nx2_mutex};
            stopped = true;
            thread.swap(promoter);
        }
        thread.request_stop();
        if (thread.joinable()) {
            thread.join();
        }
    }

private:
    bool stopped = false;

    void Promote(std::stop_token stop) {
        ::Common::SetCurrentThreadName("JitPromoter");
        using Clock = std::chrono::steady_clock;
        // A block that runs in this many of the looks at the slots is in use (what loads a place
        // is not, a second later).
        constexpr u8 looks_wanted = 3;
        static const std::chrono::milliseconds period{[] {
            const char* value = std::getenv("EDEN_NX2_JIT_PROMOTE_MS");
            return value != nullptr ? std::strtol(value, nullptr, 10) : 100;
        }()};
        const UserConfig& conf = emitter.conf;
        IR::Block ir_block = {LocationDescriptor(0, FP::FPCR(0), false)};
        std::vector<u8> looks;
        std::vector<std::pair<u64, u32>> batch; // order, slot
        u64 count = 0, logged = 0;
        Clock::time_point last_log = Clock::now(), last_look = last_log;
        for (;;) {
            for (auto left = period; left.count() > 0 && !stop.stop_requested(); left -= std::chrono::milliseconds{20}) {
                std::this_thread::sleep_for((std::min)(left, std::chrono::milliseconds{20}));
            }
            if (stop.stop_requested()) {
                return;
            }
            {
                std::scoped_lock lock{emitter.nx2_mutex};
                looks.resize(emitter.nx2_run_blocks.size());
            }
            batch.clear();
            // (The words hold a second of time: after longer than that, start with new ones.)
            const Clock::time_point look = Clock::now();
            const bool late = look - last_look > period + std::chrono::milliseconds{500};
            last_look = look;
            const u32 now = static_cast<u32>(__rdtsc());
            for (size_t i = 0; i < looks.size(); ++i) {
                std::atomic_ref slot{emitter.nx2_run_slots[i]};
                const u32 value = slot.load(std::memory_order_relaxed);
                if (value == 0) {
                    continue;
                }
                slot.store(0, std::memory_order_relaxed);
                if (!late && looks[i] < looks_wanted && ++looks[i] == looks_wanted) {
                    // Core by core, each in the order it ran them: what follows runs next.
                    const u32 core = value & A64EmitX64::Nx2RunCoreMask;
                    batch.emplace_back((u64{core} << 32) | static_cast<u32>(value - now), static_cast<u32>(i));
                }
            }
            std::ranges::sort(batch);
            for (const auto& [order, slot] : batch) {
                while (urgent.load(std::memory_order_relaxed) != 0 && !stop.stop_requested()) {
                    std::this_thread::yield();
                }
                if (stop.stop_requested()) {
                    return;
                }
                std::unique_lock lock{emitter.nx2_mutex};
                if (failed.load(std::memory_order_relaxed) || block_of_code.SpaceRemaining() < 2 * MINIMUM_REMAINING_CODESIZE) {
                    return;
                }
                Compile(ir_block, emitter.nx2_run_blocks[slot], Mode::Promote, conf, conf.nx2_read_code, lock);
                ++count;
            }
            if (const Clock::time_point time = Clock::now(); count != logged && time - last_log > std::chrono::seconds{5}) {
                size_t hot, cold;
                {
                    std::scoped_lock lock{emitter.nx2_mutex};
                    std::tie(hot, cold) = block_of_code.Nx2CodeBytes();
                }
                LOG_INFO(Core_ARM, "JIT: {} blocks compiled again among those that run (the last {} together): {} KiB of code, {} MiB of the rest",
                         count, batch.size(), hot >> 10, cold >> 20);
                logged = count;
                last_log = time;
            }
        }
    }

public:
    static constexpr size_t MINIMUM_REMAINING_CODESIZE = 1 * 1024 * 1024;

    BlockOfCode block_of_code;
    A64EmitX64 emitter;
    const Optimization::PolyfillOptions polyfill_options;
    /// Counts what dropped blocks: code translated before then may have changed since.
    std::atomic<u64> invalidations{0};
    std::atomic<bool> failed{false};
    /// No room for another block: the cores leave this code for new code.
    std::atomic<bool> full{false};
    /// Compile ahead (Precompile): the list and the next block no core has taken.
    const std::uint64_t* ahead_list = nullptr;
    std::atomic<size_t> ahead_next{0};
    /// Cores that wait for a block to go on: those that compile ahead let them have the lock.
    std::atomic<u32> urgent{0};
    std::atomic<bool> ahead_logged{false};

private:
    std::jthread promoter;
};

/// The code of the Jits with one share key, or of one Jit.
struct Nx2CodeGroup {
    std::mutex mutex;
    std::shared_ptr<Nx2Code> current;
};

namespace {
std::mutex nx2_groups_mutex;
std::map<u64, std::weak_ptr<Nx2CodeGroup>> nx2_groups;

/// EDEN_NX2_JIT_FDT=<8 to 20>: log2 of the entries of each core's dispatch table.
[[nodiscard]] size_t Nx2DispatchLog2() {
    static const size_t log2 = [] {
        const char* value = std::getenv("EDEN_NX2_JIT_FDT");
        const size_t wanted = value != nullptr ? std::strtoul(value, nullptr, 10) : 20;
        return std::clamp<size_t>(wanted, 8, 20);
    }();
    return log2;
}

[[nodiscard]] bool Nx2CanShare(const UserConfig& conf) {
    return conf.nx2_share_key != 0 && !conf.enable_cycle_counting &&
           conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor) &&
           conf.HasOptimization(OptimizationFlag::BlockLinking);
}
} // Anonymous namespace

struct Jit::Impl final {
public:
    using DispatchEntry = A64EmitX64::FastDispatchEntry;

    /// The compiled code finds the dispatch table from its pointer to the state.
    struct CoreBlock {
        A64JitState state;
        /// This core's most recent destinations of indirect jumps.
        std::array<DispatchEntry, A64EmitX64::fast_dispatch_table_size> table;
    };
    static_assert(offsetof(CoreBlock, table) == sizeof(A64JitState));

    /// (17 MiB of which a core reads scattered entries: in 2 MiB pages where they can be had.)
    struct CoreBlockDeleter {
        bool large = false;
        void operator()(CoreBlock* block) const {
#ifdef _WIN32
            if (large) {
                block->~CoreBlock();
                VirtualFree(block, 0, MEM_RELEASE);
                return;
            }
#endif
            delete block;
        }
    };
    using CoreBlockPtr = std::unique_ptr<CoreBlock, CoreBlockDeleter>;
    static CoreBlockPtr MakeCoreBlock() {
#ifdef _WIN32
        using namespace ::Common::LargePages;
        constexpr size_t size = (sizeof(CoreBlock) + PageSize - 1) & ~(PageSize - 1);
        if (void* const memory = Allocate(nullptr, size, PAGE_READWRITE)) {
            return CoreBlockPtr{new (memory) CoreBlock(), CoreBlockDeleter{true}};
        }
#endif
        return CoreBlockPtr{new CoreBlock(), CoreBlockDeleter{}};
    }

    Impl(Jit*, UserConfig conf_)
        : conf(conf_)
        , core_block(MakeCoreBlock())
        , jit_state(core_block->state)
    {
        ASSERT(conf.page_table_address_space_bits >= 12 && conf.page_table_address_space_bits <= 64);
        ::Common::Nx2Regions::Name(core_block->table.data(), A64EmitX64::fast_dispatch_table_size * sizeof(DispatchEntry), "dispatch tables");
        ::Common::Nx2Regions::Name(&jit_state, sizeof(jit_state), "core states");
        InitCoreState();
        if (Nx2CanShare(conf)) {
            std::scoped_lock lock{nx2_groups_mutex};
            std::weak_ptr<Nx2CodeGroup>& known = nx2_groups[conf.nx2_share_key];
            group = known.lock();
            if (!group) {
                group = std::make_shared<Nx2CodeGroup>();
                group->current = std::make_shared<Nx2Code>(conf, &GetCurrentBlockThunk);
                if (group->current->Shareable()) {
                    known = group;
                }
            }
        } else {
            group = std::make_shared<Nx2CodeGroup>();
            group->current = std::make_shared<Nx2Code>(conf, &GetCurrentBlockThunk);
        }
        UseCode(group->current);
    }

    ~Impl() {
        // (Its thread reads the guest's memory, which may go after the first of the cores.)
        code->StopPromoting();
        UseCode(nullptr);
    }

    HaltReason Run() {
        if (!PrepareExecution()) {
            return HaltReason::CodeGenerationFailure;
        }
        const CodePtr current_code_ptr = [this] {
            // RSB optimization
            const u32 new_rsb_ptr = static_cast<u32>((jit_state.rsb_ptr - sizeof(A64JitState::RSBEntry)) & A64JitState::RsbPtrMask());
            const A64JitState::RSBEntry& entry = jit_state.rsb[new_rsb_ptr / sizeof(A64JitState::RSBEntry)];
            if (jit_state.pc == entry.pc) {
                jit_state.rsb_ptr = new_rsb_ptr;
                return reinterpret_cast<CodePtr>(entry.code);
            }
            return GetDispatchBlock();
        }();
        return FinishExecution(current_code_ptr ? code->block_of_code.RunCode(BiasedState(), current_code_ptr)
                                                : HaltReason::CodeGenerationFailure);
    }

    HaltReason Step() {
        if (!PrepareExecution()) {
            return HaltReason::CodeGenerationFailure;
        }
        const CodePtr current_code_ptr = GetCurrentSingleStep();
        return FinishExecution(current_code_ptr ? code->block_of_code.StepCode(BiasedState(), current_code_ptr)
                                                : HaltReason::CodeGenerationFailure);
    }

    void ClearCache() {
        {
            // Every core that runs this code moves on to new, empty code when it next leaves it
            // (or enters it): the old one is freed after the last of them has.
            std::scoped_lock lock{group->mutex};
            if (group->current == code) {
                g_jit_stats.full_clears.fetch_add(1, std::memory_order_relaxed);
                try {
                    group->current = std::make_shared<Nx2Code>(conf, &GetCurrentBlockThunk);
                } catch (const std::exception& error) {
                    LOG_ERROR(Core_ARM, "No memory for new compiled code ({}): dropping the blocks of the old one", error.what());
                    boost::icl::interval_set<u64> everything;
                    everything.add(boost::icl::discrete_interval<u64>::closed(0, ~u64{0} >> 1));
                    std::scoped_lock code_lock{code->emitter.nx2_mutex};
                    code->invalidations.fetch_add(1, std::memory_order_relaxed);
                    code->full.store(false, std::memory_order_relaxed);
                    if (const int result = code->emitter.InvalidateCacheRanges(everything)) {
                        code->Fail(GetCurrentLocation(), result);
                    }
                }
            }
        }
        HaltExecution(HaltReason::CacheInvalidation);
    }

    void InvalidateCacheRange(u64 start_address, size_t length) {
        const auto end_address = static_cast<u64>(start_address + length - 1);
        boost::icl::interval_set<u64> ranges;
        ranges.add(boost::icl::discrete_interval<u64>::closed(start_address, end_address));
        {
            std::scoped_lock group_lock{group->mutex};
            Nx2Code& current = *group->current;
            std::scoped_lock lock{current.emitter.nx2_mutex};
            g_jit_stats.range_invalidations.fetch_add(1, std::memory_order_relaxed);
            current.invalidations.fetch_add(1, std::memory_order_relaxed);
            if (const int error = current.emitter.InvalidateCacheRanges(ranges)) {
                current.Fail(GetCurrentLocation(), error);
            }
        }
        // This core's return stack may still have the dropped code.
        HaltExecution(HaltReason::CacheInvalidation);
    }

    void Reset() {
        ASSERT(!is_executing);
        const u64 rsb_miss = jit_state.rsb_miss;
        jit_state = {};
        jit_state.rsb_miss = rsb_miss;
        jit_state.ResetRSB();
        InitCoreState();
    }

    void Nx2SetDispatchLog2(size_t log2) {
        ASSERT(!is_executing);
        if (log2 == dispatch_log2 || log2 < 8 || (size_t{1} << log2) > A64EmitX64::fast_dispatch_table_size) {
            return;
        }
        std::scoped_lock lock{code->emitter.nx2_mutex};
        dispatch_log2 = log2;
        jit_state.nx2_core.dispatch_mask = (u64{sizeof(DispatchEntry)} << log2) - sizeof(DispatchEntry);
        std::fill_n(core_block->table.data(), A64EmitX64::fast_dispatch_table_size, DispatchEntry{});
    }

    void HaltExecution(HaltReason hr) {
        Atomic::Or(&jit_state.halt_reason, static_cast<u32>(hr));
    }

    void ClearHalt(HaltReason hr) {
        Atomic::And(&jit_state.halt_reason, ~static_cast<u32>(hr));
    }

    u64 GetSP() const {
        return jit_state.sp;
    }

    void SetSP(u64 value) {
        jit_state.sp = value;
    }

    u64 GetPC() const {
        return jit_state.pc;
    }

    void SetPC(u64 value) {
        jit_state.pc = value;
    }

    u64 GetRegister(size_t index) const {
        if (index == 31)
            return GetSP();
        return jit_state.Reg(index);
    }

    void SetRegister(size_t index, u64 value) {
        if (index == 31)
            return SetSP(value);
        jit_state.Reg(index) = value;
    }

    std::array<u64, 31> GetRegisters() const {
        std::array<u64, 31> result;
        for (size_t i = 0; i < result.size(); ++i) {
            result[i] = jit_state.Reg(i);
        }
        return result;
    }

    void SetRegisters(const std::array<u64, 31>& value) {
        for (size_t i = 0; i < value.size(); ++i) {
            jit_state.Reg(i) = value[i];
        }
    }

    Vector GetVector(size_t index) const {
        const u64* const vec = jit_state.Vec(index);
        return {vec[0], vec[1]};
    }

    void SetVector(size_t index, Vector value) {
        u64* const vec = jit_state.Vec(index);
        vec[0] = value[0];
        vec[1] = value[1];
    }

    std::array<Vector, 32> GetVectors() const {
        std::array<Vector, 32> ret;
        for (size_t i = 0; i < ret.size(); ++i) {
            std::memcpy(&ret[i], jit_state.Vec(i), sizeof(Vector));
        }
        return ret;
    }

    void SetVectors(const std::array<Vector, 32>& value) {
        for (size_t i = 0; i < value.size(); ++i) {
            std::memcpy(jit_state.Vec(i), &value[i], sizeof(Vector));
        }
    }

    u32 GetFpcr() const {
        return jit_state.GetFpcr();
    }

    void SetFpcr(u32 value) {
        jit_state.SetFpcr(value);
    }

    u32 GetFpsr() const {
        return jit_state.GetFpsr();
    }

    void SetFpsr(u32 value) {
        jit_state.SetFpsr(value);
    }

    u32 GetPstate() const {
        return jit_state.GetPstate();
    }

    void SetPstate(u32 value) {
        jit_state.SetPstate(value);
    }

    void ClearExclusiveState() {
        jit_state.exclusive_state = 0;
    }

    bool IsExecuting() const {
        return is_executing;
    }

    std::string Disassemble() const {
        const BlockOfCode& block_of_code = code->block_of_code;
        const size_t size = reinterpret_cast<const char*>(block_of_code.getCurr()) - reinterpret_cast<const char*>(block_of_code.GetCodeBegin());
        auto const* p = reinterpret_cast<const char*>(block_of_code.GetCodeBegin());
        return Common::DisassembleX64(p, p + size);
    }

private:
    void InitCoreState() {
        jit_state.nx2_core = {
            .dispatch_table = std::bit_cast<u64>(core_block->table.data()),
            .dispatch_mask = (u64{sizeof(DispatchEntry)} << dispatch_log2) - sizeof(DispatchEntry),
            .callbacks = std::bit_cast<u64>(conf.callbacks),
            .config = std::bit_cast<u64>(&conf),
            .tpidr_el0 = std::bit_cast<u64>(conf.tpidr_el0),
            .tpidrro_el0 = std::bit_cast<u64>(conf.tpidrro_el0),
            .monitor_address = conf.global_monitor != nullptr ? std::bit_cast<u64>(GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id)) : 0,
            .monitor_value = conf.global_monitor != nullptr ? std::bit_cast<u64>(GetExclusiveMonitorValuePointer(conf.global_monitor, conf.processor_id)) : 0,
            .lookup_argument = std::bit_cast<u64>(this),
            .run_tag = (conf.processor_id + 1) & A64EmitX64::Nx2RunCoreMask,
        };
        if (Nx2BranchLogEnabled()) {
            if (branch_log == nullptr) {
                std::scoped_lock lock{g_nx2_branch_logs.mutex};
                branch_log = g_nx2_branch_logs.logs.emplace_back(std::make_unique<Nx2BranchLogEntry[]>(Nx2BranchLogSize)).get();
            }
            jit_state.nx2_core.branch_log = std::bit_cast<u64>(branch_log);
        }
    }

    /// What the compiled code gets as its state pointer.
    [[nodiscard]] void* BiasedState() {
        return reinterpret_cast<u8*>(&jit_state) + A64JitState::Bias;
    }

    /// Makes `next` the code this core runs (nullptr: none). Only while it runs none.
    void UseCode(std::shared_ptr<Nx2Code> next) {
        if (code) {
            std::scoped_lock lock{code->emitter.nx2_mutex};
            code->emitter.Nx2RemoveDispatchTable(core_block->table.data());
        }
        if (next) {
            jit_state.rsb_miss = std::bit_cast<u64>(next->block_of_code.GetReturnFromRunCodeAddress());
        }
        jit_state.ResetRSB();
        if (code && next) {
            std::fill_n(core_block->table.data(), A64EmitX64::fast_dispatch_table_size, DispatchEntry{});
        }
        if (next) {
            std::scoped_lock lock{next->emitter.nx2_mutex};
            next->emitter.Nx2AddDispatchTable(core_block->table.data(), &jit_state.nx2_core.dispatch_mask);
        }
        std::scoped_lock lock{group->mutex}; // (ClearCache looks at it from other threads.)
        code.swap(next);
    }

    bool PrepareExecution() {
        ASSERT(!is_executing);
        if (!PerformRequestedCacheInvalidation(
                static_cast<HaltReason>(Atomic::Load(&jit_state.halt_reason)))) {
            return false;
        }
        is_executing = true;
        return true;
    }

    HaltReason FinishExecution(HaltReason reason) {
        if (!PerformRequestedCacheInvalidation(reason)) {
            reason |= HaltReason::CodeGenerationFailure;
        }
        is_executing = false;
        return reason;
    }

    static CodePtr GetCurrentBlockThunk(void* state) {
        auto& self = *static_cast<Jit::Impl*>(state);
        if (const CodePtr entrypoint = self.GetCurrentBlock()) {
            return entrypoint;
        }
        if (self.code->failed.load(std::memory_order_relaxed)) {
            self.HaltExecution(HaltReason::CodeGenerationFailure);
        }
        return self.code->block_of_code.GetForceReturnFromRunCodeAddress();
    }

    IR::LocationDescriptor GetCurrentLocation() const {
        return IR::LocationDescriptor{jit_state.GetUniqueHash()};
    }

    CodePtr GetCurrentBlock() {
        std::atomic<u32>& urgent = code->urgent;
        urgent.fetch_add(1, std::memory_order_relaxed);
        const CodePtr result = GetBlock(GetCurrentLocation());
        urgent.fetch_sub(1, std::memory_order_relaxed);
        return result;
    }

    /// The current block, through this core's dispatch table (no lock when it is there).
    CodePtr GetDispatchBlock() {
        if (!conf.HasOptimization(OptimizationFlag::FastDispatch)) {
            return GetCurrentBlock();
        }
        const u64 location = GetCurrentLocation().Value();
        DispatchEntry& entry = (*code->emitter.fast_dispatch_table_lookup)(location, core_block->table.data(), jit_state.nx2_core.dispatch_mask);
        std::atomic_ref known{entry.location_descriptor};
        if (known.load(std::memory_order_acquire) == location) {
            return entry.code_ptr;
        }
        // In this order (like the compiled dispatcher): if the block is dropped between the last
        // two steps, the entry is no longer its.
        known.store(location, std::memory_order_seq_cst);
        const CodePtr entrypoint = GetCurrentBlock();
        if (entrypoint != nullptr) {
            std::atomic_ref{entry.code_ptr}.store(entrypoint, std::memory_order_release);
        } else {
            known.store(DispatchEntry{}.location_descriptor, std::memory_order_release);
        }
        return entrypoint;
    }

    CodePtr GetCurrentSingleStep() {
        return GetBlock(A64::LocationDescriptor{GetCurrentLocation()}.SetSingleStepping(true));
    }

    /// The code of a block this core is about to run (or, Mode::Ahead, that it may run later).
    CodePtr GetBlock(IR::LocationDescriptor descriptor, Nx2Code::Mode mode = Nx2Code::Mode::Run) {
        std::unique_lock lock{code->emitter.nx2_mutex};
        if (auto* const block = code->emitter.Nx2FindBlock(descriptor)) {
            return block->entrypoint;
        }
        if (code->failed.load(std::memory_order_relaxed))
            return nullptr;

        if (code->full.load(std::memory_order_relaxed) ||
            code->block_of_code.SpaceRemaining() < Nx2Code::MINIMUM_REMAINING_CODESIZE) {
            if (mode == Nx2Code::Mode::Ahead) {
                return nullptr;
            }
            // Every core leaves this code for new code; this one at once.
            lock.unlock();
            g_jit_stats.full_evictions.fetch_add(1, std::memory_order_relaxed);
            ClearCache();
            if (is_executing) {
                return nullptr;
            }
            PerformRequestedCacheInvalidation(HaltReason::CacheInvalidation);
            return GetBlock(descriptor, mode);
        }

        const auto get_code = [this](u64 vaddr) { return conf.callbacks->MemoryReadCode(vaddr); };
        const CodePtr entrypoint = code->Compile(ir_block, descriptor, mode, conf, get_code, lock);
        if (entrypoint == nullptr && mode != Nx2Code::Mode::Ahead &&
            code->full.load(std::memory_order_relaxed)) {
            lock.unlock();
            return GetBlock(descriptor, mode);
        }
        return entrypoint;
    }

public:
    /// Cores that share their code share the work: each takes the next block nobody has.
    std::size_t Precompile(const std::uint64_t* descriptors, std::size_t count, std::size_t start,
                           const std::atomic<bool>* stop, std::uint64_t budget_ns) {
        const auto begin = std::chrono::steady_clock::now();
        PerformRequestedCacheInvalidation(static_cast<HaltReason>(Atomic::Load(&jit_state.halt_reason)));
        {
            std::scoped_lock lock{code->emitter.nx2_mutex};
            if (code->ahead_list != descriptors) {
                code->ahead_list = descriptors;
                code->ahead_next.store(start, std::memory_order_relaxed);
            }
        }
        code->StartPromoting();
        while (code->ahead_next.load(std::memory_order_relaxed) < count) {
            if ((stop != nullptr && stop->load(std::memory_order_relaxed)) ||
                std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - begin)
                                  .count()) > budget_ns) {
                break;
            }
            if (code->urgent.load(std::memory_order_relaxed) != 0) {
                std::this_thread::yield();
                continue;
            }
            {
                // The rest is for what this run meets: filled from the start, all of it would be
                // dropped and compiled again in the middle of the game.
                std::scoped_lock lock{code->emitter.nx2_mutex};
                if (code->block_of_code.Nx2ColdUsed() > 0.5) {
                    if (!code->ahead_logged.exchange(true)) {
                        LOG_INFO(Core_ARM, "JIT: {} of {} blocks compiled ahead, half of the room",
                                 code->ahead_next.load(std::memory_order_relaxed), count);
                    }
                    code->ahead_next.store(count, std::memory_order_relaxed);
                    break;
                }
            }
            const std::size_t i = code->ahead_next.fetch_add(1, std::memory_order_relaxed);
            if (i < count && GetBlock(IR::LocationDescriptor{descriptors[i]}, Nx2Code::Mode::Ahead) == nullptr) {
                break;
            }
        }
        const std::size_t next = (std::min)(code->ahead_next.load(std::memory_order_relaxed), count);
        if (next == count && !code->ahead_logged.exchange(true)) {
            const auto [hot, cold] = code->block_of_code.Nx2CodeBytes();
            LOG_INFO(Core_ARM, "JIT: {} blocks compiled ahead: {} MiB of hot code, {} MiB of cold",
                     count, hot >> 20, cold >> 20);
        }
        return next;
    }

private:
    bool PerformRequestedCacheInvalidation(HaltReason hr) {
        if (Has(hr, HaltReason::CacheInvalidation)) {
            ClearHalt(HaltReason::CacheInvalidation);
            jit_state.ResetRSB();
            std::shared_ptr<Nx2Code> current;
            {
                std::scoped_lock lock{group->mutex};
                current = group->current;
            }
            if (current != code) {
                UseCode(std::move(current));
            }
        }
        return !code->failed.load(std::memory_order_relaxed);
    }

    IR::Block ir_block = {LocationDescriptor(0, FP::FPCR(0), false)};
    const UserConfig conf;
    const CoreBlockPtr core_block;
    A64JitState& jit_state;
    size_t dispatch_log2 = Nx2DispatchLog2(); ///< How much of the dispatch table is used
    Nx2BranchLogEntry* branch_log = nullptr;
    std::shared_ptr<Nx2CodeGroup> group;
    std::shared_ptr<Nx2Code> code; ///< what this core runs
    bool is_executing = false;
};

Jit::Jit(UserConfig conf)
        : impl(std::make_unique<Jit::Impl>(this, conf)) {}

Jit::~Jit() = default;

HaltReason Jit::Run() {
    return impl->Run();
}

HaltReason Jit::Step() {
    return impl->Step();
}

std::size_t Jit::Precompile(const std::uint64_t* descriptors, std::size_t count, std::size_t start,
                            const std::atomic<bool>* stop, std::uint64_t budget_ns) {
    return impl->Precompile(descriptors, count, start, stop, budget_ns);
}

void Jit::Nx2SetDispatchLog2(std::size_t log2) {
    impl->Nx2SetDispatchLog2(log2);
}

void Jit::ClearCache() {
    impl->ClearCache();
}

void Jit::InvalidateCacheRange(u64 start_address, size_t length) {
    impl->InvalidateCacheRange(start_address, length);
}

void Jit::Reset() {
    impl->Reset();
}

void Jit::HaltExecution(HaltReason hr) {
    impl->HaltExecution(hr);
}

void Jit::ClearHalt(HaltReason hr) {
    impl->ClearHalt(hr);
}

u64 Jit::GetSP() const {
    return impl->GetSP();
}

void Jit::SetSP(u64 value) {
    impl->SetSP(value);
}

u64 Jit::GetPC() const {
    return impl->GetPC();
}

void Jit::SetPC(u64 value) {
    impl->SetPC(value);
}

u64 Jit::GetRegister(size_t index) const {
    return impl->GetRegister(index);
}

void Jit::SetRegister(size_t index, u64 value) {
    impl->SetRegister(index, value);
}

std::array<u64, 31> Jit::GetRegisters() const {
    return impl->GetRegisters();
}

void Jit::SetRegisters(const std::array<u64, 31>& value) {
    impl->SetRegisters(value);
}

Vector Jit::GetVector(size_t index) const {
    return impl->GetVector(index);
}

void Jit::SetVector(size_t index, Vector value) {
    impl->SetVector(index, value);
}

std::array<Vector, 32> Jit::GetVectors() const {
    return impl->GetVectors();
}

void Jit::SetVectors(const std::array<Vector, 32>& value) {
    impl->SetVectors(value);
}

u32 Jit::GetFpcr() const {
    return impl->GetFpcr();
}

void Jit::SetFpcr(u32 value) {
    impl->SetFpcr(value);
}

u32 Jit::GetFpsr() const {
    return impl->GetFpsr();
}

void Jit::SetFpsr(u32 value) {
    impl->SetFpsr(value);
}

u32 Jit::GetPstate() const {
    return impl->GetPstate();
}

void Jit::SetPstate(u32 value) {
    impl->SetPstate(value);
}

void Jit::ClearExclusiveState() {
    impl->ClearExclusiveState();
}

bool Jit::IsExecuting() const {
    return impl->IsExecuting();
}

std::string Jit::Disassemble() const {
    return impl->Disassemble();
}

}  // namespace Dynarmic::A64
