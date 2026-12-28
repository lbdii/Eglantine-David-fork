// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <chrono>
#include <optional>
#include <string>
#include <tuple>

#include <boost/algorithm/string/replace.hpp>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/httplib.h"
#include "common/string_util.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/loader/loader.h"

#include "discord_impl.h"
#include "yuzu/home/fork_version.h"

#include "common/net/ca_store.h"

namespace DiscordRPC {

namespace {

// The application registered for Eglantine's presence; it supplies the name
// and the assets Discord resolves for external image URLs.
constexpr char APPLICATION_ID[] = "1566479696022081606";

// Community-maintained names and covers, keyed by title ID: <TITLEID>.txt and <TITLEID>.png
constexpr char COVERS_HOST[] = "raw.githubusercontent.com";
constexpr char COVERS_PATH[] = "/mushymeow/eglantine-covers/main/";

// Fallback covers used by the game compatibility page, keyed by title name.
constexpr char BOXART_HOST[] = "raw.githubusercontent.com";
constexpr char BOXART_PATH[] = "/eden-emulator/boxart/refs/heads/master/img/";

constexpr char DEFAULT_DISCORD_IMAGE[] =
    "https://raw.githubusercontent.com/Djihads80/Eglantine/refs/heads/nx2/dist/Eglantine.png";

/// The name of this fork, with the version of this very build: nothing to change from one to the next.
std::string OwnName() {
    return fmt::format("{} {}", ForkName, ForkVersion);
}

s64 Now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::optional<std::string> FetchFromCovers(const std::string& file_name, bool want_body) {
    httplib::SSLClient client(COVERS_HOST);
    client.set_connection_timeout(3);
    client.set_read_timeout(3);
    client.set_follow_location(true);

    Common::Net::ConfigureCaStore(client);

    const std::string path = std::string{COVERS_PATH} + file_name;
    const auto res = want_body ? client.Get(path) : client.Head(path);
    if (!res || res->status != 200) {
        return std::nullopt;
    }
    return res->body;
}

bool RemoteImageExists(const std::string& host, const std::string& path) {
    httplib::SSLClient client(host);
    client.set_connection_timeout(3);
    client.set_read_timeout(3);
    client.set_follow_location(true);

    Common::Net::ConfigureCaStore(client);

    const auto res = client.Head(path);
    return res && res->status == 200;
}

} // namespace

DiscordImpl::DiscordImpl(Core::System& system_)
    : system{system_}, since{Now()}, ipc{APPLICATION_ID} {}

DiscordImpl::~DiscordImpl() = default;

void DiscordImpl::Pause() {
    std::scoped_lock lock{mutex};
    game_id = 0;
    away = false;
    since = Now();
    ipc.ClearActivity();
}

void DiscordImpl::SetAway(bool away_) {
    std::scoped_lock lock{mutex};
    if (away != away_) {
        away = away_;
        Publish();
    }
}

std::string DiscordImpl::GetGameString(const std::string& title) {
    // Convert to lowercase
    std::string icon_name = Common::ToLower(title);

    // Replace spaces with dashes
    std::replace(icon_name.begin(), icon_name.end(), ' ', '-');
    boost::replace_all(icon_name, "é", "e");

    // Remove non-alphanumeric characters but keep dashes
    std::erase_if(icon_name, [](char c) { return !std::isalnum(c) && c != '-'; });

    // Remove dashes from the start and end of the string
    icon_name.erase(icon_name.begin(), std::find_if(icon_name.begin(), icon_name.end(),
                                                    [](int ch) { return ch != '-'; }));
    icon_name.erase(
        std::find_if(icon_name.rbegin(), icon_name.rend(), [](int ch) { return ch != '-'; }).base(),
        icon_name.end());

    // Remove double dashes
    icon_name.erase(std::unique(icon_name.begin(), icon_name.end(),
                                [](char a, char b) { return a == '-' && b == '-'; }),
                    icon_name.end());

    return icon_name;
}

void DiscordImpl::Publish() {
    Ipc::Activity activity;
    activity.name = OwnName();
    activity.start_timestamp = since;
    activity.small_text = OwnName();
    if (game_id == 0) {
        activity.details = "Choisit un jeu";
        activity.large_image = DEFAULT_DISCORD_IMAGE;
        activity.large_text = OwnName();
        activity.status_display_type = Ipc::StatusDisplayType::Name;
        ipc.SetActivity(activity);
        return;
    }
    // In the list of friends: the game. On the card: this emulator, the game, and how it is going.
    activity.details = game_title;
    activity.state = away ? "En pause" : "En jeu";
    if (!game_version.empty()) {
        activity.state += fmt::format(" · version {}", game_version);
    }
    activity.large_image = cover.empty() ? DEFAULT_DISCORD_IMAGE : cover;
    activity.large_text = game_title;
    activity.small_image = cover.empty() ? "" : DEFAULT_DISCORD_IMAGE;
    activity.status_display_type = Ipc::StatusDisplayType::Details;
    ipc.SetActivity(activity);
}

void DiscordImpl::LookUp(u64 id, std::string title) {
    if (!looked_up.insert(id).second) {
        return;
    }
    searches.emplace_back([this, id, title] {
        const auto title_id = fmt::format("{:016X}", id);
        std::string name = title, image;
        if (const auto known = FetchFromCovers(title_id + ".txt", true)) {
            if (auto stripped = Common::StripSpaces(*known); !stripped.empty()) {
                name = std::move(stripped);
            }
        }
        if (FetchFromCovers(title_id + ".png", false)) {
            image = fmt::format("https://{}{}{}.png", COVERS_HOST, COVERS_PATH, title_id);
        } else {
            // The boxart used by the game compatibility page
            const std::string path = fmt::format("{}{}.png", BOXART_PATH, GetGameString(name));
            if (RemoteImageExists(BOXART_HOST, path)) {
                image = fmt::format("https://{}{}", BOXART_HOST, path);
            }
        }
        std::scoped_lock lock{mutex};
        found[id] = {name, image};
        if (game_id == id) {
            game_title = name;
            cover = image;
            Publish();
        }
    });
}

void DiscordImpl::Update() {
    if (!system.IsPoweredOn()) {
        std::scoped_lock lock{mutex};
        since = game_id != 0 ? Now() : since;
        game_id = 0;
        away = false;
        Publish();
        return;
    }
    const u64 id = system.GetApplicationProcessProgramID();
    {
        std::scoped_lock lock{mutex};
        if (id == game_id && id != 0) { // Going on after a pause: the time goes on too
            Publish();
            return;
        }
    }
    std::string title, version;
    system.GetAppLoader().ReadTitle(title);
    // The version of the update in use
    const FileSys::PatchManager pm(id, system.GetFileSystemController(), system.GetContentProvider());
    if (const auto metadata = pm.GetControlMetadata(); metadata.first != nullptr) {
        version = metadata.first->GetVersionString();
    }
    if (version.empty()) {
        system.GetAppLoader().ReadDisplayVersion(version);
    }
    std::scoped_lock lock{mutex};
    game_id = id;
    game_title = title.empty() ? fmt::format("{:016X}", id) : title;
    game_version = version;
    cover.clear();
    away = false;
    since = Now();
    if (const auto it = found.find(id); it != found.end()) {
        std::tie(game_title, cover) = it->second;
    }
    Publish();
    LookUp(id, title);
}
} // namespace DiscordRPC
