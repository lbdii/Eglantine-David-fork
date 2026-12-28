// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <atomic>
#include <cstdlib>
#include <mutex>
#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "common/jit_guest_map.h"

#include <fmt/format.h>
#include <fmt/ostream.h>
#include "common/assert.h"
#include "common/common_types.h"
#include "dynarmic/ir/terminal.h"
#include "dynarmic/mcl/integer_of_size.hpp"
#include <boost/container/static_vector.hpp>

#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/nx2_zero_extend.h"
#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/backend/x64/stack_layout.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/interface/jit_stats.h"
#include "dynarmic/interface/nx2_jit_options.h"
#include "dynarmic/ir/nx2_late_passes.h"

// TODO: Have ARM flags in host flags and not have them use up GPR registers unless necessary.
// TODO: Actually implement that proper instruction selector you've always wanted to sweetheart.

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

A64EmitContext::A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block, boost::container::stable_vector<Xbyak::Label>& shared_labels)
    : EmitContext(reg_alloc, block, shared_labels)
    , conf(conf)
{}

A64::LocationDescriptor A64EmitContext::Location() const {
    return A64::LocationDescriptor{block.Location()};
}

bool A64EmitContext::IsSingleStep() const {
    return Location().SingleStepping();
}

FP::FPCR A64EmitContext::FPCR(bool fpcr_controlled) const {
    return fpcr_controlled ? Location().FPCR() : Location().FPCR().ASIMDStandardValue();
}

namespace {
/// The address of something in the state, by the pointer that reaches it with a short displacement.
[[nodiscard]] Xbyak::RegExp StateAt(size_t offset) {
    if (offset >= 256 && offset < 512) {
        return rbp + (static_cast<s32>(offset) - static_cast<s32>(A64JitState::SecondBias));
    }
    return r15 + (static_cast<s32>(offset) - static_cast<s32>(A64JitState::Bias));
}
#define A64_STATE_AT(field) StateAt(offsetof(A64JitState, field))
} // Anonymous namespace

A64EmitX64::A64EmitX64(BlockOfCode& code, A64::UserConfig conf)
        : EmitX64(code), conf(conf) {
    GenMemory128Accessors();
    GenFastmemFallbacks();
    GenTerminalHandlers();
    code.PreludeComplete();
    nx2_compact = Nx2SupportsCompact() && Nx2Has(Nx2CompactLinks) && code.Nx2HasCold();

    if (conf.fastmem_pointer.has_value()) {
        exception_handler.SetFastmemCallback([this](u64 rip_) {
            // (On the thread that ran the access; another core may be compiling.)
            std::scoped_lock lock{nx2_mutex};
            return FastmemCallback(rip_);
        });
    }
}

A64EmitX64::~A64EmitX64() = default;

#ifdef NX2_OPBYTES
u64 nx2_op_bytes[2048], nx2_op_count[2048], nx2_terminal_bytes, nx2_block_bytes, nx2_block_count, nx2_pad_bytes;
#endif

int A64EmitX64::Emit(IR::Block& block, CodePtr& output) try {
    if (conf.very_verbose_debugging_output) [[unlikely]] {
        std::puts(IR::DumpBlock(block).c_str());
    }

    code.EnableWriting();
    new (&this->reg_alloc) RegAlloc{[this] {
        std::bitset<32> gprs = any_gpr;
        if (conf.fastmem_pointer)
            gprs.reset(size_t(HostLoc::R13));
        if (conf.page_table)
            gprs.reset(size_t(HostLoc::R14));
        return gprs;
    }(), any_xmm};

    A64EmitContext ctx{conf, reg_alloc, block, shared_labels};

    // (These compare positions in the code space: a value left by code emitted at the same place
    // before the cache was cleared must not match.)
    code.nx2_nzcv_store_end = nullptr;
    code.nx2_branch = {};

    // v345: a block compiled ahead goes to cold code whole.
    const bool nx2_whole_cold = nx2_ahead && code.Nx2HasCold();
    if (nx2_whole_cold) {
        code.Nx2SwitchToCold();
    }

    // Start emitting. (v348: blocks were aligned to 16 bytes: 7 of the 165 of an average one, when
    // what limits the guest is how much of its code the caches hold.)
    static const int alignment = [] {
        const char* value = std::getenv("EDEN_NX2_JIT_ALIGN");
        return value != nullptr ? std::atoi(value) : 1;
    }();
    if (!nx2_compact) {
        code.align();
    } else if (alignment > 1) {
        code.align(alignment);
    }
    const auto* const entrypoint = code.getCurr();
    if (nx2_whole_cold && nx2_run_slots != nullptr && nx2_run_blocks.size() < Nx2RunSlots) {
        // It says that it runs: when, and on which core. (No host register is in use here.)
        const u32* const slot = nx2_run_slots + nx2_run_blocks.size();
        nx2_run_blocks.push_back(block.Location());
        Xbyak::Label said;
        code.cmp(code.dword[code.rip + slot], 0);
        code.jne(said, code.T_SHORT);
        code.rdtsc();
        code.and_(eax, u32(~Nx2RunCoreMask));
        code.or_(eax, dword[code.ABI_JIT_PTR + A64_STATE(nx2_core.run_tag)]);
        code.mov(code.dword[code.rip + slot], eax);
        code.L(said);
    }
    // (Eglantine v240: no rbp frame chain, which each block built and tore down; v348: rbp points
    // to the state, A64JitState::SecondBias.)

    DEBUG_ASSERT(block.GetCondition() == IR::Cond::AL);
    typedef void (EmitX64::*EmitHandlerFn)(EmitContext& context, IR::Inst* inst);
    constexpr EmitHandlerFn opcode_handlers[] = {
#define OPCODE(name, type, ...) &EmitX64::Emit##name,
#define A32OPC(name, type, ...)
#define A64OPC(name, type, ...)
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    };
    typedef void (A64EmitX64::*A64EmitHandlerFn)(A64EmitContext& context, IR::Inst* inst);
    constexpr A64EmitHandlerFn a64_handlers[] = {
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) &A64EmitX64::EmitA64##name,
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    };

    for (auto& inst : block.instructions) {
        auto const opcode = inst.GetOpcode();
#ifdef NX2_OPBYTES
        const auto* const nx2_op_begin = code.getCurr();
#endif
        // Call the relevant Emit* member function.
        switch (opcode) {
#define OPCODE(name, type, ...) case IR::Opcode::name: goto opcode_branch;
#define A32OPC(name, type, ...)
#define A64OPC(name, type, ...) case IR::Opcode::A64##name: goto a64_branch;
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
        default:
            UNREACHABLE();
        }
opcode_branch:
        (this->*opcode_handlers[size_t(opcode)])(ctx, &inst);
        goto finish_this_inst;
a64_branch:
        (this->*a64_handlers[size_t(opcode) - std::size(opcode_handlers)])(ctx, &inst);
finish_this_inst:
        ctx.reg_alloc.EndOfAllocScope();
#ifdef NX2_OPBYTES
        nx2_op_bytes[size_t(opcode)] += code.getCurr() - nx2_op_begin;
        nx2_op_count[size_t(opcode)] += 1;
#endif
#ifndef NDEBUG
        if (conf.very_verbose_debugging_output)
            EmitVerboseDebuggingOutput(reg_alloc);
#endif
    }

    reg_alloc.AssertNoMoreUses();
    if (conf.enable_cycle_counting)
        EmitAddCycles(block.CycleCount());
