// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "dynarmic/ir/nx2_late_passes.h"

#include <algorithm>
#include <array>
#include <optional>
#include <variant>

#include <boost/container/small_vector.hpp>

#include "common/assert.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/interface/nx2_jit_options.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::Optimization {
namespace {

using IR::Inst;
using IR::Opcode;
using IR::Value;

[[nodiscard]] bool IsPlainMemoryAccess(Opcode op) {
    switch (op) {
    case Opcode::A64ReadMemory8:
    case Opcode::A64ReadMemory16:
    case Opcode::A64ReadMemory32:
    case Opcode::A64ReadMemory64:
    case Opcode::A64ReadMemory128:
    case Opcode::A64WriteMemory8:
    case Opcode::A64WriteMemory16:
    case Opcode::A64WriteMemory32:
    case Opcode::A64WriteMemory64:
    case Opcode::A64WriteMemory128:
        return true;
    default:
        return false;
    }
}

/// `inst` adds a constant (as an address offset would): that constant.
[[nodiscard]] std::optional<s64> AddedConstant(const Inst& inst) {
    if (inst.GetOpcode() == Opcode::Add64) {
        const Value b = inst.GetArg(1), carry = inst.GetArg(2);
        if (b.IsImmediate() && carry.IsImmediate() && !carry.GetU1() && !inst.GetArg(0).IsImmediate()) {
            return static_cast<s64>(b.GetImmediateAsU64());
        }
    } else if (inst.GetOpcode() == Opcode::Sub64) {
        const Value b = inst.GetArg(1), carry = inst.GetArg(2);
        if (b.IsImmediate() && carry.IsImmediate() && carry.GetU1() && !inst.GetArg(0).IsImmediate()) {
            return static_cast<s64>(0 - b.GetImmediateAsU64());
        }
    }
    return std::nullopt;
}

void RemoveUnused(IR::Block& block) {
    for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
        if (!it->HasUses() && !IR::MayHaveSideEffects(it->GetOpcode())) {
            it->Invalidate();
        }
    }
    for (auto it = block.instructions.begin(); it != block.instructions.end();) {
        if (it->GetOpcode() == Opcode::Void) {
            it = block.instructions.erase(it);
        } else {
            ++it;
        }
    }
}

/// ldr x0, [x1, #16]: the access takes base and offset, the addition goes when nothing else uses
/// it. Accesses whose addition stays for something else (write-back, pointer kept) are left as they
/// are: the base would have to outlive the addition.
void FoldAddresses(IR::Block& block) {
    // Uses of each addition by accesses and by additions that go themselves (IR names are not
    // unique after the earlier passes: a small table by pointer).
    boost::container::small_vector<std::pair<Inst*, u32>, 32> folds;
    const auto count_of = [&](Inst* inst) -> u32& {
        for (auto& [key, count] : folds) {
            if (key == inst) {
                return count;
            }
        }
        return folds.emplace_back(inst, 0u).second;
    };
    const auto goes_away = [&](Inst* inst) {
        for (const auto& [key, count] : folds) {
            if (key == inst) {
                return count == inst->UseCount();
            }
        }
        return false;
    };
    bool any = false;
    for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
        Inst& inst = *it;
        if (IsPlainMemoryAccess(inst.GetOpcode())) {
            const Value address = inst.GetArg(1);
            if (!address.IsImmediate() && AddedConstant(*address.GetInst())) {
                ++count_of(address.GetInst());
                any = true;
            }
        } else if (any && AddedConstant(inst) && goes_away(&inst)) {
            const Value base = inst.GetArg(0);
            if (AddedConstant(*base.GetInst())) {
                ++count_of(base.GetInst());
            }
        }
    }
    if (!any) {
        return;
    }
    for (Inst& inst : block.instructions) {
        if (!IsPlainMemoryAccess(inst.GetOpcode())) {
            continue;
        }
        Value address = inst.GetArg(1);
        s64 offset = 0;
        while (!address.IsImmediate() && goes_away(address.GetInst())) {
            const s64 sum = offset + *AddedConstant(*address.GetInst());
            if (sum != static_cast<s32>(sum) || sum == -0x80000000LL) {
                break;
            }
            offset = sum;
            address = address.GetInst()->GetArg(0);
        }
        if (offset != 0) {
            // (Counts change here: goes_away is only asked for additions, whose own count was
            // taken above; keep it in step.)
            Inst* const from = inst.GetArg(1).GetInst();
            --count_of(from);
            inst.SetArg(1, address);
            inst.nx2_disp = static_cast<s32>(offset);
        }
    }
    RemoveUnused(block);
}

/// How the guest flags were made, when a compare can be repeated for whoever reads them.
struct FlagSource {
    Nx2FlagKind kind{};
    bool logical{}; ///< Test of a value or a & b: C and V are 0
    Value a;
    Value b;
};

