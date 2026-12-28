// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace Common::Nx2Heap {

/// v430: the program's operator new takes its memory from mimalloc, whose first 256 MiB are in
/// pages of 2 MiB where Windows allows them (nx2_large_pages.h). The caches of the emulated GPU are
/// tens of thousands of small objects over 38,000 pages of 4 KiB in a scene of Ocarina of Time.
/// To be called once the switches are loaded; memory from before then stays with the C runtime,
/// and each delete finds out whose it is. EDEN_NX2_HEAP=0: never.
void Start();

} // namespace Common::Nx2Heap
