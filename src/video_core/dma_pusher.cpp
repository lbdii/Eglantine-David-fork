// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/nx2_like_ocarina.h"
#include "common/nx2_fast_titles.h"
#include <cstring>
#include <chrono>
#include <unordered_map>
#include <map>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <vector>

#include "common/game_ids.h"
#include "common/nx2_sched_trace.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/memory.h"
#include "video_core/nx2_list_budget.h"
#include "video_core/nx2_profile.h"
#include "video_core/dma_pusher.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/guest_memory.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_list_miss.h"
#include "video_core/nx2_perf.h"
#include "video_core/rasterizer_interface.h"

namespace Tegra {

constexpr u32 MacroRegistersStart = 0xE00;

// Compute dispatches, uploads and reports and DMA copies write the command lists
// ReadGpuWrittenCommands reads. Plain native compute state (Frizti 99b3b49) does not.
bool DmaPusher::IsMemoryWriter(const Engines::EngineInterface& engine, Engines::EngineTypes type,
                               u32 method) {
    if (method >= MacroRegistersStart) {
        return type == Engines::EngineTypes::KeplerCompute ||
               type == Engines::EngineTypes::MaxwellDMA;
    }
    if (type == Engines::EngineTypes::KeplerCompute) {
        return static_cast<const Engines::KeplerCompute&>(engine).MayWriteMemory(method);
    }
    if (type == Engines::EngineTypes::MaxwellDMA) {
        return method < engine.execution_mask.size() && engine.execution_mask[method];
    }
    return false;
}
constexpr u32 ComputeInline = 0x6D;

DmaPusher::DmaPusher(Core::System& system_, MemoryManager& memory_manager_, Control::ChannelState& channel_state_)
    : system{system_}
    , memory_manager{memory_manager_}
    , channel_state{channel_state_}
    , signal_sync{false}
    , synced{false}
{}

DmaPusher::~DmaPusher() = default;

void DmaPusher::DispatchCalls() {
    front_lean = VideoCommon::FrontLeanEnabled();
    if (front_lean) {
        dispatch_program_id = system.GetApplicationProcessProgramID();
    }
    // The sub-index is kept: a channel suspended on a semaphore resumes inside its command list.
    dma_state.is_last_call = true;
    while (system.IsPoweredOn()) {
        if (!Step()) {
            break;
        }
    }
    if (auto& split = VideoCommon::GpuSplit::Get(); split.Active()) {
        // Submits and releases signaled fences: their writes belong to the entries that queued them.
        split.Defer(
            [gpu = &system.GPU()] {
                gpu->FlushCommands();
                gpu->OnCommandListEnd();
            },
            VideoCommon::GpuSplit::Effect::None, VideoCommon::GpuSplit::ThunkRender);
        split.Publish();
        return;
    }
    system.GPU().FlushCommands();
    system.GPU().OnCommandListEnd();
}

bool DmaPusher::Step() {
    if (!ib_enable || dma_pushbuffer.empty()) {
        return false;
    }
    const u64 suspensions_before = suspensions.load(std::memory_order_relaxed);
    if (!puller.ResumeAcquire(*this)) {
        return false;
    }
    // Lists queued while the channel waited were read from memory, not as submitted: the game
    // writes the commands a list runs before it releases the acquire, so the words at submit time
    // could be older. Reading them as late as the parse is too late in Hyrule Warriors: Age of
    // Imprisonment fights: a command ring the game had already refilled for a later frame, read
    // as this frame's commands (methods on unbound subchannels, garbage QMDs, then a channel
    // waiting forever on a release it never got). The acquire is released now, so the commands
    // are written and the memory not yet reused: copy them here. EDEN_NX2_RESNAPSHOT=0: off.
    if (ResnapshotEnabled() && suspensions.load(std::memory_order_relaxed) != suspensions_before) {
        const u64 now = suspensions.load(std::memory_order_acquire);
        // The entries parsed already are not read again (the words of the first list were copied
        // whole at every resume, while the back ran dry).
        size_t parsed = dma_pushbuffer_subindex;
        for (CommandList& list : dma_pushbuffer) {
            if (!list.submitted_offsets.empty()) {
                RefreshSnapshot(list, now, parsed);
            }
            parsed = 0;
        }
    }

    CommandList& command_list = dma_pushbuffer.front();
    parsed_guest_frame = command_list.guest_frame;

    const size_t prefetch_size = command_list.prefetch_command_list.size();
    const size_t command_list_size = command_list.command_lists.size();

    if (prefetch_size == 0 && command_list_size == 0) {
        dma_pushbuffer.pop_front();
        dma_pushbuffer_subindex = 0;
        return true;
    }

    if (prefetch_size > 0) {
        const std::span<const CommandHeader> commands{command_list.prefetch_command_list};
        command_resume_offset +=
            ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset, true);
        if (puller.HasPendingAcquire()) {
            return false;
        }
        command_resume_offset = 0;
        dma_pushbuffer.pop_front();
        return true;
    }

    auto& current_command = command_list.command_lists[dma_pushbuffer_subindex];
    const CommandListHeader& header = current_command;
    dma_state.dma_get = header.addr;

    if (signal_sync && !synced) {
        std::unique_lock lk(sync_mutex);
        sync_cv.wait(lk, [this]() { return synced; });
        signal_sync = false;
        synced = false;
    }