#ifdef NX2_OPBYTES
    const auto* const nx2_terminal_begin = code.getCurr();
#endif
    EmitTerminal(block.terminal, ctx.Location().SetSingleStepping(false), ctx.IsSingleStep());
#ifdef NX2_OPBYTES
    nx2_terminal_bytes += code.getCurr() - nx2_terminal_begin;
    nx2_block_bytes += code.getCurr() - entrypoint;
    nx2_pad_bytes += (-reinterpret_cast<u64>(code.getCurr())) % 16;
    ++nx2_block_count;
#endif
    if (code.Nx2HasCold()) {
        // v304: the fault paths (one call and one jump per memory access, a quarter of the bytes)
        // are emitted elsewhere.
        if (!ctx.deferred_emits.empty()) {
            if (!nx2_whole_cold) {
                code.Nx2SwitchToCold();
            }
            for (auto& deferred_emit : ctx.deferred_emits)
                deferred_emit();
            if (!nx2_whole_cold) {
                code.Nx2SwitchToHot();
            }
        }
    } else {
        code.int3();
        for (auto& deferred_emit : ctx.deferred_emits)
            deferred_emit();
        code.int3();
    }

    const size_t size = size_t(code.getCurr() - entrypoint);
    if (nx2_whole_cold) {
        Nx2EmitMissingExits();
        code.Nx2SwitchToHot();
    }

    const A64::LocationDescriptor descriptor{block.Location()};
    const A64::LocationDescriptor end_location{block.EndLocation()};

    const auto nx2_ranges = A64::Nx2TakeSuperblockRanges(descriptor.PC());
    if (nx2_ranges.empty()) {
        const auto range = boost::icl::discrete_interval<u64>::closed(descriptor.PC(), end_location.PC() - 1);
        block_ranges.AddRange(range, descriptor);
    } else {
        for (const auto& [start, end] : nx2_ranges) {
            if (end > start) {
                block_ranges.AddRange(boost::icl::discrete_interval<u64>::closed(start, end - 1), descriptor);
            }
        }
    }

    if (::Common::JitGuestMap::Enabled()) [[unlikely]] {
        ::Common::JitGuestMap::Register(reinterpret_cast<u64>(entrypoint),
                                        reinterpret_cast<u64>(entrypoint) + size,
                                        A64::LocationDescriptor{descriptor}.PC());
    }
    auto bdesc = RegisterBlock(descriptor, entrypoint, size);
    code.DisableWriting();
    shared_labels.clear();
    output = bdesc.entrypoint;
    return 0;
} catch (const Xbyak::Error& error) {
    if (code.Nx2InCold()) {
        nx2_missing_exits.clear();
        code.Nx2SwitchToHot();
    }
    code.DisableWriting();
    return static_cast<int>(error);
}

void A64EmitX64::ClearCache() {
    EmitX64::ClearCache();
    block_ranges.ClearCache();
    for (auto& infos : fastmem_patch_info) {
        infos.clear();
    }
}

int A64EmitX64::InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges) {
    return InvalidateBasicBlocks(block_ranges.InvalidateRanges(ranges));
}

void A64EmitX64::Nx2AddDispatchTable(FastDispatchEntry* table, const u64* mask) {
    nx2_dispatch_tables.emplace_back(table, mask);
}

void A64EmitX64::Nx2RemoveDispatchTable(FastDispatchEntry* table) {
    std::erase_if(nx2_dispatch_tables, [table](const auto& entry) { return entry.first == table; });
}

void A64EmitX64::Nx2ForgetTarget(IR::LocationDescriptor location) {
    if (!conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        return;
    }
    for (const auto& [table, mask] : nx2_dispatch_tables) {
        // Only the descriptor: the core that owns the table may have just compared it, and goes to
        // the code of before then, which stays where it is.
        FastDispatchEntry& entry = (*fast_dispatch_table_lookup)(location.Value(), table, *mask);
        std::atomic_ref{entry.location_descriptor}.store(FastDispatchEntry{}.location_descriptor, std::memory_order_release);
    }
}

