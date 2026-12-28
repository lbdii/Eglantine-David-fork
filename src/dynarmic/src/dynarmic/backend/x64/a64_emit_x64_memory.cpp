// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <array>
#include <type_traits>
#include <vector>
#include <initializer_list>
#include <tuple>
#include <utility>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include "dynarmic/mcl/integer_of_size.hpp"
#include "dynarmic/backend/x64/xbyak.h"

#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64_memory.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/common/spin_lock_x64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/interface/jit_stats.h"

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

/// A pointer of the emulated core that runs the code (it may be shared: A64JitState::Nx2Core).
#define NX2_CORE_FIELD(field) qword[code.ABI_JIT_PTR + A64_STATE(nx2_core.field)]

void A64EmitX64::GenMemory128Accessors() {
    code.align();
    memory_read_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    Nx2CoreCallback<&A64::UserCallbacks::MemoryRead128>().EmitCallWithReturnPointer(code, [&](Xbyak::Reg64 return_value_ptr, [[maybe_unused]] RegList args) {
        code.mov(code.ABI_PARAM3, code.ABI_PARAM2);
        code.lea(rsp, ptr[rsp - (8 + 16 + ABI_SHADOW_SPACE)]);
        code.lea(return_value_ptr, ptr[rsp + ABI_SHADOW_SPACE]);
    });
    code.movups(xmm1, xword[code.ABI_RETURN]);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    Nx2CoreCallback<&A64::UserCallbacks::MemoryRead128>().EmitCall(code);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(xmm1, code.ABI_RETURN);
        code.pinsrq(xmm1, code.ABI_RETURN2, 1);
    } else {
        code.movq(xmm1, code.ABI_RETURN);
        code.movq(xmm2, code.ABI_RETURN2);
        code.punpcklqdq(xmm1, xmm2);
    }
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_read_128, code.getCurr(), "a64_memory_read_128");

    code.align();
    memory_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.lea(rsp, ptr[rsp - (8 + 16 + ABI_SHADOW_SPACE)]);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    Nx2CoreCallback<&A64::UserCallbacks::MemoryWrite128>().EmitCall(code);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
    }
    Nx2CoreCallback<&A64::UserCallbacks::MemoryWrite128>().EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_write_128, code.getCurr(), "a64_memory_write_128");

    code.align();
    memory_exclusive_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.lea(rsp, ptr[rsp - (8 + 32 + ABI_SHADOW_SPACE)]);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, ptr[rsp + ABI_SHADOW_SPACE + 16]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    code.movaps(xword[code.ABI_PARAM4], xmm2);
    Nx2CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive128>().EmitCall(code);
    code.add(rsp, 8 + 32 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.pextrq(code.ABI_PARAM6, xmm2, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.punpckhqdq(xmm2, xmm2);
        code.movq(code.ABI_PARAM6, xmm2);
    }
    Nx2CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive128>().EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_exclusive_write_128, code.getCurr(), "a64_memory_exclusive_write_128");
}

