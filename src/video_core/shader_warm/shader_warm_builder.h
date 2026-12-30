// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/common_types.h"

namespace Core {
class System;
}

namespace VideoCommon::ShaderWarm {

/// Where the shader precache file of a title lives: next to its pipeline cache
/// (<shader dir>/<title id>/warm-compute.bin). It holds the compute programs found in the game
/// files, in pipeline cache format with no recorded reads.
std::filesystem::path ComputeWarmPath(u64 title_id);

/// The graphics programs of the game files and which go together (<title id>/warm-graphics.bin,
/// zstd): "EGLWARM4", u32 version, u32 programs, u32 variations; a program is u32 stage, u64 key
/// hash, u32 size and its laid out code (stage + 0x100: Maxwell code as it is), u32 size and its compiler constants, 23 u32 of mesh state
/// (task and mesh programs); a variation seven u32 program numbers (vertex, tessellation
/// control and evaluation, geometry, fragment, task, mesh), ~0 for none.
std::filesystem::path GraphicsWarmPath(u64 title_id);

using GraphicsVariation = std::array<u32, 7>;
/// SET_MESH_SHADER_A, _B and SET_MESH_INIT_SHADER, then the per-primitive output header.
using MeshState = std::array<u32, 3 + 20>;

struct GraphicsWarmFile {
    struct Program {
        u32 stage;
        u64 hash;
        std::vector<u8> code;
        std::vector<u8> constants;
        bool maxwell{};   ///< Of a Switch 1 title: its code as the game has it
        MeshState mesh{}; ///< Of a mesh program words 0, 1 and the header; of a task program word 2
    };
    std::vector<Program> programs;
    std::vector<GraphicsVariation> variations;
    /// Vertex and fragment programs stored without saying which go together, in file order with
    /// the repeated ones; ~0 between archives.
    std::vector<u32> loose;
};
/// Empty when there is no such file, or it is damaged or of another version.
std::optional<GraphicsWarmFile> ReadGraphicsWarmFile(const std::filesystem::path& path);

/// "Pre-compile Shaders" of the game list: the game is started up to its loading screen, its
/// shaders are compiled into the driver's cache there, then it is closed without running.
enum class PrecompileMode : int {
    None,
    Heavy, ///< Each fragment program of HeavyProgramSize or more, once
    All,   ///< Every set of programs of the game files
};
constexpr size_t HeavyProgramSize = 8 * 1024;

/// The request (set by the frontend before the boot) and how far it is.
struct Precompile {
    std::atomic<PrecompileMode> mode{PrecompileMode::None};
    std::atomic_bool stop{};       ///< The user stops it: what is built stays built
    std::atomic<size_t> done{};    ///< Sets built, those of earlier runs included
    std::atomic<size_t> total{};
    std::atomic<u64> weight_done{}; ///< Of this run, in bytes of code to compile
    std::atomic<u64> weight_total{};
    std::atomic<s64> start_us{};   ///< steady_clock, when the first of this run began
};
Precompile& CurrentPrecompile();

/// One pipeline to build: programs of the file (as in GraphicsWarmFile::variations), the hash
/// naming the set, and its share of the work (a program counts fully once, then little).
struct PlannedSet {
    GraphicsVariation programs;
    u64 id;
    u64 weight;
    bool new_fragment; ///< The first set with its fragment program
};
/// The sets of `mode`, new fragment programs first, the largest first. Fragment programs the game
/// files name no vertex program for get one that writes all they read (All only).
std::vector<PlannedSet> PlanGraphics(const GraphicsWarmFile& file, PrecompileMode mode);

/// Hash of the programs drawn together: the key hashes of a variation's programs.
u64 GraphicsSetId(const std::array<u64, 7>& hashes);

/// Sets built before (warm-graphics.done) and how often each was tried. The header names the
/// driver; an empty header accepts any.
std::filesystem::path PrecompileDonePath(u64 title_id);

/// The set a thread compiles right now, for the crash handler: a driver can end the program on a
/// set (AMD's did, in its compiler).
struct BuildingSet {
    u64 set{}; ///< PlannedSet::id, 0 when none
    u64 driver{};
    std::array<u64, 7> hashes{};
    u64 state{}; ///< Which of the set's guessed states
};
BuildingSet& CurrentBuildingSet();
/// Sets that ended the program with this driver (warm-graphics.bad): never built ahead again.
std::vector<BuildingSet> ReadCrashedSets(u64 title_id, u64 driver);
/// What a build in the game must avoid for a set, by the crashes ReadCrashedSets found.
/// The states are those of the game's own builds (BuildingSet::state), found as bits.
constexpr u64 RuntimePartsState = 100;
constexpr u64 RuntimeWholeState = 101;
constexpr u64 RuntimeRebuildState = 102; ///< The whole one replacing a linked one
constexpr u32 AvoidParts = 1;
constexpr u32 AvoidWhole = 2;
constexpr u32 AvoidRebuild = 4;
u32 FindCrashedBuild(u64 set);
/// From the crash handler, on the thread that crashed. True when it was compiling a set ahead:
/// the set is written down, and the program can start again to go on with the others.
bool NoteCrashedSet();
/// The game whose shaders are compiled, as given to the program, for the start after a crash.
std::wstring& PrecompileGamePath();
struct PrecompileDone {
    std::unordered_map<u64, u32> sets;
    std::vector<u64> order;
};
struct PrecompileDoneHeader {
    std::array<char, 8> magic{'E', 'G', 'L', 'G', 'D', 'O', 'N', '5'};
    u32 driver{};
    u32 device_id{};
    u32 cache_version{};
    u32 reserved{};
};
PrecompileDone ReadPrecompileDone(const std::filesystem::path& path,
                                  const PrecompileDoneHeader* expected);

/// What is left to compile of a title, for the game list (<title id>/precompile.txt): written after
/// a scan of the game files and after each run, read without opening them.
struct PrecompileSummary {
    struct Choice {
        size_t sets{};
        size_t done{};
        u64 weight_left{};
    };
    Choice heavy;
    Choice all;
};
/// Counts from the files of the title, and writes them down.
PrecompileSummary SummarizePrecompile(u64 title_id, const GraphicsWarmFile& file);
/// Empty before the first scan.
std::optional<PrecompileSummary> ReadPrecompileSummary(u64 title_id);

/// Threads a pre-compilation uses.
size_t PrecompileThreads();
/// How long `weight` bytes take on this computer: from the speed measured by the last run here,
/// else from a short test of the processor.
double EstimatePrecompileSeconds(u64 weight);
/// Keeps the speed of a run for the next estimates.
void RecordPrecompileSpeed(u64 weight, double seconds);

/// "Already precached" marker of a precache file (same folder, extension .done), written by the
/// emulator after the precache ran to the end. A matching marker skips the precache at boot.
std::filesystem::path WarmMarkerPath(const std::filesystem::path& warm_file);

/// Entry count of a precache file, written by the builder next to it (extension .count): the
/// entry count and the file's size. The file format has no count, so the loading screen shows
/// exact progress only with this.
std::filesystem::path WarmCountPath(const std::filesystem::path& warm_file);

/// The entry count recorded for `warm_file`, or 0 when there is none or it was written for a
/// file of another size.
u64 ReadWarmCount(const std::filesystem::path& warm_file);

/// What a marker records: the precache file's size and last-write time, its entry count, the GPU
/// driver version and device ID and the pipeline cache version.
struct WarmStamp {
    u64 size{};
    s64 write_time{};
    u64 entries{};
    u32 driver{};
    u32 device_id{};
    u32 cache_version{};

