// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <map>
#include <span>
#include <tuple>
#include <vector>

#include "common/common_types.h"
#include "shader_recompiler/shader_info.h"

namespace VideoCommon {

/// v308: all the texture handle programs of a stage (Shader::Info::handle_programs) as one list
/// of operations without a stack, in which equal subexpressions exist once. A stage's programs
/// mostly read the same material record: run one by one, each found its address again
/// (~900 instructions a handle, a fifth of a draw).
class HandleProgramGroup {
public:
    static constexpr size_t MAX_VALUES = 192;
    static constexpr size_t MAX_BASES = 16;

    /// Whether every program could be converted; otherwise run them with EvaluateTextureHandle.
    [[nodiscard]] bool Usable() const noexcept {
        return usable;
    }

    [[nodiscard]] size_t NumOps() const noexcept {
        return ops.size();
    }

    void Build(const Shader::Info& info) {
        ops.clear();
        results.clear();
        bases.clear();
        known.clear();
        usable = !info.handle_programs.empty();
        for (const std::vector<u32>& code : info.handle_programs) {
            if (!usable) {
                break;
            }
            results.push_back(Convert(code));
        }
        for (const StorageBase& base : bases) {
            if (base.binding >= info.storage_buffers_descriptors.size()) {
                usable = false;
                break;
            }
        }
        usable = usable && ops.size() <= MAX_VALUES && bases.size() <= MAX_BASES;
        for (StorageBase& base : bases) {
            if (!usable) {
                break;
            }
            const auto& descriptor = info.storage_buffers_descriptors[base.binding];
            base.cbuf_index = descriptor.cbuf_index;
            base.cbuf_offset = descriptor.cbuf_offset;
            base.indirect_offset = descriptor.indirect_offset;
        }
        known.clear();
        if (usable) {
            Compact();
        } else {
            ops.clear();
            results.clear();
            bases.clear();
        }
    }

    /// Writes each program's result to `out`, in the order of Info::handle_programs. The same words
    /// as EvaluateTextureHandle for each of them (see there for the two alignments).
    template <typename Memory, typename CbufAddress>
    void Evaluate(Memory& memory, CbufAddress&& cbuf_address, u64 storage_alignment,
                  u32* out) const {
        const GPUVAddr storage_mask{~(GPUVAddr{(std::max)(storage_alignment, u64{1})} - 1)};
        std::array<GPUVAddr, MAX_BASES> base_addresses;
        for (size_t i = 0; i < bases.size(); ++i) {
            const StorageBase& desc = bases[i];
            GPUVAddr base{};
            if (const GPUVAddr cbuf = cbuf_address(desc.cbuf_index); cbuf != 0) {
                base = memory.template Read<u64>(cbuf + desc.cbuf_offset);
                if (base != 0 && desc.indirect_offset != ~0U) {
                    base = memory.template Read<u64>(base + desc.indirect_offset);
                }
                base &= storage_mask;
            }
            base_addresses[i] = base;
        }
        // The constants are the first values, the operations compute the ones after them.
        std::array<u32, MAX_VALUES> values;
        const Op* const list = ops.data();
        const size_t count = ops.size();
        for (size_t i = 0; i < num_constants; ++i) {
            values[i] = constants[i];
        }
        for (size_t i = num_constants; i < count; ++i) {
            const Op& op = list[i];
            u32 value;
            switch (op.code) {
            case Shader::HandleOp::Cbuf:
            case Shader::HandleOp::CbufDynamic: {
                const GPUVAddr base = cbuf_address(op.index);
                const u32 offset =
                    op.code == Shader::HandleOp::Cbuf ? op.immediate : values[op.a];
                value = base != 0 ? memory.template Read<u32>(base + offset) : 0U;
                break;
            }
            case Shader::HandleOp::Storage: {
                const GPUVAddr base = base_addresses[op.index];
                value = base != 0 ? memory.template Read<u32>(base + values[op.a]) : 0U;
                break;
            }
            case Shader::HandleOp::Select:
                value = values[op.a] != 0 ? values[op.b] : values[op.c];
                break;
            default:
                value = Compute(op.code, values[op.a], values[op.b]);
                break;
            }
            values[i] = value;
        }
        for (size_t i = 0; i < results.size(); ++i) {
            out[i] = results[i] != NO_VALUE ? values[results[i]] : 0U;
        }
    }

private:
    static constexpr u16 NO_VALUE = 0xffff;

    struct Op {
        Shader::HandleOp code;
        u32 immediate{}; ///< Immediate's value, Cbuf's byte offset
        u16 index{};     ///< constant buffer index, or index in `bases`
        u16 a{};
        u16 b{};
        u16 c{};

