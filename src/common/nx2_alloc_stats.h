// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
namespace Common::Nx2Alloc {
/// EDEN_NX2_ALLOC_STATS=1 (diagnostic): counts heap allocations made on the calling thread by
/// caller address and logs the top callers every 10 s.
void TrackThisThread(const char* name);
}
