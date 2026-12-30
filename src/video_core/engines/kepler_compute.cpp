// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <bit>
#include <bitset>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include "video_core/nx2_reduction_counters.h"
#include "common/nx2_try.h"
#include "common/scope_exit.h"
#include <unordered_set>
#include "video_core/fast_assert.h"
#include "common/game_ids.h"
#include "common/logging.h"
#include "common/nx2_sched_trace.h"
#include "common/settings.h"
#include <cmath>
#include "shader_recompiler/exception.h"
#include "core/core.h"
#include "video_core/gpu_split.h"
#include "video_core/nx2_debug_control.h"
#include "video_core/nx2_diag.h"
#include "video_core/nx2_perf.h"
#include "video_core/nx2_profile.h"
#include "video_core/nx2.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/texture_cache/texture_cache_base.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/nx2_render_queue.h"
#include <mutex>
#include "video_core/engines/native_upscale.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/game_dlss_status.h"
#include "video_core/memory_manager.h"
#include "video_core/native_query_trace.h"
#include "video_core/ocarina_upscale.h"
#ifdef ARCHITECTURE_x86_64
#include "video_core/macro_turing_jit.h"
#endif
#include "video_core/rasterizer_interface.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/textures/decoders.h"
#include "video_core/native_tensor_programs.h"

namespace Tegra::Engines {

KeplerCompute::KeplerCompute(MemoryManager& memory_manager_)
    : memory_manager{memory_manager_}
    , upload_state{memory_manager, regs.upload}
{
    // EDEN_NX2_QMD_TRACE: log the QMD scheduler's loads, dependency counts and launches.
    if (std::getenv("EDEN_NX2_QMD_TRACE")) {
        native_qmd.trace = [this](std::string_view event, u64 address, s32 value) {
            LOG_INFO(HW_GPU, "QMD trace {} {:#x} {} (engine {} as {})", event, address, value,
                     fmt::ptr(this), memory_manager.GetID());
        };
    }
    native_qmd.skipped_release = [](u64 address, std::size_t slot, std::span<const u32, 4> words) {
        static std::unordered_set<u32> logged;
        if (!logged.insert(words[1]).second) return;
        LOG_WARNING(HW_GPU, "Native QMD {:#x} skipped release slot {} with unsupported format, words={:08x}",
                    address, slot, fmt::join(words, ","));
    };
    execution_mask.reset();
    execution_mask[KEPLER_COMPUTE_REG_INDEX(exec_upload)] = true;
    execution_mask[KEPLER_COMPUTE_REG_INDEX(data_upload)] = true;
    execution_mask[KEPLER_COMPUTE_REG_INDEX(launch)] = true;
    // Everything ProcessNativeMethod acts on besides storing the value; the QMD and 0x5a
    // trace range too while native draw diagnostics trace it.
    native_plain_methods.set();
    for (const u32 method : {0x45U, 0x46U, 0x47U, 0x48U, 0xaeU, 0xafU, 0xb0U, 0x107U, 0x6c3U,
                             static_cast<u32>(KEPLER_COMPUTE_REG_INDEX(exec_upload)),
                             static_cast<u32>(KEPLER_COMPUTE_REG_INDEX(data_upload))}) {
        native_plain_methods[method] = false;
    }
    if (std::getenv("EDEN_NATIVE_DRAW_DIAGNOSTICS") != nullptr) {
        native_plain_methods[0x5a] = false;
        for (u32 method = 0xc6; method <= 0x108; ++method) {
            native_plain_methods[method] = false;
        }
    }
}

KeplerCompute::~KeplerCompute() = default;

void KeplerCompute::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
    upload_state.BindRasterizer(rasterizer);
}

void KeplerCompute::ConsumeSinkImpl(Core::System& system) {
    for (auto [method, value] : method_sink) {
        if (method < native_registers.size()) {
            native_registers[method] = value;
        }
        if (method < Regs::NUM_REGS) {
            regs.reg_array[method] = value;
        }
    }
    method_sink.clear();
}

void KeplerCompute::CallStateMethod(Core::System& system, u32 method, u32 method_argument) {
    if (method < native_registers.size()) {
        native_registers[method] = method_argument;
    }
    if (method < Regs::NUM_REGS) {
        regs.reg_array[method] = method_argument;
    }
}

// SET_REPORT_SEMAPHORE_A-D (0x6c0-0x6c3): address high/low, payload, then operation in bits 1:0
// (release / acquire / report only / trap), reduction enable bit 3 with the op in bits 11:9, and
// a one-word (no timestamp) structure in bit 28. NVN2 releases queue syncs from compute this way.
void KeplerCompute::ProcessNativeReportSemaphore(u32 argument) {
    const GPUVAddr address = (GPUVAddr{native_registers[0x6c0] & 0x1ffffff} << 32) |
                             native_registers[0x6c1];
    const u32 payload = native_registers[0x6c2];
    const u32 operation = argument & 3;
    const bool one_word = (argument >> 28) & 1;
    static u32 logged{};
    if (logged++ < 32) {
        LOG_INFO(HW_GPU, "Native compute report semaphore {:#x} = {:#x}, control {:#x}", address,
                 payload, argument);
    }
    if (operation != 0 && operation != 2) {
        LOG_WARNING(HW_GPU, "Native compute report semaphore operation {} not supported", operation);
        return;
    }
    if (address == 0) {
        return;
    }
    if ((argument >> 3) & 1) {
        const u32 reduction = (argument >> 9) & 7;
        Tegra::Nx2NoteSemaphoreRelease(address, sizeof(u32));
        rasterizer->SignalFence([this, address, payload, reduction] {
            const u32 value = ReduceSemaphore(reduction, false,
                                              memory_manager.Read<u32>(address), payload);
            memory_manager.Write<u32>(address, value);
            if (const auto device = memory_manager.GpuToCpuAddress(address)) {
                Tegra::Nx2SemaphoreWaiters::Get().OnWrite(*device, value);
            }
        });
        return;
    }
    rasterizer->Query(address, VideoCommon::QueryType::Payload,
                      one_word ? VideoCommon::QueryPropertiesFlags::IsAFence
                               : VideoCommon::QueryPropertiesFlags::HasTimeout,
                      payload, 0);
}

bool KeplerCompute::ProcessNativeMethod(Core::System& system, u32 method, u32 argument, bool is_last_call) {
    if (native_context && !front_macros) {
        if (method == 0x45 || method == 0x47) native_compute_uploaded = true;
        native_macro = native_compute_uploaded ? &native_context->compute_engine : &native_context->engine;
        native_macro_positions = native_compute_uploaded ? std::span<u32>{native_context->compute_positions} : std::span<u32>{native_context->positions};
    }
    if (method >= native_registers.size()) {
        LOG_ERROR(HW_GPU, "Native compute method out of range: {:#x}", method);
        return true;
    }
    if (method >= 0xe00) {
        if (!native_executing_macro) {
            if (method & 1) { LOG_ERROR(HW_GPU, "Native compute macro starts on argument method"); return true; }
            native_executing_macro = method;
        }
        native_parameters.push_back(argument);
        if (!is_last_call) return true;
        const u32 entry = ((*native_executing_macro - 0xe00) / 2) % native_macro_positions.size();
        native_executing_macro_logged = native_executing_macro;
        native_executing_macro.reset();
        static const u32 watch = [] {
            const char* value = std::getenv("EDEN_NX2_SEM_WATCH");
            return value ? static_cast<u32>(std::strtoull(value, nullptr, 16)) : 0U;
        }();
        const bool watched = watch != 0 && std::ranges::any_of(native_parameters,
            [](u32 parameter) { return (parameter & ~0xfU) == watch; });
        if (watched) {
            LOG_INFO(HW_GPU, "Semaphore watch: compute macro start={:#x} parameters={:08x}",
                     native_macro_positions[entry], fmt::join(native_parameters, ","));
        }
        // EDEN_NX2_MME_DUMP: write the compute macro code once per engine, and log each macro
        // call with its entry and parameters (diagnostics).
        if (static const bool mme_dump = std::getenv("EDEN_NX2_MME_DUMP") != nullptr; mme_dump) {
            if (!native_mme_dumped && native_macro_positions[entry] == 0xda) {
                native_mme_dumped = true;
                std::ofstream dump(fmt::format("native-compute-mme-{}.bin", fmt::ptr(this)),
                                   std::ios::binary);
                dump.write(reinterpret_cast<const char*>(native_macro->native_code.data()),
                           sizeof(native_macro->native_code));
            }
            LOG_INFO(HW_GPU, "MME call engine {} method {:#x} start={:#x} parameters={:08x}",
                     fmt::ptr(this), *native_executing_macro_logged, native_macro_positions[entry],
                     fmt::join(native_parameters, ","));
        }
        if (native_data_ram) native_macro->native_interpreter.active_dram = native_data_ram;
        const u32 dram0_before = (*native_macro->native_interpreter.active_dram)[0x27];
        const u32 start = native_macro_positions[entry];
        const auto emit = [&](u32 address, u32 value) {
            static u32 diagnostic_writes{};
            static const bool log_emits = std::getenv("EDEN_NX2_SEM_WATCH_EMITS") != nullptr;
            if (watched && log_emits) LOG_INFO(HW_GPU, "Semaphore watch: compute macro emit {:#x} = {:#x}", address, value);
            if (diagnostic_writes++ < 4096) LOG_DEBUG(HW_GPU, "Native compute MME emit method={:#x}, value={:#x}", address, value);
            if (address >= 0xe00) return false;
            VideoCommon::Nx2Profile::Scope method_scope{VideoCommon::Nx2Profile::Zone::Method};
            CallMethod(system, address, value, true);
            return true;
        };
#ifdef ARCHITECTURE_x86_64
        // Compiled macro code, as for 3D macros (macro_turing_jit.h); EDEN_NX2_MME_JIT=0 off.
        static const bool use_jit = [] {
            const char* value = std::getenv("EDEN_NX2_MME_JIT");
            return value == nullptr || value[0] != '0';
        }();
        if (use_jit && !watched) {
            if (!native_macro->native_jit) {
                native_macro->native_jit = std::make_shared<TuringMacroJit>();
            }
            native_macro->native_jit->Prepare(native_macro->native_code,
                                              native_macro->native_code_generation);
            const auto result = native_macro->native_jit->Execute(
                start, native_parameters,
                std::span<u32>{*native_macro->native_interpreter.active_dram},
                [&](u32 address) { return address < native_registers.size() ? native_registers[address] : 0U; },
                emit);
            if (!result.success) {
                native_macro->native_execution_failed = true;
                LOG_ERROR(HW_GPU, "Native MME (JIT) failed: compute start={:#x}, consumed={}/{}, error={}",
                          start, result.consumed, native_parameters.size(), result.error);
            }
            native_parameters.clear();
            return true;
        }
#endif
        // Repeated calls replay their writes, as for 3D macros (macro_memo.h).
        static const bool use_memo = [] {
            const char* value = std::getenv("EDEN_NX2_MME_MEMO");
            return value == nullptr || value[0] != '0';
        }();
        auto& memo = native_macro->native_memo;
        if (use_memo && !watched) {
            memo.Synchronize(native_macro->native_code_generation);
            if (std::remove_reference_t<decltype(memo)>::Effects effects;
                memo.Find(start, native_parameters, *native_macro->native_interpreter.active_dram,
                          effects)) {
                auto& data_ram = *native_macro->native_interpreter.active_dram;
                for (size_t i = 0; i < effects.data_ram_writes.size(); i += 2) {
                    data_ram[effects.data_ram_writes[i]] = effects.data_ram_writes[i + 1];
                }
                for (size_t i = 0; i < effects.writes.size(); i += 2) {
                    emit(effects.writes[i], effects.writes[i + 1]);
                }
                native_parameters.clear();
                return true;
            }
            native_macro->native_writes.clear();
        }
        // The interpreter consumes native_parameters as its FIFO: keep the call's own parameters.
        native_memo_parameters.assign(native_parameters.begin(), native_parameters.end());
        const u64 code_generation = native_macro->native_code_generation;
        const auto result = native_macro->native_interpreter.Execute(native_macro->native_code,
            start, native_parameters,
            [&](u32 address) { return address < native_registers.size() ? native_registers[address] : 0U; },
            [&](u32 address, u32 value) {
                if (use_memo) {
                    native_macro->native_writes.emplace_back(address, value);
                }
                return emit(address, value);
            });
        const auto& interpreter = native_macro->native_interpreter;
        if (use_memo && !watched && result.success && !interpreter.read_registers &&
            !interpreter.reread_data_ram && code_generation == native_macro->native_code_generation) {
            memo.Store(start, native_memo_parameters, interpreter.data_ram_reads,
                       interpreter.data_ram_writes, native_macro->native_writes);
        }
        if (static const bool mme_dump = std::getenv("EDEN_NX2_MME_DUMP") != nullptr;
            mme_dump && (*native_macro->native_interpreter.active_dram)[0x27] != dram0_before) {
            LOG_INFO(HW_GPU, "MME data RAM[0x27] {:#x} -> {:#x} by engine {} macro start={:#x}",
                     dram0_before, (*native_macro->native_interpreter.active_dram)[0x27], fmt::ptr(this),
                     native_macro_positions[entry]);
        }
        if (!result.success) {
            native_macro->native_execution_failed = true;
            if (static const bool diagnostics = std::getenv("EDEN_NATIVE_DRAW_DIAGNOSTICS") != nullptr;
                diagnostics) {
                std::ofstream dump("native-compute-mme.bin", std::ios::binary);
                dump.write(reinterpret_cast<const char*>(native_macro->native_code.data()), sizeof(native_macro->native_code));
            }
            LOG_ERROR(HW_GPU, "Native MME failed: compute start={:#x}, pc={:#x}, consumed={}/{}, error={}, parameters={:08x}",
                native_macro_positions[entry], result.pc, result.consumed, native_parameters.size(), result.error,
                fmt::join(native_parameters, ","));
        }
        native_parameters.clear();
        return true;
    }
    native_registers[method] = argument;
    if (method == 0x6c3) { // SET_REPORT_SEMAPHORE_D: the compute class's semaphore release
        ProcessNativeReportSemaphore(argument);
        return true;
    }
    if (method == 0x5a || (method >= 0xc6 && method <= 0x108)) {
        VideoCommon::TraceNativeQuery(12, memory_manager.GetID(), method, 0, 0, argument, 0);
    }
    if (method == 0x107) {
        const GPUVAddr address = ((GPUVAddr{native_registers[0xc6]} << 32) |
            native_registers[0xc7]) << 8;
        const GPUVAddr program = (GPUVAddr{native_registers[0xc8 + 49] & 0x1ffff} << 32) |
            native_registers[0xc8 + 48];
        const u32 control = native_registers[0xa7];
        LOG_DEBUG(HW_GPU, "Native inline QMD: address={:#x}, program={:#x}, control={:#x}, grid={}/{}/{}",
            address, program, control, native_registers[0xc8 + 12],
            native_registers[0xc8 + 13] & 0xffff, native_registers[0xc8 + 14] & 0xffff);
        if (static const bool diagnostics = std::getenv("EDEN_NATIVE_DRAW_DIAGNOSTICS") != nullptr;
            diagnostics) {
            std::ofstream dump("native-inline-qmd.bin", std::ios::binary);
            dump.write(reinterpret_cast<const char*>(native_registers.data() + 0xc8), 256);
            std::ofstream registers("native-inline-compute-registers.bin", std::ios::binary);
            registers.write(reinterpret_cast<const char*>(native_registers.data()), sizeof(native_registers));
            if (memory_manager.IsFullyMappedRange(program, 0x10000)) {
                std::vector<u8> code(0x10000);
                memory_manager.ReadBlockUnsafe(program, code.data(), code.size());
                std::ofstream shader("native-inline-compute-shader.bin", std::ios::binary);
                shader.write(reinterpret_cast<const char*>(code.data()), code.size());
            }
        }
        if (!memory_manager.IsFullyMappedRange(address, 256)) {
            native_macro->native_execution_failed = true;
            LOG_ERROR(HW_GPU, "Unmapped native inline QMD destination");
            return true;
        }
        rasterizer->AccelerateInlineToMemory(address, 256,
            std::span<const u8>{reinterpret_cast<const u8*>(native_registers.data() + 0xc8), 256});
        if ((control & (1U << 24)) || !(native_registers[0xcc] & (1U << 12))) {
            const u32 previous = native_registers[0xad];
            native_registers[0xad] = static_cast<u32>(address >> 8);
            ProcessNativeMethod(system, 0xb0, 3, true);
            native_registers[0xad] = previous;
        }
        return true;
    }
    if (front_macros && method >= 0x45 && method <= 0x48) {
        return true; // Loaded and bound by the split GPU thread's front (FrontApply).
    }
    switch (method) {
    case 0x45: native_macro->ClearCode(argument); return true;
    case 0x46: native_macro->AddCode(0, argument); return true;
    case 0x47: native_bind_pointer = argument; return true;
    case 0x48:
        if (native_bind_pointer < native_macro_positions.size()) native_macro_positions[native_bind_pointer++] = argument;
        else LOG_ERROR(HW_GPU, "Native compute macro bind out of bounds");
        return true;
    case 0xae: case 0xaf: case 0xb0: {
        const GPUVAddr qmd_address = GPUVAddr{native_registers[0xad]} << 8;
        const bool trace_queries =
            !VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::QueryDiagnostics) ||
            VideoCommon::NativeQueryTraceEnabled();
        if (trace_queries) {
            VideoCommon::TraceNativeQuery(9, memory_manager.GetID(), qmd_address,
                memory_manager.GpuToCpuAddress(qmd_address).value_or(0), method, argument, 0);
        }
        if (method == 0xae || (method == 0xaf && !(argument & 2)) ||
            (method == 0xb0 && ((argument & 15) == 0 || (argument & 15) == 1))) return true;
        static const bool qmd_diagnostics = std::getenv("EDEN_NATIVE_DRAW_DIAGNOSTICS") != nullptr;
        if ((argument & 15) == 12 && qmd_diagnostics) {
            static u32 captured{};
            if (captured++ == 0 && memory_manager.IsFullyMappedRange(qmd_address, 256)) {
                std::array<u32, 64> descriptor{};
                memory_manager.ReadBlockUnsafe(qmd_address, descriptor.data(), sizeof(descriptor));
                std::ofstream dump("native-increment-qmd.bin", std::ios::binary);
                dump.write(reinterpret_cast<const char*>(descriptor.data()), sizeof(descriptor));
                LOG_WARNING(HW_GPU, "Native increment dependency descriptor: address={:#x}, words={:08x}",
                    qmd_address, fmt::join(descriptor, ","));
            }
        }
        if (Common::Nx2SchedTrace::On()) [[unlikely]] {
            namespace Trace = Common::Nx2SchedTrace;
            Trace::NoteGpu(Trace::Gpu::QmdSignal, qmd_address, argument,
                           static_cast<u32>(memory_manager.GetID()));
            if (!native_qmd.trace) {
                native_qmd.trace = [](std::string_view event, u64 address, s32 value) {
                    const auto kind = event == "load"    ? Trace::Gpu::QmdLoad
                                      : event == "count" ? Trace::Gpu::QmdCount
                                      : event == "defer" ? Trace::Gpu::QmdDefer
                                      : event == "run"   ? Trace::Gpu::QmdRun
                                                         : Trace::Gpu::QmdSignal;
                    if (kind != Trace::Gpu::QmdSignal) {
                        Trace::NoteGpu(kind, address, static_cast<u64>(static_cast<s64>(value)));
                    }
                };
                qmd_sched_trace = true;
            }
        } else if (qmd_sched_trace) [[unlikely]] {
            native_qmd.trace = {};
            qmd_sched_trace = false;
        }
        const auto error = native_qmd.Signal(qmd_address, argument,
            [&](u64 address, NativeQmdScheduler::Descriptor& descriptor) {
                if (!memory_manager.IsFullyMappedRange(address, sizeof(descriptor))) return false;
                memory_manager.ReadBlockUnsafe(address, descriptor.data(), sizeof(descriptor));
                if (static u32 logged{}; (descriptor[53] & (1U << 23)) && logged < 8) {
                    ++logged;
                    LOG_INFO(HW_GPU, "Native QMD {:#x} releases: {:08x} | {:08x} | {:08x}", address,
                             fmt::join(std::span{descriptor}.subspan(24, 4), ","),
                             fmt::join(std::span{descriptor}.subspan(28, 4), ","),
                             fmt::join(std::span{descriptor}.subspan(52, 4), ","));
                }
                for (u32 slot = 0; slot < 2 && trace_queries; ++slot) {
                    const u32 flags = descriptor[25 + slot * 4];
                    if (!(flags & (1U << 23))) continue;
                    const GPUVAddr destination = (GPUVAddr{flags & 0xff} << 32) | descriptor[24 + slot * 4];
                    VideoCommon::TraceNativeQuery(7 + slot, memory_manager.GetID(), destination,
                        memory_manager.GpuToCpuAddress(destination).value_or(0),
                        descriptor[4], descriptor[26 + slot * 4], flags);
                }
                return true;
            },
            [&](u64 address, u32 payload, u32 flags) {
                const bool four_words = (flags >> 30) == 0;
                if (!memory_manager.IsFullyMappedRange(address, four_words ? 16 : sizeof(payload))) return false;
                if (const auto device = memory_manager.GpuToCpuAddress(address);
                    device && (flags & ((1U << 26) | (1U << 19)))) {
                    Tegra::Nx2SemaphoreWaiters::Get().Note(
                        *device, payload, Tegra::Nx2SemaphoreWaiters::Event::Queued);
                }
                if (flags & ((1U << 26) | (1U << 19))) {
                    Tegra::Nx2NoteSemaphoreRelease(address, sizeof(u32));
                }
                if (flags & (1U << 26)) {
                    rasterizer->SignalFence([this, address, payload, flags] {
                        if (((flags >> 20) & 7) == 0 && (flags >> 30) == 1) {
                            if (const auto device = memory_manager.GpuToCpuAddress(address)) {
                                Tegra::Nx2ReductionCounters::Get().Applied(*device, payload);
                            }
                        }
                        const u32 value = ReduceSemaphore((flags >> 20) & 7, (flags >> 24) & 1,
                                                          memory_manager.Read<u32>(address), payload);
                        memory_manager.Write<u32>(address, value);
                        if (const auto device = memory_manager.GpuToCpuAddress(address)) {
                            Tegra::Nx2SemaphoreWaiters::Get().OnWrite(*device, value);
                            Common::Nx2SchedTrace::NoteGpu(Common::Nx2SchedTrace::Gpu::Reduction,
                                                           *device,
                                                           u64{value} | (u64{payload} << 32));
                        }
                        static const u64 watch = [] {
                            const char* text = std::getenv("EDEN_NX2_SEM_WATCH");
                            return text ? u64{std::strtoull(text, nullptr, 16)} : u64{};
                        }();
                        if (watch != 0 && (address & ~u64{0xf}) == watch) {
                            LOG_INFO(HW_GPU, "Semaphore watch: QMD release reduction {:#x} -> {:#x}", address, value);
                        }
                        if (!VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::QueryDiagnostics) ||
                            VideoCommon::NativeQueryTraceEnabled()) {
                            VideoCommon::TraceNativeQuery(1, memory_manager.GetID(), address,
                                memory_manager.GpuToCpuAddress(address).value_or(0), 0, value, 1U << 26);
                        }
                    });
                } else if (four_words) {
                    rasterizer->Query(address, VideoCommon::QueryType::Payload,
                        VideoCommon::QueryPropertiesFlags::IsAFence | VideoCommon::QueryPropertiesFlags::HasTimeout,
                        payload, 0);
                } else if (flags & (1U << 19)) {
                    // NVN2 tracks QMD completion with a max release (bit 19) into a word other
                    // releases also advance: a plain write would move it backwards and leave
                    // GEQ acquires waiting forever.
                    rasterizer->SignalFence([this, address, payload] {
                        const u32 value = (std::max)(memory_manager.Read<u32>(address), payload);
                        memory_manager.Write<u32>(address, value);
                        if (const auto device = memory_manager.GpuToCpuAddress(address)) {
                            Tegra::Nx2SemaphoreWaiters::Get().OnWrite(*device, value);
                        }
                    });
                } else {
                    static const u64 watch = [] {
                        const char* text = std::getenv("EDEN_NX2_SEM_WATCH");
                        return text ? u64{std::strtoull(text, nullptr, 16)} : u64{};
                    }();
                    if (watch != 0 && (address & ~u64{0xf}) == (watch & ~u64{0xf})) {
                        LOG_INFO(HW_GPU, "Semaphore watch: QMD release {:#x} = {:#x} flags {:#x}", address, payload, flags);
                    }
                    rasterizer->Query(address, VideoCommon::QueryType::Payload,
                        VideoCommon::QueryPropertiesFlags::IsAFence, payload, 0);
                }
                return true;
            }, [&](const auto& descriptor) { return DispatchNativeCompute(descriptor); });
        if (error.empty()) {
            LOG_DEBUG(HW_GPU, "Native QMD control action={:#x}, QMD={:#x}", argument, qmd_address);
            return true;
        }
        native_macro->native_execution_failed = true;
        // Log a failing program's first few dispatches only (QMD words 48-49 hold its code
        // address); it fails the same way every frame.
        static std::unordered_map<u64, u32> failures;
        const u64 failure_key =
            (error == "native shader dispatch required" ? regs.code_loc.Address() : qmd_address) ^
            std::hash<std::string_view>{}(error);
        if (failures[failure_key]++ >= 2) {
            return true;
        }
        std::array<u32, 128> qmd{};
        if (memory_manager.IsFullyMappedRange(qmd_address, sizeof(qmd))) {
            memory_manager.ReadBlockUnsafe(qmd_address, qmd.data(), sizeof(qmd));
        }
        LOG_ERROR(HW_GPU, "Native QMD failed: {}", error);
        if (qmd_diagnostics && memory_manager.IsFullyMappedRange(qmd_address, sizeof(qmd))) {
            std::ofstream dump("native-qmd.bin", std::ios::binary);
            dump.write(reinterpret_cast<const char*>(qmd.data()), sizeof(qmd));
            std::ofstream macros("native-dispatch-mme.bin", std::ios::binary);
            macros.write(reinterpret_cast<const char*>(native_macro->native_code.data()), sizeof(native_macro->native_code));
            std::ofstream registers("native-dispatch-registers.bin", std::ios::binary);
            registers.write(reinterpret_cast<const char*>(native_registers.data()), sizeof(native_registers));
        }
        LOG_ERROR(HW_GPU, "Native compute dispatch unsupported: method={:#x}, value={:#x}, QMD={:#x}, words={:08x}", method, argument,
                  qmd_address, fmt::join(qmd, ","));
        return true;
    }
    default:
        // The inline upload register block is shared with the older class.
        if (method < Regs::NUM_REGS) regs.reg_array[method] = argument;
        return method != KEPLER_COMPUTE_REG_INDEX(exec_upload) && method != KEPLER_COMPUTE_REG_INDEX(data_upload);
    }
}