[[nodiscard]] std::optional<FlagSource> SourceOfOperation(Inst* op) {
    const auto opcode = op->GetOpcode();
    switch (opcode) {
    case Opcode::Sub32:
    case Opcode::Sub64: {
        const Value carry = op->GetArg(2);
        if (!carry.IsImmediate() || !carry.GetU1()) {
            return std::nullopt;
        }
        return FlagSource{opcode == Opcode::Sub64 ? Nx2FlagSub64 : Nx2FlagSub32, false,
                          op->GetArg(0), op->GetArg(1)};
    }
    case Opcode::Add32:
    case Opcode::Add64: {
        // cmn a, #imm is cmp a, #-imm, except for 0 (carry) and the lowest number (overflow).
        const Value b = op->GetArg(1), carry = op->GetArg(2);
        if (!carry.IsImmediate() || carry.GetU1() || !b.IsImmediate()) {
            return std::nullopt;
        }
        if (opcode == Opcode::Add64) {
            const u64 imm = b.GetU64();
            if (imm == 0 || imm == (u64{1} << 63)) {
                return std::nullopt;
            }
            return FlagSource{Nx2FlagSub64, false, op->GetArg(0), Value{u64{0} - imm}};
        }
        const u32 imm = b.GetU32();
        if (imm == 0 || imm == (u32{1} << 31)) {
            return std::nullopt;
        }
        return FlagSource{Nx2FlagSub32, false, op->GetArg(0), Value{u32{0} - imm}};
    }
    case Opcode::And32:
    case Opcode::And64:
        // tst: the result itself has no other use.
        if (op->UseCount() == 1) {
            return FlagSource{opcode == Opcode::And64 ? Nx2FlagTest64 : Nx2FlagTest32, true,
                              op->GetArg(0), op->GetArg(1)};
        }
        [[fallthrough]];
    case Opcode::AndNot32:
    case Opcode::AndNot64:
    case Opcode::Eor32:
    case Opcode::Eor64:
    case Opcode::Or32:
    case Opcode::Or64:
    case Opcode::Not32:
    case Opcode::Not64: {
        const bool wide = op->GetType() == IR::Type::U64;
        return FlagSource{wide ? Nx2FlagTest64 : Nx2FlagTest32, true, Value{op}, Value{op}};
    }
    default:
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<FlagSource> SourceOf(const Value& flags) {
    if (flags.IsImmediate()) {
        return std::nullopt;
    }
    Inst* const inst = flags.GetInst();
    switch (inst->GetOpcode()) {
    case Opcode::GetNZCVFromOp:
        return SourceOfOperation(inst->GetArg(0).GetInst());
    case Opcode::FPCompare32:
        return FlagSource{inst->GetArg(2).GetU1() ? Nx2FlagFloatE32 : Nx2FlagFloat32, false,
                          inst->GetArg(0), inst->GetArg(1)};
    case Opcode::FPCompare64:
        return FlagSource{inst->GetArg(2).GetU1() ? Nx2FlagFloatE64 : Nx2FlagFloat64, false,
                          inst->GetArg(0), inst->GetArg(1)};
    default:
        return std::nullopt;
    }
}

[[nodiscard]] bool CanFuse(const FlagSource& source, IR::Cond cond) {
    if (source.a.IsImmediate()) {
        return false;
    }
    switch (cond) {
    case IR::Cond::AL:
    case IR::Cond::NV:
        return false;
    case IR::Cond::CS:
    case IR::Cond::CC:
    case IR::Cond::HI:
    case IR::Cond::LS:
        return !source.logical;
    default:
        return true;
    }
}

/// Decodes guest code from `pc` until something reads the flags (true) or replaces them (false).
/// Anything unusual counts as a read.
class FlagLiveness {
public:
    explicit FlagLiveness(const A64::UserConfig& conf_) : conf{conf_} {}

    /// ldp x29, x30, [sp...]: a function that puts back its caller's frame ends for good.
    [[nodiscard]] static bool IsEpilogue(u32 op) {
        return (op & 0xFE407FFF) == 0xA8407BFD;
    }

    [[nodiscard]] std::optional<u32> Read(u64 pc) const {
        // (The callbacks are those of one core: Nx2Code::Promote is on another thread.)
        return conf.nx2_read_code ? conf.nx2_read_code(pc) : conf.callbacks->MemoryReadCode(pc);
    }

    /// Calls and returns: the procedure call standard says that the flags don't outlive them, and
    /// Nintendo's compiler doesn't follow it in the bits of code it shares between functions ("cmp;
    /// str; ret", then "b.hi" where it was called from). Luigi's Mansion 3 took its frame memory for
    /// full that way: characters without light, then a hang. So a direct call is followed, and a
    /// return only counts as the end when the function had a frame.
    [[nodiscard]] bool LiveAt(u64 pc, int depth = 0) {
        bool epilogue = false;
        for (int i = 0; i < 32; ++i, pc += 4) {
            if (--budget < 0) {
                return true;
            }
            const auto word = Read(pc);
            if (!word) {
                return true;
            }
            const u32 op = *word;
            epilogue |= IsEpilogue(op);
            const u32 group = (op >> 25) & 0xF;
            if ((group & 0b1110) == 0b1000) {
                // Data processing, immediate. adds/subs (immediate); ands (immediate).
                if ((op & 0x1F000000) == 0x11000000 && (op & 0x20000000)) {
                    return false;
                }
                if ((op & 0x7F800000) == 0x72000000) {
                    return false;
                }
                continue;
            }
            if ((group & 0b0111) == 0b0101) {
                // Data processing, register.
                if ((op & 0x1F000000) == 0x0A000000) {
                    if ((op & 0x60000000) == 0x60000000) {
                        return false; // ands, bics
                    }
                    continue;
                }
                if ((op & 0x1F000000) == 0x0B000000) {
                    if (op & 0x20000000) {
                        return false; // adds, subs (shifted, extended)
                    }
                    continue;
                }
                if ((op & 0x1FE00000) == 0x1A000000 || (op & 0x1FE00000) == 0x1A400000 ||
                    (op & 0x1FE00000) == 0x1A800000) {
                    return true; // adc, sbc, rmif, setf, ccmp, ccmn, csel...
                }
                continue; // two and one source, multiply
            }
            if ((group & 0b0101) == 0b0100) {
                continue; // loads and stores
            }
            if ((group & 0b0111) == 0b0111) {
                // Floating point and SIMD.
                if ((op & 0xFF200C00) == 0x1E200400 || (op & 0xFF200C00) == 0x1E200C00) {
                    return true; // fccmp, fcsel
                }
                if ((op & 0xFF20FC07) == 0x1E202000) {
                    return false; // fcmp
                }
                continue;
            }
            if ((group & 0b1110) == 0b1010) {
                // Branches, exceptions, system.
                if ((op & 0x7C000000) == 0x14000000) {
                    if ((op & 0x80000000) && !Nx2Has(Nx2DeadFlagsAbi)) {
                        return true; // bl
                    }
                    const s64 offset = static_cast<s64>(static_cast<s32>(op << 6) >> 6) * 4;
                    if (offset == 0) {
                        return true;
                    }
                    pc += static_cast<u64>(offset) - 4;
                    continue;
                }
                if ((op & 0x7E000000) == 0x34000000 || (op & 0x7E000000) == 0x36000000) {
                    // cbz, cbnz, tbz, tbnz: both ways.
                    if (depth >= 3) {
                        return true;
                    }
                    const s64 offset = (op & 0x02000000)
                                           ? static_cast<s64>(static_cast<s32>(op << 13) >> 18) * 4
                                           : static_cast<s64>(static_cast<s32>(op << 8) >> 13) * 4;
                    if (LiveAt(pc + static_cast<u64>(offset), depth + 1)) {
                        return true;
                    }
                    continue;
                }
                if ((op & 0xFE000000) == 0xD6000000) {
                    return !Nx2Has(Nx2DeadFlagsAbi) || LiveAfterJump(op, epilogue);
                }
                if ((op & 0xFFFFF01F) == 0xD503201F && (op == 0xD503201F || (op & 0xF00) != 0)) {
                    continue; // nop, bti... (yield, wfe and sev leave through a callback)
                }
                if ((op & 0xFFFFF000) == 0xD5033000) {
                    continue; // barriers
                }
                if ((op & 0xFFF00000) == 0xD5300000 || (op & 0xFFF00000) == 0xD5100000) {
                    // mrs, msr: not NZCV (op0 3, op1 3, CRn 4, CRm 2, op2 0).
                    if ((op & 0x000FFFE0) != 0x000B4200) {
                        continue;
                    }
                }
                return true; // b.cond, svc...
            }
            return true;
        }
        return true;
    }

    /// br, blr and ret.
    [[nodiscard]] static bool LiveAfterJump(u32 op, bool epilogue) {
        switch (op & 0xFFFFFC1F) {
        case 0xD63F0000: // blr: only true functions are called through a pointer
            return false;
        case 0xD65F0000: // ret
            return !epilogue;
        case 0xD61F0000: { // br: to another module by x16 or x17, else a jump table or a last call
            const u32 reg = (op >> 5) & 31;
            return !epilogue && reg != 16 && reg != 17;
        }
        default:
            return true;
        }
    }

    /// The jump a block ends with, which its terminal doesn't tell.
    [[nodiscard]] bool LiveAfterBlock(const IR::Block& block) const {
        // (A block can go through several pieces of code: back from its end, to the jump before.)
        const u64 end = A64::LocationDescriptor{block.EndLocation()}.PC();
        const auto jump = Read(end - 4);
        if (!jump) {
            return true;
        }
        const u32 last = *jump;
        bool epilogue = false;
        for (u64 back = 2; back <= 16 && !epilogue; ++back) {
            const auto word = Read(end - back * 4);
            if (!word || (*word & 0x7C000000) == 0x14000000 || (*word & 0xFE000000) == 0xD6000000) {
                break;
            }
            epilogue = IsEpilogue(*word);
        }
        return LiveAfterJump(last, epilogue);
    }

private:
    const A64::UserConfig& conf;
    int budget = 160;
};

[[nodiscard]] bool LeafReadsFlags(const IR::Term::LeafTerminal& leaf, FlagLiveness& liveness,
                                  const IR::Block& block) {
    const auto live_at = [&](const IR::LocationDescriptor& next) {
        return liveness.LiveAt(A64::LocationDescriptor{next}.PC());
    };
    if (const auto* link = std::get_if<IR::Term::LinkBlock>(&leaf)) {
        return live_at(link->next);
    }
    if (const auto* link = std::get_if<IR::Term::LinkBlockFast>(&leaf)) {
        return live_at(link->next);
    }
    if (std::holds_alternative<IR::Term::PopRSBHint>(leaf) ||
        std::holds_alternative<IR::Term::FastDispatchHint>(leaf)) {
        return !Nx2Has(Nx2DeadFlagsAbi) || liveness.LiveAfterBlock(block); // ret, br, blr
    }
    return true;
}

[[nodiscard]] bool BlockLeavesFlagsLive(const IR::Block& block, const A64::UserConfig& conf) {
    if (!Nx2Has(Nx2DeadFlags)) {
        return true;
    }
    const auto& terminal = block.terminal;
    FlagLiveness liveness{conf};
    if (const auto* leaf = std::get_if<IR::Term::LeafTerminal>(&terminal)) {
        return LeafReadsFlags(*leaf, liveness, block);
    }
    if (const auto* branch = std::get_if<IR::Term::If>(&terminal)) {
        return LeafReadsFlags(branch->then_, liveness, block) || LeafReadsFlags(branch->else_, liveness, block);
    }
    if (const auto* branch = std::get_if<IR::Term::CheckBit>(&terminal)) {
        return LeafReadsFlags(branch->then_, liveness, block) || LeafReadsFlags(branch->else_, liveness, block);
    }
    return true;
}

/// Whether an instruction may read the guest flags in a way that can't be fused.
[[nodiscard]] bool ReadsFlagsPlainly(Opcode op) {
    switch (op) {
    case Opcode::A64GetNZCVRaw:
    case Opcode::A64GetCFlag:
    case Opcode::A64CallSupervisor:
    case Opcode::A64ExceptionRaised:
    case Opcode::CallHostFunction:
    case Opcode::Breakpoint:
        return true;
    default:
        return false;
    }
}

/// Whether `cond` holds on packed NZCV flags.
[[nodiscard]] bool Holds(IR::Cond cond, u32 flags) {
    const bool n = (flags >> 31) & 1, z = (flags >> 30) & 1, c = (flags >> 29) & 1,
               v = (flags >> 28) & 1;
    switch (cond) {
    case IR::Cond::EQ:
        return z;
    case IR::Cond::NE:
        return !z;
    case IR::Cond::CS:
        return c;
    case IR::Cond::CC:
        return !c;
    case IR::Cond::MI:
        return n;
    case IR::Cond::PL:
        return !n;
    case IR::Cond::VS:
        return v;
    case IR::Cond::VC:
        return !v;
    case IR::Cond::HI:
        return c && !z;
    case IR::Cond::LS:
        return !c || z;
    case IR::Cond::GE:
        return n == v;
    case IR::Cond::LT:
        return n != v;
    case IR::Cond::GT:
        return !z && n == v;
    case IR::Cond::LE:
        return z || n != v;
    default:
        return true;
    }
}

void FuseCompares(IR::Block& block, const A64::UserConfig& conf) {
    struct Set {
        Inst* inst{};
        std::optional<FlagSource> source;
        /// ccmp: the flags are those of `source` when `cond` holds on the flags of set `from`,
        /// else `constant` (NZCV in bits 28-31).
        bool conditional{};
        int from{-1};
        IR::Cond cond{};
        u32 constant{};
        bool needed{};
    };
    boost::container::small_vector<Set, 8> sets;
    struct Read {
        Inst* inst{};
        int set{-1};
    };
    boost::container::small_vector<Read, 8> selects;
    boost::container::small_vector<std::pair<Inst*, int>, 4> flag_selects; // ccmp's own select
    int current = -1;
    const auto need = [&](int index) {
        if (index >= 0) {
            sets[index].needed = true;
        }
    };
    for (Inst& inst : block.instructions) {
        const auto op = inst.GetOpcode();
        if (op == Opcode::A64SetNZCV) {
            Set set{.inst = &inst};
            const Value value = inst.GetArg(0);
            set.source = SourceOf(value);
            if (!set.source && !value.IsImmediate() &&
                value.GetInst()->GetOpcode() == Opcode::ConditionalSelectNZCV &&
                value.GetInst()->UseCount() == 1) {
                Inst* const select = value.GetInst();
                const Value other = select->GetArg(2);
                for (const auto& [flag_select, from] : flag_selects) {
                    if (flag_select == select && from >= 0 && !other.IsImmediate() &&
                        other.GetInst()->GetOpcode() == Opcode::NZCVFromPackedFlags &&
                        other.GetInst()->GetArg(0).IsImmediate()) {
                        set.source = SourceOf(select->GetArg(1));
                        set.conditional = true;
                        set.from = from;
                        set.cond = select->GetArg(0).GetCond();
                        set.constant = other.GetInst()->GetArg(0).GetU32();
                    }
                }
            }
            current = static_cast<int>(sets.size());
            sets.push_back(set);
        } else if (op == Opcode::A64SetNZCVRaw) {
            current = static_cast<int>(sets.size());
            sets.push_back(Set{.inst = &inst, .needed = true});
        } else if (op == Opcode::ConditionalSelect32 || op == Opcode::ConditionalSelect64) {
            selects.push_back({&inst, current});
        } else if (op == Opcode::ConditionalSelectNZCV) {
            flag_selects.emplace_back(&inst, current);
        } else if (ReadsFlagsPlainly(op)) {
            need(current);
        }
    }
    if (sets.empty()) {
        return;
    }

    // Selects: the compare again, right before the conditional move.
    boost::container::small_vector<const Read*, 8> fused_selects;
    for (const Read& read : selects) {
        const IR::Cond cond = read.inst->GetArg(0).GetCond();
        if (read.set >= 0 && sets[read.set].source && !sets[read.set].conditional &&
            CanFuse(*sets[read.set].source, cond)) {
            fused_selects.push_back(&read);
        } else if (cond != IR::Cond::AL && cond != IR::Cond::NV) {
            need(read.set);
        }
    }
    // The terminal.
    const auto* const branch = std::get_if<IR::Term::If>(&block.terminal);
    struct Step {
        int set;
        int next;         ///< The ccmp that reads its flags
        IR::Cond cond;    ///< Goes on when it holds
        bool taken_early; ///< The branch when it doesn't
    };
    boost::container::small_vector<Step, 4> steps; // last compare first
    bool fuse_branch = false;
    if (branch != nullptr && branch->if_ != IR::Cond::AL && branch->if_ != IR::Cond::NV) {
        fuse_branch = current >= 0 && sets[current].source && CanFuse(*sets[current].source, branch->if_);
        // cmp, ccmp, ccmp...: each compare settles the branch or leaves it to the next one.
        for (int index = current; fuse_branch && sets[index].conditional;) {
            const Set& set = sets[index];
            const int from = set.from;
            if (!sets[from].source || !CanFuse(*sets[from].source, set.cond)) {
                fuse_branch = false;
                break;
            }
            // The flags are now a constant: every later ccmp must fail on it as well.
            u32 flags = set.constant;
            for (auto later = steps.rbegin(); later != steps.rend(); ++later) {
                if (Holds(later->cond, flags)) {
                    fuse_branch = false;
                    break;
                }
                flags = sets[later->next].constant;
            }
            steps.push_back({from, index, set.cond, Holds(branch->if_, flags)});
            index = from;
        }
        if (!fuse_branch) {
            need(current);
        }
    }
    if (current >= 0 && !sets[current].needed && BlockLeavesFlagsLive(block, conf)) {
        sets[current].needed = true;
    }
    // Backwards: a ccmp that is needed needs the flags it reads.
    for (int index = static_cast<int>(sets.size()) - 1; index >= 0; --index) {
        Set& set = sets[index];
        const Value value = set.inst->GetOpcode() == Opcode::A64SetNZCV ? set.inst->GetArg(0) : Value{};
        if (!set.needed || value.IsEmpty() || value.IsImmediate() ||
            value.GetInst()->GetOpcode() != Opcode::ConditionalSelectNZCV) {
            continue;
        }
        for (const auto& [flag_select, from] : flag_selects) {
            if (flag_select == value.GetInst()) {
                need(from);
            }
        }
    }
    // A ccmp select whose value goes anywhere else keeps its flags too.
    for (const auto& [flag_select, from] : flag_selects) {
        bool only_ours = false;
        for (const Set& set : sets) {
            only_ours |= set.inst->GetOpcode() == Opcode::A64SetNZCV &&
                         !set.inst->GetArg(0).IsImmediate() &&
                         set.inst->GetArg(0).GetInst() == flag_select && flag_select->UseCount() == 1;
        }
        if (!only_ours) {
            need(from);
        }
    }

    for (const Read* read : fused_selects) {
        Inst& inst = *read->inst;
        const FlagSource& source = *sets[read->set].source;
        const auto cond = inst.GetArg(0).GetCond();
        const bool wide = inst.GetOpcode() == Opcode::ConditionalSelect64;
        const Value then_value = inst.GetArg(1), else_value = inst.GetArg(2);
        const auto it = block.PrependNewInst(
            IR::Block::iterator{inst}, wide ? Opcode::A64Nx2Select64 : Opcode::A64Nx2Select32,
            {then_value, else_value, source.a, source.b});
        it->nx2_kind = source.kind;
        it->nx2_cond = static_cast<u8>(cond);
        inst.ReplaceUsesWith(Value{&*it});
    }
    if (fuse_branch) {
        const Set& set = sets[current];
        const FlagSource& source = *set.source;
        for (auto step = steps.rbegin(); step != steps.rend(); ++step) {
            const FlagSource& before = *sets[step->set].source;
            const auto it = block.AppendNewInst(Opcode::A64Nx2Step, {before.a, before.b});
            it->nx2_kind = before.kind;
            it->nx2_cond = static_cast<u8>(step->cond);
            it->nx2_disp = step->taken_early ? 1 : 0;
            it->nx2_shift = static_cast<u8>(steps.rend() - step); // (How far its jump goes.)
        }
        const auto it = block.AppendNewInst(Opcode::A64Nx2Compare, {source.a, source.b});
        it->nx2_kind = source.kind;
        it->nx2_cond = static_cast<u8>(branch->if_);
    }
    for (Set& set : sets) {
        if (set.needed || set.inst->GetOpcode() != Opcode::A64SetNZCV) {
            continue;
        }
        const Value value = set.inst->GetArg(0);
        set.inst->Invalidate();
        // (Not removed as unused by itself: it may raise floating point exceptions, which the
        // fused compare does as well.)
        if (!value.IsImmediate() && !value.GetInst()->HasUses() &&
            (value.GetInst()->GetOpcode() == Opcode::FPCompare32 ||
             value.GetInst()->GetOpcode() == Opcode::FPCompare64)) {
            value.GetInst()->Invalidate();
        }
    }
    // Identities (replaced selects) out of the arguments, then everything unused.
    for (Inst& inst : block.instructions) {
        for (size_t i = 0; i < inst.NumArgs(); ++i) {
            if (Value arg = inst.GetArg(i); arg.IsIdentity()) {
                do {
                    arg = arg.GetInst()->GetArg(0);
                } while (arg.IsIdentity());
                inst.SetArg(i, arg);
            }
        }
    }
    RemoveUnused(block);
}

/// cbz, tbz...: a compare for the terminal instead of a byte written to and read from the stack.
void FuseCheckBit(IR::Block& block) {
    const auto* const check = std::get_if<IR::Term::CheckBit>(&block.terminal);
    if (check == nullptr || block.instructions.empty()) {
        return;
    }
    Inst& last = block.instructions.back();
    if (last.GetOpcode() != Opcode::A64SetCheckBit || last.GetArg(0).IsImmediate()) {
        return;
    }
    Inst* const test = last.GetArg(0).GetInst();
    if (test->UseCount() != 1 || test->GetArg(0).IsImmediate()) {
        return;
    }
    const Value operand = test->GetArg(0);
    Value other = operand;
    Nx2FlagKind kind = Nx2FlagTest64;
    IR::Cond cond = IR::Cond::EQ;
    switch (test->GetOpcode()) {
    case Opcode::IsZero32:
        kind = Nx2FlagTest32;
        break;
    case Opcode::IsZero64:
        break;
    case Opcode::TestBit:
        other = Value{u64{1} << test->GetArg(1).GetU8()};
        cond = IR::Cond::NE;
        break;
    default:
        return;
    }
    const auto then_ = check->then_, else_ = check->else_;
    last.Invalidate();
    const auto it = block.AppendNewInst(Opcode::A64Nx2Compare, {operand, other});
    it->nx2_kind = kind;
    it->nx2_cond = static_cast<u8>(cond);
    block.ReplaceTerminal(IR::Term::If{cond, then_, else_});
    RemoveUnused(block);
}

/// 32-bit compares look at the low half of their registers: no need to cut the values first.
void SkipTruncations(IR::Block& block) {
    bool any = false;
    const auto whole = [&](Inst& inst, size_t index) {
        const Value arg = inst.GetArg(index);
        if (!arg.IsImmediate() && arg.GetInst()->GetOpcode() == Opcode::LeastSignificantWord &&
            !arg.GetInst()->GetArg(0).IsImmediate()) {
            inst.SetArg(index, arg.GetInst()->GetArg(0));
            any = true;
        }
    };
    const auto is_word = [](u8 kind) { return kind == Nx2FlagSub32 || kind == Nx2FlagTest32; };
    for (Inst& inst : block.instructions) {
        switch (inst.GetOpcode()) {
        case Opcode::A64Nx2Compare:
        case Opcode::A64Nx2Step:
            if (is_word(inst.nx2_kind)) {
                whole(inst, 0);
                whole(inst, 1);
            }
            break;
        case Opcode::A64Nx2Select32:
        case Opcode::A64Nx2Select64:
            if (is_word(inst.nx2_kind)) {
                whole(inst, 2);
                whole(inst, 3);
            }
            break;
        default:
            break;
        }
    }
    if (any) {
        RemoveUnused(block);
    }
}

/// Scalar floats: a value written to a vector register and read back in the same block is the value.
void ForwardScalars(IR::Block& block) {
    bool any = false;
    for (Inst& inst : block.instructions) {
        for (size_t i = 0; i < inst.NumArgs(); ++i) {
            if (Value arg = inst.GetArg(i); arg.IsIdentity()) {
                do {
                    arg = arg.GetInst()->GetArg(0);
                } while (arg.IsIdentity());
                inst.SetArg(i, arg);
            }
        }
        const auto op = inst.GetOpcode();
        if ((op != Opcode::VectorGetElement32 && op != Opcode::VectorGetElement64) ||
            inst.GetArg(0).IsImmediate() || inst.GetArg(1).GetU8() != 0) {
            continue;
        }
        const Inst* const quad = inst.GetArg(0).GetInst();
        if (quad->GetOpcode() != Opcode::ZeroExtendLongToQuad) {
            continue;
        }
        Value low = quad->GetArg(0);
        if (op == Opcode::VectorGetElement32) {
            if (low.IsImmediate()) {
                low = Value{static_cast<u32>(low.GetImmediateAsU64())};
            } else if (low.GetInst()->GetOpcode() == Opcode::ZeroExtendWordToLong) {
                low = low.GetInst()->GetArg(0);
            } else {
                continue;
            }
        }
        inst.ReplaceUsesWith(low);
        any = true;
    }
    if (any) {
        RemoveUnused(block);
    }
}

/// Whether argument `index` of `inst` (a 32 or 64-bit value) is taken in a vector register.
/// `store`: a plain store, which can take it from either kind.
[[nodiscard]] bool WantsXmm(const Inst& inst, size_t index, bool& store) {
    store = false;
    switch (inst.GetOpcode()) {
    case Opcode::FPAbs32:
    case Opcode::FPAbs64:
    case Opcode::FPNeg32:
    case Opcode::FPNeg64:
    case Opcode::FPAdd32:
    case Opcode::FPAdd64:
    case Opcode::FPSub32:
    case Opcode::FPSub64:
    case Opcode::FPMul32:
    case Opcode::FPMul64:
    case Opcode::FPMulX32:
    case Opcode::FPMulX64:
    case Opcode::FPDiv32:
    case Opcode::FPDiv64:
    case Opcode::FPSqrt32:
    case Opcode::FPSqrt64:
    case Opcode::FPMax32:
    case Opcode::FPMax64:
    case Opcode::FPMaxNumeric32:
    case Opcode::FPMaxNumeric64:
    case Opcode::FPMin32:
    case Opcode::FPMin64:
    case Opcode::FPMinNumeric32:
    case Opcode::FPMinNumeric64:
    case Opcode::FPMulAdd32:
    case Opcode::FPMulAdd64:
    case Opcode::FPMulSub32:
    case Opcode::FPMulSub64:
    case Opcode::FPCompare32:
    case Opcode::FPCompare64:
    case Opcode::FPRoundInt32:
    case Opcode::FPRoundInt64:
    case Opcode::FPSingleToDouble:
    case Opcode::FPDoubleToSingle:
    case Opcode::FPSingleToFixedS32:
    case Opcode::FPSingleToFixedS64:
    case Opcode::FPSingleToFixedU32:
    case Opcode::FPSingleToFixedU64:
    case Opcode::FPDoubleToFixedS32:
    case Opcode::FPDoubleToFixedS64:
    case Opcode::FPDoubleToFixedU32:
    case Opcode::FPDoubleToFixedU64:
    case Opcode::FPRecipEstimate32:
    case Opcode::FPRecipEstimate64:
    case Opcode::FPRecipStepFused32:
    case Opcode::FPRecipStepFused64:
    case Opcode::FPRSqrtEstimate32:
    case Opcode::FPRSqrtEstimate64:
    case Opcode::FPRSqrtStepFused32:
    case Opcode::FPRSqrtStepFused64:
    case Opcode::ZeroExtendLongToQuad:
    case Opcode::VectorBroadcast32:
    case Opcode::VectorBroadcast64:
    case Opcode::VectorBroadcastLower32:
        return true;
    case Opcode::ZeroExtendWordToLong:
        return inst.nx2_xmm;
    case Opcode::VectorSetElement32:
    case Opcode::VectorSetElement64:
        return index == 2;
    case Opcode::A64Nx2Select32:
    case Opcode::A64Nx2Select64:
        return index >= 2 ? inst.nx2_kind >= Nx2FlagFloat32 : inst.nx2_xmm;
    case Opcode::A64Nx2Compare:
    case Opcode::A64Nx2Step:
        return inst.nx2_kind >= Nx2FlagFloat32;
    case Opcode::A64WriteMemory32:
    case Opcode::A64WriteMemory64:
        store = index == 2;
        return store;
    default:
        return false;
    }
}

void MarkXmmValues(IR::Block& block) {
    // Backwards: every use of a value is seen before the instruction that makes it.
    boost::container::small_vector<std::pair<Inst*, u32>, 32> stores;
    for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
        Inst& inst = *it;
        const auto op = inst.GetOpcode();
        const u32 strict = inst.nx2_xmm_uses;
        switch (op) {
        case Opcode::VectorGetElement32:
        case Opcode::VectorGetElement64: {
            u32 stored = 0;
            for (const auto& [key, count] : stores) {
                stored += key == &inst ? count : 0;
            }
            inst.nx2_xmm = strict + stored > 0;
            break;
        }
        case Opcode::A64ReadMemory32:
        case Opcode::A64ReadMemory64:
        case Opcode::ZeroExtendWordToLong:
            inst.nx2_xmm = strict > 0 && strict == inst.UseCount();
            break;
        case Opcode::A64Nx2Select32:
        case Opcode::A64Nx2Select64: {
            const u8 kind = inst.nx2_kind;
            const bool wide = op == Opcode::A64Nx2Select64;
            inst.nx2_xmm = strict > 0 && strict == inst.UseCount() && kind >= Nx2FlagFloat32 &&
                           ((kind & 1) != 0) == wide;
            break;
        }
        default:
            break;
        }
        for (size_t i = 0; i < inst.NumArgs(); ++i) {
            const Value arg = inst.GetArg(i);
            if (arg.IsImmediate()) {
                continue;
            }
            bool store = false;
            if (!WantsXmm(inst, i, store)) {
                continue;
            }
            if (store) {
                stores.emplace_back(arg.GetInst(), 1u);
            } else {
                ++arg.GetInst()->nx2_xmm_uses;
            }
        }
    }
}

/// ldrsw, ldrsb, ldrsh: the load extends the sign itself. The extension that follows it becomes
/// another name of its register, so nothing may come between them.
void FoldSignedLoads(IR::Block& block) {
    for (auto it = block.instructions.begin(); it != block.instructions.end(); ++it) {
        Inst& load = *it;
        const auto op = load.GetOpcode();
        if ((op != Opcode::A64ReadMemory8 && op != Opcode::A64ReadMemory16 &&
             op != Opcode::A64ReadMemory32) ||
            load.UseCount() != 1) {
            continue;
        }
        auto next = it;
        ++next;
        if (next == block.instructions.end()) {
            break;
        }
        const auto extension = next->GetOpcode();
        const bool matches =
            (op == Opcode::A64ReadMemory8 && (extension == Opcode::SignExtendByteToWord ||
                                              extension == Opcode::SignExtendByteToLong)) ||
            (op == Opcode::A64ReadMemory16 && (extension == Opcode::SignExtendHalfToWord ||
                                               extension == Opcode::SignExtendHalfToLong)) ||
            (op == Opcode::A64ReadMemory32 && extension == Opcode::SignExtendWordToLong);
        if (!matches || next->GetArg(0).IsImmediate() || next->GetArg(0).GetInst() != &load) {
            continue;
        }
        const u8 bits = next->GetType() == IR::Type::U64 ? 64 : 32;
        load.nx2_sign = bits;
        next->nx2_sign = bits;
    }
}

/// add x0, x1, x2, lsl #n (n up to 3): one lea.
void FoldScaledAdds(IR::Block& block) {
    bool any = false;
    for (Inst& inst : block.instructions) {
        if (inst.GetOpcode() != Opcode::Add64 || !inst.GetArg(2).IsImmediate() ||
            inst.GetArg(2).GetU1() || inst.HasAssociatedPseudoOperation() ||
            inst.GetArg(0).IsImmediate() || inst.GetArg(1).IsImmediate()) {
            continue;
        }
        Inst* const shift = inst.GetArg(1).GetInst();
        if (shift->GetOpcode() != Opcode::LogicalShiftLeft64 || shift->UseCount() != 1 ||
            shift->GetArg(0).IsImmediate() || !shift->GetArg(1).IsImmediate()) {
            continue;
        }
        const u8 amount = shift->GetArg(1).GetU8();
        if (amount == 0 || amount > 3) {
            continue;
        }
        inst.SetArg(1, shift->GetArg(0));
        inst.nx2_shift = amount;
        any = true;
    }
    if (any) {
        RemoveUnused(block);
    }
}

/// bl, blr: X30 is written by what pushes the return address (A64EmitX64::PushReturn).
void FuseReturnAddress(IR::Block& block) {
    Inst* push = nullptr;
    for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
        Inst& inst = *it;
        if (inst.GetOpcode() == Opcode::PushRSB) {
            push = &inst;
        } else if (push != nullptr && inst.GetOpcode() == Opcode::A64SetX && inst.GetArg(0).GetA64RegRef() == A64::Reg::R30) {
            const Value value = inst.GetArg(1);
            const IR::LocationDescriptor target{push->GetArg(0).GetU64()};
            if (value.IsImmediate() && value.GetU64() == A64::LocationDescriptor{target}.PC()) {
                push->nx2_kind = 1;
                inst.Invalidate();
                block.instructions.erase(IR::Block::iterator{inst});
            }
            return;
        } else if (push != nullptr && (inst.GetOpcode() == Opcode::A64GetX || inst.GetOpcode() == Opcode::A64GetW) &&
                   inst.GetArg(0).GetA64RegRef() == A64::Reg::R30) {
            return;
        }
    }
}

