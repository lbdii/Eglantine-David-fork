// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "dynarmic/interface/nx2_jit_options.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/value.h"

namespace Dynarmic::Backend::X64 {

/// Eglantine v304: whether the emitter of `value` leaves everything above its lowest `bits` bits
/// zero in the general register that holds it (32-bit instructions clear the upper half, and so do
/// the 32-bit moves that spill, reload or copy the value).
[[nodiscard]] inline bool Nx2KnownZeroAbove(const IR::Value& value, int bits) {
    if (!Nx2Has(Nx2ZeroExtend) || value.IsImmediate()) {
        return false;
    }
    switch (value.GetInst()->GetOpcode()) {
    case IR::Opcode::A64ReadMemory8:
    case IR::Opcode::LeastSignificantByte:
    case IR::Opcode::IsZero32:
    case IR::Opcode::IsZero64:
    case IR::Opcode::MostSignificantBit:
        return true; // movzx, shr 31
    case IR::Opcode::A64ReadMemory16:
    case IR::Opcode::LeastSignificantHalf:
        return bits >= 16;
    case IR::Opcode::ZeroExtendByteToWord:
    case IR::Opcode::ZeroExtendHalfToWord:
    case IR::Opcode::A64GetW:
    case IR::Opcode::A64ReadMemory32:
    case IR::Opcode::VectorGetElement32:
    case IR::Opcode::LeastSignificantWord:
    case IR::Opcode::Add32:
    case IR::Opcode::Sub32:
    case IR::Opcode::Mul32:
    case IR::Opcode::And32:
    case IR::Opcode::AndNot32:
    case IR::Opcode::Eor32:
    case IR::Opcode::Or32:
    case IR::Opcode::Not32:
    case IR::Opcode::SignExtendByteToWord:
    case IR::Opcode::SignExtendHalfToWord:
    case IR::Opcode::ByteReverseWord:
    case IR::Opcode::CountLeadingZeros32:
    case IR::Opcode::ConditionalSelect32:
    case IR::Opcode::A64Nx2Select32:
        return bits >= 32;
    default:
        return false;
    }
}

/// Eglantine v304: whether the vector register that holds `value` is zero above its lowest `bits`
/// bits (32 or 64). Also right for a value made in a general register: it gets to a vector register
/// by movd or movq, which clear the rest.
[[nodiscard]] inline bool Nx2XmmZeroAbove(const IR::Value& value, int bits) {
    if (!Nx2Has(Nx2XmmScalars)) {
        return false;
    }
    if (value.IsImmediate()) {
        return bits >= 64 || value.GetImmediateAsU64() <= 0xFFFFFFFFu;
    }
    const IR::Inst* const inst = value.GetInst();
    switch (inst->GetOpcode()) {
    case IR::Opcode::A64ReadMemory32:
    case IR::Opcode::A64GetS:
    case IR::Opcode::ZeroExtendWordToLong:
        return true;
    case IR::Opcode::A64ReadMemory64:
    case IR::Opcode::A64GetD:
        return bits >= 64;
    case IR::Opcode::ZeroExtendLongToQuad:
    case IR::Opcode::VectorZeroUpper:
        return bits >= 64 || Nx2XmmZeroAbove(inst->GetArg(0), bits);
    case IR::Opcode::FPAdd32:
    case IR::Opcode::FPAdd64:
    case IR::Opcode::FPSub32:
    case IR::Opcode::FPSub64:
    case IR::Opcode::FPMul32:
    case IR::Opcode::FPMul64:
    case IR::Opcode::FPDiv32:
    case IR::Opcode::FPDiv64:
    case IR::Opcode::FPMulAdd32:
    case IR::Opcode::FPMulAdd64:
    case IR::Opcode::FPMulSub32:
    case IR::Opcode::FPMulSub64:
        return inst->nx2_upper_first && Nx2XmmZeroAbove(inst->GetArg(0), bits);
    case IR::Opcode::VectorGetElement32:
        return inst->GetArg(1).GetU8() != 0 || !inst->nx2_xmm || Nx2XmmZeroAbove(inst->GetArg(0), bits);
    case IR::Opcode::VectorGetElement64:
        return (bits >= 64 && (inst->GetArg(1).GetU8() != 0 || !inst->nx2_xmm)) ||
               (inst->GetArg(1).GetU8() == 0 && Nx2XmmZeroAbove(inst->GetArg(0), bits));
    default:
        return false;
    }
}

} // namespace Dynarmic::Backend::X64