void KeplerCompute::CallMethod(Core::System& system, u32 method, u32 method_argument, bool is_last_call) {
    if (front_macros && !VideoCommon::GpuSplit::OnBackThread()) [[unlikely]] {
        ReleaseFront();
    }
    if (native_mode) {
        // Most of the compute class's register writes (QMD fields replayed by its macros for
        // each of thousands of dispatches a second) only store the value: ~4% of title 1's GPU
        // thread went through ProcessNativeMethod's checks for them.
        if (method < native_plain_methods.size() && native_plain_methods[method]) {
            native_registers[method] = method_argument;
            if (method < Regs::NUM_REGS) {
                regs.reg_array[method] = method_argument;
            }
            return;
        }
        if (ProcessNativeMethod(system, method, method_argument, is_last_call)) return;
    }
    if (method >= Regs::NUM_REGS) {
        LOG_ERROR(HW_GPU, "Compute register out of range: {:#x}", method);
        return;
    }

    regs.reg_array[method] = method_argument;

    switch (method) {
    case KEPLER_COMPUTE_REG_INDEX(exec_upload): {
        UploadInfo info{.upload_address = upload_address,
                        .exec_address = upload_state.ExecTargetAddress(),
                        .copy_size = upload_state.GetUploadSize(),
                        .was_dirty = upload_dirty};
        if (uploads.size() >= MaxPendingUploads) {
            uploads.erase(uploads.begin(), uploads.begin() + MaxPendingUploads / 2);
        }
        uploads.push_back(info);
        upload_state.ProcessExec(regs.exec_upload.linear != 0);
        break;
    }
    case KEPLER_COMPUTE_REG_INDEX(data_upload): {
        upload_address = current_dma_segment;
        upload_dirty = current_dirty;
        current_dirty = false;
        upload_state.ProcessData(method_argument, is_last_call);
        break;
    }
    case KEPLER_COMPUTE_REG_INDEX(launch): {
        const GPUVAddr launch_desc_loc = regs.launch_desc_loc.Address();

        for (auto& data : uploads) {
            const GPUVAddr offset = data.exec_address - launch_desc_loc;
            if (offset / sizeof(u32) == LAUNCH_REG_INDEX(grid_dim_x)) {
                const bool source_dirty = memory_manager.IsMemoryDirty(data.upload_address, data.copy_size);
                if (data.was_dirty || source_dirty) {
                    indirect_compute = {data.upload_address};
                }
            }
        }
        uploads.clear();
        ProcessLaunch();
        indirect_compute = std::nullopt;
        break;
    }
    default:
        break;
    }
}

void KeplerCompute::CallMultiMethod(Core::System& system, u32 method, const u32* base_start, u32 amount, u32 methods_pending) {
    if (native_mode) {
        if (front_macros && !VideoCommon::GpuSplit::OnBackThread()) [[unlikely]] {
            ReleaseFront();
        }
        if (method < native_plain_methods.size() && native_plain_methods[method]) {
            if (amount > 0) {
                const u32 last = base_start[amount - 1];
                native_registers[method] = last;
                if (method < Regs::NUM_REGS) {
                    regs.reg_array[method] = last;
                }
            }
            return;
        }
        for (u32 i = 0; i < amount; ++i) CallMethod(system, method, base_start[i], methods_pending - i <= 1);
        return;
    }
    switch (method) {
    case KEPLER_COMPUTE_REG_INDEX(data_upload):
        upload_address = current_dma_segment;
        upload_dirty = current_dirty;
        current_dirty = false;
        upload_state.ProcessData(base_start, amount);
        return;
    default:
        for (u32 i = 0; i < amount; i++) {
            CallMethod(system, method, base_start[i], methods_pending - i <= 1);
        }
        break;
    }
}

