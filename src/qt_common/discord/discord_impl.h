// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/common_types.h"
#include "discord.h"

#include "qt_common/discord/ipc/discord_ipc.h"

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <string_view>

namespace Core {
class System;
}

namespace DiscordRPC {

class DiscordImpl : public DiscordInterface {
public:
    explicit DiscordImpl(Core::System& system_);
    ~DiscordImpl() override;

    void Pause() override;
    void Update() override;
    void SetAway(bool away) override;

private:
    static std::string GetGameString(const std::string& title);
    void Publish(); ///< With `mutex` held
    /// A better name and a cover, from the web: not on the thread that asks.
    void LookUp(u64 id, std::string title);

    Core::System& system;
    std::mutex mutex;
    u64 game_id{}; ///< 0: no game
    std::string game_title, game_version, cover;
    std::set<u64> looked_up;
    std::map<u64, std::pair<std::string, std::string>> found; ///< Name and cover
    s64 since{};
    bool away{};
    Ipc::Client ipc;
    std::vector<std::jthread> searches; ///< One a game, waited for at the end
};

} // namespace DiscordRPC
