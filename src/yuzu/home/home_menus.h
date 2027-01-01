// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <set>
#include <vector>
#include <QObject>
#include <QString>
#include <QTimer>

#include "common/common_types.h"
#include "common/param_package.h"
#include "common/uuid.h"
#include "core/file_sys/registered_cache.h"
#include "yuzu/home/home_view.h"
#include "yuzu/home/hub.h"

class Online;
class PadNotice;
class Share;
class PlayerControlPreview;
class QtConfig;
namespace Core {
class System;
}
namespace InputCommon {
class InputSubsystem;
}
namespace Settings {
class BasicSetting;
}

/// The pages of the console home: a game's options, and all the settings a player needs, worked
/// with a controller. What belongs to the window (dialogs left, starting, stopping) is asked of it
/// through Hooks.
class HomeMenus : public QObject {
    Q_OBJECT

public:
    struct Addon { ///< An update, a mod, extra content
        std::string key;
        QString name, version;
        bool on{};
        bool update{}; ///< Only one of them at a time
    };
    struct Hooks {
        std::function<void(const QString& path, u64 id)> play, prepare, saves, all_game_settings;
        std::function<void(const QString& path, u64 id)> forget_shaders;
        std::function<void(const HomeView::Game& game)> screenshots;
        std::function<void()> stop_game;
        std::function<void()> prepare_all; ///< The shaders of all the games
        std::function<u64()> running; ///< The game that waits, 0 for none
        std::function<std::vector<Addon>(const QString& path, u64 id)> addons;
        std::function<void(u64 id, std::vector<std::string> disabled)> set_disabled_addons;
        std::function<void(u64 id)> icon_changed;
        std::function<void(u64 id, const QString& title)> find_icon;
        std::function<void()> games_changed; ///< The folders, or what is in them
        std::function<void()> contents_changed; ///< The folders of updates and extra contents
        std::function<FileSys::ExternalContentSummary()> contents;
        std::function<void()> save;          ///< Applies the settings and writes them
        std::function<void()> store_for_game; ///< The running game's own settings
        std::function<void()> toggle_docked;
        std::function<bool()> fsr_on;
        std::function<void(bool)> set_fsr;
        std::function<bool()> fsr_own; ///< In place of a DLSS of the game, not over its picture
        std::function<bool(u64 id, u32 mode)> offers_rate, rate_has_addon;
        /// The patch that keeps the game's speed at other rates.
        enum class RatePatch { Unknown, Looking, None, There, Failed, InUse, OtherVersion };
        std::function<RatePatch(u64 id)> rate_patch;
        std::function<void(u64 id, u32 mode)> rate_chosen;
        std::function<bool()> fullscreen;
        std::function<void(bool)> set_fullscreen;
        std::function<bool()> care; ///< Remedies for a game that runs badly (game_care.h)
        std::function<void(bool)> set_care;
        std::function<bool()> overlay;
        std::function<void(bool)> set_overlay;
        std::function<void(bool)> set_discord;
        std::function<void(bool)> use_shortcuts;    ///< Off while one is being chosen
        std::function<void()> shortcuts_changed;
        std::function<void(const QString& file)> install;
        std::function<void(const QString& language)> set_language;
        std::function<void()> look_for_update;
        std::function<void()> firmware, keys, all_settings, about, logs, quit;
        std::function<bool()> old_keys; ///< Whether the firmware is newer than the keys.
    };

    HomeMenus(HomeView* view, Core::System& system, InputCommon::InputSubsystem* input,
              Hooks hooks, QObject* parent);
    ~HomeMenus() override;

    void OpenGame(const HomeView::Game& game);
    void OpenSettings();
    /// One file for whoever looks into a problem: the logs, the crashes, the computer, the
    /// settings; nothing that says who the player is.
    void MakeReport();
    void OpenControllers();
    /// Playing with others over the internet.
    void SetOnline(Online& online_, Share& share_, Hub& hub_) { ///< Before anything of it
        online = &online_;
        share = &share_;
        hub = &hub_;
    }
    void OpenOnline();
    /// Starts what FindPlayers was for, once in the room; forgets it when that failed.
    void FollowRoom(bool failed);
    /// In a game: says what to do instead where it looks for Nintendo's servers, or has no use for
    /// the open room.
    void NoticeOnline(bool nintendo_asked);
    [[nodiscard]] QString UserName() const;
    /// Short news at the top of the window, over a game as well.
    void Say(const QString& title, const QString& text);
    /// Finds the room and goes there, or says why not.
    void JoinTarget(const Hub::Target& target);
    /// A player from elsewhere holds that controller (from 0): it goes to nobody here.
    void HoldForGuest(int player, const QString& name, bool in);
    /// Somebody here holds this one with a controller that is plugged in. (Not with the keyboard:
    /// it is often a player left from another time, whose place a guest then missed.)
    [[nodiscard]] bool HoldsPad(int player) const;
    /// The name, the languages and the region, before anything else. `done` as it is left.
    void OpenWelcome(std::function<void()> done);
    /// Gives the controllers plugged in that nobody holds to the players, in order.
    void AssignControllers();
    /// Says which player holds each controller that came, and the first ones as the program opens.
    void NoticeControllers();
    void AddFolder();
    /// Waits for a file of these kinds, or a folder when there are none; empty when given up.
    QString BrowseNow(const QString& title, const QString& folder, const QStringList& kinds);

private:
    using Row = HomeView::Row;
    using Choices = std::vector<std::pair<u32, QString>>;