bool KeplerCompute::DispatchNativeCompute(const NativeQmdScheduler::Descriptor& qmd) {
    uploads.clear();
    launch_description = {};
    launch_description.grid_dim_x.Assign(qmd[12]);
    launch_description.grid_dim_y.Assign(qmd[13] & 0xffff);
    launch_description.grid_dim_z.Assign(qmd[14] & 0xffff);
    launch_description.shared_alloc.Assign(qmd[17] & 0x3ffff);
    launch_description.block_dim_x.Assign(qmd[18] >> 16);
    launch_description.block_dim_y.Assign(qmd[19] & 0xffff);
    launch_description.block_dim_z.Assign(qmd[19] >> 16);
    launch_description.const_buffer_enable_mask.Assign(qmd[20] & 0xff);
    launch_description.local_pos_alloc.Assign(qmd[23] & 0xffffff);
    launch_description.local_crs_alloc.Assign(qmd[50] & 0xffffff);
    regs.code_loc.address_low = qmd[48];
    regs.code_loc.address_high = qmd[49] & 0x1ffff;
    for (u32 slot = 0; slot < NumConstBuffers; ++slot) {
        const u32 high = qmd[33 + slot * 2];
        if (high & 0x1ff00) {
            LOG_ERROR(HW_GPU, "Native compute constant address exceeds supported GPU width");
            if (VideoCommon::Nx2Diag::CountersEnabled()) {
                VideoCommon::Nx2Diag::Diagnostics::Get().Note(true, regs.code_loc.Address(), 0, "dropped", 0, 0,
                                                              "constant address too wide");
            }
            return false;
        }
        auto& buffer = launch_description.const_buffer_config[slot];
        buffer.address_low = qmd[32 + slot * 2];
        buffer.address_high.Assign(high & 0xff);
        buffer.size.Assign(((high >> 19) & 0x1fff) << 4);
    }
    const u64 diag_code = regs.code_loc.Address();
    const u32 diag_groups = launch_description.grid_dim_x.Value() * launch_description.grid_dim_y.Value() *
                            launch_description.grid_dim_z.Value();
    const u32 diag_threads = launch_description.block_dim_x.Value() * launch_description.block_dim_y.Value() *
                             launch_description.block_dim_z.Value();
    const auto diag_note = [&](std::string_view outcome, std::string_view detail = {}) {
        namespace Diag = VideoCommon::Nx2Diag;
        if (!Diag::Active()) {
            return;
        }
        auto& diag = Diag::Diagnostics::Get();
        diag.Touch('c', diag_code, outcome, diag_groups, diag_threads, 0, 0);
        if (const u64 key = diag.ProgramKey(diag_code); diag.Inspecting(key)) {
            for (u32 slot = 0; slot < NumConstBuffers; ++slot) {
                const auto& buffer = launch_description.const_buffer_config[slot];
                std::vector<u32> words(std::min<u32>(buffer.size.Value(), 0x2000) / 4);
                if ((launch_description.const_buffer_enable_mask.Value() >> slot) & 1 && !words.empty() &&
                    memory_manager.IsFullyMappedRange(buffer.Address(), words.size() * 4)) {
                    memory_manager.ReadBlockUnsafe(buffer.Address(), words.data(), words.size() * 4);
                    diag.Observe(key, slot, words);
                }
            }
        }
        if (Diag::CountersEnabled()) {
            diag.Note(true, diag_code, 0, outcome, diag_groups, diag_threads, detail);
        }
        if (diag.Capturing()) {
            diag.Row(fmt::format("{}\tdispatch\t{:#x}\t0x0\t{}\t{}\t{}\t0\t0x0\t0\t0\t0x0\t0\t0\t0x0\tgrid={}x{}x{} block={}x{}x{}\t{:016x}\t0000000000000000",
                                 diag.NextSeq(), diag_code, outcome, diag_threads, diag_groups,
                                 launch_description.grid_dim_x.Value(), launch_description.grid_dim_y.Value(),
                                 launch_description.grid_dim_z.Value(), launch_description.block_dim_x.Value(),
                                 launch_description.block_dim_y.Value(), launch_description.block_dim_z.Value(),
                                 diag.ProgramKey(diag_code)));
        }
    };
    if (!launch_description.block_dim_x || !launch_description.block_dim_y || !launch_description.block_dim_z) {
        diag_note("dropped", "zero block dimension");
        return false;
    }
    if (VideoCommon::Nx2Diag::Ablates() &&
        VideoCommon::Nx2Diag::Diagnostics::Get().Ablated('c', diag_code)) {
        diag_note("ablated");
        return false;
    }
    // Fortune's Weave's DLSS evaluation runs from its first pass to the pass that writes the
    // upscaled image. Its inputs are kept from the first pass for a replacement upscale.
    if (Common::GameIds::IsPokemonZA(Settings::GetCurrentProgramID())) {
        RememberZaDlss();
    }
    if (RememberDlssMotionVectors()) {
        dlss_chain.active = true;
        dlss_chain.rejected = 0;
        dlss_chain.dispatches = 0;
        dlss_chain.pending.clear();
    }
    const bool output_pass = dlss_chain.active && IsDlssOutputPass();
    // Fortune's Weave's evaluation is 13 dispatches. Without an output pass by then, the first
    // pass was another program with a similar constant buffer: stop following it. Skipped
    // dispatches count too, so a chain always ends.
    constexpr u32 max_dispatches = 64;
    if (dlss_chain.active && !output_pass && ++dlss_chain.dispatches > max_dispatches) {
        dlss_chain.active = false;
        dlss_chain.pending.clear();
    }
    const GPUVAddr program = regs.code_loc.Address();
    if (dlss_chain.active) {
        // While the network can't be shown (it failed its checks, or it is off) the passes of
        // earlier evaluations stop running, and the replacement upscale draws the output at the
        // output pass.
        if ((dlss_chain.failure != VideoCore::GameDlssReason::None ||
             GameDlssBlocker() != VideoCore::GameDlssReason::None) &&
            dlss_chain.programs.contains(program)) {
            return output_pass ? FinishDlssEvaluation() : true;
        }
        dlss_chain.pending.insert(program);
    }
    // Ocarina of Time's movie network: a pass that reads one colour image and stores none
    // retains its colour and opens a skip window; the pass that stores an image upscaling it is
    // replaced by a plain copy and closes it. Emulating the network's matrix multiplies costs
    // seconds per frame on Pascal-class GPUs. The gameplay network is left alone: its pair
    // (+0xc0 -> +0xd0) carries the tonemap, and a plain copy of it leaves the frame flat and far
    // too bright. The Fire Emblem / Fortune's Weave chain machinery is untouched.
    static const bool network_replace = [] {
        const char* value = std::getenv("EDEN_NX2_UPSCALE_REPLACE");
        return value == nullptr || std::string_view{value} != "0";
    }();
    if (network_replace && !dlss_chain.active &&
        (launch_description.const_buffer_enable_mask & 1)) {
        const auto& cbuf = launch_description.const_buffer_config[0];
        const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
        const auto image = [&](u32 offset) -> std::optional<Texture::TICEntry> {
            if (offset + sizeof(u32) > cbuf.size.Value()) return std::nullopt;
            const u32 handle = memory_manager.Read<u32>(cbuf_address + offset);
            if (handle == 0 || (handle & 0xfffff) > regs.tic.limit) return std::nullopt;
            return GetTICEntry(handle & 0xfffff);
        };
        const auto upscale_pair = [](const std::optional<Texture::TICEntry>& from,
                                     const std::optional<Texture::TICEntry>& to,
                                     bool same_format) {
            if (!from || !to || (same_format && from->format != to->format) ||
                from->Address() == 0 || to->Address() == 0 ||
                from->Address() == to->Address() || !from->IsBlockLinear() ||
                !to->IsBlockLinear())
                return false;
            const u64 from_width = from->Width(), from_height = from->Height();
            const u64 to_width = to->Width(), to_height = to->Height();
            const u64 cross_a = to_width * from_height, cross_b = to_height * from_width;
            return from_width >= 64 && to_width > from_width && to_width <= from_width * 4 &&
                   (cross_a > cross_b ? cross_a - cross_b : cross_b - cross_a) * 32 <= cross_a;
        };
        const auto& [reads, stores] = NativeImageHandles(regs.code_loc.Address());
        std::optional<Texture::TICEntry> replacement_input;
        std::optional<Texture::TICEntry> replacement_output;
        if (native_upscale_input && !stores.empty()) {
            if (const auto store = FindNativeUpscaleOutput(native_upscale_input, stores, image,
                                                           upscale_pair)) {
                replacement_input = native_upscale_input;
                replacement_output = image(*store);
            }
        }
        bool skipping{};
        if (reads.size() == 1 && stores.empty() && reads.front() == 0x58) {
            // Ocarina's movie network reads its colour at +0x58; anchoring the window there
            // keeps gameplay compute untouched (a window opened on any one-read pass made the
            // world black).
            RememberNativeUpscaleInput();
            if (native_upscale_input) {
                network_skip_remaining = 32;
                skipping = true;
            }
        } else if (!replacement_input && network_skip_remaining > 0) {
            --network_skip_remaining;
            skipping = true;
        }
        if (replacement_input && replacement_output) {
            const auto surface = [](const Texture::TICEntry& tic)
                -> std::optional<Fermi2D::Surface> {
                using RTFormat = Tegra::RenderTargetFormat;
                Fermi2D::Surface result{};
                switch (tic.format) {
                case Texture::TextureFormat::B10G11R11:
                    result.format = RTFormat::B10G11R11_FLOAT;
                    break;
                case Texture::TextureFormat::R16G16B16A16:
                    result.format = RTFormat::R16G16B16A16_FLOAT;
                    break;
                case Texture::TextureFormat::A8B8G8R8:
                    result.format = RTFormat::A8B8G8R8_UNORM;
                    break;
                case Texture::TextureFormat::A2B10G10R10:
                    result.format = RTFormat::A2B10G10R10_UNORM;
                    break;
                default:
                    return std::nullopt;
                }
                if (tic.Address() == 0 || !tic.IsBlockLinear()) {
                    return std::nullopt;
                }
                result.linear = Fermi2D::MemoryLayout::BlockLinear;
                result.block_width.Assign(tic.block_width);
                result.block_height.Assign(tic.block_height);
                result.block_depth.Assign(tic.block_depth);
                result.depth = 1;
                result.width = tic.Width();
                result.height = tic.Height();
                result.addr_upper = static_cast<u32>(tic.Address() >> 32);
                result.addr_lower = static_cast<u32>(tic.Address());
                return result;
            };
            const auto source = surface(*replacement_input);
            const auto dest = surface(*replacement_output);
            if (source && dest) {
                // Does the program decode sRGB itself? (Ocarina's movie network does.)
                const bool decodes_srgb = [&] {
                    const GPUVAddr program = regs.code_loc.Address();
                    std::array<u32, 0x400> block{};
                    bool threshold = false, exponent = false;
                    for (u64 offset = 0; offset < 0x20000 && !(threshold && exponent);
                         offset += sizeof(block)) {
                        if (!memory_manager.IsFullyMappedRange(program + offset, sizeof(block)))
                            break;
                        memory_manager.ReadBlock(program + offset, block.data(), sizeof(block));
                        for (size_t word = 0; word < block.size(); word += 4) {
                            const u32 opcode = block[word] & 0xfff;
                            threshold |= opcode == 0x434 && block[word + 1] == 0x292d292d;
                            exponent |= opcode == 0x832 && block[word + 1] == 0x40cc40cc;
                        }
                    }
                    return threshold && exponent;
                }();
                const Fermi2D::Config config{
                    .operation = decodes_srgb ? Fermi2D::Operation::SrcCopySrgbToLinear
                                              : Fermi2D::Operation::SrcCopy,
                    .filter = Fermi2D::Filter::Bilinear,
                    .must_accelerate = true,
                    .dst_x0 = 0,
                    .dst_y0 = 0,
                    .dst_x1 = static_cast<s32>(replacement_output->Width()),
                    .dst_y1 = static_cast<s32>(replacement_output->Height()),
                    .src_x0 = 0,
                    .src_y0 = 0,
                    .src_x1 = static_cast<s32>(replacement_input->Width()),
                    .src_y1 = static_cast<s32>(replacement_input->Height()),
                };
                const bool done = rasterizer->AccelerateSurfaceCopy(*source, *dest, config);
                // Three a frame: the log needs the first ones only.
                static u32 reported = 0;
                if (reported < 20 || !done) {
                    ++reported;
                    LOG_INFO(HW_GPU,
                         "Native network pass {:#x} replaced by input copy {}->{} ({}): {}",
                         regs.code_loc.Address(), replacement_input->Address(),
                         replacement_output->Address(), decodes_srgb ? "sRGB" : "plain", done);
                }
                native_upscale_input.reset();
                network_skip_remaining = 0;
                return true;
            }
        }
        if (skipping) {
            return true;
        }
    }

    const bool emulates_tensor = EmulatesNativeTensorPrograms();
    // Programs the debug server rejected failed here too: retry them once it restores any.
    if (const u64 epoch = VideoCore::Nx2Debug::UnrejectEpoch(); epoch != seen_unreject_epoch) {
        seen_unreject_epoch = epoch;
        rejected_compute_programs.clear();
    }
    if (const auto rejected = rejected_compute_programs.find(program);
        rejected != rejected_compute_programs.end() &&
        rejected->second.emulates_tensor == emulates_tensor &&
        !VideoCommon::Nx2Diag::Active()) {
        diag_note("failed", rejected->second.message);
        if (dlss_chain.active) {
            ++dlss_chain.rejected;
            return output_pass ? FinishDlssEvaluation() : false;
        }
        if (rejected->second.matrix_multiply && rejected->second.upscale_failures < 2) {
            if (UpscaleInsteadOfNativeProgram()) {
                return true;
            }
            ++rejected->second.upscale_failures;
        }
        if (output_pass) {
            return FinishDlssEvaluation();
        }
        return false;
    }
    bool dispatched = true;
    const std::optional<GPUVAddr> saved_indirect = indirect_compute;
    if (pending_indirect_grid) {
        indirect_compute = pending_indirect_grid;
        pending_indirect_grid.reset();
    }
    SCOPE_EXIT {
        indirect_compute = saved_indirect;
    };
    try {
        if (dlss_chain.active || photo_upscale.window_left != 0 || !Nx2TryPostDispatch()) {
            rasterizer->DispatchCompute();
            Nx2NoteSyncDispatch(true);
        }
        diag_note("ok");
    } catch (const Shader::Exception& error) {
        Nx2NoteSyncDispatch(false);
        diag_note("failed", error.what());
        static std::unordered_set<std::string> logged;
        if (logged.insert(error.what()).second) {
            LOG_ERROR(HW_GPU, "Native compute shader rejected: {}", error.what());
        }
        dispatched = false;
        const bool matrix_multiply =
            std::string_view{error.what()}.find("matrix multiply") != std::string_view::npos;
        auto& rejected = rejected_compute_programs[program];
        rejected.message = error.what();
        rejected.emulates_tensor = emulates_tensor;
        rejected.matrix_multiply = matrix_multiply;
        rejected.upscale_failures = 0;
        if (dlss_chain.active) {
            ++dlss_chain.rejected;
        } else if (matrix_multiply) {
            DescribeNativeResources(qmd);
            if (CopySceneForStarFoxCutsceneNetwork()) {
                return true;
            }
            // The console runs this on tensor cores; stand in with a plain upscale of its input.
            if (UpscaleInsteadOfNativeProgram()) {
                return true;
            }
            ++rejected.upscale_failures;
            FollowPhotoUpscale();
            return UpscaleFromConstBuffers();
        }
    }
    if (dispatched && !dlss_chain.active && photo_upscale.window_left != 0) {
        UpscaleFromConstBuffers();
    }
    if (output_pass) {
        return FinishDlssEvaluation() || dispatched;
    }
    return dispatched;
}

namespace {
constexpr u32 DLSS_NETWORK_CLEAN_EVALUATIONS = 8;
/// Health checks in a row the network must pass before it is shown (about a second: a network that
/// goes bad does so within its first few evaluations), and fail to be dropped.
constexpr u32 DLSS_NETWORK_GOOD_CHECKS = 30;
constexpr u32 DLSS_NETWORK_BAD_CHECKS = 10;
/// A check fails when more than this percentage of its blocks is mismatched (working networks:
/// at most 0.2% on Fortune's Weave's title and Kunlun Base; frozen ones: 6-10%), or when any output
/// sample is NaN or infinite.
constexpr u32 DLSS_CHECK_MISMATCH_PERCENT = 3;
} // Anonymous namespace

// The game's own DLSS network (its translated programs) is shown once every pass of an
// evaluation has run several times in a row and its output has passed several health checks in
// a row. Until then, when any pass can't run, and for the rest of the session once the network
// fails its checks, the replacement upscale draws over the output pass's result. NVIDIA DLSS on
// or EDEN_NX2_DLSS_REPLACEMENT=fsr|standin keep the replacement. The network's image sizes are
// fixed by the game, so it is used only without resolution scaling; its matrix multiplies need
// shaders 32 threads wide.
VideoCore::GameDlssReason KeplerCompute::GameDlssBlocker() const {
    using VideoCore::GameDlssReason;
    static const bool forced_replacement = std::getenv("EDEN_NX2_DLSS_REPLACEMENT") != nullptr;
    if (forced_replacement) {
        return GameDlssReason::TurnedOff;
    }
    // NVIDIA DLSS, when turned on and running, comes first.
    if (rasterizer->UsesNvidiaDlss()) {
        return GameDlssReason::NvidiaDlss;
    }
    const auto& scale = Settings::values.resolution_info;
    if (scale.up_scale != 1 || scale.down_shift != 0) {
        return GameDlssReason::ResolutionScaling;
    }
    if (!rasterizer->SupportsGameDlssNetwork()) {
        return GameDlssReason::Unsupported;
    }
    return GameDlssReason::None;
}

bool KeplerCompute::EmulatesNativeTensorPrograms() const {
    if (Common::GameIds::IsPokemonZA(Settings::GetCurrentProgramID())) {
        return false; // FSR replaces its network; emulated tensor cores draw garbage on AMD
    }
    if (dlss_chain.active) {
        return dlss_chain.failure == VideoCore::GameDlssReason::None &&
               GameDlssBlocker() == VideoCore::GameDlssReason::None;
    }
    // The titles VideoCommon::LowersNativeTensorPrograms names; the compact ones only in the
    // compact form (UsesCompactTensorPrograms). Other titles keep the upscale stand-in. Chosen per
    // title, not per dispatch: the shader cache keeps the result of a program's first dispatch.
    const u64 program_id = Settings::GetCurrentProgramID();
    return (VideoCommon::LowersNativeTensorPrograms(program_id) &&
            !VideoCommon::UsesCompactNativeTensorPrograms(program_id)) ||
           UsesCompactTensorPrograms();
}

bool KeplerCompute::UsesCompactTensorPrograms() const {
    // Ocarina of Time draws its final image through an 11-program network after the tonemap. The
    // stand-in blits the network's input instead, which leaves the frame flat and far too bright
    // (Kokiri Forest median luma ~0.29 against ~0.10 with the network). The compact form calls a
    // helper that shuffles across 32 lanes, so it needs compute shaders created 32 threads wide.
    return !dlss_chain.active &&
           VideoCommon::UsesCompactNativeTensorPrograms(Settings::GetCurrentProgramID()) &&
           rasterizer != nullptr && rasterizer->SupportsGameDlssNetwork();
}

// Checks the network's output against its input (on the GPU; the result arrives a few frames
// later) and drops the network for the session after DLSS_NETWORK_BAD_CHECKS failed checks in a
// row: a network that produces NaN, freezes on an old image or draws garbage would otherwise stay
// on screen.
void KeplerCompute::CheckDlssNetwork() {
    dlss_chain.checked = rasterizer->CanProbeGameDlssOutput();
    if (!dlss_chain.checked) {
        return;
    }
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const auto surface = [&](u32 offset) -> std::optional<Fermi2D::Surface> {
        const u32 tic_index = memory_manager.Read<u32>(cbuf_address + offset) & 0xfffff;
        if (tic_index > regs.tic.limit) {
            return std::nullopt;
        }
        const auto tic = GetTICEntry(tic_index);
        using RTFormat = Tegra::RenderTargetFormat;
        Fermi2D::Surface result{};
        switch (tic.format) {
        case Texture::TextureFormat::B10G11R11:
            result.format = RTFormat::B10G11R11_FLOAT;
            break;
        case Texture::TextureFormat::R16G16B16A16:
            result.format = RTFormat::R16G16B16A16_FLOAT;
            break;
        case Texture::TextureFormat::A8B8G8R8:
            result.format = RTFormat::A8B8G8R8_UNORM;
            break;
        case Texture::TextureFormat::A2B10G10R10:
            result.format = RTFormat::A2B10G10R10_UNORM;
            break;
        default:
            return std::nullopt;
        }
        if (tic.Address() == 0 || !tic.IsBlockLinear()) {
            return std::nullopt;
        }
        result.linear = Fermi2D::MemoryLayout::BlockLinear;
        result.block_width.Assign(tic.block_width);
        result.block_height.Assign(tic.block_height);
        result.block_depth.Assign(tic.block_depth);
        result.depth = 1;
        result.width = tic.Width();
        result.height = tic.Height();
        result.addr_upper = static_cast<u32>(tic.Address() >> 32);
        result.addr_lower = static_cast<u32>(tic.Address());
        return result;
    };
    const auto input = surface(0x328);
    const auto output = surface(0x348);
    if (!input || !output) {
        return;
    }
    const auto probe = rasterizer->ProbeGameDlssOutput(*input, *output);
    if (!probe) {
        return;
    }
    const bool invalid = probe->invalid_samples != 0;
    const bool mismatched = probe->mismatched * 100 > probe->blocks * DLSS_CHECK_MISMATCH_PERCENT;
    if (!invalid && !mismatched) {
        ++dlss_chain.good_checks;
        dlss_chain.bad_checks = 0;
        return;
    }
    dlss_chain.good_checks = 0;
    if (++dlss_chain.bad_checks < DLSS_NETWORK_BAD_CHECKS) {
        return;
    }
    dlss_chain.failure = invalid ? VideoCore::GameDlssReason::InvalidOutput
                                 : VideoCore::GameDlssReason::OutputMismatch;
    LOG_WARNING(HW_GPU,
                "Game DLSS network: {} in {} checks in a row (last: {}/{} blocks mismatched, worst "
                "{:.3f}, {} invalid samples); the replacement upscale draws the output from now on",
                VideoCore::GameDlssReasonText(dlss_chain.failure), dlss_chain.bad_checks,
                probe->mismatched, probe->blocks, probe->worst, probe->invalid_samples);
}

// Logs what draws the game's DLSS evaluation, when that changes.
void KeplerCompute::UpdateGameDlssStatus(bool complete, VideoCore::GameDlssReason blocker) {
    using VideoCore::GameDlssReason;
    using VideoCore::GameDlssState;
    VideoCore::GameDlssStatus shown{.state = GameDlssState::Checking};
    if (dlss_chain.native) {
        shown.state = GameDlssState::Network;
    } else if (dlss_chain.failure != GameDlssReason::None) {
        shown = {.state = GameDlssState::Replacement, .reason = dlss_chain.failure};
    } else if (blocker != GameDlssReason::None) {
        shown = {.state = GameDlssState::Replacement, .reason = blocker};
    } else if (!complete) {
        shown = {.state = GameDlssState::Replacement,
                 .reason = GameDlssReason::PassesCannotRun,
                 .rejected_passes = dlss_chain.rejected};
    }
    if (shown.state == dlss_chain.status.state && shown.reason == dlss_chain.status.reason &&
        shown.rejected_passes == dlss_chain.status.rejected_passes) {
        return;
    }
    // A failed check was logged as it happened; the network's start is logged above.
    if (shown.state == GameDlssState::Checking) {
        LOG_INFO(HW_GPU, "Game DLSS network: checking its output; the replacement upscale draws "
                         "meanwhile");
    } else if (shown.reason == GameDlssReason::PassesCannotRun) {
        LOG_INFO(HW_GPU,
                 "Game DLSS network: {} pass(es) can't run, the replacement upscale "
                 "draws the output",
                 shown.rejected_passes);
    } else if (shown.state == GameDlssState::Replacement && shown.reason != dlss_chain.failure) {
        LOG_INFO(HW_GPU, "Game DLSS network: {}, the replacement upscale draws the output",
                 VideoCore::GameDlssReasonText(shown.reason));
    }
    dlss_chain.status = shown;
}

