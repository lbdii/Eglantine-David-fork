// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan.h"

// v293: device memory blocks asked for ahead of need, by a thread of their own.
//
// The allocator (VMA) takes 64 and 128 MiB blocks from the driver as textures come and go. Each took
// 3 ms of the GPU back thread, and 61-238 ms with the card nearly full (Ocarina of Time, 13.4 GB in
// use), a freeze. VMA's vkAllocateMemory goes through here: a block of a size and type seen before
// comes from a small stock at once, blocks given back go to the stock, and the thread asks the driver
// for new ones and returns the surplus. EDEN_NX2_VRAM_STASH=<64 MiB blocks kept ready> (4, 0 off).
namespace Vulkan::VramStash {

/// Bytes left in the main device-local heap before its budget (negative past it).
using Room = std::function<s64()>;

bool Enabled();
/// Bytes of the blocks kept ready.
u64 ReadyBytes();
void Start(VkDevice device, PFN_vkAllocateMemory allocate, PFN_vkFreeMemory free, Room room,
           u32 device_types);
/// Frees everything it holds; the device's allocator is gone by then.
void Stop(VkDevice device);

/// A block from the stock, or null (the caller asks the driver and calls NoteAllocated).
VkDeviceMemory Take(VkDevice device, const VkMemoryAllocateInfo& info);
void NoteAllocated(VkDevice device, const VkMemoryAllocateInfo& info, VkDeviceMemory memory);
/// True when it took the memory over.
bool Give(VkDevice device, VkDeviceMemory memory);

} // namespace Vulkan::VramStash
