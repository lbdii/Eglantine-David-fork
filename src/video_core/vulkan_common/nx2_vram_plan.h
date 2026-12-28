// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdlib>
#include <string_view>

#include "common/common_types.h"
#include "common/logging.h"

// v391: how much video memory is set aside for the run, by the size of the card.
//
// These reserves keep the driver from being asked for memory in the middle of a frame (20-240 ms
// each time on a card nearly full). They were one size for every card: 5.5 GB of blocks for the
// 0.5 GB Ocarina of Time uses on its title screen, more than a 6 GB laptop card has.
// EDEN_NX2_VRAM_PLAN=small|medium|large overrides the choice, and each value has its own switch.
namespace Vulkan::VramPlan {

struct Plan {
    // v400: textures' blocks of half the size, and smaller reserves for the large cards too: the
    // small plan ran as fast, with the same frames as an area loads, for 1 GB less.
    size_t transient_mib = 640;  ///< Render targets' blocks (EDEN_NX2_VRAM_TRANSIENT_MIB)
    size_t reserve_mib = 1536;   ///< Textures' blocks (EDEN_NX2_VRAM_RESERVE_MIB)
    size_t stash = 2;            ///< Spare blocks per kind (EDEN_NX2_VRAM_STASH)
    size_t recycle_mib = 384;    ///< Released images kept for reuse (EDEN_NX2_IMAGE_RECYCLE_MIB)
    size_t staging_mib = 256;    ///< Transfer buffers kept per kind (EDEN_NX2_STAGING_KEEP_MIB)
    size_t buffer_blocks = 3;    ///< Blocks kept for buffers and for uploads
    size_t parked_mib = 512;     ///< Render targets kept for the next frames (EDEN_NX2_PARK_MIB)
    size_t image_block_mib = 32; ///< Block size of the textures' pool
    size_t target_block_mib = 128; ///< And of the render targets' one (images up to half of it)
    /// v508: buffers' block size, and the largest buffer placed in one. On a card with room to
    /// spare, buffers up to a whole block: 38 of them asked the driver for their own memory as an
    /// area of Ocarina of Time started, 82 ms, while a spare block costs nothing.
    size_t buffer_block_mib = 128;
    size_t buffer_in_block_mib = 128;
    /// v510: upload buffers made ahead, of 16, 32, 64 and 128 MiB. In the PC's memory.
    std::array<u32, 4> staging_ahead{4, 2, 2, 1};
    size_t stash_big = 3; ///< Spare blocks of over 64 MiB
    const char* name = "large";
};

inline Plan& Get() {
    static Plan plan;
    return plan;
}

inline void Choose(u64 heap_bytes) {
    Plan plan;
    const u64 gib = u64{1} << 30;
    std::string_view forced;
    if (const char* value = std::getenv("EDEN_NX2_VRAM_PLAN")) {
        forced = value;
    }
    if (forced == "small" || (forced.empty() && heap_bytes < 7 * gib)) {
        plan = {.transient_mib = 384, .reserve_mib = 768, .stash = 1, .recycle_mib = 128,
                .staging_mib = 64, .buffer_blocks = 2, .parked_mib = 256,
                .target_block_mib = 64, .buffer_block_mib = 32, .buffer_in_block_mib = 8,
                .staging_ahead = {2, 1, 1, 0}, .stash_big = 1, .name = "small"};
    } else if (forced == "medium" || (forced.empty() && heap_bytes < 11 * gib)) {
        plan = {.transient_mib = 512, .reserve_mib = 1024, .stash = 1, .recycle_mib = 256,
                .staging_mib = 128, .buffer_blocks = 2, .parked_mib = 384,
                .buffer_block_mib = 32, .buffer_in_block_mib = 8,
                .staging_ahead = {2, 1, 1, 0}, .stash_big = 1, .name = "medium"};
    }
    const auto read = [](const char* name, size_t& target) {
        if (const char* value = std::getenv(name); value != nullptr) {
            target = static_cast<size_t>(std::strtoull(value, nullptr, 10));
        }
    };
    read("EDEN_NX2_VRAM_TRANSIENT_MIB", plan.transient_mib);
    read("EDEN_NX2_VRAM_RESERVE_MIB", plan.reserve_mib);
    read("EDEN_NX2_VRAM_STASH", plan.stash);
    read("EDEN_NX2_IMAGE_RECYCLE_MIB", plan.recycle_mib);
    read("EDEN_NX2_STAGING_KEEP_MIB", plan.staging_mib);
    read("EDEN_NX2_PARK_MIB", plan.parked_mib);
    read("EDEN_NX2_BUFFER_BLOCK_MIB", plan.buffer_block_mib);
    read("EDEN_NX2_BUFFER_IN_BLOCK_MIB", plan.buffer_in_block_mib);
    Get() = plan;
    LOG_INFO(Render_Vulkan,
             "Video memory plan: {} ({} MiB card): targets {} MiB, textures {} MiB, {} spare "
             "blocks a kind, {} MiB of images and {} MiB of transfers kept",
             plan.name, heap_bytes >> 20, plan.transient_mib, plan.reserve_mib, plan.stash,
             plan.recycle_mib, plan.staging_mib);
}

} // namespace Vulkan::VramPlan