// Ends this frame's DLSS evaluation at its output pass: either the network's own result stays,
// or the replacement upscale draws over it. Returns whether the replacement ran.
bool KeplerCompute::FinishDlssEvaluation() {
    dlss_chain.active = false;
    dlss_chain.programs.insert(dlss_chain.pending.begin(), dlss_chain.pending.end());
    dlss_chain.pending.clear();
    const bool complete = dlss_chain.rejected == 0;
    dlss_chain.clean_evaluations = complete ? dlss_chain.clean_evaluations + 1 : 0;
    ++dlss_chain.evaluations;
    using VideoCore::GameDlssReason;
    const GameDlssReason blocker = GameDlssBlocker();
    const bool can_show =
        blocker == GameDlssReason::None && dlss_chain.failure == GameDlssReason::None;
    // Checked before the replacement upscale draws over the output. Checks start over whenever
    // the network can't run.
    if (complete && can_show) {
        CheckDlssNetwork();
    } else {
        dlss_chain.good_checks = 0;
        dlss_chain.bad_checks = 0;
    }
    bool native = complete && can_show;
    if (!dlss_chain.native) {
        native = native && dlss_chain.clean_evaluations >= DLSS_NETWORK_CLEAN_EVALUATIONS &&
                 (!dlss_chain.checked || dlss_chain.good_checks >= DLSS_NETWORK_GOOD_CHECKS);
    }
    if (native != dlss_chain.native) {
        dlss_chain.native = native;
        if (native) {
            LOG_INFO(HW_GPU, "Game DLSS network: every pass runs{}, its own output is shown",
                     dlss_chain.checked ? " and its output checks out" : "");
        }
    }
    UpdateGameDlssStatus(complete, blocker);
    if (native) {
        return false;
    }
    return UpscaleInsteadOfNativeProgram();
}

bool KeplerCompute::ProcessOcarinaUpscale(u64 program_id, u64 native_key, u64 shader_hash) {
    using namespace VideoCommon::OcarinaUpscale;
    const bool input_pass = IsInputPass(native_key, shader_hash);
    const bool output_pass = IsOutputPass(native_key, shader_hash);
    if (input_pass || output_pass) {
        static u32 seen{};
        if (seen < 4) {
            ++seen;
            LOG_INFO(HW_GPU,
                     "Ocarina of Time pass seen: input={} output={} program_id={:#x} "
                     "native_key={:#018x} shader_hash={:#018x} uses_dlss={}",
                     input_pass, output_pass, program_id, native_key, shader_hash,
                     rasterizer->UsesNvidiaDlss());
        }
    }
    // Without DLSS the game's own anti-aliasing runs: 14.8 ms a frame on an RX 580 at 1440p
    // (37% of the GPU's time in Ocarina of Time). EDEN_NX2_OOT_AA=0 (Performance > GPU) puts a
    // bilinear copy of its input in its place.
    const bool dlss = rasterizer->UsesNvidiaDlss();
    static const bool copy_aa = [] {
        const char* env = std::getenv("EDEN_NX2_OOT_AA");
        return env != nullptr && env[0] == '0';
    }();
    if (program_id != Common::GameIds::OcarinaOfTimeProgramId || (!input_pass && !output_pass) ||
        (!dlss && !copy_aa)) {
        return false;
    }
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const auto image = [&](u32 offset) -> std::optional<Texture::TICEntry> {
        if (!(launch_description.const_buffer_enable_mask & 1) ||
            cbuf.size.Value() < offset + sizeof(u32) ||
            !memory_manager.IsFullyMappedRange(address + offset, sizeof(u32))) {
            return std::nullopt;
        }
        const u32 index = memory_manager.Read<u32>(address + offset) & 0xfffff;
        if (index == 0 || index > regs.tic.limit ||
            !memory_manager.IsFullyMappedRange(
                regs.tic.Address() + u64{index} * sizeof(Texture::TICEntry),
                sizeof(Texture::TICEntry))) {
            return std::nullopt;
        }
        // Native descriptors keep NVN's layer bookkeeping, which the texture cache ignores.
        const Texture::TICEntry tic =
            VideoCommon::TextureViewHeader(GetTICEntry(index), memory_manager.UsesNativeTiling());
        if (!PlainImage(tic) || tic.format != Texture::TextureFormat::B10G11R11) {
            return std::nullopt;
        }
        return tic;
    };
    if (input_pass) {
        ocarina_input = image(InputColorOffset);
        if (!ocarina_input) {
            for (const u32 read : NativeImageHandles(regs.code_loc.Address()).first) {
                if (const auto candidate = image(read);
                    candidate && candidate->Width() >= 640 && candidate->Height() >= 360) {
                    ocarina_input = candidate;
                    break;
                }
            }
        }
        return false;
    }
    const auto input = std::exchange(ocarina_input, std::nullopt);
    auto output = image(OutputColorOffset);
    if (!output) {
        for (const u32 store : NativeImageHandles(regs.code_loc.Address()).second) {
            if (const auto candidate = image(store);
                candidate && candidate->Width() >= 640 && candidate->Height() >= 360) {
                output = candidate;
                break;
            }
        }
    }
    const auto valid_scale = [](const Texture::TICEntry& from, const Texture::TICEntry& to) {
        const u64 fw = from.Width(), fh = from.Height();
        const u64 tw = to.Width(), th = to.Height();
        const u64 cross_a = tw * fh, cross_b = th * fw;
        return fw >= 64 && fh >= 64 && tw >= fw && th >= fh && tw <= fw * 4 && th <= fh * 4 &&
               (cross_a > cross_b ? cross_a - cross_b : cross_b - cross_a) * 32 <= cross_a;
    };
    if (!input || !output || input->Address() == output->Address() ||
        !valid_scale(*input, *output)) {
        static bool reported{};
        if (!reported) {
            reported = true;
            LOG_WARNING(HW_GPU,
                        "Ocarina of Time anti-aliasing: unexpected images (input {}, output {}); "
                        "the game's own runs",
                        input.has_value(), output.has_value());
        }
        return false;
    }
    const auto surface = [](const Texture::TICEntry& tic) {
        Fermi2D::Surface result{};
        result.format = Tegra::RenderTargetFormat::B10G11R11_FLOAT;
        result.linear = Fermi2D::MemoryLayout::BlockLinear;
        result.block_width.Assign(tic.block_width);
        result.block_height.Assign(tic.block_height);
        result.block_depth.Assign(tic.block_depth);
        result.depth = 1;
        result.width = tic.Width();
        result.height = tic.Height();
        result.addr_upper = static_cast<u32>(tic.Address() >> 32);
        result.addr_lower = static_cast<u32>(tic.Address());
        return result;
    };
    if (dlss) {
        return rasterizer->AccelerateCameraMotionUpscale(surface(*input), surface(*output));
    }
    const Fermi2D::Config config{
        .operation = Fermi2D::Operation::SrcCopy,
        .filter = Fermi2D::Filter::Bilinear,
        .must_accelerate = true,
        .dst_x0 = 0,
        .dst_y0 = 0,
        .dst_x1 = static_cast<s32>(output->Width()),
        .dst_y1 = static_cast<s32>(output->Height()),
        .src_x0 = 0,
        .src_y0 = 0,
        .src_x1 = static_cast<s32>(input->Width()),
        .src_y1 = static_cast<s32>(input->Height()),
    };
    const bool copied = rasterizer->AccelerateSurfaceCopy(surface(*input), surface(*output), config);
    static bool reported{};
    if (!reported) {
        reported = true;
        LOG_INFO(HW_GPU,
                 "Ocarina of Time anti-aliasing {}x{} -> {}x{} replaced by a bilinear copy: {} "
                 "(EDEN_NX2_OOT_AA=0)",
                 input->Width(), input->Height(), output->Width(), output->Height(), copied);
    }
    return copied;
}

// Fortune's Weave's last DLSS network pass: it reads the input colour (the first pass's) through
// cbuf0+0x328 and writes the upscaled image through +0x348.
bool KeplerCompute::IsDlssOutputPass() {
    const auto& cbuf = launch_description.const_buffer_config[0];
    if (cbuf.size.Value() < 0x34c) {
        return false;
    }
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const auto image = [&](u32 offset) -> std::optional<Texture::TICEntry> {
        const u32 tic_index = memory_manager.Read<u32>(cbuf_address + offset) & 0xfffff;
        if (tic_index > regs.tic.limit) {
            return std::nullopt;
        }
        return GetTICEntry(tic_index);
    };
    const auto input = image(0x328), output = image(0x348);
    return input && output && input->Address() == dlss_motion_color && output->Address() != 0 &&
           input->format == output->format && output->Width() > input->Width();
}

// Logs the images a rejected program's handles (constant bank 0, bytes 0x80-0x11c) point to, so a
// substitute (e.g. an upscale blit for a tensor-core pass) can find its inputs and output.
void KeplerCompute::DescribeNativeResources(const NativeQmdScheduler::Descriptor& qmd) {
    static u32 described{};
    if (described++ >= 2) return;
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    LOG_INFO(HW_GPU, "Native resources: cbuf0 {:#x} size {:#x}, grid {}x{}x{}, block {}x{}x{}, tic pool {:#x}",
             cbuf_address, cbuf.size.Value(), qmd[12], qmd[13] & 0xffff, qmd[14] & 0xffff,
             launch_description.block_dim_x.Value(), launch_description.block_dim_y.Value(),
             launch_description.block_dim_z.Value(), regs.tic.Address());
    for (u32 offset = 0x80; offset < 0x120; offset += 4) {
        const u32 handle = memory_manager.Read<u32>(cbuf_address + offset);
        const u32 tic_index = handle & 0xfffff;
        if (handle == 0 || tic_index > regs.tic.limit) continue;
        const auto tic = GetTICEntry(tic_index);
        LOG_INFO(HW_GPU, "  handle @{:#x} = {:#x}: tic {} address {:#x} {}x{} format {:#x} types {}/{}/{}/{}",
                 offset, handle, tic_index, tic.Address(), tic.Width(), tic.Height(),
                 static_cast<u32>(tic.format.Value()), static_cast<u32>(tic.r_type.Value()),
                 static_cast<u32>(tic.g_type.Value()), static_cast<u32>(tic.b_type.Value()),
                 static_cast<u32>(tic.a_type.Value()));
    }
}

std::atomic<u32> g_nx2_trace_draws_after_upscale{};
std::atomic<u64> g_nx2_scene_target{};
std::atomic<u64> g_nx2_scene_target_size{};

// Fire Emblem: Fortune's Weave's first DLSS pass (rejected, before the network) has the input colour
// at cbuf0+0x278, its motion vectors (R16G16 float, the input's size) at +0x290, its depth (Z32, the
// input's size) at +0x298 and this frame's camera jitter (x, y; input pixels, Halton bases 2 and 3
// less 0.5) at +0x1b0.
// Pokemon Legends: Z-A's network preprocess (a native program that runs) has in cbuf0 the output
// size (+0x178, +0x17c) and its reciprocals (+0x180, +0x184), the render size twice (+0x188..
// +0x194), the motion vector scale (+0x198, +0x19c: output over render, y negated) and this
// frame's jitter (+0x1b0, +0x1b4: render pixels, Halton bases 2 and 3 less 0.5). It samples the
// scene colour (B10G11R11) and its motion vectors (R16G16 float, the same size).
void KeplerCompute::RememberZaDlss() {
    const auto& cbuf = launch_description.const_buffer_config[0];
    static u32 za_debug_logs{};
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    if (za_debug_logs < 40 && !za_dlss_seen) {
        const u32 w0 = memory_manager.Read<u32>(cbuf_address + 0x178);
        const u32 w1 = memory_manager.Read<u32>(cbuf_address + 0x17c);
        if (w0 == 1920 || w1 == 1080) {
            ++za_debug_logs;
            const auto& [dbg_reads, dbg_stores] = NativeImageHandles(regs.code_loc.Address());
            std::string tics;
            for (const u32 read : dbg_reads) {
                const u32 handle = memory_manager.Read<u32>(cbuf_address + read);
                const u32 tic_index = handle & 0xfffff;
                if (tic_index > regs.tic.limit) {
                    tics += fmt::format(" @{:#x}={:#x}(>limit)", read, handle);
                    continue;
                }
                const auto tic = GetTICEntry(tic_index);
                tics += fmt::format(" @{:#x}={:#x}:{:#x} {}x{} f{:#x} bl{}", read, handle, tic.Address(),
                                    tic.Width(), tic.Height(), static_cast<u32>(tic.format.Value()),
                                    tic.IsBlockLinear());
            }
            LOG_INFO(HW_GPU, "Z-A DLSS candidate: cbuf {:#x} size {:#x} program {:#x}, reads {}:{}",
                     cbuf_address, cbuf.size.Value(), regs.code_loc.Address(), dbg_reads.size(), tics);
        }
    }
    if (cbuf.size.Value() < 0x1b8) return;
    std::array<u32, 0x1b8 / 4> w{};
    memory_manager.ReadBlockUnsafe(cbuf_address, w.data(), sizeof(w));
    const auto f = [&](u32 offset) { return std::bit_cast<f32>(w[offset / 4]); };
    const u32 out_w = w[0x178 / 4], out_h = w[0x17c / 4];
    const u32 render_w = w[0x188 / 4], render_h = w[0x18c / 4];
    if (out_w < 256 || out_h < 144 || out_w > 8192 || out_h > 8192 ||
        std::abs(f(0x180) * static_cast<f32>(out_w) - 1.0f) > 1e-3f ||
        std::abs(f(0x184) * static_cast<f32>(out_h) - 1.0f) > 1e-3f ||
        render_w != w[0x190 / 4] || render_h != w[0x194 / 4] || render_w < 64 || render_h < 64 ||
        render_w > out_w || render_h > out_h || std::abs(f(0x1b0)) > 0.51f ||
        std::abs(f(0x1b4)) > 0.51f)
        return;
    // Its handles: scene colour at +0x278, motion vectors at +0x284, depth at +0x288 (the
    // output-sized motion history at +0x28c), in handheld and docked alike.
    const auto slot = [&](u32 offset) -> std::optional<Texture::TICEntry> {
        if (offset + 4 > cbuf.size.Value()) return std::nullopt;
        const u32 tic_index = memory_manager.Read<u32>(cbuf_address + offset) & 0xfffff;
        if (tic_index == 0 || tic_index > regs.tic.limit) return std::nullopt;
        return GetTICEntry(tic_index);
    };
    std::optional<Texture::TICEntry> motion = slot(0x284);
    if (motion && (motion->format != Texture::TextureFormat::R16G16 || motion->Address() == 0 ||
                   !motion->IsBlockLinear() || motion->Width() < render_w ||
                   motion->Height() < render_h)) {
        motion.reset();
    }
    // Else find the R16G16 float motion vectors among the images the program reads.
    const auto& [reads, stores] = NativeImageHandles(regs.code_loc.Address());
    for (const u32 read : reads) {
        if (motion) break;
        if (read + 4 > cbuf.size.Value()) continue;
        const u32 tic_index = memory_manager.Read<u32>(cbuf_address + read) & 0xfffff;
        if (tic_index > regs.tic.limit) continue;
        const auto tic = GetTICEntry(tic_index);
        if (tic.format == Texture::TextureFormat::R16G16 && tic.Address() != 0 &&
            tic.IsBlockLinear() && tic.Width() >= render_w && tic.Height() >= render_h &&
            tic.Width() > out_w) { // the render's own, not the output-sized history
            motion = tic;
            break;
        }
    }
    if (!motion) {
        // The program builds its handles from cbuf0 words at run time (NativeImageHandles sees
        // none of them): look at every word past the parameters for a handle to such an image.
        const u32 size = (std::min)(cbuf.size.Value(), 0x400u);
        for (u32 offset = 0x1b8; offset + 4 <= size && !motion; offset += 4) {
            const u32 handle = memory_manager.Read<u32>(cbuf_address + offset);
            const u32 tic_index = handle & 0xfffff;
            if (handle == 0 || tic_index == 0 || tic_index > regs.tic.limit) continue;
            const auto tic = GetTICEntry(tic_index);
            if (tic.format == Texture::TextureFormat::R16G16 && tic.Address() != 0 &&
                tic.IsBlockLinear() && tic.Width() > out_w && tic.Height() > out_h &&
                tic.Width() <= 8192 && tic.Height() <= 8192) {
                motion = tic;
            }
        }
    }
    if (!motion) return;
    // Its depth (D24S8, the motion vectors' size), for FSR 3.1.
    std::optional<Texture::TICEntry> depth = slot(0x288);
    if (depth) {
        const auto format = depth->format.Value();
        if (!(format == Texture::TextureFormat::Z24S8 || format == Texture::TextureFormat::X8Z24 ||
              format == Texture::TextureFormat::S8Z24 || format == Texture::TextureFormat::Z32) ||
            depth->Address() == 0 || depth->Width() != motion->Width() ||
            depth->Height() != motion->Height()) {
            depth.reset();
        }
    }
    if (!depth) {
        const u32 size = (std::min)(cbuf.size.Value(), 0x400u);
        for (u32 offset = 0x1b8; offset + 4 <= size && !depth; offset += 4) {
            const u32 handle = memory_manager.Read<u32>(cbuf_address + offset);
            const u32 tic_index = handle & 0xfffff;
            if (handle == 0 || tic_index == 0 || tic_index > regs.tic.limit) continue;
            const auto tic = GetTICEntry(tic_index);
            const auto format = tic.format.Value();
            if ((format == Texture::TextureFormat::Z24S8 || format == Texture::TextureFormat::X8Z24 ||
                 format == Texture::TextureFormat::S8Z24 || format == Texture::TextureFormat::Z32) &&
                tic.Address() != 0 && tic.IsBlockLinear() && tic.Width() == motion->Width() &&
                tic.Height() == motion->Height()) {
                depth = tic;
            }
        }
    }
    za_depth = depth;
    za_motion_vectors = motion;
    za_jitter = {f(0x1b0), f(0x1b4)};
    za_motion_scale = {f(0x198), f(0x19c)};
    za_render_w = render_w;
    za_render_h = render_h;
    if (!za_dlss_seen) {
        za_dlss_seen = true;
        LOG_INFO(HW_GPU, "Z-A DLSS inputs: render {}x{} -> {}x{}, motion {:#x} {}x{}, scale {} {}, jitter {} {}, depth {:#x} format {:#x}",
                 render_w, render_h, out_w, out_h, motion->Address(), motion->Width(),
                 motion->Height(), za_motion_scale[0], za_motion_scale[1], za_jitter[0], za_jitter[1],
                 depth ? depth->Address() : 0,
                 depth ? static_cast<u32>(depth->format.Value()) : 0);
    }
}