void A64EmitX64::GenTerminalHandlers() {
    // The location descriptor ends up in rbx. It has to match up with A64::LocationDescriptor::UniqueHash.
    const auto calculate_location_descriptor = [this] {
        code.mov(rcx, A64::LocationDescriptor::pc_mask);
        code.mov(rbx, qword[A64_STATE_AT(pc)]);
        code.and_(rbx, rcx);
        code.or_(rbx, qword[code.ABI_JIT_PTR + A64_STATE(fpcr_descriptor)]);
    };

    Xbyak::Label fast_dispatch_cache_miss;
    Xbyak::Label rsb_cache_miss;

    // Calls (PushReturn): rax is where the guest returns to, rcx the code there.
    code.align();
    nx2_push_return_link = code.getCurr<const void*>();
    code.mov(qword[code.ABI_JIT_PTR + A64RegDisp(30)], rax);
    nx2_push_return = code.getCurr<const void*>();
    code.mov(edx, dword[code.ABI_JIT_PTR + A64_STATE(rsb_ptr)]);
    code.mov(qword[code.ABI_JIT_PTR + rdx + A64_STATE(rsb) + offsetof(A64JitState::RSBEntry, pc)], rax);
    code.mov(qword[code.ABI_JIT_PTR + rdx + A64_STATE(rsb) + offsetof(A64JitState::RSBEntry, code)], rcx);
    code.add(edx, u32(sizeof(A64JitState::RSBEntry)));
    code.and_(edx, u32(A64JitState::RsbPtrMask()));
    code.mov(dword[code.ABI_JIT_PTR + A64_STATE(rsb_ptr)], edx);
    code.ret();

    code.align();
    terminal_handler_pop_rsb_hint = code.getCurr<const void*>();
    code.mov(rbx, qword[A64_STATE_AT(pc)]);
    code.mov(edx, dword[code.ABI_JIT_PTR + A64_STATE(rsb_ptr)]);
    code.sub(edx, u32(sizeof(A64JitState::RSBEntry)));
    code.and_(edx, u32(A64JitState::RsbPtrMask()));
    code.cmp(rbx, qword[code.ABI_JIT_PTR + rdx + A64_STATE(rsb) + offsetof(A64JitState::RSBEntry, pc)]);
    code.mov(dword[code.ABI_JIT_PTR + A64_STATE(rsb_ptr)], edx);
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.jne(rsb_cache_miss, code.T_NEAR);
    } else {
        code.jne(code.GetReturnFromRunCodeAddress());
    }
    code.jmp(ptr[code.ABI_JIT_PTR + rdx + A64_STATE(rsb) + offsetof(A64JitState::RSBEntry, code)]);
    PerfMapRegister(terminal_handler_pop_rsb_hint, code.getCurr(), "a64_terminal_handler_pop_rsb_hint");
    if (::Common::JitGuestMap::Enabled()) {
        // (In the profiles: guest addresses 4 and 8.)
        ::Common::JitGuestMap::Register(std::bit_cast<u64>(terminal_handler_pop_rsb_hint), code.getCurr<u64>(), 4);
    }

    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.align();
        terminal_handler_fast_dispatch_hint = code.getCurr<const void*>();
        Xbyak::Label logged;
        const bool log = Nx2BranchLogEnabled();
        if (!log) {
            code.L(rsb_cache_miss);
        }
        calculate_location_descriptor();
        const auto log_branch = [this](u32 kind) {
            // (Everything but rbx and the pointers to the guest's memory and state is free here.)
            code.rdtsc();
            code.mov(edi, dword[code.ABI_JIT_PTR + A64_STATE(nx2_core.branch_log_next)]);
            code.mov(r8, rdi);
            code.shl(r8, 4);
            code.add(r8, qword[code.ABI_JIT_PTR + A64_STATE(nx2_core.branch_log)]);
            code.add(edi, 1);
            code.and_(edi, u32(Nx2BranchLogSize - 1));
            code.mov(dword[code.ABI_JIT_PTR + A64_STATE(nx2_core.branch_log_next)], edi);
            code.mov(dword[r8], ebx);
            code.mov(ecx, dword[code.ABI_JIT_PTR + A64RegDisp(30)]);
            code.mov(dword[r8 + 4], ecx);
            code.mov(dword[r8 + 8], kind);
            code.mov(dword[r8 + 12], eax);
        };
        if (log) {
            log_branch(1);
            code.jmp(logged, code.T_NEAR);
        }
        if (log) {
            code.L(rsb_cache_miss);
            calculate_location_descriptor();
            log_branch(2);
            code.L(logged);
        }
        // (An entry per instruction address, neighbours together.)
        code.mov(r12d, ebx);
        code.shl(r12d, 2);
        code.and_(r12d, dword[code.ABI_JIT_PTR + A64_STATE(nx2_core.dispatch_mask)]);
        code.add(r12, qword[code.ABI_JIT_PTR + A64_STATE(nx2_core.dispatch_table)]);
        code.cmp(rbx, qword[r12 + offsetof(FastDispatchEntry, location_descriptor)]);
        code.jne(fast_dispatch_cache_miss, code.T_NEAR);
        code.jmp(ptr[r12 + offsetof(FastDispatchEntry, code_ptr)]);
        code.L(fast_dispatch_cache_miss);
        code.mov(qword[r12 + offsetof(FastDispatchEntry, location_descriptor)], rbx);
        code.LookupBlock();
        code.mov(ptr[r12 + offsetof(FastDispatchEntry, code_ptr)], rax);
        code.jmp(rax);
        PerfMapRegister(terminal_handler_fast_dispatch_hint, code.getCurr(), "a64_terminal_handler_fast_dispatch_hint");
        if (::Common::JitGuestMap::Enabled()) {
            ::Common::JitGuestMap::Register(std::bit_cast<u64>(terminal_handler_fast_dispatch_hint), code.getCurr<u64>(), 8);
        }

        code.align();
        fast_dispatch_table_lookup = code.getCurr<FastDispatchEntry& (*)(u64, FastDispatchEntry*, u64)>();
        code.mov(code.ABI_PARAM1.cvt32(), code.ABI_PARAM1.cvt32());
        code.shl(code.ABI_PARAM1.cvt32(), 2);
        code.and_(code.ABI_PARAM1, code.ABI_PARAM3);
        code.lea(code.ABI_RETURN, code.ptr[code.ABI_PARAM2 + code.ABI_PARAM1]);
        code.ret();
        PerfMapRegister(fast_dispatch_table_lookup, code.getCurr(), "a64_fast_dispatch_table_lookup");
    }
}

void A64EmitX64::PushReturn(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const IR::LocationDescriptor target{args[0].GetImmediateU64()};
    const u64 pc = A64::LocationDescriptor{target}.PC();
    const bool sets_link = inst->nx2_kind != 0; // (ir/nx2_late_passes.cpp)

    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
        if (sets_link) {
            const Xbyak::Reg64 link = ctx.reg_alloc.ScratchGpr(code);
            code.mov(link, pc);
            code.mov(qword[code.ABI_JIT_PTR + A64RegDisp(30)], link);
        }
        return;
    }

    // Eglantine v348: 17 bytes a call instead of 56 (with the write of X30): the rest is in one
    // place for all (GenTerminalHandlers).
    ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
    ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
    ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);

    const auto block = GetBasicBlock(target);
    const CodePtr target_code = block ? block->entrypoint : code.GetReturnFromRunCodeAddress();
    code.mov(rax, pc);
    if (Nx2Compact()) {
        // lea rcx, [rip + rel32]
        Nx2AlignRel32(3);
        code.db(0x48);
        code.db(0x8D);
        code.db(0x0D);
        AddPatchLocation(target, PatchKind::MovRcx);
        const size_t offset = code.getCurr<const u8*>() - code.getCode();
        code.dd(0);
        Nx2WriteRel32(offset, target_code);
    } else {
        AddPatchLocation(target, PatchKind::MovRcx);
        EmitPatchMovRcx(target_code);
    }
    code.call(sets_link ? nx2_push_return_link : nx2_push_return);
}

void A64EmitX64::EmitA64SetCheckBit(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg8 to_store = ctx.reg_alloc.UseGpr(code, args[0]).cvt8();
    code.mov(code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], to_store);
}