void A64EmitX64::GenFastmemFallbacks() {
    const std::initializer_list<int> idxes{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const std::array<std::pair<size_t, ArgCallback>, 4> read_callbacks{{
        {8, Nx2CoreCallback<&A64::UserCallbacks::MemoryRead>()},
        {16, Nx2CoreCallback<&A64::UserCallbacks::MemoryRead>()},
        {32, Nx2CoreCallback<&A64::UserCallbacks::MemoryRead>()},
        {64, Nx2CoreCallback<&A64::UserCallbacks::MemoryRead>()},
    }};
    const std::array<std::pair<size_t, ArgCallback>, 4> write_callbacks{{
        {8, Nx2CoreCallback<&A64::UserCallbacks::MemoryWrite>()},
        {16, Nx2CoreCallback<&A64::UserCallbacks::MemoryWrite>()},
        {32, Nx2CoreCallback<&A64::UserCallbacks::MemoryWrite>()},
        {64, Nx2CoreCallback<&A64::UserCallbacks::MemoryWrite>()},
    }};
    const std::array<std::pair<size_t, ArgCallback>, 4> exclusive_write_callbacks{{
        {8, Nx2CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive8>()},
        {16, Nx2CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive16>()},
        {32, Nx2CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive32>()},
        {64, Nx2CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive64>()},
    }};

    for (auto const ordered : {false, true}) {
        for (auto const vaddr_idx : idxes) {
            if (vaddr_idx == 4 || vaddr_idx == 15) {
                continue;
            }

            for (int value_idx : idxes) {
                code.align();
                read_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                if (ordered) {
                    code.mfence();
                }
                code.call(memory_read_128);
                if (value_idx != 1) {
                    code.movaps(Xbyak::Xmm{value_idx}, xmm1);
                }
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                code.ret();
                PerfMapRegister(read_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_read_fallback_128");

                code.align();
                write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                ABI_PushCallerSaveRegistersAndAdjustStack(code);
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                code.call(memory_write_128);
                if (ordered) {
                    code.mfence();
                }
                ABI_PopCallerSaveRegistersAndAdjustStack(code);
                code.ret();
                PerfMapRegister(write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_write_fallback_128");

                code.align();
                exclusive_write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                if (code.HasHostFeature(HostFeature::SSE41)) {
                    code.movq(xmm2, rax);
                    code.pinsrq(xmm2, rdx, 1);
                } else {
                    code.movq(xmm2, rax);
                    code.movq(xmm0, rdx);
                    code.punpcklqdq(xmm2, xmm0);
                }
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                code.call(memory_exclusive_write_128);
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                code.ret();
                PerfMapRegister(exclusive_write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_exclusive_write_fallback_128");

                if (value_idx == 4 || value_idx == 15) {
                    continue;
                }

                for (const auto& [bitsize, callback] : read_callbacks) {
                    code.align();
                    read_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                    // params = { this, vaddr, size }
                    if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                    }
                    code.mov(code.ABI_PARAM3, bitsize / CHAR_BIT);
                    if (ordered) code.mfence();
                    callback.EmitCall(code);
                    if (value_idx != code.ABI_RETURN.getIdx()) {
                        code.mov(Xbyak::Reg64{value_idx}, code.ABI_RETURN);
                    }
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                    code.ZeroExtendFrom(bitsize, Xbyak::Reg64{value_idx});
                    code.ret();
                    PerfMapRegister(read_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_read_fallback_{}", bitsize));
                }

                for (const auto& [bitsize, callback] : write_callbacks) {
                    code.align();
                    write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStack(code);
                    // params = { this, vaddr, value, size }
                    if (vaddr_idx == code.ABI_PARAM3.getIdx() && value_idx == code.ABI_PARAM2.getIdx()) {
                        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
                    } else if (vaddr_idx == code.ABI_PARAM3.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                    } else {
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        }
                    }
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                    code.mov(code.ABI_PARAM4, bitsize / CHAR_BIT);
                    callback.EmitCall(code);
                    if (ordered) code.mfence();
                    ABI_PopCallerSaveRegistersAndAdjustStack(code);
                    code.ret();
                    PerfMapRegister(write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_write_fallback_{}", bitsize));
                }

                for (const auto& [bitsize, callback] : exclusive_write_callbacks) {
                    code.align();
                    exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                    if (vaddr_idx == code.ABI_PARAM3.getIdx() && value_idx == code.ABI_PARAM2.getIdx()) {
                        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
                    } else if (vaddr_idx == code.ABI_PARAM3.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                    } else {
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        }
                    }
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                    code.mov(code.ABI_PARAM4, rax);
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM4);
                    callback.EmitCall(code);
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                    code.ret();
                    PerfMapRegister(exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_exclusive_write_fallback_{}", bitsize));
                }
            }
        }
    }
}

#define Axx A64
#define NX2_PATCH_INFOS(rip) fastmem_patch_info[code.Nx2IsCold(rip) ? 1 : 0]
#define NX2_STATE(field) A64_STATE(field)
#define NX2_CORE_CALLBACK(function) Nx2CoreCallback<function>()
#define NX2_CORE_CONFIG(reg) code.mov(reg, NX2_CORE_FIELD(config))
#define NX2_CORE_MONITOR_ADDRESS(reg) code.mov(reg, NX2_CORE_FIELD(monitor_address))
#define NX2_CORE_MONITOR_VALUE(reg) code.mov(reg, NX2_CORE_FIELD(monitor_value))
#include "dynarmic/backend/x64/emit_x64_memory.cpp.inc"
#undef Axx

void A64EmitX64::EmitA64ReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<8, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<16, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<32, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<64, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<8, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<16, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<32, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<64, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<128, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64ClearExclusive(A64EmitContext&, IR::Inst*) {
    code.mov(code.byte[code.ABI_JIT_PTR + A64_STATE(exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExclusiveReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<8, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<8, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<16, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<16, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<32, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<32, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<64, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<64, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    }
}

void A64EmitX64::EmitCheckMemoryAbort(A64EmitContext&, IR::Inst* inst, Xbyak::Label* end) {
    if (!conf.check_halt_on_memory_access) {
        return;
    }

    Xbyak::Label skip;

    const A64::LocationDescriptor current_location{IR::LocationDescriptor{inst->GetArg(0).GetU64()}};

    code.test(dword[code.ABI_JIT_PTR + A64_STATE(halt_reason)], static_cast<u32>(HaltReason::MemoryAbort));
    if (end) {
        code.jz(*end, code.T_NEAR);
    } else {
        code.jz(skip, code.T_NEAR);
    }
    code.mov(rax, current_location.PC());
    code.mov(qword[code.ABI_JIT_PTR + A64_STATE(pc)], rax);
    code.ForceReturnFromRunCode();
    code.L(skip);
}

// Eglantine: native LSE atomics -------------------------------------------------------------
// One locked host instruction (or a cmpxchg loop) on the fastmem pointer. A fault (page not
// mapped for fastmem, write-protected) lands in a per-site stub that runs the operation through
// the memory callbacks (read + exclusive write until it sticks) and returns after the op.

namespace {
enum NativeAtomicOp : u8 {
    AtomicAdd = 0, AtomicClr = 1, AtomicEor = 2, AtomicSet = 3,
    AtomicSmax = 4, AtomicSmin = 5, AtomicUmax = 6, AtomicUmin = 7, AtomicSwp = 8,
    AtomicCas = 0xff,
};

template<typename T>
T NativeAtomicCompute(u8 op, T old, T operand) {
    using S = std::make_signed_t<T>;
    switch (op) {
    case AtomicAdd: return static_cast<T>(old + operand);
    case AtomicClr: return static_cast<T>(old & ~operand);
    case AtomicEor: return static_cast<T>(old ^ operand);
    case AtomicSet: return static_cast<T>(old | operand);
    case AtomicSmax: return static_cast<S>(old) > static_cast<S>(operand) ? old : operand;
    case AtomicSmin: return static_cast<S>(old) < static_cast<S>(operand) ? old : operand;
    case AtomicUmax: return old > operand ? old : operand;
    case AtomicUmin: return old < operand ? old : operand;
    default: return operand;  // SWP
    }
}

template<size_t bits, u8 op>
u64 NativeAtomicFallback(A64::UserCallbacks* cb, u64 vaddr, u64 a, u64 b) {
    using T = std::conditional_t<bits == 32, u32, u64>;
    for (;;) {
        const T old = static_cast<T>(cb->MemoryRead(vaddr, bits / 8));
        T desired;
        if constexpr (op == AtomicCas) {
            if (old != static_cast<T>(a)) {
                return old;
            }
            desired = static_cast<T>(b);
        } else {
            desired = NativeAtomicCompute<T>(op, old, static_cast<T>(a));
        }
        bool ok;
        if constexpr (bits == 32) {
            ok = cb->MemoryWriteExclusive32(vaddr, desired, old);
        } else {
            ok = cb->MemoryWriteExclusive64(vaddr, desired, old);
        }
        if (ok) {
            return old;
        }
    }
}

template<size_t bits>
using NativeAtomicFn = u64 (*)(A64::UserCallbacks*, u64, u64, u64);

template<size_t bits>
NativeAtomicFn<bits> NativeAtomicFallbackFor(u8 op) {
    switch (op) {
    case AtomicAdd: return &NativeAtomicFallback<bits, AtomicAdd>;
    case AtomicClr: return &NativeAtomicFallback<bits, AtomicClr>;
    case AtomicEor: return &NativeAtomicFallback<bits, AtomicEor>;
    case AtomicSet: return &NativeAtomicFallback<bits, AtomicSet>;
    case AtomicSmax: return &NativeAtomicFallback<bits, AtomicSmax>;
    case AtomicSmin: return &NativeAtomicFallback<bits, AtomicSmin>;
    case AtomicUmax: return &NativeAtomicFallback<bits, AtomicUmax>;
    case AtomicUmin: return &NativeAtomicFallback<bits, AtomicUmin>;
    case AtomicSwp: return &NativeAtomicFallback<bits, AtomicSwp>;
    default: return &NativeAtomicFallback<bits, AtomicCas>;
    }
}
}  // namespace

template<size_t bits>
void A64EmitX64::EmitNativeAtomic(A64EmitContext& ctx, IR::Inst* inst, bool cas) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u8 op = cas ? u8(AtomicCas) : args[3].GetImmediateU8();
    const auto fallback = NativeAtomicFallbackFor<bits>(op);
    const auto fastmem_marker = ShouldFastmem(ctx, inst);

    if (!fastmem_marker) {
        // Callbacks: PARAM1 = callbacks, PARAM2 = vaddr, PARAM3 = a, PARAM4 = b.
        if (cas) {
            ctx.reg_alloc.HostCall(code, inst, {}, args[1], args[2], args[3]);
        } else {
            ctx.reg_alloc.HostCall(code, inst, {}, args[1], args[2]);
        }
        code.mov(code.ABI_PARAM1, NX2_CORE_FIELD(callbacks));
        code.CallFunction(fallback);
        if constexpr (bits == 32) {
            code.mov(code.ABI_RETURN.cvt32(), code.ABI_RETURN.cvt32());
        }
        code.mov(code.byte[code.ABI_JIT_PTR + A64_STATE(exclusive_state)], u8(0));
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    const bool loop = !cas && op != AtomicAdd && op != AtomicSwp;
    if (cas || loop) {
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
    }
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const Xbyak::Reg64 a = ctx.reg_alloc.UseGpr(code, args[2]);
    const Xbyak::Reg64 b = cas ? ctx.reg_alloc.UseGpr(code, args[3]) : a;
    const Xbyak::Reg64 result = (cas || loop) ? rax : ctx.reg_alloc.ScratchGpr(code);
    const Xbyak::Reg64 tmp = loop ? ctx.reg_alloc.ScratchGpr(code) : result;

    const auto R = [](Xbyak::Reg64 r) -> Xbyak::Reg { return bits == 32 ? Xbyak::Reg{r.cvt32()} : Xbyak::Reg{r}; };
    const auto M = [&](const Xbyak::RegExp& e) -> Xbyak::Address {
        return bits == 32 ? dword[e] : qword[e];
    };

    SharedLabel abort = ctx.GenSharedLabel();
    bool require_abort_handling = false;
    const auto ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);

    std::vector<CodePtr> locations;
    if (cas) {
        code.mov(R(rax), R(a));
        locations.push_back(code.getCurr());
        code.lock();
        code.cmpxchg(M(ptr), R(b));
    } else if (op == AtomicAdd) {
        code.mov(R(result), R(a));
        locations.push_back(code.getCurr());
        code.lock();
        code.xadd(M(ptr), R(result));
    } else if (op == AtomicSwp) {
        code.mov(R(result), R(a));
        locations.push_back(code.getCurr());
        code.xchg(M(ptr), R(result));
    } else {
        Xbyak::Label again;
        locations.push_back(code.getCurr());
        code.mov(R(rax), M(ptr));
        code.L(again);
        switch (op) {
        case AtomicClr:
            code.mov(R(tmp), R(a));
            code.not_(R(tmp));
            code.and_(R(tmp), R(rax));
            break;
        case AtomicEor:
            code.mov(R(tmp), R(rax));
            code.xor_(R(tmp), R(a));
            break;
        case AtomicSet:
            code.mov(R(tmp), R(rax));
            code.or_(R(tmp), R(a));
            break;
        case AtomicSmax:
            code.mov(R(tmp), R(rax));
            code.cmp(R(tmp), R(a));
            code.cmovl(R(tmp), R(a));
            break;
        case AtomicSmin:
            code.mov(R(tmp), R(rax));
            code.cmp(R(tmp), R(a));
            code.cmovg(R(tmp), R(a));
            break;
        case AtomicUmax:
            code.mov(R(tmp), R(rax));
            code.cmp(R(tmp), R(a));
            code.cmovb(R(tmp), R(a));
            break;
        default:  // AtomicUmin
            code.mov(R(tmp), R(rax));
            code.cmp(R(tmp), R(a));
            code.cmova(R(tmp), R(a));
            break;
        }
        locations.push_back(code.getCurr());
        code.lock();
        code.cmpxchg(M(ptr), R(tmp));
        code.jnz(again);
    }
    const CodePtr resume = code.getCurr();
    if constexpr (bits == 32) {
        code.mov(result.cvt32(), result.cvt32());
    }
    code.mov(code.byte[code.ABI_JIT_PTR + A64_STATE(exclusive_state)], u8(0));

    const auto marker = *fastmem_marker;
    const bool recompile = conf.recompile_on_exclusive_fastmem_failure;
    ctx.deferred_emits.emplace_back([=, this] {
        // Fault stub: entered as a call whose return address is `resume`.
        code.align(16);
        const CodePtr stub = code.getCurr();
        const HostLoc keep = HostLocRegIdx(result.getIdx());
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, keep);
        code.push(vaddr);
        code.push(a);
        code.push(b);
        code.pop(code.ABI_PARAM4);
        code.pop(code.ABI_PARAM3);
        code.pop(code.ABI_PARAM2);
        code.mov(code.ABI_PARAM1, NX2_CORE_FIELD(callbacks));
        code.CallFunction(fallback);
        if (result.getIdx() != code.ABI_RETURN.getIdx()) {
            code.mov(result, code.ABI_RETURN);
        }
        ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, keep);
        code.ret();
        for (const CodePtr location : locations) {
            AddFastmemPatch(location, resume, std::bit_cast<void (*)()>(stub), marker, recompile);
        }
        if (require_abort_handling) {
            code.L(*abort);
            code.call(std::bit_cast<const void*>(stub));
            code.jmp(resume, code.T_NEAR);
        }
    });

    ctx.reg_alloc.DefineValue(code, inst, result);
    EmitCheckMemoryAbort(ctx, inst);
}

void A64EmitX64::EmitA64AtomicCAS32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitNativeAtomic<32>(ctx, inst, true);
}

void A64EmitX64::EmitA64AtomicCAS64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitNativeAtomic<64>(ctx, inst, true);
}

void A64EmitX64::EmitA64AtomicRMW32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitNativeAtomic<32>(ctx, inst, false);
}

void A64EmitX64::EmitA64AtomicRMW64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitNativeAtomic<64>(ctx, inst, false);
}

}  // namespace Dynarmic::Backend::X64