bool KeplerCompute::RememberDlssMotionVectors() {
    // Pokemon Z-A's preprocess can match this layout (docked): its network must stay rejected
    // (FSR replaces it, RememberZaDlss), never run with emulated tensor cores.
    if (Common::GameIds::IsPokemonZA(Settings::GetCurrentProgramID())) {
        return false;
    }
    const auto& cbuf = launch_description.const_buffer_config[0];
    if (cbuf.size.Value() < 0x294) return false;
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const auto image = [&](u32 offset) -> std::optional<Texture::TICEntry> {
        const u32 tic_index = memory_manager.Read<u32>(cbuf_address + offset) & 0xfffff;
        if (tic_index > regs.tic.limit) return std::nullopt;
        return GetTICEntry(tic_index);
    };
    const auto color = image(0x278), motion = image(0x290);
    if (!color || !motion || color->format != Texture::TextureFormat::B10G11R11 ||
        motion->format != Texture::TextureFormat::R16G16 || motion->Address() == 0 ||
        motion->Width() != color->Width() || motion->Height() != color->Height() ||
        !motion->IsBlockLinear())
        return false;
    dlss_motion_vectors = *motion;
    dlss_motion_color = color->Address();
    const auto depth = cbuf.size.Value() >= 0x29c ? image(0x298) : std::nullopt;
    if (depth && depth->format == Texture::TextureFormat::Z32 && depth->Address() != 0 &&
        depth->Width() == color->Width() && depth->Height() == color->Height() &&
        depth->IsBlockLinear()) {
        dlss_depth = *depth;
    } else {
        dlss_depth.reset();
    }
    dlss_jitter = {std::bit_cast<f32>(memory_manager.Read<u32>(cbuf_address + 0x1b0)),
                   std::bit_cast<f32>(memory_manager.Read<u32>(cbuf_address + 0x1b4))};
    return true;
}

// Title 4's upscaler reads the tonemapped frame through the texture handle at cbuf0+0x90 and
// writes the output resolution image through the surface handle at cbuf0+0xa0 (from its
// TLD/SUST operands). Kirby Air Riders' reads a 2048x1152 image at cbuf0+0x80 and writes a
// 2560x1440 one at +0x90; Fire Emblem: Fortune's Weave's DLSS network ends with a pass that reads
// the input colour through cbuf0+0x328 and writes the DLSS output through cbuf0+0x348 (B10G11R11;
// 720p to 1440p docked). Blit one to the other with bilinear filtering when both are plain 2D
// images of the same format and the output is larger: title 4's slots first, then Fortune's
// Weave's, else the first two handles in cbuf0+0x80..0x11c that form such a pair. Star Fox's
// known 1600x900 RGBA16F -> 1920x1080 RGB10A2 pair also needs format conversion.
// The cbuf0 byte offsets of the texture handles a native program reads (TEX, TLD, TLD4, TXD) and
// the surface handles it stores to (SUST.P), from its code up to the first unconditional EXIT.
const std::pair<std::vector<u32>, std::vector<u32>>& KeplerCompute::NativeImageHandles(GPUVAddr program) {
    static std::unordered_map<GPUVAddr, std::pair<std::vector<u32>, std::vector<u32>>> cache;
    if (const auto it = cache.find(program); it != cache.end()) {
        return it->second;
    }
    std::pair<std::vector<u32>, std::vector<u32>> handles;
    const auto add = [](std::vector<u32>& list, u32 offset) {
        if (std::find(list.begin(), list.end(), offset) == list.end()) list.push_back(offset);
    };
    std::array<u32, 0x400> block{};
    bool exited = false;
    for (u64 offset = 0; offset < 0x40000 && !exited; offset += sizeof(block)) {
        if (!memory_manager.IsFullyMappedRange(program + offset, sizeof(block))) break;
        memory_manager.ReadBlock(program + offset, block.data(), sizeof(block));
        for (size_t word = 0; word < block.size() && !exited; word += 4) {
            const u32 opcode = block[word] & 0xfff;
            const u32 binding = (block[word + 1] >> 22) & 0x1f;
            const u32 handle = ((block[word + 1] >> 8) & 0x3fff) * 4;
            switch (opcode) {
            case 0xb60: case 0xb63: case 0xb66: case 0xb6d:
                if (binding == 0) add(handles.first, handle);
                break;
            case 0xb9b:
                if (binding == 0) add(handles.second, handle);
                break;
            case 0x94d: // EXIT, unconditional when guarded by PT
                exited = ((block[word] >> 12) & 0xf) == 7;
                break;
            default:
                break;
            }
        }
    }
    return cache.emplace(program, std::move(handles)).first->second;
}

void KeplerCompute::RememberNativeUpscaleInput() {
    const auto& [reads, stores] = NativeImageHandles(regs.code_loc.Address());
    // An image-fed matrix pass writes its intermediate results to buffers. Retain its colour
    // input: the final pass's sampled image is another intermediate that a skipped network never
    // produced (Ocarina's movie network reads its colour at +0x58).
    if (reads.size() != 1 || !stores.empty()) return;
    const auto& cbuf = launch_description.const_buffer_config[0];
    if (reads.front() + sizeof(u32) > cbuf.size.Value()) return;
    const GPUVAddr address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const u32 handle = memory_manager.Read<u32>(address + reads.front());
    if (handle == 0 || (handle & 0xfffff) > regs.tic.limit) return;
    const auto input = GetTICEntry(handle & 0xfffff);
    if (input.Address() != 0 && input.IsBlockLinear() && input.Width() >= 64 &&
        input.Height() >= 64) {
        native_upscale_input = input;
    }
}

