// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <bit>
#include <cstdlib>
#include <ranges>
#include <string_view>
#include <tuple>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <fmt/format.h>
#include <zstd.h>

#include "common/cityhash.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/memory_detect.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/thread.h"
#include "core/core.h"
#include "common/lz4_compression.h"
#include "core/file_sys/card_image.h"
#include "core/file_sys/submission_package.h"
#include "core/loader/nso.h"
#include "core/file_sys/vfs/vfs_offset.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/loader/loader.h"
#include "video_core/shader_warm/maxwell_programs.h"
#include "video_core/shader_warm/shader_archives.h"
#include "video_core/nvn/shader/nvn_program_map.h"
#include "video_core/shader_warm/shader_warm_builder.h"
#include "video_core/shader_warm/warm_records.h"

namespace VideoCommon::ShaderWarm {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view StageReading = "Reading game files";
constexpr std::string_view StageExtracting = "Extracting shaders";
constexpr std::string_view StageConverting = "Converting";
constexpr std::string_view StageWriting = "Writing";
/// Conversions in flight (each holds a copy of its program).
constexpr size_t MaxPendingJobs = 2048;
/// Share of the progress bar for reading and extracting the archives; conversions run alongside
/// and only their tail after the last archive shows in the rest.
constexpr double ExtractionShare = 0.95;

fs::path TitleDir(u64 title_id) {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir) /
           fmt::format("{:016x}", title_id);
}

/// Where a title's own state is: EDEN_NX2_CACHE_TEST=<name> (tests) gives it a folder apart, next
/// to nothing of the user's.
fs::path StateDir(u64 title_id) {
    const char* const test = std::getenv("EDEN_NX2_CACHE_TEST");
    return test != nullptr && *test != '\0' ? TitleDir(title_id) / test : TitleDir(title_id);
}

struct ArchiveFile {
    std::string path; ///< Inside the RomFS, '/' separated (the archive identity)
    FileSys::VirtualFile file;
    bool spare{}; ///< GraphicsCollector::KeepCommon
    u64 starts{~u64{0}}; ///< Of one part of a large file: see FindMaxwellPrograms
};

/// A file of a Switch 1 title, in parts when it can't be held whole (Super Smash Bros. Ultimate is
/// one file of 13 GB). What begins in a part ends in it: the parts overlap.
void AddInParts(const ArchiveFile& file, std::vector<ArchiveFile>& out) {
    constexpr u64 Whole = 256ULL << 20, Part = 96ULL << 20, Overlap = 32ULL << 20;
    const u64 size = file.file->GetSize();
    if (size <= Whole) {
        out.push_back(file);
        return;
    }
    for (u64 at = 0; at < size; at += Part) {
        out.push_back({fmt::format("{}#{}", file.path, at / Part),
                       std::make_shared<FileSys::OffsetVfsFile>(
                           file.file, static_cast<size_t>(std::min(size - at, Part + Overlap)),
                           static_cast<size_t>(at)),
                       false, Part});
    }
}

/// Appends every file under `dir` to `out`, recursively, with its '/' separated path.
void ListFiles(const FileSys::VirtualDir& dir, const std::string& prefix,
               std::vector<ArchiveFile>& out) {
    for (const auto& file : dir->GetFiles()) {
        out.push_back({prefix + file->GetName(), file});
    }
    for (const auto& sub : dir->GetSubdirectories()) {
        ListFiles(sub, prefix + sub->GetName() + "/", out);
    }
}

/// Bezel Engine archives (*.bea; Super Mario Party Jamboree): "SCNE", the number of assets at 0x20,
/// the offset of the table of their offsets at 0x30. An asset is "ASST", then from 0x10 its
/// compression (0: none, else zstd), alignment, packed size, size, kind ("_VFX2SH"), a hash, and
/// the offsets of its data and of its name (length, then characters).
struct BezelAsset {
    std::string name;
    u64 offset{};
    u32 packed{};
};
std::vector<BezelAsset> ListBezelAssets(const FileSys::VirtualFile& file) {
    std::vector<BezelAsset> assets;
    const u64 size = file->GetSize();
    std::array<u64, 7> header{};
    if (file->ReadObject(&header) != sizeof(header) ||
        (header[0] & 0xffffffffULL) != 0x454e4353ULL) { // "SCNE"
        return assets;
    }
    const u64 count = header[4];
    const u64 table = header[6];
    if (count > 1'000'000 || table > size || count * 8 > size - table) {
        return assets;
    }
    const auto offsets = file->ReadBytes(static_cast<size_t>(count * 8), table);
    for (u64 i = 0; i < count && offsets.size() == count * 8; ++i) {
        u64 at = 0;
        std::memcpy(&at, offsets.data() + i * 8, 8);
#pragma pack(push, 1)
        struct {
            u32 magic, next;
            u64 block;
            u16 compression, alignment;
            u32 packed, size;
            std::array<char, 12> kind;
            std::array<u8, 16> hash;
            u64 data, name;
        } entry{};
#pragma pack(pop)
        static_assert(sizeof(entry) == 0x48);
        if (at >= size || file->ReadObject(&entry, at) != sizeof(entry) ||
            entry.magic != 0x54535341U || // "ASST"
            entry.data > size || entry.packed > size - entry.data || entry.name >= size) {
            continue;
        }
        u16 length = 0;
        file->ReadObject(&length, entry.name);
        const auto name = file->ReadBytes((std::min<size_t>)(length, 512), entry.name + 2);
        assets.push_back({std::string(name.begin(), name.end()), entry.data, entry.packed});
    }
    return assets;
}

/// Adds the assets that hold shaders, seen in the first ones of each extension.
void AddBezelArchives(const std::vector<ArchiveFile>& files, std::vector<ArchiveFile>& archives,
                      std::stop_token stop) {
    struct Kind {
        size_t count{}, tried{}, shaders{};
        std::string error;
        std::vector<ArchiveFile> assets;
    };
    std::map<std::string, Kind> kinds;
    size_t bundles = 0;
    std::unordered_set<std::string> known;
    for (const auto& file : files) {
        if (!file.path.ends_with(".bea") || stop.stop_requested()) {
            continue;
        }
        ++bundles;
        for (auto& asset : ListBezelAssets(file.file)) {
            const auto slash = asset.name.rfind('/');
            const auto dot = asset.name.rfind('.');
            auto& kind = kinds[dot == std::string::npos || (slash != std::string::npos && dot < slash)
                                   ? ""
                                   : asset.name.substr(dot)];
            ++kind.count;
            if (asset.packed == 0 || !known.insert(asset.name).second) {
                continue; // the same asset is in many bundles
            }
            kind.assets.push_back({asset.name, std::make_shared<FileSys::OffsetVfsFile>(
                                                   file.file, asset.packed, asset.offset)});
        }
    }
    if (bundles == 0) {
        return;
    }
    std::string summary;
    for (auto& [extension, kind] : kinds) {
        // The smallest and the largest say little: a few spread over the list.
        constexpr size_t Tries = 12;
        const size_t step = (std::max<size_t>)(kind.assets.size() / Tries, 1);
        for (size_t i = 0; i < kind.assets.size() && !stop.stop_requested(); i += step) {
            const auto& asset = kind.assets[i];
            if (asset.file->GetSize() > (64ULL << 20)) {
                continue;
            }
            ++kind.tried;
            const auto data = asset.file->ReadAllBytes();
            size_t found = 0;
            try {
                WalkArchive(
                    data, asset.path, nullptr, [&found](const ShaderRecord&) { ++found; },
                    [](const std::string&) {}, stop);
            } catch (const ArchiveError& e) {
                kind.error = e.what();
            }
            kind.shaders += found;
        }
        summary += fmt::format(" \"{}\" {} ({} of {} tried had {} shaders{}{});", extension,
                               kind.count, kind.tried, kind.assets.size(), kind.shaders,
                               kind.error.empty() ? "" : ", ", kind.error);
        if (kind.shaders != 0) {
            archives.insert(archives.end(), kind.assets.begin(), kind.assets.end());
        }
    }
    LOG_INFO(Render_Vulkan, "Shader precache build: {} Bezel archives:{}", bundles, summary);
}

/// The game's RomFS trees in the order the offline pipeline read them: a .nup gives its base
/// and newest update package (both are read, like the exported packages 0 and 1); other
/// formats give the loader's RomFS.
struct GameFiles {
    std::unique_ptr<FileSys::NupContainer> nup;
    std::unique_ptr<Loader::AppLoader> loader;
    std::vector<FileSys::VirtualDir> romfs;
    FileSys::VirtualDir exefs;
};

/// The segments of a program (NSO), unpacked, one after another. Empty when it isn't one.
std::vector<u8> ReadProgramSegments(const FileSys::VirtualFile& file) {
    Loader::NSOHeader header{};
    std::vector<u8> result;
    if (file == nullptr || file->ReadObject(&header) != sizeof(header) ||
        header.magic != Common::MakeMagic('N', 'S', 'O', '0') || header.IsZBICCompressed()) {
        return result;
    }
    for (size_t i = 0; i < header.segments.size(); ++i) {
        const size_t size = header.segments[i].size;
        if (size > (512ULL << 20)) {
            return {};
        }
        // Programs are aligned in memory.
        const size_t at = (result.size() + 0xFFF) & ~size_t{0xFFF};
        result.resize(at + size);
        if (header.IsSegmentCompressed(i)) {
            const auto packed =
                file->ReadBytes(header.segments_compressed_size[i], header.segments[i].offset);
            if (Common::Compression::DecompressDataLZ4(result.data() + at, size, packed.data(),
                                                       packed.size()) != static_cast<int>(size)) {
                return {};
            }
        } else {
            file->Read(result.data() + at, size, header.segments[i].offset);
        }
    }
    return result;
}

