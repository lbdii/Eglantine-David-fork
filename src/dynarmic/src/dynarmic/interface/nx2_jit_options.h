// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <cstdlib>

namespace Dynarmic {

/// Denser x64 code for A64 guests (Eglantine v304). Ocarina of Time runs ~150,000 different blocks
/// per emulated core in one scene, at ~265 bytes of host code each: the cores spend their time
/// fetching code. Each option can be turned off with EDEN_JIT_OPT=<mask> (hexadecimal or decimal).
enum Nx2JitOption : std::uint32_t {
    Nx2FoldAddress = 1u << 0,    ///< base+offset accesses in one instruction (no lea + copy)
    Nx2ZeroExtend = 1u << 1,     ///< no second zero extension of values already extended
    Nx2FuseCheckBit = 1u << 2,   ///< cbz/cbnz/tbz/tbnz as test + conditional jump
    Nx2FuseCompare = 1u << 3,    ///< cmp + b.cond/csel as cmp + jcc/cmov
    Nx2DeadFlags = 1u << 4,      ///< the guest flags aren't stored when nothing can read them
    Nx2DeadFlagsAbi = 1u << 5,   ///< ... nor across calls and returns (AAPCS64: not preserved)
    Nx2CompactLinks = 1u << 6,   ///< block links without padding, unlinked exits in cold code
    Nx2ColdCode = 1u << 7,       ///< fault paths away from the code that runs
    Nx2FastReturn = 1u << 8,     ///< shorter call/return prediction, one indirect jump per return
    Nx2LeaCopies = 1u << 9,      ///< three-operand adds instead of copy + add
    Nx2XmmScalars = 1u << 10,    ///< scalar floats stay in vector registers
    Nx2SignedLoads = 1u << 11,   ///< ldrsw and the like in one instruction
    Nx2ScaledAdd = 1u << 12,     ///< a + (b << n) in one lea
};

inline std::uint32_t g_nx2_jit_options = [] {
    const char* value = std::getenv("EDEN_JIT_OPT");
    return value != nullptr ? static_cast<std::uint32_t>(std::strtoul(value, nullptr, 0))
                            : 0xffffffffu;
}();

[[nodiscard]] inline bool Nx2Has(Nx2JitOption option) noexcept {
    return (g_nx2_jit_options & option) != 0;
}

} // namespace Dynarmic