bool KeplerCompute::UpscaleInsteadOfNativeProgram() {
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const auto image = [&](u32 offset) -> std::optional<Texture::TICEntry> {
        if (offset + sizeof(u32) > cbuf.size.Value()) return std::nullopt;
        const u32 tic_index = memory_manager.Read<u32>(cbuf_address + offset) & 0xfffff;
        if (tic_index > regs.tic.limit) return std::nullopt;
        return GetTICEntry(tic_index);
    };
    // An upscale keeps the aspect ratio and scales by at most 4: anything else (a 4x4 lookup
    // table, a 120x67 luminance image) is another image the program happens to use.
    const auto upscale_pair = [](const std::optional<Texture::TICEntry>& from,
                                 const std::optional<Texture::TICEntry>& to, bool same_format = true) {
        if (!from || !to || (same_format && from->format != to->format) || from->Address() == 0 ||
            to->Address() == 0 || from->Address() == to->Address() || !from->IsBlockLinear() ||
            !to->IsBlockLinear())
            return false;
        const u64 from_width = from->Width(), from_height = from->Height();
        const u64 to_width = to->Width(), to_height = to->Height();
        const u64 cross_a = to_width * from_height, cross_b = to_height * from_width;
        const bool rgb9e5_to_b10g11r11 = !same_format &&
                                         from->format == Texture::TextureFormat::E5B9G9R9 &&
                                         to->format == Texture::TextureFormat::B10G11R11;
        const bool valid_scale = rgb9e5_to_b10g11r11 ? (to_width >= from_width) : (to_width > from_width);
        return from_width >= 64 && valid_scale && to_width <= from_width * 4 &&
               (cross_a > cross_b ? cross_a - cross_b : cross_b - cross_a) * 32 <= cross_a;
    };
    std::optional<Texture::TICEntry> input = image(0x90), output = image(0xa0);
    const bool starfox_conversion =
        Settings::GetCurrentProgramID() == Common::GameIds::StarFoxProgramId &&
        input && output && input->format == Texture::TextureFormat::R16G16B16A16 &&
        output->format == Texture::TextureFormat::A2B10G10R10 &&
        input->Width() == 1600 && input->Height() == 900 &&
        output->Width() == 1920 && output->Height() == 1080;
    bool have_pair = upscale_pair(input, output, !starfox_conversion);
    bool fortunes_weave = false;
    if (!have_pair) {
        input = image(0x328);
        output = image(0x348);
        fortunes_weave = upscale_pair(input, output);
        have_pair = fortunes_weave;
    }
    bool has_program_handles = false;
    if (!have_pair) {
        // The images the program itself uses: textures it reads and the surface it stores to
        // through cbuf0 handles (Ocarina of Time's gameplay network reads +0xc0, writes +0xd0).
        // The input is the largest read image that the output upscales, the output's format first.
        const auto& [reads, stores] = NativeImageHandles(regs.code_loc.Address());
        has_program_handles = !reads.empty() || !stores.empty();
        input.reset();
        output.reset();
        for (const u32 store : stores) {
            const auto to = image(store);
            for (const bool same_format : {true, false}) {
                for (const u32 read : reads) {
                    const auto from = image(read);
                    if (upscale_pair(from, to, same_format) &&
                        (!input || u64{from->Width()} * from->Height() > u64{input->Width()} * input->Height())) {
                        input = from;
                        output = to;
                    }
                }
                if (input) break;
            }
            if (input) break;
        }
    }
    if (!have_pair && !(has_program_handles && input)) {
        // Named slots holding images of different formats (Orchid's converting pair, from zortos293
        // 0f9b1c31e): the output at least as large as the input, both formats ones the blit takes
        // (else the search goes on, and the generic scan below still runs).
        const auto blittable = [](const Texture::TICEntry& tic, bool as_input) {
            switch (tic.format) {
            case Texture::TextureFormat::A2B10G10R10:
            case Texture::TextureFormat::A8B8G8R8:
            case Texture::TextureFormat::B10G11R11:
            case Texture::TextureFormat::R16G16B16A16:
                return true;
            case Texture::TextureFormat::E5B9G9R9:
                return as_input;
            default:
                return false;
            }
        };
        for (const auto& [from, to] : {std::pair{0x90U, 0xa0U}, {0x328U, 0x348U}, {0x60U, 0x70U}}) {
            const auto in = image(from), out = image(to);
            if (in && out && blittable(*in, true) && blittable(*out, false) &&
                in->Address() != 0 && out->Address() != 0 && in->Address() != out->Address() &&
                in->IsBlockLinear() && out->IsBlockLinear() && in->Width() >= 64 &&
                out->Width() >= in->Width() && out->Height() >= in->Height() &&
                out->Width() <= in->Width() * 4) {
                input = in;
                output = out;
                have_pair = true;
                break;
            }
        }
    }
    if (!have_pair && !has_program_handles && !upscale_pair(input, output, false)) {
        input.reset();
        output.reset();
        for (u32 first = 0x80; first < 0x120 && !input; first += 4) {
            const auto from = memory_manager.Read<u32>(cbuf_address + first) != 0 ? image(first)
                                                                                    : std::nullopt;
            for (u32 second = first + 4; from && second < 0x120; second += 4) {
                if (memory_manager.Read<u32>(cbuf_address + second) == 0) continue;
                const auto to = image(second);
                if (to && to->Width() >= 1024 && upscale_pair(from, to)) {
                    input = from;
                    output = to;
                    break;
                }
            }
        }
    }
    const auto skip = [&](std::string_view reason) {
        static std::unordered_set<GPUVAddr> reported;
        if (reported.insert(regs.code_loc.Address()).second && reported.size() <= 64) {
            LOG_INFO(HW_GPU, "Upscale fallback for program {:#x} skipped: {}", regs.code_loc.Address(),
                     reason);
        }
        return false;
    };
    if (!input || !output) {
        // Describe what was there, so a new game's pair can be told apart from its other images.
        const auto describe = [&](u32 offset) {
            const auto tic = image(offset);
            return tic ? fmt::format(" +{:#x}:{:#x} {}x{} f{:#x}{}", offset, tic->Address(), tic->Width(),
                                     tic->Height(), static_cast<u32>(tic->format.Value()),
                                     tic->IsBlockLinear() ? "" : " pitch")
                       : std::string{};
        };
        std::string reads_text, stores_text, slots_text;
        if (has_program_handles) {
            const auto& [reads, stores] = NativeImageHandles(regs.code_loc.Address());
            for (const u32 read : reads) reads_text += describe(read);
            for (const u32 store : stores) stores_text += describe(store);
        }
        for (u32 offset = 0x60; offset < 0x120; offset += 0x10) slots_text += describe(offset);
        slots_text += describe(0x328) + describe(0x348);
        static std::unordered_set<GPUVAddr> described;
        if (described.insert(regs.code_loc.Address()).second && described.size() <= 32) {
            LOG_INFO(HW_GPU, "Upscale fallback candidates for {:#x}: reads[{} ] stores[{} ] slots[{} ]",
                     regs.code_loc.Address(), reads_text, stores_text, slots_text);
        }
        return skip("no input/output image pair in the program's handles or cbuf0+0x80..0x11c");
    }
    using RTFormat = Tegra::RenderTargetFormat;
    const auto blit_format = [](const Texture::TICEntry& tic) -> std::optional<RTFormat> {
        switch (tic.format) {
        case Texture::TextureFormat::A2B10G10R10: return RTFormat::A2B10G10R10_UNORM;
        case Texture::TextureFormat::A8B8G8R8:
            return tic.r_type == Texture::ComponentType::UNORM && tic.srgb_conversion
                       ? RTFormat::A8B8G8R8_SRGB
                       : RTFormat::A8B8G8R8_UNORM;
        case Texture::TextureFormat::B10G11R11: return RTFormat::B10G11R11_FLOAT;
        case Texture::TextureFormat::R16G16B16A16: return RTFormat::R16G16B16A16_FLOAT;
        default: return std::nullopt;
        }
    };
    // E5B9G9R9 (Ocarina of Time's gameplay frame) has no 2D surface format: the blit reads it as a
    // 32-bit placeholder surface and the texture cache samples it as E5B9G9R9.
    const bool shared_exponent_input = input->format == Texture::TextureFormat::E5B9G9R9;
    if ((!blit_format(*input) && !shared_exponent_input) || !blit_format(*output)) {
        return skip(fmt::format("formats {} -> {}", static_cast<u32>(input->format.Value()),
                                static_cast<u32>(output->format.Value())));
    }
    const auto surface = [&](const Texture::TICEntry& tic) {
        Fermi2D::Surface result{};
        result.format = blit_format(tic).value_or(RTFormat::B10G11R11_FLOAT);
        result.linear = Fermi2D::MemoryLayout::BlockLinear;
        result.block_width.Assign(tic.block_width);
        result.block_height.Assign(tic.block_height);
        result.block_depth.Assign(tic.block_depth);
        result.depth = 1;
        result.width = tic.Width();
        result.height = tic.Height();
        result.addr_upper = static_cast<u32>(tic.Address() >> 32);
        result.addr_lower = static_cast<u32>(tic.Address());
        return result;
    };
    // Title 4's program ends by decoding its result from sRGB to linear (the 0.04045 threshold
    // and the 2.4 exponent as half-precision immediates of HSETP2 and HMUL2). The copy of its
    // sRGB input left the frame gamma-encoded twice, washed out: decode in the copy when the
    // program does.
    static std::unordered_map<GPUVAddr, bool> decodes_srgb;
    const GPUVAddr program = regs.code_loc.Address();
    const auto [known, inserted] = decodes_srgb.try_emplace(program, false);
    if (inserted) {
        bool threshold = false, exponent = false;
        std::array<u32, 0x400> block{};
        for (u64 offset = 0; offset < 0x20000 && !(threshold && exponent); offset += sizeof(block)) {
            if (!memory_manager.IsFullyMappedRange(program + offset, sizeof(block))) break;
            memory_manager.ReadBlock(program + offset, block.data(), sizeof(block));
            for (size_t word = 0; word < block.size(); word += 4) {
                const u32 opcode = block[word] & 0xfff;
                threshold |= opcode == 0x434 && block[word + 1] == 0x292d292d;
                exponent |= opcode == 0x832 && block[word + 1] == 0x40cc40cc;
            }
        }
        known->second = threshold && exponent;
        LOG_INFO(HW_GPU, "Upscale fallback for program {:#x}: {}", program,
                 known->second ? "decodes sRGB like the program" : "plain copy");
    }
    Fermi2D::Config config{
        .operation = (shared_exponent_input && output->format == Texture::TextureFormat::B10G11R11)
                         ? Fermi2D::Operation::SrcCopySquare
                     : known->second ? Fermi2D::Operation::SrcCopySrgbToLinear
                                     : Fermi2D::Operation::SrcCopy,
        .filter = Fermi2D::Filter::Bilinear,
        .must_accelerate = true,
        .dst_x0 = 0,
        .dst_y0 = 0,
        .dst_x1 = static_cast<s32>(output->Width()),
        .dst_y1 = static_cast<s32>(output->Height()),
        .src_x0 = 0,
        .src_y0 = 0,
        .src_x1 = static_cast<s32>(input->Width()),
        .src_y1 = static_cast<s32>(input->Height()),
    };
    // Pokemon Legends: Z-A renders at a dynamic resolution into the top-left corner of its
    // network input. The final network program's cbuf0 holds the render size in output pixels
    // (height at +0x394, width at +0x39c); blit only that corner so the frame fills the screen.
    bool za_temporal = false;
    if (Common::GameIds::IsPokemonZA(Settings::GetCurrentProgramID())) {
        std::vector<u32> words;
        if (ReadConstBufferWords(0, words) && words.size() > 0x39c / 4) {
            const u32 render_h = words[0x394 / 4], render_w = words[0x39c / 4];
            const u32 out_w = output->Width(), out_h = output->Height();
            const bool plausible = render_w >= 64 && render_h >= 64 && render_w <= out_w &&
                                   render_h <= out_h &&
                                   std::abs(double(render_w) / render_h - double(out_w) / out_h) < 0.1;
            static u64 last_za{~0ULL};
            static u32 logged_za{};
            bool scene_source = false;
            if (plausible) {
                // The network's own input is pre-exposed (multiplied by the 1x1 exposure the
                // program also reads); its output is not. The program also samples the scene
                // colour before exposure, at output size with the frame in its top-left corner:
                // copy that corner, which needs no exposure correction.
                const auto& [z_reads, z_stores] = NativeImageHandles(regs.code_loc.Address());
                for (const u32 read : z_reads) {
                    const auto tic = image(read);
                    if (tic && tic->Address() != 0 && tic->Address() != output->Address() &&
                        tic->Width() == out_w && tic->Height() == out_h &&
                        tic->format == output->format && tic->IsBlockLinear()) {
                        input = tic;
                        scene_source = true;
                        break;
                    }
                }
                // The game's own output is the corner of the target at +0x35c/+0x358 (1920x1080
                // in a 2560x1440 image); the passes after the network only read that corner.
                if (words.size() > 0x35c / 4) {
                    const u32 dst_h = words[0x358 / 4], dst_w = words[0x35c / 4];
                    if (dst_w >= render_w && dst_h >= render_h && dst_w <= out_w && dst_h <= out_h) {
                        config.dst_x1 = static_cast<s32>(dst_w);
                        config.dst_y1 = static_cast<s32>(dst_h);
                    }
                }
                if (scene_source) {
                    config.src_x1 = static_cast<s32>(render_w);
                    config.src_y1 = static_cast<s32>(render_h);
                    za_temporal = za_dlss_seen && za_render_w == render_w &&
                                  za_render_h == render_h;
                    // The metering pass (cbuf3 +0x334/+0x338 thresholds 0.1/0.8) runs a feedback
                    // loop that collapses when the measured luminance stays under 0.1: the
                    // network's output is brighter than the scene colour, so scale it up.
                    if (std::getenv("EDEN_NX2_ZA_SCALE")) {
                        config.operation = Fermi2D::Operation::SrcCopyScaled;
                    }
                } else {
                    config.src_x1 = static_cast<s32>((u64{render_w} * input->Width() + out_w / 2) / out_w);
                    config.src_y1 = static_cast<s32>((u64{render_h} * input->Height() + out_h / 2) / out_h);
                }
            }
            const u64 key_za = (u64{render_w} << 32) | render_h | (u64{plausible} << 63);
            if (key_za != last_za && logged_za++ < 400) {
                last_za = key_za;
                LOG_INFO(HW_GPU, "Z-A upscale: render {}x{} of output {}x{}{} -> source {:#x} {}x{} of {}x{}{}",
                         render_w, render_h, out_w, out_h, plausible ? "" : " (ignored)",
                         input->Address(), config.src_x1, config.src_y1, input->Width(),
                         input->Height(), scene_source ? " (scene colour)" : " (pre-exposed input)");
                LOG_INFO(HW_GPU, "Z-A upscale: destination {}x{}", config.dst_x1, config.dst_y1);
            }
        }
    }
    // Debug: does the input hold anything? Download it once and count non-zero words.
    static const u32 sample_at = [] {
        const char* value = std::getenv("EDEN_NX2_SAMPLE_AT");
        return value ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : ~0U;
    }();
    if (static u32 sampled{}; sample_at != ~0U && sampled++ == sample_at) {
        const auto sample = [&](const Texture::TICEntry& tic) {
            const u64 size = u64{tic.Width()} * tic.Height() * 4;
            if (const auto device = memory_manager.GpuToCpuAddress(tic.Address())) {
                rasterizer->FlushRegion(*device, size, VideoCommon::CacheType::All);
            }
            u32 nonzero{}, samples{};
            u64 sum{};
            for (u64 offset = 0; offset < size; offset += 4096 + 4) {
                const u32 word = memory_manager.Read<u32>(tic.Address() + offset);
                ++samples;
                nonzero += word != 0;
                sum += (word & 0x3ff) + ((word >> 10) & 0x3ff) + ((word >> 20) & 0x3ff);
            }
            LOG_INFO(HW_GPU, "Upscale fallback image {:#x}: {}/{} sampled words non-zero, mean channel {}",
                     tic.Address(), nonzero, samples, samples ? sum / (samples * 3) : 0);
        };
        sample(*input);
        sample(*output);
        // Every 2560x1440 target the in-game passes draw to (from EDEN_NX2_RT_TRACE).
        for (const GPUVAddr address : {0x8116a03000ULL, 0x8117ae5000ULL, 0x8114b62000ULL,
                                       0x8115a63000ULL, 0x8117904000ULL, 0x8114a02000ULL}) {
            Texture::TICEntry fake = *input;
            const u64 size = 2560ULL * 1440 * 4;
            if (const auto device = memory_manager.GpuToCpuAddress(address)) {
                rasterizer->FlushRegion(*device, size, VideoCommon::CacheType::All);
            }
            u32 nonzero{}, samples{}, distinct{};
            u32 last{};
            for (u64 offset = 0; offset < size; offset += 4096 + 4) {
                const u32 word = memory_manager.Read<u32>(address + offset);
                ++samples;
                nonzero += word != 0;
                distinct += word != last;
                last = word;
            }
            LOG_INFO(HW_GPU, "Upscale fallback target {:#x}: {}/{} non-zero, {} changes", address, nonzero,
                     samples, distinct);
            (void)fake;
        }
    }
    auto source = surface(*input);
    if (shared_exponent_input) {
        source.format = RTFormat::B10G11R11_FLOAT; // same size per texel, replaced below
    }
    // EDEN_NX2_UPSCALE_SOURCE=<gpu address>: blit from another same-sized image (debug aid).
    if (static const u64 override_source = [] {
            const char* value = std::getenv("EDEN_NX2_UPSCALE_SOURCE");
            return value ? std::strtoull(value, nullptr, 16) : 0ULL;
        }();
        override_source != 0) {
        source.addr_upper = static_cast<u32>(override_source >> 32);
        source.addr_lower = static_cast<u32>(override_source);
        if (const char* value = std::getenv("EDEN_NX2_UPSCALE_SOURCE_FORMAT")) {
            source.format = static_cast<RTFormat>(std::strtoul(value, nullptr, 16));
        }
    }
    // Fortune's Weave: a temporal upscale along its motion vectors that undoes this frame's camera
    // jitter (both from the frame's first DLSS pass) and accumulates the frames as DLSS would.
    // EDEN_NX2_TEMPORAL_UPSCALE=0 blits instead.
    const auto upscale_temporally = [&] {
        static const bool enabled = [] {
            const char* value = std::getenv("EDEN_NX2_TEMPORAL_UPSCALE");
            return value == nullptr || std::string_view{value} != "0";
        }();
        if (!fortunes_weave || !enabled || !dlss_motion_vectors ||
            dlss_motion_color != input->Address())
            return false;
        Fermi2D::Surface motion = surface(*dlss_motion_vectors);
        motion.format = RTFormat::R16G16_FLOAT;
        return rasterizer->AccelerateTemporalUpscale(source, surface(*output), motion,
                                                     dlss_depth ? &*dlss_depth : nullptr,
                                                     dlss_jitter, {1.0f, 1.0f});
    };
    if (shared_exponent_input) {
        VideoCommon::g_blit_source_format = VideoCore::Surface::PixelFormat::E5B9G9R9_FLOAT;
    }
    // Pokemon Z-A: the same temporal upscale, on the corners its dynamic resolution fills.
    const auto upscale_za = [&] {
        static const bool enabled = [] {
            const char* value = std::getenv("EDEN_NX2_TEMPORAL_UPSCALE");
            return value == nullptr || std::string_view{value} != "0";
        }();
        if (!enabled || !za_temporal || !za_motion_vectors) return false;
        static const f32 mv_sign = [] {
            const char* value = std::getenv("EDEN_NX2_ZA_MV_SIGN");
            return value ? static_cast<f32>(std::strtod(value, nullptr)) : 1.0f;
        }();
        static const f32 jitter_sign = [] {
            const char* value = std::getenv("EDEN_NX2_ZA_JITTER_SIGN");
            return value ? static_cast<f32>(std::strtod(value, nullptr)) : 1.0f;
        }();
        Fermi2D::Surface motion = surface(*za_motion_vectors);
        motion.format = RTFormat::R16G16_FLOAT;
        const f32 out_w = static_cast<f32>(config.dst_x1), out_h = static_cast<f32>(config.dst_y1);
        VideoCommon::g_temporal_rect = VideoCommon::TemporalRect{
            static_cast<u32>(config.src_x1), static_cast<u32>(config.src_y1),
            static_cast<u32>(config.dst_x1), static_cast<u32>(config.dst_y1)};
        // FSR 3.1 when the depth is known (EDEN_NX2_ZA_FSR=0 keeps the stand-in).
        static const bool use_fsr = [] {
            const char* value = std::getenv("EDEN_NX2_ZA_FSR");
            return value == nullptr || std::string_view{value} != "0";
        }();
        const Texture::TICEntry* const depth = use_fsr && za_depth ? &*za_depth : nullptr;
        const bool ok = rasterizer->AccelerateTemporalUpscale(
            source, surface(*output), motion, depth,
            {za_jitter[0] * jitter_sign, za_jitter[1] * jitter_sign},
            {mv_sign * za_motion_scale[0] / out_w, mv_sign * za_motion_scale[1] / out_h});
        VideoCommon::g_temporal_rect.reset();
        return ok;
    };
    const bool done = upscale_temporally() || upscale_za() ||
                      rasterizer->AccelerateSurfaceCopy(source, surface(*output), config);
    VideoCommon::g_blit_source_format.reset();
    if (static u32 checked{}; checked++ == sample_at) {
        const u64 size = u64{output->Width()} * output->Height() * 4;
        if (const auto device = memory_manager.GpuToCpuAddress(output->Address())) {
            rasterizer->FlushRegion(*device, size, VideoCommon::CacheType::All);
        }
        u32 nonzero{}, samples{}, changes{}, last{};
        for (u64 offset = 0; offset < size; offset += 4096 + 4) {
            const u32 word = memory_manager.Read<u32>(output->Address() + offset);
            ++samples;
            nonzero += word != 0;
            changes += word != last;
            last = word;
        }
        LOG_INFO(HW_GPU, "Upscale fallback output after blit: {}/{} non-zero, {} changes", nonzero, samples,
                 changes);
    }
    // Debug: trace the draws that follow one upscale (EDEN_NX2_RT_TRACE_AFTER_UPSCALE).
    static const u32 trace_at = [] {
        const char* value = std::getenv("EDEN_NX2_TRACE_AFTER_UPSCALE");
        return value ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 30U;
    }();
    if (static u32 count{}; ++count == trace_at) g_nx2_trace_draws_after_upscale = 40;
    // Once per program and image pair (gameplay brings programs and targets the title has not).
    static std::set<std::tuple<GPUVAddr, GPUVAddr, GPUVAddr>> logged;
    if (logged.emplace(program, input->Address(), output->Address()).second && logged.size() <= 64) {
        LOG_INFO(HW_GPU, "Upscale fallback {:#x}: {:#x} {}x{} block {}/{}/{} -> {:#x} {}x{} block {}/{}/{} levels {}: {}",
                 program, input->Address(), input->Width(), input->Height(), input->block_width.Value(),
                 input->block_height.Value(), input->block_depth.Value(), output->Address(),
                 output->Width(), output->Height(), output->block_width.Value(),
                 output->block_height.Value(), output->block_depth.Value(), output->max_mip_level.Value(),
                 done ? "blitted" : "not accelerated");
    }
    return done;
}

bool KeplerCompute::ReadConstBufferWords(u32 slot, std::vector<u32>& words) const {
    words.clear();
    const auto& cbuf = launch_description.const_buffer_config[slot];
    const GPUVAddr address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const u32 size = (std::min)(static_cast<u32>(cbuf.size.Value()), 0x2000U);
    if (address == 0 || size < sizeof(u32) || !memory_manager.IsFullyMappedRange(address, size)) {
        return false;
    }
    words.resize(size / sizeof(u32));
    memory_manager.ReadBlockUnsafe(address, words.data(), words.size() * sizeof(u32));
    return true;
}

namespace {
bool PhotoUpscaleEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_PHOTO_UPSCALE");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

std::optional<Tegra::RenderTargetFormat> ColorRenderFormat(Texture::TextureFormat format) {
    using RTFormat = Tegra::RenderTargetFormat;
    switch (format) {
    case Texture::TextureFormat::A2B10G10R10: return RTFormat::A2B10G10R10_UNORM;
    case Texture::TextureFormat::A8B8G8R8: return RTFormat::A8B8G8R8_UNORM;
    case Texture::TextureFormat::B10G11R11: return RTFormat::B10G11R11_FLOAT;
    case Texture::TextureFormat::R16G16B16A16: return RTFormat::R16G16B16A16_FLOAT;
    default: return std::nullopt;
    }
}

Fermi2D::Surface BlockLinearSurface(const Texture::TICEntry& tic, Tegra::RenderTargetFormat format) {
    Fermi2D::Surface result{};
    result.format = format;
    result.linear = Fermi2D::MemoryLayout::BlockLinear;
    result.block_width.Assign(tic.block_width);
    result.block_height.Assign(tic.block_height);
    result.block_depth.Assign(tic.block_depth);
    result.depth = 1;
    result.width = tic.Width();
    result.height = tic.Height();
    result.addr_upper = static_cast<u32>(tic.Address() >> 32);
    result.addr_lower = static_cast<u32>(tic.Address());
    return result;
}

constexpr u32 PHOTO_UPSCALE_WATCH_DISPATCHES = 64;
} // Anonymous namespace

// Mario Kart World docked draws its photo mode at 2560x1440 and upscales it to 3840x2160 with a
// network of tensor-core passes. Without it the 4K image stays empty and only the UI drawn over it
// shows. The first rejected pass of an evaluation starts a window of dispatches in which a pass
// with both images in its constant buffers has its result replaced by a blit of one to the other.
void KeplerCompute::FollowPhotoUpscale() {
    if (PhotoUpscaleEnabled() && photo_upscale.window_left == 0) {
        photo_upscale.window_left = PHOTO_UPSCALE_WATCH_DISPATCHES;
        ++photo_upscale.evaluations;
    }
}

bool KeplerCompute::UpscaleFromConstBuffers() {
    auto& watch = photo_upscale;
    if (!PhotoUpscaleEnabled() || watch.window_left == 0) {
        return false;
    }
    const GPUVAddr program = regs.code_loc.Address();
    // Once the pass that has both images is known, only it is looked at, at the same places; until
    // then every constant buffer is searched, for a few evaluations.
    const bool known = watch.output_program != 0;
    if ((known && program != watch.output_program) || (!known && watch.evaluations > 6)) {
        return false;
    }
    --watch.window_left;
    struct Image {
        Texture::TICEntry tic;
        u32 slot;
        u32 offset;
    };
    std::vector<Image> images;
    std::vector<u32> words;
    const auto add = [&](u32 slot, u32 offset, u32 word) {
        const u32 tic_index = word & 0xfffff;
        if (word == 0 || tic_index == 0 || tic_index > regs.tic.limit) {
            return;
        }
        const auto tic = GetTICEntry(tic_index);
        const bool plain_2d = tic.texture_type == Texture::TextureType::Texture2D ||
                              tic.texture_type == Texture::TextureType::Texture2DNoMipmap;
        if (!plain_2d || tic.Address() == 0 || !tic.IsBlockLinear() || tic.Width() < 1280 ||
            !ColorRenderFormat(tic.format) ||
            std::ranges::any_of(images, [&](const auto& image) {
                return image.tic.Address() == tic.Address();
            })) {
            return;
        }
        images.push_back({tic, slot, offset});
    };
    if (known) {
        if (ReadConstBufferWords(watch.slot, words)) {
            for (const u32 offset : {watch.input_offset, watch.output_offset}) {
                if (offset / sizeof(u32) < words.size()) {
                    add(watch.slot, offset, words[offset / sizeof(u32)]);
                }
            }
        }
    } else {
        std::unordered_set<u32> tried;
        for (u32 slot = 0; slot < NumConstBuffers; ++slot) {
            if (!ReadConstBufferWords(slot, words)) {
                continue;
            }
            for (u32 i = 0; i < words.size(); ++i) {
                if (tried.insert(words[i]).second) {
                    add(slot, i * sizeof(u32), words[i]);
                }
            }
        }
    }
    for (const auto& from : images) {
        for (const auto& to : images) {
            // The same picture at 1.5 times the size (2560x1440 to 3840x2160).
            if (to.tic.Width() * 2 != from.tic.Width() * 3 ||
                to.tic.Height() * 2 != from.tic.Height() * 3) {
                continue;
            }
            const Fermi2D::Config config{
                .operation = Fermi2D::Operation::SrcCopy,
                .filter = Fermi2D::Filter::Bilinear,
                .must_accelerate = true,
                .dst_x0 = 0,
                .dst_y0 = 0,
                .dst_x1 = static_cast<s32>(to.tic.Width()),
                .dst_y1 = static_cast<s32>(to.tic.Height()),
                .src_x0 = 0,
                .src_y0 = 0,
                .src_x1 = static_cast<s32>(from.tic.Width()),
                .src_y1 = static_cast<s32>(from.tic.Height()),
            };
            const bool done = rasterizer->AccelerateSurfaceCopy(
                BlockLinearSurface(from.tic, *ColorRenderFormat(from.tic.format)),
                BlockLinearSurface(to.tic, *ColorRenderFormat(to.tic.format)), config);
            if (from.tic.Address() != watch.last_input || to.tic.Address() != watch.last_output) {
                watch.last_input = from.tic.Address();
                watch.last_output = to.tic.Address();
                LOG_INFO(HW_GPU,
                         "Photo upscale: program {:#x} cbuf{}+{:#x} {:#x} {}x{} format {:#x} "
                         "-> cbuf{}+{:#x} {:#x} {}x{} format {:#x}: {}",
                         program, from.slot, from.offset,
                         from.tic.Address(), from.tic.Width(), from.tic.Height(),
                         static_cast<u32>(from.tic.format.Value()), to.slot, to.offset,
                         to.tic.Address(), to.tic.Width(), to.tic.Height(),
                         static_cast<u32>(to.tic.format.Value()), done ? "blitted" : "not accelerated");
            }
            if (done) {
                if (!known && from.slot == to.slot) {
                    watch.output_program = program;
                    watch.slot = from.slot;
                    watch.input_offset = from.offset;
                    watch.output_offset = to.offset;
                }
                watch.window_left = 0;
                return true;
            }
        }
    }
    return false;
}