/// Whether argument `index` of `inst`, a vector, matters above its lowest 64 bits. `result`: whether
/// the result of `inst` does.
[[nodiscard]] bool NeedsUpperHalf(const Inst& inst, size_t index, bool result) {
    switch (inst.GetOpcode()) {
    case Opcode::A64SetS:
    case Opcode::A64SetD:
    case Opcode::VectorZeroUpper:
    case Opcode::VectorInterleaveLower8:
    case Opcode::VectorInterleaveLower16:
    case Opcode::VectorInterleaveLower32:
    case Opcode::VectorInterleaveLower64:
        return false;
    case Opcode::VectorGetElement8:
        return inst.GetArg(1).GetU8() >= 8;
    case Opcode::VectorGetElement16:
        return inst.GetArg(1).GetU8() >= 4;
    case Opcode::VectorGetElement32:
    case Opcode::VectorBroadcastElement32:
    case Opcode::VectorBroadcastElementLower32:
        return inst.GetArg(1).GetU8() >= 2;
    case Opcode::VectorGetElement64:
        return inst.GetArg(1).GetU8() >= 1;
    case Opcode::FPVectorAdd32:
    case Opcode::FPVectorSub32:
    case Opcode::FPVectorMul32:
    case Opcode::FPVectorDiv32:
    case Opcode::FPVectorMulAdd32:
    case Opcode::FPVectorNeg32:
    case Opcode::FPVectorAbs32:
    case Opcode::VectorAnd:
    case Opcode::VectorAndNot:
    case Opcode::VectorOr:
    case Opcode::VectorEor:
    case Opcode::VectorNot:
    case Opcode::VectorAdd32:
    case Opcode::VectorSub32:
        return result;
    default:
        static_cast<void>(index);
        return true;
    }
}