    if (header.size > 0) {
        // The entry is the 5-word record of a DrawIndexedIndirect call the host GPU draws from
        // guest memory (Maxwell3D::FrontTakeIndirectRecord): its words are not needed fresh.
        bool skip_record_read = false;
        if (header.sync && g_nx2_ampere.load(std::memory_order_relaxed)) {
            VideoCommon::GpuSplit::Get().NoteSync();
        }
        // EDEN_NX2_FETCH_DRAIN=1: wait for the back before every entry, as before the split
        // overlapped the two halves again.
        static const bool fetch_drain = std::getenv("EDEN_NX2_FETCH_DRAIN") != nullptr;
        if (fetch_drain && g_nx2_ampere.load(std::memory_order_relaxed)) {
            VideoCommon::GpuSplit::Get().Drain(VideoCommon::DrainSite::FetchDrain);
        }
        if (subchannels[dma_state.subchannel] && dma_state.method_count) {
            const auto engine = subchannel_type[dma_state.subchannel];
            const bool kepler_payload = engine == Engines::EngineTypes::KeplerCompute && dma_state.method == ComputeInline && dma_state.non_incrementing;
            const bool macro_payload = engine == Engines::EngineTypes::Maxwell3D && dma_state.method >= MacroRegistersStart;
            if (engine == Engines::EngineTypes::KeplerCompute &&
                dma_state.method >= MacroRegistersStart && header.size == 3 &&
                dma_state.method_count == 3 && command_resume_offset == 0 &&
                !dma_state.non_incrementing && VideoCommon::GpuSplit::Get().Active() &&
                static_cast<Engines::KeplerCompute*>(subchannels[dma_state.subchannel])
                    ->FrontTakeIndirectGrid(dma_state.method, dma_state.dma_get)) {
                skip_record_read = true;
            }
            if (kepler_payload || macro_payload) {
                const size_t words = std::min<size_t>(dma_state.method_count, header.size);
                auto* const engine_state = subchannels[dma_state.subchannel];
                if (macro_payload && words == 5 && header.size == 5 &&
                    dma_state.method_count == 5 && command_resume_offset == 0 &&
                    VideoCommon::GpuSplit::Get().Active() &&
                    static_cast<Engines::Maxwell3D*>(engine_state)
                        ->FrontTakeIndirectRecord(dma_state.method, dma_state.dma_get)) {
                    skip_record_read = true;
                }
                // This build: OoT's DrawArrays(count, first) macro, both words GPU-written.
                if (macro_payload && words == 2 && header.size == 2 &&
                    dma_state.method_count == 2 && command_resume_offset == 0 &&
                    !dma_state.non_incrementing && VideoCommon::GpuSplit::Get().Active() &&
                    IsGpuWrittenCommands(dma_state.dma_get, 2 * sizeof(u32)) &&
                    static_cast<Engines::Maxwell3D*>(engine_state)
                        ->FrontTakeIndirectArrays(dma_state.method, dma_state.dma_get)) {
                    skip_record_read = true;
                }
                if (auto& split = VideoCommon::GpuSplit::Get(); split.Active()) {
                    const bool front_3d_macro =
                        macro_payload && split.FrontMacros() &&
                        static_cast<Engines::Maxwell3D*>(engine_state)
                            ->GetNativeMacroEngine()
                            .native_turing;
                    // Native compute launches from QMDs and never asks where its inline data came
                    // from (current_dirty): v324, 1.5% of the back for OoT's uploads.
                    const bool native_compute =
                        kepler_payload &&
                        static_cast<Engines::KeplerCompute*>(engine_state)->IsNativeMode();
                    if (!front_3d_macro && !native_compute) {
                        // The caches behind IsMemoryDirty belong to the split's back thread.
                        split.Defer(
                            [engine_state, memory = &memory_manager,
                             address = GPUVAddr{dma_state.dma_get}, bytes = words * sizeof(u32)] {
                                engine_state->current_dirty = memory->IsMemoryDirty(address, bytes);
                            },
                            VideoCommon::GpuSplit::Effect::None);
                    }
                } else {
                    engine_state->current_dirty = memory_manager.IsMemoryDirty(dma_state.dma_get, words * sizeof(u32));
                }
            }
        }
        if (command_resume_offset == 0) {
            // A method's data continues across GP entries, whatever their level: title 4 ends a
            // main entry after a macro's first word and supplies the remaining parameters in a
            // 5-word subroutine entry. EDEN_NX2_PARK_SPLIT_METHODS restores the old guess (an
            // entry elsewhere is a call that starts clean; resume where the split one ended).
            static const bool park_split_methods = std::getenv("EDEN_NX2_PARK_SPLIT_METHODS") != nullptr;
            if (g_nx2_ampere) {
                if (static u32 split_logs{}; dma_state.method_count != 0 && split_logs < 64) {
                    ++split_logs;
                    LOG_DEBUG(HW_GPU, "Split method {:#x} ({} left) on ch {}: next entry {:#x} size {} raw {:#x} (level bit {}, priv bit {}), expected {:#x}, parked {}",
                             dma_state.method, dma_state.method_count, channel_state.bind_id,
                             u64{header.addr}, u64{header.size}, header.raw, u64{header.is_push_buffer},
                             u64{header.allow_flush}, split_method_end, parked_methods.size());
                    std::array<u32, 8> next_words{};
                    std::array<u32, 4> prev_words{};
                    memory_manager.ReadBlockUnsafe(header.addr, next_words.data(),
                                             std::min<size_t>(header.size, 8) * sizeof(u32));
                    memory_manager.ReadBlockUnsafe(split_method_end - sizeof(prev_words), prev_words.data(),
                                             sizeof(prev_words));
                    LOG_DEBUG(HW_GPU, "  previous entry ends {:08x}; next entry starts {:08x}",
                              fmt::join(prev_words, " "), fmt::join(next_words, " "));
                }
                // Without the variable, an entry elsewhere is still a call when the split method
                // is a register write (not a macro), the entry cannot be its rest, and the rest
                // comes later in this submission right where the split entry ended: the call of
                // #926 (OoT on Intel, method 0x4c7) was 6 words against 4 left. Macro parameters
                // do stream through entries elsewhere: title 4's 5-word subroutine entry, and
                // MKW's macro 0xe59, whose 381 words come in 1-, 5- and 24-word entries.
                const bool park_call =
                    park_split_methods ||
                    (dma_state.method_count != 0 && dma_state.method < MacroRegistersStart &&
                     header.addr != split_method_end &&
                     header.size != dma_state.method_count &&
                     SplitResumesLater(command_list, dma_pushbuffer_subindex + 1));
                if (park_call) {
                    if (!park_split_methods) {
                        static std::atomic<u32> reported{};
                        if (reported.fetch_add(1) < 8) {
                            LOG_INFO(HW_GPU,
                                     "Split method {:#x} ({} left) on ch {}: entry {:#x}+{} is a "
                                     "call, the method resumes at {:#x}",
                                     dma_state.method, dma_state.method_count,
                                     channel_state.bind_id, u64{header.addr}, u64{header.size},
                                     split_method_end);
                        }
                    }
                    ResolveSplitMethod(header.addr, true);
                } else if (!parked_methods.empty()) {
                    ResolveSplitMethod(header.addr, false);
                }
            }
            if (dma_pushbuffer_subindex < command_list.submit_hashes.size()) {
                CheckSubmitHash(header, command_list.submit_hashes[dma_pushbuffer_subindex]);
            }
        }
        // A resumed entry is read again: the words after the acquire may be new by now.
        // A safe read flushes the caches, which belong to the split's back thread while it runs
        // (the split only starts with unsafe reads; the settings can change mid-game).
        const bool use_safe = !VideoCommon::GpuSplit::Get().Active() &&
                              (Settings::IsDMALevelDefault() ? Settings::IsGPULevelHigh() : Settings::IsDMALevelSafe());
        // The split's back marks the pages GPU work writes as it runs that work: a page first
        // written by a dispatch or copy still queued for it reads as unwritten, and its words as
        // stale (Fast Fusion's culling fills in instanced draws' arguments; stale ones asked for
        // billions of instances and lost the device loading a race).
        bool gpu_written = !skip_record_read &&
            (front_lean
                 ? IsGpuWrittenCommandsFront(dma_state.dma_get, size_t{header.size} * sizeof(u32))
                 : IsGpuWrittenCommands(dma_state.dma_get, size_t{header.size} * sizeof(u32)));
        // Waiting for every earlier writer before each entry stalled the front on nearly every
        // entry: OoT's market waited ~7,400 times a frame and never found newly GPU-written
        // words, 49 -> 59 FPS without the waits. Only title 040041E0212AE000 keeps them (it
        // read stale culling arguments without).
        const bool wait_entry_writers =
            (front_lean ? dispatch_program_id : system.GetApplicationProcessProgramID()) ==
            Common::GameIds::CullingArgumentsProgramId;
        if (!skip_record_read && !gpu_written && VideoCommon::GpuSplit::Get().Active() &&
            wait_entry_writers && VideoCommon::GpuSplit::Get().WaitForWriters()) {
            gpu_written = (front_lean ? IsGpuWrittenCommandsFront(dma_state.dma_get,
                                                                  size_t{header.size} * sizeof(u32))
                                      : IsGpuWrittenCommands(dma_state.dma_get,
                                                             size_t{header.size} * sizeof(u32)));
        }
        // The words as submitted, unless this is a resumed entry or the GPU has newer ones the
        // safe read below would flush (with the split, the front can't tell: it reads memory
        // unflushed anyway). Entries on pages the GPU writes (culling) always take the flushing
        // read: their words at submit time are an older frame's.
        const bool submitted =
            command_resume_offset < header.size &&
            dma_pushbuffer_subindex < command_list.submitted_offsets.size() &&
            (command_list.snapshot_suspensions & 1) == 0 &&
            command_list.snapshot_suspensions == suspensions.load(std::memory_order_acquire) &&
            !(front_lean
                  ? command_list.FrontDeferredEntry(static_cast<u32>(dma_pushbuffer_subindex))
                  : std::ranges::binary_search(command_list.deferred_entries,
                                               static_cast<u32>(dma_pushbuffer_subindex))) &&
            !gpu_written &&
            !(use_safe &&
              memory_manager.IsMemoryDirty(dma_state.dma_get, header.size * sizeof(u32)));
        // Off by default: the check below reads memory and allocates for each entry it checks.
        // EDEN_NX2_PERF_VERIFY=1 turns it on.
        static const bool check_parsed_entries = VideoCommon::Nx2Perf::Verify();
        if (check_parsed_entries && !submitted &&
            dma_pushbuffer_subindex < command_list.submitted_offsets.size()) {
            // An entry parsed from memory instead of its submit-time copy is the way a command
            // ring the game already refilled gets read as this frame's commands (garbage methods,
            // unbound subchannels, render targets of absurd size). Count how often the words
            // differ, by the reason the copy was skipped. Bounded: the first entries only.
            enum Reason : u32 { Resumed, SuspendedCopy, SuspensionsChanged, GpuWritten, SafeDirty, Count };
            static std::array<std::atomic<u64>, Count> checked{};
            static std::array<std::atomic<u64>, Count> differing{};
            static std::atomic<u64> total_checked{};
            static constexpr std::array<const char*, Count> names{
                "resumed entry", "copied during a suspension", "suspension count changed",
                "GPU-written page", "safe read of dirty memory"};
            if (total_checked.load(std::memory_order_relaxed) < 50000) {
                const Reason reason = command_resume_offset != 0                      ? Resumed
                                      : (command_list.snapshot_suspensions & 1) != 0  ? SuspendedCopy
                                      : command_list.snapshot_suspensions !=
                                              suspensions.load(std::memory_order_acquire)
                                          ? SuspensionsChanged
                                      : gpu_written ? GpuWritten
                                                    : SafeDirty;
                std::vector<u32> live(header.size);
                memory_manager.ReadBlockUnsafe(dma_state.dma_get, live.data(),
                                               live.size() * sizeof(u32));
                const CommandHeader* const copy = command_list.submitted_words.data() +
                                                  command_list.submitted_offsets[dma_pushbuffer_subindex];
                u32 first = ~0U, words = 0;
                for (u32 i = 0; i < header.size; ++i) {
                    if (copy[i].argument != live[i]) {
                        first = std::min(first, i);
                        ++words;
                    }
                }
                ++checked[reason];
                const u64 n = total_checked.fetch_add(1) + 1;
                if (words != 0) {
                    const u64 seen = differing[reason].fetch_add(1);
                    if (seen < 4) {
                        LOG_WARNING(HW_GPU,
                                    "Entry {:#x}+{:#x} parsed from memory ({}) differs from its "
                                    "submit-time copy in {} words, first at word {}",
                                    u64{header.addr}, u64{header.size}, names[reason], words, first);
                    }
                }
                if ((n % 10000) == 0) {
                    for (u32 r = 0; r < Count; ++r) {
                        LOG_INFO(HW_GPU, "Entries parsed from memory ({}): {} checked, {} differ from the submit-time copy",
                                 names[r], checked[r].load(), differing[r].load());
                    }
                }
            }
        }
        // v322: an entry within one page no GPU work wrote is parsed where it is: the lists of a
        // suspended channel, and every list of Ocarina of Time (thousands of short entries a frame).
        const CommandHeader* in_place = nullptr;
        if (front_lean && !submitted && !use_safe && !skip_record_read && !gpu_written &&
            g_nx2_ampere.load(std::memory_order_relaxed)) {
            const GPUVAddr page = dma_state.dma_get & ~GPUVAddr{0xfff};
            if (page == written_gpu_page && written_host_page != nullptr &&
                dma_state.dma_get + size_t{header.size} * sizeof(u32) <= page + 0x1000) {
                in_place = reinterpret_cast<const CommandHeader*>(written_host_page +
                                                                  (dma_state.dma_get & 0xfff));
            }
        }
        if (in_place != nullptr) {
            const std::span<const CommandHeader> commands{in_place, header.size};
            if (command_resume_offset == 0) {
                RecordParsedEntry(header, commands);
            }
            command_resume_offset +=
                ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset,
                                dispatch_program_id == Common::GameIds::OcarinaOfTimeProgramId ||
                                    Common::Nx2LikeOcarina::Has(Common::Nx2LikeOcarina::ListsInPlace));
        } else if (submitted) {
            const std::span<const CommandHeader> commands{
                command_list.submitted_words.data() +
                    command_list.submitted_offsets[dma_pushbuffer_subindex],
                header.size};
            if (command_resume_offset == 0) {
                RecordParsedEntry(header, commands);
            }
            command_resume_offset +=
                ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset, true);
        } else if (use_safe) {
            Tegra::Memory::GpuGuestMemory<Tegra::CommandHeader, Tegra::Memory::GuestMemoryFlags::SafeRead>headers(memory_manager, dma_state.dma_get, header.size, &command_headers);
            const std::span<const CommandHeader> commands{headers.data(), headers.size()};
            RecordParsedEntry(header, commands);
            command_resume_offset +=
                ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset);
        } else if (skip_record_read) {
            Tegra::Memory::GpuGuestMemory<Tegra::CommandHeader, Tegra::Memory::GuestMemoryFlags::UnsafeRead>headers(memory_manager, dma_state.dma_get, header.size, &command_headers);
            const std::span<const CommandHeader> commands{headers.data(), headers.size()};
            RecordParsedEntry(header, commands);
            command_resume_offset +=
                ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset);
        } else if (Nx2SpeculateList(dma_state.dma_get, static_cast<u32>(header.size))) {
            const std::span<const CommandHeader> commands{command_headers.data(), header.size};
            RecordParsedEntry(header, commands);
            command_resume_offset +=
                ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset);
        } else if (ReadGpuWrittenCommands(dma_state.dma_get, static_cast<u32>(header.size))) {
            if (subchannels[dma_state.subchannel] && dma_state.method_count &&
                subchannel_type[dma_state.subchannel] == Engines::EngineTypes::KeplerCompute &&
                dma_state.method >= 0xe00) {
                Engines::g_cmacro_gpu_list.store(true, std::memory_order_relaxed);
            }
            const std::span<const CommandHeader> commands{command_headers.data(), header.size};
            if (!list_words_late) {
                Nx2NoteSpeculatedList(dma_state.dma_get, commands);
            }
            Nx2NoteGpuWrittenList(dma_state.dma_get, commands);
            RecordParsedEntry(header, commands);
            command_resume_offset +=
                ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset);
        } else {
            FlushGpuWrittenCommands(dma_state.dma_get, size_t{header.size} * sizeof(u32));
            Tegra::Memory::GpuGuestMemory<Tegra::CommandHeader, Tegra::Memory::GuestMemoryFlags::UnsafeRead>headers(memory_manager, dma_state.dma_get, header.size, &command_headers);
            const std::span<const CommandHeader> commands{headers.data(), headers.size()};
            RecordParsedEntry(header, commands);
            command_resume_offset +=
                ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset);
        }
        if (puller.HasPendingAcquire()) {
            return false;
        }
        command_resume_offset = 0;
        if (dma_state.method_count != 0) {
            split_method_end = header.addr + header.size * sizeof(u32);
        }
    }

    if (++dma_pushbuffer_subindex >= command_list_size) {
        // A split method resumes within the submission that split it; ring addresses repeat
        // every frame, so a stale one could otherwise swallow the headers of a later entry.
        for (const auto& parked : parked_methods) {
            static std::atomic<u32> reported{};
            if (reported.fetch_add(1) < 16) {
                LOG_WARNING(HW_GPU,
                            "Submission ended with parked method {:#x} (sub {}, {} words left, "
                            "resume {:#x})",
                            parked.method, parked.subchannel, parked.method_count,
                            parked.resume_address);
            }
        }
        parked_methods.clear();
        dma_pushbuffer.pop_front();
        dma_pushbuffer_subindex = 0;
    } else {
        signal_sync = command_list.command_lists[dma_pushbuffer_subindex].sync && Settings::values.sync_memory_operations.GetValue();
    }

    if (signal_sync) {
        // SignalFence invalidates the GPU caches, which can record copies into the scheduler: the
        // back's state, which a drained back still submits from in its idle hook.
        VideoCommon::GpuSplit::Get().Run([this] {
            rasterizer->SignalFence([this]() {
                std::scoped_lock lk(sync_mutex);
                synced = true;
                sync_cv.notify_all();
            });
        }, VideoCommon::DrainSite::GpSyncFence);
    }

    return true;
}

