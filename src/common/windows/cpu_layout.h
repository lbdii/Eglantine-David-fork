// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

namespace Common::Windows {

void StartNx2CpuLayout();

/// Suspends thread `thread_id`, walks up to 24 frames and logs their offsets in the executable
/// (and the module of the innermost frame when it is outside). For hitch diagnostics.
void LogThreadStack(unsigned long thread_id, const char* why);
/// The calling thread's return addresses as offsets into the executable (" 1a2b 3c4d ...").
std::string CaptureOwnStack();

/// LogThreadStack for the GPU, fencing, Vulkan worker, FS and emulated core threads.
void LogOtherThreadStacks(const char* why);
/// Samples the named thread for `seconds` (1-30) and logs one report (offsets for the link map).
void SampleThreadFor(const std::string& name, int seconds);

} // namespace Common::Windows