void A64EmitX64::EmitA64GetCFlag(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, dword[code.ABI_JIT_PTR + A64_STATE(cpsr_nzcv)]);
    code.shr(result, NZCV::x64_c_flag_bit);
    code.and_(result, 1);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.ScratchGpr(code).cvt32();

    code.mov(nzcv_raw, dword[code.ABI_JIT_PTR + A64_STATE(cpsr_nzcv)]);

    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr(code).cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pext(nzcv_raw, nzcv_raw, tmp);
        code.shl(nzcv_raw, 28);
    } else {
        code.and_(nzcv_raw, NZCV::x64_mask);
        code.imul(nzcv_raw, nzcv_raw, NZCV::from_x64_multiplier);
        code.and_(nzcv_raw, NZCV::arm_mask);
    }

    ctx.reg_alloc.DefineValue(code, inst, nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.UseScratchGpr(code, args[0]).cvt32();

    code.shr(nzcv_raw, 28);
    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr(code).cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pdep(nzcv_raw, nzcv_raw, tmp);
    } else {
        code.imul(nzcv_raw, nzcv_raw, NZCV::to_x64_multiplier);
        code.and_(nzcv_raw, NZCV::x64_mask);
    }
    code.mov(dword[code.ABI_JIT_PTR + A64_STATE(cpsr_nzcv)], nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCV(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 to_store = ctx.reg_alloc.UseScratchGpr(code, args[0]).cvt32();
    code.mov(dword[A64_STATE_AT(cpsr_nzcv)], to_store);
    code.nx2_nzcv_store_end = code.getCurr();
    code.nx2_nzcv_store_reg = to_store.getIdx();
}

void A64EmitX64::EmitA64GetW(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();

    code.mov(result, dword[code.ABI_JIT_PTR + A64RegDisp(static_cast<size_t>(reg))]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetX(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);

    code.mov(result, qword[code.ABI_JIT_PTR + A64RegDisp(static_cast<size_t>(reg))]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetS(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[StateAt(A64VecOffset(static_cast<size_t>(vec)))];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movd(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetD(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[StateAt(A64VecOffset(static_cast<size_t>(vec)))];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movq(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetQ(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[StateAt(A64VecOffset(static_cast<size_t>(vec)))];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movaps(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetSP(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    code.mov(result, qword[code.ABI_JIT_PTR + A64_STATE(sp)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, dword[code.ABI_JIT_PTR + A64_STATE(fpcr)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

static u32 GetFPSRImpl(A64JitState* jit_state) {
    return jit_state->GetFpsr();
}

void A64EmitX64::EmitA64GetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, inst);
    code.lea(code.ABI_PARAM1, ptr[code.ABI_JIT_PTR - A64JitState::Bias]);
    code.stmxcsr(code.dword[code.ABI_JIT_PTR + A64_STATE(guest_MXCSR)]);
    code.CallFunction(GetFPSRImpl);
}

void A64EmitX64::EmitA64SetW(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[code.ABI_JIT_PTR + A64RegDisp(static_cast<size_t>(reg))];
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (Nx2KnownZeroAbove(inst->GetArg(1), 32) && args[1].IsInGpr(ctx.reg_alloc)) {
        code.mov(addr, ctx.reg_alloc.UseGpr(code, args[1]));
    } else if (Nx2Has(Nx2ZeroExtend) && args[1].IsImmediate()) {
        code.mov(addr, ctx.reg_alloc.UseGpr(code, args[1])); // (mov r32, imm32)
    } else if (Nx2Has(Nx2LeaCopies)) {
        const Xbyak::Reg64 source = ctx.reg_alloc.UseGpr(code, args[1]);
        const Xbyak::Reg64 to_store = ctx.reg_alloc.ScratchGpr(code);
        code.mov(to_store.cvt32(), source.cvt32());
        code.mov(addr, to_store);
    } else {
        // TODO: zext tracking, xmm variant
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseScratchGpr(code, args[1]);
        code.mov(to_store.cvt32(), to_store.cvt32());
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetX(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[code.ABI_JIT_PTR + A64RegDisp(static_cast<size_t>(reg))];
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (args[1].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[1]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetS(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[StateAt(A64VecOffset(static_cast<size_t>(vec)))];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
    if (Nx2XmmZeroAbove(inst->GetArg(1), 32)) {
        code.movaps(addr, to_store);
        return;
    }
    const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm(code);
    if (code.HasHostFeature(HostFeature::AVX)) {
        code.vinsertps(tmp, to_store, to_store, 0b1110);
        code.movaps(addr, tmp);
        return;
    }
    // TODO: Optimize
    code.pxor(tmp, tmp);
    code.movss(tmp, to_store);
    code.movaps(addr, tmp);
}

void A64EmitX64::EmitA64SetD(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[StateAt(A64VecOffset(static_cast<size_t>(vec)))];

    if (Nx2XmmZeroAbove(inst->GetArg(1), 64)) {
        code.movaps(addr, ctx.reg_alloc.UseXmm(code, args[1]));
        return;
    }
    if (code.HasHostFeature(HostFeature::AVX)) {
        const Xbyak::Xmm source = ctx.reg_alloc.UseXmm(code, args[1]);
        const Xbyak::Xmm to_store = ctx.reg_alloc.ScratchXmm(code);
        code.vmovq(to_store, source);
        code.movaps(addr, to_store);
        return;
    }
    const Xbyak::Xmm to_store = ctx.reg_alloc.UseScratchXmm(code, args[1]);
    code.movq(to_store, to_store);  // TODO: Remove when able
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetQ(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[StateAt(A64VecOffset(static_cast<size_t>(vec)))];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetSP(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[code.ABI_JIT_PTR + A64_STATE(sp)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[0]);
        code.mov(addr, to_store);
    }
}

static void SetFPCRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpcr(value);
}

void A64EmitX64::EmitA64SetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0]);
    code.lea(code.ABI_PARAM1, ptr[code.ABI_JIT_PTR - A64JitState::Bias]);
    code.CallFunction(SetFPCRImpl);
    code.ldmxcsr(code.dword[code.ABI_JIT_PTR + A64_STATE(guest_MXCSR)]);
}

static void SetFPSRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpsr(value);
}

void A64EmitX64::EmitA64SetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0]);
    code.lea(code.ABI_PARAM1, ptr[code.ABI_JIT_PTR - A64JitState::Bias]);
    code.CallFunction(SetFPSRImpl);
    code.ldmxcsr(code.dword[code.ABI_JIT_PTR + A64_STATE(guest_MXCSR)]);
}

void A64EmitX64::EmitA64SetPC(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[A64_STATE_AT(pc)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[0]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64CallSupervisor(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate());
    const u32 imm = args[0].GetImmediateU32();
    Nx2CoreCallback<&A64::UserCallbacks::CallSVC>().EmitCall(code, [&](RegList param) {
        code.mov(param[0], imm);
    });
    // The kernel would have to execute ERET to get here, which would clear exclusive state.
    code.mov(code.byte[code.ABI_JIT_PTR + A64_STATE(exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExceptionRaised(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate() && args[1].IsImmediate());
    const u64 pc = args[0].GetImmediateU64();
    const u64 exception = args[1].GetImmediateU64();
    Nx2CoreCallback<&A64::UserCallbacks::ExceptionRaised>().EmitCall(code, [&](RegList param) {
        code.mov(param[0], pc);
        code.mov(param[1], exception);
    });
}

void A64EmitX64::EmitA64DataCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[1], args[2]);
    Nx2CoreCallback<&A64::UserCallbacks::DataCacheOperationRaised>().EmitCall(code);
}

void A64EmitX64::EmitA64InstructionCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0], args[1]);
    Nx2CoreCallback<&A64::UserCallbacks::InstructionCacheOperationRaised>().EmitCall(code);
}

void A64EmitX64::EmitA64DataSynchronizationBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
    code.lfence();
}

void A64EmitX64::EmitA64DataMemoryBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
}

void A64EmitX64::EmitA64InstructionSynchronizationBarrier(A64EmitContext& ctx, IR::Inst*) {
    if (!conf.hook_isb) {
        return;
    }

    ctx.reg_alloc.HostCall(code, nullptr);
    Nx2CoreCallback<&A64::UserCallbacks::InstructionSynchronizationBarrierRaised>().EmitCall(code);
}

void A64EmitX64::EmitA64GetCNTFRQ(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.cntfrq_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetCNTPCT(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.wall_clock_cntpct && conf.inline_cntpct_tsc_factor != 0) {
        const Xbyak::Reg64 rax_reg = ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        const Xbyak::Reg64 rdx_reg = ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
        const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
        code.rdtsc();
        code.shl(rdx_reg, 32);
        code.or_(rax_reg, rdx_reg);
        code.mov(tmp, conf.inline_cntpct_tsc_base);
        code.sub(rax_reg, tmp);
        code.mov(tmp, conf.inline_cntpct_tsc_factor);
        code.mul(tmp);
        ctx.reg_alloc.DefineValue(code, inst, rdx_reg);
        return;
    }
    ctx.reg_alloc.HostCall(code, inst);
    if (!conf.wall_clock_cntpct) {
        code.UpdateTicks();
    }
    Nx2CoreCallback<&A64::UserCallbacks::GetCNTPCT>().EmitCall(code);
}

void A64EmitX64::EmitA64GetCTR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.ctr_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetDCZID(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.dczid_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidr_el0) {
        code.mov(result, qword[code.ABI_JIT_PTR + A64_STATE(nx2_core.tpidr_el0)]);
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetTPIDRRO(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidrro_el0) {
        code.mov(result, qword[code.ABI_JIT_PTR + A64_STATE(nx2_core.tpidrro_el0)]);
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64SetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(code, args[0]);
    const Xbyak::Reg64 addr = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidr_el0) {
        code.mov(addr, qword[code.ABI_JIT_PTR + A64_STATE(nx2_core.tpidr_el0)]);
        code.mov(qword[addr], value);
    }
}

std::string A64EmitX64::LocationDescriptorToFriendlyName(const IR::LocationDescriptor& ir_descriptor) const {
    const A64::LocationDescriptor descriptor{ir_descriptor};
    return fmt::format("a64_{:016X}_fpcr{:08X}",
                       descriptor.PC(),
                       descriptor.FPCR().Value());
}

namespace {
bool EmitTerminalImpl(A64EmitX64& e, IR::Term::ReturnToDispatch, IR::LocationDescriptor, bool) {
    e.code.ReturnFromRunCode();
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::LinkBlockFast terminal, IR::LocationDescriptor, bool is_single_step);

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::LinkBlock terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    // Eglantine v242: EDEN_JIT_FAST_FORWARD_LINK=1: a direct branch to a later address than the
    // block's own start skips the halt check (a cmp on halt_reason and a conditional jump at every
    // block end, ~3% of Ocarina of Time's JIT samples). Any loop goes back to an address at or
    // below some block's start, so every loop of direct branches still checks it at least once.
    static const bool fast_forward = [] {
        const char* value = std::getenv("EDEN_JIT_FAST_FORWARD_LINK");
        return value != nullptr && value[0] == '1';
    }();
    if (fast_forward && !e.conf.enable_cycle_counting &&
        A64::LocationDescriptor{terminal.next}.PC() >
            A64::LocationDescriptor{initial_location}.PC()) {
        return EmitTerminalImpl(e, IR::Term::LinkBlockFast{terminal.next}, initial_location,
                                is_single_step);
    }
    if (e.Nx2Compact() && !is_single_step) {
        e.code.cmp(dword[A64_STATE_AT(halt_reason)], 0);
        e.Nx2EmitLink(4 /* e */, terminal.next);
        // (The dispatcher this leaves for sees the halt request.)
        e.Nx2EmitExit(terminal.next);
        return true;
    }
    // Used for patches and linking
    if (e.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step) {
        if (e.conf.enable_cycle_counting) {
            e.code.cmp(qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, cycles_remaining)], 0);
            e.AddPatchLocation(terminal.next, EmitX64::PatchKind::Jg);
            if (const auto next_bb = e.GetBasicBlock(terminal.next)) {
                e.EmitPatchJg(terminal.next, next_bb->entrypoint);
            } else {
                e.EmitPatchJg(terminal.next);
            }
        } else {
            e.code.cmp(dword[A64_STATE_AT(halt_reason)], 0);
            e.AddPatchLocation(terminal.next, EmitX64::PatchKind::Jz);
            if (const auto next_bb = e.GetBasicBlock(terminal.next)) {
                e.EmitPatchJz(terminal.next, next_bb->entrypoint);
            } else {
                e.EmitPatchJz(terminal.next);
            }
        }
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + A64_STATE(pc)], rax);
        e.code.ForceReturnFromRunCode();
    } else {
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + A64_STATE(pc)], rax);
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::LinkBlockFast terminal, IR::LocationDescriptor, bool is_single_step) {
    if (e.Nx2Compact() && !is_single_step) {
        e.Nx2EmitLink(-1, terminal.next);
        return true;
    }
    if (e.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step) {
        e.AddPatchLocation(terminal.next, EmitX64::PatchKind::Jmp);
        if (auto next_bb = e.GetBasicBlock(terminal.next)) {
            e.EmitPatchJmp(terminal.next, next_bb->entrypoint);
        } else {
            e.EmitPatchJmp(terminal.next);
        }
    } else {
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + A64_STATE(pc)], rax);
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::PopRSBHint, IR::LocationDescriptor, bool is_single_step) {
    if (e.conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) && !is_single_step) {
        e.code.jmp(e.terminal_handler_pop_rsb_hint);
    } else {
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::FastDispatchHint, IR::LocationDescriptor, bool is_single_step) {
    if (!e.conf.HasOptimization(OptimizationFlag::FastDispatch) || is_single_step) {
        e.code.ReturnFromRunCode();
    } else {
        e.code.jmp(e.terminal_handler_fast_dispatch_hint);
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    if (e.code.nx2_branch.valid) {
        e.Nx2EmitBranch(terminal, initial_location, is_single_step);
        return true;
    }
    switch (terminal.if_) {
    case IR::Cond::AL:
    case IR::Cond::NV:
        e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
        break;
    default:
        Xbyak::Label pass = e.EmitCond(terminal.if_);
        e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
        e.code.L(pass);
        e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
        break;
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    Xbyak::Label fail;
    e.code.cmp(e.code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], u8(0));
    e.code.jz(fail);
    e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
    e.code.L(fail);
    e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    e.code.cmp(dword[A64_STATE_AT(halt_reason)], 0);
    e.code.jne(e.code.GetForceReturnFromRunCodeAddress());
    e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
    return true;
}

}