// EDEN_NX2_SEM_WATCH=<gpu address>: log every method whose argument is the low word of an
// address in the 16 bytes there (finds the engine and method that release a semaphore).
static const u32 g_semaphore_watch = [] {
    const char* value = std::getenv("EDEN_NX2_SEM_WATCH");
    return value ? static_cast<u32>(std::strtoull(value, nullptr, 16)) : 0U;
}();

// EDEN_NX2_PB_CHECK also keeps the last parsed entries, for DumpCurrentEntry.
static const bool g_record_parsed_entries = std::getenv("EDEN_NX2_PB_CHECK") != nullptr;

// Opt-in: retain the original parser for ablation and its existing verifier.
size_t DmaPusher::ProcessCommandsFront(std::span<const CommandHeader> commands,
                                      size_t word_offset, bool owned_words) {
    auto& split = VideoCommon::GpuSplit::Get();
    u32 cached_subchannel = max_subchannels;
    Engines::Maxwell3D* cached_3d = nullptr;
    const auto front_3d = [&]() -> Engines::Maxwell3D* {
        if (dma_state.method < non_puller_methods) {
            return nullptr;
        }
        if (cached_subchannel != dma_state.subchannel) {
            cached_subchannel = dma_state.subchannel;
            cached_3d = nullptr;
            auto* const engine = subchannels[cached_subchannel];
            if (engine != nullptr &&
                subchannel_type[cached_subchannel] == Engines::EngineTypes::Maxwell3D) {
                auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(engine);
                if (maxwell3d->GetNativeMacroEngine().native_turing) {
                    cached_3d = maxwell3d;
                }
            }
        }
        return cached_3d;
    };

    size_t index = 0;
    while (index < commands.size()) {
        if (dma_state.method_count == 0) {
            const u32 header = commands[index++].argument;
            const auto mode = static_cast<SubmissionMode>(header >> 29);
            switch (mode) {
            case SubmissionMode::Increasing:
            case SubmissionMode::NonIncreasing:
            case SubmissionMode::IncreaseOnce:
                dma_state.method = header & 0x1fff;
                dma_state.subchannel = (header >> 13) & 7;
                dma_state.method_count = (header >> 16) & 0x1fff;
                dma_state.non_incrementing = mode == SubmissionMode::NonIncreasing;
                dma_increment_once = mode == SubmissionMode::IncreaseOnce;
                break;
            case SubmissionMode::Inline:
                dma_state.method = header & 0x1fff;
                dma_state.subchannel = (header >> 13) & 7;
                dma_state.dma_word_offset = u64(-s64(dma_state.dma_get));
                // Inline inherits is_last_call, exactly as the original parser does.
                if (auto* const maxwell3d = front_3d()) {
                    maxwell3d->FrontCallMethod(system, split, dma_state.method,
                                              (header >> 16) & 0x1fff,
                                              dma_state.is_last_call);
                } else {
                    CallMethod((header >> 16) & 0x1fff);
                    cached_subchannel = max_subchannels;
                }
                dma_state.non_incrementing = true;
                dma_increment_once = false;
                if (puller.HasPendingAcquire()) {
                    return index;
                }
                continue;
            default:
                // Modes 0 and 2 are not aliases in the current implementation.
                continue;
            }
            if (dma_state.method_count == 0 || index == commands.size()) {
                continue;
            }
        }

        const u32 pending = dma_state.method_count;
        u32 count = static_cast<u32>(std::min<size_t>(pending, commands.size() - index));
        const u32 method = dma_state.method;
        const u32* const words = &commands[index].argument;
        dma_state.dma_word_offset = u64((word_offset + index) * sizeof(u32));
        auto* const maxwell3d = front_3d();

        if (dma_state.non_incrementing) {
            if (maxwell3d != nullptr) {
                // Keep MultiMethod's special upload, shadow and ring-entry semantics.
                maxwell3d->FrontCallMultiMethod(system, split, method, words, count, pending);
            } else {
                if (method < non_puller_methods) {
                    count = 1; // an NX2 puller word can suspend the channel
                }
                CallMultiMethod(words, count);
                cached_subchannel = max_subchannels;
            }
            dma_state.method_count -= count;
            dma_state.is_last_call = true;
        } else if (maxwell3d != nullptr && method >= MacroRegistersStart) {
            // Macro methods only accumulate parameters; the first method selects the macro.
            if (dma_increment_once && count > 1) {
                // Match the state at the original NI tail's engine call.
                ++dma_state.method;
                dma_state.non_incrementing = true;
                dma_state.method_count = pending - 1;
                dma_state.is_last_call = false;
                dma_state.dma_word_offset += sizeof(u32);
                maxwell3d->FrontCallMultiMethod(system, split, method, words, count, pending,
                                               owned_words);
                dma_state.method_count = pending - count;
                dma_state.is_last_call = true;
            } else if (dma_increment_once) {
                dma_state.is_last_call = pending <= 1;
                maxwell3d->FrontCallMethod(system, split, method, words[0],
                                          dma_state.is_last_call);
                ++dma_state.method;
                dma_state.non_incrementing = true;
                --dma_state.method_count;
            } else {
                // In increasing mode every parameter follows the same front macro path.
                dma_state.is_last_call = count == pending;
                dma_state.dma_word_offset += u64{count - 1} * sizeof(u32);
                dma_state.method = method + count - 1;
                dma_state.method_count = pending - count + 1;
                maxwell3d->FrontCallMultiMethod(system, split, method, words, count, pending,
                                               owned_words);
                dma_state.method = method + count;
                dma_state.method_count = pending - count;
            }
        } else if (maxwell3d != nullptr && !dma_increment_once) {
            count = std::min(count, MacroRegistersStart - method);
            maxwell3d->FrontCallMethodRun(system, split, method, words, count, true, pending);
            dma_state.dma_word_offset += u64{count - 1} * sizeof(u32);
            dma_state.is_last_call = count == pending;
            dma_state.method += count;
            dma_state.method_count -= count;
        } else {
            count = 1;
            dma_state.is_last_call = pending <= 1;
            if (maxwell3d != nullptr) {
                maxwell3d->FrontCallMethod(system, split, method, words[0],
                                          dma_state.is_last_call);
            } else {
                CallMethod(words[0]);
                cached_subchannel = max_subchannels;
            }
            ++dma_state.method;
            dma_state.non_incrementing |= dma_increment_once;
            --dma_state.method_count;
        }
        index += count;
        if (maxwell3d == nullptr && puller.HasPendingAcquire()) {
            return index;
        }
    }
    return index;
}

