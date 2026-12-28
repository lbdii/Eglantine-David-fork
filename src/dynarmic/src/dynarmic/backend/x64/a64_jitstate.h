// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdlib>

#include "common/common_types.h"

#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"

namespace Dynarmic::Backend::X64 {

class BlockOfCode;

#ifdef _MSC_VER
#    pragma warning(push)
#    pragma warning(disable : 4324)  // Structure was padded due to alignment specifier
#endif

struct alignas(64) A64JitState {
    using ProgramCounterType = u64;

    A64JitState() { ResetRSB(); }

    // Exclusive state stuff
    static constexpr u64 RESERVATION_GRANULE_MASK = 0xFFFF'FFFF'FFFF'FFF0ull;
    // Return stack buffer
    static constexpr size_t RSB_SIZE = 64;  // MUST be a power of 2.
    struct RSBEntry {
        u64 pc;    ///< Where the guest returns to
        u64 code;  ///< The code of the block there (for the current FPCR: SetFpcr)
    };
    /// How much of it is used (Eglantine v342): EDEN_NX2_JIT_RSB=<a power of 2, 8 to 64>. The mask
    /// of rsb_ptr, which is an offset in bytes.
    [[nodiscard]] static size_t RsbPtrMask() {
        static const size_t mask = [] {
            const char* value = std::getenv("EDEN_NX2_JIT_RSB");
            const size_t size = value != nullptr ? std::strtoul(value, nullptr, 10) : 32;
            return ((size == 8 || size == 16 || size == 32 || size == 64 ? size : 32) - 1) * sizeof(RSBEntry);
        }();
        return mask;
    }

    /// Eglantine v343, v348: the compiled code has two pointers to the state, r15 and rbp, this far
    /// into it, so that one-byte displacements reach its first 512 bytes: what the code uses most
    /// is there. (An instruction has four bytes of displacement otherwise: with one pointer to the
    /// start of the state, a sixth of the code. rbp needs no prefix byte for vectors either.)
    static constexpr size_t Bias = 128;
    static constexpr size_t SecondBias = 384;

    std::array<u64, 31> reg{};  ///< X0-X30
    u64 sp = 0;
    // (256 bytes up to here)
    u64 pc = 0;
    u32 cpsr_nzcv = 0;
    volatile u32 halt_reason = 0;
    alignas(16) std::array<u64, 30> hot_vec{};  ///< V0-V7, V16-V22
    // (512 bytes up to here)
    alignas(16) std::array<u64, 34> cold_vec{};  ///< V8-V15, V23-V31

    u32 rsb_ptr = 0;
    u8 exclusive_state = 0;  // Exclusive state
    u32 fpsr_exc = 0;
    u32 fpsr_qc = 0;
    u32 fpcr = 0;
    /// fpcr's part of a location descriptor (GetUniqueHash).
    u64 fpcr_descriptor = 0;

    // For internal use (See: BlockOfCode::RunCode)
    u32 guest_MXCSR = 0x00001f80;
    u32 asimd_MXCSR = 0x00009fc0;

    alignas(64) std::array<RSBEntry, RSB_SIZE> rsb;
    /// What the empty entries of the return stack lead to: the dispatcher.
    u64 rsb_miss = 0;

    [[nodiscard]] u64& Reg(size_t index) {
        return reg.at(index);
    }
    [[nodiscard]] u64 Reg(size_t index) const {
        return reg.at(index);
    }
    [[nodiscard]] u64* Vec(size_t index) {
        return index < 8 ? &hot_vec[2 * index]
             : index < 16 ? &cold_vec[2 * (index - 8)]
             : index < 23 ? &hot_vec[2 * (index - 8)]
                          : &cold_vec[2 * (index - 15)];
    }
    [[nodiscard]] const u64* Vec(size_t index) const {
        return const_cast<A64JitState*>(this)->Vec(index);
    }

    /// Eglantine v337: everything the compiled code needs that differs between the emulated cores
    /// of a process is read from here, so that they can all run the same copy of it.
    struct Nx2Core {
        u64 dispatch_table = 0;   ///< A64EmitX64::FastDispatchEntry*
        u64 dispatch_mask = 0;    ///< of the offset of an entry in it
        u64 callbacks = 0;        ///< A64::UserCallbacks*
        u64 config = 0;           ///< A64::UserConfig*
        u64 tpidr_el0 = 0;        ///< u64*
        u64 tpidrro_el0 = 0;      ///< const u64*
        u64 monitor_address = 0;  ///< this core's slot of the exclusive monitor
        u64 monitor_value = 0;
        u64 lookup_argument = 0;  ///< what the dispatcher's LookupBlock callback gets
        u64 branch_log = 0;       ///< EDEN_NX2_JIT_BRANCH_LOG=1: Nx2BranchLogEntry[Nx2BranchLogSize]
        u64 branch_log_next = 0;
        u64 run_tag = 1;          ///< this core in A64EmitX64::nx2_run_slots: 1 + its number
    } nx2_core;

    u32 GetPstate() const {
        return NZCV::FromX64(cpsr_nzcv);
    }

    void SetPstate(u32 new_pstate) {
        cpsr_nzcv = NZCV::ToX64(new_pstate);
    }

    void ResetRSB() {
        rsb.fill({0xFFFFFFFFFFFFFFFFull, rsb_miss});
    }

    u32 GetFpcr() const;
    u32 GetFpsr() const;
    void SetFpcr(u32 value);
    void SetFpsr(u32 value);

    u64 GetUniqueHash() const noexcept {
        const u64 fpcr_u64 = u64(fpcr & A64::LocationDescriptor::fpcr_mask) << A64::LocationDescriptor::fpcr_shift;
        const u64 pc_u64 = pc & A64::LocationDescriptor::pc_mask;
        return pc_u64 | fpcr_u64;
    }
};

#ifdef _MSC_VER
#    pragma warning(pop)
#endif

static_assert(offsetof(A64JitState, pc) == 256 && offsetof(A64JitState, cold_vec) == 512);

/// Displacements from the compiled code's state pointer.
#define A64_STATE(field) (static_cast<s32>(offsetof(A64JitState, field)) - static_cast<s32>(A64JitState::Bias))
[[nodiscard]] constexpr s32 A64RegDisp(size_t index) {
    return A64_STATE(reg) + static_cast<s32>(8 * index);
}
/// Where a vector register is in the state.
[[nodiscard]] constexpr size_t A64VecOffset(size_t index) {
    return index < 8 ? offsetof(A64JitState, hot_vec) + 16 * index
         : index < 16 ? offsetof(A64JitState, cold_vec) + 16 * (index - 8)
         : index < 23 ? offsetof(A64JitState, hot_vec) + 16 * (index - 8)
                      : offsetof(A64JitState, cold_vec) + 16 * (index - 15);
}

using CodePtr = const void*;

}  // namespace Dynarmic::Backend::X64
