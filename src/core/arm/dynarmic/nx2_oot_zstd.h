// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <span>

#include "common/common_types.h"

namespace Core::Memory {
class Memory;
}
namespace Dynarmic::A64 {
class Jit;
}

// Ocarina of Time (0400486024DEC000): its files are zstd frames, decoded on one emulated core block by
// block (a third of the time the other cores wait while the game loads). The entry of its
// ZSTD_decompressBlock_internal becomes an SVC and the block is decoded natively by the same version's
// code on a copy of the game's own decoder state, so any block can go either way.
// EDEN_NX2_OOT_ZSTD: 0 off, 1 on (default), 2 the game decodes too and the results are compared.
namespace Core::Nx2OotZstd {

constexpr u32 BlockSvc = 0x7e07;
constexpr u32 CheckSvc = 0x7e08;

void Patch(std::span<u8> main_text);
void Call(u32 svc, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory);

} // namespace Core::Nx2OotZstd