size_t DmaPusher::ProcessCommands(std::span<const CommandHeader> commands, size_t word_offset,
                                  bool owned_words) {
    if (g_semaphore_watch == 0 &&
        g_nx2_ampere.load(std::memory_order_relaxed) &&
        VideoCommon::GpuSplit::Get().Active() && VideoCommon::GpuSplit::Get().FrontMacros() &&
        VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::FrontRun) &&
        !VideoCommon::Nx2Perf::Verify() && !puller.HasPendingAcquire()) {
        return ProcessCommandsFront(commands, word_offset, owned_words);
    }
    for (size_t index = 0; index < commands.size();) {
        // Data word of methods command
        if (dma_state.method_count && dma_state.non_incrementing) {
            auto const& command_header = commands[index]; //must ref (MUltiMethod re)
            dma_state.dma_word_offset = u64((word_offset + index) * sizeof(u32));
            u32 max_write = u32(std::min<std::size_t>(index + dma_state.method_count, commands.size()) - index);
            if (g_nx2_ampere && dma_state.method < non_puller_methods) {
                max_write = 1; // a semaphore acquire may suspend the channel after any word
            }
            CallMultiMethod(&command_header.argument, max_write);
            dma_state.method_count -= max_write;
            dma_state.is_last_call = true;
            index += max_write;
        } else if (dma_state.method_count) {
            if (!dma_state.non_incrementing && !dma_increment_once &&
                dma_state.method >= non_puller_methods && dma_state.method_count > 1 &&
                g_semaphore_watch == 0 && FrontRun(commands, word_offset, index)) {
                if (puller.HasPendingAcquire()) {
                    return index;
                }
                continue;
            }
            // Fast-path batching for consecutive non-execution methods in increasing mode
            if (!dma_state.non_incrementing && !dma_increment_once &&
                dma_state.method >= non_puller_methods &&
                !VideoCommon::GpuSplit::Get().Active() &&
                g_semaphore_watch == 0) {
                auto subchannel = subchannels[dma_state.subchannel];
                if (subchannel != nullptr) {
                    const size_t available = std::min<size_t>(dma_state.method_count, commands.size() - index);
                    u32 batch_count = 0;
                    while (batch_count < available &&
                           (dma_state.method + batch_count) < subchannel->execution_mask.size() &&
                           !subchannel->execution_mask[dma_state.method + batch_count]) {
                        ++batch_count;
                    }
                    if (batch_count > 1) {
                        for (u32 i = 0; i < batch_count; ++i) {
                            subchannel->method_sink.emplace_back(dma_state.method + i, commands[index + i].argument);
                        }
                        subchannel->ConsumeFullSink(system);
                        dma_state.method += batch_count;
                        dma_state.method_count -= batch_count;
                        index += batch_count;
                        continue;
                    }
                }
            }

            auto const command_header = commands[index]; //can copy
            dma_state.dma_word_offset = u64((word_offset + index) * sizeof(u32));
            dma_state.is_last_call = dma_state.method_count <= 1;
            CallMethod(command_header.argument);
            dma_state.method += !dma_state.non_incrementing ? 1 : 0;
            dma_state.non_incrementing |= dma_increment_once;
            dma_state.method_count--;
            index++;
        } else {
            auto const command_header = commands[index]; //can copy
            // No command active - this is the first word of a new one
            switch (command_header.mode) {
            case SubmissionMode::Increasing:
                SetState(command_header);
                dma_state.non_incrementing = false;
                dma_increment_once = false;
                break;
            case SubmissionMode::NonIncreasing:
                SetState(command_header);
                dma_state.non_incrementing = true;
                dma_increment_once = false;
                break;
            case SubmissionMode::Inline:
                dma_state.method = command_header.method;
                dma_state.subchannel = command_header.subchannel;
                dma_state.dma_word_offset = u64(-s64(dma_state.dma_get)); // negate to set address as 0
                CallMethod(command_header.arg_count);
                dma_state.non_incrementing = true;
                dma_increment_once = false;
                break;
            case SubmissionMode::IncreaseOnce:
                SetState(command_header);
                dma_state.non_incrementing = false;
                dma_increment_once = true;
                break;
            default:
                break;
            }
            index++;
        }
        if (puller.HasPendingAcquire()) {
            return index;
        }
    }
    return commands.size();
}

// Nx2Perf FrontRun: the rest of an incrementing 3D command below the macro range, all of it in
// `commands`, written on the split front in one call (Maxwell3D::FrontCallMethodRun): the same
// FrontCallMethod sequence CallMethod makes word by word, then the state that loop leaves.
bool DmaPusher::FrontRun(std::span<const CommandHeader> commands, size_t word_offset,
                         size_t& index) {
    if (!VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::FrontRun)) {
        return false;
    }
    auto& split = VideoCommon::GpuSplit::Get();
    const u32 method = dma_state.method;
    const u32 count = dma_state.method_count;
    if (!split.Active() || !split.FrontMacros() || count > commands.size() - index ||
        method + count > MacroRegistersStart || puller.HasPendingAcquire() ||
        subchannel_type[dma_state.subchannel] != Engines::EngineTypes::Maxwell3D) {
        return false;
    }
    auto* const subchannel = subchannels[dma_state.subchannel];
    if (subchannel == nullptr) {
        return false;
    }
    auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(subchannel);
    if (!maxwell3d->GetNativeMacroEngine().native_turing) {
        return false;
    }
    if (VideoCommon::Nx2Perf::Verify()) [[unlikely]] {
        VerifyFrontRun(*maxwell3d, commands, word_offset, index);
        return true;
    }
    maxwell3d->FrontCallMethodRun(system, split, method, &commands[index].argument, count, true,
                                  count);
    dma_state.dma_word_offset = u64((word_offset + index + count - 1) * sizeof(u32));
    dma_state.is_last_call = true;
    dma_state.method = method + count;
    dma_state.method_count = 0;
    index += count;
    return true;
}

// EDEN_NX2_PERF_VERIFY: the words go through the per-word path (authoritative), and the writes
// FrontCallMethod gets and the state left are compared with what FrontRun would have made.
void DmaPusher::VerifyFrontRun(Engines::Maxwell3D& maxwell3d,
                               std::span<const CommandHeader> commands, size_t word_offset,
                               size_t& index) {
    const u32 method = dma_state.method;
    const u32 count = dma_state.method_count;
    const size_t start = index;
    thread_local std::vector<std::array<u32, 3>> expected;
    thread_local std::vector<std::array<u32, 3>> recorded;
    expected.clear();
    recorded.clear();
    for (u32 i = 0; i < count; ++i) {
        expected.push_back({method + i, commands[start + i].argument, count - i <= 1 ? 1U : 0U});
    }
    maxwell3d.front_run_record = &recorded;
    bool acquire = false;
    for (u32 i = 0; i < count; ++i) {
        const auto command_header = commands[index];
        dma_state.dma_word_offset = u64((word_offset + index) * sizeof(u32));
        dma_state.is_last_call = dma_state.method_count <= 1;
        CallMethod(command_header.argument);
        dma_state.method += !dma_state.non_incrementing ? 1 : 0;
        dma_state.non_incrementing |= dma_increment_once;
        dma_state.method_count--;
        index++;
        if (puller.HasPendingAcquire()) {
            acquire = true; // ProcessCommands returns here, as it would have after this word
            break;
        }
    }
    maxwell3d.front_run_record = nullptr;
    const bool state_ok = dma_state.method == method + count && dma_state.method_count == 0 &&
                          dma_state.is_last_call && !dma_state.non_incrementing &&
                          index == start + count &&
                          dma_state.dma_word_offset ==
                              u64((word_offset + start + count - 1) * sizeof(u32));
    if (acquire || !state_ok || recorded != expected) {
        static std::atomic<u32> reports{};
        if (reports.fetch_add(1, std::memory_order_relaxed) < 64) {
            size_t first = 0;
            while (first < recorded.size() && first < expected.size() &&
                   recorded[first] == expected[first]) {
                ++first;
            }
            LOG_ERROR(HW_GPU,
                      "Nx2Perf front: run method {:#x} count {}: {} of {} writes as expected "
                      "(first difference at {}), state {}, acquire mid-run {}",
                      method, count, recorded.size(), expected.size(), first,
                      state_ok ? "same" : "differs", acquire);
        }
    }
}