/// Opens the game file and collects its RomFS trees into `game`. Returns the error text when the
/// file cannot be opened or has no RomFS.
std::optional<std::string> OpenGame(Core::System& system, const fs::path& game_path,
                                    GameFiles& game, std::stop_token stop) {
    FileSys::VirtualFilesystem filesystem = system.GetFilesystem();
    if (filesystem == nullptr) {
        filesystem = std::make_shared<FileSys::RealVfsFilesystem>();
    }
    const auto file =
        filesystem->OpenFile(Common::FS::PathToUTF8String(game_path), FileSys::OpenMode::Read);
    if (file == nullptr) {
        return "Cannot open the game file";
    }
    if (FileSys::NupContainer::IsNupFile(file)) {
        // Small memory cache: every member is read once.
        game.nup = std::make_unique<FileSys::NupContainer>(file, 128 * 1024 * 1024);
        if (game.nup->GetStatus() != Loader::ResultStatus::Success) {
            return "The game file is not a valid package";
        }
        std::vector<size_t> packages;
        // Every program of the container: the one that starts may be a menu that has no shaders and
        // starts the others.
        std::vector<u64> programs = game.nup->GetProgramIds();
        if (programs.size() <= 1) {
            programs = {0};
        }
        for (const u64 program : programs) {
            const auto id = program != 0 ? std::optional<u64>{program} : std::nullopt;
            if (const auto base = game.nup->FindBasePackage(id)) {
                packages.push_back(*base);
            }
            if (const auto update = game.nup->FindBestUpdatePackage(id)) {
                packages.push_back(*update);
            }
        }
        const auto& all = game.nup->GetPackages();
        // The newest of each add-on: Switch 2 editions keep their files there.
        std::map<u64, size_t> addons;
        for (size_t i = 0; i < all.size(); ++i) {
            if (all[i].kind == FileSys::NupContainer::PackageKind::Addon) {
                const auto [it, first] = addons.emplace(all[i].title_id, i);
                if (!first && all[i].version > all[it->second].version) {
                    it->second = i;
                }
            }
        }
        for (const auto& [title, package] : addons) {
            packages.push_back(package);
        }
        for (size_t i = 0; i < all.size() && i < 64; ++i) {
            LOG_INFO(Render_Vulkan, "Shader precache build: package {}: {:016x} v{}, {}{}{}", i,
                     all[i].title_id, all[i].version,
                     all[i].kind == FileSys::NupContainer::PackageKind::Base     ? "base"
                     : all[i].kind == FileSys::NupContainer::PackageKind::Update ? "update"
                                                                                 : "add-on",
                     all[i].launch_program ? ", starts" : "",
                     std::ranges::find(packages, i) != packages.end() ? ", read" : "");
        }
        std::sort(packages.begin(), packages.end());
        packages.erase(std::unique(packages.begin(), packages.end()), packages.end());
        for (const size_t package : packages) {
            if (stop.stop_requested()) {
                return "Stopped";
            }
            if (auto dir = game.nup->GetRomFSDir(package)) {
                game.romfs.push_back(std::move(dir));
            } else if (auto whole = game.nup->GetPackageDir(package)) {
                LOG_INFO(Render_Vulkan, "Shader precache build: package {} without a RomFS", package);
                game.romfs.push_back(std::move(whole));
            }
        }
    } else {
        game.loader = Loader::GetLoader(system, file);
        if (game.loader == nullptr) {
            return "Unsupported game file format";
        }
        FileSys::VirtualFile romfs;
        if (game.loader->ReadRomFS(romfs) != Loader::ResultStatus::Success || romfs == nullptr) {
            return "Cannot read the game's RomFS (are the keys installed?)";
        }
        if (stop.stop_requested()) {
            return "Stopped";
        }
        if (auto dir = FileSys::ExtractRomFS(romfs)) {
            game.romfs.push_back(std::move(dir));
        }
        // The program itself: some games keep their shaders there.
        const std::string extension = Common::FS::PathToUTF8String(game_path.extension());
        if (extension == ".xci") {
            if (const auto package = FileSys::XCI{file}.GetSecurePartitionNSP()) {
                game.exefs = package->GetExeFS();
            }
        } else if (extension == ".nsp") {
            game.exefs = FileSys::NSP{file}.GetExeFS();
        }
    }
    if (game.romfs.empty()) {
        return "The game has no RomFS";
    }
    return std::nullopt;
}

/// Collects the graphics programs of every archive, each once, and the variations naming them.
class GraphicsCollector {
public:
    static constexpr u32 None = ~u32{0};
    using Variation = GraphicsVariation;

    /// `spare`: an archive with every variant an engine can build, see KeepCommon.
    void BeginArchive(bool spare_ = false) {
        EndArchive();
        spare = spare_;
        ++archive;
    }

    void Add(const ShaderRecord& record, u128 identity) {
        const bool task = record.stage == ProgramStage::Task;
        const bool mesh = record.stage == ProgramStage::Mesh;
        const size_t slot = task   ? 5
                            : mesh ? 6
                                   : static_cast<size_t>(record.stage);
        if (!task && !mesh && slot >= 5) {
            return;
        }
        ++records[slot];
        if (bytes > MostBytes) {
            ++failed["over the size kept"];
            return;
        }
        const auto [it, inserted] =
            known.try_emplace(identity[0] ^ (identity[1] * 0x9E3779B97F4A7C15ULL), None);
        if (inserted) {
            LoweredCode lowered;
            std::optional<std::string> error;
            MeshState mesh_state{};
            if (task || mesh) {
                error = ReadMeshState(record, mesh_state);
            }
            try {
                if (!error) {
                    error = LowerGraphicsProgram(record.code, task || mesh, lowered);
                }
            } catch (const std::exception& e) {
                error = e.what();
            }
            if (error) {
                ++failed[*error];
            } else {
                it->second = static_cast<u32>(programs.size());
                bytes += lowered.code.size();
                const u64 hash = StageHash(lowered.code);
                // EDEN_NX2_WARM_SAMPLES=<n>: every n-th program as the game file has it.
                static const u64 every = [] {
                    const char* const value = std::getenv("EDEN_NX2_WARM_SAMPLES");
                    return value ? std::strtoull(value, nullptr, 10) : 0ULL;
                }();
                if (every != 0 && hash % every == 0) {
                    if (!samples.is_open()) {
                        samples.open(Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir) /
                                         "warm-samples.bin",
                                     std::ios::binary | std::ios::trunc);
                    }
                    const std::array<u32, 5> sizes{
                        static_cast<u32>(slot), static_cast<u32>(hash),
                        static_cast<u32>(hash >> 32), static_cast<u32>(record.control.size()),
                        static_cast<u32>(record.code.size())};
                    samples.write(reinterpret_cast<const char*>(sizes.data()), sizeof(sizes));
                    samples.write(reinterpret_cast<const char*>(record.control.data()),
                                  static_cast<std::streamsize>(record.control.size()));
                    samples.write(reinterpret_cast<const char*>(record.code.data()),
                                  static_cast<std::streamsize>(record.code.size()));
                }
                // Shader::Stage: vertex to fragment as they are, task 7, mesh 8.
                const u32 stage = static_cast<u32>(slot) + (slot >= 5 ? 2 : 0);
                programs.push_back({stage, hash, std::move(lowered.code),
                                    CompilerConstants(record.code, record.control), false,
                                    mesh_state});
                ++unique[slot];
            }
        }
        Place(record.group, slot, it->second);
    }

    /// A program of a Switch 1 title.
    void Add(MaxwellRecord&& record) {
        ++records[record.slot];
        const auto [it, inserted] = known.try_emplace(record.hash, None);
        if (inserted) {
            it->second = static_cast<u32>(programs.size());
            programs.push_back({record.slot, record.hash, std::move(record.code),
                                std::move(record.constants), true, {}});
            ++unique[record.slot];
        }
        Place(record.group, record.slot, it->second);
    }

    /// Notes which programs go together, from their order.
    void Place(u32 record_group, size_t slot, u32 program) {
        if (program != None) {
            uses.resize(programs.size());
            Use& use = uses[program];
            if (use.archive != archive) {
                use.archive = archive;
                use.archives += spare ? 1 : CommonArchives;
            }
        }
        if (record_group == ShaderRecord::NoGroup) {
            ++loose;
            // The order tells what goes together: see PlanGraphics.
            if (slot == 0 || slot == 4) {
                Close();
                group = None;
                if (program != None) {
                    loose_order.push_back(program);
                }
            }
            return;
        }
        if (record_group != group) {
            Close();
            group = record_group;
        }
        current[slot] = program;
        broken |= program == None;
    }

    void EndArchive() {
        Close();
        group = None;
        if (!loose_order.empty() && loose_order.back() != None) {
            loose_order.push_back(None);
        }
    }

    /// Leaves out the programs only a few spare archives have. Of the 220 programs a long game of
    /// Pokopia used and its files hold, the 5 116 kept have 206; the 35 594 left out had 14, and
    /// took half an hour of the preparation.
    void KeepCommon() {
        EndArchive();
        std::vector<u32> place(programs.size(), None);
        std::vector<Program> kept;
        for (size_t i = 0; i < programs.size(); ++i) {
            if (uses[i].archives >= CommonArchives) {
                place[i] = static_cast<u32>(kept.size());
                kept.push_back(std::move(programs[i]));
            }
        }
        if (kept.size() == programs.size()) {
            programs = std::move(kept);
            return;
        }
        LOG_INFO(Render_Vulkan, "Shader precache build: {} of {} graphics programs kept, the others "
                 "are variants of the engine seen in one or two files",
                 kept.size(), programs.size());
        programs = std::move(kept);
        std::erase_if(variations, [&](Variation& variation) {
            for (u32& program : variation) {
                if (program != None && (program = place[program]) == None) {
                    return true;
                }
            }
            return false;
        });
        // The vertex program a group of fragment ones follows may be gone, and all of a group.
        std::vector<u32> order;
        for (const u32 program : loose_order) {
            if (program == None) {
                if (!order.empty() && order.back() != None) {
                    order.push_back(None);
                }
            } else if (place[program] != None) {
                order.push_back(place[program]);
            }
        }
        loose_order = std::move(order);
    }

    size_t Programs() const {
        return programs.size();
    }
    size_t Variations() const {
        return variations.size();
    }

    bool Write(const fs::path& path) {
        EndArchive();
        std::vector<u8> raw;
        const auto put = [&raw](const auto& value) {
            const auto* const bytes = reinterpret_cast<const u8*>(&value);
            raw.insert(raw.end(), bytes, bytes + sizeof(value));
        };
        const std::string_view magic = "EGLWARM4";
        raw.insert(raw.end(), magic.begin(), magic.end());
        put(WarmCacheVersion);
        put(static_cast<u32>(programs.size()));
        put(static_cast<u32>(variations.size()));
        for (const auto& program : programs) {
            put(program.stage | (program.maxwell ? MaxwellProgram : 0));
            put(program.hash);
            put(static_cast<u32>(program.code.size()));
            raw.insert(raw.end(), program.code.begin(), program.code.end());
            put(static_cast<u32>(program.constants.size()));
            raw.insert(raw.end(), program.constants.begin(), program.constants.end());
            put(program.mesh);
        }
        for (const auto& variation : variations) {
            put(variation);
        }
        put(static_cast<u32>(loose_order.size()));
        for (const u32 program : loose_order) {
            put(program);
        }
        std::vector<u8> packed(ZSTD_compressBound(raw.size()));
        const size_t size = ZSTD_compress(packed.data(), packed.size(), raw.data(), raw.size(), 3);
        if (ZSTD_isError(size)) {
            return false;
        }
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(size));
        out.close();
        std::string reasons;
        for (const auto& [reason, count] : failed) {
            reasons += fmt::format(" {}x {};", count, reason);
        }
        LOG_INFO(Render_Vulkan,
                 "Graphics programs in the game files: {} vertex, {} tessellation, {} geometry, {} "
                 "fragment records, {} task or mesh; unique {} vertex, {} fragment, {} others; {} "
                 "variations ({} distinct, {} with a program left out), {} records in no variation; "
                 "{} MiB, {} MiB packed;{}",
                 records[0], records[1] + records[2], records[3], records[4], records[5] + records[6], unique[0],
                 unique[4], unique[1] + unique[2] + unique[3], seen, variations.size(), left_out,
                 loose, raw.size() >> 20, size >> 20, reasons);
        return static_cast<bool>(out);
    }