/// fmul v0.2s, v1.2s, v2.2s: the lanes above are zero in the end, not at every step.
void SkipZeroUppers(IR::Block& block) {
    // With denormals flushed to zero, what is in the lanes nobody looks at costs nothing.
    if (!A64::LocationDescriptor{block.Location()}.FPCR().FZ()) {
        return;
    }
    boost::container::small_vector<const Inst*, 64> needed;
    bool any = false;
    for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
        Inst& inst = *it;
        const bool result = std::find(needed.begin(), needed.end(), &inst) != needed.end();
        for (size_t i = 0; i < inst.NumArgs(); ++i) {
            const Value arg = inst.GetArg(i);
            if (!arg.IsImmediate() && arg.GetType() == IR::Type::U128 && NeedsUpperHalf(inst, i, result)) {
                needed.push_back(arg.GetInst());
            }
        }
        if (inst.GetOpcode() == Opcode::VectorZeroUpper && !result && !inst.GetArg(0).IsImmediate()) {
            inst.ReplaceUsesWith(inst.GetArg(0));
            any = true;
        }
    }
    if (!any) {
        return;
    }
    for (Inst& inst : block.instructions) {
        for (size_t i = 0; i < inst.NumArgs(); ++i) {
            if (Value arg = inst.GetArg(i); arg.IsIdentity()) {
                do {
                    arg = arg.GetInst()->GetArg(0);
                } while (arg.IsIdentity());
                inst.SetArg(i, arg);
            }
        }
    }
    RemoveUnused(block);
}

} // Anonymous namespace

