// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#define CONCATENATE_TOKENS(x, y) CONCATENATE_TOKENS_IMPL(x, y)
#define CONCATENATE_TOKENS_IMPL(x, y) x##y

#define AxxEmitX64 CONCATENATE_TOKENS(Axx, EmitX64)
#define AxxEmitContext CONCATENATE_TOKENS(Axx, EmitContext)
#define AxxJitState CONCATENATE_TOKENS(Axx, JitState)
#define AxxUserConfig Axx::UserConfig

namespace {
using Vector = std::array<u64, 2>;
}

std::optional<AxxEmitX64::DoNotFastmemMarker> AxxEmitX64::ShouldFastmem(AxxEmitContext& ctx, IR::Inst* inst) const {
    if (!conf.fastmem_pointer || !exception_handler.SupportsFastmem()) {
        return std::nullopt;
    }

    const auto marker = std::make_tuple(ctx.Location(), inst->GetName());
    if (do_not_fastmem.count(marker) > 0) {
        return std::nullopt;
    }
    return marker;
}

void AxxEmitX64::AddFastmemPatch(CodePtr location, CodePtr resume_location, void (*callback)(), const DoNotFastmemMarker& marker, bool recompile) {
    const u64 base = std::bit_cast<u64>(code.getCode());
    const auto offset = [base](u64 address) {
        ASSERT(address >= base && address - base <= UINT32_MAX);
        return u32(address - base);
    };
    FastmemPatchInfo info{
        .rip = offset(std::bit_cast<u64>(location)),
        .resume_rip = offset(std::bit_cast<u64>(resume_location)),
        .callback = offset(std::bit_cast<u64>(callback)),
        .inst_name = 0,
        .recompile = 0,
        .location = std::get<0>(marker),
    };
    info.inst_name = std::get<1>(marker);
    info.recompile = recompile ? 1 : 0;
    // Code is emitted in address order; only a block's deferred fallbacks can come after a later
    // access of the same block.
    auto& infos = NX2_PATCH_INFOS(info.rip);
    auto it = infos.end();
    if (!infos.empty() && infos.back().rip >= info.rip) {
        it = std::lower_bound(infos.begin(), infos.end(), info.rip,
                              [](const FastmemPatchInfo& entry, u32 value) { return entry.rip < value; });
        if (it != infos.end() && it->rip == info.rip) {
            return;
        }
    }
    infos.insert(it, info);
}

FakeCall AxxEmitX64::FastmemCallback(u64 rip_) {
    const u64 base = std::bit_cast<u64>(code.getCode());
    const auto& infos = NX2_PATCH_INFOS(static_cast<u32>(rip_ - base));
    const auto iter = rip_ >= base && rip_ - base <= UINT32_MAX
                        ? std::lower_bound(infos.begin(), infos.end(), u32(rip_ - base),
                                           [](const FastmemPatchInfo& entry, u32 value) { return entry.rip < value; })
                        : infos.end();
    if (iter != infos.end() && iter->rip == u32(rip_ - base)) {
        FakeCall result{
            .call_rip = base + iter->callback,
            .ret_rip = base + iter->resume_rip,
        };
        if (iter->recompile) {
            const DoNotFastmemMarker marker{iter->location, static_cast<unsigned>(iter->inst_name)};
            do_not_fastmem.insert(marker);
            if (const int error = InvalidateBasicBlocks({std::get<0>(marker)})) {
                UNREACHABLE_MSG("Dynarmic fastmem could not restore a published branch: {}",
                                Xbyak::ConvertErrorToString(error));
            }
            g_jit_stats.fastmem_recompiles.fetch_add(1, std::memory_order_relaxed);
        }
        return result;
    }
    fmt::print("dynarmic: Segfault happened within JITted code at rip = {:016x}\n"
        "Segfault wasn't at a fastmem patch location!\n", rip_);
    UNREACHABLE(); //("iter != fastmem_patch_info.end()");
}