// NVN on Switch 2 ends GPFIFO entries in the middle of a method's data and calls another command
// buffer (e.g. a compute dispatch) before the entry that carries the rest, which starts right
// where the first one ended. An entry starting anywhere else is such a call: run it with a clean
// method state and resume the unfinished method when the stream continues at that address.
void DmaPusher::ResolveSplitMethod(GPUVAddr entry_address, bool park) {
    const auto continued = std::ranges::find(parked_methods, entry_address,
                                             &ParkedMethod::resume_address);
    std::optional<ParkedMethod> resume;
    if (continued != parked_methods.end()) {
        resume = *continued;
        parked_methods.erase(continued);
    }
    if (park && dma_state.method_count != 0 && entry_address != split_method_end) {
        if (parked_methods.size() == MaxParkedMethods) {
            static std::atomic<u32> reported{};
            if (reported.fetch_add(1) < 8) {
                const auto& oldest = parked_methods.front();
                LOG_WARNING(HW_GPU,
                            "Dropping parked method {:#x} (sub {}, {} words left, resume {:#x})",
                            oldest.method, oldest.subchannel, oldest.method_count,
                            oldest.resume_address);
            }
            parked_methods.erase(parked_methods.begin());
        }
        parked_methods.push_back(ParkedMethod{
            .method = dma_state.method,
            .subchannel = dma_state.subchannel,
            .method_count = dma_state.method_count,
            .non_incrementing = dma_state.non_incrementing,
            .increment_once = dma_increment_once,
            .resume_address = split_method_end,
        });
        dma_state.method_count = 0;
        dma_increment_once = false;
    }
    if (resume && dma_state.method_count == 0) {
        dma_state.method = resume->method;
        dma_state.subchannel = resume->subchannel;
        dma_state.method_count = resume->method_count;
        dma_state.non_incrementing = resume->non_incrementing;
        dma_increment_once = resume->increment_once;
    }
}

bool DmaPusher::SplitResumesLater(const CommandList& list, size_t from) const {
    for (size_t i = from; i < list.command_lists.size(); ++i) {
        if (list.command_lists[i].size > 0 && list.command_lists[i].addr == split_method_end) {
            return true;
        }
    }
    return false;
}

void DmaPusher::SetState(const CommandHeader& command_header) {
    dma_state.method = command_header.method;
    dma_state.subchannel = command_header.subchannel;
    dma_state.method_count = command_header.method_count;
}

void DmaPusher::WatchArgument(u32 method, u32 argument) const {
    const u32 watch = g_semaphore_watch;
    if ((argument & ~0xfU) == watch) {
        LOG_INFO(HW_GPU, "Semaphore watch: channel {} subchannel {} method {:#x} argument {:#x}",
                 channel_state.bind_id, dma_state.subchannel, method, argument);
    }
}

bool DmaPusher::WantsSegment() const {
    // Only macro parameters and compute uploads read the engine's current_dma_segment.
    const auto engine = subchannel_type[dma_state.subchannel];
    return (engine == Engines::EngineTypes::KeplerCompute &&
            (dma_state.method == ComputeInline || dma_state.method >= MacroRegistersStart)) ||
           (engine == Engines::EngineTypes::Maxwell3D && dma_state.method >= MacroRegistersStart);
}

void DmaPusher::CallMethod(u32 argument) {
    if (g_semaphore_watch != 0) [[unlikely]] {
        WatchArgument(dma_state.method, argument);
    }
    auto& split = VideoCommon::GpuSplit::Get();
    if (dma_state.method < non_puller_methods) {
        puller.CallPullerMethod(*this, Engines::Puller::MethodCall{
            dma_state.method,
            argument,
            dma_state.subchannel,
            dma_state.method_count,
        });
    } else {
        auto subchannel = subchannels[dma_state.subchannel];
        if (subchannel == nullptr) {
            ReportUnboundSubchannel();
            return;
        }
        // Compute dispatches and DMA copies write the command lists ReadGpuWrittenCommands reads.
        const auto engine_type = subchannel_type[dma_state.subchannel];
        const bool writer = IsMemoryWriter(*subchannel, engine_type, dma_state.method);
        // Copies and blits are GPU work for the front's reads (GpuSplit::Effect).
        const auto effect = engine_type == Engines::EngineTypes::MaxwellDMA ||
                                    engine_type == Engines::EngineTypes::Fermi2D
                                ? VideoCommon::GpuSplit::Effect::Gpu
                                : VideoCommon::GpuSplit::Effect::Unknown;
        SCOPE_EXIT {
            if (writer) {
                split.NoteWriter();
            }
        };
        if (split.Active()) {
            const GPUVAddr segment = dma_state.dma_get + dma_state.dma_word_offset;
            const GPUVAddr* const opt_segment = WantsSegment() ? &segment : nullptr;
            if (split.FrontMacros()) {
                const auto type = subchannel_type[dma_state.subchannel];
                if (type == Engines::EngineTypes::Maxwell3D) {
                    auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(subchannel);
                    if (maxwell3d->GetNativeMacroEngine().native_turing) {
                        maxwell3d->FrontCallMethod(system, split, dma_state.method, argument,
                                                   dma_state.is_last_call);
                        return;
                    }
                } else if (type == Engines::EngineTypes::KeplerCompute) {
                    auto* const compute = static_cast<Engines::KeplerCompute*>(subchannel);
                    if (compute->FrontRunsMacros()) {
                        compute->FrontCallMethod(system, split, dma_state.method, argument,
                                                 dma_state.is_last_call, opt_segment);
                        return;
                    }
                }
            }
            split.Method(subchannel, dma_state.method, argument, dma_state.is_last_call,
                         opt_segment, effect);
            return;
        }
        if (!subchannel->execution_mask[dma_state.method]) {
            subchannel->method_sink.emplace_back(dma_state.method, argument);
            subchannel->ConsumeFullSink(system);
        } else {
            VideoCommon::Nx2Profile::Scope method_scope{VideoCommon::Nx2Profile::Zone::Method};
            subchannel->ConsumeSink(system);
            subchannel->current_dma_segment = dma_state.dma_get + dma_state.dma_word_offset;
            subchannel->CallMethod(system, dma_state.method, argument, dma_state.is_last_call);
        }
    }
}

void DmaPusher::CallMultiMethod(const u32* base_start, u32 num_methods) {
    if (g_semaphore_watch != 0) [[unlikely]] {
        for (u32 i = 0; i < num_methods; ++i) {
            WatchArgument(dma_state.method + (dma_state.non_incrementing ? 0 : i), base_start[i]);
        }
    }
    auto& split = VideoCommon::GpuSplit::Get();
    if (dma_state.method < non_puller_methods) {
        puller.CallMultiMethod(*this, dma_state.method, dma_state.subchannel, base_start, num_methods, dma_state.method_count);
    } else {
        auto subchannel = subchannels[dma_state.subchannel];
        if (subchannel == nullptr) {
            ReportUnboundSubchannel();
            return;
        }
        // Compute dispatches and DMA copies write the command lists ReadGpuWrittenCommands reads.
        const auto engine_type = subchannel_type[dma_state.subchannel];
        const bool writer = IsMemoryWriter(*subchannel, engine_type, dma_state.method);
        // Copies and blits are GPU work for the front's reads (GpuSplit::Effect).
        const auto effect = engine_type == Engines::EngineTypes::MaxwellDMA ||
                                    engine_type == Engines::EngineTypes::Fermi2D
                                ? VideoCommon::GpuSplit::Effect::Gpu
                                : VideoCommon::GpuSplit::Effect::Unknown;
        SCOPE_EXIT {
            if (writer) {
                split.NoteWriter();
            }
        };
        if (split.Active()) {
            const GPUVAddr segment = dma_state.dma_get + dma_state.dma_word_offset;
            const GPUVAddr* const opt_segment = WantsSegment() ? &segment : nullptr;
            if (split.FrontMacros()) {
                const auto type = subchannel_type[dma_state.subchannel];
                if (type == Engines::EngineTypes::Maxwell3D) {
                    auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(subchannel);
                    if (maxwell3d->GetNativeMacroEngine().native_turing) {
                        maxwell3d->FrontCallMultiMethod(system, split, dma_state.method, base_start,
                                                        num_methods, dma_state.method_count);
                        return;
                    }
                } else if (type == Engines::EngineTypes::KeplerCompute) {
                    auto* const compute = static_cast<Engines::KeplerCompute*>(subchannel);
                    if (compute->FrontRunsMacros()) {
                        compute->FrontCallMultiMethod(system, split, dma_state.method, base_start,
                                                      num_methods, dma_state.method_count, opt_segment);
                        return;
                    }
                }
            }
            split.MultiMethod(subchannel, dma_state.method, base_start, num_methods,
                              dma_state.method_count, opt_segment, effect);
            return;
        }
        VideoCommon::Nx2Profile::Scope method_scope{VideoCommon::Nx2Profile::Zone::Method};
        subchannel->ConsumeSink(system);
        subchannel->current_dma_segment = dma_state.dma_get + dma_state.dma_word_offset;
        subchannel->CallMultiMethod(system, dma_state.method, base_start, num_methods, dma_state.method_count);
    }
}