    /// True when `other` was written for the same file, driver, device and cache version (the
    /// entry count is informative).
    [[nodiscard]] bool Matches(const WarmStamp& other) const noexcept {
        return size == other.size && write_time == other.write_time && driver == other.driver &&
               device_id == other.device_id && cache_version == other.cache_version;
    }
};

/// The stamp of `warm_file` as it is now, empty when its size or time cannot be read.
std::optional<WarmStamp> CurrentWarmStamp(const std::filesystem::path& warm_file, u64 entries,
                                          u32 driver, u32 device_id, u32 cache_version);

/// The marker of `warm_file`, empty when there is none or it cannot be read.
std::optional<WarmStamp> ReadWarmMarker(const std::filesystem::path& warm_file);

/// Writes the marker of `warm_file`. Returns false when it cannot be written.
bool WriteWarmMarker(const std::filesystem::path& warm_file, const WarmStamp& stamp);

/// True when the title has a precache file.
bool HasWarmFile(u64 title_id);

/// Removes the title's precache file, its marker and count and a leftover temporary file.
/// Returns false when a file exists but cannot be removed, with the reason in `error` when given.
bool DeleteWarmFiles(u64 title_id, std::string* error = nullptr);

struct Progress {
    std::string stage;   ///< "Reading game files", "Extracting shaders", "Converting", "Writing"
    size_t done{};       ///< Items done in this stage
    size_t total{};      ///< Items in this stage, 0 when unknown
    /// The whole build, 0 to 1: archive bytes read, weighted with programs converted. Never
    /// decreases.
    double fraction{};
    size_t programs{};   ///< Compute programs found so far
};

struct Result {
    bool ok{};
    std::string error;           ///< Empty when ok
    size_t archives{};           ///< Shader archives found in the game files
    size_t compute_programs{};   ///< Entries written to the precache file
    size_t skipped{};            ///< Programs that failed to extract or convert
    size_t graphics_programs{};  ///< Vertex and fragment programs found
    size_t graphics_sets{};      ///< Different sets of them drawn together
};

/// Why a precache file must be built again: missing, of another cache version, written by an
/// older builder (WarmBuilderVersion) or changed since. Empty when it is current.
std::optional<std::string> WarmFilesStale(const std::filesystem::path& warm_file);

/// At boot, before the disk cache loads: builds the precache file of the running Switch 2
/// program from its game file when WarmFilesStale. Returns true when it built one.
bool RefreshWarmFiles(Core::System& system, u64 title_id, std::stop_token stop);

/// Builds the precache file for the game at `game_path` (any format the loader opens, Switch 2
/// .nup first), from the user's own copy and keys, with no external tools. Runs on the calling
/// thread; `progress` is called from it, at most every 50 ms; stops early when `stop` is
/// requested.
Result BuildWarmFiles(Core::System& system, const std::filesystem::path& game_path, u64 title_id,
                      const std::function<void(const Progress&)>& progress,
                      std::stop_token stop);

/// The files of a game, and part of one: for the debug server, to learn a format the precache does
/// not read yet. `tree`: base, update or one of several programs, in that order.
struct GameFileEntry {
    u32 tree{};
    std::string path;
    u64 size{};
};
std::vector<GameFileEntry> ListGameFiles(Core::System& system,
                                         const std::filesystem::path& game_path);
std::vector<u8> ReadGameFile(Core::System& system, const std::filesystem::path& game_path, u32 tree,
                             std::string_view path, u64 offset, u64 size);

/// Overrides for BuildWarmFilesWith (tests and tools).
struct BuildOptions {
    /// Folder for warm-compute.bin; empty: <shader dir>/<title id>.
    std::filesystem::path output_dir;
    /// Conversion threads, 0: a quarter of the CPU threads, 2 to 6.
    size_t threads{};
};

/// BuildWarmFiles with an explicit output folder.
Result BuildWarmFilesWith(Core::System& system, const std::filesystem::path& game_path,
                          u64 title_id, const BuildOptions& options,
                          const std::function<void(const Progress&)>& progress,
                          std::stop_token stop);

} // namespace VideoCommon::ShaderWarm
