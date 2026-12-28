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
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"
#include <boost/container/stable_vector.hpp>
#include <boost/container/small_vector.hpp>

#include "dynarmic/backend/x64/xbyak.h"
#include "dynarmic/mcl/bit.hpp"
#include "dynarmic/backend/exception_handler.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/ir/location_descriptor.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::IR {
class Block;
class Inst;
}  // namespace Dynarmic::IR

namespace Dynarmic {
enum class OptimizationFlag : u32;
}  // namespace Dynarmic

namespace Dynarmic::Backend::X64 {

class A64EmitX64;
class BlockOfCode;

using A64FullVectorWidth = std::integral_constant<size_t, 128>;

// Array alias that always sizes itself according to the given type T
// relative to the size of a vector register. e.g. T = u32 would result
// in a std::array<u32, 4>.
template<typename T>
using VectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T>>;

template<typename T>
using HalfVectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T> / 2>;

using SharedLabel = Xbyak::Label*;
struct EmitContext {
    EmitContext(RegAlloc& reg_alloc, IR::Block& block, boost::container::stable_vector<Xbyak::Label>& shared_labels);
    virtual ~EmitContext();
    virtual FP::FPCR FPCR(bool fpcr_controlled = true) const = 0;
    virtual bool HasOptimization(OptimizationFlag flag) const = 0;

    [[nodiscard]] inline Xbyak::Label* GenSharedLabel() {
        return &shared_labels.emplace_back();
    }

    std::vector<std::function<void()>> deferred_emits;
    RegAlloc& reg_alloc;
    IR::Block& block;
    boost::container::stable_vector<Xbyak::Label>& shared_labels;
};

class EmitX64 {
public:
    struct BlockDescriptor {
        CodePtr entrypoint;  // Entrypoint of emitted code
        u32 size;            // Length in bytes of emitted code
        /// Eglantine v345: compiled ahead, in cold code; Nx2Code::Promote compiles it again among
        /// the code that runs when it is used.
        bool ahead = false;
    };
    static_assert(sizeof(BlockDescriptor) == 16);

    explicit EmitX64(BlockOfCode& code);
    virtual ~EmitX64();

    /// Looks up an emitted host block in the cache.
    std::optional<BlockDescriptor> GetBasicBlock(IR::LocationDescriptor descriptor) const;
    /// The same, to change it.
    [[nodiscard]] BlockDescriptor* Nx2FindBlock(IR::LocationDescriptor descriptor);

    /// Empties the entire cache.
    virtual void ClearCache();

    /// Invalidates a selection of basic blocks.
    [[nodiscard]] int InvalidateBasicBlocks(const ::Common::unordered_set<IR::LocationDescriptor>& locations);

//protected:
    // Microinstruction emitters
#define OPCODE(name, type, ...) void Emit##name(EmitContext& ctx, IR::Inst* inst);
#define A32OPC(...)
#define A64OPC(...)
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    void EmitInvalid(EmitContext& ctx, IR::Inst* inst);

    // Helpers
    virtual std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const = 0;
    void EmitAddCycles(size_t cycles);
    Xbyak::Label EmitCond(IR::Cond cond);
    BlockDescriptor RegisterBlock(const IR::LocationDescriptor& location_descriptor, CodePtr entrypoint, size_t size);
    virtual void PushReturn(EmitContext& ctx, IR::Inst* inst); ///< EmitPushRSB
    void PushRSBHelper(Xbyak::Reg64 loc_desc_reg, Xbyak::Reg64 index_reg, IR::LocationDescriptor target);

#ifndef NDEBUG
    void EmitVerboseDebuggingOutput(RegAlloc& reg_alloc);
#endif
    virtual bool EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;
    virtual bool EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;

    // Patching
    enum class PatchKind : u32 { Jg, Jz, Jmp, MovRcx };
    /// Places in emitted code that jump to a block (or load its entrypoint), patched when it is
    /// compiled or invalidated: each the place's offset in the code space times four plus its
    /// PatchKind, 0 when unused. Most blocks are linked from one or two places.
    struct PatchInformation {
        std::array<u32, 2> first{};
        std::unique_ptr<std::vector<u32>> rest;
        /// Compact links: offset of the cold code that leaves for the dispatcher with this block's
        /// address as PC, 0 until something needs it.
        u32 exit_stub = 0;
    };
    /// Eglantine v304, compact links: the patched places are the 32-bit displacements of plain
    /// jumps (Jmp) and of the return address of a call (MovRcx, a lea), rewritten in place.
    [[nodiscard]] bool Nx2Compact() const noexcept {
        return nx2_compact;
    }
    /// The exit of `target_desc` in cold code (created when needed).
    virtual CodePtr Nx2ExitStub(const IR::LocationDescriptor& target_desc) = 0;
    /// Emits a jump (cc < 0) or conditional jump (x86 condition code) to a block.
    void Nx2EmitLink(int cc, const IR::LocationDescriptor& target_desc);
    /// A jump to the exit stub of a block.
    void Nx2EmitExit(const IR::LocationDescriptor& target_desc);
    /// The displacement of a jump to an exit stub, which has to wait when the stub does not exist
    /// and would go to where the jump is being written (cold code).
    void Nx2EmitExitRel32(const IR::LocationDescriptor& target_desc);
    /// After a block in cold code: the stubs its jumps wait for.
    void Nx2EmitMissingExits();
    std::vector<std::pair<size_t, IR::LocationDescriptor>> nx2_missing_exits;
    void Nx2WriteRel32(size_t offset, CodePtr target);
    /// Before an instruction whose 32-bit displacement (after `opcode_size` bytes) is one of those
    /// places: keeps the displacement within a cache line, so that one store changes it while
    /// other emulated cores run the same code.
    void Nx2AlignRel32(size_t opcode_size);
    bool nx2_compact = false;
    /// The block being emitted is compiled ahead (BlockDescriptor::ahead).
    bool nx2_ahead = false;
    [[nodiscard]] virtual bool Nx2SupportsCompact() const noexcept {
        return false;
    }
    /// Records that the code about to be emitted at the current position is a patch of `kind`.
    void AddPatchLocation(const IR::LocationDescriptor& target_desc, PatchKind kind);
    void Patch(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr);
    virtual void Unpatch(const IR::LocationDescriptor& target_desc);
    virtual void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) = 0;

    // State
    BlockOfCode& code;
    ExceptionHandler exception_handler;
    ::Common::unordered_map<IR::LocationDescriptor, BlockDescriptor> block_descriptors;
    ::Common::unordered_map<IR::LocationDescriptor, PatchInformation> patch_information;

    // We need materialized protected members
    friend class A64EmitX64;
};

}  // namespace Dynarmic::Backend::X64