private:
    using Program = GraphicsWarmFile::Program;

    /// What the game's NVN sets with the program, from its control section.
    static std::optional<std::string> ReadMeshState(const ShaderRecord& record, MeshState& state) {
        namespace Nvn = VideoCommon::Nvn;
        std::string error;
        const auto control = Nvn::ParseControl(record.control, error);
        if (!control) {
            return "Mesh control section: " + error;
        }
        if (record.stage == ProgramStage::Task) {
            state[2] = Nvn::MeshInitShader(control->mesh);
            return std::nullopt;
        }
        state[0] = Nvn::MeshShaderA(control->mesh);
        state[1] = Nvn::MeshShaderB(control->mesh);
        constexpr size_t HeaderBytes = 80;
        const size_t offset = control->mesh.primitive_header_offset;
        if (control->mesh.primitive_header_bytes != 0 && offset <= record.code.size() &&
            record.code.size() - offset >= HeaderBytes) {
            std::memcpy(state.data() + 3, record.code.data() + offset, HeaderBytes);
        }
        return std::nullopt;
    }

    void Close() {
        if (current != Empty) {
            ++seen;
            if (broken) {
                ++left_out;
            } else if (distinct.insert(current).second) {
                variations.push_back(current);
            }
        }
        current = Empty;
        broken = false;
    }

    std::ofstream samples;
    static constexpr Variation Empty{None, None, None, None, None, None, None};
    std::unordered_map<u64, u32> known;
    std::vector<Program> programs;
    std::vector<Variation> variations;
    std::set<Variation> distinct;
    std::vector<u32> loose_order; ///< GraphicsWarmFile::loose
    static constexpr u32 CommonArchives = 3;
    struct Use {
        u32 archives{}; ///< That have it; at once enough for one that isn't spare
        u32 archive{};  ///< The last of them
    };
    std::vector<Use> uses; ///< Of `programs`
    u32 archive{};
    bool spare{};
    std::map<std::string, size_t> failed;
    static constexpr u64 MostBytes = 1536ULL << 20; ///< The file is read whole at each start
    u64 bytes{};
    std::array<size_t, 7> records{}, unique{};
    size_t loose{}, seen{}, left_out{};
    u32 group{None};
    Variation current{Empty};
    bool broken{};
};

struct PairHash {
    u128 a{};
    u128 b{};
    bool operator==(const PairHash&) const = default;
};
struct PairHasher {
    size_t operator()(const PairHash& h) const noexcept {
        return static_cast<size_t>(h.a[0] ^ (h.b[0] * 0x9E3779B97F4A7C15ULL));
    }
};

