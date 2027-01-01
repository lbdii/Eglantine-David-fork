// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EDEN_NX2_JIT_WARM (on unless =0): the guest code blocks a run compiles are saved per title
// (cache/shader/<title>/jit_blocks.bin, every 10 s). The next run's emulated cores compile them
// ahead while idle (PhysicalCore::Idle), in 2 ms slices stopped by any interrupt, so code first
// met in a run (an action, an area) no longer stalls a core while it compiles: in Ocarina of Time
// 40-60k blocks a new action needed, a freeze each run, never twice in one.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "dynarmic/interface/jit_stats.h"

namespace Core::JitWarm {

inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_JIT_WARM");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

/// Code addresses are stored relative to the process's code start: modules load at a random base
/// each run (main at 0x8096b000, then 0x8075e000), so absolute ones never matched again.
constexpr u64 PcMask = (u64{1} << 56) - 1;
constexpr u64 CodeSpan = u64{1} << 28;

struct State {
    u64 program_id{};
    u64 base{};
    /// Of the program itself. What it loads later (Smash Ultimate: a module for each fighter and
    /// stage) is somewhere else each time: kept too, those blocks were never found again, and their
    /// list grew with each run until it filled the room for compiled code at start.
    u64 size{};
    std::filesystem::path file;
    std::vector<u64> warm;          ///< Last run's blocks, in the order they were compiled
    std::vector<u64> saved;         ///< Everything known (warm + this run's new ones)
    std::unordered_set<u64> known;
    std::mutex save_mutex;
    std::jthread saver;
};

inline std::atomic<State*>& Current() {
    static std::atomic<State*> current{nullptr};
    return current;
}

inline void Save(State& state) {
    std::vector<u64> fresh;
    {
        auto& recorder = Dynarmic::g_block_recorder;
        std::scoped_lock lock{recorder.mutex};
        fresh.swap(recorder.compiled);
    }
    std::scoped_lock lock{state.save_mutex};
    size_t added = 0;
    for (u64 value : fresh) {
        const u64 pc = value & PcMask;
        if (pc < state.base || pc - state.base >= state.size) {
            continue;
        }
        value = (value & ~PcMask) | (pc - state.base);
        if (state.known.insert(value).second) {
            state.saved.push_back(value);
            ++added;
        }
    }
    if (added == 0) {
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(state.file.parent_path(), ec);
    const auto temp = state.file.string() + ".tmp";
    if (std::FILE* f = std::fopen(temp.c_str(), "wb")) {
        const char magic[8] = {'E', 'G', 'L', 'J', 'I', 'T', '0', '2'};
        const u64 count = state.saved.size();
        bool ok = std::fwrite(magic, 1, 8, f) == 8 && std::fwrite(&count, 8, 1, f) == 1 &&
                  std::fwrite(state.saved.data(), 8, count, f) == count;
        ok = std::fclose(f) == 0 && ok;
        if (ok) {
            std::filesystem::rename(temp, state.file, ec);
        }
    }
}

/// The list to compile ahead for `program_id` (loaded on first call), or null.
inline const std::vector<u64>* List(u64 program_id, u64 code_base, u64 code_size) {
    if (!Enabled() || program_id == 0 || code_base == 0) {
        return nullptr;
    }
    State* state = Current().load(std::memory_order_acquire);
    if (state != nullptr && state->program_id == program_id && state->base == code_base) {
        return &state->warm;
    }
    static std::mutex start_mutex;
    std::scoped_lock lock{start_mutex};
    state = Current().load(std::memory_order_acquire);
    if (state != nullptr && state->program_id == program_id && state->base == code_base) {
        return &state->warm;
    }
    if (state != nullptr) {
        // Another run: the previous one stops saving (its blocks are already on disk).
        state->saver.request_stop();
    }
    // A new title: kept for the process (a previous one stays allocated: runs are few).
    auto* fresh = new State;
    fresh->program_id = program_id;
    fresh->file = Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir) /
                  fmt::format("{:016x}", program_id) / "jit_blocks.bin";
    if (std::FILE* f = std::fopen(fresh->file.string().c_str(), "rb")) {
        char magic[8]{};
        u64 count{};
        if (std::fread(magic, 1, 8, f) == 8 && std::memcmp(magic, "EGLJIT02", 8) == 0 &&
            std::fread(&count, 8, 1, f) == 1 && count < (u64{1} << 26)) {
            fresh->warm.resize(count);
            if (std::fread(fresh->warm.data(), 8, count, f) != count) {
                fresh->warm.clear();
            }
        }
        std::fclose(f);
    }
    fresh->base = code_base;
    fresh->size = code_size;
    const size_t stale = std::erase_if(
        fresh->warm, [code_size](u64 value) { return (value & PcMask) >= code_size; });
    if (stale != 0) {
        LOG_INFO(Core_ARM, "JIT warm-up: {} blocks of modules loaded elsewhere since are forgotten",
                 stale);
    }
    fresh->saved = fresh->warm;
    fresh->known.insert(fresh->warm.begin(), fresh->warm.end());
    // To this run's addresses.
    for (u64& value : fresh->warm) {
        value = (value & ~PcMask) | (((value & PcMask) + code_base) & PcMask);
    }
    LOG_INFO(Core_ARM, "JIT warm-up: {} blocks from the last run to compile ahead (code at {:#x}, {})",
             fresh->warm.size(), code_base, fresh->file.string());
    Dynarmic::g_block_recorder.enabled.store(true, std::memory_order_relaxed);
    fresh->saver = std::jthread([fresh](std::stop_token stop) {
        while (!stop.stop_requested()) {
            for (int i = 0; i < 100 && !stop.stop_requested(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            Save(*fresh);
        }
    });
    Current().store(fresh, std::memory_order_release);
    return &fresh->warm;
}

} // namespace Core::JitWarm
