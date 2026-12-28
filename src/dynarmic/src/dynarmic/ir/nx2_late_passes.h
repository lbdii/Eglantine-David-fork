// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/basic_block.h"

namespace Dynarmic::Optimization {

/// What a fused compare (A64Nx2Compare, A64Nx2Select) takes the flags from. The low bit says 64
/// bits (integers) or double (floats).
enum Nx2FlagKind : u8 {
    Nx2FlagSub32 = 0, ///< a - b
    Nx2FlagSub64 = 1,
    Nx2FlagTest32 = 2, ///< a & b, C = V = 0
    Nx2FlagTest64 = 3,
    Nx2FlagFloat32 = 4, ///< FCMP a, b
    Nx2FlagFloat64 = 5,
    Nx2FlagFloatE32 = 6, ///< FCMPE a, b
    Nx2FlagFloatE64 = 7,
};

/// x64 only, last: folds address offsets into the memory accesses, and joins compares with the
/// branches and selects that use them (interface/nx2_jit_options.h).
void Nx2LatePasses(IR::Block& block, const A64::UserConfig& conf);

}  // namespace Dynarmic::Optimization
