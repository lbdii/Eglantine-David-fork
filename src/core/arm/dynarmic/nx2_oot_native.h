// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <optional>
#include <span>

#include "common/common_types.h"

namespace Core::Memory {
class Memory;
}
namespace Dynarmic::A64 {
class Jit;
}

// Ocarina of Time (0400486024DEC000), native replacements of three inner loops of one of its jobs.
//
// Each time an actor's or an object's resource arrives, one job walks the names in it and looks each
// up in a sorted table of names, twice (lower and upper bound, a generic query engine comparing byte
// by byte), then in the list of the names already queued. The job took 15-50 ms on one emulated core
// with every other core and the GPU waiting for it: 14 of the 20 frames over 35 ms on a two minute
// walk around the market's fountain.
//
// The first instruction of each loop becomes an SVC the kernel does not know, answered inside the
// JIT callback: it does the search and leaves the registers as the guest's loop would at its end.
// Whatever it does not recognize runs the guest's own loop. EDEN_NX2_OOT_NATIVE: 0 off, 1 on
// (default), 2 the guest's loops run and every result is compared with the native one.
namespace Core::Nx2OotNative {

constexpr u32 FirstSvc = 0x7e01;
constexpr u32 LastSvc = 0x7e2f; // but 0x7e07 and 0x7e08, Nx2OotZstd's

// 0x7e10-0x7e12 are apart (EDEN_NX2_OOT_EXPOSURE, default 1): the game's auto exposure reads three
// averages the GPU measured (as the first vec4 of tables of 256) and sets each to zero once read,
// for the GPU to add the next one up. With a frame's measurement not there yet, as after a stutter,
// it read its own zero for a scene luminance and kept it in a mean over about 15 frames: the whole
// image flashed white. The last measurement is used again instead.
/// Puts the SVCs in the game's main module, where its code has the known shape (any version).
void Patch(std::span<u8> main_text);

/// The same for the frame loop's fixed step: the measured one is used (see nx2_oot_time.h). False
/// when this version's code is not recognized.
bool PatchResolution(std::span<u8> main_text);
bool PatchFrameStep(std::span<u8> main_text);

/// The guest ran one of them; its PC is already past it.
void Call(u32 svc, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory, std::size_t core);

} // namespace Core::Nx2OotNative