bool DmaPusher::ResnapshotEnabled() {
    static const char* const value = std::getenv("EDEN_NX2_RESNAPSHOT");
    if (value != nullptr) {
        return value[0] != '0';
    }
    return !Common::Nx2LikeOcarina::Has(Common::Nx2LikeOcarina::NoResnapshot);
}

void DmaPusher::RefreshSnapshot(CommandList& list, u64 now, size_t first) {
    list.snapshot_suspensions = now;
    const u64 start = Common::Nx2SchedTrace::On() ? Common::Nx2SchedTrace::Now() : 0;
    u64 copied = 0;
    SCOPE_EXIT {
        if (start != 0) [[unlikely]] {
            Common::Nx2SchedTrace::NoteGpu(Common::Nx2SchedTrace::Gpu::Refresh, copied,
                                           Common::Nx2SchedTrace::Now() - start);
        }
    };
    for (size_t i = first; i < list.command_lists.size() && i < list.submitted_offsets.size();
         ++i) {
        const CommandListHeader& entry = list.command_lists[i];
        copied += entry.size;
        const u32 offset = list.submitted_offsets[i];
        if (offset + entry.size > list.submitted_words.size()) {
            continue;
        }
        memory_manager.ReadBlockUnsafe(entry.addr, list.submitted_words.data() + offset,
                                       entry.size * sizeof(u32));
    }
    list.deferred_entries.clear();
    list.front_deferred_cursor = 0;
    list.front_deferred_index = 0;
}

void DmaPusher::RefreshDeferredEntries(CommandList& list) {
    for (const u32 i : list.deferred_entries) {
        if (i >= list.command_lists.size() || i >= list.submitted_offsets.size()) {
            continue;
        }
        const CommandListHeader& entry = list.command_lists[i];
        const u32 offset = list.submitted_offsets[i];
        if (offset + entry.size > list.submitted_words.size()) {
            continue;
        }
        memory_manager.ReadBlockUnsafe(entry.addr, list.submitted_words.data() + offset,
                                       entry.size * sizeof(u32));
    }
    list.deferred_entries.clear();
    list.front_deferred_cursor = 0;
    list.front_deferred_index = 0;
}

bool DmaPusher::IsGpuWrittenCommandsFront(GPUVAddr address, size_t size) {
    if (!Tegra::g_nx2_ampere.load(std::memory_order_relaxed) || size == 0) {
        return false;
    }
    const u64 serial = memory_manager.GetMapSerial();
    for (GPUVAddr page = address & ~GPUVAddr{0xfff}; page < address + size; page += 0x1000) {
        if (page != written_gpu_page || serial != written_map_serial) {
            written_device_page = memory_manager.GpuToCpuAddress(page);
            written_host_page = std::as_const(memory_manager).GetSpan(page, 0x1000);
            written_gpu_page = page;
            written_map_serial = serial;
        }
        // The back can mark a previously clean page between any two entries.
        if (written_device_page && Tegra::Nx2IsGpuWritten(*written_device_page)) {
            return true;
        }
    }
    return false;
}

bool DmaPusher::IsGpuWrittenCommands(GPUVAddr address, size_t size) {
    if (!Tegra::g_nx2_ampere.load(std::memory_order_relaxed) || size == 0) {
        return false;
    }
    for (GPUVAddr page = address & ~GPUVAddr{0xfff}; page < address + size; page += 0x1000) {
        if (const auto device = memory_manager.GpuToCpuAddress(page);
            device && Tegra::Nx2IsGpuWritten(*device)) {
            return true;
        }
    }
    return false;
}

// EDEN_NX2_LIST_SPECULATE=<n> (Mario Kart World, experimental): a command list GPU work writes
// is parsed from the copy read the last time at its address, without waiting for that work, n-1
// times out of n; the n-th read waits and refreshes the copy. 99.4% of these lists read the same
// words as the time before; the refreshes count how often the copy had gone stale.
namespace {
struct ListSpeculation {
    struct Entry {
        std::vector<u32> words;
        u32 uses{};
        u32 stable{}; ///< Refreshes in a row that found the same words.
        std::chrono::steady_clock::time_point read{}; ///< When `words` was read.
    };
    std::unordered_map<GPUVAddr, Entry> lists;
    u64 speculated{}, refreshed{}, stale{};
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    static u32 Every() {
        static const u32 every = [] {
            const char* value = std::getenv("EDEN_NX2_LIST_SPECULATE");
            return value != nullptr ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 0U;
        }();
        return every;
    }
    void Report() {
        const auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::seconds(10)) {
            return;
        }
        last = now;
        LOG_INFO(HW_GPU,
                 "List speculation: {} lists parsed without waiting, {} refreshed, {} of those "
                 "had changed",
                 speculated, refreshed, stale);
    }
};
ListSpeculation g_list_speculation;
} // Anonymous namespace

namespace {
// This build, Ocarina of Time: its lists change about one time in ten, and a stale one flickers.
// A list is parsed from its copy only after EDEN_NX2_OOT_LIST_STABLE (default 3) refreshes in a
// row found the same words, and refreshed every EDEN_NX2_OOT_LIST_EVERY (default 4) reads.
bool OcarinaLists() {
    return Settings::GetCurrentProgramID() == Common::GameIds::OcarinaOfTimeProgramId;
}
u32 OcarinaListEnv(const char* name, u32 fallback) {
    const char* value = std::getenv(name);
    return value != nullptr ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : fallback;
}
} // Anonymous namespace

bool DmaPusher::Nx2SpeculateList(GPUVAddr address, u32 count) {
    static const u32 oot_every = OcarinaListEnv("EDEN_NX2_OOT_LIST_EVERY", 4);
    static const u32 oot_stable = OcarinaListEnv("EDEN_NX2_OOT_LIST_STABLE", 3);
    const bool ocarina = OcarinaLists();
    const u32 every = ocarina ? oot_every : ListSpeculation::Every();
    const u32 min_stable = ocarina ? oot_stable : 0;
    if (every <= 1 || count == 0 ||
        !Common::Nx2Fast::ForTitle(Common::Nx2Fast::ListSpeculate)) {
        return false;
    }
    auto& spec = g_list_speculation;
    const auto it = spec.lists.find(address);
    if (it == spec.lists.end() || it->second.words.size() != count ||
        it->second.stable < min_stable) {
        return false;
    }
    // Debug knob 2 (debug_knobs 4): every list waits, to tell what a former one draws.
    if (Settings::GetDebugKnobAt(2)) {
        return false;
    }
    // v532: Mario Kart World draws its grass twice from one count: its depth, then its colour.
    // Refreshed every 8th read, a count that had changed was a former one for the depth and the new
    // one for the colour, every 4th frame: the blades in between stayed black. All the reads of a
    // frame agree now: every one of them waits, or none does; and a list seen to change waits in
    // every frame until it has settled. v533: Ocarina of Time too.
    // EDEN_NX2_LIST_PHASE=0: every n-th read, as before.
    static const bool by_frame = [] {
        const char* value = std::getenv("EDEN_NX2_LIST_PHASE");
        return value == nullptr || value[0] != '0';
    }();
    if (by_frame) {
        static const u32 settled = OcarinaListEnv("EDEN_NX2_LIST_STABLE", 2);
        const u64 period = ocarina ? every : (std::max)(every / 2, 2U);
        if (it->second.stable < (ocarina ? min_stable : settled) ||
            // v564: Mario Kart World's crowd has a list for its depth and another, elsewhere, for its
            // colour: read again in different frames, they disagreed half the time and the people
            // flickered black. All its lists are read again in the same frame.
            (parsed_guest_frame + (ocarina ? address >> 16 : 0)) % period == 0) {
            return false;
        }
    } else if (++it->second.uses >= every) {
        return false;
    }
    // Only lists on pages GPU work wrote come here (the caller checked the others).
    bool gpu_written = false;
    for (GPUVAddr page = address & ~GPUVAddr{0xfff}; page < address + u64{count} * 4;
         page += 0x1000) {
        if (const auto device = memory_manager.GpuToCpuAddress(page);
            device && Tegra::Nx2IsGpuWritten(*device)) {
            gpu_written = true;
        }
    }
    if (!gpu_written) {
        return false;
    }
    command_headers.resize_destructive(count);
    std::memcpy(command_headers.data(), it->second.words.data(), size_t{count} * sizeof(u32));
    ++spec.speculated;
    spec.Report();
    return true;
}

