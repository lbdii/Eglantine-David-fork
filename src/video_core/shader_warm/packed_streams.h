// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <span>
#include <stop_token>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon::ShaderWarm {

/// Unpacks what is packed anywhere inside `data`, whatever the archive around it: Zstandard frames
/// (Super Smash Bros. Ultimate's data.arc, Xenoblade's "xbc1"), zlib streams (Luigi's Mansion 3),
/// LZ4 frames and Unity bundles. Only what begins before `starts` is taken: a file too large to be
/// held is read in parts that overlap. Nothing that was unpacked is unpacked again here.
void ForEachPackedStream(std::span<const u8> data, size_t starts, std::stop_token stop,
                         const std::function<void(std::span<const u8>)>& on_unpacked);

/// Unpacks the programs of Unity's Shader objects for the Switch in a serialized file. They are
/// found by the shape of the object's tables, which the file's version doesn't change much, and
/// kept only if they unpack to the exact size noted.
void ForEachUnityProgram(std::span<const u8> data, std::stop_token stop,
                         const std::function<void(std::span<const u8>)>& on_unpacked);

} // namespace VideoCommon::ShaderWarm