CodePtr A64EmitX64::Nx2ExitStub(const IR::LocationDescriptor& target_desc) {
    PatchInformation& info = patch_information[target_desc];
    if (info.exit_stub == 0) {
        const bool switched = !code.Nx2InCold();
        if (switched) {
            // (Dropping blocks makes stubs without a compilation, which would have seen to it.)
            if (!code.EnsureMemoryCommitted(256)) {
                throw Xbyak::Error(Xbyak::ERR_CANT_ALLOC);
            }
            code.Nx2SwitchToCold();
        }
        info.exit_stub = static_cast<u32>(code.getCurr<const u8*>() - code.getCode());
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[A64_STATE_AT(pc)], rax);
        code.jmp(code.GetReturnFromRunCodeAddress());
        if (switched) {
            code.Nx2SwitchToHot();
        }
    }
    return code.getCode() + info.exit_stub;
}

std::optional<IR::LocationDescriptor> A64EmitX64::Nx2PlainLink(const IR::Term::LeafTerminal& leaf, IR::LocationDescriptor initial_location, bool is_single_step) const {
    if (!Nx2Compact() || is_single_step) {
        return std::nullopt;
    }
    if (const auto* fast = std::get_if<IR::Term::LinkBlockFast>(&leaf)) {
        return fast->next;
    }
    if (const auto* link = std::get_if<IR::Term::LinkBlock>(&leaf)) {
        static const bool fast_forward = [] {
            const char* value = std::getenv("EDEN_JIT_FAST_FORWARD_LINK");
            return value != nullptr && value[0] == '1';
        }();
        if (fast_forward && A64::LocationDescriptor{link->next}.PC() > A64::LocationDescriptor{initial_location}.PC()) {
            return link->next;
        }
    }
    return std::nullopt;
}

