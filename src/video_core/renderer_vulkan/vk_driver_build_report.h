// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>

#include "common/common_types.h"

namespace Vulkan::DriverBuildReport {

enum class Kind { Graphics, Compute };

/// Records one vkCreate*Pipelines call. Every 10 s with builds, logs how many there were and how
/// many took over 10 ms: a driver that finds the pipeline in its cache builds it in about 1 ms, one
/// that compiles it takes tens of ms (NVIDIA: 0.6-1.5 ms against ~48 ms), so tester logs show
/// whether the driver's own cache works on their system. Thread safe.
void Record(Kind kind, std::chrono::steady_clock::duration time);

/// Builds recorded on this thread while it lives are the shader precache's: they are counted
/// apart, so the game's own builds show whether the driver's cache served them.
class PrecacheScope {
public:
    PrecacheScope();
    ~PrecacheScope();
    PrecacheScope(const PrecacheScope&) = delete;
    PrecacheScope& operator=(const PrecacheScope&) = delete;
};

/// True on a thread inside a PrecacheScope.
[[nodiscard]] bool OnPrecacheThread();

/// The probe of what the driver's cache shares between pipelines (PipelineCache::ProbeDriverCache):
/// how this thread builds, and what its last build was.
struct Probe {
    u32 salt{};     ///< Not 0: an unused constant that makes the modules new to the driver
    bool capture{}; ///< Through the binary store, as the game's own builds
    bool library{}; ///< Compiled as library parts, then linked
    u32 build{};    ///< Counts the builds: parts of earlier ones aren't taken from our memory
    bool save_parts{}; ///< Built the way the precache does
    bool runtime{}; ///< Built the way the game's pipelines are
    u64 fragment_key{}, vertex_key{}; ///< Out: the driver's keys of the saved shader parts
    u64 key{};      ///< Out: the driver's key of the pipeline, with `capture`
    double ms{};    ///< Out: time in the driver
};
Probe& CurrentProbe();

/// Logs the builds since the last summary (the pipelines built at boot) and starts over.
void LogSummary(const char* when);

} // namespace Vulkan::DriverBuildReport