        auto operator<=>(const Op&) const = default;
    };

    struct StorageBase {
        u32 binding{};
        u32 cbuf_index{};
        u32 cbuf_offset{};
        u32 indirect_offset{};
    };

    static u32 Compute(Shader::HandleOp op, u32 a, u32 b) {
        const s32 sa = static_cast<s32>(a), sb = static_cast<s32>(b);
        switch (op) {
        case Shader::HandleOp::Add: return a + b;
        case Shader::HandleOp::Sub: return a - b;
        case Shader::HandleOp::Mul: return a * b;
        case Shader::HandleOp::And: return a & b;
        case Shader::HandleOp::Or: return a | b;
        case Shader::HandleOp::Xor: return a ^ b;
        case Shader::HandleOp::Shl: return b >= 32 ? 0U : a << b;
        case Shader::HandleOp::Shr: return b >= 32 ? 0U : a >> b;
        case Shader::HandleOp::Sar: return static_cast<u32>(sa >> (b >= 32 ? 31 : b));
        case Shader::HandleOp::Neg: return 0U - a;
        case Shader::HandleOp::Not: return ~a;
        case Shader::HandleOp::UMin: return a < b ? a : b;
        case Shader::HandleOp::UMax: return a > b ? a : b;
        case Shader::HandleOp::SMin: return static_cast<u32>(sa < sb ? sa : sb);
        case Shader::HandleOp::SMax: return static_cast<u32>(sa > sb ? sa : sb);
        case Shader::HandleOp::SLt: return sa < sb;
        case Shader::HandleOp::SLe: return sa <= sb;
        case Shader::HandleOp::SGt: return sa > sb;
        case Shader::HandleOp::SGe: return sa >= sb;
        case Shader::HandleOp::ULt: return a < b;
        case Shader::HandleOp::ULe: return a <= b;
        case Shader::HandleOp::UGt: return a > b;
        case Shader::HandleOp::UGe: return a >= b;
        case Shader::HandleOp::Eq: return a == b;
        case Shader::HandleOp::Ne: return a != b;
        case Shader::HandleOp::LAnd: return a != 0 && b != 0;
        case Shader::HandleOp::LOr: return a != 0 || b != 0;
        case Shader::HandleOp::LXor: return (a != 0) != (b != 0);
        case Shader::HandleOp::LNot: return a == 0;
        default: return 0U;
        }
    }

    [[nodiscard]] static constexpr bool IsUnary(Shader::HandleOp op) {
        return op == Shader::HandleOp::Neg || op == Shader::HandleOp::Not ||
               op == Shader::HandleOp::LNot;
    }

    /// The value index of an operation, the existing one when there is an equal operation.
    [[nodiscard]] u16 Emit(Op op) {
        const auto constant = [&](u16 value) {
            return ops[value].code == Shader::HandleOp::Immediate;
        };
        const bool computed = op.code > Shader::HandleOp::Storage;
        if (computed && op.code != Shader::HandleOp::Select && constant(op.a) &&
            (IsUnary(op.code) || constant(op.b))) {
            op = Op{.code = Shader::HandleOp::Immediate,
                    .immediate = Compute(op.code, ops[op.a].immediate, ops[op.b].immediate)};
        } else if (op.code == Shader::HandleOp::Select && constant(op.a)) {
            return ops[op.a].immediate != 0 ? op.b : op.c;
        } else if (op.code == Shader::HandleOp::CbufDynamic && constant(op.a)) {
            op = Op{.code = Shader::HandleOp::Cbuf,
                    .immediate = ops[op.a].immediate,
                    .index = op.index};
        }
        const auto [it, is_new] = known.try_emplace(op, static_cast<u16>(ops.size()));
        if (is_new) {
            if (ops.size() >= MAX_VALUES) {
                usable = false;
                known.erase(it);
                return 0;
            }
            ops.push_back(op);
        }
        return it->second;
    }

    [[nodiscard]] u16 Immediate(u32 value) {
        return Emit(Op{.code = Shader::HandleOp::Immediate, .immediate = value});
    }