u128 Hash128(std::span<const u8> bytes) {
    return Common::CityHash128(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

struct Job {
    size_t seq{};
    std::vector<u8> program;
    std::vector<u8> constants;
    std::vector<u8> control_bytes;
    ComputeControl control{};
};

struct JobResult {
    bool ok{};
    std::vector<u8> bytes; ///< The full compute entry
    ComputeKey compute_key{};
};

class Converter {
public:
    /// Starts `threads` workers that convert pushed jobs until `stop` is requested.
    Converter(size_t threads, std::stop_token stop_) : stop{std::move(stop_)} {
        for (size_t i = 0; i < threads; ++i) {
            workers.emplace_back([this] { Work(); });
        }
    }

    /// Lets the workers finish the queued jobs, then joins them.
    ~Converter() {
        {
            std::scoped_lock lock{mutex};
            closing = true;
        }
        jobs_cv.notify_all();
        for (auto& worker : workers) {
            worker.join();
        }
    }

    void Push(Job job) {
        {
            std::scoped_lock lock{mutex};
            jobs.push_back(std::move(job));
            ++pushed;
        }
        jobs_cv.notify_one();
    }

    /// Next result in submission order; waits when `wait` is set, else empty when not ready.
    std::optional<JobResult> Next(bool wait) {
        std::unique_lock lock{mutex};
        for (;;) {
            const auto it = results.find(next);
            if (it != results.end()) {
                JobResult result = std::move(it->second);
                results.erase(it);
                ++next;
                return result;
            }
            if (!wait || next == pushed || stop.stop_requested()) {
                return std::nullopt;
            }
            results_cv.wait_for(lock, std::chrono::milliseconds{100});
        }
    }

    size_t Pending() {
        std::scoped_lock lock{mutex};
        return pushed - next;
    }

private:
    /// Worker loop: takes jobs in order, converts each one (skipped once stopping) and files the
    /// result under its sequence number. Returns once closing with no job left.
    void Work() {
        Common::SetCurrentThreadName("ShaderWarmBuild");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        for (;;) {
            Job job;
            {
                std::unique_lock lock{mutex};
                jobs_cv.wait(lock, [this] { return closing || !jobs.empty(); });
                if (jobs.empty()) {
                    return;
                }
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            JobResult result;
            if (!stop.stop_requested()) {
                result = Convert(job);
            }
            {
                std::scoped_lock lock{mutex};
                results.emplace(job.seq, std::move(result));
            }
            results_cv.notify_all();
        }
    }

    /// Lowers one program and makes its compute entry. The result is not ok when lowering or
    /// conversion failed.
    static JobResult Convert(const Job& job) {
        JobResult result;
        try {
            LoweredCode lowered;
            lowered.constants = job.constants;
            if (const auto error = LowerProgram(job.program, lowered)) {
                LOG_DEBUG(Render_Vulkan, "Shader precache: program not converted: {}", *error);
                return result;
            }
            result.bytes = ComputeEntry(lowered, job.control, result.compute_key);
            // EDEN_NX2_WARM_COMPUTE_SAMPLES=<n>: every n-th program as the game file has it.
            static const u64 every = [] {
                const char* const value = std::getenv("EDEN_NX2_WARM_COMPUTE_SAMPLES");
                return value ? std::strtoull(value, nullptr, 10) : 0ULL;
            }();
            u64 hash;
            std::memcpy(&hash, result.compute_key.data(), sizeof(hash));
            if (every != 0 &&
                (hash % every == 0 || hash == 0xbe759aa25fd5ffefULL ||
                 hash == 0xaaefc4d6f5882e6eULL || hash == 0x0f7db573e0f4bf48ULL ||
                 hash == 0x544dc6c1d7701132ULL)) {
                static std::mutex sample_mutex;
                std::scoped_lock lock{sample_mutex};
                static std::ofstream samples(
                    Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir) /
                        "warm-compute-samples.bin",
                    std::ios::binary | std::ios::trunc);
                const std::array<u32, 4> sizes{static_cast<u32>(hash), static_cast<u32>(hash >> 32),
                                               static_cast<u32>(job.control_bytes.size()),
                                               static_cast<u32>(job.program.size())};
                samples.write(reinterpret_cast<const char*>(sizes.data()), sizeof(sizes));
                samples.write(reinterpret_cast<const char*>(job.control_bytes.data()),
                              static_cast<std::streamsize>(job.control_bytes.size()));
                samples.write(reinterpret_cast<const char*>(job.program.data()),
                              static_cast<std::streamsize>(job.program.size()));
                samples.flush();
            }
            result.ok = true;
        } catch (const std::exception& e) {
            LOG_DEBUG(Render_Vulkan, "Shader precache: conversion failed: {}", e.what());
        }
        return result;
    }

    std::stop_token stop;
    std::mutex mutex;
    std::condition_variable jobs_cv;
    std::condition_variable results_cv;
    std::deque<Job> jobs;
    std::map<size_t, JobResult> results;
    size_t pushed{};
    size_t next{};
    bool closing{};
    std::vector<std::thread> workers;
};

template <typename T>
void Write(std::ofstream& out, const T& value) {
    out.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

void WriteHeader(std::ofstream& out) {
    out.write("yuzucach", 8);
    Write(out, WarmCacheVersion);
}

/// Records `entries` for the finished precache file at `warm_file` (see WarmCountPath).
void WriteWarmCount(const fs::path& warm_file, u64 entries) {
    std::error_code ec;
    const auto size = fs::file_size(warm_file, ec);
    if (ec) {
        return;
    }
    std::ofstream out(WarmCountPath(warm_file), std::ios::trunc);
    out << entries << ' ' << size << ' ' << WarmBuilderVersion << '\n';
}

} // Anonymous namespace

fs::path ComputeWarmPath(u64 title_id) {
    return TitleDir(title_id) / "warm-compute.bin";
}

fs::path GraphicsWarmPath(u64 title_id) {
    return TitleDir(title_id) / "warm-graphics.bin";
}

std::optional<GraphicsWarmFile> ReadGraphicsWarmFile(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    const std::vector<char> packed{std::istreambuf_iterator<char>(file), {}};
    const auto size = ZSTD_getFrameContentSize(packed.data(), packed.size());
    if (size == ZSTD_CONTENTSIZE_ERROR || size == ZSTD_CONTENTSIZE_UNKNOWN || size > (2ULL << 30)) {
        return std::nullopt;
    }
    std::vector<u8> raw(size);
    if (ZSTD_decompress(raw.data(), raw.size(), packed.data(), packed.size()) != size) {
        return std::nullopt;
    }
    size_t at = 0;
    bool valid = true;
    const auto get = [&](auto& value) {
        if (raw.size() - at < sizeof(value)) {
            valid = false;
            value = {};
            return;
        }
        std::memcpy(&value, raw.data() + at, sizeof(value));
        at += sizeof(value);
    };
    std::array<char, 8> magic;
    u32 version, programs, variations;
    get(magic);
    get(version);
    get(programs);
    get(variations);
    if (!valid || std::string_view(magic.data(), magic.size()) != "EGLWARM4" ||
        version != WarmCacheVersion) {
        return std::nullopt;
    }
    GraphicsWarmFile result;
    for (u32 i = 0; i < programs && valid; ++i) {
        GraphicsWarmFile::Program program;
        u32 code_size;
        get(program.stage);
        program.maxwell = (program.stage & MaxwellProgram) != 0;
        program.stage &= ~MaxwellProgram;
        get(program.hash);
        get(code_size);
        if (!valid || raw.size() - at < code_size || code_size < 88 || program.stage > 8) {
            return std::nullopt;
        }
        program.code.assign(raw.begin() + at, raw.begin() + at + code_size);
        at += code_size;
        u32 constants_size;
        get(constants_size);
        if (!valid || raw.size() - at < constants_size) {
            return std::nullopt;
        }
        program.constants.assign(raw.begin() + at, raw.begin() + at + constants_size);
        at += constants_size;
        get(program.mesh);
        result.programs.push_back(std::move(program));
    }
    for (u32 i = 0; i < variations && valid; ++i) {
        GraphicsVariation variation;
        get(variation);
        for (const u32 program : variation) {
            valid &= program == ~u32{0} || program < programs;
        }
        result.variations.push_back(variation);
    }
    u32 loose{};
    get(loose);
    for (u32 i = 0; i < loose && valid; ++i) {
        u32 program;
        get(program);
        valid &= program == ~u32{0} || program < programs;
        result.loose.push_back(program);
    }
    if (!valid) {
        return std::nullopt;
    }
    return result;
}

Precompile& CurrentPrecompile() {
    static Precompile instance;
    return instance;
}

u64 GraphicsSetId(const std::array<u64, 7>& hashes) {
    return Common::CityHash64(reinterpret_cast<const char*>(hashes.data()), sizeof(hashes));
}

namespace {
constexpr u32 NoProgram = ~u32{0};
using GenericMask = std::array<u64, 2>; ///< 32 vectors of four components

/// The generic outputs of a vertex program, or inputs of a fragment one, in its header.
GenericMask Generics(const GraphicsWarmFile::Program& program) {
    GenericMask mask{};
    const auto set = [&mask](size_t component) {
        mask[component / 64] |= u64{1} << (component % 64);
    };
    if (program.stage == 4) {
        for (size_t component = 0; component < 128; ++component) {
            if ((program.code[24 + component / 4] >> (component % 4 * 2)) & 3) {
                set(component);
            }
        }
    } else {
        for (size_t component = 0; component < 128; ++component) {
            if ((program.code[54 + component / 8] >> (component % 8)) & 1) {
                set(component);
            }
        }
    }
    return mask;
}

/// Integer work of about 20 ms on a recent processor: runs per second.
double ProcessorScore() {
    static const double score = [] {
        std::vector<u64> data(4096);
        u64 state = 0x9E3779B97F4A7C15ULL;
        const auto begin = std::chrono::steady_clock::now();
        size_t runs = 0;
        double seconds = 0.0;
        do {
            for (u64& value : data) {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                value = state;
            }
            std::sort(data.begin(), data.end());
            state += data[state % data.size()];
            ++runs;
            seconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        } while (seconds < 0.06);
        return static_cast<double>(runs) / seconds;
    }();
    return score;
}

fs::path PrecompileSpeedPath() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir) / "precompile_speed_2.txt";
}
} // Anonymous namespace

