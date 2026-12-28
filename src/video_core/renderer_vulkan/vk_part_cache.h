// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;

/// The compiled shader parts (VK_EXT_graphics_pipeline_library) of a title in a file of our own:
/// for each set of shaders, the contents of a small VkPipelineCache its two parts were compiled
/// with. AMD's driver has a cache of its own, but new sets of shaders made ahead of time still took it
/// 100 ms and more in the game.
/// Names of the SPIR-V of a pipeline.
struct ShaderKeys {
    u64 set{};      ///< Every stage
    u64 before{};   ///< The stages before the fragment one, and the layout
    u64 fragment{}; ///< The fragment stage, and the layout
};

class PartCacheFile {
public:
    /// Opens (or starts) the file at `path`; null where it isn't used (EDEN_NX2_PART_CACHE: AMD
    /// by default, 1 = every driver, 0 = none).
    static std::unique_ptr<PartCacheFile> Open(const Device& device,
                                               const std::filesystem::path& path);
    ~PartCacheFile();

    /// The file of the running title, or null.
    static PartCacheFile* Instance();
    static void SetInstance(PartCacheFile* file);

    [[nodiscard]] bool Has(u64 key);
    [[nodiscard]] bool Empty() {
        std::scoped_lock lock{mutex};
        return index.empty();
    }
    /// A cache to compile the parts of a set with, empty.
    [[nodiscard]] vk::PipelineCache MakeEmpty() const;
    /// Writes down what a cache holds now. False when the driver put nothing in it.
    bool Save(u64 key, const vk::PipelineCache& cache);
    /// A cache with the parts of a set, null when the file hasn't them.
    [[nodiscard]] vk::PipelineCache Load(u64 key);
    /// Has `key` (one part) read from the record of `set`, which holds both its parts.
    void Alias(u64 key, u64 set);

    /// Counts a part made with a loaded cache: whether the driver found it there, and its time.
    void NoteBuilt(bool hit, double ms);
    /// Counts a part the game drew with first, which the file hadn't.
    void NoteMissing(const ShaderKeys& keys, bool fragment, double ms);
    void LogTotals(const char* when);

private:
    explicit PartCacheFile(const Device& device);

    struct Entry {
        u64 offset;
        u32 raw_size;
        u32 packed_size;
    };
    const Device& device;
    std::mutex mutex;
    std::FILE* file{};
    std::unordered_map<u64, Entry> index;
    u64 end{};
    u64 saved{}, empty{}, raw_bytes{}, packed_bytes{};
    u64 built{}, hits{}, missing{};
    double hit_ms{}, miss_ms{}, longest_ms{};
};

} // namespace Vulkan
