// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Pipeline binaries kept by the emulator (VK_KHR_pipeline_binary), per title, in the shader cache
// folder ("vulkan_binaries.mythos.bin"): a pipeline built once is created from its saved binary at
// the next boot instead of being compiled again. The driver's own shader cache is bounded (AMD's
// stopped growing at 448 MiB while Ocarina of Time recompiled ~2,500 pipelines at every boot).
// EDEN_NX2_PIPELINE_BINARY=0 turns it off.

#include <filesystem>
#include <memory>

#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;

class PipelineBinaryStore {
public:
    /// Opens (or starts) the store at `path` for `device`; null when the device or the switch
    /// does not allow it.
    static std::unique_ptr<PipelineBinaryStore> Open(const Device& device,
                                                     const std::filesystem::path& path);
    ~PipelineBinaryStore();

    /// Creates the pipeline from a saved binary, or compiles it and saves its binary.
    vk::Pipeline CreateGraphics(const VkGraphicsPipelineCreateInfo& ci, VkPipelineCache cache);
    vk::Pipeline CreateCompute(const VkComputePipelineCreateInfo& ci, VkPipelineCache cache);

    /// A library part (VK_EXT_graphics_pipeline_library) from its saved binary, or compiled and
    /// saved. With `saved_only`, null when it isn't saved. `key`, when given, gets a hash of the
    /// driver's key.
    vk::Pipeline CreateLibrary(const VkGraphicsPipelineCreateInfo& ci, bool saved_only,
                               u64* key = nullptr);
    /// Compiles and saves a library part unless it is saved already. False when the driver has no
    /// key for it or gives no binary.
    bool SaveLibrary(const VkGraphicsPipelineCreateInfo& ci, u64* key = nullptr);
    /// Whether the whole pipeline is saved.
    [[nodiscard]] bool Has(const VkGraphicsPipelineCreateInfo& ci);

    /// The store of the running title whatever the thread (Current is null for the precache).
    static PipelineBinaryStore* Instance();
    /// The store of the running title (set by the pipeline cache), or null.
    static PipelineBinaryStore* Current();
    static void SetCurrent(PipelineBinaryStore* store);

    struct Impl;

private:
    explicit PipelineBinaryStore(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