A64EmitX64::Nx2Operands A64EmitX64::Nx2UseOperands(A64EmitContext& ctx, IR::Inst* inst, Argument& a, Argument& b, size_t a_index, u8 kind, u8 cond) {
    Nx2Operands result{.kind = kind, .cond = cond, .same = false, .imm = std::nullopt, .a = 0, .b = 0};
    const IR::Value value_a = inst->GetArg(a_index), value_b = inst->GetArg(a_index + 1);
    result.same = !value_a.IsImmediate() && !value_b.IsImmediate() && value_a.GetInst() == value_b.GetInst();
    if (kind >= Optimization::Nx2FlagFloat32) {
        result.a = ctx.reg_alloc.UseXmm(code, a).getIdx();
        result.b = result.same ? result.a : ctx.reg_alloc.UseXmm(code, b).getIdx();
        return result;
    }
    result.a = ctx.reg_alloc.UseGpr(code, a).getIdx();
    if (result.same) {
        result.b = result.a;
        return result;
    }
    if (b.IsImmediate()) {
        const u64 imm = value_b.GetImmediateAsU64();
        const bool wide = (kind & 1) != 0;
        const bool equality = cond == u8(IR::Cond::EQ) || cond == u8(IR::Cond::NE);
        const bool is_test = kind == Optimization::Nx2FlagTest32 || kind == Optimization::Nx2FlagTest64;
        if (!wide || s64(imm) == s64(s32(imm)) || (is_test && equality && (imm <= 0xFFFFFFFFu || std::has_single_bit(imm)))) {
            result.imm = imm;
            return result;
        }
    }
    result.b = ctx.reg_alloc.UseGpr(code, b).getIdx();
    return result;
}

A64EmitX64::Nx2HostCond A64EmitX64::Nx2EmitCompare(const Nx2Operands& o) {
    using Cond = IR::Cond;
    const auto cond = static_cast<Cond>(o.cond);
    enum : u8 { O, NO, B, AE, E, NE, BE, A, S, NS, P, NP, L, GE, LE, G };
    if (o.kind >= Optimization::Nx2FlagFloat32) {
        // comis sets ZF, PF and CF (all of them when unordered). FCMP: less N, equal ZC, greater C,
        // unordered CV. Some conditions take the operands the other way around.
        bool swap = false;
        Nx2HostCond result{};
        switch (cond) {
        case Cond::EQ: result = {E, 1}; break;
        case Cond::NE: result = {NE, 2}; break;
        case Cond::MI:
        case Cond::CC: swap = true; result = {A, 0}; break;
        case Cond::PL:
        case Cond::CS: swap = true; result = {BE, 0}; break;
        case Cond::VS: result = {P, 0}; break;
        case Cond::VC: result = {NP, 0}; break;
        case Cond::HI: swap = true; result = {B, 0}; break;
        case Cond::LS: swap = true; result = {AE, 0}; break;
        case Cond::GE: result = {AE, 0}; break;
        case Cond::LT: result = {B, 0}; break;
        case Cond::GT: result = {A, 0}; break;
        case Cond::LE: result = {BE, 0}; break;
        default: UNREACHABLE();
        }
        const Xbyak::Xmm a{swap ? o.b : o.a}, b{swap ? o.a : o.b};
        switch (o.kind) {
        case Optimization::Nx2FlagFloat32: code.ucomiss(a, b); break;
        case Optimization::Nx2FlagFloat64: code.ucomisd(a, b); break;
        case Optimization::Nx2FlagFloatE32: code.comiss(a, b); break;
        case Optimization::Nx2FlagFloatE64: code.comisd(a, b); break;
        default: UNREACHABLE();
        }
        return result;
    }
    const bool wide = (o.kind & 1) != 0;
    const Xbyak::Reg64 a64{o.a};
    const auto sized = [&](int index) -> Xbyak::Reg {
        return wide ? Xbyak::Reg(Xbyak::Reg64{index}) : Xbyak::Reg(Xbyak::Reg32{index});
    };
    if (o.kind == Optimization::Nx2FlagSub32 || o.kind == Optimization::Nx2FlagSub64) {
        if (o.imm && (wide ? *o.imm : u32(*o.imm)) == 0) {
            code.test(sized(o.a), sized(o.a)); // (CF = OF = 0, like cmp 0)
        } else if (o.imm) {
            code.cmp(sized(o.a), u32(*o.imm));
        } else {
            code.cmp(sized(o.a), sized(o.b));
        }
    } else if (!o.imm) {
        code.test(sized(o.a), sized(o.b));
    } else {
        const u64 imm = wide ? *o.imm : u32(*o.imm);
        const bool equality = cond == Cond::EQ || cond == Cond::NE;
        // The sign bit alone: js, jns.
        if (equality && imm == (wide ? u64{1} << 63 : u64{1} << 31)) {
            code.test(sized(o.a), sized(o.a));
            return {cond == Cond::NE ? u8(S) : u8(NS), 0};
        }
        if (equality && imm > 0xFFFFFFFFu && s64(imm) != s64(s32(imm))) {
            code.bt(a64, u8(std::countr_zero(imm)));
            return {cond == Cond::NE ? u8(B) : u8(AE), 0};
        }
        if (equality && imm <= 0xFF) {
            code.test(a64.cvt8(), u32(imm));
        } else if (equality && imm <= 0xFFFFFFFFu) {
            code.test(a64.cvt32(), u32(imm));
        } else {
            code.test(sized(o.a), u32(imm));
        }
    }
    switch (cond) {
    case Cond::EQ: return {E, 0};
    case Cond::NE: return {NE, 0};
    case Cond::CS: return {AE, 0};
    case Cond::CC: return {B, 0};
    case Cond::MI: return {S, 0};
    case Cond::PL: return {NS, 0};
    case Cond::VS: return {O, 0};
    case Cond::VC: return {NO, 0};
    case Cond::HI: return {A, 0};
    case Cond::LS: return {BE, 0};
    case Cond::GE: return {GE, 0};
    case Cond::LT: return {L, 0};
    case Cond::GT: return {G, 0};
    case Cond::LE: return {LE, 0};
    default: UNREACHABLE();
    }
}