void Nx2LatePasses(IR::Block& block, const A64::UserConfig& conf) {
    if (conf.check_halt_on_memory_access || block.GetCondition() != IR::Cond::AL ||
        A64::LocationDescriptor{block.Location()}.SingleStepping()) {
        return;
    }
    // Cycle counting puts an instruction that changes the host flags before the terminal.
    if (!conf.enable_cycle_counting) {
        if (Nx2Has(Nx2FuseCompare)) {
            FuseCompares(block, conf);
        }
        if (Nx2Has(Nx2FuseCheckBit)) {
            FuseCheckBit(block);
        }
        SkipTruncations(block);
    }
    if (Nx2Has(Nx2FoldAddress) && conf.fastmem_pointer && conf.fastmem_address_space_bits == 64) {
        FoldAddresses(block);
    }
    if (Nx2Has(Nx2ScaledAdd) && Nx2Has(Nx2LeaCopies)) {
        FoldScaledAdds(block);
    }
    if (Nx2Has(Nx2SignedLoads)) {
        FoldSignedLoads(block);
    }
    if (Nx2Has(Nx2XmmScalars)) {
        ForwardScalars(block);
        SkipZeroUppers(block);
        MarkXmmValues(block);
    }
    FuseReturnAddress(block);
}

}  // namespace Dynarmic::Optimization
