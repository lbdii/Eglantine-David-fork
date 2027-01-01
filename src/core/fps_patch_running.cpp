// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <fmt/format.h>

#include "common/frame_rate_modes.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/fps_patch_running.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"

namespace Core::FpsPatch {
namespace {
namespace Modes = Common::FrameRateModes;

struct Running {
    std::mutex mutex;
    std::vector<Rule> rules;
    u64 base{}, text_end{};
    bool is_64bit{true};
    u64 loading{};
};
Running& Now() {
    static Running running;
    return running;
}
} // Anonymous namespace

std::filesystem::path Folder(u64 title_id) {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) / "frame_rates" /
           fmt::format("{:016X}", title_id);
}

void Loading(u64 title_id) {
    Modes::patched = false;
    Modes::patch_waits = false;
    Modes::held = 0;
    Now().loading = title_id;
}

std::optional<std::string> Find(std::span<const u8> build_id) {
    const u64 title_id = Now().loading;
    if (title_id == 0 || Settings::values.nx2_frame_rate.GetValue() == Modes::Game || build_id.size() < 8) {
        return std::nullopt;
    }
    std::string name;
    for (size_t i = 0; i < 8; ++i) {
        name += fmt::format("{:02X}", build_id[i]);
    }
    const auto folder = Folder(title_id);
    std::ifstream file(folder / (name + ".yaml"), std::ios::binary);
    if (!file) {
        std::error_code ec;
        if (std::filesystem::exists(folder, ec)) {
            LOG_WARNING(Loader, "Frame rate: no patch for this version of the game ({})", name);
        }
        return std::nullopt;
    }
    std::stringstream text;
    text << file.rdbuf();
    return std::move(text).str();
}

void Start(const std::string& text, std::span<u8> program, const Room& room, u64 text_end, u64 base,
           bool is_64bit) {
    std::string error;
    auto patch = Compile(text, room, error);
    if (!patch) {
        LOG_WARNING(Loader, "Frame rate: the patch of this game can't be used: {}", error);
        return;
    }
    for (const Write& write : patch->writes) {
        if (write.offset > program.size() || write.bytes.size() > program.size() - write.offset) {
            LOG_WARNING(Loader, "Frame rate: the patch writes outside the program ({:#x})",
                        write.offset);
            return;
        }
    }
    for (const Write& write : patch->writes) {
        std::memcpy(program.data() + write.offset, write.bytes.data(), write.bytes.size());
    }
    auto& now = Now();
    std::scoped_lock lock{now.mutex};
    LOG_INFO(Loader, "Frame rate: patch made for this version in use, {} writes, {} rules",
             patch->writes.size(), patch->rules.size());
    now.rules = std::move(patch->rules);
    now.base = base;
    now.text_end = text_end;
    now.is_64bit = is_64bit;
    Modes::patched = true;
}

void OnFrame(System& system) {
    if (!Modes::patched.load(std::memory_order_relaxed)) {
        return;
    }
    auto* const process = system.ApplicationProcess();
    if (process == nullptr) {
        return;
    }
    auto& now = Now();
    std::scoped_lock lock{now.mutex};
    auto& memory = system.ApplicationMemory();
    const Memory guest{
        .valid = [&memory](u64 address,
                           size_t size) { return memory.IsValidVirtualAddressRange(address, size); },
        .read = [&memory](u64 address, void* data,
                          size_t size) { memory.ReadBlock(address, data, size); },
        .write =
            [&](u64 address, const void* data, size_t size) {
                memory.WriteBlock(address, data, size);
                if (address >= now.base && address < now.base + now.text_end) {
                    Core::InvalidateInstructionCacheRange(process, address, size);
                }
            },
        .bases = {now.base, GetInteger(process->GetPageTable().GetHeapRegionStart()),
                  GetInteger(process->GetPageTable().GetAliasRegionStart()), now.base},
        .pointer_size = now.is_64bit ? size_t{8} : size_t{4},
    };
    u32 target = Settings::values.nx2_frame_rate.GetValue();
    target = target == Modes::Game ? static_cast<u32>(Modes::Thirty) : target;
    const u32 held = Apply(now.rules, guest, target, Modes::Paced(target, {60, 1}).refresh);
    if (Modes::held.exchange(held) != held) {
        LOG_INFO(Loader, "Frame rate: held to {} by the game's patch", held);
    }
}

} // namespace Core::FpsPatch
