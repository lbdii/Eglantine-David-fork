// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon::ShaderWarm {

/// Unpacks an Oodle block of `size` bytes once unpacked. Empty when it isn't one.
std::vector<u8> OodleDecompress(std::span<const u8> packed, size_t size);

} // namespace VideoCommon::ShaderWarm