void DmaPusher::Nx2NoteSpeculatedList(GPUVAddr address, std::span<const CommandHeader> words) {
    if (ListSpeculation::Every() <= 1 && !OcarinaLists()) {
        return;
    }
    auto& spec = g_list_speculation;
    if (spec.lists.size() > 4096) {
        spec.lists.clear();
    }
    auto& entry = spec.lists[address];
    bool same = false;
    if (entry.words.size() == words.size()) {
        ++spec.refreshed;
        same = true;
        for (size_t i = 0; i < words.size(); ++i) {
            if (entry.words[i] != words[i].argument) {
                ++spec.stale;
                same = false;
                break;
            }
        }
    }
    entry.stable = same ? entry.stable + 1 : 0;
    entry.words.resize(words.size());
    for (size_t i = 0; i < words.size(); ++i) {
        entry.words[i] = words[i].argument;
    }
    entry.uses = 0;
    entry.read = std::chrono::steady_clock::now();
    spec.Report();
}

// EDEN_NX2_LIST_DIFF=1 (Mario Kart World): what changes in the command lists GPU work writes,
// word by word against the previous contents at the same address, by the method each word feeds.
void DmaPusher::Nx2NoteGpuWrittenList(GPUVAddr address, std::span<const CommandHeader> words) {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_LIST_DIFF");
        return value != nullptr && value[0] == '1';
    }();
    if (!enabled) {
        return;
    }
    struct Stats {
        std::unordered_map<GPUVAddr, std::vector<u32>> previous;
        std::map<u32, u64> changed;   // (subchannel << 16 | method) or 0xffffffff for headers
        std::map<u32, u64> present;   // the same, every word
        std::map<u32, u64> sizes;
        u64 lists{}, same_lists{}, header_changes{}, dumped{};
        std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    };
    static Stats stats;
    ++stats.lists;
    ++stats.sizes[static_cast<u32>(words.size())];
    std::vector<u32> keys(words.size(), 0xffffffffU);
    for (size_t i = 0; i < words.size();) {
        const u32 h = words[i].argument;
        const u32 mode = h >> 29;
        const u32 method = h & 0x1fff;
        const u32 subchannel = (h >> 13) & 7;
        if (mode == 4) { // immediate: the header carries the data
            keys[i] = (subchannel << 16) | method | 0x8000;
            ++i;
            continue;
        }
        const u32 count = (h >> 16) & 0x1fff;
        ++i;
        for (u32 k = 0; k < count && i < words.size(); ++k, ++i) {
            const u32 m = mode == 1 ? method + k : mode == 5 ? method + (k == 0 ? 0 : 1) : method;
            keys[i] = (subchannel << 16) | (m & 0x1fff);
        }
    }
    auto& previous = stats.previous[address];
    const bool comparable = previous.size() == words.size();
    bool any = false;
    for (size_t i = 0; i < words.size(); ++i) {
        ++stats.present[keys[i]];
        if (comparable && previous[i] != words[i].argument) {
            any = true;
            ++stats.changed[keys[i]];
            if (keys[i] == 0xffffffffU) {
                ++stats.header_changes;
            }
        }
    }
    if (comparable && !any) {
        ++stats.same_lists;
    }
    static std::map<size_t, u32> dumped_sizes;
    static std::map<size_t, u32> dumped_changed;
    if (dumped_sizes[words.size()]++ < 3 || (any && dumped_changed[words.size()]++ < 3)) {
        std::string text;
        for (size_t i = 0; i < words.size() && i < 40; ++i) {
            text += fmt::format(" {:08x}", words[i].argument);
        }
        const auto engine = subchannel_type[dma_state.subchannel];
        LOG_INFO(HW_GPU,
                 "GPU-written list {:#x} ({} words), pending method {:#x} x{} sc{} engine {} "
                 "non-incr {} changed vs last {}:{}",
                 address, words.size(), dma_state.method, dma_state.method_count,
                 dma_state.subchannel, static_cast<u32>(engine), dma_state.non_incrementing,
                 comparable && !(comparable && std::equal(previous.begin(), previous.end(),
                                                          words.begin(), [](u32 a, const CommandHeader& b) {
                                                              return a == b.argument;
                                                          })),
                 text);
    }
    previous.assign(words.size(), 0);
    for (size_t i = 0; i < words.size(); ++i) {
        previous[i] = words[i].argument;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - stats.last < std::chrono::seconds(10)) {
        return;
    }
    stats.last = now;
    std::vector<std::pair<u32, u64>> top(stats.changed.begin(), stats.changed.end());
    std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.second > b.second; });
    std::string changed;
    for (size_t i = 0; i < top.size() && i < 16; ++i) {
        changed += top[i].first == 0xffffffffU
                       ? fmt::format(" header x{} (of {})", top[i].second,
                                     stats.present[top[i].first])
                       : fmt::format(" sc{} {:#x}{} x{} (of {})", (top[i].first >> 16) & 7,
                                     top[i].first & 0x1fff,
                                     (top[i].first & 0x8000) ? "i" : "", top[i].second,
                                     stats.present[top[i].first]);
    }
    std::vector<std::pair<u32, u64>> sizes(stats.sizes.begin(), stats.sizes.end());
    std::sort(sizes.begin(), sizes.end(), [](auto& a, auto& b) { return a.second > b.second; });
    std::string size_text;
    for (size_t i = 0; i < sizes.size() && i < 8; ++i) {
        size_text += fmt::format(" {}w x{}", sizes[i].first, sizes[i].second);
    }
    LOG_INFO(HW_GPU,
             "GPU-written lists: {} read, {} identical to the last at their address, {} addresses; "
             "sizes:{} | changed words by method:{}",
             stats.lists, stats.same_lists, stats.previous.size(), size_text, changed);
    if (stats.previous.size() > 4096) {
        stats.previous.clear();
    }
}

bool DmaPusher::ReadGpuWrittenCommands(GPUVAddr address, u32 count) {
    // The pages are marked as command list pages: from the next write on, the buffer cache copies
    // them to host memory right after the dispatch or copy that writes them and submits. The
    // front then waits only for the back to run that work and for the GPU to finish the copy, not
    // for everything queued and a cache flush (FlushGpuWrittenCommands: ~400 GPU round trips a
    // second in a Mario Kart World race, during which the back had nothing to do). Pages
    // FlushGpuWrittenCommands flushed whole and no GPU work wrote since are read from guest
    // memory.
    if (!Tegra::g_nx2_ampere.load(std::memory_order_relaxed) || count == 0 ||
        rasterizer == nullptr) {
        return false;
    }
    const GPUVAddr end = address + u64{count} * sizeof(u32);
    bool written = false;
    for (GPUVAddr page = address & ~GPUVAddr{0xfff}; page < end; page += 0x1000) {
        if (const auto device = memory_manager.GpuToCpuAddress(page);
            device && Tegra::Nx2IsGpuWritten(*device)) {
            Tegra::Nx2MarkCommandListPage(*device);
            written = true;
        }
    }
    if (!written) {
        return false;
    }
    auto& split = VideoCommon::GpuSplit::Get();
    if (split.Active()) {
        VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::ListWriters};
        split.WaitForWriters();
    }
    bool past_sync = !split.Active();
    using GpuWrittenList = VideoCore::RasterizerInterface::GpuWrittenList;
    command_headers.resize_destructive(count);
    // The words read here a moment ago, in case the GPU is late (nx2_list_budget.h).
    const std::vector<u32>* last_words = nullptr;
    if (VideoCommon::Nx2ListBudget::BudgetNs() != 0 && OcarinaLists()) {
        const auto it = g_list_speculation.lists.find(address);
        if (it != g_list_speculation.lists.end() && it->second.words.size() == count &&
            std::chrono::steady_clock::now() - it->second.read < std::chrono::milliseconds{250}) {
            last_words = &it->second.words;
        }
    }
    VideoCommon::Nx2ListBudget::g_state.allowed = last_words != nullptr;
    list_words_late = false;
    u8* const out = reinterpret_cast<u8*>(command_headers.data());
    for (GPUVAddr chunk = address; chunk < end;) {
        const GPUVAddr chunk_end = (std::min)(end, (chunk & ~GPUVAddr{0xfff}) + 0x1000);
        const std::span<u8> part{out + (chunk - address), static_cast<size_t>(chunk_end - chunk)};
        const auto device = memory_manager.GpuToCpuAddress(chunk);
        if (!device) {
            return false;
        }
        GpuWrittenList where = GpuWrittenList::Synced;
        if (Tegra::Nx2IsGpuWritten(*device)) {
            where = rasterizer->ReadGpuWrittenCommandList(*device, part, past_sync);
            if (where == GpuWrittenList::NeedsSync) {
                {
                    VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::ListSync};
                    split.WaitForSync();
                }
                past_sync = true;
                where = rasterizer->ReadGpuWrittenCommandList(*device, part, true);
            }
        }
        if (where == GpuWrittenList::Late && last_words != nullptr) {
            std::memcpy(out, last_words->data(), size_t{count} * sizeof(u32));
            list_words_late = true;
            // Better than former counts: the host GPU reads this one when it draws. Not for every
            // such draw (EDEN_NX2_INDIRECT_TASK): most are empty, and the CPU skips those.
            auto* const engine = subchannels[dma_state.subchannel];
            if (count == 2 && dma_state.method_count == 2 && command_resume_offset == 0 &&
                !dma_state.non_incrementing && split.Active() && engine != nullptr &&
                subchannel_type[dma_state.subchannel] == Engines::EngineTypes::Maxwell3D &&
                dma_state.method >= MacroRegistersStart &&
                static_cast<Engines::Maxwell3D*>(engine)->FrontTakeIndirectArrays(
                    dma_state.method, dma_state.dma_get, true)) {
                ++VideoCommon::Nx2ListBudget::g_state.indirect;
            }
            return true;
        }
        if (where == GpuWrittenList::Unknown || where == GpuWrittenList::Late) {
            return false;
        }
        if (where == GpuWrittenList::Synced) {
            memory_manager.ReadBlockUnsafe(chunk, part.data(), part.size());
        }
        chunk = chunk_end;
    }
    return true;
}

