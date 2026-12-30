// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdlib>
#include <vector>

#include <cstring>
#include <filesystem>
#include <fstream>

#include <fmt/format.h>

#include "common/cityhash.h"
#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/renderer_vulkan/vk_driver_build_report.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

namespace {
/// EDEN_NX2_SPIRV_SALT=<n> (tests): an unused constant in every module makes them new to the
/// driver's cache, to time compiles again without touching its files.
u32 SpirvSalt() {
    static const u32 salt = [] {
        const char* const value = std::getenv("EDEN_NX2_SPIRV_SALT");
        return value == nullptr ? 0U : static_cast<u32>(std::strtoul(value, nullptr, 10));
    }();
    return salt;
}

std::vector<u32> Salted(std::span<const u32> code, u32 salt) {
    constexpr u32 OpTypeInt = 21, OpConstant = 43, OpFunction = 54;
    std::vector<u32> result(code.begin(), code.end());
    u32 uint_type = 0;
    for (size_t at = 5; at < code.size();) {
        const u32 op = code[at] & 0xffff;
        const u32 count = code[at] >> 16;
        if (count == 0) {
            break;
        }
        if (op == OpTypeInt && code[at + 2] == 32 && uint_type == 0) {
            uint_type = code[at + 1];
        }
        if (op == OpFunction) {
            if (uint_type != 0) {
                const std::array<u32, 4> constant{(4U << 16) | OpConstant, uint_type, code[3],
                                                  0x53A17000U + salt};
                result.insert(result.begin() + static_cast<std::ptrdiff_t>(at), constant.begin(),
                              constant.end());
                ++result[3];
            }
            break;
        }
        at += count;
    }
    return result;
}
/// EDEN_NX2_SPIRV_REPLACE=<folder> (tests): modules named <hash>.spv there are used in place of
/// ours, and ours are written as <hash>.ours.spv when a file <hash>.want exists.
bool Replaced(std::span<const u32> code, std::vector<u32>& other) {
    static const char* const folder = std::getenv("EDEN_NX2_SPIRV_REPLACE");
    if (folder == nullptr) [[likely]] {
        return false;
    }
    const u64 hash = Common::CityHash64(reinterpret_cast<const char*>(code.data()),
                                        code.size_bytes());
    const auto name = [&](const char* end) {
        return std::filesystem::path{folder} / fmt::format("{:016x}{}", hash, end);
    };
    std::error_code ec;
    if (std::filesystem::exists(name(".want"), ec)) {
        std::ofstream{name(".ours.spv"), std::ios::binary}.write(
            reinterpret_cast<const char*>(code.data()),
            static_cast<std::streamsize>(code.size_bytes()));
    }
    std::ifstream file{name(".spv"), std::ios::binary | std::ios::ate};
    if (!file) {
        return false;
    }
    other.resize(static_cast<size_t>(file.tellg()) / sizeof(u32));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(other.data()),
              static_cast<std::streamsize>(other.size() * sizeof(u32)));
    LOG_INFO(Render_Vulkan, "nx2: module {:016x} replaced", hash);
    return true;
}
} // Anonymous namespace

VkResult BuildShader(const Device& device, std::span<const u32> code, vk::ShaderModule& module) {
    std::vector<u32> salted;
    const u32 probe_salt = DriverBuildReport::CurrentProbe().salt;
    if (const u32 salt = probe_salt != 0 ? probe_salt : SpirvSalt(); salt != 0) {
        salted = Salted(code, salt);
        code = salted;
    } else if (Replaced(code, salted)) [[unlikely]] {
        code = salted;
    }
    return device.GetLogical().CreateShaderModule({
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .codeSize = code.size_bytes(),
        .pCode = code.data(),
    }, module);
}

vk::ShaderModule BuildShader(const Device& device, std::span<const u32> code) {
    vk::ShaderModule module;
    vk::Check(BuildShader(device, code, module));
    return module;
}

} // namespace Vulkan