// Star Fox's docked cutscenes run a 10-pass tensor-core network at the frame's own size (1920x1080)
// on the scene image before the final draw tonemaps its output. Its passes hold the network's
// RGBA16F accumulation and output images, both the frame's size (cbuf0+0x1a0 and +0x350 in the
// last pass of version 1.0.0). With the network skipped the output stays empty and only the UI
// drawn later shows (and the photo upscale above blitted an unrelated 1280x720 image of the pass
// as if it were a 2560x1440 upscale). Copy the scene image, the float colour target of the
// frame's latest depth-tested draw, into those images instead. Copying the accumulation image
// into the output feeds the history back into itself and blows out to white.
bool KeplerCompute::CopySceneForStarFoxCutsceneNetwork() {
    if (Settings::GetCurrentProgramID() != Common::GameIds::StarFoxProgramId) {
        return false;
    }
    if (!(launch_description.const_buffer_enable_mask & 1)) {
        return false;
    }
    const GPUVAddr scene_address = g_nx2_scene_target.load(std::memory_order_relaxed);
    const u64 scene_size = g_nx2_scene_target_size.load(std::memory_order_relaxed);
    const u32 scene_width = static_cast<u32>(scene_size >> 32);
    const u32 scene_height = static_cast<u32>(scene_size);
    if (scene_address == 0 || scene_width < 1280) {
        return false;
    }
    // The pass's frame-sized RGBA16F images: the network's output, and its accumulation image
    // (overwritten every frame as well, so it can't feed back). A pass with a larger image is an
    // upscale (1600x900 -> 1920x1080 handheld, 1920x1080 -> 3840x2160 docked) and is left to
    // UpscaleInsteadOfNativeProgram.
    std::vector<u32> words;
    if (!ReadConstBufferWords(0, words)) {
        return false;
    }
    const auto tic_of = [&](u32 word) -> std::optional<Texture::TICEntry> {
        const u32 tic_index = word & 0xfffff;
        if (word == 0 || tic_index == 0 || tic_index > regs.tic.limit) return std::nullopt;
        return GetTICEntry(tic_index);
    };
    const auto [reads, stores] = NativeImageHandles(regs.code_loc.Address());
    for (const auto* handles : {&reads, &stores}) {
        for (const u32 offset : *handles) {
            if (offset / sizeof(u32) >= words.size()) continue;
            const auto tic = tic_of(words[offset / sizeof(u32)]);
            if (tic && (tic->Width() > scene_width || tic->Height() > scene_height)) {
                return false;
            }
        }
    }
    std::vector<Texture::TICEntry> outputs;
    for (const u32 word : words) {
        const auto found = tic_of(word);
        if (!found) continue;
        const auto& tic = *found;
        const bool plain_2d = tic.texture_type == Texture::TextureType::Texture2D ||
                              tic.texture_type == Texture::TextureType::Texture2DNoMipmap;
        if (!plain_2d || tic.Address() == 0 || !tic.IsBlockLinear()) continue;
        if (tic.format == Texture::TextureFormat::R16G16B16A16 && tic.Width() == scene_width &&
            tic.Height() == scene_height && tic.Address() != scene_address &&
            std::ranges::none_of(outputs, [&](const auto& other) { return other.Address() == tic.Address(); })) {
            outputs.push_back(tic);
        }
    }
    if (outputs.empty()) {
        return false;
    }
    // The scene image's own texture entry gives its format and block layout.
    static GPUVAddr cached_address{};
    static u32 cached_index{};
    std::optional<Texture::TICEntry> scene;
    const auto matches = [&](const Texture::TICEntry& tic) {
        return tic.Address() == scene_address && tic.IsBlockLinear() &&
               tic.Width() == scene_width && tic.Height() == scene_height &&
               ColorRenderFormat(tic.format).has_value();
    };
    if (cached_address == scene_address && cached_index != 0 && cached_index <= regs.tic.limit) {
        if (const auto tic = GetTICEntry(cached_index); matches(tic)) scene = tic;
    }
    for (u32 index = 1; !scene && index <= regs.tic.limit && index < 0x10000; ++index) {
        if (const auto tic = GetTICEntry(index); matches(tic)) {
            scene = tic;
            cached_address = scene_address;
            cached_index = index;
        }
    }
    if (!scene) {
        return false;
    }
    const Fermi2D::Config config{
        .operation = Fermi2D::Operation::SrcCopy,
        .filter = Fermi2D::Filter::Point,
        .must_accelerate = true,
        .dst_x0 = 0,
        .dst_y0 = 0,
        .dst_x1 = static_cast<s32>(scene_width),
        .dst_y1 = static_cast<s32>(scene_height),
        .src_x0 = 0,
        .src_y0 = 0,
        .src_x1 = static_cast<s32>(scene_width),
        .src_y1 = static_cast<s32>(scene_height),
    };
    const auto source = BlockLinearSurface(*scene, *ColorRenderFormat(scene->format));
    bool done = true;
    for (const auto& output : outputs) {
        const bool copied = rasterizer->AccelerateSurfaceCopy(
            source, BlockLinearSurface(output, *ColorRenderFormat(output.format)), config);
        done = done && copied;
        static std::set<std::pair<GPUVAddr, GPUVAddr>> logged;
        if (logged.emplace(regs.code_loc.Address(), output.Address()).second && logged.size() <= 32) {
            LOG_INFO(HW_GPU, "Star Fox cutscene network {:#x}: scene {:#x} {}x{} -> {:#x}: {}",
                     regs.code_loc.Address(), scene_address, scene_width, scene_height,
                     output.Address(), copied ? "copied" : "not accelerated");
        }
    }
    return done;
}

void KeplerCompute::ProcessLaunch() {
    const GPUVAddr launch_desc_loc = regs.launch_desc_loc.Address();
    memory_manager.ReadBlockUnsafe(launch_desc_loc, &launch_description,
                                   LaunchParams::NUM_LAUNCH_PARAMETERS * sizeof(u32));
    try {
        if (!Nx2TryPostDispatch()) {
            rasterizer->DispatchCompute();
            Nx2NoteSyncDispatch(true);
        }
    } catch (const Shader::Exception& error) {
        Nx2NoteSyncDispatch(false);
        LOG_DEBUG(HW_GPU, "Skipping rejected compute dispatch at {:#x}: {}",
                  regs.code_loc.Address(), error.what());
    }
}

Texture::TICEntry KeplerCompute::GetTICEntry(u32 tic_index) const {
    const GPUVAddr tic_address_gpu{regs.tic.Address() + tic_index * sizeof(Texture::TICEntry)};

    Texture::TICEntry tic_entry;
    memory_manager.ReadBlockUnsafe(tic_address_gpu, &tic_entry, sizeof(Texture::TICEntry));
    return tic_entry;
}

Texture::TSCEntry KeplerCompute::GetTSCEntry(u32 tsc_index) const {
    const GPUVAddr tsc_address_gpu{regs.tsc.Address() + tsc_index * sizeof(Texture::TSCEntry)};

    Texture::TSCEntry tsc_entry;
    memory_manager.ReadBlockUnsafe(tsc_address_gpu, &tsc_entry, sizeof(Texture::TSCEntry));
    return tsc_entry;
}

// Split GPU thread with macros on its front half (gpu_split.h, EDEN_NX2_SPLIT=2): the front
// runs compute macros against its own copy of the native registers (which hold the last value
// written to each, on the back too) and loads and binds the compute macro code itself.
struct KeplerCompute::FrontState {
    std::array<u32, 0x1000> registers{};
    std::optional<u32> executing_macro;
    std::vector<u32> parameters;
    bool compute_uploaded{};
    u32 bind_pointer{};
    MacroEngine* macro{}; ///< Without a native context: the one macro engine
    /// EDEN_NX2_PREDICT_QMD=1: a shadow of the back's QMD scheduler, fed the same launches in the
    /// same order, that announces the plain releases the back will write (Mario Kart World waits
    /// on them ~1300 times a second; each wait drained the back).
    Tegra::NativeQmdScheduler qmd;
    /// The inline QMDs sent (method 0x107) by address: the back writes them to memory later.
    std::unordered_map<GPUVAddr, Tegra::NativeQmdScheduler::Descriptor> inline_qmds;
    /// EDEN_NX2_INDIRECT_DISPATCH: the grid address of the macro call being collected.
    std::optional<GPUVAddr> indirect_grid;
    bool indirect_grid_deferred{};
    /// Macro starts checked for the indirect dispatch pattern (1 yes, 2 no), per code generation.
    std::unordered_map<u32, u8> indirect_dispatch_macros;
    u64 indirect_generation{~u64{0}};
};

KeplerCompute::FrontState& KeplerCompute::Front(VideoCommon::GpuSplit& split) {
    if (!front) [[unlikely]] {
        // Copy the back's state and take the macros over while it is idle.
        split.Drain(VideoCommon::DrainSite::FrontStart);
        front = std::make_unique<FrontState>();
        front->registers = native_registers;
        front->executing_macro = native_executing_macro;
        front->parameters = std::move(native_parameters);
        native_parameters.clear();
        native_executing_macro.reset();
        front->compute_uploaded = native_compute_uploaded;
        front->bind_pointer = native_bind_pointer;
        front->macro = native_macro;
        front_macros = true;
    }
    return *front;
}

// As Maxwell3D::ReleaseFront: the split stopped, the engine runs its macros again.
void KeplerCompute::ReleaseFront() {
    native_executing_macro = front->executing_macro;
    native_parameters = std::move(front->parameters);
    native_compute_uploaded = front->compute_uploaded;
    native_bind_pointer = front->bind_pointer;
    native_macro = front->macro;
    front.reset();
    front_macros = false;
    LOG_INFO(HW_GPU, "GPU thread split stopped: compute macros back on the engine");
}

void KeplerCompute::FrontApply(FrontState& fs, u32 method, u32 argument) {
    // As ProcessNativeMethod does with the macro code and bindings.
    if (method == 0x45 || method == 0x47) {
        fs.compute_uploaded = true;
    }
    fs.registers[method] = argument;
    switch (method) {
    case 0x45:
        FrontMacroEngine(fs).ClearCode(argument);
        break;
    case 0x46:
        FrontMacroEngine(fs).AddCode(0, argument);
        break;
    case 0x47:
        fs.bind_pointer = argument;
        break;
    case 0x48: {
        const auto positions = FrontMacroPositions(fs);
        if (fs.bind_pointer < positions.size()) {
            positions[fs.bind_pointer++] = argument;
        } else {
            LOG_ERROR(HW_GPU, "Native compute macro bind out of bounds");
        }
        break;
    }
    default:
        break;
    }
}

MacroEngine& KeplerCompute::FrontMacroEngine(FrontState& fs) {
    if (native_context) {
        return fs.compute_uploaded ? native_context->compute_engine : native_context->engine;
    }
    return *fs.macro;
}

std::span<u32> KeplerCompute::FrontMacroPositions(FrontState& fs) {
    if (native_context) {
        return fs.compute_uploaded ? std::span<u32>{native_context->compute_positions}
                                      : std::span<u32>{native_context->positions};
    }
    return native_macro_positions;
}

void KeplerCompute::FrontCallMethod(Core::System& system, VideoCommon::GpuSplit& split,
                                    u32 method, u32 argument, bool is_last_call,
                                    const GPUVAddr* segment) {
    auto& fs = Front(split);
    if (method >= fs.registers.size()) {
        split.Method(this, method, argument, is_last_call, segment);
        return;
    }
    if (method >= 0xe00) {
        if (!fs.executing_macro) {
            if (method & 1) {
                LOG_ERROR(HW_GPU, "Native compute macro starts on argument method");
                return;
            }
            fs.executing_macro = method;
        }
        fs.parameters.push_back(argument);
        if (is_last_call) {
            FrontRunMacro(system, split, fs);
        }
        return;
    }
    FrontApply(fs, method, argument);
    split.Method(this, method, argument, is_last_call, segment, FrontEffect(method));
    FrontNoteWrites(split, fs, method);
}

VideoCommon::SplitWriteTracker::Effect KeplerCompute::FrontEffect(u32 method) const {
    using Effect = VideoCommon::SplitWriteTracker::Effect;
    if (method < native_plain_methods.size() && native_plain_methods[method]) {
        return Effect::None;
    }
    switch (method) {
    case 0x45:
    case 0x46:
    case 0x47:
    case 0x48:
        return Effect::None; // Macros: loaded and bound by the front
    case 0xae:
    case 0xaf:
    case 0xb0:
    case 0x107:
        return Effect::Gpu; // QMD launches and the semaphore releases after them
    case 0x6c3:
        return VideoCommon::GpuSplit::AcquireKnownReleaseEnabled() ? Effect::None : Effect::Gpu;
    case KEPLER_COMPUTE_REG_INDEX(exec_upload):
    case KEPLER_COMPUTE_REG_INDEX(data_upload):
        return Effect::Data;
    default:
        return Effect::Unknown;
    }
}

void KeplerCompute::FrontNoteWrites(VideoCommon::GpuSplit& split, FrontState& fs, u32 method) {
    static const bool predict_qmd = [] {
        const char* value = std::getenv("EDEN_NX2_PREDICT_QMD");
        return value != nullptr && value[0] == '1';
    }();
    const bool inline_launch = method == 0x107;
    if (predict_qmd && !Common::Nx2Try::Off(Common::Nx2Try::PredictQmd) &&
        (method == 0xae || method == 0xaf || method == 0xb0 || inline_launch) &&
        VideoCommon::GpuSplit::AcquireKnownReleaseEnabled()) {
        GPUVAddr qmd_address;
        u32 argument;
        if (inline_launch) {
            // The back writes the inline QMD (registers 0xc8-0x107) to memory, then launches it
            // through action 3 unless it only stores it (ProcessNativeMethod).
            qmd_address = ((GPUVAddr{fs.registers[0xc6]} << 32) | fs.registers[0xc7]) << 8;
            split.NoteWrite(memory_manager, qmd_address, 256,
                            VideoCommon::GpuSplit::WriteKind::Other);
            Tegra::NativeQmdScheduler::Descriptor descriptor;
            std::memcpy(descriptor.data(), fs.registers.data() + 0xc8, sizeof(descriptor));
            if (fs.inline_qmds.size() >= 512) {
                fs.inline_qmds.clear();
            }
            fs.inline_qmds[qmd_address] = descriptor;
            if (!((fs.registers[0xa7] & (1U << 24)) || !(fs.registers[0xcc] & (1U << 12)))) {
                return;
            }
            argument = 3;
        } else {
            argument = fs.registers[method];
            // The back ignores these (ProcessNativeMethod).
            if (method == 0xae || (method == 0xaf && !(argument & 2)) ||
                (method == 0xb0 && ((argument & 15) == 0 || (argument & 15) == 1))) {
                return;
            }
            qmd_address = GPUVAddr{fs.registers[0xad]} << 8;
        }
        bool stale = false; // a QMD the back has yet to write, and no inline copy of it
        const auto read = [&](u64 address, Tegra::NativeQmdScheduler::Descriptor& descriptor) {
            if (!memory_manager.IsFullyMappedRange(address, sizeof(descriptor))) return false;
            const auto device = memory_manager.GpuToCpuAddress(address);
            const bool pending = !device || split.ReadTarget(*device, *device + sizeof(descriptor)) >
                                                split.ConsumedNow();
            if (pending) {
                if (const auto it = fs.inline_qmds.find(address); it != fs.inline_qmds.end()) {
                    descriptor = it->second;
                    return true;
                }
                stale = true;
            }
            memory_manager.ReadBlockUnsafe(address, descriptor.data(), sizeof(descriptor));
            return true;
        };
        static std::array<u64, 5> counts{}; // plain, max, reduction/other, stale, asynchronous
        const auto release = [&](u64 address, u32 payload, u32 flags) {
            const bool one_word = (flags >> 30) == 1;
            const u64 size = one_word ? 4 : 16;
            if (!memory_manager.IsFullyMappedRange(address, size)) return false;
            if (stale) {
                ++counts[3];
                return true;
            }
            if ((flags & (1U << 26)) == 0 && (flags & (1U << 19)) != 0 && one_word) {
                ++counts[1];
                split.NoteMaxRelease(memory_manager, address, payload);
                return true;
            }
            if ((flags & (1U << 26)) != 0 && ((flags >> 20) & 7) == 0 && one_word) {
                // An ADD reduction: counted towards the word's lower bound.
                if (const auto device = memory_manager.GpuToCpuAddress(address)) {
                    ++counts[2];
                    Tegra::Nx2ReductionCounters::Get().Queue(*device, payload);
                }
                return true;
            }
            if ((flags & ((1U << 26) | (1U << 19))) != 0) {
                return true;
            }
            if (!VideoCommon::GpuSplit::PayloadReleaseSynchronous(one_word)) {
                ++counts[4];
                split.NoteRelease(memory_manager, address, size, payload, false);
                return true;
            }
            ++counts[0];
            split.NoteRelease(memory_manager, address, size, payload, true);
            return true;
        };
        static u64 signals{};
        if (++signals % 4096 == 0) {
            LOG_INFO(HW_GPU,
                     "QMD release prediction: {} plain, {} max, {} add reductions, {} stale, {} "
                     "asynchronous",
                     counts[0], counts[1], counts[2], counts[3], counts[4]);
        }
        fs.qmd.UseShadowTable();
        static_cast<void>(fs.qmd.Signal(qmd_address, argument, read, release,
                                        [](const Tegra::NativeQmdScheduler::Descriptor&) {
                                            return true;
                                        }));
        return;
    }
    if (method == 0x107) {
        // An inline QMD is written to memory before it launches.
        const GPUVAddr qmd = ((GPUVAddr{fs.registers[0xc6]} << 32) | fs.registers[0xc7]) << 8;
        split.NoteWrite(memory_manager, qmd, 256, VideoCommon::GpuSplit::WriteKind::Other);
    } else if (method == 0x6c3) {
        const GPUVAddr address =
            (GPUVAddr{fs.registers[0x6c0] & 0x1ffffff} << 32) | fs.registers[0x6c1];
        const u32 control = fs.registers[0x6c3];
        if (!VideoCommon::GpuSplit::AcquireKnownReleaseEnabled()) {
            split.NoteWrite(memory_manager, address, 16, VideoCommon::GpuSplit::WriteKind::Other);
            return;
        }
        const u32 operation = control & 3;
        const bool payload = address != 0 && (operation == 0 || operation == 2) &&
                             (control & (1U << 3)) == 0;
        split.NoteRelease(memory_manager, address, (control & (1U << 28)) != 0 ? 4 : 16,
                          fs.registers[0x6c2],
                          payload && VideoCommon::GpuSplit::PayloadReleaseSynchronous(
                                         (control & (1U << 28)) != 0));
    }
}

