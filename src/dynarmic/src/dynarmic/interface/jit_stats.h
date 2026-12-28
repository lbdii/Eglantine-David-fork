// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <vector>

namespace Dynarmic {

/// EDEN_NX2_JIT_BRANCH_LOG=1: each emulated core keeps its last indirect branches (calls and jumps
/// through a register: kind 1; returns the return stack did not have: 2), to choose how the
/// compiled code finds their targets. One ring per core that has run, filled by compiled code.
struct Nx2BranchLogEntry {
    std::uint32_t target;
    std::uint32_t link;
    std::uint32_t kind;
    std::uint32_t tsc;
};
inline constexpr std::size_t Nx2BranchLogSize = std::size_t{1} << 18;
struct Nx2BranchLogs {
    std::mutex mutex;
    std::vector<std::unique_ptr<Nx2BranchLogEntry[]>> logs;
};
inline Nx2BranchLogs g_nx2_branch_logs;
[[nodiscard]] inline bool Nx2BranchLogEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_JIT_BRANCH_LOG");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

/// Running totals over every JIT instance (read by the frontend's frame spike recorder).
struct JitStats {
    std::atomic<std::uint64_t> blocks_promoted{0}; ///< compiled ahead, then run: compiled again
    std::atomic<std::uint64_t> blocks_compiled{};
    std::atomic<std::uint64_t> compile_ns{}; ///< Translate, optimize and emit (x64 A64 only)
    std::atomic<std::uint64_t> fastmem_recompiles{}; ///< Blocks invalidated by a fastmem fault
    std::atomic<std::uint64_t> full_evictions{};  ///< Whole cache dropped: code space exhausted
    std::atomic<std::uint64_t> full_clears{};     ///< Whole cache dropped on request (ClearCache)
    std::atomic<std::uint64_t> range_invalidations{}; ///< Range invalidation batches applied
    std::atomic<std::uint64_t> max_compile_ns{};  ///< Slowest single block since last read
};

inline JitStats g_jit_stats;

/// The location descriptors (IR::LocationDescriptor values) of the A64 blocks compiled, for the
/// frontend to save and compile ahead next run (Jit::Precompile). Off until `enabled` is set.
struct BlockRecorder {
    std::atomic<bool> enabled{false};
    std::mutex mutex;
    std::vector<std::uint64_t> compiled;
};
inline BlockRecorder g_block_recorder;

} // namespace Dynarmic