namespace {
void EmitJcc(BlockOfCode& code, int cc, Xbyak::Label& target, Xbyak::CodeGenerator::LabelType type) {
    switch (cc) {
    case 0x0: code.jo(target, type); break;
    case 0x1: code.jno(target, type); break;
    case 0x2: code.jb(target, type); break;
    case 0x3: code.jae(target, type); break;
    case 0x4: code.je(target, type); break;
    case 0x5: code.jne(target, type); break;
    case 0x6: code.jbe(target, type); break;
    case 0x7: code.ja(target, type); break;
    case 0x8: code.js(target, type); break;
    case 0x9: code.jns(target, type); break;
    case 0xA: code.jp(target, type); break;
    case 0xB: code.jnp(target, type); break;
    case 0xC: code.jl(target, type); break;
    case 0xD: code.jge(target, type); break;
    case 0xE: code.jle(target, type); break;
    case 0xF: code.jg(target, type); break;
    default: UNREACHABLE();
    }
}

void EmitCmov(BlockOfCode& code, int cc, const Xbyak::Reg& to, const Xbyak::Reg& from) {
    switch (cc) {
    case 0x0: code.cmovo(to, from); break;
    case 0x1: code.cmovno(to, from); break;
    case 0x2: code.cmovb(to, from); break;
    case 0x3: code.cmovae(to, from); break;
    case 0x4: code.cmove(to, from); break;
    case 0x5: code.cmovne(to, from); break;
    case 0x6: code.cmovbe(to, from); break;
    case 0x7: code.cmova(to, from); break;
    case 0x8: code.cmovs(to, from); break;
    case 0x9: code.cmovns(to, from); break;
    case 0xA: code.cmovp(to, from); break;
    case 0xB: code.cmovnp(to, from); break;
    case 0xC: code.cmovl(to, from); break;
    case 0xD: code.cmovge(to, from); break;
    case 0xE: code.cmovle(to, from); break;
    case 0xF: code.cmovg(to, from); break;
    default: UNREACHABLE();
    }
}

void EmitSetcc(BlockOfCode& code, int cc, const Xbyak::Reg8& to) {
    switch (cc) {
    case 0x0: code.seto(to); break;
    case 0x1: code.setno(to); break;
    case 0x2: code.setb(to); break;
    case 0x3: code.setae(to); break;
    case 0x4: code.sete(to); break;
    case 0x5: code.setne(to); break;
    case 0x6: code.setbe(to); break;
    case 0x7: code.seta(to); break;
    case 0x8: code.sets(to); break;
    case 0x9: code.setns(to); break;
    case 0xA: code.setp(to); break;
    case 0xB: code.setnp(to); break;
    case 0xC: code.setl(to); break;
    case 0xD: code.setge(to); break;
    case 0xE: code.setle(to); break;
    case 0xF: code.setg(to); break;
    default: UNREACHABLE();
    }
}
} // Anonymous namespace

void A64EmitX64::Nx2JumpIf(Nx2HostCond cond, bool holds, Xbyak::Label& target, bool is_near) {
    const auto type = is_near ? code.T_NEAR : code.T_SHORT;
    const int cc = holds ? cond.cc : cond.cc ^ 1;
    // Equal: ZF and not PF. Not equal: not ZF or PF.
    const bool any = cond.parity != 0 && (cond.parity == 2) == holds;
    if (cond.parity == 0) {
        EmitJcc(code, cc, target, type);
    } else if (any) {
        code.jp(target, type);
        EmitJcc(code, cc, target, type);
    } else {
        Xbyak::Label skip;
        code.jp(skip);
        EmitJcc(code, cc, target, type);
        code.L(skip);
    }
}

