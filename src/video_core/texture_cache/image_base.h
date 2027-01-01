// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "common/common_funcs.h"
#include "common/common_types.h"
#include "common/hash.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view_info.h"
#include "video_core/texture_cache/types.h"

namespace Tegra {
class MemoryManager;
}

namespace VideoCommon {

enum class ImageFlagBits : u32 {
    AcceleratedUpload = 1 << 0, ///< Upload can be accelerated in the GPU
    Converted = 1 << 1,   ///< Guest format is not supported natively and it has to be converted
    CpuModified = 1 << 2, ///< Contents have been modified from the CPU
    GpuModified = 1 << 3, ///< Contents have been modified from the GPU
    Tracked = 1 << 4,     ///< Writes and reads are being hooked from the CPU JIT
    Strong = 1 << 5,      ///< Exists in the image table, the dimensions are can be trusted
    Registered = 1 << 6,  ///< True when the image is registered
    Picked = 1 << 7,      ///< Temporary flag to mark the image as picked
    Remapped = 1 << 8,    ///< Image has been remapped.
    Sparse = 1 << 9,      ///< Image has non continuous submemory.

    // Garbage Collection Flags
    BadOverlap = 1 << 10, ///< This image overlaps other but doesn't fit, has higher
                          ///< garbage collection priority
    Alias = 1 << 11,      ///< This image has aliases and has priority on garbage
                          ///< collection
    CostlyLoad = 1 << 12, ///< Protected from low-tier GC as it is costly to load back.

    // Rescaler
    Rescaled = 1 << 13,
    CheckingRescalable = 1 << 14,
    IsRescalable = 1 << 15,

    AsynchronousDecode = 1 << 16,
    IsDecoding = 1 << 17, ///< Is currently being decoded asynchronously.
    Unbacked = 1 << 18,   ///< Host image has no memory (too big to back); never upload/download.
    /// The host image keeps only mip levels >= host_level_offset (its decoded copy would not fit
    /// in VRAM); uploads skip the rest, downloads are never done.
    TrimmedLevels = 1 << 19,
    ZeroFilled = 1 << 20, ///< Cleared to zero blocks before its first asynchronous decode.
    /// Over Switch 2 sparse blocks nobody wrote: all zeros, so the host image has no memory
    /// (Unbacked) until the first write, which makes a backed image replace it.
    UnwrittenSparse = 1 << 21,
    /// A large array over Switch 2 sparse blocks: unbacked, each layer gets device memory when
    /// something is written to it (Image::BindLayers) and only those layers are uploaded.
    SparseLayers = 1 << 22,
    /// A large single image over Switch 2 sparse blocks: unbacked, each host sparse block gets
    /// device memory when the guest memory under it can hold data (Image::BindTiles), and only
    /// the parts written are uploaded.
    SparseTiles = 1 << 23,
    /// A SparseTiles image whose guest tiles were unmapped: before its next use its blocks go
    /// back to the zeroed one and the tiles mapped then are loaded again (TextureCache::
    /// RefreshUnmappedSparseTiles), instead of deleting and re-creating the image.
    SparseTilesUnmapped = 1 << 24,
};
DECLARE_ENUM_FLAG_OPERATORS(ImageFlagBits)

/// Flags with which TextureCache::PrepareImage has something to do before the image is sampled.
constexpr u32 IMAGE_SAMPLING_WORK{static_cast<u32>(ImageFlagBits::CpuModified) |
                                  static_cast<u32>(ImageFlagBits::Alias) |
                                  static_cast<u32>(ImageFlagBits::SparseTilesUnmapped)};

/// v308: an image's flags. Setting one of IMAGE_SAMPLING_WORK also clears the image's mark
/// (TextureCache::SampledMarks), which draws check instead of the image itself.
class ImageFlags {
public:
    constexpr ImageFlags(ImageFlagBits bits_) noexcept : bits{bits_} {}

    constexpr operator ImageFlagBits() const noexcept {
        return bits;
    }
    constexpr explicit operator u32() const noexcept {
        return static_cast<u32>(bits);
    }

    ImageFlags& operator=(ImageFlagBits value) noexcept {
        bits = value;
        ClearMarkFor(value);
        return *this;
    }
    ImageFlags& operator|=(ImageFlagBits value) noexcept {
        bits |= value;
        ClearMarkFor(value);
        return *this;
    }
    ImageFlags& operator&=(ImageFlagBits value) noexcept {
        if ((static_cast<u32>(bits & ~value) & static_cast<u32>(ImageFlagBits::GpuModified)) != 0) {
            // The next draw into it has to set it again (TextureCache::TargetsStillPrepared).
            ClearMark();
        }
        bits &= value;
        return *this;
    }

    void LinkMark(u32* mark_) noexcept {
        mark = mark_;
        ClearMark();
    }
    [[nodiscard]] const u32* Mark() const noexcept {
        return mark;
    }
    void ClearMark() noexcept {
        if (mark != nullptr) {
            *mark = 0;
        }
    }

private:
    void ClearMarkFor(ImageFlagBits value) noexcept {
        if ((static_cast<u32>(value) & IMAGE_SAMPLING_WORK) != 0) {
            ClearMark();
        }
    }

    ImageFlagBits bits;
    u32* mark{};
};

struct ImageViewInfo;

struct AliasedImage {
    std::vector<ImageCopy> copies;
    ImageId id;
};

struct NullImageParams {};

struct ImageBase {
    explicit ImageBase(const ImageInfo& info, GPUVAddr gpu_addr, VAddr cpu_addr);
    explicit ImageBase(const NullImageParams&);

    [[nodiscard]] std::optional<SubresourceBase> TryFindBase(GPUVAddr other_addr) const noexcept;

