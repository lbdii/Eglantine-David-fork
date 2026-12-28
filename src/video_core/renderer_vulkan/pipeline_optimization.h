// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdlib>
#include "common/settings.h"

#include <algorithm>
#include <array>

#include "common/common_types.h"
#include "common/env_gate.h"
#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

inline bool BuildsUnoptimized(VkDriverId driver_id, u64 shader_hash) {
    // The Legend of Zelda: Ocarina of Time (0400486024DEC000), driver 2.0.353 on an RX 6600 XT
    static constexpr std::array<u64, 2> amd_proprietary{
        0xeff3ccbe1438679dULL, // compute shader built as the AV1 intro starts: 6 min (#200)
        0xf9ea14a22394f5b1ULL, // compute shader built as the AV1 intro starts: 18 min (#200)
    };
    static const bool enabled{Common::EnvGate("EGLANTINE_AMD_UNOPT_COMPUTE")};
    return enabled && driver_id == VK_DRIVER_ID_AMD_PROPRIETARY &&
           std::ranges::find(amd_proprietary, shader_hash) != amd_proprietary.end();
}

/// EDEN_NX2_UNOPT (Ocarina of Time on AMD's proprietary driver): 1 = every compute pipeline,
/// 2 = every compute and graphics pipeline built with VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT.
/// AMD's compiler took 8 to 30 s on some of OoT's shaders in play (a freeze when one was needed);
/// the GPU has room to spare (the GPU back thread is the limit).
inline bool BuildsAllUnoptimized(VkDriverId driver_id, bool graphics) {
    if (driver_id != VK_DRIVER_ID_AMD_PROPRIETARY ||
        Settings::GetCurrentProgramID() != 0x0400486024DEC000ULL) {
        return false;
    }
    static const int mode = [] {
        const char* value = std::getenv("EDEN_NX2_UNOPT");
        return value != nullptr ? std::atoi(value) : 0;
    }();
    return graphics ? mode >= 2 : mode >= 1;
}

} // namespace Vulkan