void A64EmitX64::Nx2EmitSelect(A64EmitContext& ctx, IR::Inst* inst, int bitsize) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    // fcmp + fcsel: a mask and a blend, everything stays in vector registers.
    if (inst->nx2_xmm && code.HasHostFeature(HostFeature::AVX)) {
        const Xbyak::Xmm then_ = ctx.reg_alloc.UseXmm(code, args[0]);
        const Xbyak::Xmm else_ = ctx.reg_alloc.UseXmm(code, args[1]);
        const Xbyak::Xmm a = ctx.reg_alloc.UseXmm(code, args[2]);
        const Xbyak::Xmm b = ctx.reg_alloc.UseXmm(code, args[3]);
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
        const bool signaling = inst->nx2_kind >= Optimization::Nx2FlagFloatE32;
        // Predicates of vcmpss: quiet, signaling. FCMP: less N, equal ZC, greater C, unordered CV.
        const u8 predicate = [&]() -> u8 {
            const auto pick = [&](u8 quiet, u8 loud) { return signaling ? loud : quiet; };
            switch (static_cast<IR::Cond>(inst->nx2_cond)) {
            case IR::Cond::EQ: return pick(0x00, 0x10); // equal
            case IR::Cond::NE: return pick(0x04, 0x14); // not equal or unordered
            case IR::Cond::MI:
            case IR::Cond::CC: return pick(0x11, 0x01); // less
            case IR::Cond::PL:
            case IR::Cond::CS: return pick(0x15, 0x05); // not less
            case IR::Cond::VS: return pick(0x03, 0x13); // unordered
            case IR::Cond::VC: return pick(0x07, 0x17); // ordered
            case IR::Cond::HI: return pick(0x16, 0x06); // not less or equal
            case IR::Cond::LS: return pick(0x12, 0x02); // less or equal
            case IR::Cond::GE: return pick(0x1D, 0x0D); // greater or equal
            case IR::Cond::LT: return pick(0x19, 0x09); // not greater or equal
            case IR::Cond::GT: return pick(0x1E, 0x0E); // greater
            case IR::Cond::LE: return pick(0x1A, 0x0A); // not greater
            default: UNREACHABLE();
            }
        }();
        if (bitsize == 32) {
            code.vcmpss(result, a, b, predicate);
            code.vblendvps(result, else_, then_, result);
        } else {
            code.vcmpsd(result, a, b, predicate);
            code.vblendvpd(result, else_, then_, result);
        }
        ctx.reg_alloc.DefineValue(code, inst, result);
        return;
    }
    // cset, csetm: no register for the constants.
    if (args[0].IsImmediate() && args[1].IsImmediate()) {
        const u64 mask = bitsize == 64 ? ~u64{0} : 0xFFFFFFFFu;
        const u64 if_true = args[0].GetImmediateU64() & mask, if_false = args[1].GetImmediateU64() & mask;
        const bool ones = if_true == mask || if_false == mask;
        if ((if_true == 0 || if_false == 0) && (ones || if_true == 1 || if_false == 1) && if_true != if_false) {
            const auto operands = Nx2UseOperands(ctx, inst, args[2], args[3], 2, inst->nx2_kind, inst->nx2_cond);
            const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
            const bool inverted = if_true == 0;
            code.xor_(result.cvt32(), result.cvt32());
            const auto cond = Nx2EmitCompare(operands);
            if (cond.parity == 0) {
                EmitSetcc(code, inverted ? cond.cc ^ 1 : cond.cc, result.cvt8());
            } else {
                // Unordered: 0 for "equal", 1 for "not equal" (mov leaves the flags alone).
                Xbyak::Label done;
                if ((cond.parity == 1) == inverted) {
                    code.mov(result.cvt32(), 1);
                }
                code.jp(done);
                EmitSetcc(code, inverted ? cond.cc ^ 1 : cond.cc, result.cvt8());
                code.L(done);
            }
            if (ones) {
                code.neg(bitsize == 64 ? Xbyak::Reg(result) : Xbyak::Reg(result.cvt32()));
            }
            ctx.reg_alloc.DefineValue(code, inst, result);
            return;
        }
    }
    const Xbyak::Reg then_ = ctx.reg_alloc.UseGpr(code, args[0]).changeBit(bitsize);
    const Xbyak::Reg else_ = ctx.reg_alloc.UseScratchGpr(code, args[1]).changeBit(bitsize);
    const auto operands = Nx2UseOperands(ctx, inst, args[2], args[3], 2, inst->nx2_kind, inst->nx2_cond);
    const auto cond = Nx2EmitCompare(operands);
    if (cond.parity == 0) {
        EmitCmov(code, cond.cc, else_, then_);
        ctx.reg_alloc.DefineValue(code, inst, else_);
    } else if (cond.parity == 2) {
        code.cmovp(else_, then_);
        code.cmovne(else_, then_);
        ctx.reg_alloc.DefineValue(code, inst, else_);
    } else {
        // Equal: the true side only when ZF and not PF.
        const Xbyak::Reg result = ctx.reg_alloc.ScratchGpr(code).changeBit(bitsize);
        code.mov(result, then_);
        code.cmovp(result, else_);
        code.cmovne(result, else_);
        ctx.reg_alloc.DefineValue(code, inst, result);
    }
}

void A64EmitX64::EmitA64Nx2Select32(A64EmitContext& ctx, IR::Inst* inst) {
    Nx2EmitSelect(ctx, inst, 32);
}

void A64EmitX64::EmitA64Nx2Select64(A64EmitContext& ctx, IR::Inst* inst) {
    Nx2EmitSelect(ctx, inst, 64);
}

void A64EmitX64::EmitA64Nx2Compare(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto operands = Nx2UseOperands(ctx, inst, args[0], args[1], 0, inst->nx2_kind, inst->nx2_cond);
    const auto cond = Nx2EmitCompare(operands);
    code.nx2_branch.valid = true;
    code.nx2_branch.cc = cond.cc;
    code.nx2_branch.parity = cond.parity;
}

void A64EmitX64::EmitA64Nx2Step(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto operands = Nx2UseOperands(ctx, inst, args[0], args[1], 0, inst->nx2_kind, inst->nx2_cond);
    // (Nothing after the branch uses a register: values moved after this jump don't matter there.)
    Xbyak::Label*& early = code.nx2_branch.early[inst->nx2_disp != 0 ? 1 : 0];
    if (early == nullptr) {
        early = ctx.GenSharedLabel();
    }
    Nx2JumpIf(Nx2EmitCompare(operands), false, *early, inst->nx2_shift > 1);
}

void A64EmitX64::Nx2EmitBranch(const IR::Term::If& terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    const auto branch = code.nx2_branch;
    code.nx2_branch = {};
    const Nx2HostCond cond{branch.cc, branch.parity};
    const auto [early_else, early_then] = branch.early;
    // One conditional jump straight to the other block. (An early label of the side that is
    // jumped to needs its own copy of the jump, after everything.)
    if (cond.parity == 0) {
        if (const auto next = Nx2PlainLink(terminal.then_, initial_location, is_single_step)) {
            Nx2EmitLink(cond.cc, *next);
            if (early_else != nullptr) {
                code.L(*early_else);
            }
            EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
            if (early_then != nullptr) {
                code.L(*early_then);
                Nx2EmitLink(-1, *next);
            }
            return;
        }
        if (const auto next = Nx2PlainLink(terminal.else_, initial_location, is_single_step)) {
            Nx2EmitLink(cond.cc ^ 1, *next);
            if (early_then != nullptr) {
                code.L(*early_then);
            }
            EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
            if (early_else != nullptr) {
                code.L(*early_else);
                Nx2EmitLink(-1, *next);
            }
            return;
        }
    }
    Xbyak::Label pass;
    Nx2JumpIf(cond, true, pass);
    if (early_else != nullptr) {
        code.L(*early_else);
    }
    EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
    code.L(pass);
    if (early_then != nullptr) {
        code.L(*early_then);
    }
    EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
}

bool A64EmitX64::EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    if (auto const x = std::get_if<IR::Term::ReturnToDispatch>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::LinkBlock>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::LinkBlockFast>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::PopRSBHint>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::FastDispatchHint>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    UNREACHABLE();
}

bool A64EmitX64::EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    if (auto const x = std::get_if<IR::Term::LeafTerminal>(&terminal))
        return EmitLeafTerminal(*x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::If>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::CheckBit>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::CheckHalt>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    UNREACHABLE();
}

void A64EmitX64::EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (target_code_ptr) {
        code.jg(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[A64_STATE_AT(pc)], rax);
        code.jg(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 23);
}

void A64EmitX64::EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (target_code_ptr) {
        code.jz(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[A64_STATE_AT(pc)], rax);
        code.jz(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 23);
}

void A64EmitX64::EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (target_code_ptr) {
        code.jmp(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[A64_STATE_AT(pc)], rax);
        code.jmp(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 22);
}

void A64EmitX64::EmitPatchMovRcx(CodePtr target_code_ptr) {
    if (!target_code_ptr) {
        target_code_ptr = code.GetReturnFromRunCodeAddress();
    }
    const CodePtr patch_location = code.getCurr();
    code.mov(code.rcx, u64(target_code_ptr));
    code.EnsurePatchLocationSize(patch_location, 10);
}

void A64EmitX64::Unpatch(const IR::LocationDescriptor& location) {
    EmitX64::Unpatch(location);
    Nx2ForgetTarget(location);
}

}  // namespace Dynarmic::Backend::X64
