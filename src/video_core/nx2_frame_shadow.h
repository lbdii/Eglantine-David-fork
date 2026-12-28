// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdlib>

#include "common/common_types.h"
#include "common/settings.h"

namespace Core {
extern std::atomic<u64> g_nx2_present_count; // core.h
}

namespace VideoCommon::Nx2FrameShadow {

// EDEN_NX2_FRAME_SHADOW: with the guest a frame ahead, its CPU rewrites storage buffers in place
// for frame N+1 while the GPU back thread still draws frame N, whose next upload of the page then
// takes frame N+1's bytes (Ocarina of Time: ~20 uploads a frame). At every present the pages this
// happened to are copied, and an upload for frame N takes the 64-byte units the CPU wrote after
// that present from the copy; they are uploaded again when the back starts on frame N+1.
//   1: on. 2: on, with statistics. 3: statistics only.
// Debug knob 4 inverts "use the copy" while the game runs.
//
// Only units with a trapped CPU write of a later frame are replaced: everything else on the page
// may have been written by the command stream or a download since the present. Small constant
// buffers are not covered: Ocarina of Time updates them in the command stream, draw by draw (a
// copy of the present's bytes there lost its texts).

// Off without the variable: on by itself for Ocarina of Time in v429-v430, whose light then stayed
// far too bright for minutes (Hyrule Field) and whose foliage went missing.

[[nodiscard]] inline int Mode() {
    static const int asked = [] {
        const char* value = std::getenv("EDEN_NX2_FRAME_SHADOW");
        return value != nullptr ? std::atoi(value) : 0;
    }();
    return asked;
}

/// Uploads take the frame's own bytes: the game may go on while the GPU threads still read it.
[[nodiscard]] inline bool Protects() {
    return Mode() == 1 || Mode() == 2;
}

constexpr u32 StampBits = 20; ///< 64 MiB of 64-byte units before two share an entry
constexpr u64 StampEpochMask = 0xffffff;
// Zeroed pages of the program, not allocated by a static constructor: that one read Mode() before
// the switches file was loaded, and the copy stayed off whatever the file said (v268 to v427).
alignas(64) inline u64 g_stamps[size_t{1} << StampBits]; ///< unit << 24 | epoch

/// A trapped guest CPU write (any thread).
inline void NoteGuestWrite(u64 addr, u64 size) {
    if (Mode() == 0 || size == 0) {
        return;
    }
    const u64 epoch =
        ::Core::g_nx2_present_count.load(std::memory_order_relaxed) & StampEpochMask;
    const u64 last = (addr + size - 1) >> 6;
    for (u64 unit = addr >> 6; unit <= last && unit - (addr >> 6) < 4096; ++unit) {
        const u64 value = (unit << 24) | epoch;
        const std::atomic_ref<u64> entry{g_stamps[unit & ((u64{1} << StampBits) - 1)]};
        if (entry.load(std::memory_order_relaxed) != value) {
            entry.store(value, std::memory_order_relaxed);
        }
    }
}

/// Copies the known pages: the guest is about to be told that frame `epoch` was presented.
/// `pointer(page_address)` gives the page's host bytes, or null.
void OnPresent(u64 epoch, const u8* (*pointer)(void* user, u64 page_address), void* user);

/// Back thread: the lists that follow were submitted in `epoch`. `reapply(address, size, bytes)`
/// is called for what the uploads of the frame before left out.
void OnListEpoch(u64 epoch,
                 void (*reapply)(void* user, u64 address, u64 size, const u8* bytes), void* user);

/// Back thread: `dst` holds the live bytes of [addr, addr + size), just read for an upload.
void PatchUploadSlow(u64 addr, u8* dst, u64 size);

inline void PatchUpload(u64 addr, u8* dst, u64 size) {
    if (Mode() != 0) {
        PatchUploadSlow(addr, dst, size);
    }
}

} // namespace VideoCommon::Nx2FrameShadow
