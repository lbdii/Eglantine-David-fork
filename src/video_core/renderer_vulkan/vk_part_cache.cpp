// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <zstd.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "video_core/renderer_vulkan/vk_part_cache.h"
#include "video_core/vulkan_common/vulkan_device.h"

#ifndef _WIN32
#define _fseeki64 fseeko
#define _ftelli64 ftello
#endif

namespace Vulkan {
namespace {

constexpr std::array<char, 8> FileMagic{'E', 'G', 'L', 'P', 'A', 'R', 'T', '1'};
constexpr u32 RecordMagic = 0x31545250; // "PRT1"
/// A record without contents: `raw_size` and `packed_size` hold the place of the record it names.
constexpr u32 AliasMagic = 0x41545250; // "PRTA"
/// What an empty VkPipelineCache writes: its header (32 bytes) and at most a few words.
constexpr size_t EmptySize = 128;

std::atomic<PartCacheFile*> instance{};

struct Header {
    std::array<char, 8> magic{FileMagic};
    std::array<u8, VK_UUID_SIZE> uuid{};
    u32 driver{};
    u32 device{};
    bool operator==(const Header&) const = default;
};
struct Record {
    u32 magic{RecordMagic};
    u32 raw_size{};
    u64 key{};
    u32 packed_size{};
    u32 reserved{};
};

} // Anonymous namespace

PartCacheFile::PartCacheFile(const Device& device_) : device{device_} {}

PartCacheFile::~PartCacheFile() {
    PartCacheFile* self = this;
    instance.compare_exchange_strong(self, nullptr);
    LogTotals("at the end");
    if (file != nullptr) {
        std::fclose(file);
    }
}

PartCacheFile* PartCacheFile::Instance() {
    return instance.load(std::memory_order_acquire);
}

void PartCacheFile::SetInstance(PartCacheFile* file_) {
    instance.store(file_, std::memory_order_release);
}

std::unique_ptr<PartCacheFile> PartCacheFile::Open(const Device& device,
                                                   const std::filesystem::path& path) {
    const char* const value = std::getenv("EDEN_NX2_PART_CACHE");
    const bool wanted = value != nullptr && *value != '\0'
                            ? *value != '0'
                            : device.GetDriverID() == VK_DRIVER_ID_AMD_PROPRIETARY;
    if (!wanted) {
        return nullptr;
    }
    std::unique_ptr<PartCacheFile> result{new PartCacheFile(device)};
    Header header;
    std::memcpy(header.uuid.data(), device.GetPhysical().GetProperties().pipelineCacheUUID,
                VK_UUID_SIZE);
    header.driver = device.GetDriverVersion();
    header.device = device.GetDeviceID();
    const std::string name = Common::FS::PathToUTF8String(path);
    result->file = std::fopen(name.c_str(), "r+b");
    if (result->file != nullptr) {
        Header found;
        if (std::fread(&found, sizeof(found), 1, result->file) != 1 || !(found == header)) {
            LOG_INFO(Render_Vulkan, "Part cache: another driver, starting a new file");
            std::fclose(result->file);
            result->file = nullptr;
        }
    }
    if (result->file == nullptr) {
        result->file = std::fopen(name.c_str(), "w+b");
        if (result->file == nullptr) {
            LOG_ERROR(Render_Vulkan, "Part cache: can't create {}", name);
            return nullptr;
        }
        std::fwrite(&header, sizeof(header), 1, result->file);
        std::fflush(result->file);
    }
    _fseeki64(result->file, 0, SEEK_END);
    const u64 file_end = static_cast<u64>(_ftelli64(result->file));
    // A record cut short (the emulator stopped while writing) ends the scan and is written over.
    result->end = sizeof(header);
    std::unordered_map<u64, Entry> by_place;
    for (;;) {
        Record record;
        _fseeki64(result->file, static_cast<long long>(result->end), SEEK_SET);
        if (std::fread(&record, sizeof(record), 1, result->file) != 1) {
            break;
        }
        if (record.magic == AliasMagic) {
            const u64 place = u64{record.packed_size} << 32 | record.raw_size;
            if (const auto target = by_place.find(place); target != by_place.end()) {
                result->index.try_emplace(record.key, target->second);
            }
            result->end += sizeof(record);
            continue;
        }
        if (record.magic != RecordMagic ||
            result->end + sizeof(record) + record.packed_size > file_end) {
            break;
        }
        const Entry entry{result->end + sizeof(record), record.raw_size, record.packed_size};
        result->index[record.key] = entry;
        by_place[entry.offset] = entry;
        result->end += sizeof(record) + record.packed_size;
    }
    LOG_INFO(Render_Vulkan, "Part cache: {} shader parts or sets of them ({} MiB) in {}",
             result->index.size(), result->end >> 20, name);
    return result;
}

bool PartCacheFile::Has(u64 key) {
    std::scoped_lock lock{mutex};
    return index.contains(key);
}

vk::PipelineCache PartCacheFile::MakeEmpty() const {
    return device.GetLogical().CreatePipelineCache({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .initialDataSize = 0,
        .pInitialData = nullptr,
    });
}

bool PartCacheFile::Save(u64 key, const vk::PipelineCache& cache) {
    size_t size = 0;
    if (cache.Read(&size, nullptr) != VK_SUCCESS || size <= EmptySize || size > (256U << 20)) {
        std::scoped_lock lock{mutex};
        ++empty;
        return false;
    }
    std::vector<u8> raw(size);
    if (cache.Read(&size, raw.data()) != VK_SUCCESS) {
        return false;
    }
    std::vector<u8> packed(ZSTD_compressBound(size));
    const size_t packed_size = ZSTD_compress(packed.data(), packed.size(), raw.data(), size, 3);
    if (ZSTD_isError(packed_size)) {
        return false;
    }
    Record record;
    record.raw_size = static_cast<u32>(size);
    record.key = key;
    record.packed_size = static_cast<u32>(packed_size);
    std::scoped_lock lock{mutex};
    if (index.contains(key)) {
        return true;
    }
    _fseeki64(file, static_cast<long long>(end), SEEK_SET);
    if (std::fwrite(&record, sizeof(record), 1, file) != 1 ||
        std::fwrite(packed.data(), 1, packed_size, file) != packed_size ||
        std::fflush(file) != 0) {
        return false; // The disk is full: the next one is written over it.
    }
    index[key] = {end + sizeof(record), record.raw_size, record.packed_size};
    end += sizeof(record) + packed_size;
    ++saved;
    raw_bytes += size;
    packed_bytes += packed_size;
    return true;
}

vk::PipelineCache PartCacheFile::Load(u64 key) {
    std::vector<u8> packed;
    size_t raw_size = 0;
    {
        std::scoped_lock lock{mutex};
        const auto it = index.find(key);
        if (it == index.end()) {
            return {};
        }
        packed.resize(it->second.packed_size);
        raw_size = it->second.raw_size;
        _fseeki64(file, static_cast<long long>(it->second.offset), SEEK_SET);
        if (std::fread(packed.data(), 1, packed.size(), file) != packed.size()) {
            return {};
        }
    }
    std::vector<u8> raw(raw_size);
    if (ZSTD_decompress(raw.data(), raw.size(), packed.data(), packed.size()) != raw_size) {
        return {};
    }
    return device.GetLogical().CreatePipelineCache({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .initialDataSize = raw.size(),
        .pInitialData = raw.data(),
    });
}

void PartCacheFile::Alias(u64 key, u64 set) {
    std::scoped_lock lock{mutex};
    const auto it = index.find(set);
    if (it == index.end() || index.contains(key)) {
        return;
    }
    const Entry entry = it->second;
    const Record record{
        .magic = AliasMagic,
        .raw_size = static_cast<u32>(entry.offset),
        .key = key,
        .packed_size = static_cast<u32>(entry.offset >> 32),
    };
    _fseeki64(file, static_cast<long long>(end), SEEK_SET);
    if (std::fwrite(&record, sizeof(record), 1, file) != 1 || std::fflush(file) != 0) {
        return;
    }
    index[key] = entry;
    end += sizeof(record);
}

void PartCacheFile::NoteMissing(const ShaderKeys& keys, bool fragment, double ms) {
    std::scoped_lock lock{mutex};
    if (++missing <= 200) {
        LOG_INFO(Render_Vulkan,
                 "Part cache: {} part {:016x} of set {:016x} not made ahead, {:.1f} ms",
                 fragment ? "fragment" : "vertex", fragment ? keys.fragment : keys.before, keys.set,
                 ms);
    }
}

void PartCacheFile::NoteBuilt(bool hit, double ms) {
    bool log = false;
    {
        std::scoped_lock lock{mutex};
        ++built;
        hits += hit ? 1 : 0;
        (hit ? hit_ms : miss_ms) += ms;
        longest_ms = std::max(longest_ms, ms);
        log = built == 16 || built == 64 || built % 256 == 0;
    }
    if (log) {
        LogTotals("so far");
    }
}

void PartCacheFile::LogTotals(const char* when) {
    std::scoped_lock lock{mutex};
    LOG_INFO(Render_Vulkan,
             "Part cache {}: {} parts saved ({} MiB, {} MiB packed), {} left empty by the driver; {} "
             "parts made from the file, {} found by the driver ({:.2f} ms mean), others {:.1f} ms "
             "mean, {:.1f} ms max; {} not in the file",
             when, saved, raw_bytes >> 20, packed_bytes >> 20, empty, built, hits,
             hit_ms / std::max<double>(1.0, static_cast<double>(hits)),
             miss_ms / std::max<double>(1.0, static_cast<double>(built - hits)), longest_ms, missing);
}

} // namespace Vulkan