std::vector<PlannedSet> PlanGraphics(const GraphicsWarmFile& file, PrecompileMode mode) {
    const auto size_of = [&](u32 program) -> u64 {
        return program == NoProgram ? 0 : file.programs[program].code.size();
    };
    std::vector<GraphicsVariation> variations = file.variations;
    std::erase_if(variations, [](const auto& v) {
        // Tessellation and geometry programs depend on more of the draw's state.
        return (v[0] == NoProgram && v[6] == NoProgram) || v[1] != NoProgram || v[2] != NoProgram || v[3] != NoProgram;
    });
    // Programs stored on their own: a vertex program, then the fragment ones drawn with it (the
    // file repeats the vertex program before each group). Of Mario Kart World's pipelines the
    // stated sets hold 838 of 1038; these add 153, of the 155 whose programs are in the files.
    // Luigi's Mansion 2 stores them the other way round (108 of its 115 pipelines, 83 without), so
    // each archive is read in the direction where the inputs fit the outputs; Pokopia has two
    // vertex programs in front of the fragment ones (109 of 449 instead of 73).
    constexpr size_t MostVertices = 3;
    std::set<std::pair<u32, u32>> pairs;
    std::vector<GenericMask> generics(file.programs.size());
    for (const u32 program : file.loose) {
        if (program != NoProgram) {
            generics[program] = Generics(file.programs[program]);
        }
    }
    const auto pair_up = [&](auto begin, auto end) {
        std::pair<size_t, std::vector<std::pair<u32, u32>>> result{};
        std::vector<u32> run;
        bool after_vertex = false;
        for (auto it = begin; it != end; ++it) {
            const u32 stage = file.programs[*it].stage;
            if (stage == 0) {
                if (!after_vertex) {
                    run.clear();
                }
                run.push_back(*it);
                if (run.size() > MostVertices) {
                    run.erase(run.begin());
                }
            } else if (stage == 4 && !run.empty()) {
                const auto& inputs = generics[*it];
                bool fits = false;
                for (const u32 vertex : run) {
                    const auto& outputs = generics[vertex];
                    if ((inputs[0] & ~outputs[0]) == 0 && (inputs[1] & ~outputs[1]) == 0) {
                        result.second.emplace_back(vertex, *it);
                        fits = true;
                    }
                }
                result.first += fits ? 0 : 1;
            }
            after_vertex = stage == 0;
        }
        return result;
    };
    for (auto begin = file.loose.begin(); begin != file.loose.end();) {
        const auto end = std::find(begin, file.loose.end(), NoProgram);
        auto found = pair_up(begin, end);
        if (found.first != 0) {
            auto other = pair_up(std::make_reverse_iterator(end), std::make_reverse_iterator(begin));
            if (other.first < found.first) {
                found = std::move(other);
            }
        }
        for (const auto& pair : found.second) {
            if (pairs.insert(pair).second) {
                variations.push_back({pair.first, NoProgram, NoProgram, NoProgram, pair.second,
                                      NoProgram, NoProgram});
            }
        }
        begin = end == file.loose.end() ? end : end + 1;
    }
    if (mode == PrecompileMode::All) {
        std::vector<bool> any(file.programs.size());
        for (const auto& v : variations) {
            if (v[4] != NoProgram) {
                any[v[4]] = true;
            }
        }
        struct Vertex {
            u32 program;
            GenericMask outputs;
            int count;
        };
        std::vector<Vertex> vertices;
        for (u32 i = 0; i < file.programs.size(); ++i) {
            if (file.programs[i].stage == 0) {
                const auto outputs = Generics(file.programs[i]);
                vertices.push_back(
                    {i, outputs, std::popcount(outputs[0]) + std::popcount(outputs[1])});
            }
        }
        // The one with the fewest outputs too many, the smallest program among equals.
        std::ranges::sort(vertices, [&](const Vertex& a, const Vertex& b) {
            return std::tuple(a.count, size_of(a.program), a.program) <
                   std::tuple(b.count, size_of(b.program), b.program);
        });
        for (u32 i = 0; i < file.programs.size(); ++i) {
            if (file.programs[i].stage != 4 || any[i]) {
                continue;
            }
            const auto inputs = Generics(file.programs[i]);
            const auto it = std::ranges::find_if(vertices, [&](const Vertex& vertex) {
                return (inputs[0] & ~vertex.outputs[0]) == 0 &&
                       (inputs[1] & ~vertex.outputs[1]) == 0;
            });
            if (it != vertices.end()) {
                variations.push_back(
                    {it->program, NoProgram, NoProgram, NoProgram, i, NoProgram, NoProgram});
            }
        }
    }
    std::ranges::stable_sort(variations, std::ranges::greater{},
                             [&](const auto& v) { return size_of(v[4]); });
    std::vector<PlannedSet> mesh, first, rest;
    std::vector<bool> seen(file.programs.size());
    // The mesh pipelines before all: seconds each, up to 22 s for one of Ocarina of Time's.
    std::ranges::stable_partition(variations, [](const auto& v) { return v[6] != NoProgram; });
    for (const auto& v : variations) {
        const bool new_fragment = v[4] != NoProgram && !seen[v[4]];
        const bool new_mesh = v[6] != NoProgram && !seen[v[6]];
        if (mode == PrecompileMode::Heavy && !new_mesh &&
            (!new_fragment || size_of(v[4]) < HeavyProgramSize)) {
            continue;
        }
        PlannedSet set{v, 0, 0, new_fragment};
        std::array<u64, 7> hashes{};
        for (size_t slot = 0; slot < v.size(); ++slot) {
            if (v[slot] == NoProgram) {
                continue;
            }
            hashes[slot] = file.programs[v[slot]].hash;
            // Programs compiled before are other code with other ones, but partly the same.
            const u64 size = size_of(v[slot]) * (slot >= 5 ? 4 : 1);
            set.weight += seen[v[slot]] ? size / 2 : size;
            seen[v[slot]] = true;
        }
        set.id = GraphicsSetId(hashes);
        (v[6] != NoProgram ? mesh : new_fragment ? first : rest).push_back(set);
    }
    mesh.insert(mesh.end(), first.begin(), first.end());
    mesh.insert(mesh.end(), rest.begin(), rest.end());
    return mesh;
}

fs::path PrecompileDonePath(u64 title_id) {
    return StateDir(title_id) / "warm-graphics.done";
}

namespace {
std::mutex crashed_mutex;
std::unordered_map<u64, u32> crashed_builds;
fs::path crashed_sets_path;
fs::path CrashedSetsPath(u64 title_id) {
    return StateDir(title_id) / "warm-graphics.bad";
}
} // Anonymous namespace

BuildingSet& CurrentBuildingSet() {
    thread_local BuildingSet building;
    return building;
}

std::vector<BuildingSet> ReadCrashedSets(u64 title_id, u64 driver) {
    std::scoped_lock lock{crashed_mutex};
    crashed_builds.clear();
    crashed_sets_path = CrashedSetsPath(title_id);
    std::vector<BuildingSet> result;
    std::ifstream in(crashed_sets_path, std::ios::binary);
    BuildingSet set;
    while (in.read(reinterpret_cast<char*>(&set), sizeof(set))) {
        if (set.driver == driver) {
            result.push_back(set);
            crashed_builds[set.set] |= set.state == RuntimeWholeState     ? AvoidWhole
                                       : set.state == RuntimeRebuildState ? AvoidRebuild
                                                                          : AvoidParts;
        }
    }
    return result;
}

u32 FindCrashedBuild(u64 set) {
    std::scoped_lock lock{crashed_mutex};
    const auto it = crashed_builds.find(set);
    return it == crashed_builds.end() ? 0 : it->second;
}

bool NoteCrashedSet() {
    const BuildingSet& building = CurrentBuildingSet();
    if (building.set == 0 || crashed_sets_path.empty()) {
        return false;
    }
    std::ofstream out(crashed_sets_path, std::ios::binary | std::ios::app);
    out.write(reinterpret_cast<const char*>(&building), sizeof(building));
    out.close();
    return static_cast<bool>(out);
}

std::wstring& PrecompileGamePath() {
    static std::wstring path;
    return path;
}

PrecompileDone ReadPrecompileDone(const fs::path& path, const PrecompileDoneHeader* expected) {
    PrecompileDone result;
    std::ifstream in(path, std::ios::binary);
    PrecompileDoneHeader found;
    const PrecompileDoneHeader none;
    if (!in.read(reinterpret_cast<char*>(&found), sizeof(found)) || found.magic != none.magic ||
        (expected != nullptr && std::memcmp(&found, expected, sizeof(found)) != 0)) {
        return result;
    }
    u64 value;
    while (in.read(reinterpret_cast<char*>(&value), sizeof(value))) {
        ++result.sets[value];
        result.order.push_back(value);
    }
    return result;
}

PrecompileSummary SummarizePrecompile(u64 title_id, const GraphicsWarmFile& file) {
    const auto done = ReadPrecompileDone(PrecompileDonePath(title_id), nullptr);
    PrecompileSummary summary;
    std::ofstream out(StateDir(title_id) / "precompile.txt", std::ios::trunc);
    for (const auto& [choice, mode] : {std::pair{&summary.heavy, PrecompileMode::Heavy},
                                       std::pair{&summary.all, PrecompileMode::All}}) {
        for (const auto& set : PlanGraphics(file, mode)) {
            ++choice->sets;
            if (done.sets.contains(set.id)) {
                ++choice->done;
            } else {
                choice->weight_left += set.weight;
            }
        }
        out << choice->sets << ' ' << choice->done << ' ' << choice->weight_left << '\n';
    }
    return summary;
}

std::optional<PrecompileSummary> ReadPrecompileSummary(u64 title_id) {
    std::ifstream in(StateDir(title_id) / "precompile.txt");
    PrecompileSummary summary;
    for (auto* const choice : {&summary.heavy, &summary.all}) {
        if (!(in >> choice->sets >> choice->done >> choice->weight_left)) {
            return std::nullopt;
        }
    }
    return summary;
}

size_t PrecompileThreads() {
    if (const char* const value = std::getenv("EDEN_NX2_PRECOMPILE_THREADS")) {
        return std::clamp<size_t>(std::strtoull(value, nullptr, 10), 1, 64);
    }
    // All but one: they have a low priority, so the computer stays usable.
    return std::clamp<size_t>(std::max(std::thread::hardware_concurrency(), 2U) - 1, 1, 32);
}

double EstimatePrecompileSeconds(u64 weight) {
    const double mib = static_cast<double>(weight) / (1024.0 * 1024.0);
    std::ifstream in(PrecompileSpeedPath());
    double seconds_per_mib{};
    size_t threads{};
    if (in >> seconds_per_mib >> threads && seconds_per_mib > 0.0 && threads != 0) {
        return mib * seconds_per_mib * static_cast<double>(threads) /
               static_cast<double>(PrecompileThreads());
    }
    // Measured on a Ryzen 7 5800H with an RTX 3060 with one state per fragment program (13.7 thread
    // seconds per MiB), doubled for the other states until a run is measured.
    constexpr double ReferenceThreadSeconds = 27.0;
    constexpr double ReferenceScore = 6870.0;
    return mib * ReferenceThreadSeconds * (ReferenceScore / ProcessorScore()) /
           static_cast<double>(PrecompileThreads());
}