    [[nodiscard]] ImageViewId FindView(const ImageViewInfo& view_info) const noexcept;

    void InsertView(const ImageViewInfo& view_info, ImageViewId image_view_id);

    [[nodiscard]] bool IsSafeGpuCopy() const noexcept;

    [[nodiscard]] bool Overlaps(VAddr overlap_cpu_addr, size_t overlap_size) const noexcept {
        const VAddr overlap_end = overlap_cpu_addr + overlap_size;
        return cpu_addr < overlap_end && overlap_cpu_addr < cpu_addr_end;
    }

    [[nodiscard]] bool OverlapsGPU(GPUVAddr overlap_gpu_addr, size_t overlap_size) const noexcept {
        const VAddr overlap_end = overlap_gpu_addr + overlap_size;
        const GPUVAddr gpu_addr_end = gpu_addr + guest_size_bytes;
        return gpu_addr < overlap_end && overlap_gpu_addr < gpu_addr_end;
    }

    void CheckBadOverlapState();
    void CheckAliasState();

    bool HasScaled() const {
        return has_scaled;
    }

    mutable u64 trace_identity{}; ///< Diagnostic identity, retained across slot-vector moves.
    ImageInfo info;

    u64 guest_size_bytes = 0;
    u32 unswizzled_size_bytes = 0;
    u32 converted_size_bytes = 0;
    u32 scale_rating = 0;
    u32 host_level_offset = 0; ///< Guest mip level held by host mip 0 (see TrimmedLevels).
    /// Large layered images uploaded by layer: one bit per layer written since the last upload
    /// while CpuModified. Empty while CpuModified means the whole image.
    std::vector<u64> dirty_layers;
    /// SparseTiles images: the guest byte ranges (offset, size) written since the last upload while
    /// CpuModified. Empty while CpuModified means all of it that can hold data.
    std::vector<std::pair<u64, u64>> dirty_ranges;
    u64 scale_tick = 0;
    bool has_scaled = false;

    size_t channel = 0;

    ImageFlags flags = ImageFlagBits::CpuModified;

    GPUVAddr gpu_addr = 0;
    VAddr cpu_addr = 0;
    VAddr cpu_addr_end = 0;

    u64 modification_tick = 0;
    /// Tick of the latest CPU write: an upload of that data is as new as the write, not newer.
    u64 cpu_modification_tick = 0;
    u64 first_written_frame = 0; ///< First frame_tick+1 a non-clear GPU write modified this image.
    u64 last_written_frame = 0;  ///< Last frame_tick+1 a non-clear GPU write modified this image.
    u64 cleared_frame = 0;       ///< Last frame_tick+1 a full clear invalidated this image.
    size_t lru_index = SIZE_MAX;
    u64 sampled_lru_frame = ~u64{0};

    std::array<u32, MAX_MIP_LEVELS> mip_level_offsets{};

    std::vector<ImageViewInfo> image_view_infos;
    std::vector<ImageViewId> image_view_ids;

    boost::container::small_vector<u32, 16> slice_offsets;
    boost::container::small_vector<SubresourceBase, 16> slice_subresources;

    std::vector<AliasedImage> aliased_images;
    /// Where the cache stood when no alias was found newer (TextureCache::SynchronizeAliases).
    u64 aliases_checked_tick = ~u64{0};
    u64 aliases_checked_serial = ~u64{0};
    std::vector<ImageId> overlapping_images;
    ImageMapId map_view_id{};

    /// v260: a plain render target the collector may park (TextureCache::ParkImage) and the flags
    /// its constructor gave it, for when it comes back at another address.
    bool nx2_parkable = false;
    bool nx2_unwatched{}; ///< Tracked without counting its pages (TrackImage)
    /// Where RegisterImage wrote it down: the page tables and the memory of the program that made
    /// it. Another one may be running when it is deleted (a screen of the console over the game).
    ::Common::unordered_map<u64, std::vector<ImageId>, Common::IdentityHash<u64>>* gpu_pages{};
    ::Common::unordered_map<u64, std::vector<ImageId>, Common::IdentityHash<u64>>* sparse_pages{};
    Tegra::MemoryManager* owner_memory{};
    u32 nx2_transient_index = ~0U; ///< In TextureCache::nx2_transients while registered.
    ImageFlagBits nx2_initial_flags = ImageFlagBits::CpuModified;
};

struct ImageMapView {
    explicit ImageMapView(GPUVAddr gpu_addr, VAddr cpu_addr, size_t size, ImageId image_id);

    [[nodiscard]] bool Overlaps(VAddr overlap_cpu_addr, size_t overlap_size) const noexcept {
        const VAddr overlap_end = overlap_cpu_addr + overlap_size;
        const VAddr cpu_addr_end = cpu_addr + size;
        return cpu_addr < overlap_end && overlap_cpu_addr < cpu_addr_end;
    }

    [[nodiscard]] bool OverlapsGPU(GPUVAddr overlap_gpu_addr, size_t overlap_size) const noexcept {
        const GPUVAddr overlap_end = overlap_gpu_addr + overlap_size;
        const GPUVAddr gpu_addr_end = gpu_addr + size;
        return gpu_addr < overlap_end && overlap_gpu_addr < gpu_addr_end;
    }

    GPUVAddr gpu_addr;
    VAddr cpu_addr;
    size_t size;
    ImageId image_id;
    bool picked{};
};

struct ImageAllocBase {
    std::vector<ImageId> images;
};

bool AddImageAlias(ImageBase& lhs, ImageBase& rhs, ImageId lhs_id, ImageId rhs_id);

} // namespace VideoCommon
