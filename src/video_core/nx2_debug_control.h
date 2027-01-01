// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"

/// Requests from the debug server (EDEN_NX2_DEBUG_SERVER, docs/nx2/debug-mcp.md) to the thread
/// that owns the rasterizer. The server posts them from its own thread; RasterizerVulkan takes
/// them at the end of each presented frame, so every cache they touch is used from its owner.
/// Without the server nothing is posted and the per-frame cost is one relaxed atomic load.
namespace VideoCore::Nx2Debug {

/// Ocarina of Time's auto exposure (Core::Nx2OotNative): measurements read, those not there yet,
/// and whether the last one is used again then (live switch).
struct Measurements {
    std::atomic<bool> keep{true};
    std::atomic<unsigned long long> reads{};
    std::array<std::atomic<unsigned long long>, 3> missing{};
    std::atomic<unsigned long long> caught{}; ///< Come back as the game wrote its zero
    std::array<std::atomic<u32>, 3> value{};   ///< Last read, as a float's bits
    std::array<std::atomic<u64>, 3> table{};   ///< Where
    std::array<std::atomic<u64>, 3> changes{}; ///< Reads that were not the one before
};
inline Measurements g_measurements;


struct CaptureRequest {
    u64 id;
    std::filesystem::path directory;
    bool sampled;
    /// The uniform and storage buffers of every draw and dispatch, and dispatch group counts.
    bool buffers;
    /// Sampled textures larger than this are listed but not read back; 0 reads back all.
    u64 sampled_max_bytes{};
    std::vector<u32> sampled_tics;
    /// Starts at the first draw into a small RGBA8 target (interface text), not at a frame end.
    bool at_text{};
};

/// A capture of several frames in a row, set before RequestCapture: how many, and the parts of the
/// image names to keep ("" keeps all). Read by the rasterizer thread once the capture is taken.
inline std::atomic<u32> g_capture_frames{1};
inline std::vector<std::string> g_capture_only;
/// Tests: each draw is a pass of its own, and only its first color target is kept.
inline std::atomic<bool> g_capture_each{false};
/// The sampled textures and buffers of these programs only (host shader hashes); empty: all.
inline std::vector<u64> g_capture_shaders;
template <typename Hashes>
[[nodiscard]] bool CaptureWants(const Hashes& hashes) {
    if (g_capture_shaders.empty()) {
        return true;
    }
    for (const u64 hash : hashes) {
        for (const u64 wanted : g_capture_shaders) {
            if (hash == wanted) {
                return true;
            }
        }
    }
    return false;
}

struct CaptureResult {
    std::string error;
};

struct GpuReadRequest {
    u64 id;
    u64 gpu_address;
    u64 size;
};

struct GpuReadResult {
    std::vector<u8> bytes;
    /// Tegra::MemoryManager::GetID of the address space that maps the whole range.
    u64 address_space;
    std::string error;
};

struct RejectChange {
    u64 generation;
    /// Whether a hash left the list, so programs rejected before must be lowered again.
    bool unrejected;
};

struct AstcFusionResult {
    bool supported;
    bool enabled;
    size_t marked_for_refresh;
};

struct AstcFusionRequest {
    std::optional<bool> enable;
    std::promise<AstcFusionResult> result;
};

/// Opens a debug server session (clears requests and rejections) or ends it (wakes waiters).
void BeginSession();
void EndSession();

/// Rasterizer thread: whether a debug request is waiting.
[[nodiscard]] bool HasRequests() noexcept;

/// Query or change fusion on the rasterizer thread at a frame boundary.
[[nodiscard]] std::future<AstcFusionResult> RequestAstcFusion(std::optional<bool> enable);
[[nodiscard]] std::optional<AstcFusionRequest> TakeAstcFusion();

/// Server thread: queues a frame capture; the rasterizer takes it at the next frame end.
void RequestCapture(CaptureRequest request);
/// Server thread: withdraws a capture that was not taken yet (it timed out).
void CancelCapture(u64 id);
/// Server thread: waits for the capture's manifest to be complete. Empty on timeout or when the
/// session ends.
[[nodiscard]] std::optional<CaptureResult> WaitCapture(u64 id, std::chrono::milliseconds timeout);
/// Rasterizer thread.
[[nodiscard]] std::optional<CaptureRequest> TakeCapture();
/// Frame dump writer thread, once the manifest summary is written (or the capture failed).
void FinishCapture(u64 id, CaptureResult result);

/// Server thread: queues a read of GPU virtual memory; the rasterizer takes it at the next frame
/// end, where the GPU's own reads of its address spaces run.
void RequestGpuRead(GpuReadRequest request);
/// Server thread: withdraws a read that was not taken yet (it timed out).
void CancelGpuRead(u64 id);
/// Server thread: empty on timeout or when the session ends.
[[nodiscard]] std::optional<GpuReadResult> WaitGpuRead(u64 id, std::chrono::milliseconds timeout);
/// Rasterizer thread.
[[nodiscard]] std::optional<GpuReadRequest> TakeGpuRead();
/// Rasterizer thread.
void FinishGpuRead(u64 id, GpuReadResult result);

/// Server thread: adds or removes native program keys or shader hashes (as EDEN_NX2_REJECT_HASH
/// takes them). Returns the generation to wait for.
u64 SetRejected(std::span<const u64> hashes, bool rejected);
[[nodiscard]] std::vector<u64> RejectedHashes();
/// Lowering: whether the debug server rejects this program. Cheap while the list is empty.
[[nodiscard]] bool IsRejected(u64 hash);
[[nodiscard]] bool AnyRejected() noexcept;
/// Rasterizer thread: the pending reject change, once.
[[nodiscard]] std::optional<RejectChange> TakeRejectChange();
/// Rasterizer thread: the cached programs of this generation were dropped.
void NoteRejectApplied(u64 generation);
/// Rasterizer thread: an applied change took hashes off the list (bumps UnrejectEpoch).
void NoteUnrejectApplied();
/// Changes after every applied change that took hashes off the list: caches of programs that
/// failed to dispatch must forget them, the debug server may have caused the failure.
[[nodiscard]] u64 UnrejectEpoch() noexcept;
/// Server thread: waits until the rasterizer applied the generation.
[[nodiscard]] bool WaitRejectApplied(u64 generation, std::chrono::milliseconds timeout);

} // namespace VideoCore::Nx2Debug
