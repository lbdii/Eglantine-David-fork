// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>

#include "shader_recompiler/frontend/ampere/control_flow.h"
#include "shader_recompiler/frontend/ampere/instruction.h"
#include "shader_recompiler/frontend/ampere/program_capture.h"
#include "video_core/shader_environment.h"
#include "video_core/shader_warm/warm_records.h"

namespace VideoCommon::ShaderWarm {
namespace {

/// The shader header a compute environment holds in front of its code (all zero).
constexpr size_t ComputeHeaderWords = 10;
constexpr size_t EnvHeaderSize = 6 * 8 + 7 * 4;
constexpr u32 ComputeStage = 5;

template <typename T>
void Put(std::vector<u8>& out, T value) {
    const size_t at = out.size();
    out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &value, sizeof(T));
}

void PutBytes(std::vector<u8>& out, std::span<const u8> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

template <typename T>
T Get(std::span<const u8> data, size_t offset) {
    T value;
    std::memcpy(&value, data.data() + offset, sizeof(T));
    return value;
}

/// The GenericEnvironment::Serialize header: six u64 counts and seven u32 fields.
void PutEnvHeader(std::vector<u8>& out, u64 code_size, u64 cbuf_count, u32 local_memory,
                  u32 texture_bound, u32 start_address, u32 stage, u32 lowest = 0) {
    Put<u64>(out, code_size);
    Put<u64>(out, 0); // texture types
    Put<u64>(out, 0); // texture pixel formats
    Put<u64>(out, cbuf_count);
    Put<u64>(out, 0); // storage pointer types
    Put<u64>(out, 0); // cbuf replacements
    Put<u32>(out, local_memory);
    Put<u32>(out, texture_bound);
    Put<u32>(out, start_address);
    Put<u32>(out, lowest);                                   // read lowest
    Put<u32>(out, static_cast<u32>(lowest + code_size - 8)); // read highest
    Put<u32>(out, 1);                                  // viewport transform state
    Put<u32>(out, stage);
}

} // Anonymous namespace

namespace {
constexpr size_t NativeHeaderSize = 128;

std::optional<std::string> LowerWithHeader(std::span<const u64> header,
                                           std::span<const u8> program,
                                           const Shader::Ampere::LoweringOptions& options,
                                           LoweredCode& out) {
    using Shader::Ampere::Instruction;
    if (program.empty() || program.size() % sizeof(Instruction) ||
        program.size() / sizeof(Instruction) > 65536) {
        return "Native input must contain 1..65536 complete 16-byte instructions";
    }
    std::vector<Instruction> native(program.size() / sizeof(Instruction));
    std::memcpy(native.data(), program.data(), native.size() * sizeof(Instruction));
    Shader::Ampere::ProgramCaptureState capture;
    bool complete = false;
    for (u32 index = 0; index < native.size(); ++index) {
        const auto result = capture.Observe(native[index], index);
        if (result == Shader::Ampere::ProgramCaptureState::Result::InvalidTarget &&
            capture.FallbackEnd() != 0) {
            // As LowerNativeCode: the program ended at its closing self-branch.
            native.resize(capture.FallbackEnd());
            complete = true;
            break;
        }
        if (result == Shader::Ampere::ProgramCaptureState::Result::InvalidTarget) {
            return "Native allocation has an out-of-range branch target";
        }
        if (result == Shader::Ampere::ProgramCaptureState::Result::Complete) {
            native.resize(index + 1);
            complete = true;
            break;
        }
    }
    // A runtime capture LowerNativeCode cut at the closing self-branch ends there without a
    // Complete result.
    if (!complete && capture.FallbackEnd() == native.size()) {
        complete = true;
    }
    if (!complete) {
        return "Native allocation lacks a complete runtime capture";
    }
    // As GenericEnvironment::LowerNativeCode for a compute dispatch, without the tensor forms.
    auto analysis = Shader::Ampere::AnalyzeProgram(native, options);
    if (!analysis) {
        return std::string(analysis.error);
    }
    if (analysis.instruction_count < native.size()) {
        native.resize(analysis.instruction_count);
    }
    if (Shader::Ampere::UsesNativeCodeAddress(native)) {
        return "Native shader reads its runtime GPU address";
    }
    const std::vector<u64> words =
        Shader::Ampere::PackNativeAmpereCode(header, native, options, analysis.uses_async_copy);
    out.code.resize(words.size() * sizeof(u64));
    std::memcpy(out.code.data(), words.data(), out.code.size());
    out.texture_buffer = analysis.required_texture_buffer;
    return std::nullopt;
}
} // Anonymous namespace

std::optional<std::string> LowerProgram(std::span<const u8> program, LoweredCode& out) {
    constexpr std::array<u64, ComputeHeaderWords> header{};
    return LowerWithHeader(header, program, {}, out);
}

std::optional<std::string> LowerGraphicsProgram(std::span<const u8> program, bool task_or_mesh,
                                                LoweredCode& out) {
    using Shader::Ampere::TessellationStage;
    if (program.size() <= NativeHeaderSize) {
        return "Native graphics program without code";
    }
    std::array<u64, ComputeHeaderWords> header;
    std::memcpy(header.data(), program.data(), sizeof(header));
    // A mesh program behind a task program carries the header of an evaluation program.
    const u32 type = task_or_mesh ? 0 : static_cast<u32>(header[0] >> 10) & 15;
    const Shader::Ampere::LoweringOptions options{
        .geometry = type == 4,
        .tessellation_stage = type == 2   ? TessellationStage::Control
                              : type == 3 ? TessellationStage::Evaluation
                                          : TessellationStage::None,
    };
    return LowerWithHeader(header, program.subspan(NativeHeaderSize), options, out);
}

u64 StageHash(std::span<const u8> code) {
    std::vector<u64> words(code.size() / sizeof(u64));
    std::memcpy(words.data(), code.data(), words.size() * sizeof(u64));
    return NativeShaderHash(words);
}

std::optional<ComputeControl> ReadComputeControl(std::span<const u8> control) {
    if (control.size() < 108) {
        return std::nullopt;
    }
    ComputeControl result;
    for (size_t i = 0; i < 3; ++i) {
        result.workgroup[i] = Get<u32>(control, 88 + i * 4);
    }
    result.shared_memory =
        static_cast<u32>((u64{Get<u32>(control, 100)} + 255) / 256 * 256);
    result.local_memory = Get<u32>(control, 104);
    return result;
}

std::vector<u8> CompilerConstants(std::span<const u8> payload, std::span<const u8> control) {
    constexpr size_t SizeOffset = 0x3c;
    constexpr size_t PlaceOffset = 0x40;
    constexpr size_t MaxSize = 0x10000; // of a constant buffer
    if (control.size() < PlaceOffset + 4) {
        return {};
    }
    const size_t size = Get<u32>(control, SizeOffset);
    const size_t place = Get<u32>(control, PlaceOffset);
    if (size == 0 || size > MaxSize || place > payload.size() || size > payload.size() - place) {
        return {};
    }
    const auto bytes = payload.subspan(place, size / 4 * 4);
    return {bytes.begin(), bytes.end()};
}

namespace {
/// Recorded constant buffer reads: every word of bank 1.
void PutConstants(std::vector<u8>& out, std::span<const u8> constants) {
    for (u32 offset = 0; offset + 4 <= constants.size(); offset += 4) {
        Put<u64>(out, (u64{1} << 32) | offset);
        Put<u32>(out, Get<u32>(constants, offset));
    }
}
} // Anonymous namespace

std::vector<u8> ComputeEntry(const LoweredCode& lowered, const ComputeControl& control,
                             ComputeKey& key) {
    std::vector<u8> out;
    out.reserve(4 + EnvHeaderSize + lowered.code.size() + 16 + key.size());
    Put<u32>(out, 1);
    // Like InitializeNativeCode: the program's own bank when it names one.
    const u32 texture_bound = lowered.texture_buffer != ~0U ? lowered.texture_buffer : 0;
    PutEnvHeader(out, lowered.code.size(), lowered.constants.size() / 4, control.local_memory, texture_bound, 80,
                 ComputeStage);
    PutBytes(out, lowered.code);
    PutConstants(out, lowered.constants);
    for (const u32 size : control.workgroup) {
        Put<u32>(out, size);
    }
    Put<u32>(out, control.shared_memory);
    std::vector<u8> key_bytes;
    Put<u64>(key_bytes, StageHash(lowered.code));
    Put<u32>(key_bytes, control.shared_memory);
    for (const u32 size : control.workgroup) {
        Put<u32>(key_bytes, size);
    }
    std::memcpy(key.data(), key_bytes.data(), key.size());
    PutBytes(out, key_bytes);
    return out;
}

std::vector<u8> GraphicsEnvironmentRecord(std::span<const u8> code, u32 stage,
                                          std::span<const u8> constants,
                                          std::span<const u32> mesh, bool maxwell) {
    constexpr u32 FragmentStage = 4;
    constexpr u32 GeometryStage = 3;
    // The shader program header: its low and high local memory sizes are the low 24 bits of words
    // 1 and 2, the call stack's those of word 3.
    const u32 local_memory = (Get<u32>(code, 4) & 0xffffff) + (Get<u32>(code, 8) & 0xffffff) +
                             (Get<u32>(code, 12) & 0xffffff);
    std::vector<u8> out;
    out.reserve(EnvHeaderSize + code.size() + 112);
    if (maxwell) {
        // The code itself, not laid out again: its address counts, as every fourth word, at a
        // multiple of 32 bytes, schedules the others. NVN keeps texture handles in buffer 2.
        constexpr u32 Start = 0x30;
        PutEnvHeader(out, code.size(), constants.size() / 4, local_memory, 2, Start, stage, Start);
    } else {
        PutEnvHeader(out, code.size(), constants.size() / 4, local_memory,
                     stage == FragmentStage ? 2 : 0, 0, stage);
    }
    PutBytes(out, code);
    PutConstants(out, constants);
    PutBytes(out, code.first(ComputeHeaderWords * sizeof(u64)));
    if (stage == GeometryStage) {
        out.insert(out.end(), 32, u8{0}); // passthrough mask
    }
    for (const u32 word : mesh) {
        Put<u32>(out, word);
    }
    return out;
}

} // namespace VideoCommon::ShaderWarm
