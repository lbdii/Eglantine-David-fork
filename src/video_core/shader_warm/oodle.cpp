// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include <intrin.h>
#endif
#include <immintrin.h>

#include "video_core/shader_warm/oodle.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
namespace {
namespace Ooz {
#include "video_core/shader_warm/ooz.inc"
} // namespace Ooz
} // Anonymous namespace
#pragma clang diagnostic pop

namespace VideoCommon::ShaderWarm {

std::vector<u8> OodleDecompress(std::span<const u8> packed, size_t size) {
    // It reads and writes somewhat past the ends.
    constexpr size_t Slack = 64;
    std::vector<u8> source(packed.size() + Slack);
    std::memcpy(source.data(), packed.data(), packed.size());
    std::vector<u8> result(size + Slack);
    if (Ooz::Kraken_Decompress(source.data(), packed.size(), result.data(), size) !=
        static_cast<int>(size)) {
        return {};
    }
    result.resize(size);
    return result;
}

} // namespace VideoCommon::ShaderWarm