void DmaPusher::FlushGpuWrittenCommands(GPUVAddr address, size_t size) {
    // Title 1 runs small command lists its culling dispatches fill in each frame. Accurate GPU
    // mode reads every command list through the caches (safe reads); here only the ones on pages
    // the GPU has written are, or their draws run with an older frame's words (trees vanish).
    // These are the lists ReadGpuWrittenCommands can't take from a copy or guest memory (a page's
    // first list, or pages draws write too).
    if (!IsGpuWrittenCommands(address, size)) {
        return;
    }
    // The caches belong to the split's back: it first runs what the front queued (the dispatch
    // that writes these words among it). The whole pages are flushed: their next lists read
    // guest memory until GPU work writes them again.
    static const bool miss_log = [] {
        const char* value = std::getenv("EDEN_NX2_LIST_MISS_LOG");
        return value != nullptr && value[0] == '1';
    }();
    const auto flush_begin = std::chrono::steady_clock::now();
    bool flushed = false;
    SCOPE_EXIT {
        if (!miss_log) {
            return;
        }
        static u64 calls{}, flushes{}, ns{};
        static auto last = std::chrono::steady_clock::now();
        ++calls;
        flushes += flushed;
        ns += static_cast<u64>((std::chrono::steady_clock::now() - flush_begin).count());
        if (std::chrono::steady_clock::now() - last > std::chrono::seconds{10}) {
            last = std::chrono::steady_clock::now();
            auto& miss = VideoCommon::g_nx2_list_miss;
            LOG_INFO(HW_GPU,
                     "GPU-written list flushes (10 s): {} lists, {} flushed, {:.1f} ms; copy "
                     "misses: {} unseen pages, {} no copy, {} stale copy, {} outside the copy",
                     calls, flushes, ns / 1e6, miss[0].exchange(0), miss[1].exchange(0),
                     miss[2].exchange(0), miss[3].exchange(0));
            calls = flushes = ns = 0;
        }
    };
    VideoCommon::GpuSplit::Get().Drain(VideoCommon::DrainSite::ListFlush);
    const GPUVAddr first_page = address & ~GPUVAddr{0xfff};
    const GPUVAddr end_page = (address + size + 0xfff) & ~GPUVAddr{0xfff};
    if (memory_manager.IsMemoryDirty(first_page, end_page - first_page,
                                     VideoCommon::CacheType::BufferCache)) {
        flushed = true;
        // The download records into the Vulkan scheduler, which the split's back owns: a drained
        // back still submits from its idle hook, so the front must not flush these pages itself.
        VideoCommon::GpuSplit::Get().Run(
            [memory = &memory_manager, first_page, size = end_page - first_page] {
                memory->FlushRegion(first_page, size, VideoCommon::CacheType::BufferCache);
            },
            VideoCommon::DrainSite::ListFlush);
    }
    if (rasterizer == nullptr) {
        return;
    }
    for (GPUVAddr page = first_page; page < end_page; page += 0x1000) {
        if (const auto device = memory_manager.GpuToCpuAddress(page);
            device && Tegra::Nx2IsCommandListPage(*device)) {
            rasterizer->NoteGpuWrittenCommandListSynced(*device);
        }
    }
}

void DmaPusher::ReportUnboundSubchannel() {
    // Methods sent to a subchannel with no engine (no SetObject yet) are dropped.
    static std::atomic<u32> reported{};
    if (reported.fetch_add(1) < 8) {
        LOG_WARNING(HW_GPU, "Dropping method {:#x} on unbound subchannel {}", dma_state.method,
                    dma_state.subchannel);
    }
}

void DmaPusher::CheckSubmitHash(const CommandListHeader& header, u64 submit_hash) {
    std::vector<u32> words(header.size);
    memory_manager.ReadBlockUnsafe(header.addr, words.data(), words.size() * sizeof(u32));
    static std::atomic<u64> checked{};
    static std::atomic<u64> changed{};
    ++checked;
    if (HashPushbufferWords(words) != submit_hash) {
        if (changed.fetch_add(1) < 16) {
            LOG_WARNING(HW_GPU, "pushbuffer entry {:#x}+{:#x} changed between submit and execution",
                        header.addr.Value(), header.size.Value());
        }
    }
    if ((checked % 20000) == 0) {
        LOG_WARNING(HW_GPU, "pushbuffer check: {} of {} entries changed after submit",
                    changed.load(), checked.load());
    }
}

void DmaPusher::RecordParsedEntry(const CommandListHeader& header,
                                  std::span<const CommandHeader> commands) {
    if (!g_record_parsed_entries) {
        return;
    }
    u64 hash = 0xcbf29ce484222325ULL;
    for (const CommandHeader& command : commands) {
        hash = (hash ^ command.argument) * 0x100000001b3ULL;
    }
    parsed_entries[parsed_entry_count++ % parsed_entries.size()] = {header.addr, static_cast<u32>(header.size), hash};
}

void DmaPusher::DumpCurrentEntry(const char* reason) {
    // Entries whose memory changed after they were parsed (the CPU rewrote them meanwhile).
    for (size_t i = 0; i < std::min(parsed_entry_count, parsed_entries.size()); ++i) {
        const auto& entry = parsed_entries[(parsed_entry_count - 1 - i) % parsed_entries.size()];
        std::vector<u32> words(entry.size);
        memory_manager.ReadBlockUnsafe(entry.address, words.data(), words.size() * sizeof(u32));
        u64 hash = 0xcbf29ce484222325ULL;
        for (const u32 word : words) {
            hash = (hash ^ word) * 0x100000001b3ULL;
        }
        LOG_WARNING(HW_GPU, "  parsed -{}: {:#x}+{:#x} {}", i, entry.address, entry.size,
                    hash == entry.hash ? "unchanged" : "CHANGED since parsed");
    }
    // EDEN_NX2_PB_DUMP=<file>: also write the whole command list (u64 address, u32 size and the
    // current words of every entry, then the current entry index) for offline replay.
    if (static const char* const path = std::getenv("EDEN_NX2_PB_DUMP");
        path != nullptr && !dma_pushbuffer.empty()) {
        if (std::FILE* file = std::fopen(path, "wb")) {
            const auto& lists = dma_pushbuffer.front().command_lists;
            const u64 current = dma_pushbuffer_subindex;
            const u64 count = lists.size();
            std::fwrite(&count, sizeof(count), 1, file);
            std::fwrite(&current, sizeof(current), 1, file);
            for (const CommandListHeader& header : lists) {
                const u64 address = header.addr;
                const u32 size = static_cast<u32>(header.size);
                std::vector<u32> words(size);
                memory_manager.ReadBlockUnsafe(address, words.data(), words.size() * sizeof(u32));
                std::fwrite(&address, sizeof(address), 1, file);
                std::fwrite(&size, sizeof(size), 1, file);
                std::fwrite(words.data(), sizeof(u32), words.size(), file);
            }
            std::fclose(file);
        }
    }
    LOG_WARNING(HW_GPU, "pushbuffer dump ({}): method={:#x} sub={} count={} non_inc={} get={:#x}",
                reason, dma_state.method, dma_state.subchannel, dma_state.method_count,
                dma_state.non_incrementing, dma_state.dma_get);
    if (dma_pushbuffer.empty()) {
        return;
    }
    const auto& lists = dma_pushbuffer.front().command_lists;
    const size_t first = dma_pushbuffer_subindex >= 2 ? dma_pushbuffer_subindex - 2 : 0;
    for (size_t i = first; i <= dma_pushbuffer_subindex && i < lists.size(); ++i) {
        const CommandListHeader& header = lists[i];
        LOG_WARNING(HW_GPU, "  entry {} of {}: addr={:#x} size={:#x}", i, lists.size(),
                    header.addr.Value(), header.size.Value());
        for (u64 word = 0; word < std::min<u64>(header.size, 0x80); word += 8) {
            std::string gpu_line;
            std::string cpu_line;
            for (u64 j = word; j < std::min<u64>(header.size, word + 8); ++j) {
                const GPUVAddr address = header.addr + j * sizeof(u32);
                const u32 gpu_value = memory_manager.Read<u32>(address);
                const u32 cpu_value = system.ApplicationMemory().Read32(address);
                gpu_line += fmt::format(" {:08x}", gpu_value);
                cpu_line += gpu_value == cpu_value ? std::string(" ........")
                                                   : fmt::format(" {:08x}", cpu_value);
            }
            LOG_WARNING(HW_GPU, "    +{:03x}:{}", word * 4, gpu_line);
            LOG_WARNING(HW_GPU, "    cpu :{}", cpu_line);
        }
    }
}

void DmaPusher::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
}

} // namespace Tegra
