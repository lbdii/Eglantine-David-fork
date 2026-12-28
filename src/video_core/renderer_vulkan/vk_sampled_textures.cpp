// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "common/logging.h"
#include "core/memory.h"
#include "video_core/nx2_frame_signature.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_vulkan/vk_sampled_textures.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/texture_cache/texture_cache_base.h"
#include "video_core/textures/texture.h"

#ifdef __AVX2__
#include <immintrin.h>
#endif

namespace Vulkan {
namespace {

constexpr u64 TABLES_SHIFT = 40;
constexpr size_t MAX_TABLES = 64;

/// The third word of a VkDescriptorImageInfo.
constexpr u64 IMAGE_LAYOUT_WORD = VK_IMAGE_LAYOUT_GENERAL;
static_assert(sizeof(VkDescriptorImageInfo) == 24 && offsetof(VkDescriptorImageInfo, sampler) == 0 &&
              offsetof(VkDescriptorImageInfo, imageView) == 8 &&
              offsetof(VkDescriptorImageInfo, imageLayout) == 16);

/// Stands for a header or sampler past the end of its table.
alignas(32) constexpr std::array<u8, 32> NO_DESCRIPTOR{};

enum class Mode { Off, On, Verify };

Mode CurrentMode() {
    static const Mode mode = [] {
        const char* const value = std::getenv("EDEN_NX2_SAMPLED_TEXTURES");
        if (value != nullptr && std::string_view{value} == "verify") {
            return Mode::Verify;
        }
        return value != nullptr && value[0] == '0' ? Mode::Off : Mode::On;
    }();
    return mode;
}

/// Whether both descriptors still hold the bytes kept.
[[gnu::always_inline]] inline bool SameDescriptors(const u8* tic, const u8* tic_source,
                                                   const u8* tsc, const u8* tsc_source) {
#ifdef __AVX2__
    const __m256i a = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(tic)),
                                       _mm256_loadu_si256(reinterpret_cast<const __m256i*>(tic_source)));
    const __m256i b = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(tsc)),
                                       _mm256_loadu_si256(reinterpret_cast<const __m256i*>(tsc_source)));
    const __m256i either = _mm256_or_si256(a, b);
    return _mm256_testz_si256(either, either) != 0;
#else
    return std::memcmp(tic, tic_source, 32) == 0 && std::memcmp(tsc, tsc_source, 32) == 0;
#endif
}

[[nodiscard]] constexpr u64 AddressBit(GPUVAddr address) {
    return u64{1} << (((address >> 12) * 0x9e3779b97f4a7c15ULL) >> 58);
}

[[nodiscard]] constexpr size_t SetIndex(u64 key, size_t bits) {
    return static_cast<size_t>((key * 0x9e3779b97f4a7c15ULL) >> (64 - bits));
}

} // Anonymous namespace

bool SampledTextureCache::Enabled() {
    return CurrentMode() != Mode::Off;
}

SampledTextureCache::SampledTextureCache(TextureCache& texture_cache_)
    : texture_cache{texture_cache_}, entries(size_t{2} << SET_BITS) {}

bool SampledTextureCache::Targets::Has(GPUVAddr address) const noexcept {
    return address != 0 && (filter & AddressBit(address)) != 0 &&
           std::find(addresses.begin(), addresses.begin() + count, address) !=
               addresses.begin() + count;
}

void SampledTextureCache::SelectTables(const Tables& next) {
    tables = next;
    auto it = std::ranges::find(known_tables, next);
    if (it == known_tables.end()) {
        if (known_tables.size() == MAX_TABLES) {
            // Every key stops meaning what it did.
            for (Entry& entry : entries) {
                entry.key = 0;
            }
            known_tables.clear();
        }
        known_tables.push_back(next);
        it = std::prev(known_tables.end());
    }
    tables_key = KEY_VALID | (static_cast<u64>(it - known_tables.begin()) << TABLES_SHIFT);
}