void RecordPrecompileSpeed(u64 weight, double seconds) {
    // Too short a run says little.
    if (weight < 2 * 1024 * 1024 || seconds < 10.0) {
        return;
    }
    const double seconds_per_mib = seconds / (static_cast<double>(weight) / (1024.0 * 1024.0));
    LOG_INFO(Render_Vulkan,
             "Pre-compilation speed: {:.2f} s per MiB with {} threads ({:.1f} thread seconds), "
             "processor score {:.0f}",
             seconds_per_mib, PrecompileThreads(),
             seconds_per_mib * static_cast<double>(PrecompileThreads()), ProcessorScore());
    std::ofstream(PrecompileSpeedPath(), std::ios::trunc)
        << seconds_per_mib << ' ' << PrecompileThreads() << '\n';
}

fs::path WarmMarkerPath(const fs::path& warm_file) {
    fs::path marker = warm_file;
    marker.replace_extension(".done2"); // 2: with the binaries of AMD's driver
    return marker;
}

fs::path WarmCountPath(const fs::path& warm_file) {
    fs::path count = warm_file;
    count.replace_extension(".count");
    return count;
}

u64 ReadWarmCount(const fs::path& warm_file) {
    std::ifstream in(WarmCountPath(warm_file));
    u64 entries{};
    u64 size{};
    if (!(in >> entries >> size)) {
        return 0;
    }
    std::error_code ec;
    const auto actual = fs::file_size(warm_file, ec);
    return !ec && actual == size ? entries : 0;
}

std::optional<WarmStamp> CurrentWarmStamp(const fs::path& warm_file, u64 entries, u32 driver,
                                          u32 device_id, u32 cache_version) {
    std::error_code ec;
    const auto size = fs::file_size(warm_file, ec);
    if (ec) {
        return std::nullopt;
    }
    const auto time = fs::last_write_time(warm_file, ec);
    if (ec) {
        return std::nullopt;
    }
    return WarmStamp{size,      static_cast<s64>(time.time_since_epoch().count()),
                     entries,   driver,
                     device_id, cache_version};
}

std::optional<WarmStamp> ReadWarmMarker(const fs::path& warm_file) {
    std::ifstream in(WarmMarkerPath(warm_file));
    WarmStamp stamp;
    if (!(in >> stamp.size >> stamp.write_time >> stamp.entries >> stamp.driver >>
          stamp.device_id >> stamp.cache_version)) {
        return std::nullopt;
    }
    return stamp;
}

bool WriteWarmMarker(const fs::path& warm_file, const WarmStamp& stamp) {
    std::ofstream out(WarmMarkerPath(warm_file), std::ios::trunc);
    out << stamp.size << ' ' << stamp.write_time << ' ' << stamp.entries << ' ' << stamp.driver
        << ' ' << stamp.device_id << ' ' << stamp.cache_version << '\n';
    out.close();
    return static_cast<bool>(out);
}

bool HasWarmFile(u64 title_id) {
    std::error_code ec;
    return fs::exists(ComputeWarmPath(title_id), ec);
}

bool DeleteWarmFiles(u64 title_id, std::string* error) {
    const auto warm = ComputeWarmPath(title_id);
    fs::path tmp = warm;
    tmp += ".tmp";
    bool ok = true;
    // warm-graphics.bad stays: it says which programs end the driver.
    std::vector<fs::path> paths{warm,
                                GraphicsWarmPath(title_id),
                                PrecompileDonePath(title_id),
                                TitleDir(title_id) / "precompile.txt",
                                WarmMarkerPath(warm),
                                WarmCountPath(warm),
                                tmp};
    // The compiled shaders themselves (PartCacheFile), where a driver has them.
    std::error_code list_error;
    for (auto it = fs::recursive_directory_iterator(TitleDir(title_id), list_error);
         !list_error && it != fs::recursive_directory_iterator(); it.increment(list_error)) {
        const std::string name = Common::FS::PathToUTF8String(it->path().filename());
        if (it.depth() <= 1 && name.starts_with("vulkan_parts") && name.ends_with(".bin")) {
            paths.push_back(it->path());
        }
    }
    for (const auto& path : paths) {
        std::error_code ec;
        fs::remove(path, ec);
        if (ec) {
            ok = false;
            if (error != nullptr) {
                *error = ec.message();
            }
        }
    }
    return ok;
}

std::optional<std::string> WarmFilesStale(const fs::path& warm_file) {
    std::error_code ec;
    if (!fs::exists(warm_file, ec)) {
        return "none built yet";
    }
    {
        std::ifstream in(warm_file, std::ios::binary);
        std::array<char, 8> magic{};
        u32 version{};
        in.read(magic.data(), magic.size()).read(reinterpret_cast<char*>(&version), sizeof(version));
        if (!in || version != WarmCacheVersion) {
            return "built for another cache version";
        }
    }
    std::ifstream in(WarmCountPath(warm_file));
    u64 entries{};
    u64 size{};
    u32 builder{};
    if (!(in >> entries >> size >> builder) || builder != WarmBuilderVersion) {
        return "built by an older version";
    }
    if (fs::file_size(warm_file, ec) != size || ec) {
        return "changed since it was built";
    }
    return std::nullopt;
}

std::vector<GameFileEntry> ListGameFiles(Core::System& system, const fs::path& game_path) {
    GameFiles game;
    std::vector<GameFileEntry> entries;
    if (OpenGame(system, game_path, game, {})) {
        return entries;
    }
    for (size_t i = 0; i < game.romfs.size(); ++i) {
        std::vector<ArchiveFile> files;
        ListFiles(game.romfs[i], "", files);
        for (const auto& file : files) {
            entries.push_back({static_cast<u32>(i), file.path, file.file->GetSize()});
        }
    }
    return entries;
}

std::vector<u8> ReadGameFile(Core::System& system, const fs::path& game_path, u32 tree,
                             std::string_view path, u64 offset, u64 size) {
    GameFiles game;
    if (OpenGame(system, game_path, game, {}) || tree >= game.romfs.size()) {
        return {};
    }
    std::vector<ArchiveFile> files;
    ListFiles(game.romfs[tree], "", files);
    const auto it = std::ranges::find(files, path, &ArchiveFile::path);
    return it == files.end() ? std::vector<u8>{} : it->file->ReadBytes(size, offset);
}

bool RefreshWarmFiles(Core::System& system, u64 title_id, std::stop_token stop) {
    if (title_id == 0 || !Settings::CurrentProgramIsSwitch2()) {
        return false;
    }
    const auto reason = WarmFilesStale(ComputeWarmPath(title_id));
    if (!reason) {
        return false;
    }
    const std::string& file_path = system.GetCurrentApplicationFilePath();
    if (file_path.empty()) {
        return false;
    }
    fs::path game_path = Common::FS::ToU8String(file_path);
    // Loose dumps run from their exefs folder; the loader opens its main.
    if (std::error_code ec; fs::is_directory(game_path, ec)) {
        game_path /= "main";
    }
    LOG_INFO(Render_Vulkan, "Shader precache for {:016x}: {}, building it", title_id, *reason);
    return BuildWarmFiles(system, game_path, title_id, {}, std::move(stop)).ok;
}

Result BuildWarmFiles(Core::System& system, const fs::path& game_path, u64 title_id,
                      const std::function<void(const Progress&)>& progress,
                      std::stop_token stop) {
    return BuildWarmFilesWith(system, game_path, title_id, BuildOptions{}, progress,
                              std::move(stop));
}