/// The fault path of an access that adds `disp` itself: the callbacks take the whole address in
/// `vaddr`, which gets it for the call only.
void AxxEmitX64::Nx2EmitFoldedFault(AxxEmitContext& ctx, IR::Inst* inst, CodePtr location, void (*callback)(), Xbyak::Reg64 vaddr, s32 disp, const DoNotFastmemMarker& marker, Xbyak::Label* end, const std::function<void()>& after) {
    // The fault handler makes the faulting access call this with a return address: drop it.
    const auto entry = code.getCurr<void (*)()>();
    code.lea(rsp, ptr[rsp + 8]);
    code.lea(vaddr, ptr[vaddr + disp]);
    code.call(callback);
    code.lea(vaddr, ptr[vaddr - disp]);
    AddFastmemPatch(location, code.getCurr(), entry, marker, conf.recompile_on_fastmem_failure);
    if (after) {
        after();
    }
    EmitCheckMemoryAbort(ctx, inst, end);
    code.jmp(*end, code.T_NEAR);
}

/// The fault path of a 32 or 64-bit access to or from a vector register: the callbacks take the
/// value in a general register, borrowed for the call.
void AxxEmitX64::Nx2EmitXmmFault(AxxEmitContext& ctx, IR::Inst* inst, bool is_write, size_t bitsize, Xbyak::Xmm value, Xbyak::Reg64 vaddr, s32 disp, CodePtr location, const std::optional<DoNotFastmemMarker>& marker, Xbyak::Label* abort, Xbyak::Label* end) {
    const auto entry = code.getCurr<void (*)()>();
    if (marker) {
        code.lea(rsp, ptr[rsp + 8]); // (The return address given by the fault handler.)
    }
    code.L(*abort);
    const Xbyak::Reg64 borrowed = vaddr.getIdx() == rax.getIdx() ? rcx : rax;
    // Above the callee's home space.
    code.lea(rsp, ptr[rsp - 48]);
    code.mov(qword[rsp + 32], borrowed);
    if (is_write) {
        if (bitsize == 32) {
            code.movd(borrowed.cvt32(), value);
        } else {
            code.movq(borrowed, value);
        }
    }
    if (disp != 0) {
        code.lea(vaddr, ptr[vaddr + disp]);
    }
    const auto key = std::make_tuple(false, bitsize, vaddr.getIdx(), borrowed.getIdx());
    code.call(is_write ? write_fallbacks[key] : read_fallbacks[key]);
    if (disp != 0) {
        code.lea(vaddr, ptr[vaddr - disp]);
    }
    if (!is_write) {
        if (bitsize == 32) {
            code.movd(value, borrowed.cvt32());
        } else {
            code.movq(value, borrowed);
        }
    }
    code.mov(borrowed, qword[rsp + 32]);
    code.lea(rsp, ptr[rsp + 48]);
    if (marker) {
        AddFastmemPatch(location, code.getCurr(), entry, *marker, conf.recompile_on_fastmem_failure);
    }
    EmitCheckMemoryAbort(ctx, inst, end);
    code.jmp(*end, code.T_NEAR);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryRead(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());
    const auto fastmem_marker = ShouldFastmem(ctx, inst);

    // Eglantine v304: the address argument's constant offset (ir/nx2_late_passes.cpp).
    const s32 disp = inst->nx2_disp;

    if (!conf.page_table && !fastmem_marker) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.HostCall(code, nullptr, {}, args[1]);
            if (disp != 0) code.lea(code.ABI_PARAM2, ptr[code.ABI_PARAM2 + disp]);
            if (ordered) code.mfence();
            code.CallFunction(memory_read_128);
            ctx.reg_alloc.DefineValue(code, inst, xmm1);
        } else {
            ctx.reg_alloc.HostCall(code, inst, {}, args[1]);
            if (disp != 0) code.lea(code.ABI_PARAM2, ptr[code.ABI_PARAM2 + disp]);
            code.mov(code.ABI_PARAM3.cvt32(), bitsize / CHAR_BIT);
            if (ordered) code.mfence();
            NX2_CORE_CALLBACK(callback).EmitCall(code);
            code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
            if (inst->nx2_sign != 0) {
                if constexpr (bitsize == 8) code.movsx(code.ABI_RETURN.changeBit(inst->nx2_sign), code.ABI_RETURN.cvt8());
                if constexpr (bitsize == 16) code.movsx(code.ABI_RETURN.changeBit(inst->nx2_sign), code.ABI_RETURN.cvt16());
                if constexpr (bitsize == 32) code.movsxd(code.ABI_RETURN, code.ABI_RETURN.cvt32());
            }
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
    }

    const bool fold = disp != 0 && fastmem_marker.has_value();
    const Xbyak::Reg64 vaddr = disp != 0 && !fold ? ctx.reg_alloc.UseScratchGpr(code, args[1]) : ctx.reg_alloc.UseGpr(code, args[1]);
    if (disp != 0 && !fold) {
        code.lea(vaddr, ptr[vaddr + disp]);
    }
    if constexpr (bitsize == 32 || bitsize == 64) {
        // v304: a float loaded where it is used.
        if (inst->nx2_xmm && !ordered) {
            const Xbyak::Xmm value = ctx.reg_alloc.ScratchXmm(code);
            SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
            bool require_abort_handling = false;
            const Xbyak::RegExp src_ptr = fastmem_marker ? EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling)
                                                         : EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
            const CodePtr location = code.getCurr();
            if constexpr (bitsize == 32) {
                code.movss(value, dword[src_ptr + (fold ? disp : 0)]);
            } else {
                code.movsd(value, qword[src_ptr + (fold ? disp : 0)]);
            }
            ctx.deferred_emits.emplace_back([=, this, &ctx] {
                Nx2EmitXmmFault(ctx, inst, false, bitsize, value, vaddr, fold ? disp : 0, location, fastmem_marker, abort, end);
            });
            code.L(*end);
            ctx.reg_alloc.DefineValue(code, inst, value);
            return;
        }
    }
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm(code).getIdx() : ctx.reg_alloc.ScratchGpr(code).getIdx();
    // v304: ldrsw and the like (the callbacks return the value zero extended).
    const int sign = bitsize <= 32 && !ordered ? inst->nx2_sign : 0;
    const auto extend_sign = [this, sign, value_idx] {
        const Xbyak::Reg64 value{value_idx};
        if (sign == 0) return;
        if constexpr (bitsize == 8) code.movsx(value.changeBit(sign), value.cvt8());
        if constexpr (bitsize == 16) code.movsx(value.changeBit(sign), value.cvt16());
        if constexpr (bitsize == 32) code.movsxd(value, value.cvt32());
    };

    const auto wrapped_fn = read_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();

    const auto read = [&](const Xbyak::RegExp& address) -> CodePtr {
        if (sign == 0) {
            return EmitReadMemoryMov<bitsize>(code, value_idx, address, ordered);
        }
        const CodePtr location = code.getCurr();
        const Xbyak::Reg64 value{value_idx};
        if constexpr (bitsize == 8) code.movsx(value.changeBit(sign), code.byte[address]);
        if constexpr (bitsize == 16) code.movsx(value.changeBit(sign), word[address]);
        if constexpr (bitsize == 32) code.movsxd(value, dword[address]);
        return location;
    };

    if (fold) {
        const auto location = read(r13 + vaddr + disp);
        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            Nx2EmitFoldedFault(ctx, inst, location, wrapped_fn, vaddr, disp, *fastmem_marker, end, extend_sign);
        });
    } else if (fastmem_marker) {
        // Use fastmem
        bool require_abort_handling = false;
        const auto src_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);

        const auto location = read(src_ptr);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);

            AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker, conf.recompile_on_fastmem_failure);
            extend_sign();

            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });
    } else {
        // Use page table
        ASSERT(conf.page_table);
        const auto src_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        read(src_ptr);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);
            extend_sign();
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });
    }
    code.L(*end);

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Reg64{value_idx});
    }
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryWrite(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());
    const auto fastmem_marker = ShouldFastmem(ctx, inst);

    const s32 disp = inst->nx2_disp;

    if (!conf.page_table && !fastmem_marker) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.Use(code, args[1], ABI_PARAM2);
            ctx.reg_alloc.Use(code, args[2], HostLoc::XMM1);
            ctx.reg_alloc.EndOfAllocScope();
            ctx.reg_alloc.HostCall(code, nullptr);
            if (disp != 0) code.lea(code.ABI_PARAM2, ptr[code.ABI_PARAM2 + disp]);
            code.CallFunction(memory_write_128);
        } else {
            // { this, vaddr, value, size }
            ctx.reg_alloc.HostCall(code, nullptr, {}, args[1], args[2]);
            if (disp != 0) code.lea(code.ABI_PARAM2, ptr[code.ABI_PARAM2 + disp]);
            code.mov(code.ABI_PARAM4.cvt32(), bitsize / CHAR_BIT);
            NX2_CORE_CALLBACK(callback).EmitCall(code);
        }
        if (ordered) code.mfence();
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
    }

    // The fault path changes the address register for the callback: not when it is stored too.
    bool fold = disp != 0 && fastmem_marker.has_value();
    Xbyak::Reg64 vaddr = disp != 0 && !fold ? ctx.reg_alloc.UseScratchGpr(code, args[1]) : ctx.reg_alloc.UseGpr(code, args[1]);
    if (disp != 0 && !fold) {
        code.lea(vaddr, ptr[vaddr + disp]);
    }
    if constexpr (bitsize == 32 || bitsize == 64) {
        // v304: a float stored from where it is.
        if (Nx2Has(Nx2XmmScalars) && !ordered && !args[2].IsImmediate() && args[2].IsInXmm(ctx.reg_alloc)) {
            const Xbyak::Xmm value = ctx.reg_alloc.UseXmm(code, args[2]);
            SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
            bool require_abort_handling = false;
            const Xbyak::RegExp dest_ptr = fastmem_marker ? EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling)
                                                          : EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
            const CodePtr location = code.getCurr();
            if constexpr (bitsize == 32) {
                code.movss(dword[dest_ptr + (fold ? disp : 0)], value);
            } else {
                code.movsd(qword[dest_ptr + (fold ? disp : 0)], value);
            }
            ctx.deferred_emits.emplace_back([=, this, &ctx] {
                Nx2EmitXmmFault(ctx, inst, true, bitsize, value, vaddr, fold ? disp : 0, location, fastmem_marker, abort, end);
            });
            code.L(*end);
            return;
        }
    }
    const int value_idx = bitsize == 128
                            ? ctx.reg_alloc.UseXmm(code, args[2]).getIdx()
                            : (ordered ? ctx.reg_alloc.UseScratchGpr(code, args[2]).getIdx() : ctx.reg_alloc.UseGpr(code, args[2]).getIdx());
    if (bitsize != 128 && fold && vaddr.getIdx() == value_idx) {
        const Xbyak::Reg64 whole = ctx.reg_alloc.ScratchGpr(code);
        code.lea(whole, ptr[vaddr + disp]);
        vaddr = whole;
        fold = false;
    }

    const auto wrapped_fn = write_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();

    if (fold) {
        const auto location = EmitWriteMemoryMov<bitsize>(code, r13 + vaddr + disp, value_idx, ordered);
        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            Nx2EmitFoldedFault(ctx, inst, location, wrapped_fn, vaddr, disp, *fastmem_marker, end);
        });
    } else if (fastmem_marker) {
        // Use fastmem
        bool require_abort_handling = false;
        const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);

        const auto location = EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);

            AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker, conf.recompile_on_fastmem_failure);

            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });
    } else {
        // Use page table
        ASSERT(conf.page_table);
        const auto dest_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });
    }
    code.L(*end);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());

    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;

        ctx.reg_alloc.HostCall(code, inst, {}, args[1]);

        code.mov(code.byte[code.ABI_JIT_PTR + NX2_STATE(exclusive_state)], u8(1));
        NX2_CORE_CONFIG(code.ABI_PARAM1);
        if (ordered) {
            code.mfence();
        }
        code.CallLambda([](AxxUserConfig& conf, Axx::VAddr vaddr) -> T {
            return conf.global_monitor->ReadAndMark<T>(conf.processor_id, vaddr, [&]() -> T {
                return (conf.callbacks->*callback)(vaddr, bitsize / CHAR_BIT);
            });
        });
        code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
    } else {
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
        ctx.reg_alloc.Use(code, args[1], ABI_PARAM2);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(code, nullptr);

        code.mov(code.byte[code.ABI_JIT_PTR + NX2_STATE(exclusive_state)], u8(1));
        NX2_CORE_CONFIG(code.ABI_PARAM1);
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        if (ordered) {
            code.mfence();
        }
        code.CallLambda([](AxxUserConfig& conf, Axx::VAddr vaddr, Vector& ret) {
            ret = conf.global_monitor->ReadAndMark<Vector>(conf.processor_id, vaddr, [&]() -> Vector {
                return (conf.callbacks->*callback)(vaddr);
            });
        });
        code.movups(result, xword[rsp + ABI_SHADOW_SPACE]);
        ctx.reg_alloc.ReleaseStackSpace(code, 16 + ABI_SHADOW_SPACE);

        ctx.reg_alloc.DefineValue(code, inst, result);
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.Use(code, args[1], ABI_PARAM2);
        ctx.reg_alloc.Use(code, args[2], HostLoc::XMM1);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(code, inst);
    } else {
        ctx.reg_alloc.HostCall(code, inst, {}, args[1], args[2]);
    }

    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
    Xbyak::Label end;
    code.mov(code.ABI_RETURN, u32(1));
    code.movzx(tmp.cvt32(), code.byte[code.ABI_JIT_PTR + NX2_STATE(exclusive_state)]);
    code.test(tmp.cvt8(), tmp.cvt8());
    code.je(end);
    code.xor_(tmp.cvt32(), tmp.cvt32());
    code.xchg(tmp.cvt8(), code.byte[code.ABI_JIT_PTR + NX2_STATE(exclusive_state)]);
    NX2_CORE_CONFIG(code.ABI_PARAM1);
    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;
        code.CallLambda([](AxxUserConfig& conf, Axx::VAddr vaddr, T value) -> u32 {
            return conf.global_monitor->DoExclusiveOperation<T>(conf.processor_id, vaddr, [&](T expected) -> bool {
                return (conf.callbacks->*callback)(vaddr, value, expected);
            }) ? 0 : 1;
        });
        if (ordered) {
            code.mfence();
        }
    } else {
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        code.movaps(xword[code.ABI_PARAM3], xmm1);
        code.CallLambda([](AxxUserConfig& conf, Axx::VAddr vaddr, Vector& value) -> u32 {
            return conf.global_monitor->DoExclusiveOperation<Vector>(conf.processor_id, vaddr, [&](Vector expected) -> bool {
                return (conf.callbacks->*callback)(vaddr, value, expected);
            }) ? 0 : 1;
        });
        if (ordered) {
            code.mfence();
        }
        ctx.reg_alloc.ReleaseStackSpace(code, 16 + ABI_SHADOW_SPACE);
    }
    code.L(end);

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor && conf.fastmem_pointer);
    if (!exception_handler.SupportsFastmem()) {
        EmitExclusiveReadMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    if constexpr (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm(code).getIdx() : ctx.reg_alloc.ScratchGpr(code).getIdx();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
    const Xbyak::Reg64 tmp2 = ctx.reg_alloc.ScratchGpr(code);

    const auto wrapped_fn = read_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];

    EmitExclusiveLock(code, conf, tmp, tmp2.cvt32());

    code.mov(code.byte[code.ABI_JIT_PTR + NX2_STATE(exclusive_state)], u8(1));
    NX2_CORE_MONITOR_ADDRESS(tmp);
    code.mov(qword[tmp], vaddr);

    const auto fastmem_marker = ShouldFastmem(ctx, inst);
    if (fastmem_marker) {
        SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
        bool require_abort_handling = false;

        const auto src_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);

        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);

        AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);

        code.L(*end);

        if (require_abort_handling) {
            ctx.deferred_emits.emplace_back([=, this] {
                code.L(*abort);
                code.call(wrapped_fn);
                code.jmp(*end, code.T_NEAR);
            });
        }
    } else {
        code.call(wrapped_fn);
    }

    NX2_CORE_MONITOR_VALUE(tmp);
    EmitWriteMemoryMov<bitsize>(code, tmp, value_idx, false);

    EmitExclusiveUnlock(code, conf, tmp, tmp2.cvt32());

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Reg64{value_idx});
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor && conf.fastmem_pointer);
    if (!exception_handler.SupportsFastmem()) {
        EmitExclusiveWriteMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    const auto value = [&] {
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
            return ctx.reg_alloc.UseXmm(code, args[2]);
        } else {
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
            return ctx.reg_alloc.UseGpr(code, args[2]);
        }
    }();
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const Xbyak::Reg32 status = ctx.reg_alloc.ScratchGpr(code).cvt32();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
    const Xbyak::Reg64 tmp2 = ctx.reg_alloc.ScratchGpr(code);

    const auto wrapped_fn = exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value.getIdx())];

    EmitExclusiveLock(code, conf, tmp, tmp2.cvt32());

    SharedLabel end = ctx.GenSharedLabel();

    code.mov(status, u32(1));
    code.movzx(tmp.cvt32(), code.byte[code.ABI_JIT_PTR + NX2_STATE(exclusive_state)]);
    code.test(tmp.cvt8(), tmp.cvt8());
    code.je(*end, code.T_NEAR);
    NX2_CORE_MONITOR_ADDRESS(tmp);
    code.cmp(qword[tmp], vaddr);
    code.jne(*end, code.T_NEAR);

    EmitExclusiveTestAndClear(code, conf, vaddr, tmp, rax);

    code.mov(code.byte[code.ABI_JIT_PTR + NX2_STATE(exclusive_state)], u8(0));
    NX2_CORE_MONITOR_VALUE(tmp);

    if constexpr (bitsize == 128) {
        code.mov(rax, qword[tmp + 0]);
        code.mov(rdx, qword[tmp + 8]);
        if (code.HasHostFeature(HostFeature::SSE41)) {
            code.movq(rbx, value);
            code.pextrq(rcx, value, 1);
        } else {
            code.movaps(xmm0, value);
            code.movq(rbx, xmm0);
            code.punpckhqdq(xmm0, xmm0);
            code.movq(rcx, xmm0);
        }
    } else {
        EmitReadMemoryMov<bitsize>(code, rax.getIdx(), tmp, false);
    }

    const auto fastmem_marker = ShouldFastmem(ctx, inst);
    if (fastmem_marker) {
        SharedLabel abort = ctx.GenSharedLabel();
        bool require_abort_handling = false;

        const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling, tmp);

        const auto location = code.getCurr();

        switch (bitsize) {
        case 8:
            code.lock();
            code.cmpxchg(code.byte[dest_ptr], value.cvt8());
            break;
        case 16:
            code.lock();
            code.cmpxchg(word[dest_ptr], value.cvt16());
            break;
        case 32:
            code.lock();
            code.cmpxchg(dword[dest_ptr], value.cvt32());
            break;
        case 64:
            code.lock();
            code.cmpxchg(qword[dest_ptr], value.cvt64());
            break;
        case 128:
            code.lock();
            code.cmpxchg16b(ptr[dest_ptr]);
            break;
        default:
            UNREACHABLE();
        }

        code.setnz(status.cvt8());
        ctx.deferred_emits.emplace_back([=, this] {
            code.L(*abort);
            code.call(wrapped_fn);

            AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);

            code.xor_(status.cvt32(), status.cvt32()); //dep-break
            code.test(code.al, code.al);
            code.setz(status.cvt8());
            code.jmp(*end, code.T_NEAR);
        });
    } else {
        code.call(wrapped_fn);
        code.xor_(status.cvt32(), status.cvt32()); //dep-break
        code.test(code.al, code.al);
        code.setz(status.cvt8());
    }

    code.L(*end);
    EmitExclusiveUnlock(code, conf, tmp, eax);
    ctx.reg_alloc.DefineValue(code, inst, status);
    EmitCheckMemoryAbort(ctx, inst);
}

#undef NX2_CORE_CALLBACK
#undef NX2_STATE
#undef NX2_PATCH_INFOS
#undef NX2_CORE_CONFIG
#undef NX2_CORE_MONITOR_ADDRESS
#undef NX2_CORE_MONITOR_VALUE
#undef AxxEmitX64
#undef AxxEmitContext
#undef AxxJitState
#undef AxxUserConfig