    /// Runs the stack machine of Shader::EvaluateHandleProgram on value indices.
    [[nodiscard]] u16 Convert(std::span<const u32> code) {
        using Shader::HandleOp;
        std::array<u16, 64> stack;
        std::array<u16, 256> slots;
        slots.fill(NO_VALUE);
        size_t size = 0;
        const auto pop = [&]() -> u16 { return size > 0 ? stack[--size] : Immediate(0); };
        const auto push = [&](u16 value) {
            if (size < stack.size()) {
                stack[size++] = value;
            }
        };
        for (size_t pc = 0; pc < code.size() && usable;) {
            const HandleOp op = static_cast<HandleOp>(code[pc++]);
            const auto operand = [&]() -> u32 { return pc < code.size() ? code[pc++] : 0; };
            switch (op) {
            case HandleOp::Immediate:
                push(Immediate(operand()));
                break;
            case HandleOp::Cbuf: {
                const u32 index = CbufIndex(operand());
                const u32 offset = operand();
                push(Emit(Op{.code = op, .immediate = offset, .index = static_cast<u16>(index)}));
                break;
            }
            case HandleOp::CbufDynamic: {
                const u32 index = CbufIndex(operand());
                const u16 offset = pop();
                push(Emit(Op{.code = op, .index = static_cast<u16>(index), .a = offset}));
                break;
            }
            case HandleOp::Storage: {
                const u32 binding = operand();
                const u16 offset = pop();
                push(Emit(Op{.code = op, .index = Base(binding), .a = offset}));
                break;
            }
            case HandleOp::Neg:
            case HandleOp::Not:
            case HandleOp::LNot: {
                const u16 a = pop();
                push(Emit(Op{.code = op, .a = a, .b = a}));
                break;
            }
            case HandleOp::Tee: {
                const u32 slot = operand();
                if (slot < slots.size() && size > 0) {
                    slots[slot] = stack[size - 1];
                }
                break;
            }
            case HandleOp::Load: {
                const u32 slot = operand();
                push(slot < slots.size() && slots[slot] != NO_VALUE ? slots[slot] : Immediate(0));
                break;
            }
            case HandleOp::Select: {
                const u16 false_value = pop();
                const u16 true_value = pop();
                const u16 condition = pop();
                push(Emit(Op{.code = op, .a = condition, .b = true_value, .c = false_value}));
                break;
            }
            default: {
                if (op > HandleOp::Load) {
                    return NO_VALUE; // malformed
                }
                const u16 b = pop();
                const u16 a = pop();
                push(Emit(Op{.code = op, .a = a, .b = b}));
                break;
            }
            }
        }
        return usable && size == 1 ? stack[0] : NO_VALUE;
    }

    [[nodiscard]] u32 CbufIndex(u32 index) {
        usable &= index < 0x10000;
        return index;
    }

    /// Drops the values nothing reads and puts the constants first.
    void Compact() {
        std::vector<bool> live(ops.size());
        for (const u16 result : results) {
            if (result != NO_VALUE) {
                live[result] = true;
            }
        }
        // Operands come before their users.
        for (size_t i = ops.size(); i-- > 0;) {
            const Op& op = ops[i];
            if (!live[i] || op.code == Shader::HandleOp::Immediate ||
                op.code == Shader::HandleOp::Cbuf) {
                continue;
            }
            live[op.a] = true;
            if (op.code != Shader::HandleOp::CbufDynamic && op.code != Shader::HandleOp::Storage) {
                live[op.b] = true;
                if (op.code == Shader::HandleOp::Select) {
                    live[op.c] = true;
                }
            }
        }
        std::vector<Op> ordered;
        std::vector<u16> position(ops.size());
        constants.clear();
        for (size_t i = 0; i < ops.size(); ++i) {
            if (live[i] && ops[i].code == Shader::HandleOp::Immediate) {
                position[i] = static_cast<u16>(ordered.size());
                ordered.push_back(ops[i]);
                constants.push_back(ops[i].immediate);
            }
        }
        num_constants = ordered.size();
        for (size_t i = 0; i < ops.size(); ++i) {
            if (live[i] && ops[i].code != Shader::HandleOp::Immediate) {
                Op op = ops[i];
                op.a = position[op.a];
                op.b = position[op.b];
                op.c = position[op.c];
                position[i] = static_cast<u16>(ordered.size());
                ordered.push_back(op);
            }
        }
        for (u16& result : results) {
            if (result != NO_VALUE) {
                result = position[result];
            }
        }
        ops = std::move(ordered);
    }

    [[nodiscard]] u16 Base(u32 binding) {
        for (size_t i = 0; i < bases.size(); ++i) {
            if (bases[i].binding == binding) {
                return static_cast<u16>(i);
            }
        }
        bases.push_back(StorageBase{.binding = binding});
        return static_cast<u16>(bases.size() - 1);
    }

    std::vector<Op> ops;
    std::vector<u32> constants;
    size_t num_constants{};
    std::vector<u16> results;
    std::vector<StorageBase> bases;
    std::map<Op, u16> known; ///< only while building
    bool usable{};
};

} // namespace VideoCommon
