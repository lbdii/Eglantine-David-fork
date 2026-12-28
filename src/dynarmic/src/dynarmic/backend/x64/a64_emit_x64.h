// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <cstddef>
#include <map>
#include <functional>
#include <mutex>
#include <optional>
#include <tuple>
#include <vector>
#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"
#include <boost/container/static_vector.hpp>

#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/callback.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::Backend::X64 {

struct A64EmitContext final : public EmitContext {
    A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block, boost::container::stable_vector<Xbyak::Label>& shared_labels);

    A64::LocationDescriptor Location() const;
    bool IsSingleStep() const;
    FP::FPCR FPCR(bool fpcr_controlled = true) const override;

    bool HasOptimization(OptimizationFlag flag) const override {
        return conf.HasOptimization(flag);
    }

    const A64::UserConfig& conf;
};

class A64EmitX64 final : public EmitX64 {
public:
    A64EmitX64(BlockOfCode& code, A64::UserConfig conf);
    ~A64EmitX64() override;

    /// Emit host machine code for a basic block with intermediate representation `block`.
    /// @note block is modified.
    [[nodiscard]] int Emit(IR::Block& block, CodePtr& output);

    void ClearCache() override;

    [[nodiscard]] int InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges);

//protected:
    struct FastDispatchEntry {
        u64 location_descriptor = 0xFFFF'FFFF'FFFF'FFFFull;
        const void* code_ptr = nullptr;
    };
    static_assert(sizeof(FastDispatchEntry) == 0x10);
    static constexpr size_t fast_dispatch_table_size = 0x100000;

    /// The dispatch tables of the emulated cores that run this code (each has its own).
    void Nx2AddDispatchTable(FastDispatchEntry* table, const u64* mask);
    void Nx2RemoveDispatchTable(FastDispatchEntry* table);
    /// Eglantine v347: a word for each block compiled ahead (nx2_run_blocks), 0 until the block
    /// runs: then the time (rdtsc) with the core that ran it (A64JitState::Nx2Core::run_tag) in
    /// the bits of Nx2RunCoreMask. Whoever reads them sets them back to 0.
    static constexpr size_t Nx2RunSlots = size_t{2} << 20;
    static constexpr u32 Nx2RunCoreMask = 7;
    u32* nx2_run_slots = nullptr;
    std::vector<IR::LocationDescriptor> nx2_run_blocks;

    /// A block has gone, or has new code: the tables have to ask again.
    void Nx2ForgetTarget(IR::LocationDescriptor location);
    /// A callback of the emulated core that runs the code.
    template<auto function>
    [[nodiscard]] ArgCallback Nx2CoreCallback() const {
        return Devirtualize<function>(conf.callbacks).Nx2FromState(A64_STATE(nx2_core.callbacks));
    }
    void GenMemory128Accessors();
    void GenFastmemFallbacks();
    void GenTerminalHandlers();

    // Microinstruction emitters
    void PushReturn(EmitContext& ctx, IR::Inst* inst) override;
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) void EmitA64##name(A64EmitContext& ctx, IR::Inst* inst);
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

    // Helpers
    std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const override;

    // Fastmem information
    using DoNotFastmemMarker = std::tuple<IR::LocationDescriptor, unsigned>;
    /// Where a fastmem access that faults goes: code addresses are offsets in the code space.
    struct FastmemPatchInfo {
        u32 rip;
        u32 resume_rip;
        u32 callback;
        u32 inst_name : 31;
        u32 recompile : 1;
        IR::LocationDescriptor location;
    };
    std::optional<DoNotFastmemMarker> ShouldFastmem(A64EmitContext& ctx, IR::Inst* inst) const;
    void AddFastmemPatch(CodePtr location, CodePtr resume_location, void (*callback)(), const DoNotFastmemMarker& marker, bool recompile);
    FakeCall FastmemCallback(u64 rip);
    void Nx2EmitFoldedFault(A64EmitContext& ctx, IR::Inst* inst, CodePtr location, void (*callback)(), Xbyak::Reg64 vaddr, s32 disp, const DoNotFastmemMarker& marker, Xbyak::Label* end, const std::function<void()>& after = {});
    void Nx2EmitXmmFault(A64EmitContext& ctx, IR::Inst* inst, bool is_write, size_t bitsize, Xbyak::Xmm value, Xbyak::Reg64 vaddr, s32 disp, CodePtr location, const std::optional<DoNotFastmemMarker>& marker, Xbyak::Label* abort, Xbyak::Label* end);

    // Memory access helpers
    void EmitCheckMemoryAbort(A64EmitContext& ctx, IR::Inst* inst, Xbyak::Label* end = nullptr);
    template<size_t bits>
    void EmitNativeAtomic(A64EmitContext& ctx, IR::Inst* inst, bool cas);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryRead(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryWrite(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemoryInline(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemoryInline(A64EmitContext& ctx, IR::Inst* inst);

    // Eglantine v304: fused compares (ir/nx2_late_passes.h).
    struct Nx2HostCond {
        u8 cc;     ///< x86 condition code
        u8 parity; ///< floats: 1 = and not PF (equal), 2 = or PF (not equal)
    };
    struct Nx2Operands {
        u8 kind;
        u8 cond;
        bool same;             ///< b is a
        std::optional<u64> imm; ///< b, when it fits the instruction
        int a;                 ///< register index (GPR or XMM)
        int b;
    };
    [[nodiscard]] Nx2Operands Nx2UseOperands(A64EmitContext& ctx, IR::Inst* inst, Argument& a, Argument& b, size_t a_index, u8 kind, u8 cond);
    Nx2HostCond Nx2EmitCompare(const Nx2Operands& operands);
    /// Jumps to `target` when the condition holds (or when it doesn't).
    void Nx2JumpIf(Nx2HostCond cond, bool holds, Xbyak::Label& target, bool is_near = false);
    void Nx2EmitSelect(A64EmitContext& ctx, IR::Inst* inst, int bitsize);
    void Nx2EmitBranch(const IR::Term::If& terminal, IR::LocationDescriptor initial_location, bool is_single_step);
    /// The leaf is one jump without a halt check: the block it goes to.
    [[nodiscard]] std::optional<IR::LocationDescriptor> Nx2PlainLink(const IR::Term::LeafTerminal& leaf, IR::LocationDescriptor initial_location, bool is_single_step) const;
    CodePtr Nx2ExitStub(const IR::LocationDescriptor& target_desc) override;
    [[nodiscard]] bool Nx2SupportsCompact() const noexcept override {
        return conf.HasOptimization(OptimizationFlag::BlockLinking) && !conf.enable_cycle_counting;
    }


    // Terminal instruction emitters
    bool EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    bool EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;

    // Patching
    void Unpatch(const IR::LocationDescriptor& target_desc) override;
    void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) override;

//data
    const A64::UserConfig conf;
    RegAlloc reg_alloc; //reusable reg alloc
    BlockRangeInformation<u64> block_ranges;
    std::vector<std::pair<FastDispatchEntry*, const u64*>> nx2_dispatch_tables;
    /// Held while code is looked up, emitted, linked or dropped: the emulated cores of a process
    /// can share this object (A64::UserConfig::nx2_share_key).
    std::mutex nx2_mutex;
    /// Sorted by rip: of the code that runs, of cold code (blocks compiled ahead).
    std::array<std::vector<FastmemPatchInfo>, 2> fastmem_patch_info;
    ::Common::unordered_map<std::tuple<bool, size_t, int, int>, void (*)()> read_fallbacks;
    ::Common::unordered_map<std::tuple<bool, size_t, int, int>, void (*)()> write_fallbacks;
    ::Common::unordered_map<std::tuple<bool, size_t, int, int>, void (*)()> exclusive_write_fallbacks;
    ::Common::unordered_set<DoNotFastmemMarker> do_not_fastmem;
    boost::container::stable_vector<Xbyak::Label> shared_labels;
    const void* terminal_handler_pop_rsb_hint = nullptr;
    const void* nx2_push_return_link = nullptr; ///< a call: X30 and the return stack
    const void* nx2_push_return = nullptr;      ///< the return stack alone
    const void* terminal_handler_fast_dispatch_hint = nullptr;
    FastDispatchEntry& (*fast_dispatch_table_lookup)(u64, FastDispatchEntry*, u64) = nullptr;
    void (*memory_read_128)() = nullptr;
    void (*memory_write_128)() = nullptr;
    void (*memory_exclusive_write_128)() = nullptr;
};

}  // namespace Dynarmic::Backend::X64