void KeplerCompute::FrontCallMultiMethod(Core::System& system, VideoCommon::GpuSplit& split,
                                         u32 method, const u32* base_start, u32 amount,
                                         u32 methods_pending, const GPUVAddr* segment) {
    auto& fs = Front(split);
    if (method >= 0xe00 && method < fs.registers.size()) {
        if (!fs.executing_macro) {
            if (method & 1) {
                LOG_ERROR(HW_GPU, "Native compute macro starts on argument method");
                return;
            }
            fs.executing_macro = method;
        }
        fs.parameters.insert(fs.parameters.end(), base_start, base_start + amount);
        if (amount >= methods_pending) {
            FrontRunMacro(system, split, fs);
        }
        return;
    }
    if (method >= fs.registers.size() || amount == 0) {
        split.MultiMethod(this, method, base_start, amount, methods_pending, segment);
        return;
    }
    for (u32 i = 0; i < amount; ++i) {
        FrontApply(fs, method, base_start[i]);
    }
    split.MultiMethod(this, method, base_start, amount, methods_pending, segment,
                      FrontEffect(method));
    FrontNoteWrites(split, fs, method);
    if (method == 0x6c3 && amount > 1 &&
        VideoCommon::GpuSplit::AcquireKnownReleaseEnabled()) {
        const GPUVAddr address =
            (GPUVAddr{fs.registers[0x6c0] & 0x1ffffff} << 32) | fs.registers[0x6c1];
        if (const auto device = memory_manager.GpuToCpuAddress(address)) {
            split.NoteAsyncWrite(*device, 16);
        }
    }
}

bool KeplerCompute::FrontTakeIndirectGrid(u32 method, GPUVAddr address) {
#ifdef ARCHITECTURE_x86_64
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_INDIRECT_DISPATCH");
        return value != nullptr && (value[0] == '1' || value[0] == '2');
    }();
    if (!enabled || Common::Nx2Try::Off(Common::Nx2Try::IndirectDispatch) || !front_macros ||
        front == nullptr || method < 0xe00 || (method & 1) != 0) {
        return false;
    }
    FrontState& fs = *front;
    if (fs.executing_macro || !fs.parameters.empty() || (address & 3) != 0) {
        return false;
    }
    const auto positions = FrontMacroPositions(fs);
    if (positions.empty()) {
        return false;
    }
    const u32 start = positions[((method - 0xe00) / 2) % positions.size()];
    auto& macro = FrontMacroEngine(fs);
    if (fs.indirect_generation != macro.native_code_generation) {
        fs.indirect_generation = macro.native_code_generation;
        fs.indirect_dispatch_macros.clear();
    }
    auto& verdict = fs.indirect_dispatch_macros[start];
    if (verdict == 0) {
        // Dry runs with two grids against copies of the registers and data RAM: the macro must
        // write the same registers with the same values both times except the inline QMD's grid
        // (words 12, 13 and 14 low halves at 0xd4-0xd6), which must be the parameters, and launch
        // the inline QMD (0x107).
        if (!macro.native_jit) {
            macro.native_jit = std::make_shared<TuringMacroJit>();
        }
        macro.native_jit->Prepare(macro.native_code, macro.native_code_generation);
        const auto run = [&](std::array<u32, 3> grid, std::vector<std::pair<u32, u32>>& writes) {
            std::vector<u32> parameters{grid[0], grid[1], grid[2]};
            std::vector<u32> scratch;
            if (native_data_ram) {
                scratch.assign(native_data_ram->begin(), native_data_ram->end());
            } else if (macro.native_interpreter.active_dram) {
                scratch.assign(macro.native_interpreter.active_dram->begin(),
                               macro.native_interpreter.active_dram->end());
            }
            std::array<u32, 0x1000> registers = fs.registers;
            const auto result = macro.native_jit->Execute(
                start, parameters, std::span<u32>{scratch},
                [&registers](u32 a) { return a < registers.size() ? registers[a] : 0U; },
                [&](u32 a, u32 v) {
                    writes.emplace_back(a, v);
                    if (a < registers.size()) {
                        registers[a] = v;
                    }
                    return a < 0xe00 && writes.size() < 512;
                });
            if (!result.success) {
                LOG_WARNING(HW_GPU, "Indirect dispatch dry run of {:#x} failed: {} (data RAM {} words)",
                            start, result.error, scratch.size());
            }
            return result.success;
        };
        std::vector<std::pair<u32, u32>> a, b;
        bool match = run({0x111, 0x222, 0x333}, a) && run({0x7, 0x1, 0x2}, b) &&
                     a.size() == b.size() && !a.empty();
        bool launches = false, gx = false, gy = false, gz = false;
        for (size_t i = 0; match && i < a.size(); ++i) {
            const auto [ra, va] = a[i];
            const auto [rb, vb] = b[i];
            if (ra != rb) {
                match = false;
                break;
            }
            launches |= ra == 0x107;
            if (ra == 0xc8 + 12) {
                gx = va == 0x111 && vb == 0x7;
                match &= gx;
            } else if (ra == 0xc8 + 13 || ra == 0xc8 + 14) {
                const u32 want_a = ra == 0xc8 + 13 ? 0x222 : 0x333;
                const u32 want_b = ra == 0xc8 + 13 ? 0x1 : 0x2;
                const bool ok = (va & 0xffff) == want_a && (vb & 0xffff) == want_b &&
                                (va >> 16) == (vb >> 16);
                (ra == 0xc8 + 13 ? gy : gz) = ok;
                match &= ok;
            } else if (va != vb) {
                match = false;
            }
        }
        const bool state_only = !match && a.empty() && b.empty() &&
                                run({0x111, 0x222, 0x333}, a) && a.empty();
        match = match && launches && gx && gy && gz;
        // This build (Ocarina of Time): a macro that only keeps the grid in the MME's registers
        // for the next macro, which writes the inline QMD and launches it (0x5f then 0x3c).
        // EDEN_NX2_INDIRECT_DISPATCH=2 allows those too.
        static const bool allow_state_only = [] {
            const char* value = std::getenv("EDEN_NX2_INDIRECT_DISPATCH");
            return value != nullptr && value[0] == '2';
        }();
        verdict = match ? 1 : (state_only && allow_state_only ? 3 : 2);
        LOG_INFO(HW_GPU, "Compute macro {:#x} (start {:#x}) {} indirect dispatch ({} / {} writes, "
                         "state only {}, verdict {})",
                 method, start, match ? "is an" : "is not an", a.size(), b.size(), state_only,
                 verdict);
        for (size_t i = 0; i < b.size() && i < 12; ++i) {
            LOG_INFO(HW_GPU, "  second run write {:#x} = {:#x}", b[i].first, b[i].second);
        }
    }
    if (verdict != 1 && verdict != 3) {
        return false;
    }
    fs.indirect_grid = address;
    fs.indirect_grid_deferred = verdict == 3;
    return true;
#else
    (void)method;
    (void)address;
    return false;
#endif
}

void KeplerCompute::FrontRunMacro(Core::System& system, VideoCommon::GpuSplit& split,
                                  FrontState& fs) {
#ifdef ARCHITECTURE_x86_64
    const auto positions = FrontMacroPositions(fs);
    const u32 start = positions[((*fs.executing_macro - 0xe00) / 2) % positions.size()];
    fs.executing_macro.reset();
    auto& macro = FrontMacroEngine(fs);
    if (native_data_ram) {
        macro.native_interpreter.active_dram = native_data_ram;
    }
    VideoCommon::Nx2Profile::Scope profile_scope{VideoCommon::Nx2Profile::Zone::Macro};
    static std::atomic<u32> traced{};
    // EDEN_NX2_CMACRO_TRACE=1: from the first 3-parameter call on (one with a non-zero first
    // parameter), the next 64 compute macro calls: start, parameters, writes and data RAM changes.
    static const bool cmacro_trace = std::getenv("EDEN_NX2_CMACRO_TRACE") != nullptr;
    static std::atomic<bool> cmacro_started{};
    if (cmacro_trace && g_cmacro_gpu_list.exchange(false, std::memory_order_relaxed)) {
        cmacro_started.store(true, std::memory_order_relaxed);
    }
    const bool trace = cmacro_trace ? (cmacro_started.load(std::memory_order_relaxed) &&
                                       traced.load(std::memory_order_relaxed) < 64)
                                    : (fs.parameters.size() == 3 &&
                                       traced.load(std::memory_order_relaxed) < 6 &&
                                       std::getenv("EDEN_NX2_LIST_DIFF") != nullptr);
    std::vector<u32> dram_before;
    if (trace) {
        dram_before.assign(macro.native_interpreter.active_dram->begin(),
                           macro.native_interpreter.active_dram->end());
        if (traced.load(std::memory_order_relaxed) == 0) {
            std::string code;
            for (u32 pc = start; pc < start + 64 && pc * 3 + 2 < macro.native_code.size(); ++pc) {
                code += fmt::format(" {:08x}{:08x}{:08x}", macro.native_code[pc * 3 + 2],
                                    macro.native_code[pc * 3 + 1], macro.native_code[pc * 3]);
            }
            LOG_INFO(HW_GPU, "Compute macro code at {:#x}:{}", start, code);
        }
    }
    std::string trace_text;
    const auto read = [&fs](u32 address) {
        return address < fs.registers.size() ? fs.registers[address] : 0U;
    };
    const auto emit = [&](u32 address, u32 value) {
        if (trace && trace_text.size() < 1500) {
            trace_text += fmt::format(" {:#x}={:#x}", address, value);
        }
        if (address >= 0xe00) {
            return false;
        }
        FrontApply(fs, address, value);
        split.MacroWrite(this, address, value, FrontEffect(address));
        FrontNoteWrites(split, fs, address);
        return true;
    };
    if (!macro.native_jit) {
        macro.native_jit = std::make_shared<TuringMacroJit>();
    }
    static constexpr bool batch_macros = true;
    macro.native_jit->Prepare(macro.native_code, macro.native_code_generation, batch_macros);
    // Buffered emits flush before register reads, DMA emits and return.
    const TuringMacroJit::Options jit_options{.batch_emits = batch_macros,
                                             .keep_state = batch_macros};
    const std::optional<GPUVAddr> indirect_grid = fs.indirect_grid;
    const bool indirect_deferred = fs.indirect_grid_deferred;
    fs.indirect_grid.reset();
    fs.indirect_grid_deferred = false;
    if (indirect_grid) {
        // Placeholder grid: the host GPU reads the real one from guest memory at the dispatch.
        fs.parameters.assign({1, 1, 1});
        split.Defer([this, address = *indirect_grid] { pending_indirect_grid = address; },
                    VideoCommon::GpuSplit::Effect::None);
    }
    const auto result = macro.native_jit->Execute(
        start, fs.parameters, {}, std::span<u32>{*macro.native_interpreter.active_dram}, read, emit,
        jit_options);
    if (indirect_grid && !indirect_deferred) {
        split.Defer(
            [this] {
                if (pending_indirect_grid) {
                    static std::atomic<u32> unused{};
                    if (unused.fetch_add(1) < 8) {
                        LOG_WARNING(HW_GPU, "Indirect dispatch grid {:#x} not consumed by a launch",
                                    *pending_indirect_grid);
                    }
                    pending_indirect_grid.reset();
                }
            },
            VideoCommon::GpuSplit::Effect::None);
    }
    if (trace) {
        traced.fetch_add(1, std::memory_order_relaxed);
        std::string dram_text;
        const auto& dram = *macro.native_interpreter.active_dram;
        for (size_t i = 0; i < dram.size() && i < dram_before.size(); ++i) {
            if (dram[i] != dram_before[i] && dram_text.size() < 600) {
                dram_text += fmt::format(" [{:#x}]={:#x}", i, dram[i]);
            }
        }
        std::string params;
        for (const u32 p : fs.parameters) {
            params += fmt::format(" {:#x}", p);
        }
        LOG_INFO(HW_GPU, "Compute macro start {:#x} params{} ({}): writes{} | dram{}", start,
                 params, result.success ? "ok" : result.error, trace_text, dram_text);
    }
    if (!result.success) {
        macro.native_execution_failed = true;
        LOG_ERROR(HW_GPU, "Native MME (JIT, split front) failed: compute start={:#x}, consumed={}, error={}",
                  start, result.consumed, result.error);
    }
#else
    (void)system;
    (void)split;
    fs.executing_macro.reset();
#endif
    fs.parameters.clear();
}

} // namespace Tegra::Engines

namespace Tegra::Engines {

namespace {
/// v225: per program (code base + start), plain runs seen on the back; posting starts at 2.
/// Back thread only, but the render thread revokes programs whose posted dispatch was not plain.
struct Nx2ComputePosting {
    std::unordered_map<u64, u8> plain_runs;
    std::mutex revoked_mutex;
    std::vector<u64> revoked;
    std::atomic<bool> any_revoked{};
    u64 posted{}, synced{};
    static Nx2ComputePosting& Get() {
        static Nx2ComputePosting instance;
        return instance;
    }
    u64 Key(const KeplerCompute::Regs& regs, const KeplerCompute::LaunchParams& qmd) const {
        return regs.code_loc.Address() + qmd.program_start;
    }
    void TakeRevoked() {
        if (!any_revoked.load(std::memory_order_acquire)) {
            return;
        }
        std::scoped_lock lock{revoked_mutex};
        for (const u64 key : revoked) {
            plain_runs[key] = 0xff; // never again
        }
        revoked.clear();
        any_revoked.store(false, std::memory_order_relaxed);
    }
};

bool PostComputeEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_POST_COMPUTE");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}
} // namespace

bool KeplerCompute::Nx2PostDispatch() {
    if (nx2_render_twin == nullptr || nx2_render_rasterizer == nullptr ||
        !VideoCommon::Nx2Render::Queueing() || !PostComputeEnabled()) {
        return false;
    }
    auto& posting = Nx2ComputePosting::Get();
    posting.TakeRevoked();
    const u64 key = posting.Key(regs, launch_description);
    const auto it = posting.plain_runs.find(key);
    if (it == posting.plain_runs.end() || it->second < 2 || it->second == 0xff) {
        return false;
    }
    struct Snapshot {
        Regs regs;
        LaunchParams qmd;
        std::optional<GPUVAddr> indirect;
        bool native;
    };
    auto snapshot = std::make_shared<Snapshot>(Snapshot{regs, launch_description, indirect_compute, native_mode});
    KeplerCompute* const twin = nx2_render_twin;
    VideoCore::RasterizerInterface* const real = nx2_render_rasterizer;
    VideoCommon::Nx2Render::RenderQueue::Get().Post([twin, real, key, snapshot] {
        VideoCommon::Nx2Render::RenderQueue::Get().current_job.store("posted compute",
                                                                     std::memory_order_relaxed);
        twin->regs = snapshot->regs;
        twin->launch_description = snapshot->qmd;
        twin->indirect_compute = snapshot->indirect;
        twin->native_mode = snapshot->native;
        if (!real->Nx2DispatchComputeOn(*twin)) {
            auto& state = Nx2ComputePosting::Get();
            std::scoped_lock lock{state.revoked_mutex};
            state.revoked.push_back(key);
            state.any_revoked.store(true, std::memory_order_release);
        }
    });
    if ((++posting.posted % 20000) == 0) {
        LOG_INFO(HW_GPU, "Posted compute dispatches: {} posted, {} on the back", posting.posted,
                 posting.synced);
    }
    return true;
}

void KeplerCompute::Nx2NoteSyncDispatch(bool plain) {
    if (nx2_render_twin == nullptr) {
        return;
    }
    auto& posting = Nx2ComputePosting::Get();
    ++posting.synced;
    const u64 key = posting.Key(regs, launch_description);
    u8& runs = posting.plain_runs[key];
    if (runs == 0xff) {
        return;
    }
    if (plain && rasterizer != nullptr && rasterizer->Nx2LastDispatchPlain()) {
        runs = static_cast<u8>(std::min(runs + 1, 8));
    } else {
        runs = 0xff;
    }
}

struct KeplerCompute::SavedDispatch {
    Regs regs;
    LaunchParams qmd;
    bool native;
};

std::shared_ptr<KeplerCompute::SavedDispatch> KeplerCompute::SaveDispatch() const {
    return std::make_shared<SavedDispatch>(regs, launch_description, native_mode);
}

void KeplerCompute::SwapDispatch(SavedDispatch& saved) {
    std::swap(regs, saved.regs);
    std::swap(launch_description, saved.qmd);
    std::swap(native_mode, saved.native);
}

} // namespace Tegra::Engines
