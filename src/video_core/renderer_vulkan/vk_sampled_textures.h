// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <span>
#include <vector>

#include "common/common_types.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"

namespace Tegra {
class MemoryManager;
}

namespace Tegra::Engines {
class Maxwell3D;
}

namespace Vulkan {

/// One texture of a graphics pipeline, in descriptor order: where a draw finds its handle and what
/// the shader takes it for.
struct SampledTextureSlot {
    enum class Source : u8 {
        Word,     ///< constant buffer word
        TwoWords, ///< two of them, shifted and ORed
        Program,  ///< Shader::Info::handle_programs[second]
    };
    u32 offset{};
    u32 second{}; ///< second word's offset, or the program
    u8 cbuf{};
    u8 second_cbuf{};
    u8 shift{};
    u8 second_shift{};
    u8 stage{};
    Source source{};
    u8 type{}; ///< Shader::TextureType, 0x80 when sampled with a depth comparison
    u8 pad{};
};
static_assert(sizeof(SampledTextureSlot) == 16);

/// v308: texture handles resolved to what a draw needs of them, the image view and the sampler.
/// Without it each texture of each draw went through the header and sampler tables, the view, its
/// image, the render targets and the sampler's variants: ~300 instructions and ten cache lines,
/// for ~20,000 textures a frame in Ocarina of Time's market. The header and the sampler are still
/// compared with guest memory every time.
class SampledTextureCache {
public:
    /// Left uninitialized by the draws, which have room for MAX_TEXTURES of them.
    struct Texture {
        std::array<u64, 3> descriptor; ///< VkDescriptorImageInfo
        u32 view_index;

        [[nodiscard]] VideoCommon::ImageViewId View() const noexcept {
            return VideoCommon::ImageViewId{view_index};
        }
    };
    static constexpr size_t MAX_TEXTURES = 64;
    static constexpr size_t MAX_PROGRAMS = 64;

    /// EDEN_NX2_SAMPLED_TEXTURES=0 turns it off, =verify resolves every texture again and compares.
    [[nodiscard]] static bool Enabled();

    explicit SampledTextureCache(TextureCache& texture_cache_);

    /// Room for the textures of the draw being configured, MAX_TEXTURES of them.
    [[nodiscard]] Texture* DrawTextures() noexcept {
        return draw_textures.data();
    }

    /// Resolves the textures of a draw, after TextureCache::SynchronizeDescriptors(false).
    /// `program_values` holds the handles of the programs, by stage. False when one of them needs
    /// the complete path (it is a render target of the draw, a rectangle texture...).
    [[nodiscard]] bool Resolve(std::span<const SampledTextureSlot> slots,
                               const Tegra::Engines::Maxwell3D& maxwell3d,
                               const Tegra::MemoryManager& gpu_memory,
                               const std::array<const u32*, 5>& program_values, Texture* out);

private:
    static constexpr size_t SET_BITS = 11;
    static constexpr u64 KEY_VALID = u64{1} << 63;

    struct alignas(64) Entry {
        u64 key{}; ///< handle | type << 32 | tables << 40 | KEY_VALID
        u32 mark_index{};
        u32 mark{};
        const u8* tic_source{};
        const u8* tsc_source{};
        u64 sampler{};    ///< VkSampler
        u64 image_view{}; ///< VkImageView
        GPUVAddr image_addr{};
        u32 view_index{};
        // Second cache line: what the guest had there when the entry was made.
        alignas(64) std::array<u8, 32> tic{};
        std::array<u8, 32> tsc{};
    };
    static_assert(sizeof(Entry) == 128);

    /// The guest state a handle is read with.
    struct Tables {
        TextureCache::SampledTables tables;
        bool via_header{};
        bool byte_offsets{};

        bool operator==(const Tables&) const noexcept = default;
    };

    /// Render targets of the draw: sampling one takes the complete path.
    struct Targets {
        u64 filter{}; ///< One bit per address hash
        u32 count{};
        std::array<GPUVAddr, 8> addresses;

        [[nodiscard]] bool Has(GPUVAddr address) const noexcept;
    };

    enum class Result {
        Done,
        Again, ///< Views resolved before may be gone
        Never,
    };

    [[nodiscard]] Result ResolveOnce(std::span<const SampledTextureSlot> slots,
                                     const Tegra::Engines::Maxwell3D& maxwell3d,
                                     const Tegra::MemoryManager& gpu_memory,
                                     const std::array<const u32*, 5>& program_values,
                                     const Targets& targets, Texture* out);

    [[nodiscard]] Result Visit(u64 key, const Tegra::MemoryManager& gpu_memory,
                               const Targets& targets, Texture& out);

    void SelectTables(const Tables& next);

    TextureCache& texture_cache;
    std::array<Texture, MAX_TEXTURES> draw_textures;
    std::vector<Entry> entries;
    u64 last_map_serial{};
    size_t last_memory_id{~size_t{0}};
    Tables tables{};
    u64 tables_key{}; ///< Their part of the keys
    std::vector<Tables> known_tables;
    u32 victim{};
};

} // namespace Vulkan