bool SampledTextureCache::Resolve(std::span<const SampledTextureSlot> slots,
                                  const Tegra::Engines::Maxwell3D& maxwell3d,
                                  const Tegra::MemoryManager& gpu_memory,
                                  const std::array<const u32*, 5>& program_values, Texture* out) {
    const u64 map_serial = gpu_memory.GetMapSerial();
    const size_t memory_id = gpu_memory.GetID();
    if (map_serial != last_map_serial || memory_id != last_memory_id) [[unlikely]] {
        // The entries point into guest memory as it was mapped.
        last_map_serial = map_serial;
        last_memory_id = memory_id;
        texture_cache.ForgetSampledViews();
    }
    const auto& regs = maxwell3d.regs;
    const Tables next{
        .tables = texture_cache.GraphicsTables(),
        .via_header = regs.sampler_binding ==
                      Tegra::Engines::Maxwell3D::Regs::SamplerBinding::ViaHeaderBinding,
        .byte_offsets = Tegra::Texture::UsesHeaderByteOffsetHandles(gpu_memory.UsesNativeTiling()),
    };
    if (next != tables || tables_key == 0) [[unlikely]] {
        SelectTables(next);
    }
    // As TextureCache::ReplaceAttachmentFeedbackViews.
    Targets targets;
    u32 control;
    std::memcpy(&control, &regs.rt_control, sizeof(control));
    const u32 num_targets = (std::min)(control & 0xf, 8U);
    control >>= 4;
    for (u32 i = 0; i < num_targets; ++i, control >>= 3) {
        const auto& target = regs.rt[control & 7];
        if (target.format != Tegra::RenderTargetFormat::NONE) {
            const GPUVAddr address = target.Address();
            targets.addresses[targets.count++] = address;
            targets.filter |= AddressBit(address);
        }
    }
    for (u32 attempt = 0; attempt < 4; ++attempt) {
        const u64 lost_views = texture_cache.LostViews();
        const Result result =
            ResolveOnce(slots, maxwell3d, gpu_memory, program_values, targets, out);
        if (result == Result::Never) {
            return false;
        }
        if (result == Result::Done && texture_cache.LostViews() == lost_views) {
            return true;
        }
    }
    return false;
}

SampledTextureCache::Result SampledTextureCache::ResolveOnce(
    std::span<const SampledTextureSlot> slots, const Tegra::Engines::Maxwell3D& maxwell3d,
    const Tegra::MemoryManager& gpu_memory, const std::array<const u32*, 5>& program_values,
    const Targets& targets, Texture* out) {
    const u32* const marks = texture_cache.SampledMarks();
    GPUVAddr page = ~GPUVAddr{0};
    const u8* page_pointer = nullptr;
    const auto read_word = [&](GPUVAddr address, u32& word) {
        const GPUVAddr offset = address & Core::Memory::YUZU_PAGEMASK;
        if (address - offset != page) [[unlikely]] {
            page = address - offset;
            page_pointer = gpu_memory.GetPointer(page);
        }
        if (page_pointer == nullptr || offset + sizeof(u32) > Core::Memory::YUZU_PAGESIZE)
            [[unlikely]] {
            return false;
        }
        std::memcpy(&word, page_pointer + offset, sizeof(word));
        return true;
    };
    const bool verify = CurrentMode() == Mode::Verify;
    std::vector<VideoCommon::Nx2FrameSignature::WatchedTexture> watched;
    for (const SampledTextureSlot& slot : slots) {
        u32 handle;
        if (slot.source == SampledTextureSlot::Source::Program) {
            handle = program_values[slot.stage][slot.second];
        } else {
            const auto& buffers = maxwell3d.state.shader_stages[slot.stage].const_buffers;
            if (!read_word(buffers[slot.cbuf].address + slot.offset, handle)) [[unlikely]] {
                return Result::Never;
            }
            if (slot.source == SampledTextureSlot::Source::TwoWords) {
                u32 other;
                if (!read_word(buffers[slot.second_cbuf].address + slot.second, other))
                    [[unlikely]] {
                    return Result::Never;
                }
                handle = (handle << slot.shift) | (other << slot.second_shift);
            }
        }
        const u64 key = tables_key | (u64{slot.type} << 32) | handle;
        if (VideoCommon::Nx2FrameSignature::Enabled()) [[unlikely]] {
            VideoCommon::Nx2FrameSignature::Handle(handle);
            if (VideoCommon::Nx2FrameSignature::Watched()) {
                const u32 tic = Tegra::Texture::TexturePair(handle, tables.via_header).first;
                const auto header = maxwell3d.GetTICEntry(tic);
                auto& noted = watched.emplace_back(handle, slot.stage * 100 + slot.cbuf,
                                                   static_cast<u32>(slot.offset));
                std::memcpy(noted.header.data(), &header, sizeof(noted.header));
            }
        }
        const Entry* entry = &entries[SetIndex(key, SET_BITS) * 2];
        if (entry->key != key) {
            ++entry;
        }
        if (entry->key == key && marks[entry->mark_index] == entry->mark &&
            SameDescriptors(entry->tic.data(), entry->tic_source, entry->tsc.data(),
                            entry->tsc_source)) [[likely]] {
            if ((targets.filter & AddressBit(entry->image_addr)) != 0 &&
                targets.Has(entry->image_addr)) [[unlikely]] {
                return Result::Never;
            }
            out->descriptor = {entry->sampler, entry->image_view, IMAGE_LAYOUT_WORD};
            out->view_index = entry->view_index;
            if (verify) [[unlikely]] {
                Texture expected;
                const u64 lost_views = texture_cache.LostViews();
                const Result result = Visit(key, gpu_memory, targets, expected);
                static u32 logged = 0;
                if ((result != Result::Done || lost_views != texture_cache.LostViews() ||
                     expected.view_index != out->view_index ||
                     expected.descriptor != out->descriptor) &&
                    logged < 64) {
                    ++logged;
                    LOG_ERROR(Render_Vulkan,
                              "Sampled textures: handle {:#x} type {:#x} kept view {}, now {} "
                              "(result {}, sampler {}, view {})",
                              handle, slot.type, out->view_index, expected.view_index,
                              static_cast<u32>(result),
                              expected.descriptor[0] == out->descriptor[0],
                              expected.descriptor[1] == out->descriptor[1]);
                }
            }
        } else if (const Result result = Visit(key, gpu_memory, targets, *out);
                   result != Result::Done) [[unlikely]] {
            return result;
        }
        ++out;
    }
    if (!watched.empty()) [[unlikely]] {
        VideoCommon::Nx2FrameSignature::NoteTextures(
            watched, Core::g_nx2_present_count.load(std::memory_order_relaxed));
    }
    return Result::Done;
}