    /// `own`: for one game, with the value of the others as a first choice.
    Row Choice(Settings::BasicSetting& setting, QString title, QString detail, Choices choices,
               bool own = false);
    Row Switch(Settings::BasicSetting& setting, QString title, QString detail, bool own = false);
    Row Level(Settings::BasicSetting& setting, QString title, QString detail, int step,
              QString unit = {});
    /// The game is running and the setting only counts as one starts.
    bool Locked(const Settings::BasicSetting& setting) const;
    std::vector<Row> PictureRows(bool own);
    Row HomeLanguageRow();
    Row GameLanguageRow();
    Row RegionRow();
    std::vector<Common::ParamPackage> Pads() const; ///< Plugged in, a pair of Joy-Con once
    std::unique_ptr<PlayerControlPreview> pad_picture; ///< While the buttons are shown
    PadNotice* notice{};
    std::set<std::string> noticed_pads;
    bool noticed_once{};
    std::set<std::string> seen_pads; ///< Given once: a player taken off stays off
    std::set<int> given;             ///< Players that came with their controller
    Row FrameRateRow(bool own);
    u64 settings_title{}; ///< Whose own settings are shown

    std::vector<Row> OnlineRows();
    std::vector<Row> ShareRows();
    void JoinCode(const QString& code);
    std::vector<Row> HubRows(); ///< Public rooms and friends
    Row OtherCodeRow(const QString& code);
    void AskRoom();
    void ShareInstead();
    u64 told_game{}; ///< NoticeOnline said it for this one
    std::vector<Row> InviteRows(); ///< Friends to call, for a host
    void AskWho(std::function<void(bool open)> host);
    void OpenPublic();
    void OpenPhrases();
    void AskPutOut(const QString& name, std::function<void()> put_out);
    /// Somebody to play this game with: a public room if there is one, else one is opened.
    void FindPlayers(const HomeView::Game& game);
    void HostAndPlay(const HomeView::Game& game, bool open);
    std::optional<HomeView::Game> play_next; ///< Once in the room
    QTimer public_again;
    bool public_shown{};
    void OpenKnown(const QString& id);
    void AskKnown(const QString& id, const QString& name);
    [[nodiscard]] QString Doing(const Hub::Friend& who) const;
    Hub* hub{};
    void OpenFriend(const QString& code);
    void AskFriend(const QString& code);
    void AgainOnline(); ///< The page, from its first line
    Online* online{};
    Share* share{};
    std::set<int> guest_players;
    void OpenPicture();
    void OpenSound();
    void OpenConsole();
    void OpenFolders();
    void OpenContentFolders();
    void OpenContentsFound();
    void AddContentFolder(const QString& folder);
    void OpenFiles();
    void OpenAddons(const HomeView::Game& game);
    void OpenGameSettings(const HomeView::Game& game);
    void OpenImage(const HomeView::Game& game);
    void OpenUsers();

    /// Goes through the disks. `pick` gets a file ending in one of `kinds`, or, with none, a folder.
    void RenameUser(const Common::UUID& id, const QString& name);
    void ChooseUserPicture(const Common::UUID& id);
    void ImportUserPicture(const Common::UUID& id);
    void OpenFirmwarePictures(const Common::UUID& id);
    bool KeepUserPicture(const Common::UUID& id, const QImage& picture);
    static void DrawChosen(QPainter& p, const QRectF& area, const QPixmap& picture);
    void Browse(QString title, QString folder, QStringList kinds,
                std::function<void(const QString&)> pick, std::function<void()> closed = {});

    // Controllers
    void OpenPlayer(int player);
    void OpenButtons(int player);
    void OpenDevices(int player);
    bool undocked_by_type{}; ///< SetType chose the handheld mode (the controller "Handheld")
    void SetType(int player, int by);
    void OpenShortcuts();
    void OpenShortcut(const std::string& name, const QString& title);
    /// The shortcut as it is kept, empty when given up.
    void ListenShortcut(bool keyboard, const QString& title,
                        std::function<void(const std::string&)> set);
    void SetShortcut(const std::string& name, bool keyboard, const std::string& keys);
    void Listen(QString what, bool stick, std::function<void(const Common::ParamPackage&)> set);
    void StopListening();
    void ApplyDevice(int player, const Common::ParamPackage& device);
    QString InputText(const Common::ParamPackage& param) const;
    QString DeviceText(int player) const;

    HomeView* view;
    Core::System& system;
    InputCommon::InputSubsystem* input;
    Hooks hooks;
    std::vector<Addon> addons;
    std::unique_ptr<QtConfig> game_config; ///< While the settings of one game are open

    std::function<void(const Common::ParamPackage&)> set_input;
    QTimer listen_poll, listen_end;
};