Result BuildWarmFilesWith(Core::System& system, const fs::path& game_path, u64 title_id,
                          const BuildOptions& options,
                          const std::function<void(const Progress&)>& progress,
                          std::stop_token stop) {
    Result result;
    u64 total_bytes = 0;
    u64 bytes_done = 0;
    size_t seq = 0;
    size_t consumed = 0;
    double reported_fraction = 0.0;
    auto last_report = std::chrono::steady_clock::time_point{};
    const auto report = [&](std::string_view stage, size_t done, size_t total) {
        if (!progress) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        const bool last = total != 0 && done == total;
        if (!last && now - last_report < std::chrono::milliseconds{50}) {
            return;
        }
        last_report = now;
        const double extracted =
            total_bytes != 0 ? static_cast<double>(bytes_done) / static_cast<double>(total_bytes)
                             : 0.0;
        double fraction = ExtractionShare * extracted;
        if (stage == StageConverting) {
            fraction = ExtractionShare + (1.0 - ExtractionShare) *
                                             (seq != 0 ? static_cast<double>(consumed) /
                                                             static_cast<double>(seq)
                                                       : 1.0);
        } else if (stage == StageWriting) {
            fraction = last ? 1.0 : reported_fraction;
        }
        reported_fraction = std::max(reported_fraction, std::min(fraction, 1.0));
        progress(Progress{std::string(stage), done, total, reported_fraction, seq});
    };
    const auto begin = std::chrono::steady_clock::now();
    report(StageReading, 0, 0);

    const fs::path output_dir = options.output_dir.empty() ? TitleDir(title_id) : options.output_dir;
    std::error_code ec;
    fs::create_directories(output_dir, ec);
    const fs::path compute_path = output_dir / "warm-compute.bin";
    fs::path compute_tmp = compute_path;
    compute_tmp += ".tmp";
    std::ofstream compute_out;
    const auto fail = [&](std::string error) {
        compute_out.close();
        std::error_code ignored;
        fs::remove(compute_tmp, ignored);
        result.ok = false;
        result.error = std::move(error);
        LOG_WARNING(Render_Vulkan, "Shader precache build for {:016x} failed: {}", title_id,
                    result.error);
        return result;
    };

    GameFiles game;
    if (const auto error = OpenGame(system, game_path, game, stop)) {
        return fail(*error);
    }
    if (stop.stop_requested()) {
        return fail("Stopped");
    }

    // The programs of the first Switch are Maxwell's.
    const bool first_switch = game.nup == nullptr && (title_id >> 56) == 0x01;

    // Archive list, in the offline pipeline's order: every shader archive of each package, then
    // each package's effects, sorted by path inside a package (see ClassifyGameFile).
    std::vector<ArchiveFile> archives;
    std::vector<ArchiveFile> effects;
    ZstdDictionaries dictionaries;
    FileSys::VirtualFile dictionary_pack;
    for (const auto& romfs : game.romfs) {
        std::vector<ArchiveFile> files;
        ListFiles(romfs, "", files);
        std::sort(files.begin(), files.end(),
                  [](const ArchiveFile& a, const ArchiveFile& b) { return a.path < b.path; });
        std::vector<ArchiveFile> package_effects;
        const auto find = [&](std::string_view path) -> FileSys::VirtualFile {
            const auto it = std::ranges::find(files, path, &ArchiveFile::path);
            return it == files.end() ? nullptr : it->file;
        };
        if (const auto trpfs = find("arc/data.trpfs"), trpfd = find("arc/data.trpfd");
            trpfs != nullptr && trpfd != nullptr) {
            // The Trinity engine: one file of tens of thousands of packs, only some with shaders.
            try {
                u64 index_offset = 0;
                trpfs->ReadObject(&index_offset, 8);
                const u64 size = trpfs->GetSize();
                if (index_offset >= size || size - index_offset > (256ULL << 20)) {
                    throw ArchiveError("invalid TRPFS index");
                }
                const auto packs =
                    ListTrinityPacks(trpfd->ReadAllBytes(),
                                     trpfs->ReadBytes(size - index_offset, index_offset));
                for (const auto& pack : packs) {
                    if (pack.offset < size && pack.size <= size - pack.offset) {
                        archives.push_back({pack.name, std::make_shared<FileSys::OffsetVfsFile>(
                                                           trpfs, pack.size, pack.offset)});
                    }
                }
                LOG_INFO(Render_Vulkan, "Shader precache build: {} Trinity packs with shaders",
                         packs.size());
            } catch (const ArchiveError& e) {
                LOG_WARNING(Render_Vulkan, "Shader precache: arc/data.trpfs: {}", e.what());
            }
        }
        for (const auto& file : files) { // Koei Tecmo's archives
            if (!file.path.ends_with(".rdb")) {
                continue;
            }
            const auto rdx = find(file.path.substr(0, file.path.size() - 1) + "x");
            if (rdx == nullptr) {
                continue;
            }
            const std::string folder = file.path.substr(0, file.path.rfind('/') + 1);
            try {
                const auto shaders =
                    ListKoeiShaders(file.file->ReadAllBytes(), rdx->ReadAllBytes());
                std::map<u32, FileSys::VirtualFile> packs;
                size_t used = 0;
                for (const auto& shader : shaders) {
                    auto& pack = packs[shader.archive];
                    const std::string name = fmt::format("0x{:08x}.fdata", shader.archive);
                    if (pack == nullptr) {
                        const auto it = std::ranges::find_if(files, [&](const ArchiveFile& f) {
                            return f.path.starts_with(folder) && f.path.ends_with("/" + name);
                        });
                        if (it == files.end()) {
                            continue;
                        }
                        pack = it->file;
                    }
                    if (shader.offset < pack->GetSize() &&
                        shader.size <= pack->GetSize() - shader.offset) {
                        ++used;
                        archives.push_back(
                            {fmt::format("{}{}/{:08x}.g1s", folder, name, shader.name),
                             std::make_shared<FileSys::OffsetVfsFile>(
                                 pack, static_cast<size_t>(shader.size),
                                 static_cast<size_t>(shader.offset)),
                             file.path.ends_with("/system.rdb")});
                    }
                }
                LOG_INFO(Render_Vulkan, "Shader precache build: {}: {} of {} shader files",
                         file.path, used, shaders.size());
            } catch (const ArchiveError& e) {
                LOG_WARNING(Render_Vulkan, "Shader precache: {}: {}", file.path, e.what());
            }
        }
        AddBezelArchives(files, archives, stop);
        for (auto& file : files) {
            switch (ClassifyGameFile(file.path)) {
            case GameFileKind::ShaderArchive:
                archives.push_back(file);
                break;
            case GameFileKind::Effect:
                package_effects.push_back(file);
                break;
            case GameFileKind::ZstdDictionaries:
                dictionary_pack = file.file; // the newest package wins
                break;
            case GameFileKind::Other:
                break;
            }
        }
        effects.insert(effects.end(), package_effects.begin(), package_effects.end());
    }
    archives.insert(archives.end(), effects.begin(), effects.end());
    if (first_switch) {
        // The packs of the Trinity engine are already told apart (Scarlet, Violet, Z-A).
        std::erase_if(archives,
                      [](const ArchiveFile& file) { return !file.path.ends_with(".trpak"); });
        const bool trinity = !archives.empty();
        for (const auto& romfs : game.romfs) {
            std::vector<ArchiveFile> files;
            ListFiles(romfs, "", files);
            std::erase_if(files, [trinity](const ArchiveFile& file) {
                return !MayHoldMaxwellPrograms(file.path) || file.file->GetSize() < 256 ||
                       (trinity && file.path.starts_with("arc/data.trpf"));
            });
            std::ranges::sort(files, {}, &ArchiveFile::path);
            for (const auto& file : files) {
                AddInParts(file, archives);
            }
        }
    }
    // An update brings whole files: those of the packages before it with the same path are never
    // read by the game. With both, Ocarina of Time had 54766 sets to build instead of 28092.
    {
        std::unordered_set<std::string> newer;
        std::vector<ArchiveFile> used;
        for (auto it = archives.rbegin(); it != archives.rend(); ++it) {
            if (newer.insert(it->path).second) {
                used.push_back(std::move(*it));
            }
        }
        std::ranges::reverse(used);
        archives = std::move(used);
    }
    for (const auto& archive : archives) {
        total_bytes += archive.file->GetSize();
    }
    if (stop.stop_requested()) {
        return fail("Stopped");
    }
    if (dictionary_pack) {
        try {
            dictionaries.Load(dictionary_pack->ReadAllBytes());
        } catch (const ArchiveError& e) {
            LOG_WARNING(Render_Vulkan, "Shader precache: zstd dictionary pack: {}", e.what());
        }
    }
    // Without archives the file is written empty: the precache then has only the pipeline cache
    // of earlier sessions to build.
    result.archives = archives.size();
    LOG_INFO(Render_Vulkan, "Shader precache build: {} archives, {} zstd dictionaries",
             archives.size(), dictionaries.Count());
    for (size_t i = 0; i < game.romfs.size(); ++i) {
        std::vector<ArchiveFile> files;
        ListFiles(game.romfs[i], "", files);
        LOG_INFO(Render_Vulkan, "Shader precache build: RomFS {}: {} files", i, files.size());
    }
    const auto list_unknown = [&game] {
        // What the game has instead, to learn its format from a log: by extension, the number of
        // files, their size, and the first bytes and path of the largest.
        struct Kind {
            size_t count{};
            u64 bytes{};
            u64 largest{};
            ArchiveFile file;
        };
        std::map<std::string, Kind> kinds;
        for (const auto& romfs : game.romfs) {
            std::vector<ArchiveFile> files;
            ListFiles(romfs, "", files);
            for (const auto& file : files) {
                const auto slash = file.path.rfind('/');
                const auto dot = file.path.find('.', slash == std::string::npos ? 0 : slash);
                auto& kind = kinds[dot == std::string::npos ? "" : file.path.substr(dot)];
                const u64 size = file.file->GetSize();
                ++kind.count;
                kind.bytes += size;
                if (size >= kind.largest) {
                    kind.largest = size;
                    kind.file = file;
                }
            }
        }
        std::vector<std::pair<std::string, Kind>> order(kinds.begin(), kinds.end());
        std::ranges::stable_sort(order, std::ranges::greater{},
                                 [](const auto& e) { return e.second.bytes; });
        for (size_t i = 0; i < std::min<size_t>(order.size(), 60); ++i) {
            const auto& [name, kind] = order[i];
            std::string start;
            for (const u8 byte : kind.file.file->ReadBytes(std::min<u64>(kind.largest, 64))) {
                start += fmt::format("{:02x}", byte);
            }
            LOG_INFO(Render_Vulkan, "Unknown game files: \"{}\": {} files, {} KiB; largest {}: {}",
                     name, kind.count, kind.bytes >> 10, kind.file.path, start);
            // Tests: "place:size,place:size" (hexadecimal), to learn a format.
            if (const char* parts = std::getenv("EDEN_NX2_UNKNOWN_PARTS"); parts && i == 0 && kind.largest > (1ULL << 30)) {
                for (const char* at = parts; *at != '\0';) {
                    char* end{};
                    const u64 place = std::strtoull(at, &end, 16);
                    const u64 size = *end == ':' ? std::strtoull(end + 1, &end, 16) : 0;
                    const auto data = kind.file.file->ReadBytes(
                        static_cast<size_t>(std::min<u64>(size, 64ULL << 20)),
                        static_cast<size_t>(place));
                    std::ofstream out(Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) /
                                          fmt::format("unknown_{:x}.bin", place),
                                      std::ios::binary);
                    out.write(reinterpret_cast<const char*>(data.data()),
                              static_cast<std::streamsize>(data.size()));
                    at = *end == ',' ? end + 1 : end + std::strlen(end);
                }
            }
        }
    };
    if (archives.empty() || std::getenv("EDEN_NX2_LIST_GAME_FILES") != nullptr) {
        list_unknown();
    }

    compute_out.open(compute_tmp, std::ios::binary | std::ios::trunc);
    if (!compute_out) {
        return fail("Cannot write to " + Common::FS::PathToUTF8String(output_dir));
    }
    WriteHeader(compute_out);

    std::unordered_set<PairHash, PairHasher> compute_identities;
    std::unordered_set<std::string> compute_keys;
    GraphicsCollector graphics;
    size_t archive_errors = 0;
    size_t member_errors = 0;
    std::map<std::string, std::pair<size_t, std::string>> error_kinds;

    const size_t threads =
        options.threads != 0
            ? options.threads
            : std::clamp<size_t>(std::thread::hardware_concurrency() / 4, 2, 6);
    auto converter = std::make_unique<Converter>(threads, stop);

    // Consumes finished conversions in submission order (first program wins on equal keys).
    const auto consume = [&](JobResult&& r) {
        ++consumed;
        if (!r.ok) {
            ++result.skipped;
            return;
        }
        const std::string key(reinterpret_cast<const char*>(r.compute_key.data()),
                              r.compute_key.size());
        if (compute_keys.insert(key).second) {
            compute_out.write(reinterpret_cast<const char*>(r.bytes.data()),
                              static_cast<std::streamsize>(r.bytes.size()));
            ++result.compute_programs;
        }
    };
    const auto drain = [&] {
        while (auto r = converter->Next(false)) {
            consume(std::move(*r));
        }
    };

    if (first_switch) {
        // Any file can hold programs, and there are tens of thousands: read one after another,
        // unpacked and searched on several threads, their programs kept in the files' order.
        if (game.exefs != nullptr) {
            const auto programs = FindMaxwellPrograms(
                ReadProgramSegments(game.exefs->GetFile("main")), &dictionaries, stop);
            LOG_INFO(Render_Vulkan, "Shader precache build: {} in the program itself",
                     programs.size());
            graphics.BeginArchive();
            for (auto record : programs) {
                graphics.Add(std::move(record));
            }
        }
        std::map<std::string, size_t> found_in; // By extension
        std::deque<std::pair<u64, std::future<std::vector<MaxwellRecord>>>> searches;
        u64 waiting = 0;
        size_t searched = 0;
        // What is unpacked takes several times this: less at once where memory is short.
        const u64 memory = Common::GetMemInfo().TotalPhysicalMemory;
        const bool small = memory != 0 && memory < (12ULL << 30);
        const size_t most =
            std::clamp<size_t>(std::thread::hardware_concurrency(), 2, small ? 4 : 16);
        const u64 most_waiting = (small ? 192ULL : 512ULL) << 20;
        const auto take = [&] {
            auto records = searches.front().second.get();
            bytes_done += searches.front().first;
            waiting -= searches.front().first;
            searches.pop_front();
            graphics.BeginArchive();
            for (auto& record : records) {
                graphics.Add(std::move(record));
            }
            const std::string& path = archives[searched].path;
            if (!records.empty()) {
                const auto dot = path.find('.', path.rfind('/') + 1);
                found_in[dot == std::string::npos ? path : path.substr(dot)] += records.size();
            }
            report(StageExtracting, ++searched, archives.size());
        };
        for (const auto& archive : archives) {
            const u64 size = archive.file->GetSize();
            while (!searches.empty() &&
                   (searches.size() >= most || waiting + size > most_waiting)) {
                take();
            }
            if (stop.stop_requested()) {
                break;
            }
            waiting += size;
            searches.emplace_back(
                size, std::async(std::launch::async, [data = archive.file->ReadAllBytes(),
                                                      &dictionaries, stop,
                                                      starts = static_cast<size_t>(archive.starts),
                                                      trinity = archive.path.ends_with(
                                                          ".trpak")]() mutable {
                    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
                    return FindMaxwellPrograms(std::move(data), &dictionaries, stop, starts,
                                               trinity);
                }));
        }
        while (!searches.empty()) {
            take();
        }
        if (stop.stop_requested()) {
            converter.reset();
            return fail("Stopped");
        }
        std::string where;
        for (const auto& [extension, count] : found_in) {
            where += fmt::format(" {} in \"{}\",", count, extension);
        }
        LOG_INFO(Render_Vulkan, "Shader precache build: programs found:{}", where);
        if (found_in.empty()) {
            list_unknown();
        }
        archives.clear();
    }
    for (size_t archive_index = 0; archive_index < archives.size(); ++archive_index) {
        if (stop.stop_requested()) {
            converter.reset();
            return fail("Stopped");
        }
        report(StageExtracting, archive_index, archives.size());
        const auto& archive = archives[archive_index];
        const auto data = archive.file->ReadAllBytes();
        // Half of an archive's share when read, the rest when walked.
        const u64 archive_bytes = archive.file->GetSize();
        bytes_done += archive_bytes / 2;
        report(StageExtracting, archive_index, archives.size());
        const auto name = archive.path.substr(archive.path.rfind('/') + 1);
        const auto on_record = [&](const ShaderRecord& record) {
            if (record.stage != ProgramStage::Compute) {
                graphics.Add(record, Hash128(record.code));
                return;
            }
            if (!compute_identities.insert(PairHash{Hash128(record.code), Hash128(record.control)})
                     .second) {
                return;
            }
            const auto values = ReadComputeControl(record.control);
            if (!values || !values->workgroup[0] || !values->workgroup[1] ||
                !values->workgroup[2]) {
                ++result.skipped;
                return;
            }
            Job job;
            job.control = *values;
            job.seq = seq++;
            job.program.assign(record.code.begin(), record.code.end());
            job.constants.assign(record.constants.begin(), record.constants.end());
            job.control_bytes.assign(record.control.begin(), record.control.end());
            converter->Push(std::move(job));
            while (converter->Pending() > MaxPendingJobs && !stop.stop_requested()) {
                if (auto r = converter->Next(true)) {
                    consume(std::move(*r));
                }
            }
        };
        const auto on_member_error = [&](const std::string& error) {
            ++member_errors;
            // Numbers and names aside, which kinds of errors.
            std::string kind;
            std::string_view text = error;
            if (const size_t colon = text.find(": "); colon != std::string_view::npos) {
                // From the extension of the member's name.
                const size_t dot = text.substr(0, colon).rfind('.');
                text.remove_prefix(dot == std::string_view::npos ? colon : dot);
            }
            for (const char c : text.substr(0, 90)) {
                kind += c;
            }
            if (error_kinds.size() < 40 || error_kinds.contains(kind)) {
                auto& entry = error_kinds[kind];
                if (entry.first++ == 0) {
                    entry.second = archive.path + ": " + error;
                }
            }
            LOG_DEBUG(Render_Vulkan, "Shader precache: {}: {}", archive.path, error);
        };
        graphics.BeginArchive(archive.spare);
        try {
            WalkArchive(data, name, &dictionaries, on_record, on_member_error, stop);
        } catch (const ArchiveError& e) {
            ++archive_errors;
            LOG_WARNING(Render_Vulkan, "Shader precache: {}: {}", archive.path, e.what());
        }
        bytes_done += archive_bytes - archive_bytes / 2;
        drain();
    }
    report(StageExtracting, archives.size(), archives.size());

    const size_t total_jobs = seq;
    while (consumed < total_jobs) {
        if (stop.stop_requested()) {
            converter.reset();
            return fail("Stopped");
        }
        report(StageConverting, consumed, total_jobs);
        if (auto r = converter->Next(true)) {
            consume(std::move(*r));
        }
    }
    report(StageConverting, total_jobs, total_jobs);
    converter.reset();

    report(StageWriting, 0, 1);
    compute_out.close();
    if (!compute_out) {
        return fail("Writing the precache file failed");
    }
    // A new file: the marker and count of the old one no longer apply.
    std::error_code ignored;
    fs::remove(WarmMarkerPath(compute_path), ignored);
    fs::remove(WarmCountPath(compute_path), ignored);
    fs::rename(compute_tmp, compute_path, ec);
    if (ec) {
        return fail("Cannot replace " + Common::FS::PathToUTF8String(compute_path));
    }
    graphics.KeepCommon();
    if (!graphics.Write(output_dir / "warm-graphics.bin")) {
        LOG_WARNING(Render_Vulkan, "Shader precache: the graphics programs could not be written");
    }
    for (const auto& [kind, entry] : error_kinds) {
        LOG_INFO(Render_Vulkan, "Shader precache: {}x \"{}\", first in {}", entry.first, kind,
                 entry.second);
    }
    result.graphics_programs = graphics.Programs();
    result.graphics_sets = graphics.Variations();
    WriteWarmCount(compute_path, result.compute_programs);
    report(StageWriting, 1, 1);
    result.ok = true;
    LOG_INFO(Render_Vulkan,
             "Shader precache build for {:016x}: {} compute entries, {} programs skipped, {} "
             "archive and {} member errors, {:.1f} s",
             title_id, result.compute_programs, result.skipped, archive_errors, member_errors,
             std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
    return result;
}

} // namespace VideoCommon::ShaderWarm