SampledTextureCache::Result SampledTextureCache::Visit(u64 key,
                                                       const Tegra::MemoryManager& gpu_memory,
                                                       const Targets& targets, Texture& out) {
    const u32 handle = static_cast<u32>(key);
    const u8 type_byte = static_cast<u8>(key >> 32);
    const auto type = static_cast<Shader::TextureType>(type_byte & 0x7f);
    const bool is_depth = (type_byte & 0x80) != 0;
    const auto [tic, tsc] = Tegra::Texture::TexturePair(handle, tables.via_header);
    const u32 tic_index =
        Tegra::Texture::TextureHeaderIndex(tic, tables.tables.tic_limit, tables.byte_offsets);

    Entry made;
    made.key = key;
    made.tic_source = tic_index <= tables.tables.tic_limit
                          ? gpu_memory.GetPointer(tables.tables.tic_addr + u64{tic_index} * 32)
                          : NO_DESCRIPTOR.data();
    made.tsc_source = tsc <= tables.tables.tsc_limit
                          ? gpu_memory.GetPointer(tables.tables.tsc_addr + u64{tsc} * 32)
                          : NO_DESCRIPTOR.data();
    const bool readable = made.tic_source != nullptr && made.tsc_source != nullptr;
    if (readable) {
        // Before the texture cache reads them: a write in between is seen at the next use.
        std::memcpy(made.tic.data(), made.tic_source, made.tic.size());
        std::memcpy(made.tsc.data(), made.tsc_source, made.tsc.size());
    }

    const auto sampled = texture_cache.VisitSampledView(tic);
    if (!texture_cache.IsImageViewAlive(sampled.id)) {
        return Result::Again;
    }
    if (targets.Has(sampled.image_addr)) {
        return Result::Never;
    }
    ImageView& image_view = texture_cache.GetImageView(sampled.id);
    if (image_view.type == VideoCommon::ImageViewType::Rect) {
        return Result::Never;
    }
    VkImageView handle_view = image_view.Handle(type);
    if (handle_view == VK_NULL_HANDLE) {
        handle_view = texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID).Handle(type);
    }
    const VideoCommon::SamplerId sampler_id = texture_cache.GetSamplerId(tsc, false);
    const VkSampler sampler = texture_cache.GetSampler(sampler_id).HandleFor(image_view, is_depth);
    out.descriptor = {reinterpret_cast<u64>(sampler), reinterpret_cast<u64>(handle_view),
                      IMAGE_LAYOUT_WORD};
    out.view_index = sampled.id.index;

    if (!readable || sampled.mark == 0) {
        return Result::Done;
    }
    made.mark_index = sampled.mark_index;
    made.mark = sampled.mark;
    made.sampler = out.descriptor[0];
    made.image_view = out.descriptor[1];
    made.image_addr = sampled.image_addr;
    made.view_index = sampled.id.index;
    const u32* const marks = texture_cache.SampledMarks();
    Entry* const set = &entries[SetIndex(key, SET_BITS) * 2];
    const auto stale = [&](const Entry& entry) {
        return entry.key == 0 || marks[entry.mark_index] != entry.mark;
    };
    // Its own entry, else one that is of no use any more, else each in turn.
    const u32 way = set[0].key == key   ? 0
                    : set[1].key == key ? 1
                    : stale(set[0])     ? 0
                    : stale(set[1])     ? 1
                                        : (++victim & 1);
    set[way] = made;
    return Result::Done;
}

} // namespace Vulkan
