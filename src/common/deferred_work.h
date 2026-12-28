// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <functional>
#include <vector>

#include "common/common_types.h"

namespace Common::DeferredWork {

/// Work the caller needs done only when the host GPU gets its commands: filling the staging
/// memory of new textures. A few threads do it while the caller records the next draws; the
/// thread that submits to the host GPU calls Wait first.
/// EDEN_NX2_DEFER_UPLOADS=0: done at once by the caller, as Ocarina of Time does unless it is 1.
[[nodiscard]] bool Enabled();
void Queue(std::function<void()> task);
/// Memory to copy; `data` is null for zeros.
struct Piece {
    const u8* data;
    size_t size;
};
/// Copies the pieces one after the other to `to`.
void Gather(const std::vector<Piece>& pieces, u8* to);
/// Queues that, in slices for several threads to take part. Each calls `before` first.
void QueueGather(const std::vector<Piece>& pieces, u8* to, std::function<void()> before = {});

/// Copies wait for a thread now: an area arrives.
[[nodiscard]] bool Loaded();
/// Returns once everything queued before is done; takes part in it meanwhile.
void Wait();

/// Whether an area is being uploaded: something was queued in the last 100 ms.
[[nodiscard]] bool Active();

} // namespace Common::DeferredWork
