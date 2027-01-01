// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Static Qt on macOS doesn't use Vulkan
// Other platforms do, and thus have conflicting VulkanMemoryAllocator symbols
#include "core/launch_params.h"
#if defined(QT_STATICPLUGIN) && !defined(__APPLE__)
#undef VMA_IMPLEMENTATION
#endif

#include <set>
#include <boost/algorithm/string/split.hpp>
#include "common/frame_rate_modes.h"
#include "common/game_trouble.h"
#include "common/nx2_like_ocarina.h"
#include "common/input_gate.h"
#include "common/two_gpu_threads.h"
#include "common/upscaler_status.h"
#include "common/driver_shader_cache.h"
#include "common/fs/path_util.h"
#include "common/game_presets.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "frontend_common/settings_generator.h"
#include "render/performance_overlay.h"
#include "render/shader_status_overlay.h"
#ifdef HAS_RESHADE
#include "configuration/configure_post_processing.h"
#include "video_core/post_processing/fx_preset.h"
#endif
#include "updater/update_dialog.h"

#include "main_window.h"
#include "network/network.h"
#include "qt_common/discord/discord.h"
#include "qt_common/icons.h"
#include "ui_main.h"

// Other Yuzu stuff //
#include "debugger/console.h"
#include "debugger/controller.h"

#include "about_dialog.h"
#include "data_dialog.h"
#include "deps_dialog.h"
#include "install_dialog.h"

#include "bootmanager.h"
#include "loading_screen.h"
#include "qt_common/util/vk.h"
#include "recommended_settings_dialog.h"
#include "set_play_time_dialog.h"
#include "util/util.h"
#include "yuzu/game/game_list.h"
#include "qt_common/game_list/game_list_p.h"
#include "core/launch_timestamp_cache.h"
#include "qt_common/util/game_art.h"
#include "yuzu/game/game_artwork.h"
#include "input_common/drivers/keyboard.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "yuzu/home/console_settings.h"
#include "core/fps_patch_running.h"
#include "yuzu/home/fork_updater.h"
#include "yuzu/home/rate_patches.h"
#include "yuzu/home/fork_version.h"
#include "yuzu/home/game_bar.h"
#include "yuzu/home/home_menus.h"
#include "yuzu/home/online.h"
#include "yuzu/home/share.h"
#include "yuzu/home/share_view.h"
#include "yuzu/home/home_view.h"
#include "yuzu/util/controller_navigation.h"
#include "yuzu/music_extract_dialog.h"
#include "yuzu/nup_dialogs.h"
#include "yuzu/shader_warm_dialog.h"
#include <QThread>
#include <QScopedValueRollback>
#include <QStyleHints>
#include <QGuiApplication>
#ifdef YUZU_ENABLE_MCP
#include <atomic>
#include <thread>
#include <QScopedValueRollback>
#include <QStyleHints>
#ifdef Q_OS_LINUX
#include <QDBusReply>
#include <QDBusVariant>
#endif
#include <QClipboard>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QSignalBlocker>
#include <QWindow>
#include "mcp/server.h"
#include "yuzu/mcp_host_qt.h"
#endif
#ifdef EGLANTINE_NX_TOOLS
#include "core/file_sys/registered_cache.h"
#include "yuzu/nx_tools.h"
#endif

#include "applets/qt_amiibo_settings.h"
#include "applets/qt_controller.h"
#include "applets/qt_error.h"
#include "applets/qt_profile_select.h"
#include "applets/qt_software_keyboard.h"
#include "applets/qt_web_browser.h"

#include "configuration/configure_dialog.h"
#include "configuration/configure_input.h"
#include "configuration/configure_per_game.h"
#include "configuration/configure_tas.h"

#include "util/clickable_label.h"
#include "util/controller_navigation.h"
#include "util/overlay_dialog.h"

#include "multiplayer/state.h"
#ifdef YUZU_ENABLE_MCP
#include <atomic>
#include <thread>
#include <QClipboard>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QSignalBlocker>
#include "mcp/server.h"
#include "yuzu/mcp_host_qt.h"
#endif

// Qt Stuff //
#define QT_NO_OPENGL

#include <QAbstractButton>
#include <QActionGroup>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QDesktopServices>
#include <QRegularExpression>
#include "yuzu/home/dialog_pages.h"
#include "yuzu/home/home_sounds.h"
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLocale>
#include <QAbstractItemView>
#include <QComboBox>
#include <QTime>
#include <QLabel>
#include <QMenu>
#include <QMimeData>
#include <QPalette>
#include <QPointer>
#include <QProcess>
#include <QProgressDialog>
#include <QSaveFile>
#include <QScreen>
#include <QShortcut>
#include <QStatusBar>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#ifdef __APPLE__
#include "util/macos_sleep.h"
#endif

// Qt Common //
#include "qt_common/config/shared_translation.h"
#include "qt_common/config/uisettings.h"

#include "qt_common/abstract/frontend.h"

#include "qt_common/qt_common.h"
#include "qt_common/qt_string_lookup.h"

#include "qt_common/util/content.h"
#include "qt_common/util/fs.h"
#include "qt_common/util/meta.h"
#include "qt_common/util/mod.h"
#include "qt_common/util/path.h"

#include "qt_common/render/emu_thread.h"

// These are wrappers to avoid the calls to CreateDirectory and CreateFile because of the Windows
// defines.
static FileSys::VirtualDir VfsFilesystemCreateDirectoryWrapper(const std::string& path,
                                                               FileSys::OpenMode mode) {
    return QtCommon::vfs->CreateDirectory(path, mode);
}

static FileSys::VirtualFile VfsDirectoryCreateFileWrapper(const FileSys::VirtualDir& dir,
                                                          const std::string& path) {
    return dir->CreateFile(path);
}

// Frontend //
#include "frontend_common/play_time_manager.h"

#ifdef ENABLE_UPDATE_CHECKER
#include "frontend_common/update_checker.h"
#include "frontend_common/update_installer.h"
#include "yuzu/updater/version_manager_dialog.h"
#endif

// Common //
#include "common/fs/fs.h"
#include "common/logging.h"
#include "common/memory_detect.h"
#include "common/scm_rev.h"
#include "common/scope_exit.h"
#include "common/string_util.h"

#ifdef ARCHITECTURE_x86_64
#include "common/cpu_features.h"
#endif

// Core //
#include "core/frontend/applets/general.h"
#include "core/frontend/applets/mii_edit.h"
#include "core/frontend/applets/software_keyboard.h"

#include "core/hle/kernel/k_process.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/sockets/sfdnsres.h"
#include "core/hle/service/am/frontend/applet_web_browser_types.h"

#include "core/file_sys/card_image.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/nup_writer.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/savedata_factory.h"
#include "core/loader/nx.h"

#include "core/tools/renderdoc.h"

#include "core/perf_stats.h"

#include "core/crypto/key_manager.h"

// Input //
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/drivers/virtual_amiibo.h"

// Video Core //
#include "video_core/gpu.h"
#include "video_core/pipeline_cache_backups.h"
#include "video_core/renderer_base.h"
#include "video_core/shader_notify.h"
#include "video_core/shader_warm/shader_warm_builder.h"
#include "video_core/shader_warm/warm_records.h"

#include <SDL3/SDL.h>

#include <boost/container/flat_set.hpp>

// Platform stuff //
#include <boost/container/flat_set.hpp>

#ifdef __APPLE__
#include <unistd.h> // for chdir
#endif

#ifdef __unix__

#include <csignal>
#include <QSocketNotifier>
#include <sys/socket.h>
#include "qt_common/gui_settings.h"

#endif

#include "qt_common/gamemode.h"

#ifdef _WIN32
#include "common/windows/timer_resolution.h"
#ifdef _WIN32
#include "common/windows/hang_report.h"
#endif
#include "core/core_timing.h"

#include <QPlatformSurfaceEvent>
#include <QSettings>
#include <dwmapi.h>
#include <windows.h>
#include <shlobj.h>
#ifdef _MSC_VER
#pragma comment(lib, "Dwmapi.lib")
#endif

static inline void ApplyWindowsTitleBarDarkMode(HWND hwnd, bool enabled) {
    if (!hwnd)
        return;
    BOOL val = enabled ? TRUE : FALSE;
    // 20 = Win11/21H2+
    if (SUCCEEDED(DwmSetWindowAttribute(hwnd, 20, &val, sizeof(val))))
        return;
    // 19 = pre-21H2
    DwmSetWindowAttribute(hwnd, 19, &val, sizeof(val));
}

static inline void ApplyDarkToTopLevel(QWidget* w, bool on) {
    if (!w || !w->isWindow())
        return;
    ApplyWindowsTitleBarDarkMode(reinterpret_cast<HWND>(w->winId()), on);
}

namespace {
struct TitlebarFilter final : QObject {
    bool dark;
    explicit TitlebarFilter(bool is_dark) : QObject(qApp), dark(is_dark) {}

    void setDark(bool is_dark) {
        dark = is_dark;
    }

    void onFocusChanged(QWidget*, QWidget* now) {
        if (now)
            ApplyDarkToTopLevel(now->window(), dark);
    }

    bool eventFilter(QObject* obj, QEvent* ev) override {
        if (auto* w = qobject_cast<QWidget*>(obj)) {
            switch (ev->type()) {
            case QEvent::WinIdChange:
            case QEvent::Polish:
            case QEvent::ShowToParent:
            case QEvent::PlatformSurface:
            case QEvent::WindowStateChange:
            case QEvent::ZOrderChange:
                ApplyDarkToTopLevel(w, dark);
                break;
            case QEvent::Show: {
                // A dialog's frame may only exist once it is mapped; reapply on the next turn so
                // its title bar matches the main window as well.
                ApplyDarkToTopLevel(w, dark);
                const bool value = dark;
                QTimer::singleShot(
                    0, w, [w = QPointer<QWidget>(w), value] { ApplyDarkToTopLevel(w, value); });
                break;
            }
            default:
                break;
            }
        }
        return QObject::eventFilter(obj, ev);
    }
};

static TitlebarFilter* g_filter = nullptr;
static QMetaObject::Connection g_focusConn;

} // namespace

static void ApplyGlobalDarkTitlebar(bool is_dark) {
    if (!g_filter) {
        g_filter = new TitlebarFilter(is_dark);
        qApp->installEventFilter(g_filter);
        g_focusConn = QObject::connect(qApp, &QApplication::focusChanged, g_filter,
                                       &TitlebarFilter::onFocusChanged);
    } else {
        g_filter->setDark(is_dark);
    }
    for (QWidget* w : QApplication::topLevelWidgets())
        ApplyDarkToTopLevel(w, is_dark);
}

static void RemoveTitlebarFilter() {
    if (!g_filter)
        return;
    qApp->removeEventFilter(g_filter);
    QObject::disconnect(g_focusConn);
    g_filter->deleteLater();
    g_filter = nullptr;
}

#endif

#ifdef YUZU_CRASH_DUMPS
#include "yuzu/breakpad.h"
#endif

using namespace Common::Literals;

#include "qt_common/discord/discord.h"

#ifdef USE_DISCORD_PRESENCE
#include "qt_common/discord/discord_impl.h"
#endif

#ifdef QT_STATICPLUGIN
#include <QtPlugin>

#if defined(_WIN32)
Q_IMPORT_PLUGIN(QWindowsIntegrationPlugin);
#elif defined(__APPLE__)
Q_IMPORT_PLUGIN(QCocoaIntegrationPlugin)
#endif

#endif

#ifdef _WIN32
#include <windows.h>
extern "C" {
// tells Nvidia and AMD drivers to use the dedicated GPU by default on laptops with switchable
// graphics
__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

constexpr int default_mouse_hide_timeout = 2500;
constexpr int default_input_update_timeout = 1;
// After hours of play, putting everything away took more than the 10 s it had: the thread was killed
// in the middle of it, and the emulator with it.
constexpr int EmuThreadStopTimeoutMs = 90'000;

constexpr size_t CopyBufferSize = 1_MiB;

/**
 * "Callouts" are one-time instructional messages shown to the user. In the config settings, there
 * is a bitfield "callout_flags" options, used to track if a message has already been shown to the
 * user. This is 32-bits - if we have more than 32 callouts, we should retire and recycle old ones.
 */
enum class CalloutFlag : uint32_t {
    DRDDeprecation = 0x2,
};

const int MainWindow::max_recent_files_item;

namespace {

constexpr std::array<std::pair<u32, const char*>, 3> default_game_icon_sizes{
    std::make_pair(64, QT_TRANSLATE_NOOP("MainWindow", "Standard (64x64)")),
    std::make_pair(128, QT_TRANSLATE_NOOP("MainWindow", "Large (128x128)")),
    std::make_pair(256, QT_TRANSLATE_NOOP("MainWindow", "Full Size (256x256)")),
};

QString GetTranslatedGameIconSize(size_t index) {
    return QCoreApplication::translate("MainWindow", default_game_icon_sizes[index].second);
}

} // namespace

#ifdef ENABLE_UPDATE_CHECKER
// Release candidates are part of the Stable (nx2) channel.
static Settings::UpdateChannel ToSettingsChannel(UpdateChecker::Channel channel) {
    return channel == UpdateChecker::Channel::Daily ? Settings::UpdateChannel::Daily
                                                    : Settings::UpdateChannel::Stable;
}
#endif

static void StartScanFromEnvironment();

MainWindow::MainWindow(bool has_broken_vulkan)
    : ui{std::make_unique<Ui::MainWindow>()},
      input_subsystem{std::make_shared<InputCommon::InputSubsystem>()}, user_data_migrator{this} {
    QtCommon::Init(this);

    Common::FS::CreateEdenPaths();
    Common::CreateDriverShaderCacheFolder();
    this->config = std::make_unique<QtConfig>();

    Common::Log::Filter filter;
    filter.ParseFilterString(Settings::values.log_filter.GetValue());
    Common::Log::SetGlobalFilter(filter);

#ifdef __unix__
    SetupSigInterrupts();
#endif

    SetGamemodeEnabled(UISettings::values.enable_gamemode.GetValue());

    UISettings::RestoreWindowState(config);

    if (const auto& chosen = UISettings::values.home_language.GetValue(); !chosen.empty()) {
        QLocale::setDefault(QLocale{QString::fromStdString(chosen)});
    }
    LoadTranslation();
    UserDataMigrator::ReconcileLegacyPaths(this, *config);
    FrontendCommon::GenerateSettings();

    setAcceptDrops(true);
    ui->setupUi(this);
    // The console home has it all; its actions stay for their shortcuts.
    ui->menubar->setNativeMenuBar(false);
    ui->menubar->setFixedHeight(0);
    ui->menubar->hide();
    statusBar()->hide();

    qApp->installEventFilter(this);
    UpdateUITheme();

    SetDiscordEnabled(UISettings::values.enable_discord_presence.GetValue());
    discord_rpc->Update();

    play_time_manager = std::make_unique<PlayTime::PlayTimeManager>();

    InitializeWidgets();
    InitializeDebugWidgets();
    InitializeRecentFileMenuActions();
    InitializeHotkeys();

    SetDefaultUIGeometry();
    RestoreUIState();

    ConnectMenuEvents();
    InitializeMenuIcons();
    ConnectWidgetEvents();

    QtCommon::SetupHID();
    controller_dialog->refreshConfiguration();

    UpdateWindowTitle();

    // Seen only once it is whole: it came up as a ghost, then white with the home in a corner.
    Veil(true);
    QTimer::singleShot(4000, this, &MainWindow::LiftVeil); // Whatever holds up the rest
    show();

#ifdef ENABLE_UPDATE_CHECKER
    connect(&update_watcher, &QFutureWatcher<UpdateChecker::CheckResult>::finished, this,
            &MainWindow::OnEmulatorUpdateAvailable);
    // A CI build of a branch follows that branch, like a tester build does.
    if (TesterLauncher::IsTesterBuild() || Common::g_build_follow_branch[0] != '\0') {
        tester_monitor =
            std::make_unique<TesterBuildMonitor>([this] { return emulation_running; }, this);
        tester_monitor->Start();
    } else if (const auto build_channel = UpdateChecker::BuildChannel()) {
        // The first tagged release or daily build to run picks the channel, and it stays until
        // changed.
        if (UISettings::values.update_channel.GetValue() == Settings::UpdateChannel::Unset) {
            UISettings::values.update_channel.SetValue(ToSettingsChannel(*build_channel));
            config->SaveAllValues();
        }
        if (UISettings::values.check_for_updates) {
            CheckForUpdates(false);
        }
    }
#endif

    // Setup content providers.
    QtCommon::SetupContentProviders();

    // Gen keys if necessary
    OnCheckFirmwareDecryption(false);

#ifdef __unix__
    OnCheckGraphicsBackend();
#endif

    // Check for orphaned profiles and reset profile data if necessary
    QtCommon::Content::FixProfiles();

    if (Settings::values.use_dev_keys.GetValue()) {
        Core::Crypto::KeyManager::Instance().ReloadKeys();
    }
    game_list->PopulateAsync(UISettings::values.game_dirs);

    // Set up game list mode checkboxes.
    SetGameListMode(UISettings::values.game_list_mode.GetValue());
    ConsoleSettings::Use(home_view->Console());
    UpdateHome();

    QTimer::singleShot(30, this, &MainWindow::LiftVeil);

    // make sure menubar has the arrow cursor instead of inheriting from this
    ui->menubar->setCursor(QCursor());
    statusBar()->setCursor(QCursor());

    mouse_hide_timer.setInterval(default_mouse_hide_timeout);
    connect(&mouse_hide_timer, &QTimer::timeout, this, &MainWindow::HideMouseCursor);
    connect(ui->menubar, &QMenuBar::hovered, this, &MainWindow::ShowMouseCursor);

    update_input_timer.setInterval(default_input_update_timeout);
    connect(&update_input_timer, &QTimer::timeout, this, &MainWindow::UpdateInputDrivers);
    update_input_timer.start();

    if (has_broken_vulkan) {
        UISettings::values.has_broken_vulkan = true;

        LOG_CRITICAL(Frontend, "No usable Vulkan driver was found at startup");
        TellNoDriver();
        // The choice of renderer stays: it would be saved, and used once a driver is there.
        UpdateAPIText();
        renderer_status_button->setDisabled(true);
        renderer_status_button->setChecked(false);
    } else {
        VkDeviceInfo::PopulateRecords(vk_device_records, this->window()->windowHandle());
    }

    // On macOS, SDL video would pump AppKit events alongside Qt and disrupt native menus.
#if !defined(_WIN32) && !defined(__APPLE__)
    SDL_InitSubSystem(SDL_INIT_VIDEO);

    // Set a screensaver inhibition reason string. Currently passed to DBus by SDL and visible to
    // the user through their desktop environment.
    //: TRANSLATORS: This string is shown to the user to explain why yuzu needs to prevent the
    //: computer from sleeping
    QByteArray wakelock_reason = tr("Running a game").toUtf8();
    SDL_SetHint(SDL_HINT_SCREENSAVER_INHIBIT_ACTIVITY_NAME, wakelock_reason.data());

    // SDL disables the screen saver by default, and setting the hint
    // SDL_HINT_VIDEO_ALLOW_SCREENSAVER doesn't seem to work, so we just enable the screen saver
    // for now.
    SDL_EnableScreenSaver();
#endif

    SetupPrepareForSleep();

    // Some moron added a race condition to the status bar
    // so now we have to make this completely unnecessary call
    // to prevent the UI from blowing up.
    UpdateUITheme();

    if (QStringList args = QApplication::arguments(); args.size() >= 2) {
        QList<QByteArray> qba{};
        for (auto const& e : args)
            qba.push_back(e.toUtf8());
        std::vector<char*> args_cstr{};
        for (auto& e : qba)
            args_cstr.push_back(e.data());

        auto const lp =
            Core::ParseLaunchParams(*QtCommon::system, args_cstr.size(), args_cstr.data(), nullptr);

        // Before booting, so the server records the boot.
        MaybeStartMcpServer(lp.mcp_enable, lp.mcp_port, lp.mcp_allow_writes);

        // Override fullscreen setting if gamepath or argument is provided
        if (!lp.filepath.empty() || lp.fullscreen) {
            ui->action_Fullscreen->setChecked(lp.fullscreen);
        }

        if (!lp.filepath.empty()) {
            // Frontend launches must be able to use saved settings without an interactive prompt.
            // EDEN_NX2_NO_BOOT=1 (tests): the window only, whatever game the launcher names.
            if (const char* no_boot = std::getenv("EDEN_NX2_NO_BOOT"); no_boot && *no_boot == '1') {
                if (std::getenv("EDEN_NX2_PREPARE_ALL") != nullptr) {
                    QTimer::singleShot(900, this, &MainWindow::WelcomeOrUpdate);
                    QTimer::singleShot(20'000, this, &MainWindow::PrepareAllGames);
                }
                return;
            }
            // EDEN_NX2_PRECOMPILE=heavy|all (tests): only its shaders.
            if (const char* what = std::getenv("EDEN_NX2_PRECOMPILE"); what && *what != '\0') {
                const char* const other = std::getenv("EDEN_NX2_PRECOMPILE_RESUMED") == nullptr
                                              ? std::getenv("EDEN_NX2_PRECOMPILE_GAME")
                                              : nullptr;
                StartPrecompile(QString::fromStdString(other ? std::string{other} : lp.filepath),
                                std::string_view{what} == "all");
                return;
            }
            BootGame(QString::fromStdString(lp.filepath), ApplicationAppletParameters(),
                     StartGameType::Normal, false);
        } else if (lp.launch_setup) {
            LaunchFirmwareApplet(u64(Service::AM::AppletProgramId::Starter), std::nullopt);
        } else if (lp.launch_qlaunch) {
            LaunchFirmwareApplet(u64(Service::AM::AppletProgramId::QLaunch), std::nullopt);
        } else if (lp.launch_hlaunch) {
            std::filesystem::path const sd_dir =
                Common::FS::GetEdenPathString(Common::FS::EdenPath::SDMCDir);
            auto const hbl_path = (sd_dir / "atmosphere" / "hbl.nsp").string();
            BootGame(
                QString::fromStdString(hbl_path),
                LibraryAppletParameters(0x010000000000100Dull, Service::AM::AppletId::QLaunch));
        }
    } else {
        MaybeStartMcpServer(false, std::nullopt, false);
        QTimer::singleShot(900, this, &MainWindow::WelcomeOrUpdate);
    }
    CleanAfterUpdate();
    if (const char* const id = std::getenv("EDEN_NX2_RATE_PATCHES")) { // Tests: of this title
        rate_patches->Get(std::strtoull(id, nullptr, 16));
    }
    if (std::getenv("EDEN_NX2_PREPARE_ALL") != nullptr) { // Tests: without a hand on the menus
        QTimer::singleShot(12'000, this, &MainWindow::PrepareAllGames);
    }
}

static QString HomeText(const char* english, const char* french);
namespace {
QSettings FirstStarts();
}
static QSettings CareNotes();
static bool CareOn();

/// The very first start asks for a name and languages; the next ones look for a new version.
void MainWindow::WelcomeOrUpdate() {
    if (emulation_running || boot_in_progress) {
        return;
    }
    const auto look = [this] {
        if (UISettings::values.check_for_updates.GetValue()) {
            LookForUpdate(false);
        }
    };
    if (qEnvironmentVariableIsSet("EDEN_NX2_WAS_STUCK")) {
        qunsetenv("EDEN_NX2_WAS_STUCK");
        home_menus->Say(HomeText("The game would not close", "Le jeu refusait de se fermer"),
                        HomeText("The emulator started again by itself",
                                 "L'émulateur a redémarré tout seul"));
    }
    const bool welcome = first_start && !UISettings::values.welcomed.GetValue();
    UISettings::values.welcomed = true;
    // FSR 1 from the game's size to the screen's, wherever the game has no FSR 3.1 or 4.1 of its
    // own: on for everyone since v620, once. Off again stays off.
    if (!FirstStarts().contains(QStringLiteral("screen_fsr_on"))) {
        FirstStarts().setValue(QStringLiteral("screen_fsr_on"), true);
        if (Settings::values.nx2_screen_fsr.GetValue(true) == 0) {
            Settings::values.nx2_screen_fsr.SetGlobal(true);
            Settings::values.nx2_screen_fsr.SetValue(1);
        }
    }
    if (!FirstStarts().contains(QStringLiteral("screen_fsr_both"))) { // Since v622
        FirstStarts().setValue(QStringLiteral("screen_fsr_both"), true);
        ConsoleSettings::PutInOther(Settings::values.nx2_screen_fsr, 1);
    }
    // Until v625, closing the emulator behind another window could leave "Mute" on for good.
    if (!FirstStarts().contains(QStringLiteral("muted_by_itself"))) {
        FirstStarts().setValue(QStringLiteral("muted_by_itself"), true);
        if (UISettings::values.mute_when_in_background) {
            Settings::values.audio_muted = false;
        }
    }
    OnSaveConfig();
    if (!welcome) {
        return look();
    }
    // As the computer is set, to begin with.
    const QLocale here = QLocale::system();
    static const std::map<QLocale::Language, u32> languages{
        {QLocale::Japanese, 0}, {QLocale::English, 1},    {QLocale::French, 2},
        {QLocale::German, 3},   {QLocale::Italian, 4},    {QLocale::Spanish, 5},
        {QLocale::Korean, 7},   {QLocale::Dutch, 8},      {QLocale::Portuguese, 9},
        {QLocale::Russian, 10}, {QLocale::Polish, 18},    {QLocale::Thai, 19}};
    if (const auto it = languages.find(here.language()); it != languages.end()) {
        Settings::values.language_index.SetValue(static_cast<Settings::Language>(it->second));
    }
    const u32 region = here.territory() == QLocale::UnitedStates ? 1
                       : here.territory() == QLocale::Japan      ? 0
                       : here.territory() == QLocale::Australia  ? 3
                       : here.territory() == QLocale::SouthKorea ? 5
                                                                 : 2;
    Settings::values.region_index.SetValue(static_cast<Settings::Region>(region));
    home_menus->OpenWelcome([this, look] {
        OnSaveConfig();
        QTimer::singleShot(600, this, look);
    });
}

/// Ties the shared game to the controllers, the home and the rest.
void MainWindow::InitializeShare() {
    using Core::HID::DeviceIndex;
    auto& hid = QtCommon::system->HIDCore();
    // The one that plays here: a guest's own.
    const auto own = [&hid] {
        auto* const handheld = hid.GetEmulatedController(Core::HID::NpadIdType::Handheld);
        auto* const first = hid.GetEmulatedController(Core::HID::NpadIdType::Player1);
        return !first->IsConnected(true) && handheld->IsConnected(true) ? handheld : first;
    };
    Share::Hooks hooks;
    hooks.free = [this](size_t player) { return !home_menus->HoldsPad(static_cast<int>(player)); };
    // The guests' controllers are written down while they are there: after a program that didn't end
    // well, they would stay among the players.
    const auto held_file = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "guests.txt";
    const QString held_name = QString::fromStdString(Common::FS::PathToUTF8String(held_file));
    if (QFile left{held_name}; left.open(QIODevice::ReadOnly)) {
        for (const QByteArray& each : left.readAll().split(' ')) {
            const int player = each.toInt();
            if (player > 0 && player < 8) {
                Settings::values.players.GetValue()[player].connected = false;
                hid.GetEmulatedControllerByIndex(player)->Disconnect();
            }
        }
        left.close();
        left.remove();
    }
    hooks.connect = [&hid, held_name, held = std::make_shared<std::set<size_t>>()](size_t player,
                                                                                   bool in) {
        in ? void(held->insert(player)) : void(held->erase(player));
        if (QFile kept{held_name}; held->empty()) {
            kept.remove();
        } else if (kept.open(QIODevice::WriteOnly)) {
            for (const size_t each : *held) {
                kept.write(QByteArray::number(static_cast<qulonglong>(each)) + ' ');
            }
        }
        // In the settings as well: a game that starts reads them again.
        auto& kept = Settings::values.players.GetValue()[player];
        kept.connected = in;
        auto* const controller = hid.GetEmulatedControllerByIndex(player);
        if (in) {
            kept.controller_type = Settings::ControllerType::ProController;
            controller->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
            controller->Connect();
        } else {
            controller->Disconnect();
        }
    };
    hooks.playing = [this] { return emulation_running; };
    hooks.press = [this, last = std::make_shared<std::array<std::atomic<u32>, 10>>()](
                      size_t player, const Share::Pad& pad) {
        auto* const virtual_pad = input_subsystem->GetVirtualGamepad();
        const auto down = [&](int bit) { return (pad.buttons >> bit & 1) != 0; };
        // NpadButton and VirtualButton are in the same order up to the directions.
        for (int button = 0; button < 16; ++button) {
            virtual_pad->SetButtonState(player, button, down(button));
        }
        constexpr std::array<std::pair<int, int>, 4> sides{{{24, 16}, {25, 17}, {26, 20}, {27, 21}}};
        for (const auto& [bit, button] : sides) {
            virtual_pad->SetButtonState(player, button, down(bit));
        }
        const auto unit = [](s16 value) { return std::clamp(value / 32767.0f, -1.0f, 1.0f); };
        virtual_pad->SetStickPosition(player, 0, unit(pad.sticks[0]), unit(pad.sticks[1]));
        virtual_pad->SetStickPosition(player, 1, unit(pad.sticks[2]), unit(pad.sticks[3]));
        const u32 before = (*last)[player].exchange(pad.time);
        const u32 gone = pad.time - before;
        if (gone != 0 && gone < 1'000'000) {
            virtual_pad->SetMotionState(player, gone, pad.gyro[0], pad.gyro[1], pad.gyro[2],
                                        pad.accel[0], pad.accel[1], pad.accel[2]);
        }
    };
    hooks.rumble = [&hid](size_t player) {
        const auto* const controller = hid.GetEmulatedControllerByIndex(player);
        const auto left = controller->GetActualVibrationValue(DeviceIndex::Left);
        const auto right = controller->GetActualVibrationValue(DeviceIndex::Right);
        return std::array<float, 2>{(std::max)(left.low_amplitude, right.low_amplitude),
                                    (std::max)(left.high_amplitude, right.high_amplitude)};
    };
    hooks.read = [this, own] {
        Share::Pad pad;
        if (share_view->Asking()) {
            return pad;
        }
        // A guest plays with the one in their hands, whichever player it was given to here (their
        // first player may only have the keyboard).
        const auto* controller = own();
        const auto moves = [](const Core::HID::EmulatedController& each) {
            const auto all = each.GetSticks();
            return each.GetNpadButtons().raw != Core::HID::NpadButton::None ||
                   (std::max)({std::abs(all.left.x), std::abs(all.left.y), std::abs(all.right.x),
                               std::abs(all.right.y)}) > 8000;
        };
        if (!moves(*controller)) {
            for (size_t other = 1; other < 4; ++other) {
                const auto* const each = QtCommon::system->HIDCore().GetEmulatedControllerByIndex(other);
                if (each->IsConnected(true) && moves(*each)) {
                    controller = each;
                    break;
                }
            }
        }
        pad.buttons = static_cast<u64>(controller->GetNpadButtons().raw);
        const auto sticks = controller->GetSticks();
        const auto whole = [](s32 value) {
            return static_cast<s16>(std::clamp(value, -32767, 32767));
        };
        pad.sticks = {whole(sticks.left.x), whole(sticks.left.y), whole(sticks.right.x),
                      whole(sticks.right.y)};
        const auto motion = controller->GetMotions()[0];
        pad.gyro = {motion.gyro[0], motion.gyro[1], motion.gyro[2]};
        pad.accel = {motion.accel[0], motion.accel[1], motion.accel[2]};
        return pad;
    };
    hooks.shake = [own](float low, float high) {
        const Core::HID::VibrationValue value{
            .low_amplitude = low,
            .low_frequency = 160.0f,
            .high_amplitude = high,
            .high_frequency = 320.0f,
        };
        own()->SetVibration(DeviceIndex::Left, value);
        own()->SetVibration(DeviceIndex::Right, value);
    };
    share = new Share(QString::fromStdString(Common::FS::PathToUTF8String(
                          Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir))),
                      std::move(hooks), hub, this);
    share_view = new ShareView(
        *share,
        [this](int key, bool down) {
            auto* const keyboard = input_subsystem->GetKeyboard();
            if (key == 0) {
                keyboard->ReleaseAllKeys();
            } else {
                down ? keyboard->PressKey(key) : keyboard->ReleaseKey(key);
            }
        },
        home_view);
    connect(share, &Share::Changed, home_view, [this] {
        const Share::State now = share->Now();
        home_menus->FollowRoom(false);
        home_view->SetOnline(now == Share::State::Hosting ||
                             online->Now() == Online::State::Hosting ||
                             online->Now() == Online::State::Joined);
        if (now == Share::State::Joined) {
            online->PlayedWith(share->Code());
            PreventOSSleep();
        } else if (!emulation_running) {
            AllowOSSleep();
        }
        home_view->Reload();
    });
    connect(share, &Share::Failed, home_view, [this](const QString& why) {
        home_menus->FollowRoom(true);
        home_view->Ask(HomeText("Play with others", "Jouer à plusieurs"), why,
                       {QStringLiteral("OK")}, 0, [this](int) { home_view->EndAsking(); });
    });
    // Tests of a room by two copies on one computer. EDEN_NX2_ROOM=host:<file> opens one and writes
    // its code there, guest:<file> waits for it and joins. EDEN_NX2_SECOND=<exe>|<game> starts the
    // second copy.
    if (const char* const second = std::getenv("EDEN_NX2_SECOND")) {
        const QStringList what = QString::fromUtf8(second).split(QLatin1Char{'|'});
        if (what.size() == 2) {
            const QString folder = QFileInfo{what[0]}.absolutePath();
            auto* const process = new QProcess(this);
            auto surroundings = QProcessEnvironment::systemEnvironment();
            for (const QString& name : surroundings.keys()) {
                if (name.startsWith(QStringLiteral("EDEN_"))) { // It has its own.
                    surroundings.remove(name);
                }
            }
            process->setProcessEnvironment(surroundings);
            process->setProgram(what[0]);
            process->setArguments({QStringLiteral("-g"), what[1]});
            process->setWorkingDirectory(folder);
            process->startDetached();
        }
    }
    if (const char* const room = std::getenv("EDEN_NX2_ROOM")) {
        const QString text = QString::fromUtf8(room);
        const QString file = text.section(QLatin1Char{':'}, 1);
        auto* const timer = new QTimer(this);
        const bool host = text.startsWith(QStringLiteral("host"));
        if (host) {
            QFile::remove(file);
        }
        connect(timer, &QTimer::timeout, this, [this, timer, file, host] {
            QFile kept{file};
            if (host) {
                if (online->Now() == Online::State::Off) {
                    online->Host(QStringLiteral("Premier"), false);
                } else if (!online->Code().isEmpty() && kept.open(QIODevice::WriteOnly)) {
                    kept.write(online->Code().toUtf8());
                    timer->stop();
                }
            } else if (online->Now() == Online::State::Off && kept.open(QIODevice::ReadOnly)) {
                online->Join(QString::fromUtf8(kept.readAll()), QStringLiteral("Second"));
            }
            LOG_INFO(Frontend, "Rooms: test, state {}, {} members",
                     static_cast<int>(online->Now()), online->Members().size());
        });
        timer->start(2000);
    }
    if (std::getenv("EDEN_NX2_SHARE_HOST") != nullptr) { // Tests: shared from the start
        if (*std::getenv("EDEN_NX2_SHARE_HOST") == '2') { // By the server, like anybody
            hub->Enable(true);
        }
        QTimer::singleShot(6000, share, [this] {
            share->Host(false);
            connect(share, &Share::Changed, this, [this] {
                LOG_INFO(Frontend, "Shared screen: code ready {}, {} guests, {}",
                         !share->Code().isEmpty(), share->Players().size(),
                         share->Warning().toStdString());
                static Share* guest = nullptr; // One of our own, that only counts
                if (guest != nullptr || share->Code().isEmpty()) {
                    return;
                }
                Share::Hooks none;
                none.free = [](size_t) { return false; };
                none.connect = [](size_t, bool) {};
                none.press = [](size_t, const Share::Pad&) {};
                none.rumble = [](size_t) { return std::array<float, 2>{}; };
                none.read = [] { return Share::Pad{}; };
                none.shake = [](float, float) {};
                auto* const own = new Hub(QDir::tempPath(), share);
                guest = new Share(QDir::tempPath(), std::move(none), own, share);
                connect(guest, &Share::Failed, share, [](const QString& why) {
                    LOG_ERROR(Frontend, "Shared screen, guest: {}", why.toStdString());
                });
                auto* const count = new std::atomic<int>{};
                connect(guest, &Share::NewPicture, share, [count] { ++*count; },
                        Qt::DirectConnection);
                auto* const timer = new QTimer(guest);
                connect(timer, &QTimer::timeout, share, [count] {
                    LOG_INFO(Frontend, "Shared screen, guest: {:.1f} pictures/s, {} px high, {} ms",
                             count->exchange(0) / 10.0, guest->Picture().height(), guest->Ping());
                });
                timer->start(10000);
                // EDEN_NX2_SHARE_LEAVE=<s>: goes away after that, comes back 12 s later, and again.
                if (const char* const leaves = std::getenv("EDEN_NX2_SHARE_LEAVE")) {
                    auto* const away = new QTimer(guest);
                    connect(away, &QTimer::timeout, share, [this] {
                        if (guest->Now() != Share::State::Joined) {
                            return;
                        }
                        LOG_INFO(Frontend, "Shared screen, guest: goes away");
                        guest->Leave();
                        QTimer::singleShot(12000, share, [this] {
                            LOG_INFO(Frontend, "Shared screen, guest: comes back, game {}",
                                     QtCommon::emu_thread && QtCommon::emu_thread->IsRunning()
                                         ? "running"
                                         : "held");
                            guest->Join(share->Code(), QStringLiteral("Essai"));
                            QTimer::singleShot(4000, share, [] {
                                LOG_INFO(Frontend, "Shared screen, guest: back, game {}",
                                         QtCommon::emu_thread && QtCommon::emu_thread->IsRunning()
                                             ? "running"
                                             : "held");
                            });
                        });
                    });
                    away->start((std::max)(std::atoi(leaves), 5) * 1000);
                }
                if (!hub->Connected()) {
                    guest->Join(share->Code(), QStringLiteral("Essai"));
                    return;
                }
                own->Enable(true);
                QTimer::singleShot(8000, share, [this] {
                    LOG_INFO(Frontend, "Shared screen, guest: comes by the server");
                    guest->JoinThrough({.code = share->Code()}, QStringLiteral("Essai"));
                });
            });
        });
    }
    connect(share, &Share::Changed, this, &MainWindow::FollowMissingGuests);
    connect(share, &Share::PlayerCame, home_menus, [this](size_t player, const QString& name) {
        home_menus->HoldForGuest(static_cast<int>(player), name, true);
    });
    connect(share, &Share::PlayerLeft, home_menus, [this](size_t player, const QString& name) {
        home_menus->HoldForGuest(static_cast<int>(player), name, false);
    });
}

void MainWindow::AskSwitch1Files() {
    if (home_view->Console() != 1 || emulation_running || boot_in_progress ||
        home_view->Asking()) {
        return;
    }
    const bool keys = ContentManager::AreKeysPresent();
    const bool firmware = CheckFirmwarePresence();
    if (keys && firmware) {
        return;
    }
    const auto install = [this](void (MainWindow::*how)()) {
        home_view->EndAsking(); // The files are chosen on a page under it.
        (this->*how)();
        const bool complete = ContentManager::AreKeysPresent() && CheckFirmwarePresence();
        if (complete && home_view->Console() == 1 && !home_view->Asking()) {
            // Stays, for the button that has just come to life.
            return ShowSwitch1Files(true, true);
        }
        AskSwitch1Files();
    };
    switch1_install = install;
    ShowSwitch1Files(keys, firmware);
}

void MainWindow::ShowSwitch1Files(bool keys, bool firmware) {
    const QString done = HomeText("installed", "installé");
    const QString missing = HomeText("missing", "à installer");
    std::vector<int> off;
    if (keys) {
        off.push_back(1);
    }
    if (firmware || !keys) { // It is read with the keys.
        off.push_back(2);
    }
    if (!keys || !firmware) {
        off.push_back(3);
    }
    home_view->Ask(
        HomeText("Switch 1 games need two things", "Les jeux Switch 1 ont besoin de deux choses"),
        HomeText("The keys and the firmware of your own console. They are installed once.\n\n"
                 "Keys: %1\nFirmware: %2",
                 "Les clés et le firmware de votre propre console. Ils s'installent une seule "
                 "fois.\n\nClés : %1\nFirmware : %2")
            .arg(keys ? HomeText("installed", "installées") : missing, firmware ? done : missing),
        {HomeText("Back to Switch 2", "Retour Switch 2"), HomeText("Install the keys", "Installer les clés"),
         HomeText("Install the firmware", "Installer le firmware"), HomeText("Go on", "Continuer")},
        !keys ? 1 : !firmware ? 2 : 3,
        [this](int answer) {
            switch (answer) {
            case 1:
                return switch1_install(&MainWindow::OnInstallDecryptionKeys);
            case 2:
                return switch1_install(&MainWindow::OnInstallFirmware);
            case 3:
                home_view->EndAsking();
                return;
            default:
                home_view->EndAsking();
                home_view->ShowConsole(2);
                return;
            }
        },
        std::move(off));
}

void MainWindow::CleanAfterUpdate() {
    // This version runs: the one before is no longer needed. Its last files may still be held by
    // the program that is closing, and a download uses the same folders.
    auto* const timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this, timer, tries = 0]() mutable {
        if (updater != nullptr || emulation_running) {
            return;
        }
        if (ForkUpdater::Clean() || ++tries == 5) {
            timer->deleteLater();
        }
    });
    timer->start(20'000);
}

void MainWindow::LookForUpdate(bool asked) {
    if (updater != nullptr || emulation_running) {
        return;
    }
    updater = new ForkUpdater(this);
    const auto end = [this] {
        updater->deleteLater();
        updater = nullptr;
    };
    if (asked) {
        home_view->SetMessage(HomeText("Looking for a new version…",
                                       "Recherche d'une nouvelle version…"));
    }
    const auto tell = [this](const QString& title, const QString& text) {
        home_view->SetMessage({});
        home_view->Ask(title, text, {QStringLiteral("OK")}, 0,
                       [this](int) { home_view->EndAsking(); });
    };
    connect(updater, &ForkUpdater::Nothing, this, [this, asked, end, tell](bool reached) {
        end();
        if (asked) {
            tell(HomeText("New version", "Nouvelle version"),
                 reached ? HomeText("This is the latest one (%1).",
                                    "Vous avez déjà la dernière (%1).")
                               .arg(QString::fromUtf8(ForkVersion))
                         : HomeText("GitHub can't be reached. Check the connection.",
                                    "GitHub ne répond pas. Vérifiez la connexion."));
        }
    });
    connect(updater, &ForkUpdater::Failed, this, [end, tell](const QString& why) {
        end();
        tell(HomeText("Update", "Mise à jour"),
             (why == QStringLiteral("write")
                  ? HomeText("The emulator's folder can't be written to.",
                             "Impossible d'écrire dans le dossier de l'émulateur.")
              : why == QStringLiteral("damaged")
                  ? HomeText("The file received is damaged.", "Le fichier reçu est abîmé.")
                  : HomeText("The download stopped.", "Le téléchargement s'est arrêté.")) +
                 QLatin1Char{'\n'} +
                 HomeText("Nothing was changed.", "Rien n'a été changé."));
    });
    connect(updater, &ForkUpdater::Progress, this, [this](int percent) {
        home_view->SetMessage(HomeText("Downloading the new version…\n%1 %",
                                       "Téléchargement de la nouvelle version…\n%1 %")
                                  .arg(percent));
    });
    connect(updater, &ForkUpdater::Ready, this, [this] {
        home_view->SetMessage(HomeText("Starting again…", "Redémarrage…"));
        ForkUpdater::AskRestart();
        QTimer::singleShot(400, this, &QWidget::close);
    });
    connect(updater, &ForkUpdater::Found, this,
            [this, end](const QString& tag, const QString& notes, qint64 size) {
                home_view->SetMessage({});
                if (emulation_running || boot_in_progress) {
                    return end();
                }
                QStringList lines = notes.split(QLatin1Char{'\n'}, Qt::SkipEmptyParts);
                for (QString& line : lines) {
                    line = line.remove(QLatin1Char{'#'}).remove(QStringLiteral("**")).trimmed();
                }
                QString text = lines.mid(0, 6).join(QLatin1Char{'\n'}).left(420);
                text += (text.isEmpty() ? QString{} : QStringLiteral("\n\n")) +
                        HomeText("%1 MB. Games, saves, play time and settings stay as they are.",
                                 "%1 Mo. Jeux, sauvegardes, temps de jeu et réglages restent "
                                 "tels quels.")
                            .arg(size >> 20);
                home_view->Ask(
                    HomeText("Version %1 is out", "La version %1 est disponible").arg(tag), text,
                    {HomeText("Update", "Mettre à jour"),
                     HomeText("Go on without", "Continuer sans")},
                    0, [this, end](int answer) {
                        home_view->EndAsking();
                        if (answer != 0) {
                            return end();
                        }
                        home_view->SetMessage(HomeText("Downloading the new version…",
                                                       "Téléchargement de la nouvelle version…"));
                        updater->Download();
                    });
            });
    updater->Check();
}

/// Sets up the MCP menu and status timer, and starts the server if enabled by CLI or setting.
void MainWindow::MaybeStartMcpServer([[maybe_unused]] bool cli_enable,
                                     [[maybe_unused]] std::optional<u16> cli_port,
                                     [[maybe_unused]] bool cli_allow_writes) {
#ifdef YUZU_ENABLE_MCP
    mcp_cli_port = cli_port;
    mcp_cli_allow_writes = cli_allow_writes;
    SetupMcpMenu();
    // Always-on indicator (created in InitializeWidgets; the game status labels only update
    // while a game runs, this one every second).
    connect(&mcp_status_timer, &QTimer::timeout, this, &MainWindow::UpdateMcpStatusLabel);
    mcp_status_timer.start(1000);
    if (cli_enable || Settings::values.enable_mcp_server.GetValue()) {
        StartMcpServer();
    }
    UpdateMcpMenu();
#endif
}

#ifdef YUZU_ENABLE_MCP
/// Creates the host and server from the settings and starts it, keeping any error for the UI.
void MainWindow::StartMcpServer() {
    if (mcp_server || mcp_stopping) {
        return;
    }
    Mcp::ServerConfig mcp_config;
    mcp_config.port = mcp_cli_port.value_or(Settings::values.mcp_port.GetValue());
    mcp_config.allow_writes = mcp_cli_allow_writes || Settings::values.mcp_allow_writes.GetValue();
    mcp_config.bearer_token = Settings::values.mcp_token.GetValue();

    if (!mcp_host) {
        mcp_host = std::make_unique<QtMcpHost>(*this);
        connect(
            this, &MainWindow::statsUpdated, this,
            [this](const Core::PerfStatsResults& results, const VideoCore::ShaderNotify& shaders) {
                if (mcp_host) {
                    mcp_host->OnStatsUpdated(results, shaders);
                }
            });
    }
    mcp_server = std::make_unique<Mcp::Server>(*QtCommon::system, *mcp_host, mcp_config);
    if (const std::string error = mcp_server->Start(); !error.empty()) {
        mcp_last_error = error;
        mcp_server.reset();
        statusBar()->showMessage(
            tr("MCP server failed to start: %1").arg(QString::fromStdString(error)), 15000);
        return;
    }
    mcp_last_error.clear();
}

/// Stops the server on a helper thread while this thread keeps processing events.
void MainWindow::StopMcpServer() {
    if (!mcp_server) {
        return;
    }
    // Stopping waits for in-flight requests, and some of those (pause, boot, TAS...) wait for
    // this GUI thread: stop on a helper thread and keep handling events until it is done.
    // The member is cleared here first, so the events handled meanwhile see no server.
    std::unique_ptr<Mcp::Server> stopping = std::move(mcp_server);
    mcp_stopping = true;
    std::atomic<bool> done{false};
    std::thread stopper{[&stopping, &done] {
        stopping.reset();
        done = true;
    }};
    while (!done) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
    stopper.join();
    mcp_stopping = false;
}

/// Applies MCP settings changed in the configuration dialog to the running server.
void MainWindow::ApplyMcpSettings(bool old_enabled, u16 old_port, const std::string& old_token,
                                  bool old_writes) {
    const bool enabled = Settings::values.enable_mcp_server.GetValue();
    const bool port_changed = Settings::values.mcp_port.GetValue() != old_port;
    const bool token_changed = Settings::values.mcp_token.GetValue() != old_token;
    if (port_changed) {
        mcp_cli_port.reset(); // the settings page wins over --mcp-port
    }
    if (Settings::values.mcp_allow_writes.GetValue() != old_writes) {
        mcp_cli_allow_writes = false;
        if (mcp_server) {
            mcp_server->SetWritesAllowed(Settings::values.mcp_allow_writes.GetValue());
        }
    }
    if (old_enabled && !enabled) {
        StopMcpServer();
    } else if (!old_enabled && enabled) {
        StartMcpServer();
    } else if ((mcp_server || (enabled && !mcp_last_error.empty())) &&
               (port_changed || token_changed)) {
        // Port and token are fixed while serving: restart with the new ones. Also retries a start
        // that failed (e.g. port in use) once the port or token was changed.
        StopMcpServer();
        StartMcpServer();
    }
    UpdateMcpMenu();
    UpdateMcpStatusLabel();
}

/// Builds the Tools > MCP Server menu once: enable, writes, routes, dashboard and copy actions.
void MainWindow::SetupMcpMenu() {
    if (mcp_menu) {
        return;
    }
    ui->menu_Tools->addSeparator();
    mcp_menu = ui->menu_Tools->addMenu(tr("MCP Server"));
    mcp_status_action = mcp_menu->addAction(QString{});
    mcp_status_action->setEnabled(false);
    mcp_menu->addSeparator();

    mcp_enable_action = mcp_menu->addAction(tr("Enabled"));
    mcp_enable_action->setCheckable(true);
    connect(mcp_enable_action, &QAction::toggled, this, [this](bool enabled) {
        Settings::values.enable_mcp_server.SetValue(enabled);
        if (enabled) {
            StartMcpServer();
        } else {
            StopMcpServer();
        }
        UpdateMcpMenu();
    });

    mcp_writes_action = mcp_menu->addAction(tr("Allow Writes (input, memory, settings)"));
    mcp_writes_action->setCheckable(true);
    connect(mcp_writes_action, &QAction::toggled, this, [this](bool allowed) {
        // --mcp-allow-writes only sets the starting state: the menu overrides it.
        mcp_cli_allow_writes = false;
        Settings::values.mcp_allow_writes.SetValue(allowed);
        if (mcp_server) {
            mcp_server->SetWritesAllowed(allowed);
        }
        UpdateMcpMenu();
    });

    mcp_debug_server_action = mcp_menu->addAction(tr("Start Debug Session Automatically"));
    mcp_debug_server_action->setCheckable(true);
    mcp_debug_server_action->setToolTip(
        tr("Starts the NX2 debug server with each game (applies at the next game start)."));
    connect(mcp_debug_server_action, &QAction::toggled, this, [this](bool enabled) {
        Settings::values.mcp_debug_server.SetValue(enabled);
        if (emulation_running) {
            statusBar()->showMessage(tr("The debug session setting applies at the next game start."),
                                     5000);
        }
    });

    mcp_menu->addSeparator();
    mcp_routes_menu = mcp_menu->addMenu(tr("Routes"));
    connect(mcp_routes_menu, &QMenu::aboutToShow, this, &MainWindow::PopulateMcpRoutesMenu);

    mcp_menu->addSeparator();
    const auto url = [this] {
        const u16 port = mcp_cli_port.value_or(Settings::values.mcp_port.GetValue());
        return QStringLiteral("http://127.0.0.1:%1/mcp").arg(port);
    };
    connect(mcp_menu->addAction(tr("Open Dashboard")), &QAction::triggered, this, [this] {
        const u16 port = mcp_cli_port.value_or(Settings::values.mcp_port.GetValue());
        QDesktopServices::openUrl(QUrl{QStringLiteral("http://127.0.0.1:%1/").arg(port)});
    });
    connect(mcp_menu->addAction(tr("Copy Connection URL")), &QAction::triggered, this,
            [url] { QGuiApplication::clipboard()->setText(url()); });
    connect(mcp_menu->addAction(tr("Copy Claude Code Command")), &QAction::triggered, this, [url] {
        QGuiApplication::clipboard()->setText(
            QStringLiteral("claude mcp add --transport http eglantine %1").arg(url()));
    });
}

/// Syncs the MCP menu checkboxes and status text with the server state.
void MainWindow::UpdateMcpMenu() {
    if (!mcp_menu) {
        return;
    }
    const QSignalBlocker block_enable{mcp_enable_action};
    const QSignalBlocker block_writes{mcp_writes_action};
    const QSignalBlocker block_debug_server{mcp_debug_server_action};
    mcp_debug_server_action->setChecked(Settings::values.mcp_debug_server.GetValue());
    mcp_enable_action->setChecked(mcp_server != nullptr);
    mcp_writes_action->setChecked(mcp_cli_allow_writes ||
                                  Settings::values.mcp_allow_writes.GetValue());
    if (mcp_server) {
        mcp_status_action->setText(
            tr("Listening on %1").arg(QString::fromStdString(mcp_server->Url())));
    } else if (!mcp_last_error.empty()) {
        mcp_status_action->setText(tr("Failed: %1").arg(QString::fromStdString(mcp_last_error)));
    } else {
        mcp_status_action->setText(tr("Stopped"));
    }
    UpdateMcpStatusLabel();
}

/// Rebuilt each time the menu opens. Calls the route tools through Server::CallTool on the GUI
/// thread, so those tools must not wait on this thread.
void MainWindow::PopulateMcpRoutesMenu() {
    mcp_routes_menu->clear();
    const auto disabled = [this](const QString& text) {
        mcp_routes_menu->addAction(text)->setEnabled(false);
    };
    const auto open_folder = [this] {
        connect(
            mcp_routes_menu->addAction(tr("Open Routes Folder")), &QAction::triggered, this, [] {
                const auto dir =
                    Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "mcp" / "routes";
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                QDesktopServices::openUrl(
                    QUrl::fromLocalFile(QString::fromStdString(Common::FS::PathToUTF8String(dir))));
            });
    };
    if (!mcp_server) {
        disabled(tr("The MCP server is off"));
        return;
    }
    if (!emulation_running) {
        disabled(tr("Start a game to record or run its routes"));
        mcp_routes_menu->addSeparator();
        open_folder();
        return;
    }
    const auto activity = mcp_server->GetSummary().activity;
    const auto show_error = [this](const Mcp::ToolResult& r) {
        if (r.is_error && !r.content.empty()) {
            QMessageBox::warning(this, tr("Routes"),
                                 QString::fromStdString(r.content[0].value("text", "")));
            return true;
        }
        return false;
    };
    // The server can be stopped while this menu is open.
    const auto call = [this](const std::string& tool, const Mcp::json& args) {
        return mcp_server ? mcp_server->CallTool(tool, args)
                          : Mcp::ToolResult::Error("The MCP server is off.");
    };

    if (activity.recording) {
        connect(mcp_routes_menu->addAction(
                    tr("Stop Recording \"%1\"").arg(QString::fromStdString(activity.record_name))),
                &QAction::triggered, this, [this, show_error, call] {
                    const auto r = call("route_record_stop", Mcp::json::object());
                    if (show_error(r) || !r.structured) {
                        return;
                    }
                    const auto& s = *r.structured;
                    QStringList lines;
                    for (const auto& step : s.value("steps", Mcp::json::array())) {
                        lines << QString::fromStdString(step.get<std::string>());
                    }
                    QMessageBox::information(
                        this, tr("Route saved"),
                        tr("Saved \"%1\": %2 checkpoints, %3 timed steps.\n\n%4")
                            .arg(QString::fromStdString(s.value("route", "")))
                            .arg(s.value("checkpoints", 0))
                            .arg(s.value("timed_steps", 0))
                            .arg(lines.join(QStringLiteral("\n"))));
                });
    } else {
        connect(mcp_routes_menu->addAction(tr("Record New Route...")), &QAction::triggered, this,
                [this, show_error, call] {
                    bool ok = false;
                    const QString name =
                        QInputDialog::getText(
                            this, tr("Record Route"),
                            tr("Route name (e.g. to_gameplay). Pause briefly on each screen before "
                               "pressing; stop from this menu when done:"),
                            QLineEdit::Normal, QStringLiteral("to_gameplay"), &ok)
                            .trimmed();
                    if (!ok || name.isEmpty()) {
                        return;
                    }
                    const auto r = call("route_record_start", {{"name", name.toStdString()}});
                    if (!show_error(r)) {
                        statusBar()->showMessage(
                            tr("Recording route \"%1\"... stop it in Tools > MCP Server > Routes")
                                .arg(name),
                            8000);
                    }
                });
    }
    if (activity.route_state == "running") {
        connect(mcp_routes_menu->addAction(
                    tr("Stop Route \"%1\"").arg(QString::fromStdString(activity.route))),
                &QAction::triggered, this, [call] { call("route_stop", Mcp::json::object()); });
    }

    mcp_routes_menu->addSeparator();
    const auto list = mcp_server->CallTool("route_list", {{"summary", true}});
    const auto routes =
        list.structured ? list.structured->value("routes", Mcp::json::array()) : Mcp::json::array();
    if (routes.empty()) {
        disabled(tr("No routes for this game yet"));
    }
    for (const auto& route : routes) {
        const std::string name = route.value("name", "");
        const QString qname = QString::fromStdString(name);
        auto* sub = mcp_routes_menu->addMenu(
            tr("%1 (%2 steps%3)")
                .arg(qname)
                .arg(route.value("step_count", 0))
                .arg(route.value("recorded", false) ? tr(", recorded") : QString{}));
        connect(sub->addAction(tr("Run")), &QAction::triggered, this, [name, show_error, call] {
            show_error(
                call("route_run", {{"name", name}, {"background", true}, {"screenshot", false}}));
        });
        connect(sub->addAction(tr("Delete...")), &QAction::triggered, this,
                [this, name, qname, call] {
                    if (QMessageBox::question(this, tr("Delete Route"),
                                              tr("Delete the route \"%1\"?").arg(qname)) ==
                        QMessageBox::Yes) {
                        call("route_list", {{"remove", name}, {"summary", true}});
                    }
                });
    }
    mcp_routes_menu->addSeparator();
    open_folder();
}

/// Refreshes the status bar MCP indicator: clients, recording, route and last tool call.
void MainWindow::UpdateMcpStatusLabel() {
    if (!mcp_status_label) {
        return;
    }
    // Shown only while the server runs, or when it was turned on but could not start.
    if (!mcp_server) {
        mcp_status_label->setVisible(!mcp_last_error.empty());
        mcp_status_label->setText(tr("MCP failed"));
        mcp_status_label->setStyleSheet(QStringLiteral("color: #e05555;"));
        mcp_status_label->setToolTip(QString::fromStdString(mcp_last_error));
        return;
    }
    mcp_status_label->setVisible(true);
    const auto s = mcp_server->GetSummary();
    const auto& a = s.activity;
    const auto idle_s = a.tool_calls == 0 ? -1
                                          : std::chrono::duration_cast<std::chrono::seconds>(
                                                std::chrono::steady_clock::now() - a.last_tool_time)
                                                .count();
    const bool active = idle_s >= 0 && idle_s < 10;

    QStringList parts;
    parts << QStringLiteral("MCP :%1").arg(mcp_server->Config().port);
    if (!s.controller.empty()) {
        parts << tr("agent: %1").arg(QString::fromStdString(s.controller));
    } else if (s.sessions > 0) {
        parts << tr("%n client(s)", "", static_cast<int>(s.sessions));
    }
    if (a.recording) {
        parts << tr("REC %1 (%2 frames, %3 checkpoints)")
                     .arg(QString::fromStdString(a.record_name))
                     .arg(a.record_frames)
                     .arg(a.record_checkpoints);
    }
    // A finished route stays visible for 30 s, then the indicator goes back to idle.
    const bool route_recent =
        a.route_state == "running" ||
        std::chrono::steady_clock::now() - a.route_changed < std::chrono::seconds{30};
    if (!a.route.empty() && !a.route_state.empty() && route_recent) {
        parts << tr("route %1 %2/%3 %4")
                     .arg(QString::fromStdString(a.route))
                     .arg(a.route_step)
                     .arg(a.route_total)
                     .arg(QString::fromStdString(a.route_state));
    }
    if (active) {
        parts << tr("last: %1").arg(QString::fromStdString(a.last_tool));
    }
    mcp_status_label->setText(parts.join(QStringLiteral(" · ")));
    // Red while recording, accent while an agent is acting, plain when idle.
    mcp_status_label->setStyleSheet(a.recording ? QStringLiteral("color: #e05555;")
                                    : active    ? QStringLiteral("color: #4aa3ff;")
                                                : QString{});
    QString tip = tr("MCP server %1\nClients: %2\nWrites: %3\nControl: %4\nTool calls: %5")
                      .arg(QString::fromStdString(s.url))
                      .arg(s.sessions)
                      .arg(s.writes ? tr("allowed") : tr("off"))
                      .arg(s.controller.empty() ? tr("free") : QString::fromStdString(s.controller))
                      .arg(a.tool_calls);
    if (idle_s >= 0) {
        tip +=
            tr("\nLast call: %1 (%2 s ago)").arg(QString::fromStdString(a.last_tool)).arg(idle_s);
    }
    if (!a.route_detail.empty()) {
        tip += QStringLiteral("\n") + QString::fromStdString(a.route_detail);
    }
    tip += tr("\nDashboard: %1").arg(QString::fromStdString(s.url.substr(0, s.url.size() - 3)));
    // Tooltips auto-detect rich text; the agent/route/tool names in here come from MCP clients.
    tip.replace(QLatin1Char('<'), QStringLiteral("\u2039"));
    mcp_status_label->setToolTip(tip);
}
#endif

/// Cancels pending work, releases the MCP server and frees the render window.
MainWindow::~MainWindow() {
    if (nup_cancel) {
        nup_cancel->store(true);
    }
    nup_watcher.waitForFinished();
#ifdef YUZU_ENABLE_MCP
    // Normally stopped in closeEvent already; this is the fallback.
    mcp_server.reset();
    mcp_host.reset();
#endif
#ifdef __APPLE__
    AllowOSSleep();
#endif

    // will get automatically deleted otherwise
    if (render_window->parent() == nullptr) {
        delete render_window;
    }

#ifdef __unix__
    ::close(sig_interrupt_fds[0]);
    ::close(sig_interrupt_fds[1]);
#endif
}

void MainWindow::AmiiboSettingsShowDialog(const Core::Frontend::CabinetParameters& parameters,
                                          std::shared_ptr<Service::NFC::NfcDevice> nfp_device) {
    cabinet_applet =
        new QtAmiiboSettingsDialog(this, parameters, input_subsystem.get(), nfp_device);
    SCOPE_EXIT {
        cabinet_applet->deleteLater();
        cabinet_applet = nullptr;
    };

    cabinet_applet->setWindowFlags(Qt::Dialog | Qt::CustomizeWindowHint | Qt::WindowStaysOnTopHint |
                                   Qt::WindowTitleHint | Qt::WindowSystemMenuHint);
    cabinet_applet->setWindowModality(Qt::WindowModal);

    if (cabinet_applet->exec() == QDialog::Rejected) {
        emit AmiiboSettingsFinished(false, {});
        return;
    }

    emit AmiiboSettingsFinished(true, cabinet_applet->GetName());
}

void MainWindow::AmiiboSettingsRequestExit() {
    if (cabinet_applet) {
        cabinet_applet->reject();
    }
}

void MainWindow::ControllerSelectorReconfigureControllers(
    const Core::Frontend::ControllerParameters& parameters) {
    controller_applet =
        new QtControllerSelectorDialog(this, parameters, input_subsystem.get(), *QtCommon::system);
    SCOPE_EXIT {
        controller_applet->deleteLater();
        controller_applet = nullptr;
    };

    controller_applet->setWindowFlags(Qt::Dialog | Qt::CustomizeWindowHint |
                                      Qt::WindowStaysOnTopHint | Qt::WindowTitleHint |
                                      Qt::WindowSystemMenuHint);
    controller_applet->setWindowModality(Qt::WindowModal);
    bool is_success = controller_applet->exec() != QDialog::Rejected;

    // Don't forget to apply settings.
    QtCommon::system->HIDCore().DisableAllControllerConfiguration();
    QtCommon::system->ApplySettings();
    config->SaveAllValues();

    UpdateStatusButtons();

    emit ControllerSelectorReconfigureFinished(is_success);
}

void MainWindow::ControllerSelectorRequestExit() {
    if (controller_applet) {
        controller_applet->reject();
    }
}

void MainWindow::ProfileSelectorSelectProfile(
    const Core::Frontend::ProfileSelectParameters& parameters) {
    profile_select_applet = new QtProfileSelectionDialog(*QtCommon::system, this, parameters);
    SCOPE_EXIT {
        profile_select_applet->deleteLater();
        profile_select_applet = nullptr;
    };

    profile_select_applet->setWindowFlags(Qt::Dialog | Qt::CustomizeWindowHint |
                                          Qt::WindowStaysOnTopHint | Qt::WindowTitleHint |
                                          Qt::WindowSystemMenuHint | Qt::WindowCloseButtonHint);
    profile_select_applet->setWindowModality(Qt::WindowModal);
    if (profile_select_applet->exec() == QDialog::Rejected) {
        emit ProfileSelectorFinishedSelection(std::nullopt);
        return;
    }

    const auto uuid = QtCommon::system->GetProfileManager().GetUser(
        static_cast<std::size_t>(profile_select_applet->GetIndex()));
    if (!uuid.has_value()) {
        emit ProfileSelectorFinishedSelection(std::nullopt);
        return;
    }

    emit ProfileSelectorFinishedSelection(uuid);
}

void MainWindow::ProfileSelectorRequestExit() {
    if (profile_select_applet) {
        profile_select_applet->reject();
    }
}

void MainWindow::SoftwareKeyboardInitialize(
    bool is_inline, Core::Frontend::KeyboardInitializeParameters initialize_parameters) {
    if (software_keyboard) {
        LOG_ERROR(Frontend, "The software keyboard is already initialized!");
        return;
    }

    software_keyboard = new QtSoftwareKeyboardDialog(render_window, *QtCommon::system, is_inline,
                                                     std::move(initialize_parameters));

    if (is_inline) {
        connect(
            software_keyboard, &QtSoftwareKeyboardDialog::SubmitInlineText, this,
            [this](Service::AM::Frontend::SwkbdReplyType reply_type, std::u16string submitted_text,
                   s32 cursor_position) {
                emit SoftwareKeyboardSubmitInlineText(reply_type, submitted_text, cursor_position);
            },
            Qt::QueuedConnection);
    } else {
        connect(
            software_keyboard, &QtSoftwareKeyboardDialog::SubmitNormalText, this,
            [this](Service::AM::Frontend::SwkbdResult result, std::u16string submitted_text,
                   bool confirmed) {
                emit SoftwareKeyboardSubmitNormalText(result, submitted_text, confirmed);
            },
            Qt::QueuedConnection);
    }
}

void MainWindow::SoftwareKeyboardShowNormal() {
    if (!software_keyboard) {
        LOG_ERROR(Frontend, "The software keyboard is not initialized!");
        return;
    }

    const auto& layout = render_window->GetFramebufferLayout();

    const auto x = layout.screen.left;
    const auto y = layout.screen.top;
    const auto w = layout.screen.GetWidth();
    const auto h = layout.screen.GetHeight();
    const auto scale_ratio = devicePixelRatioF();

    software_keyboard->ShowNormalKeyboard(render_window->mapToGlobal(QPoint(x, y) / scale_ratio),
                                          QSize(w, h) / scale_ratio);
}

void MainWindow::SoftwareKeyboardShowTextCheck(
    Service::AM::Frontend::SwkbdTextCheckResult text_check_result,
    std::u16string text_check_message) {
    if (!software_keyboard) {
        LOG_ERROR(Frontend, "The software keyboard is not initialized!");
        return;
    }

    software_keyboard->ShowTextCheckDialog(text_check_result, text_check_message);
}

void MainWindow::SoftwareKeyboardShowInline(
    Core::Frontend::InlineAppearParameters appear_parameters) {
    if (!software_keyboard) {
        LOG_ERROR(Frontend, "The software keyboard is not initialized!");
        return;
    }

    const auto& layout = render_window->GetFramebufferLayout();

    const auto x =
        static_cast<int>(layout.screen.left + (0.5f * layout.screen.GetWidth() *
                                               ((2.0f * appear_parameters.key_top_translate_x) +
                                                (1.0f - appear_parameters.key_top_scale_x))));
    const auto y =
        static_cast<int>(layout.screen.top + (layout.screen.GetHeight() *
                                              ((2.0f * appear_parameters.key_top_translate_y) +
                                               (1.0f - appear_parameters.key_top_scale_y))));
    const auto w = static_cast<int>(layout.screen.GetWidth() * appear_parameters.key_top_scale_x);
    const auto h = static_cast<int>(layout.screen.GetHeight() * appear_parameters.key_top_scale_y);
    const auto scale_ratio = devicePixelRatioF();

    software_keyboard->ShowInlineKeyboard(std::move(appear_parameters),
                                          render_window->mapToGlobal(QPoint(x, y) / scale_ratio),
                                          QSize(w, h) / scale_ratio);
}

void MainWindow::SoftwareKeyboardHideInline() {
    if (!software_keyboard) {
        LOG_ERROR(Frontend, "The software keyboard is not initialized!");
        return;
    }

    software_keyboard->HideInlineKeyboard();
}

void MainWindow::SoftwareKeyboardInlineTextChanged(
    Core::Frontend::InlineTextParameters text_parameters) {
    if (!software_keyboard) {
        LOG_ERROR(Frontend, "The software keyboard is not initialized!");
        return;
    }

    software_keyboard->InlineTextChanged(std::move(text_parameters));
}

void MainWindow::SoftwareKeyboardExit() {
    if (!software_keyboard) {
        return;
    }

    software_keyboard->ExitKeyboard();

    software_keyboard = nullptr;
}

void MainWindow::WebBrowserOpenWebPage(const std::string& main_url,
                                       const std::string& additional_args, bool is_local) {
#ifdef YUZU_USE_QT_WEB_ENGINE

    // Raw input breaks with the web applet, Disable web applets if enabled
    if (Settings::values.disable_web_applet || Settings::values.enable_raw_input) {
        emit WebBrowserClosed(Service::AM::Frontend::WebExitReason::WindowClosed,
                              "http://localhost/");
        return;
    }

    web_applet = new QtNXWebEngineView(this, *QtCommon::system, input_subsystem.get());

    ui->action_Pause->setEnabled(false);
    ui->action_Restart->setEnabled(false);
    ui->action_Stop->setEnabled(false);

    {
        QProgressDialog loading_progress(this);
        loading_progress.setLabelText(tr("Loading Web Applet..."));
        loading_progress.setRange(0, 3);
        loading_progress.setValue(0);

        if (is_local && !Common::FS::Exists(main_url)) {
            loading_progress.show();

            auto future = QtConcurrent::run([this] { emit WebBrowserExtractOfflineRomFS(); });

            while (!future.isFinished()) {
                QCoreApplication::processEvents();

                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        loading_progress.setValue(1);

        if (is_local) {
            web_applet->LoadLocalWebPage(main_url, additional_args);
        } else {
            web_applet->LoadExternalWebPage(main_url, additional_args);
        }

        if (render_window->IsLoadingComplete()) {
            render_window->hide();
        }

        const auto& layout = render_window->GetFramebufferLayout();
        const auto scale_ratio = devicePixelRatioF();
        web_applet->resize(layout.screen.GetWidth() / scale_ratio,
                           layout.screen.GetHeight() / scale_ratio);
        web_applet->move(layout.screen.left / scale_ratio,
                         (layout.screen.top / scale_ratio));
        web_applet->setZoomFactor(static_cast<qreal>(layout.screen.GetWidth() / scale_ratio) /
                                  static_cast<qreal>(Layout::ScreenUndocked::Width));

        web_applet->setFocus();
        web_applet->show();

        loading_progress.setValue(2);

        QCoreApplication::processEvents();

        loading_progress.setValue(3);
    }

    bool exit_check = false;

    // TODO (Morph): Remove this
    QAction* exit_action = new QAction(tr("Disable Web Applet"), this);
    connect(exit_action, &QAction::triggered, this, [this] {
        const auto result = QMessageBox::warning(
            this, tr("Disable Web Applet"),
            tr("Disabling the web applet can lead to undefined behavior and should only be used "
               "with Super Mario 3D All-Stars. Are you sure you want to disable the web "
               "applet?\n(This can be re-enabled in the Debug settings.)"),
            QMessageBox::Yes | QMessageBox::No);
        if (result == QMessageBox::Yes) {
            Settings::values.disable_web_applet = true;
            web_applet->SetFinished(true);
        }
    });
    ui->menubar->addAction(exit_action);

    while (!web_applet->IsFinished()) {
        QCoreApplication::processEvents();

        if (!exit_check) {
            web_applet->page()->runJavaScript(
                QStringLiteral("end_applet;"), [&](const QVariant& variant) {
                    exit_check = false;
                    if (variant.toBool()) {
                        web_applet->SetFinished(true);
                        web_applet->SetExitReason(
                            Service::AM::Frontend::WebExitReason::EndButtonPressed);
                    }
                });

            exit_check = true;
        }

        if (web_applet->GetCurrentURL().contains(QStringLiteral("localhost"))) {
            if (!web_applet->IsFinished()) {
                web_applet->SetFinished(true);
                web_applet->SetExitReason(Service::AM::Frontend::WebExitReason::CallbackURL);
            }

            web_applet->SetLastURL(web_applet->GetCurrentURL().toStdString());
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const auto exit_reason = web_applet->GetExitReason();
    const auto last_url = web_applet->GetLastURL();

    web_applet->hide();

    render_window->setFocus();

    if (render_window->IsLoadingComplete()) {
        render_window->show();
    }

    ui->action_Pause->setEnabled(true);
    ui->action_Restart->setEnabled(true);
    ui->action_Stop->setEnabled(true);

    ui->menubar->removeAction(exit_action);

    QCoreApplication::processEvents();

    emit WebBrowserClosed(exit_reason, last_url);

#else

    // Utilize the same fallback as the default web browser applet.
    emit WebBrowserClosed(Service::AM::Frontend::WebExitReason::WindowClosed, "http://localhost/");

#endif
}

void MainWindow::WebBrowserRequestExit() {
#ifdef YUZU_USE_QT_WEB_ENGINE
    if (web_applet) {
        web_applet->SetExitReason(Service::AM::Frontend::WebExitReason::ExitRequested);
        web_applet->SetFinished(true);
    }
#endif
}

/// The words the console home needs from this file.
static QString HomeText(const char* english, const char* french) {
    const bool in_french = QLocale{}.language() == QLocale::French;
    return QString::fromUtf8(in_french ? french : english);
}

static bool UsesOwnUpscaler();

/// As in the add-ons page of the game's settings.
static std::vector<HomeMenus::Addon> GameAddons(const QString& path, u64 program_id) {
    std::vector<HomeMenus::Addon> addons;
    const auto file = QtCommon::vfs->OpenFile(path.toStdString(), FileSys::OpenMode::Read);
    const auto loader = file ? Loader::GetLoader(*QtCommon::system, file) : nullptr;
    if (loader) {
        const auto content = Loader::AppLoader_NX::ContentForGame(
            QtCommon::system->GetContentProviderUnion(), loader.get());
        const FileSys::PatchManager pm{program_id, QtCommon::system->GetFileSystemController(),
                                       content};
        FileSys::VirtualFile update_raw;
        loader->ReadUpdateRaw(update_raw);
        std::vector<std::pair<u64, u32>> packed;
        loader->ReadAddOnContent(packed);
        const auto& disabled = Settings::values.disabled_addons[program_id];
        bool has_update = false;
        for (const auto& patch : pm.GetPatches(update_raw, packed)) {
            const bool update = patch.type == FileSys::PatchType::Update;
            const std::string key = update && patch.source == FileSys::PatchSource::External &&
                                            patch.numeric_version != 0
                                        ? fmt::format("Update@{}", patch.numeric_version)
                                        : patch.name;
            const bool on = std::ranges::find(disabled, key) == disabled.end() &&
                            !(update && has_update);
            has_update |= update && on;
            addons.push_back({key, QString::fromStdString(patch.name),
                              QString::fromStdString(patch.version), on, update});
        }
    }
    return addons;
}

/// What was tried on each game and came of it (yuzu/home/game_care.h).
static QSettings CareNotes() {
    return QSettings{QString::fromStdString(Common::FS::PathToUTF8String(
                         Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) /
                         "game_care.ini")),
                     QSettings::IniFormat};
}
static bool CareOn() {
    return !CareNotes().value(QStringLiteral("off")).toBool();
}

void MainWindow::InitializeGameCare() {
    using Remedy = GameCare::Remedy;
    namespace Like = Common::Nx2LikeOcarina;
    const auto part = [](Remedy remedy) {
        return remedy == Remedy::QuickReads ? Like::OptimisticReads : Like::BackWait;
    };
    game_care = std::make_unique<GameCare>(GameCare::Hooks{
        .usable =
            [this, part](Remedy remedy) {
                switch (remedy) {
                case Remedy::TwoThreads:
                    return Settings::CurrentProgramIsSwitch2() && Settings::IsGPULevelHigh() &&
                           Settings::values.gpu_accuracy.UsingGlobal();
                case Remedy::QuickReads:
                    return !Like::Has(part(remedy));
                case Remedy::ShortQueue:
                    return Settings::CurrentProgramIsSwitch2() && !Like::Has(part(remedy)) &&
                           running_program_id != Common::GameIds::MarioKartWorldProgramId &&
                           !Common::GameIds::IsMarioParty(running_program_id);
                case Remedy::LighterFsr:
                    return Settings::values.nx2_screen_fsr.GetValue() == 2 &&
                           !Common::UpscalerStatus::GetScreen().name.empty();
                case Remedy::OwnRate:
                    return Settings::values.nx2_frame_rate.GetValue() !=
                           Common::FrameRateModes::Game;
                }
                return false;
            },
        .set =
            [this, part](Remedy remedy, bool on) {
                switch (remedy) {
                case Remedy::TwoThreads:
                    Common::TwoGpuThreads::on = on;
                    return;
                case Remedy::QuickReads:
                case Remedy::ShortQueue:
                    if (on) {
                        Like::learned.fetch_or(part(remedy));
                    } else {
                        Like::learned.fetch_and(~static_cast<u32>(part(remedy)));
                    }
                    return;
                case Remedy::LighterFsr:
                    KeepForGame(Settings::values.nx2_screen_fsr);
                    Settings::values.nx2_screen_fsr.SetValue(on ? 1U : 2U);
                    break;
                case Remedy::OwnRate: {
                    static u32 before = 0;
                    auto& rate = Settings::values.nx2_frame_rate;
                    if (on) {
                        before = rate.GetValue();
                    }
                    KeepForGame(rate);
                    rate.SetValue(on ? static_cast<u32>(Common::FrameRateModes::Game) : before);
                    FollowFrameRate(running_program_id, rate.GetValue());
                    break;
                }
                }
                StoreGameChoices();
                UpdateGameBar();
            },
        .read =
            [](const std::string& key) {
                return CareNotes().value(QString::fromStdString(key)).toString().toStdString();
            },
        .write =
            [](const std::string& key, const std::string& value) {
                QSettings notes = CareNotes();
                if (value.empty()) {
                    notes.remove(QString::fromStdString(key));
                } else {
                    notes.setValue(QString::fromStdString(key), QString::fromStdString(value));
                }
                notes.sync();
            },
        .kept =
            [this](Remedy remedy, double before, double after) {
                home_menus->Say(
                    HomeText("Game adjusted by itself", "Jeu ajusté automatiquement"),
                    remedy == Remedy::OwnRate
                        ? HomeText("Too heavy here: back to the game's own frames a second",
                                   "Trop lourd ici : retour aux images par seconde du jeu")
                        : HomeText("%1 → %2 frames a second", "%1 → %2 images par seconde")
                              .arg(std::lround(before))
                              .arg(std::lround(after)));
            },
    });
}

void MainWindow::LookAfterGame(const Core::PerfStatsResults& results, int shaders_building) {
    namespace Modes = Common::FrameRateModes;
    static u64 traps_told = 0;
    static int since_told = 0;
    if (const u64 traps = Common::GameTrouble::traps.load(std::memory_order_relaxed);
        traps != traps_told && ++since_told >= 20) {
        LOG_WARNING(Frontend, "The game met {} more of its own \"this can't be\" stops",
                    traps - traps_told);
        traps_told = traps;
        since_told = 0;
    }
    const u32 mode = Modes::Current(running_program_id);
    const u32 own = Modes::patched.load(std::memory_order_relaxed)
                        ? static_cast<u32>(Modes::Thirty)
                        : Modes::game_rate.load(std::memory_order_relaxed);
    game_care->Look({
        .fps = results.average_game_fps,
        .rate = mode != Modes::Game ? mode : own,
        .own_rate = own,
        .read_wait_us = Common::GameTrouble::read_wait_us.load(std::memory_order_relaxed),
        .still = home_over_game || shaders_building > 0 || loading_screen->isVisible() ||
                 !QtCommon::emu_thread->IsRunning() ||
                 !Settings::values.use_speed_limit.GetValue() ||
                 Settings::values.current_speed_mode.GetValue() != Settings::SpeedMode::Standard ||
                 VideoCommon::ShaderWarm::CurrentPrecompile().mode.load() !=
                     VideoCommon::ShaderWarm::PrecompileMode::None,
    });
}

/// A window the system holds for maximized and that is smaller than the screen all the same: seen
/// at the start, 1440x810 in a corner of a screen of 2560x1440.
void MainWindow::FitMaximized() {
    const auto wrong = [this] {
        const QScreen* const on = screen();
        return on != nullptr && isVisible() && isMaximized() && !isFullScreen() &&
               (windowFlags() & Qt::FramelessWindowHint) == 0 &&
               (width() < on->availableGeometry().width() * 9 / 10 ||
                height() < on->availableGeometry().height() * 8 / 10);
    };
    if (!wrong() || fits >= 3) {
        return;
    }
    QTimer::singleShot(150, this, [this, wrong] {
        if (!wrong() || fits >= 3) {
            return;
        }
        ++fits;
        LOG_WARNING(Frontend, "Maximized window of {}x{}: made again at the screen's size", width(),
                    height());
        showNormal();
        showMaximized();
    });
}

void MainWindow::Veil(bool on) {
    veiled = on;
#ifdef _WIN32
    const BOOL cloak = on ? TRUE : FALSE;
    constexpr DWORD Cloak = 13; // DWMWA_CLOAK
    DwmSetWindowAttribute(reinterpret_cast<HWND>(winId()), Cloak, &cloak, sizeof(cloak));
#endif
}

void MainWindow::LiftVeil() {
    if (!veiled || close_pending) {
        return;
    }
    const QScreen* const on = screen();
    if (on != nullptr && isMaximized() && !isFullScreen() &&
        (windowFlags() & Qt::FramelessWindowHint) == 0 &&
        (width() < on->availableGeometry().width() * 9 / 10 ||
         height() < on->availableGeometry().height() * 8 / 10)) {
        // The system gives it the screen's size a little later: seen then.
        if (++veil_waits < 40) {
            QTimer::singleShot(25, this, &MainWindow::LiftVeil);
            return;
        }
    }
    ui->horizontalLayout->activate();
    if (home_view->isVisible()) {
        home_view->repaint();
    }
#ifdef _WIN32
    DwmFlush();
#endif
    Veil(false);
    LOG_INFO(Frontend, "Window in sight: {}x{}, home {}x{}, {} waits", width(), height(),
             home_view->width(), home_view->height(), veil_waits);
}

/// The home comes over the last picture of the game, which goes only then: the window was empty
/// between the two.
void MainWindow::HomeOverStoppedGame() {
    if (close_pending) {
        Veil(true); // The game was all there was to see: no home for the blink of an eye
    }
    if (ui->action_Single_Window_Mode->isChecked() && !close_pending) {
        ui->horizontalLayout->setEnabled(false);
        home_view->setGeometry(ui->centralwidget->rect());
        home_view->show();
        home_view->raise();
        home_view->repaint();
    }
    render_window->hide();
    loading_screen->hide();
    ui->horizontalLayout->setEnabled(true);
    ui->horizontalLayout->activate();
}

void MainWindow::InitializeHome() {
    const auto state = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "home.json";
    first_start = !std::filesystem::exists(state);
    home_view = new HomeView(QString::fromUtf8(ForkVersion), QPixmap{QStringLiteral(":/home/grapes.png")},
                             QString::fromStdString(Common::FS::PathToUTF8String(state)), this);
    home_view->hide();
    ui->horizontalLayout->addWidget(home_view);

    HomeMenus::Hooks hooks;
    hooks.play = [this](const QString& path, u64 id) { PlayFromHome(path, id); };
    hooks.prepare = [this](const QString& path, u64 id) {
        OnGameListPrepareShaderWarm(id, path.toStdString());
    };
    hooks.prepare_all = [this] { PrepareAllGames(); };
    hooks.saves = [this](const QString& path, u64 id) {
        OnGameListOpenFolder(id, GameListOpenTarget::SaveData, path.toStdString());
    };
    hooks.all_game_settings = [this](const QString& path, u64) {
        OnGameListOpenPerGameProperties(path.toStdString());
        FixScaling();
    };
    hooks.forget_shaders = [this](const QString& path, u64 id) {
        OnGameListRemoveFile(id, QtCommon::Game::GameListRemoveTarget::VkShaderCache,
                             path.toStdString());
    };
    hooks.stop_game = [this] {
        home_view->CloseAllPages();
        home_view->SetMessage(HomeText("Closing the game…", "Fermeture du jeu…"));
        home_view->repaint();
        ShutdownGame();
        home_view->SetMessage({});
    };
    hooks.running = [this] { return emulation_running ? running_program_id : u64{0}; };
    hooks.addons = [](const QString& path, u64 id) { return GameAddons(path, id); };
    hooks.set_disabled_addons = [this](u64 id, std::vector<std::string> disabled) {
        Settings::values.disabled_addons[id] = std::move(disabled);
        // The list of the add-ons the game list keeps
        Common::FS::RemoveFile(Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) /
                               "game_list" / fmt::format("{:016X}.pv.txt", id));
        OnSaveConfig();
    };
    home_artwork = new GameArtwork(this);
    const auto icon_changed = [this](u64 id) {
        game_list->UpdateGameIcon(id);
        FillHome();
        home_view->Reload();
    };
    connect(home_artwork, &GameArtwork::IconChanged, this, icon_changed);
    hooks.icon_changed = icon_changed;
    hooks.find_icon = [this](u64 id, const QString& title) {
        QMenu menu(this);
        home_artwork->FillMenu(&menu, false, id, title);
        if (!menu.actions().isEmpty()) { // The first one looks on the web
            menu.actions().front()->trigger();
        }
    };
    hooks.contents = [] {
        const auto* const provider =
            QtCommon::system->GetFileSystemController().GetExternalContentProvider();
        return provider != nullptr ? provider->Summary() : FileSys::ExternalContentSummary{};
    };
    hooks.contents_changed = [this] {
        if (emulation_running || QtCommon::system->IsPoweredOn()) {
            return; // The game reads from them.
        }
        // (The list doesn't look when there is no folder of games yet.)
        QtCommon::system->GetFileSystemController().CreateFactories(*QtCommon::vfs);
        game_list->RefreshExternalContent();
    };
    hooks.games_changed = [this] {
        frame_rate_addons.clear();
        OnGameListRefresh();
    };
    hooks.save = [this] {
        OnSaveConfig();
        ConsoleSettings::Keep();
        StoreGameChoices();
        UpdateStatusButtons();
    };
    hooks.store_for_game = [this] {
        if (emulation_running) {
            QtCommon::system->ApplySettings();
            StoreGameChoices();
            UpdateStatusButtons();
        }
    };
    hooks.toggle_docked = [this] { OnToggleDockedMode(); };
    hooks.fsr_on = [] {
        return UsesOwnUpscaler() ? !Common::UpscalerStatus::UserOff()
                                 : Settings::values.nx2_screen_fsr.GetValue() != 0;
    };
    hooks.set_fsr = [this](bool on) {
        if (on != (UsesOwnUpscaler() ? !Common::UpscalerStatus::UserOff()
                                     : Settings::values.nx2_screen_fsr.GetValue() != 0)) {
            ToggleGameUpscaler();
        }
    };
    hooks.fsr_own = [] { return UsesOwnUpscaler(); };
    hooks.offers_rate = [this](u64 id, u32 mode) { return OffersFrameRate(id, mode); };
    hooks.rate_has_addon = [this](u64 id, u32 mode) {
        return std::ranges::any_of(FrameRateAddons(id),
                                   [mode](const auto& addon) { return addon.first == mode; });
    };
    rate_patches = new RatePatches(this);
    InitializeGameCare();
    connect(rate_patches, &RatePatches::Changed, this, [this](quint64 id) {
        if (id == running_program_id) {
            FollowRatePatch(id, Settings::values.nx2_frame_rate.GetValue());
        }
        home_view->Reload();
        UpdateGameBar();
    });
    hooks.rate_patch = [this](u64 id) {
        using Patch = HomeMenus::Hooks::RatePatch;
        const bool runs = emulation_running && id == running_program_id;
        if (runs && Common::FrameRateModes::patched) {
            return Patch::InUse;
        }
        switch (rate_patches->Of(id)) {
        case RatePatches::State::Looking:
            return Patch::Looking;
        case RatePatches::State::None:
            return Patch::None;
        case RatePatches::State::Failed:
            return Patch::Failed;
        case RatePatches::State::There:
            return runs && !RatePatchFits(id) ? Patch::OtherVersion : Patch::There;
        default:
            return Patch::Unknown;
        }
    };
    hooks.rate_chosen = [this](u64 id, u32 mode) {
        FollowFrameRate(id, mode);
        UpdateGameBar();
    };
    hooks.care = [] { return CareOn(); };
    hooks.set_care = [](bool on) {
        CareNotes().setValue(QStringLiteral("off"), !on);
    };
    hooks.fullscreen = [this] { return ui->action_Fullscreen->isChecked(); };
    hooks.set_fullscreen = [this](bool on) {
        if (ui->action_Fullscreen->isChecked() != on) {
            ui->action_Fullscreen->setChecked(on);
            ToggleFullscreen();
        }
    };
    hooks.overlay = [this] { return ui->action_Show_Performance_Overlay->isChecked(); };
    hooks.set_overlay = [this](bool on) {
        ui->action_Show_Performance_Overlay->setChecked(on);
        OnTogglePerfOverlay();
    };
    hooks.set_discord = [this](bool on) { SetDiscordEnabled(on); };
    hooks.screenshots = [](const HomeView::Game& game) {
        const QString folder = ScreenshotFolder(game.title, game.program_id);
        QDir{}.mkpath(folder);
        QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
    };
    hooks.install = [this](const QString& file) { InstallFiles({file}); };
    hooks.firmware = [this] { OnInstallFirmware(); };
    hooks.keys = [this] { OnInstallDecryptionKeys(); };
    hooks.old_keys = [this] { return firmware_unreadable; };
    hooks.all_settings = [this] {
        OnConfigure();
        FixScaling();
        UpdateStatusButtons();
        home_view->Reload();
    };
    hooks.about = [this] { OnAbout(); };
    hooks.shortcuts_changed = [this] {
        InitializeHotkeys();
        config->SaveAllValues();
    };
    hooks.use_shortcuts = [this](bool on) {
        auto* const controller =
            QtCommon::system->HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
        for (const auto& it : UISettings::values.shortcuts) {
            hotkey_registry.GetControllerHotkey(it.group, it.name, controller)->SetEnabled(on);
        }
    };
    hooks.logs = [this] { OnOpenLogFolder(); };
    hooks.quit = [this] { close(); };
    hooks.look_for_update = [this] { LookForUpdate(true); };
    hooks.set_language = [this](const QString& language) {
        UISettings::values.home_language = language.toStdString();
        QLocale::setDefault(QLocale{language});
        OnLanguageChanged(QStringLiteral("en"));
        home_view->Reload();
        OnSaveConfig();
    };
    home_menus = new HomeMenus(home_view, *QtCommon::system, input_subsystem.get(),
                               std::move(hooks), this);

    DialogPages::TakeWindows(home_view);
    QtCommon::Frontend::g_picker = [this](const QString& title, const QString& folder,
                                          const QString& filter, bool, QString& chosen) {
        if (!home_view->isVisible()) {
            return false;
        }
        QStringList kinds;
        static const QRegularExpression ending{QStringLiteral("\\*\\.([A-Za-z0-9]+)")};
        for (auto it = ending.globalMatch(filter); it.hasNext();) {
            kinds << it.next().captured(1);
        }
        chosen = home_menus->BrowseNow(title, folder, kinds);
        return true;
    };

    connect(home_view, &HomeView::PlayRequested, this, &MainWindow::PlayFromHome);
    connect(home_view, &HomeView::OptionsRequested, home_menus, &HomeMenus::OpenGame);
    connect(home_view, &HomeView::ConsoleChanged, this, [this](int console) {
        if (!emulation_running) {
            ConsoleSettings::Use(console);
            UpdateStatusButtons();
        }
        AskSwitch1Files();
    });
    const QString kept_in = QString::fromStdString(Common::FS::PathToUTF8String(
        Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir)));
    hub = new Hub(kept_in, this);
    hub->SetName(home_menus->UserName());
    connect(hub, &Hub::Changed, home_view, [this] { home_view->Reload(); });
    connect(hub, &Hub::Asked, home_menus, [this](const QString&, const QString& name) {
        home_menus->Say(name, HomeText("wants to be your friend", "veut être votre ami"));
    });
    connect(hub, &Hub::Invited, home_menus,
            [this](const QString& id, const QString& name, const QString& game) {
                const QString what =
                    game.isEmpty() ? HomeText("invites you to play", "vous invite à jouer")
                                   : HomeText("invites you: %1", "vous invite : %1").arg(game);
                home_menus->Say(name, what);
                if (!home_view->isVisible() || home_view->Asking() || share_view->isVisible()) {
                    return; // It waits on the page of the rooms.
                }
                home_view->Ask(name, what,
                               {HomeText("Join", "Rejoindre"), HomeText("Later", "Plus tard")}, 0,
                               [this, id](int answer) {
                                   home_view->EndAsking();
                                   if (answer == 0) {
                                       hub->Forget(id);
                                       home_menus->JoinTarget({.host = id});
                                   }
                               });
            });
    online = new Online(kept_in, hub, this);
    connect(home_view, &HomeView::OnlineRequested, home_menus,
            [this] { home_menus->OpenOnline(); });
    InitializeShare();
    home_menus->SetOnline(*online, *share, *hub);
    connect(online, &Online::Changed, home_view, [this] {
        home_menus->FollowRoom(false);
        home_view->SetOnline(online->Now() == Online::State::Hosting ||
                             online->Now() == Online::State::Joined ||
                             share->Now() == Share::State::Hosting);
        home_view->Reload();
    });
    connect(online, &Online::Spoke, home_menus,
            [this](const QString& name, const QString& phrase) { home_menus->Say(name, phrase); });
    connect(online, &Online::Came, home_menus, [this](const QString& name) {
        home_menus->Say(name, HomeText("is in the room", "est dans le salon"));
    });
    connect(online, &Online::Gone, home_menus, [this](const QString& name) {
        home_menus->Say(name, HomeText("has left the room", "a quitté le salon"));
    });
    connect(online, &Online::Failed, home_view, [this](const QString& why) {
        home_menus->FollowRoom(true);
        home_view->Ask(HomeText("Play with others", "Jouer à plusieurs"), why,
                       {QStringLiteral("OK")}, 0, [this](int) { home_view->EndAsking(); });
    });
    auto* const controllers = new QTimer(this);
    connect(controllers, &QTimer::timeout, home_menus, [this] {
        home_menus->AssignControllers();
        home_menus->NoticeControllers();
        home_menus->NoticeOnline(Service::Sockets::TakeNintendoOnlineAsked());
    });
    controllers->start(1500);
    connect(home_view, &HomeView::SettingsRequested, home_menus, &HomeMenus::OpenSettings);
    connect(home_view, &HomeView::ControllersRequested, home_menus, &HomeMenus::OpenControllers);
    connect(home_view, &HomeView::QuitRequested, this, [this] {
        home_view->Ask(HomeText("Quit", "Quitter"),
                       HomeText("Close Eglantine?", "Fermer Eglantine ?"),
                       {HomeText("Yes", "Oui"), HomeText("No", "Non")}, 0, [this](int answer) {
                           home_view->EndAsking();
                           if (answer == 0) {
                               close();
                           }
                       });
    });
    connect(home_view, &HomeView::AddFolderRequested, home_menus, &HomeMenus::AddFolder);
    connect(home_view, &HomeView::RefreshRequested, this, &MainWindow::OnGameListRefresh);
    connect(home_view, &HomeView::ResumeRequested, this, &MainWindow::ResumeFromHome);
    connect(game_list, &GameList::PopulatingCompleted, this, &MainWindow::FillHome);

    // EDEN_NX2_WINDOW_SHOTS=1 (tests): this window's picture, every 4 s, in the log folder.
    if (std::getenv("EDEN_NX2_WINDOW_SHOTS") != nullptr) {
        auto* const timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this, count = 0]() mutable {
            const auto file = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) /
                              fmt::format("window_{:02}.png", count++ % 40);
            grab().save(QString::fromStdString(Common::FS::PathToUTF8String(file)));
            constexpr std::array Tour{
                Qt::Key_Settings, Qt::Key_Down,  Qt::Key_Down,   Qt::Key_Down,  Qt::Key_Enter,
                Qt::Key_Escape,   Qt::Key_Down,  Qt::Key_Enter,  Qt::Key_Escape, Qt::Key_Menu,
                Qt::Key_Menu,     Qt::Key_Enter, Qt::Key_Enter,  Qt::Key_Down,  Qt::Key_Down,
                Qt::Key_Down,     Qt::Key_Enter, Qt::Key_Menu,   Qt::Key_Menu,  Qt::Key_Down,
                Qt::Key_Enter,    Qt::Key_Escape, Qt::Key_Down,  Qt::Key_Down,  Qt::Key_Enter,
                Qt::Key_Menu};
            if (std::string_view{std::getenv("EDEN_NX2_WINDOW_SHOTS")} == "tour" && count > 2 &&
                count < 3 + static_cast<int>(Tour.size())) {
                home_view->HandleKey(Tour[count - 3]);
            }
            // "shortcuts": one is changed on the keyboard, then put back; a file is given up; two
            // waits for the controller.
            if (std::string_view{std::getenv("EDEN_NX2_WINDOW_SHOTS")} == "shortcuts") {
                const auto type = [this](int key, Qt::KeyboardModifiers with = {}) {
                    for (const auto kind : {QEvent::KeyPress, QEvent::KeyRelease}) {
                        QCoreApplication::postEvent(home_view, new QKeyEvent(kind, key, with));
                    }
                };
                const auto tell = [] {
                    for (const auto& it : UISettings::values.shortcuts) {
                        if (it.name == "Continue/Pause Emulation" || it.name == "Fullscreen") {
                            LOG_INFO(Frontend, "Shortcut {}: '{}' '{}'", it.name,
                                     it.shortcut.keyseq, it.shortcut.controller_keyseq);
                        }
                    }
                };
                const auto keys = [this](std::initializer_list<int> all) {
                    for (const int key : all) {
                        HandleHomeKey(key);
                    }
                };
                switch (count) {
                case 3:
                    keys({Qt::Key_Menu});
                    break;
                case 4:
                    keys({Qt::Key_Down, Qt::Key_Enter});
                    break;
                case 5:
                    tell();
                    keys({Qt::Key_Enter});
                    break;
                case 6:
                case 8:
                    keys({Qt::Key_Down, Qt::Key_Enter});
                    QTimer::singleShot(1500, this, [type, count] {
                        count == 6 ? type(Qt::Key_F7) : type(Qt::Key_F11);
                    });
                    break;
                case 7:
                case 9: // "No" to the question
                    tell();
                    keys({count == 7 ? Qt::Key_Up : Qt::Key_Enter});
                    break;
                case 10: // As at first
                    keys({Qt::Key_Down, Qt::Key_Down, Qt::Key_Down, Qt::Key_Down, Qt::Key_Down});
                    keys({Qt::Key_Enter});
                    tell();
                    keys({Qt::Key_Up, Qt::Key_Up, Qt::Key_Up, Qt::Key_Up, Qt::Key_Up});
                    break;
                case 11:
                case 14:
                    keys({Qt::Key_Enter});
                    break;
                case 13:
                case 16:
                    tell();
                    break;
                case 17:
                    keys({Qt::Key_Down, Qt::Key_Down, Qt::Key_Down, Qt::Key_Down, Qt::Key_Down});
                    keys({Qt::Key_Enter});
                    tell();
                    keys({Qt::Key_Menu});
                    break;
                case 18:
                    QTimer::singleShot(0, this, [this] {
                        const QString file = home_menus->BrowseNow(
                            QStringLiteral("Fichier (essai)"), QStringLiteral("D:/SWITCH 2"),
                            {QStringLiteral("zip")});
                        LOG_INFO(Frontend, "File: '{}'", file.toStdString());
                    });
                    break;
                case 19:
                    keys({Qt::Key_Menu});
                    LOG_INFO(Frontend, "Pages left: {}", home_view->PageCount());
                    break;
                case 20:
                    QTimer::singleShot(0, this, [this] {
                        bool ok = false;
                        const QString text = QInputDialog::getText(
                            this, QStringLiteral("Texte (essai)"), QStringLiteral("Nom :"),
                            QLineEdit::Normal, QStringLiteral("abc"), &ok);
                        LOG_ERROR(Frontend, "Test, text: '{}' {}", text.toStdString(), ok);
                    });
                    break;
                case 21: // OK
                    keys({Qt::Key_Enter});
                    break;
                case 22:
                    QTimer::singleShot(0, this, [this] {
                        bool ok = false;
                        const QString item = QInputDialog::getItem(
                            this, QStringLiteral("Choix (essai)"), QStringLiteral("Lequel :"),
                            {QStringLiteral("un"), QStringLiteral("deux")}, 0, false, &ok);
                        LOG_ERROR(Frontend, "Test, item: '{}' {}", item.toStdString(), ok);
                    });
                    break;
                case 23: // Up to the choice, the next one
                    keys({Qt::Key_Up, Qt::Key_Right});
                    break;
                case 24:
                    keys({Qt::Key_Down, Qt::Key_Enter});
                    break;
                case 25:
                    QTimer::singleShot(0, this, [this] {
                        QMessageBox box{QMessageBox::Question, QStringLiteral("Case (essai)"),
                                        QStringLiteral("Continuer ?"),
                                        QMessageBox::Yes | QMessageBox::No, this};
                        auto* const again = new QCheckBox{QStringLiteral("Ne plus demander"), &box};
                        box.setCheckBox(again);
                        const int answer = box.exec();
                        LOG_ERROR(Frontend, "Test, box: {} {}", answer, again->isChecked());
                    });
                    break;
                case 26:
                    keys({Qt::Key_Up, Qt::Key_Up, Qt::Key_Up, Qt::Key_Enter});
                    break;
                case 27:
                    keys({Qt::Key_Escape});
                    break;
                default:
                    break;
                }
            }
            // "pages": the advanced settings, then those of the first game.
            if (std::string_view{std::getenv("EDEN_NX2_WINDOW_SHOTS")} == "pages") {
                constexpr std::array Keys{
                    Qt::Key_Menu,  Qt::Key_Down,  Qt::Key_Down,  Qt::Key_Down,   Qt::Key_Down,
                    Qt::Key_Down,  Qt::Key_Down,  Qt::Key_Enter, Qt::Key_Down,   Qt::Key_Down,
                    Qt::Key_Down,  Qt::Key_Enter, Qt::Key_Enter, Qt::Key_Escape, Qt::Key_Down,
                    Qt::Key_Enter, Qt::Key_Down,  Qt::Key_Menu};
                if (count > 2 && count < 3 + static_cast<int>(Keys.size())) {
                    // Not from here: a page may wait for its end, and this timer with it.
                    QTimer::singleShot(0, this, [this, key = Keys[count - 3]] {
                        home_view->HandleKey(key);
                    });
                }
            }
            if (std::string_view{std::getenv("EDEN_NX2_WINDOW_SHOTS")} == "pages") {
                if (count == 23 && !UISettings::values.recent_files.isEmpty()) {
                    QTimer::singleShot(0, this, [this] {
                        for (const QString& file : UISettings::values.recent_files) {
                            if (file.contains(QStringLiteral("0400486024DEC000"))) {
                                return OpenPerGameConfiguration(0x0400486024DEC000ULL,
                                                                file.toStdString());
                            }
                        }
                    });
                } else if (count == 25) {
                    QTimer::singleShot(0, this, [this] { home_view->HandleKey(Qt::Key_Down); });
                } else if (count == 27) {
                    QTimer::singleShot(0, this, [this] { home_view->CloseAllPages(); });
                } else if (count == 29) { // The keyboard: "Dv", then given up
                    home_view->AskText(QStringLiteral("Clavier (essai)"), {}, 10,
                                       [](const QString& text) {
                                           LOG_INFO(Frontend, "Typed: {}", text.toStdString());
                                       });
                    for (const Qt::Key key : {Qt::Key_Down, Qt::Key_Right, Qt::Key_Right,
                                              Qt::Key_Enter, Qt::Key_Down, Qt::Key_Right,
                                              Qt::Key_Enter}) {
                        home_view->HandleKey(key);
                    }
                } else if (count == 30) {
                    home_view->HandleKey(Qt::Key_Menu);
                    QTimer::singleShot(0, this, [this] {
                        const auto answer = QMessageBox::question(
                            this, QStringLiteral("Question (essai)"),
                            tr("Are you sure you want to stop the emulation? Any unsaved "
                               "progress will be lost."));
                        LOG_INFO(Frontend, "Answered: {}", static_cast<int>(answer));
                    });
                } else if (count == 32) {
                    HandleHomeKey(Qt::Key_Escape);
                    QTimer::singleShot(0, this, &MainWindow::OnAbout);
                } else if (count == 34) {
                    HandleHomeKey(Qt::Key_Escape);
                    QTimer::singleShot(0, this, [this] {
                        for (const QString& file : UISettings::values.recent_files) {
                            if (file.contains(QStringLiteral("0400486024DEC000"))) {
                                return OnGameListPrepareShaderWarm(0x0400486024DEC000ULL,
                                                                   file.toStdString());
                            }
                        }
                    });
                } else if (count == 36) {
                    HandleHomeKey(Qt::Key_Escape);
                    HandleHomeKey(Qt::Key_Menu);
                    QTimer::singleShot(600, this, [this] {
                        HandleHomeKey(Qt::Key_Down);
                        HandleHomeKey(Qt::Key_Enter); // Shortcuts
                    });
                } else if (count == 37) {
                    HandleHomeKey(Qt::Key_Enter);
                } else if (count == 38) {
                    QTimer::singleShot(0, this, [this] {
                        const QString file = home_menus->BrowseNow(
                            QStringLiteral("Fichier (essai)"), QStringLiteral("D:/SWITCH 2"),
                            {QStringLiteral("zip")});
                        LOG_INFO(Frontend, "File: '{}'", file.toStdString());
                    });
                } else if (count == 40) {
                    HandleHomeKey(Qt::Key_Escape);
                    LOG_INFO(Frontend, "Tour over: {} pages, asking {}", home_view->PageCount(),
                             home_view->Asking());
                }
            }
            // "game", with a game started: home, back, home, then the next game of the list.
            if (std::string_view{std::getenv("EDEN_NX2_WINDOW_SHOTS")} == "game") {
                switch (count) {
                case 7: // The bar only shows in a window
                    ui->action_Fullscreen->setChecked(false);
                    return ToggleFullscreen();
                case 10:
                case 16:
                case 32:
                    return ShowHomeOverGame();
                case 12:
                case 34:
                    return home_view->HandleKey(Qt::Key_HomePage);
                case 18:
                    return home_view->HandleKey(Qt::Key_Right);
                case 19:
                    return home_view->HandleKey(Qt::Key_Enter);
                case 37:
                    ShowHomeOverGame();
                    return home_view->HandleKey(Qt::Key_X);
                case 38:
                    home_view->HandleKey(Qt::Key_Down); // Closes the game
                    return home_view->HandleKey(Qt::Key_Enter);
                default:
                    break;
                }
            }
        });
        timer->start(4000);
    }


    // Its keys come from the thread of the controllers: queued to this one.
    home_navigation = new ControllerNavigation(QtCommon::system->HIDCore(), this);
    connect(
        home_navigation, &ControllerNavigation::TriggerKeyboardEvent, this,
        [this](Qt::Key key) {
            HandleHomeKey(key);
            const bool direction = key == Qt::Key_Up || key == Qt::Key_Down ||
                                   key == Qt::Key_Left || key == Qt::Key_Right;
            home_repeated_key = direction ? key : 0;
            direction ? home_repeat.start(420) : home_repeat.stop();
        },
        Qt::QueuedConnection);
    connect(&home_repeat, &QTimer::timeout, this, [this] {
        if (home_repeated_key == 0 || home_navigation->HeldDirection() != home_repeated_key) {
            return home_repeat.stop();
        }
        HandleHomeKey(home_repeated_key);
        home_repeat.start(90);
    });
}

/// Once all of the status bar's own widgets are there.
void MainWindow::InitializeGameBar() {
    // The status bar of before is still written to, out of sight.
    old_status_widgets = new QWidget(this);
    old_status_widgets->hide();
    for (QWidget* const old : statusBar()->findChildren<QWidget*>(Qt::FindDirectChildrenOnly)) {
        statusBar()->removeWidget(old);
        old->setParent(old_status_widgets);
    }
    game_bar = new GameBar(this);
    statusBar()->setSizeGripEnabled(false);
    statusBar()->setStyleSheet(QStringLiteral(
        "QStatusBar { background: #5e0f24; color: #ffe8e4; border: none; min-height: 36px; }"
        "QStatusBar::item { border: none; }"));
    statusBar()->setContentsMargins(0, 0, 0, 0);
    statusBar()->addPermanentWidget(game_bar, 1);
    connect(game_bar, &GameBar::HomePressed, this, &MainWindow::ShowHomeOverGame);
    connect(game_bar, &GameBar::DockedPressed, this, &MainWindow::OnToggleDockedMode);
    connect(game_bar, &GameBar::FsrPressed, this, &MainWindow::ToggleGameUpscaler);
    connect(game_bar, &GameBar::FrameRatePressed, this, &MainWindow::NextFrameRate);
    connect(game_bar, &GameBar::MutePressed, this, [this] {
        Settings::values.audio_muted = !Settings::values.audio_muted;
        UpdateVolumeUI();
    });
    connect(game_bar, &GameBar::VolumeChanged, this, [this](int percent) {
        Settings::values.volume.SetValue(static_cast<u8>(percent));
        UpdateVolumeUI();
    });
    connect(game_bar, &GameBar::FullScreenPressed, this, [this] {
        ui->action_Fullscreen->setChecked(!ui->action_Fullscreen->isChecked());
        ToggleFullscreen();
    });
    connect(game_bar, &GameBar::ScreenshotPressed, this, [this] {
        show_screenshot = true;
        OnCaptureScreenshot();
    });
    connect(render_window, &GRenderWindow::ScreenshotSaved, this, &MainWindow::OnScreenshotSaved,
            Qt::QueuedConnection);
    UpdateGameBar();
}

void MainWindow::HandleHomeKey(int key) {
    QWidget* over = QApplication::activePopupWidget() ? QApplication::activePopupWidget()
                                                      : QApplication::activeModalWidget();
    if (over != nullptr && over->testAttribute(Qt::WA_DontShowOnScreen)) {
        over = nullptr; // The home shows it itself
    }
    if (over == nullptr) { // A dialog that leaves the window usable, on top all the same
        over = qobject_cast<QDialog*>(QApplication::activeWindow());
    }
    if (over != nullptr) {
        DriveDialog(over, key);
    } else if (boot_in_progress && !home_view->Asking()) {
        return;
    } else if (share_view->isVisible()) {
        share_view->HandleKey(key);
    } else if (home_view->isVisible()) {
        if (isActiveWindow()) {
            home_view->HandleKey(key);
        }
    } else if (key == Qt::Key_HomePage && QApplication::activeWindow() != nullptr) {
        ShowHomeOverGame();
    }
}

void MainWindow::DriveDialog(QWidget* window, int key) {
    for (const char* const own : {"QtProfileSelectionDialog", "QtControllerSelectorDialog",
                                  "RecommendedSettingsDialog", "OverlayDialog",
                                  "QtSoftwareKeyboardDialog"}) {
        if (window->inherits(own)) {
            return; // It listens to the controllers itself
        }
    }
    const bool popup = window == QApplication::activePopupWidget();
    QWidget* to = popup ? window : window->focusWidget();
    to = to != nullptr ? to : window;
    const auto press = [](QWidget* widget, int code, Qt::KeyboardModifiers with = Qt::NoModifier) {
        QCoreApplication::postEvent(widget, new QKeyEvent(QEvent::KeyPress, code, with));
        QCoreApplication::postEvent(widget, new QKeyEvent(QEvent::KeyRelease, code, with));
    };
    auto* const list = qobject_cast<QAbstractItemView*>(to);
    switch (key) {
    case Qt::Key_Up:
    case Qt::Key_Down:
        // From one thing to the next, but inside a list or a menu.
        if (popup || list != nullptr) {
            press(to, key);
        } else { // Every choice on the way, where Tab goes over all but one of a group
            QWidget* next = to;
            do {
                next = key == Qt::Key_Down ? next->nextInFocusChain()
                                           : next->previousInFocusChain();
            } while (next != to && (!next->isVisibleTo(window) || !next->isEnabled() ||
                                    (next->focusPolicy() & Qt::TabFocus) != Qt::TabFocus ||
                                    next->window() != window || next == window));
            next->setFocus(Qt::TabFocusReason);
        }
        break;
    case Qt::Key_Settings: // X: out of a list
        press(to, Qt::Key_Tab);
        break;
    case Qt::Key_Favorites: // Y
        press(to, Qt::Key_Backtab, Qt::ShiftModifier);
        break;
    case Qt::Key_Enter:
        if (auto* const button = qobject_cast<QAbstractButton*>(to); button && !popup) {
            button->click();
        } else if (auto* const box = qobject_cast<QComboBox*>(to); box && !popup) {
            box->showPopup();
        } else {
            press(to, list != nullptr && !popup ? Qt::Key_Space : Qt::Key_Return);
        }
        break;
    case Qt::Key_Left:
    case Qt::Key_Right:
    case Qt::Key_Escape:
        press(to, key);
        break;
    default:
        break;
    }
}

void MainWindow::TellNoDriver() {
    QMessageBox::warning(
        this, QStringLiteral("Pilote de la carte graphique"),
        QStringLiteral("Aucun pilote Vulkan utilisable n'a été trouvé : les jeux ne pourront "
                       "pas s'afficher.\n\nInstalle le dernier pilote depuis le site d'AMD, "
                       "de NVIDIA ou d'Intel, redémarre le PC, puis relance Eglantine."));
}

void MainWindow::ShowHomeOverGame() {
    if (!emulation_running || home_over_game || boot_in_progress ||
        QtCommon::system->IsShuttingDown() || !ui->action_Single_Window_Mode->isChecked()) {
        return;
    }
    if (loading_screen->isVisible()) {
        // Nothing to come back to yet, and a game that never starts must not keep the player here.
        LOG_INFO(Frontend, "Home while the game starts: closing it");
        OnStopGame();
        return;
    }
    LOG_INFO(Frontend, "Home over the game");
    home_over_game = true;
    if (QtCommon::emu_thread->IsRunning()) {
        OnPauseGame();
    }
    home_view->CloseAllPages();
    home_view->SetRunning(running_program_id);
    discord_rpc->SetAway(true);
    UpdateHome();
    AskGameSpeed();
}

/// A guest of the shared game went away: the game waits, held on the home, until they are back or
/// this player goes on without them.
void MainWindow::FollowMissingGuests() {
    const QStringList names = share->Missing();
    if (names.isEmpty() || !emulation_running) {
        if (std::exchange(asking_missing, false)) {
            home_view->EndAsking();
        }
        missing_asked.clear();
        if (std::exchange(held_for_guests, false)) {
            ResumeFromHome();
        }
        return;
    }
    // Not over the loading screen, which Home would close, nor over another question.
    if (boot_in_progress || loading_screen->isVisible() ||
        (home_view->Asking() && !asking_missing)) {
        QTimer::singleShot(700, this, &MainWindow::FollowMissingGuests);
        return;
    }
    if (!home_over_game) {
        ShowHomeOverGame();
        held_for_guests = home_over_game;
    }
    if (asking_missing && names == missing_asked) {
        return;
    }
    missing_asked = names;
    asking_missing = true;
    home_view->Ask(
        HomeText("Waiting for %1", "En attente de %1").arg(names.join(QStringLiteral(", "))),
        HomeText("The game is paused, and goes on by itself as soon as they are back: they only "
                 "have to join you again.",
                 "La partie est en pause et reprendra toute seule dès son retour : il lui suffit de "
                 "vous rejoindre à nouveau."),
        {HomeText("Go on without waiting", "Continuer sans attendre"),
         HomeText("Stop sharing", "Arrêter le partage")},
        0, [this](int answer) {
            asking_missing = false;
            home_view->EndAsking();
            missing_asked.clear();
            if (answer == 0) {
                share->GoOn();
            } else if (answer == 1) {
                share->Leave();
            } else {
                FollowMissingGuests(); // It has to be one of them.
            }
        });
}

void MainWindow::ResumeFromHome() {
    if (!emulation_running || !home_over_game) {
        return;
    }
    LOG_INFO(Frontend, "Back to the game");
    home_view->CloseAllPages();
    home_over_game = false;
    UpdateHome();
    // Not with the button that chose it still pressed.
    QTimer::singleShot(180, this, [this] {
        if (emulation_running && !home_over_game && QtCommon::emu_thread &&
            !QtCommon::emu_thread->IsRunning() && !QtCommon::system->IsShuttingDown()) {
            OnStartGame();
            discord_rpc->SetAway(false);
        }
    });
}

void MainWindow::PlayFromHome(const QString& path, u64 program_id) {
    if (emulation_running && program_id == running_program_id && program_id != 0) {
        return ResumeFromHome();
    }
    if (boot_in_progress) {
        return;
    }
    home_view->CloseAllPages();
    AskBeforeStart(path, program_id, [this, path, program_id] {
        home_view->SetMessage(HomeText("Starting…", "Lancement…"));
        // Once this is on screen: closing one game and loading another keep this thread busy.
        QTimer::singleShot(30, this, [this, path, program_id] {
            home_view->repaint();
            OnGameListLoadFile(path, program_id);
            home_view->SetMessage({});
            UpdateHome();
        });
    });
}

namespace {
/// What was asked before the first start of each game.
QSettings FirstStarts() {
    return QSettings{QString::fromStdString(Common::FS::PathToUTF8String(
                         Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) /
                         "first_starts.ini")),
                     QSettings::IniFormat};
}

QString StartGroup(u64 program_id) {
    return QString::fromStdString(fmt::format("{:016X}/", program_id));
}

/// One of the two choices is done. A few sets may refuse to build, which is as far as it goes.
bool ShadersPrepared(const VideoCommon::ShaderWarm::PrecompileSummary& summary) {
    const auto done = [](const auto& choice) {
        return choice.sets != 0 && choice.done * 100 >= choice.sets * 97;
    };
    // Only the heavy ones may have been asked for. With many more than these, all of them were, and
    // it was stopped on the way.
    return done(summary.all) ||
           (done(summary.heavy) && summary.all.done <= summary.heavy.sets + summary.heavy.sets / 4 + 200);
}

/// Noted for a game whose files were read and have no shaders: an update of the game or of what
/// reads them may find some.
QString NoShadersMark(const QString& version) {
    constexpr int Reader = 2; // 2: large files, packed streams, Unity and Trinity on Switch 1
    return QStringLiteral("%1.%2/%3")
        .arg(VideoCommon::ShaderWarm::WarmBuilderVersion)
        .arg(Reader)
        .arg(version);
}

/// The graphics cards and their drivers. What was compiled ahead is for one driver: after another
/// one is installed all of it has to be made again. Empty when it is not known.
QString GraphicsDrivers() {
    QString found;
#ifdef _WIN32
    for (int i = 0; i < 16; ++i) {
        const QSettings card{
            QStringLiteral("HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Class\\"
                           "{4d36e968-e325-11ce-bfc1-08002be10318}\\%1")
                .arg(i, 4, 10, QLatin1Char{'0'}),
            QSettings::NativeFormat};
        const QString version = card.value(QStringLiteral("DriverVersion")).toString();
        // Not the adapters of remote desktops and virtual screens.
        if (!version.isEmpty() &&
            card.contains(QStringLiteral("HardwareInformation.qwMemorySize"))) {
            found += card.value(QStringLiteral("DriverDesc")).toString() + QLatin1Char{' '} +
                     version + QLatin1Char{';'};
        }
    }
#endif
    return found;
}

/// The shaders of a game are prepared, for this version of it and this driver.
void NotePrepared(QSettings& starts, const QString& group, const QString& version) {
    starts.setValue(group + QStringLiteral("version"), version);
    starts.setValue(group + QStringLiteral("driver"), GraphicsDrivers());
}

/// Prepared with another driver. What was noted as done then is forgotten: none of it serves.
bool ForgetOtherDriver(u64 program_id) {
    namespace ShaderWarm = VideoCommon::ShaderWarm;
    const QString key = StartGroup(program_id) + QStringLiteral("driver");
    QSettings starts = FirstStarts();
    const QString known = starts.value(key).toString(), now = GraphicsDrivers();
    if (now.isEmpty() || known == now) {
        return false;
    }
    if (known.isEmpty()) { // Prepared before this was noted down
        starts.setValue(key, now);
        return false;
    }
    LOG_INFO(Frontend, "Shaders of {:016x}: prepared for {}, now {}", program_id,
             known.toStdString(), now.toStdString());
    std::error_code ec;
    std::filesystem::remove(ShaderWarm::PrecompileDonePath(program_id), ec);
    if (const auto programs =
            ShaderWarm::ReadGraphicsWarmFile(ShaderWarm::GraphicsWarmPath(program_id))) {
        ShaderWarm::SummarizePrecompile(program_id, *programs);
    }
    starts.setValue(key, now);
    return true;
}

/// Empty when it is not known.
QString InstalledVersion(const QString& path, u64 program_id) {
    // An update found in the game's own file counts too.
    QtCommon::Content::configureFilesystemProvider(path.toStdString());
    const FileSys::PatchManager pm{program_id, QtCommon::system->GetFileSystemController(),
                                   QtCommon::system->GetContentProvider()};
    if (const auto metadata = pm.GetControlMetadata(); metadata.first != nullptr) {
        return QString::fromStdString(metadata.first->GetVersionString());
    }
    const auto file = Core::GetGameFileFromPath(QtCommon::vfs, path.toUtf8().constData());
    const auto loader = Loader::GetLoader(*QtCommon::system, file, program_id, 0);
    if (FileSys::NACP control;
        loader != nullptr && loader->ReadControlData(control) == Loader::ResultStatus::Success) {
        return QString::fromStdString(control.GetVersionString());
    }
    return {};
}

/// The version of the program that would start, as the patches made for one name it: 0 when it
/// can't be told. (InstalledVersion has made the game's file known.)
u64 InstalledBuild(const QString& path, u64 program_id) {
    QtCommon::Content::configureFilesystemProvider(path.toStdString());
    const auto& content = QtCommon::system->GetContentProviderUnion();
    const auto program = content.GetEntry(program_id, FileSys::ContentRecordType::Program);
    const auto base = program ? program->GetExeFS() : nullptr;
    if (base == nullptr) {
        return 0;
    }
    const FileSys::PatchManager pm{program_id, QtCommon::system->GetFileSystemController(),
                                   content};
    const auto programs = pm.PatchExeFS(base);
    const auto main = programs ? programs->GetFile("main") : nullptr;
    std::array<u8, 8> id{};
    if (main == nullptr || main->Read(id.data(), id.size(), 0x40) != id.size()) {
        return 0;
    }
    u64 build = 0;
    for (const u8 byte : id) {
        build = build << 8 | byte;
    }
    return build;
}

/// A computer that should not be counted on for 60 frames a second in a heavy game.
bool ModestComputer() {
    if (QThread::idealThreadCount() < 8) {
        return true;
    }
#ifdef _WIN32
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory) && (memory.ullTotalPhys >> 20) < 11'000) {
        return true;
    }
    quint64 video_mib = 0;
    for (int i = 0; i < 16; ++i) {
        const QSettings card{
            QStringLiteral("HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Class\\"
                           "{4d36e968-e325-11ce-bfc1-08002be10318}\\%1")
                .arg(i, 4, 10, QLatin1Char{'0'}),
            QSettings::NativeFormat};
        video_mib = (std::max)(
            video_mib,
            card.value(QStringLiteral("HardwareInformation.qwMemorySize")).toULongLong() >> 20);
    }
    return video_mib != 0 && video_mib < 5'000; // 0: not told
#else
    return false;
#endif
}
} // Anonymous namespace

void MainWindow::AskBeforeStart(const QString& path, u64 program_id, std::function<void()> play) {
    namespace ShaderWarm = VideoCommon::ShaderWarm;
    const bool can_prepare =
        std::ranges::any_of(std::array{".nup", ".nsp", ".xci"}, [&](const char* extension) {
            return path.endsWith(QString::fromLatin1(extension), Qt::CaseInsensitive);
        });
    if (program_id == 0 || !can_prepare || emulation_running ||
        (shader_warm_dialog && shader_warm_dialog->IsRunning())) {
        return play();
    }
    // Asked at every start until the shaders are prepared, and again after an update of the game,
    // unless the player said never for this game or its files have none.
    const QString group = StartGroup(program_id);
    const QSettings starts = FirstStarts();
    if (starts.value(group + QStringLiteral("never_prepare")).toBool()) {
        return AskFrameRate(path, program_id, std::move(play));
    }
    const QString version = InstalledVersion(path, program_id);
    if (starts.value(group + QStringLiteral("no_shaders")).toString() == NoShadersMark(version)) {
        return AskFrameRate(path, program_id, std::move(play));
    }
    auto summary = ShaderWarm::ReadPrecompileSummary(program_id);
    const bool other_driver = summary && summary->all.done != 0 && ForgetOtherDriver(program_id);
    if (other_driver) {
        summary = ShaderWarm::ReadPrecompileSummary(program_id);
    }
    const bool prepared = summary && ShadersPrepared(*summary);
    const bool begun = summary && (summary->heavy.done != 0 || summary->all.done != 0);
    const QString known = starts.value(group + QStringLiteral("version")).toString();
    const bool updated = begun && !known.isEmpty() && !version.isEmpty() && known != version;
    if (prepared && !updated) {
        if (known.isEmpty()) { // Prepared before this was noted down
            FirstStarts().setValue(group + QStringLiteral("version"), version);
        }
        return AskFrameRate(path, program_id, std::move(play));
    }
    home_view->Ask(
        other_driver ? HomeText("The graphics driver was changed",
                                "Le pilote graphique a été changé")
        : updated ? HomeText("The game was updated", "Le jeu a été mis à jour")
        : begun ? HomeText("The shaders are not all prepared",
                           "Les shaders ne sont pas tous préparés")
                : HomeText("The shaders are not prepared yet",
                           "Les shaders ne sont pas encore préparés"),
        (other_driver
             ? HomeText("The shaders of this game were prepared for the former driver, and the new "
                        "one can't use them. Preparing them again avoids stutters.",
                        "Les shaders de ce jeu avaient été préparés pour l'ancien pilote, et le "
                        "nouveau ne peut pas s'en servir. Refaire la préparation évite des "
                        "saccades.")
         : updated
             ? HomeText("The shaders were prepared for version %1, and version %2 may bring new "
                        "ones. Preparing them again only does what is missing and avoids stutters.",
                        "Les shaders ont été préparés pour la version %1, et la version %2 peut en "
                        "apporter de nouveaux. Refaire la préparation n'ajoute que ce qui manque et "
                        "évite des saccades.")
                   .arg(known, version)
         : begun
             ? HomeText("The preparation of this game was stopped before the end. It goes on from "
                        "where it was, and avoids stutters while playing.",
                        "La préparation de ce jeu s'est arrêtée avant la fin. Elle reprend là où "
                        "elle en était, et évite des saccades en jeu.")
             : HomeText("Preparing the shaders avoids stutters the first time a place or an effect "
                        "shows up. It is done once, can take several minutes, and can be stopped "
                        "and taken up again.",
                        "Préparer les shaders évite les saccades la première fois qu'un décor ou un "
                        "effet apparaît. Cela se fait une seule fois, peut prendre plusieurs "
                        "minutes, et peut s'arrêter puis reprendre.")) +
            QStringLiteral("\n\n") +
            HomeText("With \"Never ask again\", this message no longer shows for this game, even "
                     "after an update. The shaders can still be prepared: X on the game, Prepare "
                     "the game.",
                     "Avec « Ne plus demander », ce message n'apparaît plus pour ce jeu, même après "
                     "une mise à jour. La préparation reste possible : X sur le jeu, Préparer le "
                     "jeu."),
        {updated || begun ? HomeText("Go on preparing", "Compléter")
                          : HomeText("Prepare the shaders", "Préparer les shaders"),
         HomeText("Play now", "Jouer maintenant"), HomeText("Never ask again", "Ne plus demander")},
        0, [this, path, program_id, group, play = std::move(play)](int answer) {
            home_view->EndAsking();
            if (answer < 0) {
                return; // B: not started
            }
            if (answer == 0) {
                OnGameListPrepareShaderWarm(program_id, path.toStdString());
                return;
            }
            if (answer == 2) {
                FirstStarts().setValue(group + QStringLiteral("never_prepare"), true);
            }
            AskFrameRate(path, program_id, play);
        });
}

/// Says that the game can show more pictures than it was made to, where something made for this
/// very version of it keeps its speed, and offers it before it starts. Once for each version.
bool MainWindow::OfferSixty(const QString& path, u64 program_id, std::function<void()>& play) {
    using namespace Common::FrameRateModes;
    auto& rate = Settings::values.nx2_frame_rate;
    // A game that makes 60 by itself has nothing to gain.
    const QString group = StartGroup(program_id);
    if (FirstStarts().value(group + QStringLiteral("own_rate")).toUInt() >= Sixty) {
        return false;
    }
    const auto& addons = FrameRateAddons(program_id);
    const auto addon = std::ranges::find(addons, static_cast<u32>(Sixty),
                                         &std::pair<u32, std::string>::first);
    const u64 build =
        (program_id >> 48) == 0x0100 && addon == addons.end() ? InstalledBuild(path, program_id) : 0;
    const bool patch = build != 0 && RatePatches::Listed(program_id, build);
    if (!patch && addon == addons.end()) {
        return false;
    }
    const QString key = group + QStringLiteral("sixty_offered");
    const QString mark = patch ? QString::number(build, 16)
                               : QStringLiteral("addon ") + QString::fromStdString(addon->second);
    if (FirstStarts().value(key).toString() == mark) {
        return false;
    }
    const bool modest = ModestComputer();
    home_view->Ask(
        HomeText("The 60 frames a second mode can work for this game",
                 "Le mode 60 images/s peut fonctionner pour ce jeu"),
        (patch ? HomeText("A patch made by the community (FPSLocker) for this very version of the "
                          "game doubles its pictures without changing its speed.",
                          "Un correctif de la communauté (FPSLocker), fait pour cette version "
                          "précise du jeu, double ses images sans changer sa vitesse.")
               : HomeText("An add-on of yours made for it is there.",
                          "Un de vos add-ons, prévu pour cela, est présent.")) +
            QStringLiteral(" ") +
            (modest ? HomeText("This computer may be too light for it.",
                               "Ce PC risque d'être un peu juste.")
                    : HomeText("It asks more of the computer. If it does not hold, the emulator "
                               "goes back to the game's own rate by itself.",
                               "Il demande plus au PC. S'il ne tient pas, l'émulateur revient de "
                               "lui-même au mode d'origine.")) +
            QStringLiteral("\n\n") +
            HomeText("It can be changed at any time in the settings of the game.",
                     "Cela se change à tout moment dans les réglages du jeu."),
        {HomeText("Play in 60", "Jouer en 60"), HomeText("As the game is", "Mode d'origine")},
        modest ? 1 : 0, [this, program_id, key, mark, patch, play](int answer) {
            home_view->EndAsking();
            if (answer < 0) {
                return; // B: not started
            }
            FirstStarts().setValue(key, mark);
            if (answer != 0) {
                return play();
            }
            auto& rate = Settings::values.nx2_frame_rate;
            rate.SetGlobal(false);
            rate.SetValue(Sixty);
            const std::array<const Settings::BasicSetting*, 1> choices{&rate};
            const std::string id = fmt::format("{:016X}", program_id);
            Config::StoreGameChoices(id, choices, Config::ReadGameUpscalerOff(id));
            rate.SetGlobal(true); // Read again as the game starts
            FollowFrameRate(program_id, Sixty);
            if (!patch || rate_patches->Of(program_id) != RatePatches::State::Looking) {
                return play();
            }
            // The patch is on its way: a second or two, and the game needs it as it starts.
            auto* const wait = new QTimer(this);
            auto* const left = new int{40};
            connect(wait, &QObject::destroyed, [left] { delete left; });
            connect(wait, &QTimer::timeout, this, [this, wait, left, program_id, play] {
                const auto state = rate_patches->Of(program_id);
                if (state == RatePatches::State::Looking && --*left > 0) {
                    return;
                }
                wait->stop();
                wait->deleteLater();
                if (state != RatePatches::State::There) {
                    home_menus->Say(HomeText("No patch for now", "Pas de correctif pour l'instant"),
                                    HomeText("It could not be downloaded: the game keeps its rate",
                                             "Téléchargement impossible : le jeu garde son mode"));
                }
                play();
            });
            wait->start(250);
        });
    return true;
}

void MainWindow::AskFrameRate(const QString& path, u64 program_id, std::function<void()> play) {
    using namespace Common::FrameRateModes;
    if (Settings::values.nx2_frame_rate.GetValue(true) == Game &&
        Config::ReadGameFrameRate(fmt::format("{:016X}", program_id)) == 0 &&
        OfferSixty(path, program_id, play)) {
        return;
    }
    const QString key =
        QString::fromStdString(fmt::format("{:016X}/frame_rate_asked", program_id));
    if (!KeepsSpeed(program_id, Thirty) || Settings::values.nx2_frame_rate.GetValue(true) != Game ||
        FirstStarts().contains(key) || !ModestComputer()) {
        return play();
    }
    home_view->Ask(
        HomeText("Frames a second", "Images par seconde"),
        HomeText("This computer may not hold 60 frames a second in this game. At 30, the picture is "
                 "steadier and the game keeps its speed. It can be changed while playing, in the "
                 "bar at the bottom.",
                 "Ce PC risque de ne pas tenir 60 images par seconde dans ce jeu. À 30, l'image est "
                 "plus régulière et le jeu garde sa vitesse. Cela se change en cours de partie, dans "
                 "la barre du bas."),
        {HomeText("30, steadier", "30, plus régulier"), HomeText("60", "60")}, 0,
        [this, program_id, key, play = std::move(play)](int answer) {
            home_view->EndAsking();
            if (answer < 0) {
                return;
            }
            FirstStarts().setValue(key, true);
            if (answer == 0) {
                auto& rate = Settings::values.nx2_frame_rate;
                rate.SetGlobal(false);
                rate.SetValue(Thirty);
                const std::array<const Settings::BasicSetting*, 1> choices{&rate};
                Config::StoreGameChoices(
                    fmt::format("{:016X}", program_id), choices,
                    Config::ReadGameUpscalerOff(fmt::format("{:016X}", program_id)));
                rate.SetGlobal(true); // Read again as the game starts
            }
            play();
        });
}

/// The add-ons of a game whose name speaks of a rate ("60 FPS"), read once.
const std::vector<std::pair<u32, std::string>>& MainWindow::FrameRateAddons(u64 program_id) {
    const auto [it, fresh] = frame_rate_addons.try_emplace(program_id);
    if (fresh) {
        if (const HomeView::Game* const game = home_view->Find(program_id)) {
            for (const auto& addon : GameAddons(game->path, program_id)) {
                if (const u32 rate = Common::FrameRateModes::RateOfAddon(addon.key); rate != 0) {
                    it->second.emplace_back(rate, addon.key);
                }
            }
        }
    }
    return it->second;
}

/// A patch is there for the very version that runs.
bool MainWindow::RatePatchFits(u64 program_id) {
    const auto& build_id = QtCommon::system->GetApplicationProcessBuildID();
    std::string name;
    for (size_t i = 0; i < 8; ++i) {
        name += fmt::format("{:02X}", build_id[i]);
    }
    std::error_code ec;
    return std::filesystem::exists(Core::FpsPatch::Folder(program_id) / (name + ".yaml"), ec);
}

/// Looks for the patch that keeps the game's speed. Found while the game runs without it, the
/// choice waits for the next start: until then the game would run too fast.
void MainWindow::FollowRatePatch(u64 program_id, u32 mode) {
    using namespace Common::FrameRateModes;
    if ((program_id >> 48) != 0x0100) { // There are none for the second console.
        return;
    }
    const bool runs = emulation_running && program_id == running_program_id;
    if (mode == Game) {
        patch_waits = false;
        return;
    }
    rate_patches->Get(program_id);
    if (runs && !patched && rate_patches->Of(program_id) == RatePatches::State::There) {
        patch_waits = RatePatchFits(program_id);
    }
}

/// The add-on made for the rate goes with it, and no other: read as the game starts.
void MainWindow::FollowFrameRate(u64 program_id, u32 mode) {
    FollowRatePatch(program_id, mode);
    const auto& addons = FrameRateAddons(program_id);
    if (addons.empty()) {
        return;
    }
    auto disabled = Settings::values.disabled_addons[program_id];
    const auto before = disabled;
    bool taken = false;
    for (const auto& [rate, key] : addons) {
        std::erase(disabled, key);
        if (rate != mode || std::exchange(taken, true)) {
            disabled.push_back(key);
        }
    }
    const auto sorted = [](std::vector<std::string> names) {
        std::ranges::sort(names);
        return names;
    };
    if (sorted(disabled) != sorted(before)) {
        Settings::values.disabled_addons[program_id] = std::move(disabled);
        Common::FS::RemoveFile(Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) /
                               "game_list" / fmt::format("{:016X}.pv.txt", program_id));
        OnSaveConfig();
        if (program_id == running_program_id) {
            frame_rate_addon_waits = true;
        }
    }
}

/// What can be asked of a game: not what was seen to change its speed, unless an add-on is there
/// for it, nor more than the screen shows.
bool MainWindow::OffersFrameRate(u64 program_id, u32 mode) {
    using namespace Common::FrameRateModes;
    if (mode > Sixty && screen() != nullptr && screen()->refreshRate() < mode * 0.95) {
        return false;
    }
    return What(program_id, mode) != Known::Bad ||
           rate_patches->Of(program_id) == RatePatches::State::There ||
           std::ranges::any_of(FrameRateAddons(program_id),
                               [mode](const auto& addon) { return addon.first == mode; });
}

void MainWindow::NextFrameRate() {
    using namespace Common::FrameRateModes;
    auto& rate = Settings::values.nx2_frame_rate;
    const u32 shown = patched || patch_waits ? rate.GetValue() : Current(running_program_id);
    size_t at = static_cast<size_t>(std::ranges::find(Modes, shown) -
                                    Modes.begin()) % Modes.size();
    do {
        at = (at + 1) % Modes.size();
    } while (Modes[at] != Game && (!OffersFrameRate(running_program_id, Modes[at]) ||
                                   Modes[at] == game_rate.load(std::memory_order_relaxed)));
    KeepForGame(rate);
    rate.SetValue(Modes[at]);
    FollowFrameRate(running_program_id, Modes[at]);
    StoreGameChoices();
    UpdateGameBar();
}

/// Once the player has seen the game at a rate nobody tried with it: is its speed right?
void MainWindow::AskGameSpeed() {
    using namespace Common::FrameRateModes;
    const u64 title = running_program_id;
    const u32 mode = Current(title);
    const QString key = QString::fromStdString(fmt::format("{:016X}/speed_right_{}", title, mode));
    if (patched || patch_waits || What(title, mode) != Known::No || FirstStarts().contains(key) ||
        std::ranges::any_of(FrameRateAddons(title),
                            [mode](const auto& addon) { return addon.first == mode; })) {
        return;
    }
    home_view->Ask(
        HomeText("%1 frames a second", "%1 images par seconde").arg(mode),
        HomeText("Does the game run at its usual speed? Some games run faster or slower at another "
                 "rate than their own.",
                 "Le jeu va-t-il à sa vitesse habituelle ? Certains jeux accélèrent ou ralentissent "
                 "quand on change leur nombre d'images."),
        {HomeText("Yes, keep it", "Oui, garder"),
         HomeText("No, back to the game's own", "Non, revenir à celui du jeu"),
         HomeText("Ask me later", "Plus tard")},
        0, [this, key, title](int answer) {
            home_view->EndAsking();
            if (answer == 0) {
                FirstStarts().setValue(key, true);
            } else if (answer == 1 && emulation_running && title == running_program_id) {
                KeepForGame(Settings::values.nx2_frame_rate);
                Settings::values.nx2_frame_rate.SetValue(Common::FrameRateModes::Game);
                StoreGameChoices();
                UpdateGameBar();
            }
        });
}

void MainWindow::FixScaling() {
    Settings::values.resolution_setup.SetGlobal(true);
    Settings::values.scaling_filter.SetGlobal(true);
    Settings::values.resolution_setup.SetValue(Settings::ResolutionSetup::Res1X);
    Settings::values.scaling_filter.SetValue(Settings::ScalingFilter::ScaleForce);
    Settings::UpdateRescalingInfo();
}

/// The game has a DLSS of its own to replace, or had: the switch is about that one.
static bool UsesOwnUpscaler() {
    return Common::UpscalerStatus::HasOwn() || Common::UpscalerStatus::UserOff();
}

void MainWindow::ToggleGameUpscaler() {
    if (!UsesOwnUpscaler()) {
        auto& over = Settings::values.nx2_screen_fsr;
        KeepForGame(over);
        over.SetValue(over.GetValue() == 0 ? 1U : 0U);
        StoreGameChoices();
        UpdateGameBar();
        return;
    }
    const bool turn_on = Common::UpscalerStatus::UserOff();
    Common::UpscalerStatus::SetUserOff(!turn_on);
    if (turn_on) { // No other filter over it
        KeepForGame(Settings::values.anti_aliasing);
        Settings::values.anti_aliasing.SetValue(Settings::AntiAliasing::None);
    }
    UpdateAAText();
    StoreGameChoices();
}

void MainWindow::UpdateGameBar() {
    if (game_bar == nullptr) {
        return;
    }
    QString fsr = QString::fromStdString(Common::UpscalerStatus::Get());
    const unsigned in = Common::UpscalerStatus::InHeight(), out = Common::UpscalerStatus::OutHeight();
    if (!fsr.isEmpty() && in != 0 && out != 0) {
        fsr += in == out ? QStringLiteral(" · %1p").arg(out)
                         : QStringLiteral(" · %1p → %2p").arg(in).arg(out);
    }
    const bool own = UsesOwnUpscaler();
    const auto over = Common::UpscalerStatus::GetScreen();
    if (!own) {
        fsr = over.name.empty() ? QString{}
                               : QStringLiteral("%1 · %2p → %3p")
                                     .arg(QString::fromStdString(over.name))
                                     .arg(over.in_height)
                                     .arg(over.out_height);
    }
    game_bar->Show({
        .docked = Settings::IsDockedMode(),
        .fsr_on = own ? !Common::UpscalerStatus::UserOff()
                      : Settings::values.nx2_screen_fsr.GetValue() != 0,
        .fsr = fsr,
        .fsr_over = !own,
        .frame_rate = Common::FrameRateModes::patched || Common::FrameRateModes::patch_waits
                          ? Settings::values.nx2_frame_rate.GetValue()
                          : Common::FrameRateModes::Current(running_program_id),
        .frame_rate_waits =
            frame_rate_addon_waits || Common::FrameRateModes::patch_waits ||
            (Common::FrameRateModes::AtLoad(running_program_id) &&
             Common::FrameRateModes::Current(running_program_id) != frame_rate_at_start),
        .volume = Settings::values.volume.GetValue(),
        .muted = Settings::values.audio_muted.GetValue(),
        .full_screen = ui->action_Fullscreen->isChecked(),
    });
}

void MainWindow::UpdateHome() {
    const bool single = ui->action_Single_Window_Mode->isChecked();
    const bool in_game = emulation_running && single && !home_over_game;
    game_list->hide();
    game_list_placeholder->hide();
    setUpdatesEnabled(false);
    if (in_game) {
        home_view->hide();
        if (!loading_screen->isVisible()) {
            render_window->show();
        }
        render_window->setFocus();
    } else {
        if (single) {
            render_window->hide();
        }
        home_view->show();
        home_view->setFocus();
    }
    statusBar()->setVisible(in_game && !ui->action_Fullscreen->isChecked() &&
                            ui->action_Show_Status_Bar->isChecked());
    if (perf_overlay != nullptr) {
        perf_overlay->setVisible(in_game && ui->action_Show_Performance_Overlay->isChecked());
    }
    if (shader_status_overlay != nullptr && !in_game) {
        shader_status_overlay->SetStatus({});
    }
    setUpdatesEnabled(true);
    UpdateGameBar();
}

void MainWindow::FillHome() {
    std::vector<HomeView::Game> games;
    std::set<u64> seen; // Favorites are listed twice
    const QStandardItemModel* const model = game_list->GetModel();
    const auto visit = [&](const auto& self, const QModelIndex& parent) -> void {
        for (int i = 0; i < model->rowCount(parent); ++i) {
            const QModelIndex index = model->index(i, 0, parent);
            if (index.data(GameListItem::TypeRole).value<GameListItemType>() !=
                GameListItemType::Game) {
                self(self, index);
                continue;
            }
            const u64 id = index.data(GameListItemPath::ProgramIdRole).toULongLong();
            if (!seen.insert(id).second) {
                continue;
            }
            QPixmap icon;
            if (!QtCommon::GameArt::HasIcon(id) || !icon.load(QtCommon::GameArt::IconPath(id))) {
                icon = index.data(GameListItemPath::OriginalIconRole).value<QPixmap>();
            }
            games.push_back({
                .program_id = id,
                .path = index.data(GameListItemPath::FullPathRole).toString(),
                .title = index.data(GameListItemPath::TitleRole).toString(),
                .version = index.data(GameListItemPath::VersionRole).toString(),
                .icon = std::move(icon),
                .last_launch = Core::LaunchTimestampCache::GetLaunchCount(id) == 0
                                   ? 0
                                   : Core::LaunchTimestampCache::GetLaunchTimestamp(id),
                .play_seconds = play_time_manager->GetPlayTime(id),
                .console = index.data(GameListItemPath::Switch2Role).toBool() ? 2 : 1,
            });
            if (std::getenv("EDEN_NX2_WINDOW_SHOTS") != nullptr && games.back().icon.isNull()) {
                std::vector<u8> raw;
                const auto loader = Loader::GetLoader(
                    *QtCommon::system,
                    QtCommon::vfs->OpenFile(games.back().path.toStdString(),
                                            FileSys::OpenMode::Read));
                const auto result = loader ? static_cast<int>(loader->ReadIcon(raw)) : -1;
                LOG_ERROR(Frontend, "No picture for {:016X}: result {} size {} starts {:02x}", id,
                          result, raw.size(),
                          fmt::join(raw.begin(), raw.begin() + std::min<size_t>(raw.size(), 32), " "));
            }
        }
    };
    visit(visit, QModelIndex{});
    home_view->SetGames(std::move(games));
    QTimer::singleShot(0, this, &MainWindow::AskSwitch1Files); // Opened on that row
    LOG_INFO(Frontend, "Console home: {} games", seen.size());
}

/// Creates the render window, game list, loading screen and status bar widgets.
void MainWindow::InitializeWidgets() {
    render_window = new GRenderWindow(this, input_subsystem);
    render_window->hide();

    game_list = new GameList(QtCommon::vfs, QtCommon::provider.get(), *play_time_manager,
                             *QtCommon::system, this);
    ui->horizontalLayout->addWidget(game_list);

    game_list_placeholder = new GameListPlaceholder(this);
    ui->horizontalLayout->addWidget(game_list_placeholder);
    game_list_placeholder->setVisible(false);
    InitializeHome();

    loading_screen = new LoadingScreen(this);
    loading_screen->hide();
    ui->horizontalLayout->addWidget(loading_screen);
    connect(loading_screen, &LoadingScreen::Hidden, this, [&] {
        loading_screen->Clear();
        if (emulation_running) {
            render_window->show();
            render_window->setFocus();
        }
    });

    multiplayer_state = new MultiplayerState(this, game_list->GetModel(), ui->action_Leave_Room,
                                             ui->action_Show_Room, *QtCommon::system);
    multiplayer_state->setVisible(false);

    // Create status bar
    message_label = new QLabel();
    // Configured separately for left alignment
    message_label->setFrameStyle(QFrame::NoFrame);
    message_label->setContentsMargins(4, 0, 4, 0);
    message_label->setAlignment(Qt::AlignLeft);
    statusBar()->addPermanentWidget(message_label, 1);

    shader_building_label = new QLabel();
    shader_building_label->setToolTip(tr("The amount of shaders currently being built"));
    res_scale_label = new QLabel();
    res_scale_label->setToolTip(tr("The current selected resolution scaling multiplier."));
    emu_speed_label = new QLabel();
    emu_speed_label->setToolTip(
        tr("Current emulation speed. Values higher or lower than 100% "
           "indicate emulation is running faster or slower than a Switch."));
    game_fps_label = new QLabel();
    game_fps_label->setToolTip(tr("How many frames per second the game is currently displaying. "
                                  "This will vary from game to game and scene to scene."));
    session_timer_label = new QLabel();
    session_timer_label->setToolTip(tr("Elapsed time since the game started, including pauses."));
    emu_frametime_label = new QLabel();
    emu_frametime_label->setToolTip(
        tr("Time taken to emulate a Switch frame, not counting framelimiting or v-sync. For "
           "full-speed emulation this should be at most 16.67 ms."));

    for (auto& label : {shader_building_label, res_scale_label, emu_speed_label, game_fps_label,
                        session_timer_label, emu_frametime_label}) {
        label->setVisible(false);
        label->setFrameStyle(QFrame::NoFrame);
        label->setContentsMargins(4, 0, 4, 0);
        statusBar()->addPermanentWidget(label);
    }

    firmware_label = new QLabel();
    firmware_label->setObjectName(QStringLiteral("FirmwareLabel"));
    firmware_label->setVisible(false);
    firmware_label->setContentsMargins(4, 0, 4, 0);
    firmware_label->setFocusPolicy(Qt::NoFocus);
    statusBar()->addPermanentWidget(firmware_label);

    statusBar()->addPermanentWidget(multiplayer_state->GetStatusText(), 0);
    statusBar()->addPermanentWidget(multiplayer_state->GetStatusIcon(), 0);

#ifdef YUZU_ENABLE_MCP
    // The widgets below are each inserted at 0, so this first one ends up rightmost of the group
    // (after TAS, volume and the other toggles).
    mcp_status_label = new QLabel();
    mcp_status_label->setObjectName(QStringLiteral("McpStatusLabel"));
    // Agent names, route names and tool names are client-supplied: never interpret them as rich
    // text (an <img src="\\host\share"> in a QLabel would be fetched).
    mcp_status_label->setTextFormat(Qt::PlainText);
    mcp_status_label->setFocusPolicy(Qt::NoFocus);
    mcp_status_label->setContentsMargins(4, 0, 4, 0);
    statusBar()->insertPermanentWidget(0, mcp_status_label);
#endif

    tas_label = new QLabel();
    tas_label->setObjectName(QStringLiteral("TASlabel"));
    tas_label->setFocusPolicy(Qt::NoFocus);
    statusBar()->insertPermanentWidget(0, tas_label);

    volume_popup = new QWidget(this);
    volume_popup->setWindowFlags(Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint | Qt::Popup);
    volume_popup->setLayout(new QVBoxLayout());
    volume_popup->setMinimumWidth(200);

    volume_slider = new QSlider(Qt::Horizontal);
    volume_slider->setObjectName(QStringLiteral("volume_slider"));
    volume_slider->setMaximum(200);
    volume_slider->setPageStep(5);
    volume_popup->layout()->addWidget(volume_slider);

    volume_button = new VolumeButton();
    volume_button->setObjectName(QStringLiteral("TogglableStatusBarButton"));
    volume_button->setFocusPolicy(Qt::NoFocus);
    volume_button->setCheckable(true);
    UpdateVolumeUI();
    connect(volume_slider, &QSlider::valueChanged, this, [this](int percentage) {
        Settings::values.audio_muted = false;
        const auto volume = static_cast<u8>(percentage);
        Settings::values.volume.SetValue(volume);
        UpdateVolumeUI();
    });
    connect(volume_button, &QPushButton::clicked, this, [&] {
        UpdateVolumeUI();
        volume_popup->setVisible(!volume_popup->isVisible());
        QRect rect = volume_button->geometry();
        QPoint bottomLeft = statusBar()->mapToGlobal(rect.topLeft());
        bottomLeft.setY(bottomLeft.y() - volume_popup->geometry().height());
        volume_popup->setGeometry(QRect(bottomLeft, QSize(rect.width(), rect.height())));
    });
    volume_button->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(volume_button, &QPushButton::customContextMenuRequested,
            [this](const QPoint& menu_location) {
                QMenu context_menu;
                context_menu.addAction(
                    Settings::values.audio_muted ? tr("Unmute") : tr("Mute"), [this] {
                        Settings::values.audio_muted = !Settings::values.audio_muted;
                        UpdateVolumeUI();
                    });

                context_menu.addAction(tr("Reset Volume"), [this] {
                    Settings::values.volume.SetValue(100);
                    UpdateVolumeUI();
                });

                context_menu.exec(volume_button->mapToGlobal(menu_location));
                volume_button->repaint();
            });
    connect(volume_button, &VolumeButton::VolumeChanged, this, &MainWindow::UpdateVolumeUI);

    statusBar()->insertPermanentWidget(0, volume_button);

#ifdef HAS_RESHADE
    post_shader_status_button = new QPushButton();
    post_shader_status_button->setObjectName(QStringLiteral("TogglableStatusBarButton"));
    post_shader_status_button->setFocusPolicy(Qt::NoFocus);
    post_shader_status_button->setCheckable(true);
    connect(post_shader_status_button, &QPushButton::clicked, this, [this] {
        const bool enabled = Settings::values.post_shader_enabled.GetValue();
        Settings::values.post_shader_enabled.SetValue(!enabled);
        UpdatePostShaderText();
    });
    UpdatePostShaderText();
    post_shader_status_button->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(post_shader_status_button, &QPushButton::customContextMenuRequested,
            [this](const QPoint& menu_location) {
                QMenu context_menu;

                for (auto const& preset : VideoCore::GetFxPresetCatalog()) {
                    context_menu.addAction(QString::fromStdString(preset.name),
                                           [this, name = preset.name] {
                                               VideoCore::ApplyFxPreset(name);
                                               Settings::values.post_shader_enabled.SetValue(true);
                                               UpdatePostShaderText();
                                           });
                }

                context_menu.addSeparator();
                context_menu.addAction(tr("Configure Effects..."), this,
                                       &MainWindow::OnPostProcessingShaders);

                context_menu.exec(post_shader_status_button->mapToGlobal(menu_location));
                post_shader_status_button->repaint();
            });
    statusBar()->insertPermanentWidget(0, post_shader_status_button);
#endif

    // setup AA button
    aa_status_button = new QPushButton();
    aa_status_button->setObjectName(QStringLiteral("TogglableStatusBarButton"));
    aa_status_button->setFocusPolicy(Qt::NoFocus);
    connect(aa_status_button, &QPushButton::clicked, [&] {
        if (!Common::UpscalerStatus::Get().empty() || Common::UpscalerStatus::UserOff()) {
            const bool turn_on = Common::UpscalerStatus::UserOff();
            Common::UpscalerStatus::SetUserOff(!turn_on);
            if (turn_on) {
                KeepForGame(Settings::values.anti_aliasing);
                Settings::values.anti_aliasing.SetValue(Settings::AntiAliasing::None);
            }
            UpdateAAText();
            StoreGameChoices();
            return;
        }
        auto aa_mode = Settings::values.anti_aliasing.GetValue();
        aa_mode = Settings::AntiAliasing(u32(aa_mode) + 1);
        if (u32(aa_mode) > u32(Settings::EnumMetadata<Settings::AntiAliasing>::GetLast()))
            aa_mode = Settings::EnumMetadata<Settings::AntiAliasing>::GetFirst();
        KeepForGame(Settings::values.anti_aliasing);
        Settings::values.anti_aliasing.SetValue(aa_mode);
        aa_status_button->setChecked(true);
        UpdateAAText();
        StoreGameChoices();
    });
    UpdateAAText();
    aa_status_button->setCheckable(true);
    aa_status_button->setChecked(true);
    aa_status_button->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(aa_status_button, &QPushButton::customContextMenuRequested,
            [this](const QPoint& menu_location) {
                QMenu context_menu;
                // The emulator's own filter, over the game's image: the current one is checked.
                const auto current = Settings::values.anti_aliasing.GetValue();
                for (auto const& aa_text_pair : ConfigurationShared::anti_aliasing_texts_map) {
                    QAction* action =
                        context_menu.addAction(aa_text_pair.second, [this, aa_text_pair] {
                            KeepForGame(Settings::values.anti_aliasing);
                            Settings::values.anti_aliasing.SetValue(aa_text_pair.first);
                            UpdateAAText();
                            StoreGameChoices();
                        });
                    action->setCheckable(true);
                    action->setChecked(aa_text_pair.first == current);
                }
                context_menu.exec(aa_status_button->mapToGlobal(menu_location));
                aa_status_button->repaint();
            });
    statusBar()->insertPermanentWidget(0, aa_status_button);

    // Setup Filter button
    filter_status_button = new QPushButton();
    filter_status_button->setObjectName(QStringLiteral("TogglableStatusBarButton"));
    filter_status_button->setFocusPolicy(Qt::NoFocus);
    connect(filter_status_button, &QPushButton::clicked, this, &MainWindow::OnToggleAdaptingFilter);
    UpdateFilterText();
    filter_status_button->setCheckable(true);
    filter_status_button->setChecked(true);
    filter_status_button->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(filter_status_button, &QPushButton::customContextMenuRequested,
            [this](const QPoint& menu_location) {
                QMenu context_menu;
                for (auto const& filter_text_pair : ConfigurationShared::scaling_filter_texts_map) {
                    context_menu.addAction(filter_text_pair.second, [this, filter_text_pair] {
                        KeepForGame(Settings::values.scaling_filter);
                        Settings::values.scaling_filter.SetValue(filter_text_pair.first);
                        UpdateFilterText();
                        StoreGameChoices();
                    });
                }
                context_menu.exec(filter_status_button->mapToGlobal(menu_location));
                filter_status_button->repaint();
            });
    statusBar()->insertPermanentWidget(0, filter_status_button);

    // Setup Dock button
    dock_status_button = new QPushButton();
    dock_status_button->setObjectName(QStringLiteral("DockingStatusBarButton"));
    dock_status_button->setFocusPolicy(Qt::NoFocus);
    connect(dock_status_button, &QPushButton::clicked, this, &MainWindow::OnToggleDockedMode);
    dock_status_button->setCheckable(true);
    UpdateDockedButton();
    dock_status_button->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(dock_status_button, &QPushButton::customContextMenuRequested,
            [this](const QPoint& menu_location) {
                QMenu context_menu;

                for (auto const& pair : ConfigurationShared::use_docked_mode_texts_map) {
                    context_menu.addAction(pair.second, [this, &pair] {
                        if (pair.first != Settings::values.use_docked_mode.GetValue()) {
                            OnToggleDockedMode();
                        }
                    });
                }
                context_menu.exec(dock_status_button->mapToGlobal(menu_location));
                dock_status_button->repaint();
            });
    statusBar()->insertPermanentWidget(0, dock_status_button);

    // Setup Graphics Path button (Emulated GPU / NVN), takes effect at the next game start
    graphics_path_button = new QPushButton();
    graphics_path_button->setObjectName(QStringLiteral("TogglableStatusBarButton"));
    graphics_path_button->setCheckable(true);
    graphics_path_button->setFocusPolicy(Qt::NoFocus);
    graphics_path_button->setToolTip(
        tr("Graphics path for Switch 2 games. Takes effect at the next game start."));
    connect(graphics_path_button, &QPushButton::clicked, this, &MainWindow::OnToggleGraphicsPath);
    UpdateGraphicsPathButton();
    graphics_path_button->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(graphics_path_button, &QPushButton::customContextMenuRequested,
            [this](const QPoint& menu_location) {
                QMenu context_menu;
                for (auto const& pair : ConfigurationShared::graphics_path_texts_map) {
                    context_menu.addAction(pair.second, [this, pair] {
                        Settings::values.graphics_path.SetValue(pair.first);
                        UpdateGraphicsPathButton();
                    });
                }
                context_menu.exec(graphics_path_button->mapToGlobal(menu_location));
                graphics_path_button->repaint();
            });
    statusBar()->insertPermanentWidget(0, graphics_path_button);

    // Setup GPU Accuracy button
    gpu_accuracy_button = new QPushButton();
    gpu_accuracy_button->setObjectName(QStringLiteral("GPUStatusBarButton"));
    gpu_accuracy_button->setCheckable(true);
    gpu_accuracy_button->setFocusPolicy(Qt::NoFocus);
    connect(gpu_accuracy_button, &QPushButton::clicked, this, &MainWindow::OnToggleGpuAccuracy);
    UpdateGPUAccuracyButton();
    gpu_accuracy_button->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(gpu_accuracy_button, &QPushButton::customContextMenuRequested,
            [this](const QPoint& menu_location) {
                QMenu context_menu;

                for (auto const& gpu_accuracy_pair : ConfigurationShared::gpu_accuracy_texts_map) {
                    context_menu.addAction(gpu_accuracy_pair.second, [this, gpu_accuracy_pair] {
                        KeepForGame(Settings::values.gpu_accuracy);
                        Settings::values.gpu_accuracy.SetValue(gpu_accuracy_pair.first);
                        StoreGameChoices();
                        UpdateGPUAccuracyButton();
                    });
                }
                context_menu.exec(gpu_accuracy_button->mapToGlobal(menu_location));
                gpu_accuracy_button->repaint();
            });
    statusBar()->insertPermanentWidget(0, gpu_accuracy_button);

    // Setup Renderer API button
    renderer_status_button = new QPushButton();
    renderer_status_button->setObjectName(QStringLiteral("RendererStatusBarButton"));
    renderer_status_button->setCheckable(true);
    renderer_status_button->setFocusPolicy(Qt::NoFocus);
    connect(renderer_status_button, &QPushButton::clicked, this, &MainWindow::OnToggleGraphicsAPI);
    UpdateAPIText();
    renderer_status_button->setCheckable(true);
    renderer_status_button->setChecked(Settings::values.renderer_backend.GetValue() ==
                                       Settings::RendererBackend::Vulkan);
    renderer_status_button->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(renderer_status_button, &QPushButton::customContextMenuRequested,
            [this](const QPoint& menu_location) {
                QMenu context_menu;

                for (auto const& renderer_backend_pair :
                     ConfigurationShared::renderer_backend_texts_map) {
                    if (renderer_backend_pair.first == Settings::RendererBackend::Null) {
                        continue;
                    }
                    context_menu.addAction(
                        renderer_backend_pair.second, [this, renderer_backend_pair] {
                            Settings::values.renderer_backend.SetValue(renderer_backend_pair.first);
                            UpdateAPIText();
                        });
                }
                context_menu.exec(renderer_status_button->mapToGlobal(menu_location));
                renderer_status_button->repaint();
            });
    statusBar()->insertPermanentWidget(0, renderer_status_button);

    // Setup Refresh Button
    refresh_button = new QPushButton();
    refresh_button->setIcon(QtCommon::Icons::Get(QStringLiteral("view-refresh")));
    refresh_button->setObjectName(QStringLiteral("RefreshButton"));
    refresh_button->setFocusPolicy(Qt::NoFocus);
    connect(refresh_button, &QPushButton::clicked, this, &MainWindow::OnGameListRefresh);

    statusBar()->insertPermanentWidget(0, refresh_button);

    for (auto* layout : statusBar()->findChildren<QHBoxLayout*>()) {
        if (layout->indexOf(refresh_button) != -1) {
            layout->setSpacing(4);
            break;
        }
    }

    InitializeGameBar();
}

void MainWindow::InitializeDebugWidgets() {
    QMenu* debug_menu = ui->menu_View_Debugging;

    controller_dialog = new ControllerDialog(QtCommon::system->HIDCore(), input_subsystem, this);
    controller_dialog->hide();
    debug_menu->addAction(controller_dialog->toggleViewAction());
}

void MainWindow::InitializeRecentFileMenuActions() {
    for (int i = 0; i < max_recent_files_item; ++i) {
        actions_recent_files[i] = new QAction(this);
        actions_recent_files[i]->setVisible(false);
        connect(actions_recent_files[i], &QAction::triggered, this, &MainWindow::OnMenuRecentFile);

        ui->menu_recent_files->addAction(actions_recent_files[i]);
    }
    ui->menu_recent_files->addSeparator();
    QAction* action_clear_recent_files = new QAction(this);
    action_clear_recent_files->setText(tr("&Clear Recent Files"));
    connect(action_clear_recent_files, &QAction::triggered, this, [this] {
        UISettings::values.recent_files.clear();
        UpdateRecentFiles();
    });
    ui->menu_recent_files->addAction(action_clear_recent_files);

    UpdateRecentFiles();
}

void MainWindow::LinkActionShortcut(QAction* action, const QString& action_name,
                                    const bool tas_allowed) {
    static const auto main_window = std::string("Main Window");
    action->setShortcut(hotkey_registry.GetKeySequence(main_window, action_name.toStdString()));
    action->setShortcutContext(
        hotkey_registry.GetShortcutContext(main_window, action_name.toStdString()));
    action->setAutoRepeat(false);

    this->addAction(action);

    auto* controller =
        QtCommon::system->HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    const auto* controller_hotkey =
        hotkey_registry.GetControllerHotkey(main_window, action_name.toStdString(), controller);
    connect(
        controller_hotkey, &ControllerShortcut::Activated, this,
        [action, tas_allowed, this] {
            auto [tas_status, current_tas_frame, total_tas_frames] =
                input_subsystem->GetTas()->GetStatus();
            if (tas_allowed || tas_status == InputCommon::TasInput::TasState::Stopped) {
                action->trigger();
            }
        },
        Qt::QueuedConnection);
}

void MainWindow::InitializeHotkeys() {
    hotkey_registry.LoadHotkeys();

    LinkActionShortcut(ui->action_Load_File, QStringLiteral("Load File"));
    LinkActionShortcut(ui->action_Exit, QStringLiteral("Exit Eglantine"));
    LinkActionShortcut(ui->action_Restart, QStringLiteral("Restart Emulation"));
    LinkActionShortcut(ui->action_Pause, QStringLiteral("Continue/Pause Emulation"));
    LinkActionShortcut(ui->action_Stop, QStringLiteral("Stop Emulation"));
    LinkActionShortcut(ui->action_Show_Filter_Bar, QStringLiteral("Toggle Filter Bar"));
    LinkActionShortcut(ui->action_Show_Status_Bar, QStringLiteral("Toggle Status Bar"));
    LinkActionShortcut(ui->action_Show_Performance_Overlay,
                       QStringLiteral("Toggle Performance Overlay"));
    LinkActionShortcut(ui->action_Fullscreen, QStringLiteral("Fullscreen"));
    LinkActionShortcut(ui->action_Capture_Screenshot, QStringLiteral("Capture Screenshot"));
    LinkActionShortcut(ui->action_TAS_Start, QStringLiteral("TAS Start/Stop"), true);
    LinkActionShortcut(ui->action_TAS_Record, QStringLiteral("TAS Record"), true);
    LinkActionShortcut(ui->action_TAS_Reset, QStringLiteral("TAS Reset"), true);
    LinkActionShortcut(ui->action_View_Lobby, QStringLiteral("Browse Public Game Lobby"));
    LinkActionShortcut(ui->action_Start_Room, QStringLiteral("Create Room"));
    LinkActionShortcut(ui->action_Connect_To_Room, QStringLiteral("Direct Connect to Room"));
    LinkActionShortcut(ui->action_Show_Room, QStringLiteral("Show Current Room"));
    LinkActionShortcut(ui->action_Leave_Room, QStringLiteral("Leave Room"));
    LinkActionShortcut(ui->action_Configure, QStringLiteral("Configure"));
    LinkActionShortcut(ui->action_Configure_Current_Game, QStringLiteral("Configure Current Game"));

    static const QString main_window = QStringLiteral("Main Window");
    const auto connect_shortcut = [&]<typename Fn>(const QString& action_name, const Fn& function) {
        const auto* hotkey =
            hotkey_registry.GetHotkey(main_window.toStdString(), action_name.toStdString(), this);
        auto* controller =
            QtCommon::system->HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
        const auto* controller_hotkey = hotkey_registry.GetControllerHotkey(
            main_window.toStdString(), action_name.toStdString(), controller);
        connect(hotkey, &QShortcut::activated, this, function);
        connect(controller_hotkey, &ControllerShortcut::Activated, this, function,
                Qt::QueuedConnection);
    };

    connect_shortcut(QStringLiteral("Exit Fullscreen"), [&] {
        if (emulation_running && ui->action_Fullscreen->isChecked()) {
            ui->action_Fullscreen->setChecked(false);
            ToggleFullscreen();
        }
    });
    connect_shortcut(QStringLiteral("Change Adapting Filter"), &MainWindow::OnToggleAdaptingFilter);
    connect_shortcut(QStringLiteral("Change Docked Mode"), &MainWindow::OnToggleDockedMode);
    connect_shortcut(QStringLiteral("Change GPU Mode"), &MainWindow::OnToggleGpuAccuracy);
    connect_shortcut(QStringLiteral("Audio Mute/Unmute"), &MainWindow::OnMute);
    connect_shortcut(QStringLiteral("Audio Volume Down"), &MainWindow::OnDecreaseVolume);
    connect_shortcut(QStringLiteral("Audio Volume Up"), &MainWindow::OnIncreaseVolume);

    connect_shortcut(QStringLiteral("Toggle Framerate Limit"), [this] {
        Settings::ToggleStandardMode();
        SetFPSSuffix();
    });

    connect_shortcut(QStringLiteral("Toggle Turbo Speed"), [this] {
        Settings::ToggleTurboMode();
        SetFPSSuffix();
    });

    connect_shortcut(QStringLiteral("Toggle Slow Speed"), [this] {
        Settings::ToggleSlowMode();
        SetFPSSuffix();
    });

    connect_shortcut(QStringLiteral("Toggle Renderdoc Capture"), [] {
        if (Settings::values.enable_renderdoc_hotkey) {
            QtCommon::system->GetRenderdocAPI().ToggleCapture();
        }
    });
    connect_shortcut(QStringLiteral("Toggle Mouse Panning"), [&] {
        Settings::values.mouse_panning = !Settings::values.mouse_panning;
        if (Settings::values.mouse_panning) {
            render_window->installEventFilter(render_window);
            render_window->setAttribute(Qt::WA_Hover, true);
        }
    });
}

void MainWindow::SetDefaultUIGeometry() {
    // geometry: 53% of the window contents are in the upper screen half, 47% in the lower half
    const QRect screenRect = QGuiApplication::primaryScreen()->geometry();

    const int w = screenRect.width() * 2 / 3;
    const int h = screenRect.height() * 2 / 3;
    const int x = (screenRect.x() + screenRect.width()) / 2 - w / 2;
    const int y = (screenRect.y() + screenRect.height()) / 2 - h * 53 / 100;

    setGeometry(x, y, w, h);
}

void MainWindow::RestoreUIState() {
    setWindowFlags(windowFlags() & ~Qt::FramelessWindowHint);
    restoreGeometry(UISettings::values.geometry);
    // Work-around because the games list isn't supposed to be full screen
    if (isFullScreen()) {
        showNormal();
    }
    restoreState(UISettings::values.state);
    render_window->setWindowFlags(render_window->windowFlags() & ~Qt::FramelessWindowHint);
    render_window->restoreGeometry(UISettings::values.renderwindow_geometry);

    game_list->LoadInterfaceLayout();

    ui->action_Single_Window_Mode->setChecked(UISettings::values.single_window_mode.GetValue());
    ToggleWindowMode();

    ui->action_Fullscreen->setChecked(UISettings::values.fullscreen.GetValue());

    ui->action_Enable_Overlay_Applet->setChecked(Settings::values.enable_overlay.GetValue());

    ui->action_Show_Filter_Bar->setChecked(UISettings::values.show_filter_bar.GetValue());
    game_list->SetFilterVisible(ui->action_Show_Filter_Bar->isChecked());

    ui->action_Show_Status_Bar->setChecked(UISettings::values.show_status_bar.GetValue());
    statusBar()->setVisible(ui->action_Show_Status_Bar->isChecked());

    ui->action_Show_Performance_Overlay->setChecked(
        UISettings::values.show_perf_overlay.GetValue());
    if (perf_overlay)
        perf_overlay->setVisible(ui->action_Show_Performance_Overlay->isChecked());
    ui->action_Show_Shader_Status_Overlay->setChecked(
        UISettings::values.show_shader_status_overlay.GetValue());
    UpdateShaderStatusOverlay();
    Debugger::ToggleConsole();
}

void MainWindow::OnAppFocusStateChanged(Qt::ApplicationState state) {
    if (state != Qt::ApplicationHidden && state != Qt::ApplicationInactive &&
        state != Qt::ApplicationActive) {
        LOG_DEBUG(Frontend, "ApplicationState unusual flag: {} ", state);
    }
    const bool away = (state & (Qt::ApplicationHidden | Qt::ApplicationInactive)) != 0 ||
                      state == Qt::ApplicationSuspended;
    Settings::muted_in_background = away && UISettings::values.mute_when_in_background.GetValue();
    if (!emulation_running) {
        return;
    }
    if (UISettings::values.pause_when_in_background) {
        if (QtCommon::emu_thread->IsRunning() &&
            (state & (Qt::ApplicationHidden | Qt::ApplicationInactive))) {
            auto_paused = true;
            OnPauseGame();
        } else if (!QtCommon::emu_thread->IsRunning() && auto_paused &&
                   (state & Qt::ApplicationActive)) {
            auto_paused = false;
            OnStartGame();
        }
    }
}

void MainWindow::ConnectWidgetEvents() {
    connect(game_list, &GameList::BootGame, this, &MainWindow::BootGameFromList);
    connect(game_list, &GameList::GameChosen, this, &MainWindow::OnGameListLoadFile);
    connect(game_list, &GameList::OpenDirectory, this, &MainWindow::OnGameListOpenDirectory);
    connect(game_list, &GameList::OpenFolderRequested, this, &MainWindow::OnGameListOpenFolder);
    connect(game_list, &GameList::OpenTransferableShaderCacheRequested, this,
            [this](u64 program_id) { QtCommon::Path::OpenShaderCache(program_id, this); });
    connect(game_list, &GameList::RemoveInstalledEntryRequested, this,
            &MainWindow::OnGameListRemoveInstalledEntry);
    connect(game_list, &GameList::RemoveFileRequested, this, &MainWindow::OnGameListRemoveFile);
    connect(game_list, &GameList::RemovePlayTimeRequested, this,
            &MainWindow::OnGameListRemovePlayTimeData);
    connect(game_list, &GameList::SetPlayTimeRequested, this, &MainWindow::OnGameListSetPlayTime);
    connect(game_list, &GameList::DumpRomFSRequested, this, &MainWindow::OnGameListDumpRomFS);
    connect(game_list, &GameList::VerifyIntegrityRequested, this,
            &MainWindow::OnGameListVerifyIntegrity);
    connect(game_list, &GameList::ConvertToNupRequested, this, &MainWindow::OnGameListConvertToNup);
    static bool scan_started = false;
    if (!std::exchange(scan_started, true)) {
        StartScanFromEnvironment();
    }
    connect(game_list, &GameList::PrepareShaderWarmRequested, this,
            &MainWindow::OnGameListPrepareShaderWarm);
    connect(game_list, &GameList::DeleteShaderWarmRequested, this,
            &MainWindow::OnGameListDeleteShaderWarm);
    connect(game_list, &GameList::ExtractNupRequested, this, &MainWindow::OnGameListExtractNup);
    connect(game_list, &GameList::ExtractMusicRequested, this, &MainWindow::OnGameListExtractMusic);
    connect(game_list, &GameList::EditNupMetadataRequested, this,
            &MainWindow::OnGameListEditNupMetadata);
#ifdef EGLANTINE_NX_TOOLS
    nx_tools = new NxTools(QtCommon::vfs, this, [this] { return PrepareNxWrite(); });
    connect(nx_tools, &NxTools::RunningChanged, game_list, &GameList::SetNxToolRunning);
    connect(nx_tools, &NxTools::ArchivesChanged, this, &MainWindow::OnGameListRefresh);
    connect(nx_tools, &NxTools::ArchiveWriteFinished, this, [this] {
        nx_write_in_progress = false;
        if (!close_pending) {
            QtCommon::Game::ResetMetadata(false);
            game_list->SetScanEnabled(true);
            game_list->PopulateAsync(UISettings::values.game_dirs);
        }
    });
    connect(game_list, &GameList::ConvertToNxRequested, nx_tools, &NxTools::ConvertToNx);
    connect(game_list, &GameList::ExtractNxRequested, nx_tools, &NxTools::ExtractNx);
    connect(game_list, &GameList::AddToNxRequested, nx_tools, &NxTools::AddToNx);
    connect(game_list, &GameList::RemoveFromNxRequested, nx_tools, &NxTools::RemoveFromNx);
    connect(game_list, &GameList::EditNxMetadataRequested, nx_tools, &NxTools::EditNxMetadata);
#endif
    connect(game_list, &GameList::CopyTIDRequested, this, &MainWindow::OnGameListCopyTID);
    connect(game_list, &GameList::CreateShortcut, this, &MainWindow::OnGameListCreateShortcut);
    connect(game_list, &GameList::AddDirectory, this, &MainWindow::OnGameListAddDirectory);
    connect(game_list_placeholder, &GameListPlaceholder::AddDirectory, this,
            &MainWindow::OnGameListAddDirectory);
    connect(game_list, &GameList::ShowList, this, &MainWindow::OnGameListShowList);
    connect(game_list, &GameList::PopulatingCompleted,
            [this] { multiplayer_state->UpdateGameList(game_list->GetModel()); });
    connect(game_list, &GameList::SaveConfig, this, &MainWindow::OnSaveConfig);
    connect(game_list, &GameList::GameListModeRequested, this, &MainWindow::SetGameListMode);
    connect(game_list, &GameList::ShowGameNameToggleRequested, this,
            &MainWindow::ToggleShowGameName);
    connect(game_list, &GameList::GameIconSizeRequested, this, &MainWindow::SetGameIconSize);

    connect(game_list, &GameList::OpenPerGameGeneralRequested, this,
            &MainWindow::OnGameListOpenPerGameProperties);
    connect(game_list, &GameList::ResetRecommendedSettingsPromptRequested, this,
            [this](u64 program_id) {
                UISettings::values.skipped_recommended_settings.erase(program_id);
                asked_recommended_settings.erase(program_id);
                const bool players_were_global = Settings::values.players.UsingGlobal();
                config->SaveAllValues();
                Settings::values.players.SetGlobal(players_were_global);
            });

    connect(this, &MainWindow::UpdateInstallProgress, this, &MainWindow::IncrementInstallProgress);

    // Software Keyboard Applet
    connect(this, &MainWindow::EmulationStarting, this, &MainWindow::SoftwareKeyboardExit);
    connect(this, &MainWindow::EmulationStopping, this, &MainWindow::SoftwareKeyboardExit);

    connect(&status_bar_update_timer, &QTimer::timeout, this, &MainWindow::UpdateStatusBar);

    connect(this, &MainWindow::UpdateThemedIcons, multiplayer_state,
            &MultiplayerState::UpdateThemedIcons);
}

void MainWindow::InitializeMenuIcons() {
    // Checkable actions keep no icon: Fusion draws a checked action's icon in place of its
    // check mark, which hides the state.
    const std::initializer_list<std::pair<QAction*, const char*>> icons{
        // File
        {ui->action_Install_File_NAND, "hard-drive-download"},
        {ui->action_Load_File, "file-input"},
        {ui->action_Load_Folder, "folder-open"},
        {ui->menu_recent_files->menuAction(), "history"},
        {ui->action_Load_Amiibo, "nfc"},
        {ui->menuOpen_Eden_Folders->menuAction(), "folders"},
        {ui->action_Root_Data_Folder, "folder-root"},
        {ui->action_NAND_Folder, "chip"},
        {ui->action_SDMC_Folder, "sd_card"},
        {ui->action_Mod_Folder, "folder-cog"},
        {ui->action_Log_Folder, "scroll-text"},
        {ui->action_Exit, "log-out"},
        // Emulation
        {ui->action_Pause, "pause"},
        {ui->action_Stop, "square"},
        {ui->action_Restart, "rotate-ccw"},
        {ui->action_Configure, "settings"},
        {ui->action_Configure_Current_Game, "sliders-vertical"},
        // View
        {ui->action_Customize_Home_Screen, "customize"},
        {ui->action_Post_Processing_Shaders, "sparkles"},
        {ui->menu_Reset_Window_Size->menuAction(), "scaling"},
        {ui->menu_View_Debugging->menuAction(), "bug"},
        {ui->menu_Game_List_Mode->menuAction(), "layout-list"},
        {ui->menuGame_Icon_Size->menuAction(), "image"},
        // Tools
        {ui->action_Install_Keys, "key-round"},
        {ui->menuInstall_Firmware->menuAction(), "microchip"},
        {ui->action_Firmware_From_Folder, "folder"},
        {ui->action_Firmware_From_ZIP, "file-archive"},
        {ui->action_Verify_installed_contents, "shield-check"},
        {ui->action_Data_Manager, "database"},
        {ui->menu_cabinet_applet->menuAction(), "nfc"},
        {ui->action_Launch_Cabinet_Nickname_Owner, "user-pen"},
        {ui->action_Launch_Cabinet_Eraser, "user-trash"},
        {ui->action_Launch_Cabinet_Restorer, "archive-restore"},
        {ui->action_Launch_Cabinet_Formatter, "eraser"},
        {ui->menu_Applets->menuAction(), "app-window"},
        {ui->action_Launch_QLaunch, "house"},
        {ui->action_Launch_MiiEdit, "smile"},
        {ui->action_Launch_Controller, "gamepad-2"},
        {ui->action_Launch_PhotoViewer, "images"},
        {ui->menu_Create_Shortcuts->menuAction(), "link"},
        {ui->action_Desktop, "monitor"},
        {ui->action_Application_Menu, "layout-grid"},
        {ui->action_Capture_Screenshot, "camera"},
        {ui->menuTAS->menuAction(), "keyboard"},
        {ui->action_TAS_Start, "play"},
        {ui->action_TAS_Record, "circle-dot"},
        {ui->action_TAS_Reset, "rotate-ccw"},
        {ui->action_Configure_Tas, "settings"},
        // Multiplayer
        {ui->action_View_Lobby, "globe"},
        {ui->action_Start_Room, "circle-plus"},
        {ui->action_Connect_To_Room, "plug"},
        {ui->action_Show_Room, "users"},
        {ui->action_Leave_Room, "door-open"},
        // Help
        {ui->action_Open_Mods_Page, "puzzle"},
        {ui->action_Open_UserHandbook, "book-open"},
        {ui->action_Check_For_Updates, "circle-fading-arrow-up"},
        {ui->action_Version_Manager, "layers"},
        {ui->action_About, "info"},
        {ui->action_Eden_Dependencies, "package"},
        {ui->action_Restore_Previous_Version, "undo-2"},
    };
    for (const auto& [action, name] : icons) {
        action->setIcon(QtCommon::Icons::Get(QString::fromLatin1(name)));
    }
}

void MainWindow::ConnectMenuEvents() {
    const auto connect_menu = [&]<typename Fn>(QAction* action, const Fn& event_fn) {
        connect(action, &QAction::triggered, this, event_fn);
        // Add actions to this window so that hiding menus in fullscreen won't disable them
        addAction(action);
        // Add actions to the render window so that they work outside of single window mode
        render_window->addAction(action);
    };

    // File
    connect_menu(ui->action_Load_File, &MainWindow::OnMenuLoadFile);
    connect_menu(ui->action_Load_Folder, &MainWindow::OnMenuLoadFolder);
    connect_menu(ui->action_Install_File_NAND, &MainWindow::OnMenuInstallToNAND);
    connect_menu(ui->action_Exit, &QMainWindow::close);
    connect_menu(ui->action_Load_Amiibo, &MainWindow::OnLoadAmiibo);

    // Emulation
    connect_menu(ui->action_Pause, &MainWindow::OnPauseContinueGame);
    connect_menu(ui->action_Stop, &MainWindow::OnStopGame);
    connect_menu(ui->action_Open_Mods_Page, &MainWindow::OnOpenModsPage);
    connect_menu(ui->action_Open_UserHandbook, &MainWindow::OnOpenUserHandbook);
    connect_menu(ui->action_Restart, &MainWindow::OnRestartGame);
    connect_menu(ui->action_Configure, &MainWindow::OnConfigure);
    connect_menu(ui->action_Configure_Current_Game, &MainWindow::OnConfigurePerGame);

    // View
    connect_menu(ui->action_Fullscreen, &MainWindow::ToggleFullscreen);
    connect_menu(ui->action_Single_Window_Mode, &MainWindow::ToggleWindowMode);
    connect_menu(ui->action_Show_Filter_Bar, &MainWindow::OnToggleFilterBar);
    connect_menu(ui->action_Show_Status_Bar, &MainWindow::OnToggleStatusBar);
    connect(ui->action_Customize_Home_Screen, &QAction::triggered, this,
            [this] { game_list->ShowCustomizePanel(true); });
    connect_menu(ui->action_Show_Performance_Overlay, &MainWindow::OnTogglePerfOverlay);
    connect_menu(ui->action_Show_Shader_Status_Overlay, &MainWindow::UpdateShaderStatusOverlay);
#ifdef HAS_RESHADE
    connect_menu(ui->action_Post_Processing_Shaders, &MainWindow::OnPostProcessingShaders);
#else
    ui->action_Post_Processing_Shaders->setVisible(false);
#endif

    connect_menu(ui->action_Reset_Window_Size_720, &MainWindow::ResetWindowSize720);
    connect_menu(ui->action_Reset_Window_Size_900, &MainWindow::ResetWindowSize900);
    connect_menu(ui->action_Reset_Window_Size_1080, &MainWindow::ResetWindowSize1080);
    ui->menu_Reset_Window_Size->addActions({ui->action_Reset_Window_Size_720,
                                            ui->action_Reset_Window_Size_900,
                                            ui->action_Reset_Window_Size_1080});

    connect_menu(ui->action_Grid_View, &MainWindow::SetGridView);
    connect_menu(ui->action_Tree_View, &MainWindow::SetTreeView);
    connect_menu(ui->action_Carousel_View, &MainWindow::SetCarouselView);

    game_size_actions = new QActionGroup(this);
    // The bar's slider also reaches the sizes between these, which leave none checked.
    game_size_actions->setExclusionPolicy(QActionGroup::ExclusionPolicy::ExclusiveOptional);

    for (size_t i = 0; i < default_game_icon_sizes.size(); i++) {
        const auto size = default_game_icon_sizes[i].first;
        QAction* action = ui->menuGame_Icon_Size->addAction(GetTranslatedGameIconSize(i));
        action->setCheckable(true);
        game_size_actions->addAction(action);

        connect(action, &QAction::triggered, this, [this, size](bool checked) {
            if (checked) {
                SetGameIconSize(size);
            }
        });
    }

    SyncIconSizeActions();

    ui->action_Show_Game_Name->setChecked(UISettings::values.show_game_name.GetValue());
    connect(ui->action_Show_Game_Name, &QAction::triggered, this, &MainWindow::ToggleShowGameName);

    // Multiplayer
    connect(ui->action_View_Lobby, &QAction::triggered, multiplayer_state,
            &MultiplayerState::OnViewLobby);
    connect(ui->action_Start_Room, &QAction::triggered, multiplayer_state,
            &MultiplayerState::OnCreateRoom);
    connect(ui->action_Leave_Room, &QAction::triggered, multiplayer_state,
            &MultiplayerState::OnCloseRoom);
    connect(ui->action_Connect_To_Room, &QAction::triggered, multiplayer_state,
            &MultiplayerState::OnDirectConnectToRoom);
    connect(ui->action_Show_Room, &QAction::triggered, multiplayer_state,
            &MultiplayerState::OnOpenNetworkRoom);
    connect(multiplayer_state, &MultiplayerState::SaveConfig, this, &MainWindow::OnSaveConfig);
    connect(multiplayer_state, &MultiplayerState::RequestProfileConfiguration, this,
            &MainWindow::OnConfigureProfiles);

    // Tools
    connect_menu(ui->action_Launch_PhotoViewer, [this] {
        LaunchFirmwareApplet(u64(Service::AM::AppletProgramId::PhotoViewer), std::nullopt);
    });
    connect_menu(ui->action_Launch_MiiEdit, [this] {
        LaunchFirmwareApplet(u64(Service::AM::AppletProgramId::MiiEdit), std::nullopt);
    });
    connect_menu(ui->action_Launch_Controller, [this] {
        LaunchFirmwareApplet(u64(Service::AM::AppletProgramId::Controller), std::nullopt);
    });
    connect_menu(ui->action_Launch_QLaunch, [this] {
        LaunchFirmwareApplet(u64(Service::AM::AppletProgramId::QLaunch), std::nullopt);
    });
    // Tools (cabinet)
    connect_menu(ui->action_Launch_Cabinet_Nickname_Owner, [this] {
        LaunchFirmwareApplet(u64(Service::AM::AppletProgramId::Cabinet),
                             {Service::NFP::CabinetMode::StartNicknameAndOwnerSettings});
    });
    connect_menu(ui->action_Launch_Cabinet_Eraser, [this] {
        LaunchFirmwareApplet(u64(Service::AM::AppletProgramId::Cabinet),
                             {Service::NFP::CabinetMode::StartGameDataEraser});
    });
    connect_menu(ui->action_Launch_Cabinet_Restorer, [this] {
        LaunchFirmwareApplet(u64(Service::AM::AppletProgramId::Cabinet),
                             {Service::NFP::CabinetMode::StartRestorer});
    });
    connect_menu(ui->action_Launch_Cabinet_Formatter, [this] {
        LaunchFirmwareApplet(u64(Service::AM::AppletProgramId::Cabinet),
                             {Service::NFP::CabinetMode::StartFormatter});
    });

    connect_menu(ui->action_Desktop, &MainWindow::OnCreateHomeMenuDesktopShortcut);
    connect_menu(ui->action_Application_Menu, &MainWindow::OnCreateHomeMenuApplicationMenuShortcut);
    connect_menu(ui->action_Capture_Screenshot, &MainWindow::OnCaptureScreenshot);

    // TAS
    connect_menu(ui->action_TAS_Start, &MainWindow::OnTasStartStop);
    connect_menu(ui->action_TAS_Record, &MainWindow::OnTasRecord);
    connect_menu(ui->action_TAS_Reset, &MainWindow::OnTasReset);
    connect_menu(ui->action_Configure_Tas, &MainWindow::OnConfigureTas);

    // Help
    connect_menu(ui->action_Root_Data_Folder, &MainWindow::OnOpenRootDataFolder);
    connect_menu(ui->action_NAND_Folder, &MainWindow::OnOpenNANDFolder);
    connect_menu(ui->action_SDMC_Folder, &MainWindow::OnOpenSDMCFolder);
    connect_menu(ui->action_Mod_Folder, &MainWindow::OnOpenModFolder);
    connect_menu(ui->action_Log_Folder, &MainWindow::OnOpenLogFolder);

    connect_menu(ui->action_Verify_installed_contents, &MainWindow::OnVerifyInstalledContents);
    connect_menu(ui->action_Firmware_From_Folder, &MainWindow::OnInstallFirmware);
    connect_menu(ui->action_Firmware_From_ZIP, &MainWindow::OnInstallFirmwareFromZIP);
    connect_menu(ui->action_Install_Keys, &MainWindow::OnInstallDecryptionKeys);
#ifdef ENABLE_UPDATE_CHECKER
    connect_menu(ui->action_Check_For_Updates, &MainWindow::OnCheckForUpdates);
    connect_menu(ui->action_Version_Manager, &MainWindow::OnVersionManager);
#else
    ui->action_Check_For_Updates->setVisible(false);
    ui->action_Version_Manager->setVisible(false);
#endif
#if defined(ENABLE_UPDATE_CHECKER) && (defined(__linux__) || defined(_WIN32))
    // In main.ui, so a language change retranslates it; hidden until there is a version to restore.
    auto* restore_action = ui->action_Restore_Previous_Version;
#ifdef __linux__
    const auto previous_version = [] {
        const std::filesystem::path target{qEnvironmentVariable("APPIMAGE").toStdString()};
        std::error_code ec;
        return !target.empty() &&
                       std::filesystem::is_regular_file(UpdateInstaller::PreviousPath(target), ec)
                   ? target
                   : std::filesystem::path{};
    };
#else
    const auto previous_version = [] {
        const std::filesystem::path backup =
            std::filesystem::path{QCoreApplication::applicationDirPath().toStdWString()} /
            UpdateInstaller::BackupName;
        std::error_code ec;
        const bool has_files = std::filesystem::is_directory(backup, ec) &&
                               std::filesystem::directory_iterator{backup, ec} !=
                                   std::filesystem::directory_iterator{};
        return has_files ? backup : std::filesystem::path{};
    };
#endif
    connect(ui->menu_Help, &QMenu::aboutToShow, restore_action, [restore_action, previous_version] {
        restore_action->setVisible(!previous_version().empty());
    });
    connect(restore_action, &QAction::triggered, this, [this, previous_version] {
        const auto previous = previous_version();
        if (previous.empty()) {
            return;
        }
        const auto answer = QtCommon::Frontend::Question(
            tr("Restore Previous Version"),
            tr("Go back to the version this one replaced? Your settings and data are not "
               "changed."),
            QtCommon::Frontend::Yes | QtCommon::Frontend::No);
        if (answer != QtCommon::Frontend::Yes) {
            return;
        }
#ifdef __linux__
        const UpdateInstaller::Lock lock{UpdateInstaller::LockPath(previous)};
        std::error_code ec;
        if (!lock.Held()) {
            ec = std::make_error_code(std::errc::device_or_resource_busy);
        }
        if (!lock.Held() || !UpdateInstaller::Rollback(previous, ec)) {
            LOG_ERROR(Frontend, "Could not restore the previous version: {}", ec.message());
            QtCommon::Frontend::Critical(tr("Failed to restore"),
                                         tr("Could not restore the previous version: %1")
                                             .arg(QString::fromStdString(ec.message())));
            return;
        }
        LOG_INFO(Frontend, "Restored the previous version of {}", previous.string());
        UpdateDialog::Restart(this, QString::fromStdString(previous.string()));
#else
        UpdateDialog::LaunchInstaller(this, QString::fromStdWString(previous.wstring()));
#endif
    });
#endif
    connect_menu(ui->action_About, &MainWindow::OnAbout);
    connect_menu(ui->action_Eden_Dependencies, &MainWindow::OnEdenDependencies);
    connect_menu(ui->action_Data_Manager, &MainWindow::OnDataDialog);
}

void MainWindow::UpdateMenuState() {
    const bool is_paused = QtCommon::emu_thread == nullptr || !QtCommon::emu_thread->IsRunning();
    const bool is_firmware_available = CheckFirmwarePresence();

    const std::array running_actions{
        ui->action_Stop,        ui->action_Restart, ui->action_Configure_Current_Game,
        ui->action_Load_Amiibo, ui->action_Pause,
    };

    const std::array applet_actions{
        ui->action_Launch_PhotoViewer,       ui->action_Launch_Cabinet_Nickname_Owner,
        ui->action_Launch_Cabinet_Eraser,    ui->action_Launch_Cabinet_Restorer,
        ui->action_Launch_Cabinet_Formatter, ui->action_Launch_MiiEdit,
        ui->action_Launch_QLaunch,           ui->action_Launch_Controller};

    for (QAction* action : running_actions) {
        action->setEnabled(emulation_running);
    }

    ui->action_Firmware_From_Folder->setEnabled(!emulation_running);
    ui->action_Firmware_From_ZIP->setEnabled(!emulation_running);
    ui->action_Install_Keys->setEnabled(!emulation_running);

    for (QAction* action : applet_actions) {
        action->setEnabled(is_firmware_available && !emulation_running);
    }

    ui->action_Capture_Screenshot->setEnabled(emulation_running && !is_paused);

    if (emulation_running && is_paused) {
        ui->action_Pause->setText(tr("&Continue"));
        ui->action_Pause->setIcon(QtCommon::Icons::Get(QStringLiteral("play")));
    } else {
        ui->action_Pause->setText(tr("&Pause"));
        ui->action_Pause->setIcon(QtCommon::Icons::Get(QStringLiteral("pause")));
    }

    multiplayer_state->UpdateNotificationStatus();
}

void MainWindow::SetupPrepareForSleep() {
#ifdef __unix__
    if (auto bus = QDBusConnection::systemBus(); bus.isConnected()) {
        // See https://github.com/ConsoleKit2/ConsoleKit2/issues/150
#ifdef __linux__
        const auto dbus_logind_service = QStringLiteral("org.freedesktop.login1");
        const auto dbus_logind_path = QStringLiteral("/org/freedesktop/login1");
        const auto dbus_logind_manager_if = QStringLiteral("org.freedesktop.login1.Manager");
        // const auto dbus_logind_session_if = QStringLiteral("org.freedesktop.login1.Session");
#else
        const auto dbus_logind_service = QStringLiteral("org.freedesktop.ConsoleKit");
        const auto dbus_logind_path = QStringLiteral("/org/freedesktop/ConsoleKit/Manager");
        const auto dbus_logind_manager_if = QStringLiteral("org.freedesktop.ConsoleKit.Manager");
        // const auto dbus_logind_session_if = QStringLiteral("org.freedesktop.ConsoleKit.Session");
#endif
        const bool success = bus.connect(dbus_logind_service, dbus_logind_path,
                                         dbus_logind_manager_if, QStringLiteral("PrepareForSleep"),
                                         QStringLiteral("b"), this, SLOT(OnPrepareForSleep(bool)));
        if (!success)
            LOG_WARNING(Frontend, "Couldn't register PrepareForSleep signal");
    } else {
        LOG_WARNING(Frontend, "QDBusConnection system bus is not connected");
    }
#endif // __unix__
}

void MainWindow::OnPrepareForSleep(bool prepare_sleep) {
    if (QtCommon::emu_thread == nullptr)
        return;

    if (prepare_sleep) {
        if (QtCommon::emu_thread->IsRunning()) {
            auto_paused = true;
            OnPauseGame();
        }
    } else {
        if (!QtCommon::emu_thread->IsRunning() && auto_paused) {
            auto_paused = false;
            OnStartGame();
        }
    }
}

#ifdef __unix__
std::array<int, 3> MainWindow::sig_interrupt_fds{0, 0, 0};
// Set by a SIGTERM until the GUI thread picks it up.
static std::atomic<bool> sig_term_pending{};

void MainWindow::SetupSigInterrupts() {
    if (sig_interrupt_fds[2] == 1) {
        return;
    }
    socketpair(AF_UNIX, SOCK_STREAM, 0, sig_interrupt_fds.data());
    sig_interrupt_fds[2] = 1;

    struct sigaction sa;
    sa.sa_handler = &MainWindow::HandleSigInterrupt;
    sigemptyset(&sa.sa_mask);
    // No SA_RESETHAND: a repeated close request (a declined confirmation) must not fall back to
    // the default kill. The handler does that itself when the GUI thread is not responding.
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    sig_interrupt_notifier = new QSocketNotifier(sig_interrupt_fds[1], QSocketNotifier::Read, this);
    connect(sig_interrupt_notifier, &QSocketNotifier::activated, this,
            &MainWindow::OnSigInterruptNotifierActivated);
    connect(this, &MainWindow::SigInterrupt, this, &MainWindow::close);
}

void MainWindow::HandleSigInterrupt(int sig) {
    if (sig == SIGINT) {
        _exit(1);
    }

    if (sig_term_pending.exchange(true)) {
        // The GUI thread never picked up the last one: it is stuck, so let this one kill.
        signal(SIGTERM, SIG_DFL);
        ::raise(SIGTERM);
        return;
    }

    // Calling into Qt directly from a signal handler is not safe,
    // so wake up a QSocketNotifier with this hacky write call instead.
    char a = 1;
    int ret = write(sig_interrupt_fds[0], &a, sizeof(a));
    (void)ret;
}

void MainWindow::OnSigInterruptNotifierActivated() {
    sig_interrupt_notifier->setEnabled(false);

    char a;
    int ret = read(sig_interrupt_fds[1], &a, sizeof(a));
    (void)ret;
    sig_term_pending = false;

    sig_interrupt_notifier->setEnabled(true);

    emit SigInterrupt();
}
#endif // __unix__

void MainWindow::PreventOSSleep() {
#ifdef _WIN32
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
#elif defined(__APPLE__)
    if (sleep_assertion_id == 0) {
        sleep_assertion_id = MacOS::PreventSleep();
    }
#else
    SDL_DisableScreenSaver();
#endif
}

void MainWindow::AllowOSSleep() {
#ifdef _WIN32
    SetThreadExecutionState(ES_CONTINUOUS);
#elif defined(__APPLE__)
    if (sleep_assertion_id != 0) {
        MacOS::AllowSleep(sleep_assertion_id);
        sleep_assertion_id = 0;
    }
#else
    SDL_EnableScreenSaver();
#endif
}

bool MainWindow::LoadROM(const QString& filename, Service::AM::FrontendAppletParameters params) {
    // Shutdown previous session if the emu thread is still active...
    if (QtCommon::emu_thread != nullptr)
        ShutdownGame();

    if (!render_window->InitRenderTarget())
        return false;

    QtCommon::system->SetFilesystem(QtCommon::vfs);

    if (params.launch_type == Service::AM::LaunchType::FrontendInitiated)
        QtCommon::system->GetUserChannel().clear();

    QtCommon::system->SetFrontendAppletSet({
        std::make_unique<QtAmiiboSettings>(*this), // Amiibo Settings
        (Settings::values.controller_applet_mode.GetValue() == Settings::AppletMode::Disabled)
            ? nullptr
            : std::make_unique<QtControllerSelector>(*this), // Controller Selector
        std::make_unique<QtErrorDisplay>(*this),             // Error Display
        nullptr,                                             // Mii Editor
        nullptr,                                             // Parental Controls
        nullptr,                                             // Photo Viewer
        std::make_unique<QtProfileSelector>(*this),          // Profile Selector
        std::make_unique<QtSoftwareKeyboard>(*this),         // Software Keyboard
        std::make_unique<QtWebBrowser>(*this),               // Web Browser
        nullptr,                                             // Net Connect
    });

    /** firmware check */

    if (!QtCommon::Content::CheckGameFirmware(params.program_id))
        return false;

    /** Exec */
    const Core::SystemResultStatus result{
        QtCommon::system->Load(*render_window, filename.toStdString(), params)};

    if (result != Core::SystemResultStatus::Success) {
        switch (result) {
        case Core::SystemResultStatus::ErrorGetLoader:
            LOG_CRITICAL(Frontend, "Failed to obtain loader for {}!", filename.toStdString());
            QMessageBox::critical(
                this, HomeText("The game cannot be started", "Le jeu ne peut pas démarrer"),
                HomeText("This file is not a game that can be read.",
                         "Ce fichier n'est pas un jeu lisible."));
            break;
        case Core::SystemResultStatus::ErrorVideoCore:
            QMessageBox::critical(
                this, HomeText("Graphics card", "Carte graphique"),
                HomeText("The graphics card could not be started. Update its driver, restart the "
                         "computer and try again. If it goes on: Settings, Create a report.",
                         "La carte graphique n'a pas pu être utilisée. Mets à jour son pilote, "
                         "redémarre le PC et réessaie. Si ça continue : Réglages, Créer un "
                         "rapport."));
            break;
        default:
            if (result > Core::SystemResultStatus::ErrorLoader) {
                const u16 loader_id = static_cast<u16>(Core::SystemResultStatus::ErrorLoader);
                const u16 error_id = static_cast<u16>(result) - loader_id;
                const std::string error_code = fmt::format("({:04X}-{:04X})", loader_id, error_id);
                LOG_CRITICAL(Frontend, "Failed to load ROM! {}", error_code);

                const std::string reason =
                    GetResultStatusString(static_cast<Loader::ResultStatus>(error_id));
                LOG_CRITICAL(Frontend, "{}", reason);
                const auto says = [&reason](std::initializer_list<std::string_view> words) {
                    return std::ranges::any_of(words, [&reason](std::string_view word) {
                        return reason.find(word) != std::string::npos;
                    });
                };
                QString what = HomeText("The game file is incomplete or damaged. Copy it again.",
                                        "Le fichier du jeu est incomplet ou abîmé. Recopie-le.");
                if (says({"key", "Key", "KEK", "titlekek", "NCA file has a bad header"})) {
                    what = HomeText("The keys are missing or too old for this game. Install yours: "
                                    "Settings, Files.",
                                    "Les clés sont absentes ou trop anciennes pour ce jeu. "
                                    "Installe les tiennes : Réglages, Fichiers.");
                } else if (says({"could not be found or does not exist"})) {
                    what = HomeText("The game file is no longer in its folder.",
                                    "Le fichier du jeu n'est plus dans son dossier.");
                } else if (says({"An update may be required"})) {
                    what = HomeText("This game needs its update. Install it: Settings, Files.",
                                    "Ce jeu a besoin de sa mise à jour. Installe-la : Réglages, "
                                    "Fichiers.");
                }
                QMessageBox::critical(
                    this, HomeText("The game cannot be started", "Le jeu ne peut pas démarrer"),
                    what + QStringLiteral("\n\nCode ") + QString::fromStdString(error_code));
            } else {
                QMessageBox::critical(
                    this, HomeText("The game cannot be started", "Le jeu ne peut pas démarrer"),
                    HomeText("Unknown error. You can make a report: Settings, Create a report.",
                             "Erreur inconnue. Tu peux faire un rapport : Réglages, Créer un "
                             "rapport."));
            }
            break;
        }
        return false;
    }
    current_game_path = filename;

    return true;
}

bool MainWindow::SelectAndSetCurrentUser(
    const Core::Frontend::ProfileSelectParameters& parameters) {
    QtProfileSelectionDialog dialog(*QtCommon::system, this, parameters);
    dialog.setWindowFlags(Qt::Dialog | Qt::CustomizeWindowHint | Qt::WindowTitleHint |
                          Qt::WindowSystemMenuHint | Qt::WindowCloseButtonHint);
    dialog.setWindowModality(Qt::WindowModal);

    if (dialog.exec() == QDialog::Rejected) {
        return false;
    }

    Settings::values.current_user = dialog.GetIndex();
    return true;
}

void MainWindow::BootGame(const QString& filename, Service::AM::FrontendAppletParameters params,
                          StartGameType type, bool allow_recommended_settings_prompt) {
    Common::UpscalerStatus::Reset();
#ifdef EGLANTINE_NX_TOOLS
    if (nx_write_in_progress) {
        QMessageBox::information(
            this, tr("NX Archive"),
            tr("Wait for the NX file operation to finish before starting a game."));
        return;
    }
#endif
    if (nup_running && filename.toStdString() == nup_source_path) {
        QMessageBox::information(this, tr("Conversion in Progress"),
                                 tr("This game cannot be started while its dump is being "
                                    "converted."));
        return;
    }
    if (shader_warm_dialog && shader_warm_dialog->IsRunning()) {
        // The builder reads game files through the same system the boot sets up.
        QMessageBox::information(this, tr("Pre-compiling Shaders"),
                                 tr("Games cannot be started while shaders are being "
                                    "pre-compiled. Wait for it to finish or cancel it."));
        shader_warm_dialog->raise();
        shader_warm_dialog->activateWindow();
        return;
    }
    if (boot_in_progress || close_pending) {
        return;
    }
    if (const char* const shots = std::getenv("EDEN_NX2_WINDOW_SHOTS");
        shots != nullptr && (std::string_view{shots} == "tour" ||
                             std::string_view{shots} == "pages" ||
                             std::string_view{shots} == "shortcuts")) {
        return; // The tour of the home screen starts no game
    }
    if (UISettings::values.has_broken_vulkan &&
        Settings::values.renderer_backend.GetValue(true) == Settings::RendererBackend::Vulkan) {
        TellNoDriver();
        return;
    }
    boot_in_progress = true;
    game_list->SetScanEnabled(false);
    QElapsedTimer boot_timer;
    boot_timer.start();
    SCOPE_EXIT {
        boot_in_progress = false;
        LOG_INFO(Frontend, "Launch finished: elapsed_ms={} running={}", boot_timer.elapsed(),
                 emulation_running);
        if (!emulation_running && !close_pending) {
            game_list->SetScanEnabled(true);
            game_list->PopulateAsync(UISettings::values.game_dirs);
        }
        if (close_pending) {
            QTimer::singleShot(0, this, &QWidget::close);
        }
    };
    if (emulation_running) {
        ShutdownGame();
    }
    if (close_pending) {
        return;
    }
    LOG_INFO(Frontend, "Eglantine starting...");

    if (params.program_id == 0 ||
        params.program_id > static_cast<u64>(Service::AM::AppletProgramId::MaxProgramId)) {
        StoreRecentFile(filename); // Put the filename on top of the list
    }

    // Each console has its own settings.
    if (const auto file = QtCommon::vfs->OpenFile(filename.toStdString(), FileSys::OpenMode::Read)) {
        const int console = Loader::IsSwitch2Program(file) ? 2 : 1;
        ConsoleSettings::Use(console);
    }

    // Save configurations
    UpdateUISettings();
    game_list->SaveInterfaceLayout();
    config->SaveAllValues();

    u64 title_id{0};

    last_filename_booted = filename;

    QtCommon::Content::configureFilesystemProvider(filename.toStdString());
    const auto v_file = Core::GetGameFileFromPath(QtCommon::vfs, filename.toUtf8().constData());
    const auto loader =
        Loader::GetLoader(*QtCommon::system, v_file, params.program_id, params.program_index);

    std::optional<QtConfig> per_game_config;
    if (loader != nullptr && loader->ReadProgramId(title_id) == Loader::ResultStatus::Success &&
        type == StartGameType::Normal) {
        // Load per game settings
        const auto file_path =
            std::filesystem::path{Common::U16StringFromBuffer(filename.utf16(), filename.size())};
        const auto config_file_name = title_id == 0
                                          ? Common::FS::PathToUTF8String(file_path.filename())
                                          : fmt::format("{:016X}", title_id);
        per_game_config.emplace(config_file_name, Config::ConfigType::PerGameConfig);
        Common::UpscalerStatus::SetUserOff(Config::ReadGameUpscalerOff(config_file_name));
        QtCommon::system->HIDCore().ReloadInputDevices();
        QtCommon::system->ApplySettings();
    }

    const auto* preset = Settings::FindGamePreset(title_id);
    if (preset != nullptr && allow_recommended_settings_prompt &&
        !UISettings::values.skipped_recommended_settings.contains(title_id) &&
        asked_recommended_settings.insert(title_id).second) {
        // This fork asks nothing: the first time a game starts, it gets the values known to suit it,
        // in its own settings, where they can be changed. The player's taste is left alone.
        std::set<std::string> keys;
        for (const auto& setting : preset->settings) {
            // Nor what was already chosen for this game.
            if (Settings::values.linkage.by_key.at(setting.key)->UsingGlobal()) {
                keys.insert(setting.key);
            }
        }
        for (const char* const taste :
             {"use_docked_mode", "resolution_setup", "scaling_filter", "anti_aliasing"}) {
            keys.erase(taste);
        }
        if (per_game_config &&
            Settings::ApplyGamePreset(Settings::values, title_id, true, &keys)) {
            QtCommon::system->ApplySettings();
            Settings::UpdateGPUAccuracy();
            per_game_config->SaveAllValues();
            LOG_INFO(Config, "Applied the {} settings known to suit {:016X}", keys.size(),
                     title_id);
        }
        UISettings::values.skipped_recommended_settings.insert(title_id);
        // As the prompt did: the global file is written with the global players.
        const bool players_were_global = Settings::values.players.UsingGlobal();
        config->SaveAllValues();
        Settings::values.players.SetGlobal(players_were_global);
    }

    FixScaling();
    Settings::LogSettings();

    if (UISettings::values.select_user_on_boot && !user_flag_cmd_line) {
        const Core::Frontend::ProfileSelectParameters parameters{
            .mode = Service::AM::Frontend::UiMode::UserSelector,
            .invalid_uid_list = {},
            .display_options = {},
            .purpose = Service::AM::Frontend::UserSelectionPurpose::General,
        };
        if (SelectAndSetCurrentUser(parameters) == false) {
            return;
        }
    }

    // If the user specifies -u (successfully) on the cmd line, don't prompt for a user on first
    // game startup only. If the user stops emulation and starts a new one, go back to the expected
    // behavior of asking.
    user_flag_cmd_line = false;

    FileSys::VirtualFile prepared_romfs;
    if (loader && loader->GetFileType() == Loader::FileType::DeconstructedRomDirectory) {
        QProgressDialog progress(tr("Preparing game files..."), QString{}, 0, 0, this);
        progress.setWindowModality(Qt::ApplicationModal);
        progress.setWindowFlag(Qt::WindowCloseButtonHint, false);
        progress.setCancelButton(nullptr);
        progress.setMinimumDuration(0);
        QFutureWatcher<FileSys::VirtualFile> watcher;
        QEventLoop loop;
        connect(&watcher, &QFutureWatcher<FileSys::VirtualFile>::finished, &loop,
                &QEventLoop::quit);
        watcher.setFuture(QtConcurrent::run([&loader] {
            FileSys::VirtualFile image;
            loader->ReadRomFS(image);
            return image;
        }));
        progress.show();
        loop.exec();
        try {
            prepared_romfs = watcher.result();
        } catch (const std::exception& error) {
            LOG_ERROR(Frontend, "Loose RomFS preparation failed: {}", error.what());
            QMessageBox::critical(this, tr("Unable to prepare game files"),
                                  tr("Game preparation failed. See the log for details."));
            return;
        }
        if (close_pending) {
            return;
        }
    }

    QElapsedTimer load_timer;
    load_timer.start();
    Common::Nx2LikeOcarina::learned = 0;
    Common::TwoGpuThreads::on =
        Common::TwoGpuThreads::ByDefault(title_id) && Settings::values.gpu_accuracy.UsingGlobal();
    game_care->Begin(title_id == 0 ? std::string{} : fmt::format("{:016X}", title_id),
                     title_id != 0 && CareOn());
    if (!LoadROM(filename, params)) {
        LOG_ERROR(Frontend, "Core load failed: elapsed_ms={}", load_timer.elapsed());
        return;
    }
    LOG_INFO(Frontend, "Core load completed: elapsed_ms={}", load_timer.elapsed());

    QtCommon::system->SetShuttingDown(false);
    game_list->setDisabled(true);

    // Create and start the emulation thread
    QtCommon::emu_thread = std::make_unique<EmuThread>();
    emit EmulationStarting();
    QtCommon::emu_thread->start();

    // Register an ExecuteProgram callback such that Core can execute a sub-program
    QtCommon::system->RegisterExecuteProgramCallback(
        [this](std::size_t program_index_) { render_window->ExecuteProgram(program_index_); });

    QtCommon::system->RegisterExitCallback([this] {
        QtCommon::emu_thread->ForceStop();
        render_window->Exit();
    });

    QtCommon::system->RegisterApplicationChangedCallback([this](u64 changed_program_id) {
        if (QtCommon::emu_thread)
            QtCommon::emu_thread->RequestDiskShaderCacheReload(changed_program_id);

        QMetaObject::invokeMethod(
            this, [this, changed_program_id] { this->OnApplicationChanged(changed_program_id); },
            Qt::QueuedConnection);
    });

    connect(render_window, &GRenderWindow::Closed, this, &MainWindow::OnStopGame);
    connect(render_window, &GRenderWindow::MouseActivity, this, &MainWindow::OnMouseActivity);

    connect(QtCommon::emu_thread.get(), &EmuThread::LoadProgress, loading_screen,
            &LoadingScreen::OnLoadProgress, Qt::QueuedConnection);

    connect(QtCommon::emu_thread.get(), &EmuThread::PrecompileFinished, this,
            &MainWindow::OnPrecompileFinished, Qt::QueuedConnection);

    connect(
        QtCommon::emu_thread.get(), &EmuThread::ShaderCacheReloadStarted, this,
        [this] {
            loading_screen->Prepare(QtCommon::system->GetAppLoader());
            loading_screen->show();
            render_window->hide();
        },
        Qt::QueuedConnection);

    connect(
        QtCommon::emu_thread.get(), &EmuThread::ShaderCacheReloadFinished, this,
        [this] { loading_screen->OnLoadComplete(); }, Qt::QueuedConnection);

    // Update the GUI
    UpdateStatusButtons();
    if (ui->action_Single_Window_Mode->isChecked()) {
        game_list->hide();
        game_list_placeholder->hide();
        home_view->hide();
    }
    home_view->NotePlayed(title_id);
    renderer_status_button->setDisabled(true);
    graphics_path_button->setDisabled(true);
    refresh_button->setDisabled(true);
    SetFPSSuffix();

    if (UISettings::values.hide_mouse || Settings::values.mouse_panning) {
        render_window->installEventFilter(render_window);
        render_window->setAttribute(Qt::WA_Hover, true);
    }

    if (UISettings::values.hide_mouse) {
        mouse_hide_timer.start();
    }

    render_window->InitializeCamera();

    std::string title_name;
    std::string title_version;
    const auto res = QtCommon::system->GetGameName(title_name);

    const auto metadata = [title_id] {
        const FileSys::PatchManager pm(title_id, QtCommon::system->GetFileSystemController(),
                                       QtCommon::system->GetContentProvider());
        return pm.GetControlMetadata();
    }();
    if (metadata.first != nullptr) {
        title_version = metadata.first->GetVersionString();
        title_name = metadata.first->GetApplicationName();
    }
    if (res != Loader::ResultStatus::Success || title_name.empty()) {
        title_name = Common::FS::PathToUTF8String(
            std::filesystem::path{Common::U16StringFromBuffer(filename.utf16(), filename.size())}
                .filename());
    }
    running_title = QString::fromStdString(title_name);
    const bool is_64bit = QtCommon::system->Kernel().ApplicationProcess()->Is64Bit();
    const auto instruction_set_suffix = is_64bit ? tr("(64-bit)") : tr("(32-bit)");
    title_name = tr("%1 %2", "%1 is the title name. %2 indicates if the title is 64-bit or 32-bit")
                     .arg(QString::fromStdString(title_name), instruction_set_suffix)
                     .toStdString();
    LOG_INFO(Frontend, "Booting game: {:016X} | {} | {}", title_id, title_name, title_version);
    const auto gpu_vendor = QtCommon::system->GPU().Renderer().GetDeviceVendor();
    UpdateWindowTitle(title_name, title_version, gpu_vendor);

    loading_screen->Prepare(QtCommon::system->GetAppLoader());
    loading_screen->show();

    emulation_running = true;
    Common::InputGate::fast = true;
    home_over_game = false;
    running_program_id = title_id;
    UpdateHome();
    session_timer.start();
    UpdateSessionTimer();
    status_bar_update_timer.start(500);
    // In a window or not: as the player left it, for every game and the home alike.
    frame_rate_at_start = Common::FrameRateModes::Current(title_id);
    frame_rate_addon_waits = false;
    Common::FrameRateModes::game_rate = 0;
    if (ui->action_Fullscreen->isChecked()) {
        ShowFullscreen();
    } else {
        if (Settings::IsDockedMode()) {
            ResetWindowSize1080();
        } else {
            ResetWindowSize720();
        }
    }
    OnStartGame();
}

void MainWindow::BootGameFromList(const QString& filename, StartGameType with_config) {
    BootGame(filename, ApplicationAppletParameters(), with_config);
}

bool MainWindow::OnShutdownBegin() {
    if (!emulation_running) {
        return false;
    }

    // In one window the home takes the game's place, full screen like it.
    if (ui->action_Fullscreen->isChecked() && !ui->action_Single_Window_Mode->isChecked()) {
        HideFullscreen();
    }

    AllowOSSleep();

    // Disable unlimited frame rate and turbo/slow modes
    Settings::values.use_speed_limit.SetValue(true);
    Settings::values.current_speed_mode = Settings::SpeedMode::Standard;

    if (QtCommon::system->IsShuttingDown()) {
        status_bar_update_timer.stop();
        connect(QtCommon::emu_thread.get(), &QThread::finished, this,
                &MainWindow::OnEmulationStopped, Qt::UniqueConnection);
        return false;
    }

    if (perf_overlay) {
        perf_overlay->hide();
        perf_overlay->deleteLater();
        perf_overlay = nullptr;
    }

    if (shader_status_overlay) {
        shader_status_overlay->SetStatus({});
        shader_status_overlay->deleteLater();
        shader_status_overlay = nullptr;
    }

    QtCommon::system->SetShuttingDown(true);
    ErrorDisplayRequestExit();
    status_bar_update_timer.stop();
    LOG_INFO(Frontend, "Shutdown requested; waiting for emulation thread");
#ifdef _WIN32
    Common::Windows::StartHangReport(Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) /
                                     "hang_report.txt");
    Common::Windows::ExpectEnd(true);
#endif
    discord_rpc->Pause();

    RequestGameExit();
    QtCommon::emu_thread->disconnect();
    QtCommon::emu_thread->SetRunning(true);

    connect(QtCommon::emu_thread.get(), &QThread::finished, this, &MainWindow::OnEmulationStopped);
    emit EmulationStopping();

    int shutdown_time = 1000;

    if (QtCommon::system->DebuggerEnabled()) {
        shutdown_time = 0;
    } else if (QtCommon::system->GetExitLocked()) {
        shutdown_time = 5000;
    }

    shutdown_timer.setSingleShot(true);
    shutdown_timer.start(shutdown_time);
    connect(&shutdown_timer, &QTimer::timeout, this, &MainWindow::OnEmulationStopTimeExpired,
            Qt::UniqueConnection);

    // Disable everything to prevent anything from being triggered here
    ui->action_Pause->setEnabled(false);
    ui->action_Restart->setEnabled(false);
    ui->action_Stop->setEnabled(false);

    return true;
}

void MainWindow::OnShutdownBeginDialog() {
    shutdown_dialog =
        new OverlayDialog(this, *QtCommon::system, QString{}, tr("Closing software..."), QString{},
                          QString{}, Qt::AlignHCenter | Qt::AlignVCenter);
    shutdown_dialog->open();
}

void MainWindow::OnEmulationStopTimeExpired() {
    if (QtCommon::emu_thread) {
        QtCommon::emu_thread->ForceStop();
        emu_terminate_timer.setSingleShot(true);
        emu_terminate_timer.start(EmuThreadStopTimeoutMs);
        auto* const stuck = new QTimer(QtCommon::emu_thread.get());
        connect(stuck, &QTimer::timeout, this, [this] {
            if (ClosingIsStuck()) {
                OnEmulationStopTimeout();
            }
        });
        stuck->start(500);
        connect(&emu_terminate_timer, &QTimer::timeout, this, &MainWindow::OnEmulationStopTimeout,
                Qt::UniqueConnection);
    }
}

void MainWindow::OnEmulationStopTimeout() {
    TerminateEmulationThread();
    OnEmulationStopped();
}

bool MainWindow::ClosingIsStuck() const {
    const s64 since = Common::GameTrouble::closing_since.load(std::memory_order_relaxed);
    return since != 0 && Common::GameTrouble::NowMs() - since > 8'000;
}

void MainWindow::RestartStuck() {
    LOG_ERROR(Frontend, "The game can't be closed: the emulator {}",
              close_pending ? "ends here" : "starts again");
    OnSaveConfig();
#ifdef _WIN32
    if (!close_pending) {
        qputenv("EDEN_NX2_WAS_STUCK", "1");
        QProcess::startDetached(QCoreApplication::applicationFilePath(), {},
                                QCoreApplication::applicationDirPath());
    }
    Common::Log::Stop();
    TerminateProcess(GetCurrentProcess(), 0);
#endif
}

void MainWindow::TerminateEmulationThread() {
    if (QtCommon::emu_thread && QtCommon::emu_thread->isRunning()) {
#ifdef _WIN32
        // Ending the thread leaves its locks taken and its memory half written: the emulator fell
        // a moment later, which looked like a crash.
        return RestartStuck();
#endif
        LOG_ERROR(Frontend, "Emulation thread failed to stop, terminating it");
        QtCommon::emu_thread->terminate();
        QtCommon::emu_thread->wait();
    }
}

void MainWindow::OnEmulationStopped() {
    if (!emulation_running) {
        return;
    }
    if (QtCommon::emu_thread && QtCommon::emu_thread->isRunning()) {
        return;
    }
    shutdown_timer.stop();
    emu_terminate_timer.stop();
    if (QtCommon::emu_thread) {
        QtCommon::emu_thread->disconnect();
        QtCommon::emu_thread->wait();
        QtCommon::emu_thread.reset();
#ifdef _WIN32
        Common::Windows::ExpectEnd(false);
#endif
    }

    if (shutdown_dialog) {
        shutdown_dialog->deleteLater();
        shutdown_dialog = nullptr;
    }

    game_care->End();
    if (const u32 own = Common::FrameRateModes::game_rate.load();
        own != 0 && !Common::FrameRateModes::patched && session_timer.isValid() &&
        session_timer.elapsed() > 60'000) {
        FirstStarts().setValue(StartGroup(running_program_id) + QStringLiteral("own_rate"), own);
    }
    emulation_running = false;
    Common::InputGate::fast = false;
    home_over_game = false;
    const u64 stopped_program_id = std::exchange(running_program_id, 0);
    home_view->SetRunning(0);
    {
        // A pre-compilation says what it did, once the list is back.
        namespace ShaderWarm = VideoCommon::ShaderWarm;
        auto& precompile = ShaderWarm::CurrentPrecompile();
        if (precompile.mode.exchange(ShaderWarm::PrecompileMode::None) !=
                ShaderWarm::PrecompileMode::None &&
            !close_pending && (std::getenv("EDEN_NX2_PRECOMPILE") == nullptr ||
                               std::getenv("EDEN_NX2_PRECOMPILE_RESUMED") != nullptr)) {
            const size_t done = precompile.done.load();
            const size_t total = precompile.total.load();
            if (const auto summary = ShaderWarm::ReadPrecompileSummary(stopped_program_id);
                summary && ShadersPrepared(*summary)) {
                QSettings starts = FirstStarts();
                const QString group = StartGroup(stopped_program_id);
                if (const auto version = starts.value(group + QStringLiteral("preparing"));
                    version.isValid()) {
                    NotePrepared(starts, group, version.toString());
                }
            }
            const QString text =
                total == 0 ? tr("Nothing was left to compile.")
                : done >= total
                    ? tr("All %1 combinations are compiled. The game can use them now.").arg(total)
                    : tr("%1 of %2 combinations are compiled and kept. Start it again to "
                         "continue from there.")
                          .arg(done)
                          .arg(total);
            if (prepare_all && done >= total) {
                ++prepare_all->prepared;
                QTimer::singleShot(1500, this, &MainWindow::PrepareNextGame);
            } else {
                prepare_all.reset(); // Stopped by the player
                QTimer::singleShot(500, this, [this, text] {
                    QMessageBox::information(this, tr("Pre-compile Shaders"), text);
                });
            }
        }
    }
    ErrorDisplayRequestExit();

    discord_rpc->Update();
    Common::FeralGamemode::Stop();

    // The emulation is stopped, so closing the window or not does not matter anymore
    disconnect(render_window, &GRenderWindow::Closed, this, &MainWindow::OnStopGame);

    // Update the GUI
    UpdateMenuState();

    HomeOverStoppedGame();
    loading_screen->Clear();
    UpdateHome();
    tas_label->clear();
    input_subsystem->GetTas()->Stop();
    OnTasStateChanged();
    render_window->FinalizeCamera();

    QtCommon::system->GetFrontendAppletHolder().SetCurrentAppletId(Service::AM::AppletId::None);

    // Enable all controllers
    QtCommon::system->HIDCore().SetSupportedStyleTag({Core::HID::NpadStyleSet::All});

    render_window->removeEventFilter(render_window);
    render_window->setAttribute(Qt::WA_Hover, false);

    UpdateWindowTitle();

    // Disable status bar updates
    status_bar_update_timer.stop();
    session_timer.invalidate();
    UpdateSessionTimer();
    shader_building_label->setVisible(false);
    res_scale_label->setVisible(false);
    emu_speed_label->setVisible(false);
    game_fps_label->setVisible(false);
    emu_frametime_label->setVisible(false);
    renderer_status_button->setEnabled(!UISettings::values.has_broken_vulkan);
    graphics_path_button->setEnabled(true);
    refresh_button->setEnabled(true);

    if (!firmware_label->text().isEmpty()) {
        firmware_label->setVisible(true);
    }

    const QString stopped_game_path = current_game_path;
    current_game_path.clear();

    // When closing the game, destroy the GLWindow to clear the context after the game is closed
    render_window->ReleaseRenderTarget();

    // Enable game list
    game_list->setEnabled(true);

    Settings::RestoreGlobalState(QtCommon::system->IsPoweredOn());
    QtCommon::system->HIDCore().ReloadInputDevices();
    UpdateStatusButtons();
    LOG_INFO(Frontend, "Emulation cleanup completed");
    if (close_pending) {
        QTimer::singleShot(0, this, &QWidget::close);
    } else if (!boot_in_progress) {
        game_list->SetScanEnabled(true);
        game_list->PopulateAsync(UISettings::values.game_dirs);
        if (!stopped_game_path.isEmpty()) {
            game_list->ShowGameDetailsForPath(stopped_game_path);
        }
    }
}

void MainWindow::ShutdownGame() {
    if (!emulation_running) {
        return;
    }

    // TODO(crueter): make this common as well (frontend_common?)
    play_time_manager->Stop();
    OnShutdownBegin();
    OnEmulationStopTimeExpired();
    emu_terminate_timer.stop();
    if (QtCommon::emu_thread && QtCommon::emu_thread->isRunning()) {
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        connect(QtCommon::emu_thread.get(), &QThread::finished, &loop, &QEventLoop::quit);
        connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        timeout.start(EmuThreadStopTimeoutMs);
        // OnEmulationStopped may come first, and it drops the thread's connections: the loop then
        // waited for the whole time-out, 9 s for each change of game.
        QTimer done;
        connect(&done, &QTimer::timeout, &loop, [this, &loop] {
            if (!emulation_running || ClosingIsStuck()) {
                loop.quit();
            }
        });
        done.start(5);
        loop.exec(QEventLoop::ExcludeUserInputEvents);
    }
    TerminateEmulationThread();
    OnEmulationStopped();
}

void MainWindow::StoreRecentFile(const QString& filename) {
    UISettings::values.recent_files.prepend(filename);
    UISettings::values.recent_files.removeDuplicates();
    while (UISettings::values.recent_files.size() > max_recent_files_item) {
        UISettings::values.recent_files.removeLast();
    }

    UpdateRecentFiles();
}

void MainWindow::UpdateRecentFiles() {
    const int num_recent_files =
        (std::min)(static_cast<int>(UISettings::values.recent_files.size()), max_recent_files_item);

    for (int i = 0; i < num_recent_files; i++) {
        const QString text = QStringLiteral("&%1. %2").arg(i + 1).arg(
            QFileInfo(UISettings::values.recent_files[i]).fileName());
        actions_recent_files[i]->setText(text);
        actions_recent_files[i]->setData(UISettings::values.recent_files[i]);
        actions_recent_files[i]->setToolTip(UISettings::values.recent_files[i]);
        actions_recent_files[i]->setVisible(true);
    }

    for (int j = num_recent_files; j < max_recent_files_item; ++j) {
        actions_recent_files[j]->setVisible(false);
    }

    // Enable the recent files menu if the list isn't empty
    ui->menu_recent_files->setEnabled(num_recent_files != 0);
}

void MainWindow::OnGameListLoadFile(QString game_path, u64 program_id) {
    auto params = ApplicationAppletParameters();
    params.program_id = program_id;

    BootGame(game_path, params);
}

// TODO(crueter): Common profile selector
void MainWindow::OnGameListOpenFolder(u64 program_id, GameListOpenTarget target,
                                      const std::string& game_path) {
    std::filesystem::path path;
    QString open_target;

    const auto [user_save_size, device_save_size] = [&game_path, &program_id] {
        const FileSys::PatchManager pm{program_id, QtCommon::system->GetFileSystemController(),
                                       QtCommon::system->GetContentProvider()};
        const auto control = pm.GetControlMetadata().first;
        if (control != nullptr) {
            return std::make_pair(control->GetDefaultNormalSaveSize(),
                                  control->GetDeviceSaveDataSize());
        } else {
            const auto file = Core::GetGameFileFromPath(QtCommon::vfs, game_path);
            const auto loader = Loader::GetLoader(*QtCommon::system, file);

            FileSys::NACP nacp{};
            loader->ReadControlData(nacp);
            return std::make_pair(nacp.GetDefaultNormalSaveSize(), nacp.GetDeviceSaveDataSize());
        }
    }();

    // Some titles (e.g. NX2 games) report no sizes in their NACP yet still create account saves
    // at runtime, so only use the device layout when it is explicitly declared.
    const bool use_device_save{device_save_size > 0 && user_save_size == 0};

    switch (target) {
    case GameListOpenTarget::SaveData: {
        open_target = tr("Save Data");
        const auto save_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);
        auto vfs_save_dir = QtCommon::vfs->OpenDirectory(Common::FS::PathToUTF8String(save_dir),
                                                         FileSys::OpenMode::Read);

        u128 save_user_id{};
        if (!use_device_save) {
            const auto user_id = GetProfileID();
            if (user_id) {
                save_user_id = user_id->AsU128();
            }
        }

        const auto save_data_path = FileSys::SaveDataFactory::GetFullPath(
            {}, vfs_save_dir, FileSys::SaveDataSpaceId::User, FileSys::SaveDataType::Account,
            program_id, save_user_id, 0);

        path = Common::FS::ConcatPathSafe(save_dir, save_data_path);

        // Only create the folder for games that are known to need it; otherwise an empty
        // directory would be left behind in the wrong place.
        if ((user_save_size > 0 || device_save_size > 0) && !Common::FS::CreateDirs(path)) {
            LOG_ERROR(Frontend, "Unable to create the directories for save data");
        }

        break;
    }
    case GameListOpenTarget::ModData: {
        open_target = tr("Mod Data");
        path = Common::FS::GetEdenPath(Common::FS::EdenPath::LoadDir) /
               fmt::format("{:016X}", program_id);
        break;
    }
    default:
        UNIMPLEMENTED();
        break;
    }

    const QString qpath = QString::fromStdString(Common::FS::PathToUTF8String(path));
    const QDir dir(qpath);
    if (!dir.exists()) {
        QMessageBox::warning(this, tr("Error Opening %1 Folder").arg(open_target),
                             tr("Folder does not exist!"));
        return;
    }
    LOG_INFO(Frontend, "Opening {} path for program_id={:016x}", open_target.toStdString(),
             program_id);
    QDesktopServices::openUrl(QUrl::fromLocalFile(qpath));
}

static bool RomFSRawCopy(size_t total_size, size_t& read_size, QProgressDialog& dialog,
                         const FileSys::VirtualDir& src, const FileSys::VirtualDir& dest,
                         bool full) {
    if (src == nullptr || dest == nullptr || !src->IsReadable() || !dest->IsWritable())
        return false;
    if (dialog.wasCanceled())
        return false;

    std::vector<u8> buffer(CopyBufferSize);
    auto last_timestamp = std::chrono::steady_clock::now();

    const auto QtRawCopy = [&](const FileSys::VirtualFile& src_file,
                               const FileSys::VirtualFile& dest_file) {
        if (src_file == nullptr || dest_file == nullptr) {
            return false;
        }
        if (!dest_file->Resize(src_file->GetSize())) {
            return false;
        }

        for (std::size_t i = 0; i < src_file->GetSize(); i += buffer.size()) {
            if (dialog.wasCanceled()) {
                dest_file->Resize(0);
                return false;
            }

            using namespace std::literals::chrono_literals;
            const auto new_timestamp = std::chrono::steady_clock::now();

            if ((new_timestamp - last_timestamp) > 33ms) {
                last_timestamp = new_timestamp;
                dialog.setValue(
                    static_cast<int>((std::min)(read_size, total_size) * 100 / total_size));
                QCoreApplication::processEvents();
            }

            const auto read = src_file->Read(buffer.data(), buffer.size(), i);
            dest_file->Write(buffer.data(), read, i);

            read_size += read;
        }

        return true;
    };

    if (full) {
        for (const auto& file : src->GetFiles()) {
            const auto out = VfsDirectoryCreateFileWrapper(dest, file->GetName());
            if (!QtRawCopy(file, out))
                return false;
        }
    }

    for (const auto& dir : src->GetSubdirectories()) {
        const auto out = dest->CreateSubdirectory(dir->GetName());
        if (!RomFSRawCopy(total_size, read_size, dialog, dir, out, full))
            return false;
    }

    return true;
}

// TODO(crueter): All this can be transfered to qt_common
// Aldoe I need to decide re: message boxes for QML
// translations_common? strings_common? qt_strings? who knows
void MainWindow::OnGameListRemoveInstalledEntry(u64 program_id,
                                                QtCommon::Game::InstalledEntryType type) {
    const QString entry_question = [type] {
        switch (type) {
        case QtCommon::Game::InstalledEntryType::Game:
            return tr("Remove Installed Game Contents?");
        case QtCommon::Game::InstalledEntryType::Update:
            return tr("Remove Installed Game Update?");
        case QtCommon::Game::InstalledEntryType::AddOnContent:
            return tr("Remove Installed Game DLC?");
        default:
            return QStringLiteral("Remove Installed Game <Invalid Type>?");
        }
    }();

    if (!question(this, tr("Remove Entry"), entry_question, QMessageBox::Yes | QMessageBox::No,
                  QMessageBox::No)) {
        return;
    }

    // TODO(crueter): move this to QtCommon (populate async?)
    switch (type) {
    case QtCommon::Game::InstalledEntryType::Game:
        QtCommon::Game::RemoveBaseContent(program_id, type);
        [[fallthrough]];
    case QtCommon::Game::InstalledEntryType::Update:
        QtCommon::Game::RemoveUpdateContent(program_id, type);
        if (type != QtCommon::Game::InstalledEntryType::Game) {
            break;
        }
        [[fallthrough]];
    case QtCommon::Game::InstalledEntryType::AddOnContent:
        QtCommon::Game::RemoveAddOnContent(program_id, type);
        break;
    }
    Common::FS::RemoveDirRecursively(Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) /
                                     "game_list");
    game_list->PopulateAsync(UISettings::values.game_dirs);
}

void MainWindow::OnGameListRemoveFile(u64 program_id, QtCommon::Game::GameListRemoveTarget target,
                                      const std::string& game_path) {
    const QString question = [target] {
        switch (target) {
        case QtCommon::Game::GameListRemoveTarget::GlShaderCache:
            return tr("Delete OpenGL Transferable Shader Cache?");
        case QtCommon::Game::GameListRemoveTarget::VkShaderCache:
            return tr("Delete the shaders compiled while playing? The pre-compiled ones stay.");
        case QtCommon::Game::GameListRemoveTarget::AllShaderCache:
            return tr("Delete all shaders of this game, the pre-compiled ones too?");
        case QtCommon::Game::GameListRemoveTarget::CustomConfiguration:
            return tr("Remove Custom Game Configuration?");
        case QtCommon::Game::GameListRemoveTarget::CacheStorage:
            return tr("Remove Cache Storage?");
        default:
            return QString{};
        }
    }();

    if (!MainWindow::question(this, tr("Remove File"), question, QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No)) {
        return;
    }

    switch (target) {
    case QtCommon::Game::GameListRemoveTarget::VkShaderCache: {
        // The shaders pre-compiled from the game's files stay (Remove Pre-compiled Shaders).
        // Caches other builds set aside would otherwise come back at the next boot.
        VideoCommon::RemovePipelineCacheVersionBackups(
            Common::FS::GetVulkanPipelineCacheDir(
                Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir), program_id) /
            "vulkan.mythos.bin");
        [[fallthrough]];
    }
    case QtCommon::Game::GameListRemoveTarget::GlShaderCache:
        QtCommon::Game::RemoveTransferableShaderCache(program_id, target);
        break;
    case QtCommon::Game::GameListRemoveTarget::AllShaderCache:
        QtCommon::Game::RemoveAllTransferableShaderCaches(program_id);
        break;
    case QtCommon::Game::GameListRemoveTarget::CustomConfiguration:
        QtCommon::Game::RemoveCustomConfiguration(program_id, game_path);
        break;
    case QtCommon::Game::GameListRemoveTarget::CacheStorage:
        QtCommon::Game::RemoveCacheStorage(program_id);
        break;
    }
}

void MainWindow::OnGameListSetPlayTime(u64 program_id) {
    const u64 current_play_time = play_time_manager->GetPlayTime(program_id);

    SetPlayTimeDialog dialog(this, current_play_time);

    if (dialog.exec() == QDialog::Accepted) {
        const u64 total_seconds = dialog.GetTotalSeconds();
        play_time_manager->SetPlayTime(program_id, total_seconds);
        game_list->PopulateAsync(UISettings::values.game_dirs);
    }
}

void MainWindow::OnGameListRemovePlayTimeData(u64 program_id) {
    if (QMessageBox::question(this, tr("Remove Play Time Data"), tr("Reset play time?"),
                              QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) != QMessageBox::Yes) {
        return;
    }

    play_time_manager->ResetProgramPlayTime(program_id);
    game_list->PopulateAsync(UISettings::values.game_dirs);
}

void MainWindow::OnGameListDumpRomFS(u64 program_id, const std::string& game_path,
                                     DumpRomFSTarget target) {
    const auto failed = [this] {
        QMessageBox::warning(this, tr("RomFS Extraction Failed!"),
                             tr("There was an error copying the RomFS files or the user "
                                "cancelled the operation."));
    };

    const auto loader = Loader::GetLoader(
        *QtCommon::system, QtCommon::vfs->OpenFile(game_path, FileSys::OpenMode::Read));
    if (loader == nullptr) {
        failed();
        return;
    }

    const auto& installed = QtCommon::system->GetContentProvider();

    u64 title_id{};
    FileSys::VirtualFile romfs;
    if (loader->GetFileType() == Loader::FileType::NX) {
        // An NX archive is never installed: it gives its own RomFS, update applied.
        Loader::AppLoader_NX nx_loader{*QtCommon::system,
                                       QtCommon::vfs->OpenFile(game_path, FileSys::OpenMode::Read),
                                       program_id};
        title_id = program_id;
        if (nx_loader.ReadPatchedRomFS(romfs) != Loader::ResultStatus::Success) {
            failed();
            return;
        }
    } else {
        FileSys::VirtualFile packed_update_raw{};
        loader->ReadUpdateRaw(packed_update_raw);

        u8 raw_type{};
        if (!SelectRomFSDumpTarget(installed, program_id, &title_id, &raw_type)) {
            failed();
            return;
        }

        const auto type = static_cast<FileSys::ContentRecordType>(raw_type);
        const auto base_nca = installed.GetEntry(title_id, type);
        if (!base_nca) {
            failed();
            return;
        }

        const FileSys::NCA update_nca{packed_update_raw, nullptr};
        if (type != FileSys::ContentRecordType::Program ||
            update_nca.GetStatus() != Loader::ResultStatus::ErrorMissingBKTRBaseRomFS ||
            update_nca.GetTitleId() != FileSys::GetUpdateTitleID(title_id)) {
            packed_update_raw = {};
        }

        const FileSys::PatchManager pm{title_id, QtCommon::system->GetFileSystemController(),
                                       installed};
        romfs = pm.PatchRomFS(base_nca.get(), base_nca->GetRomFS(), type, packed_update_raw, false);
    }

    const auto dump_dir =
        target == DumpRomFSTarget::Normal
            ? Common::FS::GetEdenPath(Common::FS::EdenPath::DumpDir)
            : Common::FS::GetEdenPath(Common::FS::EdenPath::SDMCDir) / "atmosphere" / "contents";
    const auto romfs_dir = fmt::format("{:016X}/romfs", title_id);

    const auto path = Common::FS::PathToUTF8String(dump_dir / romfs_dir);

    const auto out = VfsFilesystemCreateDirectoryWrapper(path, FileSys::OpenMode::ReadWrite);

    if (out == nullptr) {
        failed();
        QtCommon::vfs->DeleteDirectory(path);
        return;
    }

    bool ok = false;
    const QStringList selections{tr("Full"), tr("Skeleton")};
    const auto res = QInputDialog::getItem(
        this, tr("Select RomFS Dump Mode"),
        tr("Please select the how you would like the RomFS dumped.<br>Full will copy all of the "
           "files into the new directory while <br>skeleton will only create the directory "
           "structure."),
        selections, 0, false, &ok);
    if (!ok) {
        failed();
        QtCommon::vfs->DeleteDirectory(path);
        return;
    }

    const auto extracted = FileSys::ExtractRomFS(romfs);
    if (extracted == nullptr) {
        failed();
        return;
    }

    const auto full = res == selections.constFirst();

    // The expected required space is the size of the RomFS + 1 GiB
    const auto minimum_free_space = romfs->GetSize() + 0x40000000;

    if (full && Common::FS::GetFreeSpaceSize(path) < minimum_free_space) {
        QMessageBox::warning(this, tr("RomFS Extraction Failed!"),
                             tr("There is not enough free space at %1 to extract the RomFS. Please "
                                "free up space or select a different dump directory at "
                                "Emulation > Configure > System > Filesystem > Dump Root")
                                 .arg(QString::fromStdString(path)));
        return;
    }

    QProgressDialog progress(tr("Extracting RomFS..."), tr("Cancel"), 0, 100, this);
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(100);
    progress.setAutoClose(false);
    progress.setAutoReset(false);

    size_t read_size = 0;

    if (RomFSRawCopy(romfs->GetSize(), read_size, progress, extracted, out, full)) {
        progress.close();
        QMessageBox::information(this, tr("RomFS Extraction Succeeded!"),
                                 tr("The operation completed successfully."));
        QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(path)));
    } else {
        progress.close();
        failed();
        QtCommon::vfs->DeleteDirectory(path);
    }
}

// END
void MainWindow::OnGameListVerifyIntegrity(const std::string& game_path) {
    QtCommon::Content::VerifyGameContents(game_path);
}

void MainWindow::OnGameListCopyTID(u64 program_id) {
    QClipboard* clipboard = QGuiApplication::clipboard();
    clipboard->setText(QString::fromStdString(fmt::format("{:016X}", program_id)));
}

void MainWindow::OnGameListCreateShortcut(u64 program_id, const std::string& game_path,
                                          const QtCommon::Game::ShortcutTarget target) {
    // Create shortcu
    std::string arguments = fmt::format("-g \"{:s}\"", game_path);

    QtCommon::Game::CreateShortcut(game_path, program_id, "", target, arguments, true);
}

void MainWindow::OnGameListOpenDirectory(const QString& directory) {
    // TODO(crueter): QtCommon
    std::filesystem::path fs_path;
    if (directory == QStringLiteral("SDMC")) {
        fs_path =
            Common::FS::GetEdenPath(Common::FS::EdenPath::SDMCDir) / "Nintendo/Contents/registered";
    } else if (directory == QStringLiteral("UserNAND")) {
        fs_path =
            Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) / "user/Contents/registered";
    } else if (directory == QStringLiteral("SysNAND")) {
        fs_path =
            Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) / "system/Contents/registered";
    } else {
        fs_path = directory.toStdString();
    }

    const auto qt_path = QString::fromStdString(Common::FS::PathToUTF8String(fs_path));

    if (!Common::FS::IsDir(fs_path)) {
        QMessageBox::critical(this, tr("Error Opening %1").arg(qt_path),
                              tr("Folder does not exist!"));
        return;
    }

    QDesktopServices::openUrl(QUrl::fromLocalFile(qt_path));
}

void MainWindow::OnGameListAddDirectory() {
    const QString dir_path = QFileDialog::getExistingDirectory(this, tr("Select Directory"));
    if (dir_path.isEmpty()) {
        return;
    }

    UISettings::GameDir game_dir{dir_path.toStdString(), false, true};
    if (!UISettings::values.game_dirs.contains(game_dir)) {
        UISettings::values.game_dirs.append(game_dir);
        game_list->PopulateAsync(UISettings::values.game_dirs);
    } else {
        LOG_WARNING(Frontend, "Selected directory is already in the game list");
    }

    OnSaveConfig();
}

void MainWindow::OnGameListShowList(bool) {
    if (emulation_running && ui->action_Single_Window_Mode->isChecked())
        return;
    // (The list itself stays hidden: shown, it pushed the home aside for a moment.)
    UpdateHome();
};

void MainWindow::OnGameListOpenPerGameProperties(const std::string& file) {
    u64 title_id{};
    const auto v_file = Core::GetGameFileFromPath(QtCommon::vfs, file);
    const auto loader = Loader::GetLoader(*QtCommon::system, v_file);

    if (loader == nullptr || loader->ReadProgramId(title_id) != Loader::ResultStatus::Success) {
        QMessageBox::information(this, tr("Properties"),
                                 tr("The game properties could not be loaded."));
        return;
    }

    OpenPerGameConfiguration(title_id, file);
}

void MainWindow::OnMenuLoadFile() {
    if (is_load_file_select_active) {
        return;
    }

    is_load_file_select_active = true;
    const QString extensions =
        QStringLiteral("*.")
            .append(QtCommon::supported_file_extensions.join(QStringLiteral(" *.")))
            .append(QStringLiteral(" main"));
    const QString file_filter = tr("Switch Executable (%1);;All Files (*.*)",
                                   "%1 is an identifier for the Switch executable file extensions.")
                                    .arg(extensions);
    const QString filename = QFileDialog::getOpenFileName(
        this, tr("Load File"), QString::fromStdString(UISettings::values.roms_path), file_filter);
    is_load_file_select_active = false;

    if (filename.isEmpty()) {
        return;
    }

    UISettings::values.roms_path = QFileInfo(filename).path().toStdString();
    BootGame(filename, ApplicationAppletParameters());
}

void MainWindow::OnMenuLoadFolder() {
    const QString dir_path =
        QFileDialog::getExistingDirectory(this, tr("Open Extracted ROM Directory"));

    if (dir_path.isNull()) {
        return;
    }

    const QDir dir{dir_path};
    const QStringList matching_main = dir.entryList({QStringLiteral("main")}, QDir::Files);
    if (matching_main.size() == 1) {
        BootGame(dir.path() + QDir::separator() + matching_main[0], ApplicationAppletParameters());
    } else {
        QMessageBox::warning(this, tr("Invalid Directory Selected"),
                             tr("The directory you have selected does not contain a 'main' file."));
    }
}

void MainWindow::IncrementInstallProgress() {
    install_progress->setValue(install_progress->value() + 1);
}

void MainWindow::OnMenuInstallToNAND() {
    const QString file_filter =
        tr("Installable Switch File (*.nca *.nsp *.nsz *.xci *.xcz);;Nintendo Content Archive "
           "(*.nca);;Nintendo Submission Package (*.nsp *.nsz);;NX Cartridge "
           "Image (*.xci *.xcz)");

    QStringList filenames = QFileDialog::getOpenFileNames(
        this, tr("Install Files"), QString::fromStdString(UISettings::values.roms_path),
        file_filter);

    if (!filenames.isEmpty()) {
        InstallFiles(filenames);
    }
}

void MainWindow::InstallFiles(QStringList filenames) {
    InstallDialog installDialog(this, filenames);
    if (installDialog.exec() == QDialog::Rejected) {
        return;
    }

    const QStringList files = installDialog.GetFiles();

    if (files.isEmpty()) {
        return;
    }

    // Save folder location of the first selected file
    UISettings::values.roms_path = QFileInfo(filenames[0]).path().toStdString();

    int remaining = filenames.size();

    // This would only overflow above 2^51 bytes (2.252 PB)
    int total_size = 0;
    for (const QString& file : files) {
        total_size += static_cast<int>(QFile(file).size() / CopyBufferSize);
    }
    if (total_size < 0) {
        LOG_CRITICAL(Frontend, "Attempting to install too many files, aborting.");
        return;
    }

    QStringList new_files{};         // Newly installed files that do not yet exist in the NAND
    QStringList overwritten_files{}; // Files that overwrote those existing in the NAND
    QStringList failed_files{};      // Files that failed to install due to errors
    bool detected_base_install{};    // Whether a base game was attempted to be installed

    ui->action_Install_File_NAND->setEnabled(false);

    install_progress = new QProgressDialog(QString{}, tr("Cancel"), 0, total_size, this);
    install_progress->setWindowFlags(windowFlags() & ~Qt::WindowMaximizeButtonHint);
    install_progress->setAttribute(Qt::WA_DeleteOnClose, true);
    install_progress->setFixedWidth(installDialog.GetMinimumWidth() + 40);
    install_progress->show();

    for (const QString& file : files) {
        install_progress->setWindowTitle(tr("%n file(s) remaining", "", remaining));
        install_progress->setLabelText(
            tr("Installing file \"%1\"...").arg(QFileInfo(file).fileName()));

        QFuture<ContentManager::InstallResult> future;
        ContentManager::InstallResult result;

        if (file.endsWith(QStringLiteral("nsp"), Qt::CaseInsensitive) ||
            file.endsWith(QStringLiteral("nsz"), Qt::CaseInsensitive) ||
            file.endsWith(QStringLiteral("xci"), Qt::CaseInsensitive) ||
            file.endsWith(QStringLiteral("xcz"), Qt::CaseInsensitive)) {
            const auto progress_callback = [this](size_t size, size_t progress) {
                emit UpdateInstallProgress();
                if (install_progress->wasCanceled()) {
                    return true;
                }
                return false;
            };
            future = QtConcurrent::run([&file, progress_callback] {
                return ContentManager::InstallNSP(*QtCommon::system, *QtCommon::vfs,
                                                  file.toStdString(), progress_callback);
            });

            while (!future.isFinished()) {
                QCoreApplication::processEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }

            result = future.result();

        } else {
            result = InstallNCA(file);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));

        switch (result) {
        case ContentManager::InstallResult::Success:
            new_files.append(QFileInfo(file).fileName());
            break;
        case ContentManager::InstallResult::Overwrite:
            overwritten_files.append(QFileInfo(file).fileName());
            break;
        case ContentManager::InstallResult::Failure:
            failed_files.append(QFileInfo(file).fileName());
            break;
        case ContentManager::InstallResult::BaseInstallAttempted:
            failed_files.append(QFileInfo(file).fileName());
            detected_base_install = true;
            break;
        }

        --remaining;
    }

    install_progress->close();

    if (detected_base_install) {
        QMessageBox::warning(
            this, tr("Install Results"),
            tr("To avoid possible conflicts, we discourage users from installing base games to the "
               "NAND.\nPlease, only use this feature to install updates and DLC."));
    }

    const QString install_results =
        (new_files.isEmpty() ? QString{}
                             : tr("%n file(s) were newly installed\n", "", new_files.size())) +
        (overwritten_files.isEmpty()
             ? QString{}
             : tr("%n file(s) were overwritten\n", "", overwritten_files.size())) +
        (failed_files.isEmpty() ? QString{}
                                : tr("%n file(s) failed to install\n", "", failed_files.size()));

    QMessageBox::information(this, tr("Install Results"), install_results);
    Common::FS::RemoveDirRecursively(Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) /
                                     "game_list");
    game_list->PopulateAsync(UISettings::values.game_dirs);
    ui->action_Install_File_NAND->setEnabled(true);
}

ContentManager::InstallResult MainWindow::InstallNCA(const QString& filename) {
    const QStringList tt_options{tr("System Application"),
                                 tr("System Archive"),
                                 tr("System Application Update"),
                                 tr("Firmware Package (Type A)"),
                                 tr("Firmware Package (Type B)"),
                                 tr("Game"),
                                 tr("Game Update"),
                                 tr("Game DLC"),
                                 tr("Delta Title")};
    bool ok;
    const auto item = QInputDialog::getItem(
        this, tr("Select NCA Install Type..."),
        tr("Please select the type of title you would like to install this NCA as:\n(In "
           "most instances, the default 'Game' is fine.)"),
        tt_options, 5, false, &ok);

    auto index = tt_options.indexOf(item);
    if (!ok || index == -1) {
        QMessageBox::warning(this, tr("Failed to Install"),
                             tr("The title type you selected for the NCA is invalid."));
        return ContentManager::InstallResult::Failure;
    }

    // If index is equal to or past Game, add the jump in TitleType.
    if (index >= 5) {
        index += static_cast<size_t>(FileSys::TitleType::Application) -
                 static_cast<size_t>(FileSys::TitleType::FirmwarePackageB);
    }

    const bool is_application = index >= static_cast<s32>(FileSys::TitleType::Application);
    const auto& fs_controller = QtCommon::system->GetFileSystemController();
    auto* registered_cache = is_application ? fs_controller.GetUserNANDContents()
                                            : fs_controller.GetSystemNANDContents();

    const auto progress_callback = [this](size_t size, size_t progress) {
        emit UpdateInstallProgress();
        if (install_progress->wasCanceled()) {
            return true;
        }
        return false;
    };
    return ContentManager::InstallNCA(*QtCommon::vfs, filename.toStdString(), *registered_cache,
                                      static_cast<FileSys::TitleType>(index), progress_callback);
}

void MainWindow::OnMenuRecentFile() {
    QAction* action = qobject_cast<QAction*>(sender());
    assert(action);

    const QString filename = action->data().toString();
    if (QFileInfo::exists(filename)) {
        BootGame(filename, ApplicationAppletParameters());
    } else {
        // Display an error message and remove the file from the list.
        QMessageBox::information(this, tr("File not found"),
                                 tr("File \"%1\" not found").arg(filename));

        UISettings::values.recent_files.removeOne(filename);
        UpdateRecentFiles();
    }
}

void MainWindow::OnStartGame() {
    PreventOSSleep();

    QtCommon::emu_thread->SetRunning(true);

    UpdateMenuState();
    OnTasStateChanged();

    play_time_manager->SetProgramId(QtCommon::system->GetApplicationProcessProgramID());
    play_time_manager->Start();

    discord_rpc->Update();
    Common::FeralGamemode::Start();
}

void MainWindow::OnRestartGame() {
    if (!QtCommon::system->IsPoweredOn()) {
        return;
    }

    if (ConfirmShutdownGame()) {
        // Make a copy since ShutdownGame edits game_path
        const auto current_game = QString(current_game_path);
        ShutdownGame();
        BootGame(current_game, ApplicationAppletParameters());
    }
}

void MainWindow::OnPauseGame() {
    QtCommon::emu_thread->SetRunning(false);
    play_time_manager->Stop();
    UpdateMenuState();
    AllowOSSleep();
    Common::FeralGamemode::Stop();
}

void MainWindow::OnPauseContinueGame() {
    if (emulation_running) {
        if (QtCommon::emu_thread->IsRunning()) {
            OnPauseGame();
        } else {
            OnStartGame();
        }
    }
}

void MainWindow::OnStopGame() {
    if (ConfirmShutdownGame()) {
        play_time_manager->Stop();
        if (OnShutdownBegin()) {
            OnShutdownBeginDialog();
        } else {
            OnEmulationStopped();
        }
    }
}

bool MainWindow::ConfirmShutdownGame() {
    if (UISettings::values.confirm_before_stopping.GetValue() == ConfirmStop::Ask_Always) {
        if (QtCommon::system->GetExitLocked()) {
            if (!ConfirmForceLockedExit()) {
                return false;
            }
        } else {
            if (!ConfirmChangeGame()) {
                return false;
            }
        }
    } else {
        if (UISettings::values.confirm_before_stopping.GetValue() ==
                ConfirmStop::Ask_Based_On_Game &&
            QtCommon::system->GetExitLocked()) {
            if (!ConfirmForceLockedExit()) {
                return false;
            }
        }
    }
    return true;
}

void MainWindow::OnLoadComplete() {
    loading_screen->OnLoadComplete();

    shader_status_overlay = new ShaderStatusOverlay(render_window);
    perf_overlay = new PerformanceOverlay(*QtCommon::system, this, render_window);
    perf_overlay->SetOptionsProvider([] {
        PerfOverlayOptions options;
        options.layout = UISettings::values.perf_overlay_layout.GetValue();
        options.position = static_cast<PerfOverlayPosition>(
            UISettings::values.perf_overlay_position.GetValue());
        return options;
    });
    connect(this, &MainWindow::positionChanged, perf_overlay, &PerformanceOverlay::resetPosition);
    connect(this, &MainWindow::statsUpdated, perf_overlay, &PerformanceOverlay::updateStats);
    perf_overlay->setVisible(ui->action_Show_Performance_Overlay->isChecked());

    connect(perf_overlay, &PerformanceOverlay::closed, perf_overlay,
            [this]() { ui->action_Show_Performance_Overlay->setChecked(false); });
}

void MainWindow::OnExecuteProgram(std::size_t program_index) {
    const u64 previous_program_id = QtCommon::system->GetApplicationProcessProgramID();

    const auto current_path =
        QString::fromStdString(QtCommon::system->GetCurrentApplicationFilePath());

    LOG_INFO(Frontend, "ExecuteProgram requested, program_index={} previous_program_id={:016X}",
             program_index, previous_program_id);

    ShutdownGame();

    auto params = ApplicationAppletParameters();
    params.program_index = static_cast<s32>(program_index);
    params.launch_type = Service::AM::LaunchType::ApplicationInitiated;

    if (previous_program_id > static_cast<u64>(Service::AM::AppletProgramId::MaxProgramId)) {
        params.previous_program_index =
            static_cast<s32>(previous_program_id - FileSys::GetBaseTitleID(previous_program_id));
        params.program_id = previous_program_id;
    }

    const auto filename = current_path.isEmpty() ? last_filename_booted : current_path;

    LOG_DEBUG(Frontend, "ExecuteProgram booting from path: {}", filename.toStdString());

    BootGame(filename, params);
}

void MainWindow::OnExit() {
    ShutdownGame();
}

void MainWindow::OnSaveConfig() {
    QtCommon::system->ApplySettings();
    config->SaveAllValues();
}

void MainWindow::ErrorDisplayDisplayError(QString error_code, QString error_text) {
    if (!emulation_running || close_pending || QtCommon::system->IsShuttingDown() || error_applet) {
        return;
    }

    error_applet = new OverlayDialog(render_window, *QtCommon::system, error_code, error_text,
                                     QString{}, tr("OK"), Qt::AlignLeft | Qt::AlignVCenter);
    error_applet->setWindowModality(Qt::NonModal);
    error_applet->installEventFilter(this);
    connect(error_applet, &QDialog::finished, this, [this] {
        auto* dialog = std::exchange(error_applet, nullptr);
        dialog->deleteLater();
        if (emulation_running) {
            emit ErrorDisplayFinished();
        }
    });
    error_applet->show();
}

void MainWindow::ErrorDisplayRequestExit() {
    if (error_applet) {
        error_applet->reject();
    }
}

void MainWindow::OnMenuReportCompatibility() {
    QtCommon::Frontend::Critical(
        tr("Function Disabled"),
        tr("Compatibility list reporting is currently disabled. Check back later!"));

    // #if defined(ARCHITECTURE_x86_64) && !defined(__APPLE__)
    //     const auto& caps = g_cpu_caps;
    //     const bool has_fma = caps.fma;
    //     const auto processor_count = std::thread::hardware_concurrency();
    //     const bool has_4threads = processor_count == 0 || processor_count >= 4;
    //     const bool has_8gb_ram = Common::GetMemInfo().TotalPhysicalMemory >= 8_GiB;
    //     const bool has_broken_vulkan = UISettings::values.has_broken_vulkan;

    //     if (!has_fma || !has_4threads || !has_8gb_ram || has_broken_vulkan) {
    //         QMessageBox::critical(this, tr("Hardware requirements not met"),
    //                               tr("Your system does not meet the recommended hardware
    //                               requirements. "
    //                                  "Compatibility reporting has been disabled."));
    //         return;
    //     }

    //     if (!Settings::values.eden_token.GetValue().empty() &&
    //         !Settings::values.eden_username.GetValue().empty()) {
    //     } else {
    //         QMessageBox::critical(
    //             this, tr("Missing yuzu Account"),
    //             tr("In order to submit a game compatibility test case, you must set up your web
    //             token "
    //                "and "
    //                "username.<br><br/>To link your eden account, go to Emulation &gt;
    //                Configuration "
    //                "&gt; "
    //                "Web."));
    //     }
    // #else
    //     QMessageBox::critical(this, tr("Hardware requirements not met"),
    //                           tr("Your system does not meet the recommended hardware
    //                           requirements. "
    //                              "Compatibility reporting has been disabled."));
    // #endif
}

void MainWindow::OpenURL(const QUrl& url) {
    const bool open = QDesktopServices::openUrl(url);
    if (!open) {
        QMessageBox::warning(this, tr("Error opening URL"),
                             tr("Unable to open the URL \"%1\".").arg(url.toString()));
    }
}

void MainWindow::OnOpenModsPage() {
    OpenURL(QUrl(QStringLiteral("https://github.com/eden-emulator/yuzu-mod-archive")));
}

void MainWindow::OnOpenUserHandbook() {
    OpenURL(QUrl(QStringLiteral(
        "https://git.eden-emu.dev/eden-emu/eden/src/branch/master/docs/user/README.md")));
}

void MainWindow::ToggleFullscreen() {
    if (!emulation_running && !ui->action_Single_Window_Mode->isChecked()) {
        return;
    }
    if (ui->action_Fullscreen->isChecked()) {
        ShowFullscreen();
    } else {
        HideFullscreen();
    }
    UISettings::values.fullscreen = ui->action_Fullscreen->isChecked();
}

// We're going to return the screen that the given window has the most pixels on
static QScreen* GuessCurrentScreen(QWidget* window) {
    const QList<QScreen*> screens = QGuiApplication::screens();
    return *std::max_element(
        screens.cbegin(), screens.cend(), [window](const QScreen* left, const QScreen* right) {
            const QSize left_size = left->geometry().intersected(window->geometry()).size();
            const QSize right_size = right->geometry().intersected(window->geometry()).size();
            return (left_size.height() * left_size.width()) <
                   (right_size.height() * right_size.width());
        });
}

bool MainWindow::UsingExclusiveFullscreen() {
    // Without a border everywhere else: games and home with two modes got in each other's way.
    return QGuiApplication::platformName() == QStringLiteral("wayland") ||
           QGuiApplication::platformName() == QStringLiteral("wayland-egl");
}

void MainWindow::ShowFullscreen() {
    if (ui->action_Single_Window_Mode->isChecked() &&
        (isFullScreen() || (windowFlags() & Qt::FramelessWindowHint))) {
        statusBar()->hide(); // The home already was
        return;
    }
    const auto show_fullscreen = [this](QWidget* window) {
        if (UsingExclusiveFullscreen()) {
            window->showFullScreen();
            return;
        }
        window->hide();
        window->setWindowFlags(window->windowFlags() | Qt::FramelessWindowHint);
        const auto screen_geometry = GuessCurrentScreen(window)->geometry();
        window->setGeometry(screen_geometry.x(), screen_geometry.y(), screen_geometry.width(),
                            screen_geometry.height() + 1);
        window->raise();
        window->showNormal();
    };

    if (ui->action_Single_Window_Mode->isChecked()) {
        UISettings::values.geometry = saveGeometry();

        statusBar()->hide();

        show_fullscreen(this);
    } else {
        UISettings::values.renderwindow_geometry = render_window->saveGeometry();
        show_fullscreen(render_window);
    }
}

void MainWindow::HideFullscreen() {
    if (ui->action_Single_Window_Mode->isChecked()) {
        // As it was entered: a game may have had another mode than the home.
        if (!(windowFlags() & Qt::FramelessWindowHint)) {
            showNormal();
            restoreGeometry(UISettings::values.geometry);
        } else {
            hide();
            setWindowFlags(windowFlags() & ~Qt::FramelessWindowHint);
            restoreGeometry(UISettings::values.geometry);
            raise();
            show();
        }

        UpdateHome();
    } else {
        if (UsingExclusiveFullscreen()) {
            render_window->showNormal();
            render_window->restoreGeometry(UISettings::values.renderwindow_geometry);
        } else {
            render_window->hide();
            render_window->setWindowFlags(windowFlags() & ~Qt::FramelessWindowHint);
            render_window->restoreGeometry(UISettings::values.renderwindow_geometry);
            render_window->raise();
            render_window->show();
        }
    }
}

void MainWindow::ToggleWindowMode() {
    if (ui->action_Single_Window_Mode->isChecked()) {
        // Render in the main window...
        render_window->BackupGeometry();
        ui->horizontalLayout->addWidget(render_window);
        render_window->setFocusPolicy(Qt::StrongFocus);
        if (emulation_running) {
            render_window->setVisible(true);
            render_window->setFocus();
            game_list->hide();
        }

    } else {
        // Render in a separate window...
        ui->horizontalLayout->removeWidget(render_window);
        render_window->setParent(nullptr);
        render_window->setFocusPolicy(Qt::NoFocus);
        if (emulation_running) {
            render_window->setVisible(true);
            render_window->RestoreGeometry();
        }
    }
}

void MainWindow::ResetWindowSize(u32 width, u32 height) {
    const auto aspect_ratio = Layout::EmulationAspectRatio(Settings::values.aspect_ratio.GetValue(),
                                                           float(height) / width);
    const bool single_window = ui->action_Single_Window_Mode->isChecked();

    // Wayland drops a window out of a compositor-managed fullscreen/maximized state when the
    // client resizes it. Such a window was not sized by us, so leave it alone.
    QWidget* const target = single_window ? static_cast<QWidget*>(this) : render_window;
    if (target->isFullScreen() || target->isMaximized()) {
        return;
    }

    const bool show_status_bar = ui->action_Show_Status_Bar->isChecked();
    const auto status_bar_height = (single_window && show_status_bar) ? statusBar()->height() : 0;
    const auto menu_bar_height = single_window ? 0 : 0;
    const auto extra_height = menu_bar_height + status_bar_height;

    auto* current_screen = this->screen();
    if (!current_screen) {
        current_screen = QGuiApplication::primaryScreen();
    }
    const auto available = current_screen ? current_screen->availableGeometry() : QRect();

    u32 target_h = height;
    u32 target_w = static_cast<u32>(std::round(height / aspect_ratio));

    if (!available.isEmpty()) {
        const int max_w = available.width();
        const int max_h = available.height() - extra_height;
        if (max_w > 0 && max_h > 0 &&
            (target_w > static_cast<u32>(max_w) || target_h > static_cast<u32>(max_h))) {
            const float scale = (std::min)(float(max_w) / target_w, float(max_h) / target_h);
            target_w = (std::max)(1U, static_cast<u32>(std::round(target_w * scale)));
            target_h = (std::max)(1U, static_cast<u32>(std::round(target_h * scale)));
        }
    }

    if (!single_window) {
        render_window->resize(target_w, target_h);
    } else {
        resize(target_w, target_h + extra_height);
    }
}

void MainWindow::ResetWindowSize720() {
    ResetWindowSize(Layout::ScreenUndocked::Width, Layout::ScreenUndocked::Height);
}

void MainWindow::ResetWindowSize900() {
    ResetWindowSize(1600U, 900U);
}

void MainWindow::ResetWindowSize1080() {
    ResetWindowSize(Layout::ScreenDocked::Width, Layout::ScreenDocked::Height);
}

void MainWindow::SetGameListMode(Settings::GameListMode mode) {
    ui->action_Grid_View->setChecked(mode == Settings::GameListMode::GridView);
    ui->action_Tree_View->setChecked(mode == Settings::GameListMode::TreeView);
    ui->action_Carousel_View->setChecked(mode == Settings::GameListMode::CarouselView);

    UISettings::values.game_list_mode = mode;
    ui->action_Show_Game_Name->setEnabled(mode != Settings::GameListMode::TreeView);

    SyncIconSizeActions();
    game_list->ResetViewMode();
}

void MainWindow::SetGridView() {
    SetGameListMode(Settings::GameListMode::GridView);
}

void MainWindow::SetTreeView() {
    SetGameListMode(Settings::GameListMode::TreeView);
}

void MainWindow::SetCarouselView() {
    SetGameListMode(Settings::GameListMode::CarouselView);
}

void MainWindow::SetGameIconSize(u32 size) {
    // Each game list mode keeps its own size; the model holds icons at the largest one, so
    // nothing needs rescanning.
    UISettings::GameIconSizeSetting(UISettings::values.game_list_mode.GetValue()).SetValue(size);
    SyncIconSizeActions();
    game_list->UpdateIconSizes();
}

void MainWindow::SyncIconSizeActions() {
    const u32 size = UISettings::GameIconSize();
    const auto actions = game_size_actions->actions();
    for (size_t i = 0; i < default_game_icon_sizes.size(); i++) {
        actions.at(i)->setChecked(default_game_icon_sizes[i].first == size);
    }
}

void MainWindow::ToggleShowGameName() {
    auto& setting = UISettings::values.show_game_name;
    const bool newValue = !setting.GetValue();
    ui->action_Show_Game_Name->setChecked(newValue);
    setting.SetValue(newValue);

    game_list->UpdateIconSizes();
    game_list->RefreshGameDirectory();
}

void MainWindow::OnConfigure() {
    OpenConfigureDialog(false);
}

void MainWindow::OnConfigureProfiles() {
    OpenConfigureDialog(true);
}

void MainWindow::OpenConfigureDialog(bool select_profiles) {
    const auto old_theme = UISettings::values.theme;
    const bool old_discord_presence = UISettings::values.enable_discord_presence.GetValue();
    const auto old_language_index = Settings::values.language_index.GetValue();
    const bool old_gamemode = UISettings::values.enable_gamemode.GetValue();
#ifdef ENABLE_UPDATE_CHECKER
    const auto old_update_channel = UISettings::values.update_channel.GetValue();
#endif
#ifdef __unix__
    const bool old_force_x11 = UISettings::values.gui_force_x11.GetValue();
#endif
#ifdef YUZU_ENABLE_MCP
    const bool old_mcp_enabled = Settings::values.enable_mcp_server.GetValue();
    const u16 old_mcp_port = Settings::values.mcp_port.GetValue();
    const std::string old_mcp_token = Settings::values.mcp_token.GetValue();
    const bool old_mcp_writes = Settings::values.mcp_allow_writes.GetValue();
#endif

    Settings::SetConfiguringGlobal(true);
    ConfigureDialog configure_dialog(this, hotkey_registry, input_subsystem.get(),
                                     vk_device_records, *QtCommon::system,
                                     !multiplayer_state->IsHostingPublicRoom());
    connect(&configure_dialog, &ConfigureDialog::LanguageChanged, this,
            &MainWindow::OnLanguageChanged);
    connect(&configure_dialog, &ConfigureDialog::ExternalContentDirsChanged, this,
            &MainWindow::OnGameListRefresh);
#ifdef ENABLE_UPDATE_CHECKER
    // Opened once the settings are closed and applied, so it never runs on top of them.
    connect(&configure_dialog, &ConfigureDialog::OpenVersionManagerRequested, this,
            [this] { QTimer::singleShot(0, this, &MainWindow::OnVersionManager); });
    connect(&configure_dialog, &ConfigureDialog::LaunchExperimentalBuildRequested, this,
            [this](const QString& install_dir) {
                QTimer::singleShot(0, this, [this, install_dir] {
                    const auto state = TesterBuild::LoadState(TesterLauncher::StateFile());
                    TesterLauncher::SwitchAndLaunch(
                        TesterBuild::ReadInstallInfo(
                            TesterBuild::PathFromUtf8(install_dir.toStdString()), state),
                        this);
                });
            });
#endif

    if (select_profiles) {
        configure_dialog.SelectProfilesTab();
    }

    const int result =
        select_profiles ? configure_dialog.exec()
                        : DialogPages::Run(home_view, configure_dialog,
                                           HomeText("Advanced settings", "Réglages avancés"));
    if (result != QDialog::Accepted && !UISettings::values.configuration_applied &&
        !UISettings::values.reset_to_defaults) {
        // Runs if the user hit Cancel or closed the window, and did not ever press the Apply button
        // or `Reset to Defaults` button
        return;
    } else if (result == QDialog::Accepted) {
        // Only apply new changes if user hit Okay
        // This is here to avoid applying changes if the user hit Apply, made some changes, then hit
        // Cancel
        configure_dialog.ApplyConfiguration();
    } else if (UISettings::values.reset_to_defaults) {
        LOG_INFO(Frontend, "Resetting all settings to defaults");
        if (!Common::FS::RemoveFile(config->GetConfigFilePath())) {
            LOG_WARNING(Frontend, "Failed to remove configuration file");
        }
        if (!Common::FS::RemoveDirContentsRecursively(
                Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "custom")) {
            LOG_WARNING(Frontend, "Failed to remove custom configuration files");
        }
        if (!Common::FS::RemoveDirRecursively(
                Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) / "game_list")) {
            LOG_WARNING(Frontend, "Failed to remove game metadata cache files");
        }

        // Explicitly save the game directories, since reinitializing config does not explicitly do
        // so.
        QVector<UISettings::GameDir> old_game_dirs = std::move(UISettings::values.game_dirs);
        QVector<u64> old_favorited_ids = std::move(UISettings::values.favorited_ids);

        Settings::values.disabled_addons.clear();

        config = std::make_unique<QtConfig>();
        UISettings::values.reset_to_defaults = false;

        UISettings::values.game_dirs = std::move(old_game_dirs);
        UISettings::values.favorited_ids = std::move(old_favorited_ids);

        InitializeRecentFileMenuActions();

        SetDefaultUIGeometry();
        RestoreUIState();
    }
    InitializeHotkeys();
#ifdef YUZU_ENABLE_MCP
    ApplyMcpSettings(old_mcp_enabled, old_mcp_port, old_mcp_token, old_mcp_writes);
#endif

    if (UISettings::values.theme != old_theme) {
        UpdateUITheme();
        game_list->ApplyThemeBackgroundColor(qApp->palette().color(QPalette::AlternateBase));
    }
    if (UISettings::values.enable_discord_presence.GetValue() != old_discord_presence) {
        SetDiscordEnabled(UISettings::values.enable_discord_presence.GetValue());
    }
    if (UISettings::values.enable_gamemode.GetValue() != old_gamemode) {
        SetGamemodeEnabled(UISettings::values.enable_gamemode.GetValue());
    }
#ifdef __unix__
    if (UISettings::values.gui_force_x11.GetValue() != old_force_x11) {
        GraphicsBackend::SetForceX11(UISettings::values.gui_force_x11.GetValue());
    }
#endif

    if (!multiplayer_state->IsHostingPublicRoom()) {
        multiplayer_state->UpdateCredentials();
    }

    emit UpdateThemedIcons();

    const auto reload = UISettings::values.is_game_list_reload_pending.exchange(false);
    if (reload || Settings::values.language_index.GetValue() != old_language_index) {
        game_list->PopulateAsync(UISettings::values.game_dirs);
    }

    UISettings::values.configuration_applied = false;

    UpdateSessionTimer();
    config->SaveAllValues();

#ifdef ENABLE_UPDATE_CHECKER
    // Checked right away, as a switch between daily builds and tagged releases is only offered when
    // asked for.
    const auto update_channel = UISettings::values.update_channel.GetValue();
    if (update_channel != old_update_channel && update_channel != Settings::UpdateChannel::Unset &&
        UpdateChecker::BuildChannel()) {
        CheckForUpdates(true);
    }
#endif

    if ((UISettings::values.hide_mouse || Settings::values.mouse_panning) && emulation_running) {
        render_window->installEventFilter(render_window);
        render_window->setAttribute(Qt::WA_Hover, true);
    } else {
        render_window->removeEventFilter(render_window);
        render_window->setAttribute(Qt::WA_Hover, false);
    }

    if (UISettings::values.hide_mouse) {
        mouse_hide_timer.start();
    }

    // Restart camera config
    if (emulation_running) {
        render_window->FinalizeCamera();
        render_window->InitializeCamera();
    }

    if (!UISettings::values.has_broken_vulkan) {
        renderer_status_button->setEnabled(!emulation_running);
    }

    UpdateStatusButtons();
    controller_dialog->refreshConfiguration();
    QtCommon::system->ApplySettings();
}

void MainWindow::OnConfigureTas() {
    ConfigureTasDialog dialog(this);
    const auto result = dialog.exec();

    if (result != QDialog::Accepted && !UISettings::values.configuration_applied) {
        Settings::RestoreGlobalState(QtCommon::system->IsPoweredOn());
        return;
    } else if (result == QDialog::Accepted) {
        dialog.ApplyConfiguration();
        OnSaveConfig();
    }
}

void MainWindow::OnTasStartStop() {
    if (!emulation_running) {
        return;
    }

    // Disable system buttons to prevent TAS from executing a hotkey
    auto* controller =
        QtCommon::system->HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    controller->ResetSystemButtons();

    input_subsystem->GetTas()->StartStop();
    OnTasStateChanged();
}

void MainWindow::OnTasRecord() {
    if (!emulation_running) {
        return;
    }
    if (is_tas_recording_dialog_active) {
        return;
    }

    // Disable system buttons to prevent TAS from recording a hotkey
    auto* controller =
        QtCommon::system->HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    controller->ResetSystemButtons();

    const bool is_recording = input_subsystem->GetTas()->Record();
    if (!is_recording) {
        if (Settings::values.tas_show_recording_dialog.GetValue()) {
            is_tas_recording_dialog_active = true;

            bool answer = question(this, tr("TAS Recording"), tr("Overwrite file of player 1?"),
                                   QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);

            input_subsystem->GetTas()->SaveRecording(answer);
            is_tas_recording_dialog_active = false;
        } else {
            input_subsystem->GetTas()->SaveRecording(true);
        }
    }
    OnTasStateChanged();
}

void MainWindow::OnTasReset() {
    input_subsystem->GetTas()->Reset();
}

void MainWindow::OnToggleDockedMode() {
    const bool is_docked = Settings::IsDockedMode();
    auto* player_1 =
        QtCommon::system->HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    auto* handheld =
        QtCommon::system->HIDCore().GetEmulatedController(Core::HID::NpadIdType::Handheld);

    if (!is_docked && handheld->IsConnected()) {
        QMessageBox::warning(this, tr("Invalid config detected"),
                             tr("Handheld controller can't be used on docked mode. Pro "
                                "controller will be selected."));
        handheld->Disconnect();
        player_1->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
        player_1->Connect();
        controller_dialog->refreshConfiguration();
    }

    KeepForGame(Settings::values.use_docked_mode);
    Settings::values.use_docked_mode.SetValue(is_docked ? Settings::ConsoleMode::Handheld
                                                        : Settings::ConsoleMode::Docked);
    UpdateDockedButton();
    OnDockedModeChanged(is_docked, !is_docked, *QtCommon::system);
    StoreGameChoices();
}

void MainWindow::KeepForGame(Settings::BasicSetting& setting) {
    if (emulation_running && setting.Switchable()) {
        setting.SetGlobal(false);
    }
}

void MainWindow::StoreGameChoices() {
    const u64 title_id =
        emulation_running ? QtCommon::system->GetApplicationProcessProgramID() : 0;
    if (title_id == 0) {
        return;
    }
    // Only those the game has of its own: a click on one button must not pin the others.
    // The others are written as the shared ones they are.
    const std::array<const Settings::BasicSetting*, 8> choices{
        &Settings::values.nx2_screen_fsr,
        &Settings::values.nx2_frame_rate,
        &Settings::values.anti_aliasing, &Settings::values.use_docked_mode,
        &Settings::values.gpu_accuracy,  &Settings::values.max_anisotropy,
        &Settings::values.aspect_ratio,  &Settings::values.vsync_mode};
    Config::StoreGameChoices(fmt::format("{:016X}", title_id), choices,
                             Common::UpscalerStatus::UserOff());
}

void MainWindow::OnToggleGpuAccuracy() {
    switch (Settings::values.gpu_accuracy.GetValue()) {
    case Settings::GpuAccuracy::Low:
        KeepForGame(Settings::values.gpu_accuracy);
        Settings::values.gpu_accuracy.SetValue(Settings::GpuAccuracy::High);
        break;
    case Settings::GpuAccuracy::High:
        KeepForGame(Settings::values.gpu_accuracy);
        Settings::values.gpu_accuracy.SetValue(Settings::GpuAccuracy::Low);
        break;
    }

    QtCommon::system->ApplySettings();
    UpdateGPUAccuracyButton();
    StoreGameChoices();
}

void MainWindow::OnToggleGraphicsPath() {
    const auto path = Settings::values.graphics_path.GetValue();
    Settings::values.graphics_path.SetValue(path == Settings::GraphicsPath::Hle
                                                ? Settings::GraphicsPath::Emulated
                                                : Settings::GraphicsPath::Hle);
    UpdateGraphicsPathButton();
}

void MainWindow::OnMute() {
    Settings::values.audio_muted = !Settings::values.audio_muted;
    UpdateVolumeUI();
}

void MainWindow::OnDecreaseVolume() {
    Settings::values.audio_muted = false;
    const auto current_volume = static_cast<s32>(Settings::values.volume.GetValue());
    int step = 5;
    if (current_volume <= 30) {
        step = 2;
    }
    if (current_volume <= 6) {
        step = 1;
    }
    Settings::values.volume.SetValue((std::max)(current_volume - step, 0));
    UpdateVolumeUI();
}

void MainWindow::OnIncreaseVolume() {
    Settings::values.audio_muted = false;
    const auto current_volume = static_cast<s32>(Settings::values.volume.GetValue());
    int step = 5;
    if (current_volume < 30) {
        step = 2;
    }
    if (current_volume < 6) {
        step = 1;
    }
    Settings::values.volume.SetValue(current_volume + step);
    UpdateVolumeUI();
}

void MainWindow::OnToggleAdaptingFilter() {
    if (true) {
        return; // Always ScaleForce: see FixScaling
    }
    auto filter = Settings::values.scaling_filter.GetValue();
    filter = Settings::ScalingFilter(u32(filter) + 1);
    if (u32(filter) > u32(Settings::EnumMetadata<Settings::ScalingFilter>::GetLast()))
        filter = Settings::EnumMetadata<Settings::ScalingFilter>::GetFirst();
    KeepForGame(Settings::values.scaling_filter);
    Settings::values.scaling_filter.SetValue(filter);
    filter_status_button->setChecked(true);
    UpdateFilterText();
    StoreGameChoices();
}

void MainWindow::OnToggleGraphicsAPI() {
    auto api = Settings::values.renderer_backend.GetValue();
    switch (api) {
#ifdef HAS_OPENGL
    case Settings::RendererBackend::Vulkan:
        api = Settings::RendererBackend::OpenGL_GLSL;
        break;
    case Settings::RendererBackend::OpenGL_GLSL:
        api = Settings::RendererBackend::OpenGL_GLASM;
        break;
    case Settings::RendererBackend::OpenGL_GLASM:
        api = Settings::RendererBackend::OpenGL_SPIRV;
        break;
    case Settings::RendererBackend::OpenGL_SPIRV:
        api = Settings::RendererBackend::Null;
        break;
#else
    case Settings::RendererBackend::Vulkan:
        api = Settings::RendererBackend::Null;
        break;
#endif
    case Settings::RendererBackend::Null:
        api = Settings::RendererBackend::Vulkan;
        break;
    default:
        break;
    }
    Settings::values.renderer_backend.SetValue(api);
    renderer_status_button->setChecked(api == Settings::RendererBackend::Vulkan);
    UpdateAPIText();
}

void MainWindow::OnConfigurePerGame() {
    const u64 title_id = QtCommon::system->GetApplicationProcessProgramID();
    OpenPerGameConfiguration(title_id, current_game_path.toStdString());
}

void MainWindow::OpenPerGameConfiguration(u64 title_id, const std::string& file_name) {
    const auto v_file = Core::GetGameFileFromPath(QtCommon::vfs, file_name);

    Settings::SetConfiguringGlobal(false);
    ConfigurePerGame dialog(this, title_id, file_name, vk_device_records, *QtCommon::system);
    dialog.LoadFromFile(v_file);

    const int result = DialogPages::Run(home_view, dialog,
                                        HomeText("All its settings", "Tous ses réglages"));

    if (result != QDialog::Accepted && !UISettings::values.configuration_applied) {
        Settings::RestoreGlobalState(QtCommon::system->IsPoweredOn());
        return;
    } else if (result == QDialog::Accepted) {
        dialog.ApplyConfiguration();
    }

    const auto reload = UISettings::values.is_game_list_reload_pending.exchange(false);
    if (reload) {
        OnGameListRefresh();
    }

    // Do not cause the global config to write local settings into the config file
    const bool is_powered_on = QtCommon::system->IsPoweredOn();
    Settings::RestoreGlobalState(is_powered_on);
    QtCommon::system->HIDCore().ReloadInputDevices();

    UISettings::values.configuration_applied = false;

    if (!is_powered_on) {
        config->SaveAllValues();
    }
}

void MainWindow::OnLoadAmiibo() {
    if (QtCommon::emu_thread == nullptr || !QtCommon::emu_thread->IsRunning() ||
        is_amiibo_file_select_active)
        return;

    auto* virtual_amiibo = input_subsystem->GetVirtualAmiibo();

    // Remove amiibo if one is connected
    if (virtual_amiibo->GetCurrentState() == InputCommon::VirtualAmiibo::State::TagNearby) {
        virtual_amiibo->CloseAmiibo();
        QMessageBox::warning(this, tr("Amiibo"), tr("The current amiibo has been removed"));
        return;
    }

    if (virtual_amiibo->GetCurrentState() != InputCommon::VirtualAmiibo::State::WaitingForAmiibo) {
        QMessageBox::warning(this, tr("Error"), tr("The current game is not looking for amiibos"));
        return;
    }

    is_amiibo_file_select_active = true;
    const QString extensions{QStringLiteral("*.bin")};
    const QString file_filter = tr("Amiibo File (%1);; All Files (*.*)").arg(extensions);
    const QString filename = QFileDialog::getOpenFileName(this, tr("Load Amiibo"), {}, file_filter);
    is_amiibo_file_select_active = false;

    if (filename.isEmpty()) {
        return;
    }

    LoadAmiibo(filename);
}

// TODO(crueter): does this need to be ported to QML?
bool MainWindow::question(QWidget* parent, const QString& title, const QString& text,
                          QMessageBox::StandardButtons buttons,
                          QMessageBox::StandardButton defaultButton) {
    QMessageBox* box_dialog = new QMessageBox(parent);
    box_dialog->setWindowTitle(title);
    box_dialog->setText(text);
    box_dialog->setStandardButtons(buttons);
    box_dialog->setDefaultButton(defaultButton);

    ControllerNavigation* controller_navigation =
        new ControllerNavigation(QtCommon::system->HIDCore(), box_dialog);
    connect(controller_navigation, &ControllerNavigation::TriggerKeyboardEvent, box_dialog,
            [box_dialog](Qt::Key key) {
                QKeyEvent* event = new QKeyEvent(QEvent::KeyPress, key, Qt::NoModifier);
                QCoreApplication::postEvent(box_dialog, event);
            });
    int res = box_dialog->exec();

    controller_navigation->UnloadController();
    return res == QMessageBox::Yes;
}

void MainWindow::LoadAmiibo(const QString& filename) {
    auto* virtual_amiibo = input_subsystem->GetVirtualAmiibo();
    const QString title = tr("Error loading Amiibo data");
    // Remove amiibo if one is connected
    if (virtual_amiibo->GetCurrentState() == InputCommon::VirtualAmiibo::State::TagNearby) {
        virtual_amiibo->CloseAmiibo();
        QMessageBox::warning(this, tr("Amiibo"), tr("The current amiibo has been removed"));
        return;
    }

    switch (virtual_amiibo->LoadAmiibo(filename.toStdString())) {
    case InputCommon::VirtualAmiibo::Info::NotAnAmiibo:
        QMessageBox::warning(this, title, tr("The selected file is not a valid amiibo"));
        break;
    case InputCommon::VirtualAmiibo::Info::UnableToLoad:
        QMessageBox::warning(this, title, tr("The selected file is already on use"));
        break;
    case InputCommon::VirtualAmiibo::Info::WrongDeviceState:
        QMessageBox::warning(this, title, tr("The current game is not looking for amiibos"));
        break;
    case InputCommon::VirtualAmiibo::Info::Unknown:
        QMessageBox::warning(this, title, tr("An unknown error occurred"));
        break;
    default:
        break;
    }
}

void MainWindow::OnOpenRootDataFolder() {
    QtCommon::Game::OpenRootDataFolder();
}

void MainWindow::OnOpenNANDFolder() {
    QtCommon::Game::OpenNANDFolder();
}

void MainWindow::OnOpenSDMCFolder() {
    QtCommon::Game::OpenSDMCFolder();
}

void MainWindow::OnOpenModFolder() {
    QtCommon::Game::OpenModFolder();
}

void MainWindow::OnOpenLogFolder() {
    QtCommon::Game::OpenLogFolder();
}

void MainWindow::OnVerifyInstalledContents() {
    QtCommon::Content::VerifyInstalledContents();
}

void MainWindow::OnInstallFirmware() {
    QtCommon::Content::InstallFirmware();
    OnCheckFirmwareDecryption();
}

void MainWindow::OnInstallFirmwareFromZIP() {
    QtCommon::Content::InstallFirmwareZip();
    OnCheckFirmwareDecryption();
}

// TODO(crueter): QtCommon this: game list populate can be a signal?
void MainWindow::OnInstallDecryptionKeys() {
    // Don't do this while emulation is running.
    if (QtCommon::emu_thread != nullptr && QtCommon::emu_thread->IsRunning())
        return;

    QtCommon::Content::InstallKeys();

    game_list->PopulateAsync(UISettings::values.game_dirs);
    OnCheckFirmwareDecryption();
}

void MainWindow::OnAbout() {
    AboutDialog aboutDialog(this);
    aboutDialog.exec();
}

void MainWindow::OnEdenDependencies() {
    DepsDialog depsDialog(this);
    depsDialog.exec();
}

void MainWindow::OnDataDialog() {
    DataDialog dataDialog(this);
    dataDialog.exec();

    // refresh stuff in case it was cleared
    OnGameListRefresh();
}

void MainWindow::OnToggleFilterBar() {
    game_list->SetFilterVisible(ui->action_Show_Filter_Bar->isChecked());
    if (ui->action_Show_Filter_Bar->isChecked())
        game_list->SetFilterFocus();
    else
        game_list->ClearFilter();
}

void MainWindow::OnToggleStatusBar() {
    statusBar()->setVisible(ui->action_Show_Status_Bar->isChecked());
}

void MainWindow::OnTogglePerfOverlay() {
    if (perf_overlay)
        perf_overlay->setVisible(ui->action_Show_Performance_Overlay->isChecked());
    UpdateShaderStatusOverlay();
}

void MainWindow::UpdateShaderStatusOverlay() {
    if (!shader_status_overlay) {
        return;
    }
    if (ui->action_Show_Shader_Status_Overlay->isChecked() && !shader_building_label->isHidden()) {
        shader_status_overlay->SetStatus(shader_building_label->text(),
                                        perf_overlay ? perf_overlay->VisibleGeometry() : QRect{});
    } else {
        shader_status_overlay->SetStatus({});
    }
}

#ifdef HAS_RESHADE
void MainWindow::OnPostProcessingShaders() {
    if (post_processing_dialog == nullptr) {
        post_processing_dialog = new ConfigurePostProcessing(this);
        connect(post_processing_dialog, &QDialog::finished, post_processing_dialog, [this]() {
            post_processing_dialog->deleteLater();
            post_processing_dialog = nullptr;
            UpdatePostShaderText();
        });
    }

    post_processing_dialog->show();
    post_processing_dialog->raise();
    post_processing_dialog->activateWindow();
}
#endif

void MainWindow::OnGameListRefresh() {
    // Resets metadata cache and reloads
    QtCommon::Game::ResetMetadata(false);
    game_list->RefreshGameDirectory();
    game_list->RefreshExternalContent();
    SetFirmwareVersion();
}

#ifdef EGLANTINE_NX_TOOLS
bool MainWindow::PrepareNxWrite() {
    if (boot_in_progress || close_pending || nx_write_in_progress) {
        return false;
    }
    if (emulation_running || QtCommon::system->IsPoweredOn()) {
        QMessageBox::information(this, tr("NX Archive"),
                                 tr("Stop emulation before changing the archive or its sources."));
        return false;
    }
    nx_write_in_progress = true;
    game_list->SetScanEnabled(false);
    QtCommon::provider->ClearAllEntries();
    return true;
}
#endif

void MainWindow::OnGameListConvertToNup(const std::string& game_path) {
    if (nup_running)
        return;

    const auto root =
        FileSys::Nup::DumpRootFromMain(std::filesystem::path{Common::FS::ToU8String(game_path)});
    if (!root)
        return;
    const QString convert_title = tr("Convert to NUP");
    const auto archive = FileSys::Nup::DefaultArchivePath(*root);
    if (std::filesystem::exists(archive)) {
        QMessageBox::information(
            this, convert_title,
            tr("The target archive already exists:\n%1")
                .arg(QString::fromStdString(Common::FS::PathToUTF8String(archive))));
        return;
    }

    const bool resume = FileSys::Nup::HasResumableJournal(archive);
    bool delete_sources = resume;
    FileSys::Nup::Metadata metadata;
    QString progress_title;
    QPixmap progress_icon;
    if (resume) {
        if (QMessageBox::question(this, tr("Resume Conversion"),
                                  tr("Resume the interrupted conversion?"),
                                  QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
            return;
    } else {
        u64 needed{};
        {
            std::error_code ec;
            for (std::filesystem::recursive_directory_iterator it(*root, ec), end; !ec && it != end;
                 it.increment(ec)) {
                if (it->is_regular_file(ec))
                    needed += it->file_size(ec);
            }
        }
        std::error_code space_error;
        const auto space = std::filesystem::space(archive.parent_path(), space_error);
        NupMetadataDialog dialog(*root, archive, needed, space_error ? 0 : space.available, this);
        if (dialog.exec() != QDialog::Accepted)
            return;
        delete_sources = dialog.DeleteSources();
        metadata = dialog.Metadata();
        progress_title = dialog.DisplayName();
        progress_icon = dialog.CurrentIcon();
    }

    nup_running = true;
    nup_source_path = game_path;
    game_list->SetNupConversionRunning(true);
    nup_cancel = std::make_shared<std::atomic_bool>(false);
    nup_progress =
        new NupProgressDialog(tr("Converting to NUP"), progress_title, progress_icon, this);
    connect(nup_progress, &NupProgressDialog::CancelRequested, this, [this, cancel = nup_cancel] {
        cancel->store(true);
        if (nup_progress)
            nup_progress->SetCancelling();
    });
    nup_progress->show();

    const auto cancel = nup_cancel;
    auto last_update = std::make_shared<std::chrono::steady_clock::time_point>();
    nup_watcher.setFuture(QtConcurrent::run([this, root = *root, archive, delete_sources, metadata,
                                             cancel, last_update] {
        std::string error;
        const auto on_progress = [this, last_update](const FileSys::Nup::PackProgress& progress) {
            const auto now = std::chrono::steady_clock::now();
            if (now - *last_update < std::chrono::milliseconds(200))
                return;
            *last_update = now;
            QMetaObject::invokeMethod(
                this,
                [this, progress] {
                    if (!nup_progress)
                        return;
                    nup_progress->SetProgress(progress);
                },
                Qt::QueuedConnection);
        };
        const auto result = FileSys::Nup::PackDump(
            root, archive, {.delete_sources = delete_sources, .metadata = metadata}, on_progress,
            cancel.get(), &error);
        QMetaObject::invokeMethod(
            this,
            [this, result, delete_sources, error] {
                nup_running = false;
                nup_source_path.clear();
                game_list->SetNupConversionRunning(false);
                if (nup_progress) {
                    nup_progress->Finish();
                    nup_progress->deleteLater();
                    nup_progress = nullptr;
                }
                nup_cancel.reset();
                switch (result) {
                case FileSys::Nup::PackResult::Success:
                    QMessageBox::information(
                        this, tr("Conversion Complete"),
                        delete_sources ? tr("The NUP was created and the loose folder was "
                                            "removed.")
                                       : tr("The NUP was created. You can delete the loose "
                                            "folder if you no longer need it."));
                    OnGameListRefresh();
                    break;
                case FileSys::Nup::PackResult::Cancelled:
                    if (delete_sources)
                        QMessageBox::information(this, tr("Conversion Cancelled"),
                                                 tr("The conversion can be resumed by choosing "
                                                    "Convert to NUP again."));
                    break;
                case FileSys::Nup::PackResult::InvalidSource:
                case FileSys::Nup::PackResult::IoError:
                    QMessageBox::critical(this, tr("Conversion Failed"),
                                          QString::fromStdString(error));
                    break;
                }
            },
            Qt::QueuedConnection);
        return result;
    }));
}

/// Test hook, EDEN_NX2_SCAN=<title id>|<game path>;...: reads those games' shaders once the window
/// is up, without a dialog; the log holds the results.
static void StartScanFromEnvironment() {
    const char* const value = std::getenv("EDEN_NX2_SCAN");
    if (value == nullptr || *value == '\0') {
        return;
    }
    std::thread([list = std::string{value}] {
        std::this_thread::sleep_for(std::chrono::seconds{8});
        std::stringstream stream{list};
        std::string item;
        while (std::getline(stream, item, ';')) {
            const auto bar = item.find('|');
            if (bar == std::string::npos) {
                continue;
            }
            const u64 title_id = std::strtoull(item.c_str(), nullptr, 16);
            const std::string path = item.substr(bar + 1);
            const auto result = VideoCommon::ShaderWarm::BuildWarmFiles(
                *QtCommon::system, std::filesystem::path{std::u8string{path.begin(), path.end()}},
                title_id, [](const VideoCommon::ShaderWarm::Progress&) {}, {});
            LOG_INFO(Frontend, "Scan of {:016x}: ok={} {}", title_id, result.ok, result.error);
        }
    }).detach();
}

/// Boots the game for its shaders only: they are compiled at the loading screen, then it closes.
void MainWindow::StartPrecompile(const QString& game_path, bool all) {
    namespace ShaderWarm = VideoCommon::ShaderWarm;
    auto& precompile = ShaderWarm::CurrentPrecompile();
    precompile.stop = false;
    precompile.done = 0;
    precompile.total = 0;
    precompile.weight_done = 0;
    precompile.weight_total = 0;
    precompile.mode = all ? ShaderWarm::PrecompileMode::All : ShaderWarm::PrecompileMode::Heavy;
    ShaderWarm::PrecompileGamePath() = game_path.toStdWString();
    BootGame(game_path, ApplicationAppletParameters(), StartGameType::Normal, false);
    if (!emulation_running) {
        precompile.mode = ShaderWarm::PrecompileMode::None;
    }
}

void MainWindow::PrepareAllGames() {
    if (prepare_all || emulation_running || QtCommon::emu_thread != nullptr || nup_running) {
        return;
    }
    prepare_all.emplace();
    for (const HomeView::Game& game : home_view->Games()) {
        if (const auto before = VideoCommon::ShaderWarm::ReadPrecompileSummary(game.program_id);
            before && before->all.done != 0) {
            ForgetOtherDriver(game.program_id);
        }
        // One without any is read again: it takes some seconds, and a new version may find them.
        const auto summary = VideoCommon::ShaderWarm::ReadPrecompileSummary(game.program_id);
        if (!summary || !ShadersPrepared(*summary)) {
            prepare_all->left.emplace_back(game.program_id, game.path);
        }
    }
    prepare_all->total = prepare_all->left.size();
    LOG_INFO(Frontend, "Shaders of all the games: {} to do", prepare_all->total);
    PrepareNextGame();
}

void MainWindow::PrepareNextGame() {
    namespace ShaderWarm = VideoCommon::ShaderWarm;
    if (!prepare_all) {
        return;
    }
    if (prepare_all->left.empty()) {
        const PrepareAll done = *std::exchange(prepare_all, std::nullopt);
        home_view->SetMessage({});
        home_view->Ask(HomeText("Prepare all the games", "Préparer tous les jeux"),
                       HomeText("Done: %1 prepared, %2 without shaders that can be read ahead. "
                                "These make theirs while you play.",
                                "Terminé : %1 préparés, %2 sans shaders lisibles à l'avance. "
                                "Ceux-là les fabriquent pendant que vous jouez.")
                           .arg(done.prepared)
                           .arg(done.without),
                       {QStringLiteral("OK")}, 0, [this](int) { home_view->EndAsking(); });
        return;
    }
    const auto [id, path] = prepare_all->left.front();
    prepare_all->left.erase(prepare_all->left.begin());
    const HomeView::Game* const game = home_view->Find(id);
    home_view->SetMessage(HomeText("Reading the shaders of %1… (%2 of %3)",
                                   "Lecture des shaders de %1… (%2 sur %3)")
                              .arg(game != nullptr ? game->title : path)
                              .arg(prepare_all->total - prepare_all->left.size())
                              .arg(prepare_all->total));
    std::thread([this, id, path] {
        const auto file = std::filesystem::path{path.toStdWString()};
        const auto result = ShaderWarm::BuildWarmFiles(
            *QtCommon::system, file, id, [](const ShaderWarm::Progress&) {}, {});
        if (result.ok) { // What is left to compile, for ReadPrecompileSummary
            if (const auto programs =
                    ShaderWarm::ReadGraphicsWarmFile(ShaderWarm::GraphicsWarmPath(id))) {
                ShaderWarm::SummarizePrecompile(id, *programs);
            }
        }
        QMetaObject::invokeMethod(
            this,
            [this, id, path, ok = result.ok] {
                if (!prepare_all) {
                    return;
                }
                const auto summary = ShaderWarm::ReadPrecompileSummary(id);
                const QString group = StartGroup(id), version = InstalledVersion(path, id);
                QSettings starts = FirstStarts();
                if (!ok || !summary || summary->all.sets == 0) {
                    if (ok) {
                        starts.setValue(group + QStringLiteral("no_shaders"),
                                        NoShadersMark(version));
                    }
                    LOG_INFO(Frontend, "Shaders of {:016x}: none to prepare", id);
                    ++prepare_all->without;
                    return PrepareNextGame();
                }
                LOG_INFO(Frontend, "Shaders of {:016x}: {} of {} done", id, summary->all.done,
                         summary->all.sets);
                if (ShadersPrepared(*summary)) {
                    NotePrepared(starts, group, version);
                    ++prepare_all->prepared;
                    return PrepareNextGame();
                }
                constexpr u64 Many = 20'000;
                if (summary->all.sets - summary->all.done > Many && !prepare_all->left.empty() &&
                    prepare_all->put_off.insert(id).second) {
                    prepare_all->left.emplace_back(id, path);
                    return PrepareNextGame();
                }
                starts.setValue(group + QStringLiteral("preparing"), version);
                starts.sync();
                home_view->SetMessage({});
                StartPrecompile(path, true);
                if (!emulation_running) {
                    PrepareNextGame();
                }
            },
            Qt::QueuedConnection);
    }).detach();
}

void MainWindow::OnPrecompileFinished() {
    if (!emulation_running || !QtCommon::emu_thread) {
        return;
    }
    const auto& precompile = VideoCommon::ShaderWarm::CurrentPrecompile();
    LOG_INFO(Frontend, "Pre-compilation ended: {} of {} sets", precompile.done.load(),
             precompile.total.load());
    if (!OnShutdownBegin()) {
        OnEmulationStopped();
    }
}

/// Opens the pre-compile dialog for the game and starts it, or brings a running one to the front.
/// Refused while a game runs or while this game is being converted.
void MainWindow::OnGameListPrepareShaderWarm(u64 program_id, const std::string& game_path) {
    if (shader_warm_dialog) {
        if (shader_warm_dialog->IsRunning()) {
            shader_warm_dialog->raise();
            shader_warm_dialog->activateWindow();
            return;
        }
        shader_warm_dialog->close();
    }
    if (QtCommon::emu_thread != nullptr) {
        QMessageBox::information(this, tr("Pre-compile Shaders"),
                                 tr("Close the running game first."));
        return;
    }
    if (nup_running && game_path == nup_source_path) {
        QMessageBox::information(this, tr("Pre-compile Shaders"),
                                 tr("This game is being converted. Try again when it is done."));
        return;
    }
    auto path = std::filesystem::path{std::u8string{game_path.begin(), game_path.end()}};
    // Loose dumps are listed by their exefs folder (FormatGameName); the loader opens its main.
    if (std::error_code ec; std::filesystem::is_directory(path, ec)) {
        path /= "main";
    }
    shader_warm_dialog = new ShaderWarmDialog(*QtCommon::system, path, program_id, this);
    shader_warm_dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(shader_warm_dialog, &ShaderWarmDialog::BuildFinished, this,
            [program_id, game = QString::fromStdString(game_path)](bool ok) {
                const auto summary = VideoCommon::ShaderWarm::ReadPrecompileSummary(program_id);
                if (!ok || !summary) {
                    return;
                }
                // See AskBeforeStart.
                const QString group = StartGroup(program_id);
                const QString version = InstalledVersion(game, program_id);
                QSettings starts = FirstStarts();
                starts.remove(group + QStringLiteral("never_prepare"));
                if (summary->all.sets == 0) {
                    starts.setValue(group + QStringLiteral("no_shaders"), NoShadersMark(version));
                } else if (ShadersPrepared(*summary)) {
                    NotePrepared(starts, group, version);
                } else {
                    starts.setValue(group + QStringLiteral("preparing"), version);
                }
            });
    connect(
        shader_warm_dialog, &ShaderWarmDialog::PrecompileRequested, this,
        [this, path](bool all) {
            StartPrecompile(QString::fromStdString(Common::FS::PathToUTF8String(path)), all);
        },
        Qt::QueuedConnection);
    shader_warm_dialog->show();
    shader_warm_dialog->Start();
}

/// Deletes the game's pre-compiled shaders after a confirmation.
void MainWindow::OnGameListDeleteShaderWarm(u64 program_id) {
    if (shader_warm_dialog && shader_warm_dialog->IsRunning() &&
        shader_warm_dialog->TitleId() == program_id) {
        QMessageBox::information(this, tr("Delete Pre-compiled Shaders"),
                                 tr("This game's shaders are being pre-compiled. Try again when "
                                    "it is done."));
        shader_warm_dialog->raise();
        shader_warm_dialog->activateWindow();
        return;
    }
    if (QMessageBox::question(this, tr("Delete Pre-compiled Shaders"),
                              tr("Delete the pre-compiled shaders of this game? The ones "
                                 "compiled while playing stay. You can pre-compile again at "
                                 "any time."),
                              QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes) {
        return;
    }
    std::string error;
    if (!DeleteShaderWarmFiles(program_id, error)) {
        QMessageBox::critical(
            this, tr("Delete Pre-compiled Shaders"),
            tr("The files could not be deleted: %1").arg(QString::fromStdString(error)));
    }
}

void MainWindow::OnGameListExtractNup(const std::string& game_path) {
    if (nup_running) {
        return;
    }
    const auto to_path = [](const std::string& utf8) {
        return std::filesystem::path{std::u8string{utf8.begin(), utf8.end()}};
    };
    const auto archive = to_path(game_path);
    const auto out_dir =
        QFileDialog::getSaveFileName(this, tr("Extract NUP"),
                                     QString::fromStdString(Common::FS::PathToUTF8String(
                                         FileSys::Nup::DefaultExtractPath(archive))));
    if (out_dir.isEmpty()) {
        return;
    }
    const auto out_path = to_path(out_dir.toStdString());
    if (std::filesystem::exists(out_path)) {
        QMessageBox::information(this, tr("Extract NUP"),
                                 tr("The target directory already exists:\n%1").arg(out_dir));
        return;
    }
    const auto probed = FileSys::Nup::ProbeNupMetadata(archive);
    const QString progress_title = QString::fromStdString(probed.title_name).trimmed().isEmpty()
                                       ? tr("Extracting NUP")
                                       : QString::fromStdString(probed.title_name);
    QPixmap progress_icon;
    if (!probed.icon.empty()) {
        progress_icon.loadFromData(probed.icon.data(), static_cast<uint>(probed.icon.size()));
    }

    nup_running = true;
    nup_source_path = game_path;
    game_list->SetNupConversionRunning(true);
    nup_cancel = std::make_shared<std::atomic_bool>(false);
    nup_progress = new NupProgressDialog(tr("Extracting NUP"), progress_title, progress_icon, this);
    connect(nup_progress, &NupProgressDialog::CancelRequested, this, [this, cancel = nup_cancel] {
        cancel->store(true);
        if (nup_progress) {
            nup_progress->SetCancelling();
        }
    });
    nup_progress->show();

    const auto cancel = nup_cancel;
    auto last_update = std::make_shared<std::chrono::steady_clock::time_point>();
    nup_watcher.setFuture(QtConcurrent::run([this, archive, out_path, cancel, last_update] {
        std::string error;
        const auto on_progress = [this, last_update](const FileSys::Nup::PackProgress& progress) {
            const auto now = std::chrono::steady_clock::now();
            if (now - *last_update < std::chrono::milliseconds(200)) {
                return;
            }
            *last_update = now;
            QMetaObject::invokeMethod(
                this,
                [this, progress] {
                    if (!nup_progress) {
                        return;
                    }
                    nup_progress->SetProgress(progress);
                },
                Qt::QueuedConnection);
        };
        const auto result =
            FileSys::Nup::ExtractNup(archive, out_path, on_progress, cancel.get(), &error);
        QMetaObject::invokeMethod(
            this,
            [this, result, error, out_path] {
                nup_running = false;
                nup_source_path.clear();
                game_list->SetNupConversionRunning(false);
                if (nup_progress) {
                    nup_progress->Finish();
                    nup_progress->deleteLater();
                    nup_progress = nullptr;
                }
                nup_cancel.reset();
                switch (result) {
                case FileSys::Nup::ExtractResult::Success:
                    QMessageBox::information(
                        this, tr("Extraction Complete"),
                        tr("The NUP was extracted. You can delete the NUP file if you no longer "
                           "need it."));
                    // Only a new loose dump can appear, so one rescan is enough. The full refresh
                    // also rescans external content and the firmware on the UI thread.
                    game_list->RefreshGameDirectory();
                    break;
                case FileSys::Nup::ExtractResult::Cancelled:
                    break;
                case FileSys::Nup::ExtractResult::InvalidSource:
                case FileSys::Nup::ExtractResult::IoError:
                    QMessageBox::critical(this, tr("Extraction Failed"),
                                          QString::fromStdString(error));
                    break;
                }
            },
            Qt::QueuedConnection);
        return FileSys::Nup::PackResult::Success;
    }));
}

void MainWindow::OnGameListExtractMusic(const std::string& game_path) {
    if (nup_running) {
        return;
    }
    FileSys::Music::SourceInfo info;
    if (!FileSys::Music::ScanMusic(game_path, info)) {
        QMessageBox::warning(this, tr("Audio Explorer"),
                             tr("No music could be found in this game. Only NUP archives and "
                                "loose folder dumps are supported."));
        return;
    }
    if (info.stream_count == 0) {
        QMessageBox::information(this, tr("Audio Explorer"),
                                 tr("No music streams were found in this game."));
        return;
    }

    MusicExtractDialog dialog(info, this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    FileSys::Music::Options options;
    options.out_dir = dialog.OutDir();
    options.layout = dialog.Layout();
    options.encoding = dialog.Encoding();
    options.kinds = dialog.Kinds();
    options.cover_override = dialog.CoverOverride();
    if (options.out_dir.empty()) {
        return;
    }

    const QString progress_title = QString::fromStdString(info.game_title).trimmed().isEmpty()
                                       ? tr("Extracting Music")
                                       : QString::fromStdString(info.game_title);
    nup_running = true;
    nup_source_path = game_path;
    game_list->SetNupConversionRunning(true);
    nup_cancel = std::make_shared<std::atomic_bool>(false);
    nup_progress = new NupProgressDialog(tr("Extracting Music"), progress_title, {}, this);
    connect(nup_progress, &NupProgressDialog::CancelRequested, this, [this, cancel = nup_cancel] {
        cancel->store(true);
        if (nup_progress) {
            nup_progress->SetCancelling();
        }
    });
    nup_progress->show();

    const auto cancel = nup_cancel;
    auto last_update = std::make_shared<std::chrono::steady_clock::time_point>();
    nup_watcher.setFuture(QtConcurrent::run([this, game_path, options, cancel, last_update] {
        std::string error;
        FileSys::Music::Summary summary;
        const auto on_progress = [this, last_update](const FileSys::Music::Progress& progress) {
            const auto now = std::chrono::steady_clock::now();
            if (now - *last_update < std::chrono::milliseconds(200)) {
                return;
            }
            *last_update = now;
            QMetaObject::invokeMethod(
                this,
                [this, progress] {
                    if (!nup_progress) {
                        return;
                    }
                    nup_progress->SetProgress(
                        FileSys::Nup::PackProgress{progress.bytes_done, progress.bytes_total,
                                                   progress.files_done, progress.files_total});
                },
                Qt::QueuedConnection);
        };
        const auto result = FileSys::Music::ExtractMusic(game_path, options, on_progress,
                                                         cancel.get(), &summary, &error);
        QMetaObject::invokeMethod(
            this,
            [this, result, summary, error, out_dir = options.out_dir] {
                nup_running = false;
                nup_source_path.clear();
                game_list->SetNupConversionRunning(false);
                if (nup_progress) {
                    nup_progress->Finish();
                    nup_progress->deleteLater();
                    nup_progress = nullptr;
                }
                nup_cancel.reset();
                switch (result) {
                case FileSys::Music::Result::Success: {
                    QString text =
                        tr("%1 track(s) extracted to:\n%2")
                            .arg(summary.files_ok)
                            .arg(QString::fromStdString(Common::FS::PathToUTF8String(out_dir)));
                    if (summary.duplicates > 0) {
                        text += tr("\n%1 duplicate track(s) were flagged in manifest.csv.")
                                    .arg(summary.duplicates);
                    }
                    if (summary.files_failed > 0) {
                        text += tr("\n%1 stream(s) could not be decoded - see manifest.csv.")
                                    .arg(summary.files_failed);
                    }
                    QMessageBox::information(this, tr("Extraction Complete"), text);
                    break;
                }
                case FileSys::Music::Result::Cancelled:
                    break;
                case FileSys::Music::Result::InvalidSource:
                case FileSys::Music::Result::NoMusic:
                case FileSys::Music::Result::IoError:
                    QMessageBox::critical(this, tr("Extraction Failed"),
                                          QString::fromStdString(error));
                    break;
                }
            },
            Qt::QueuedConnection);
        return FileSys::Nup::PackResult::Success;
    }));
}

void MainWindow::OnGameListEditNupMetadata(const std::string& game_path) {
    if (nup_running) {
        return;
    }
    const auto to_path = [](const std::string& utf8) {
        return std::filesystem::path{std::u8string{utf8.begin(), utf8.end()}};
    };
    const auto archive = to_path(game_path);
    NupEditDialog dialog(archive, this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    const auto edit = dialog.Edit();
    if (!edit.title_name && !edit.icon && !edit.display_version && !edit.publisher &&
        !edit.localized_titles) {
        return;
    }
    const QString progress_title = dialog.DisplayName();
    const QPixmap progress_icon = dialog.CurrentIcon();

    nup_running = true;
    nup_source_path = game_path;
    game_list->SetNupConversionRunning(true);
    nup_cancel = std::make_shared<std::atomic_bool>(false);
    nup_progress =
        new NupProgressDialog(tr("Editing NUP Metadata"), progress_title, progress_icon, this);
    connect(nup_progress, &NupProgressDialog::CancelRequested, this, [this, cancel = nup_cancel] {
        cancel->store(true);
        if (nup_progress) {
            nup_progress->SetCancelling();
        }
    });
    nup_progress->show();

    const auto cancel = nup_cancel;
    auto last_update = std::make_shared<std::chrono::steady_clock::time_point>();
    nup_watcher.setFuture(QtConcurrent::run([this, archive, edit, cancel, last_update] {
        std::string error;
        const auto on_progress = [this, last_update](const FileSys::Nup::PackProgress& progress) {
            const auto now = std::chrono::steady_clock::now();
            if (now - *last_update < std::chrono::milliseconds(200)) {
                return;
            }
            *last_update = now;
            QMetaObject::invokeMethod(
                this,
                [this, progress] {
                    if (!nup_progress) {
                        return;
                    }
                    nup_progress->SetProgress(progress);
                },
                Qt::QueuedConnection);
        };
        const auto result =
            FileSys::Nup::EditNupMetadata(archive, edit, &error, cancel.get(), on_progress);
        QMetaObject::invokeMethod(
            this,
            [this, result, error] {
                nup_running = false;
                nup_source_path.clear();
                game_list->SetNupConversionRunning(false);
                if (nup_progress) {
                    nup_progress->Finish();
                    nup_progress->deleteLater();
                    nup_progress = nullptr;
                }
                nup_cancel.reset();
                switch (result) {
                case FileSys::Nup::EditResult::Success:
                    QMessageBox::information(this, tr("Edit Complete"),
                                             tr("The NUP metadata was updated."));
                    // The cached name and icon are keyed by title, so they must go; the rest is
                    // one rescan instead of the full refresh.
                    QtCommon::Game::ResetMetadata(false);
                    game_list->RefreshGameDirectory();
                    break;
                case FileSys::Nup::EditResult::NoChange:
                case FileSys::Nup::EditResult::Cancelled:
                    break;
                case FileSys::Nup::EditResult::InvalidSource:
                case FileSys::Nup::EditResult::IoError:
                    QMessageBox::critical(this, tr("Edit Failed"), QString::fromStdString(error));
                    break;
                }
            },
            Qt::QueuedConnection);
        return FileSys::Nup::PackResult::Success;
    }));
}

void MainWindow::LaunchFirmwareApplet(u64 raw_program_id,
                                      std::optional<Service::NFP::CabinetMode> cabinet_mode) {
    auto const program_id = Service::AM::AppletProgramId(raw_program_id);
    auto result = FirmwareManager::VerifyFirmware(*QtCommon::system.get());
    using namespace QtCommon::StringLookup;
    switch (result) {
    case FirmwareManager::ErrorFirmwareMissing:
        QMessageBox::warning(this, tr("No firmware available"),
                             Lookup(FwCheckErrorFirmwareMissing));
        return;
    case FirmwareManager::ErrorFirmwareCorrupted:
        QMessageBox::warning(this, tr("Firmware Corrupted"), Lookup(FwCheckErrorFirmwareCorrupted));
        return;
    default:
        break;
    }
    auto bis_system = QtCommon::system->GetFileSystemController().GetSystemNANDContents();
    if (auto applet_nca =
            bis_system->GetEntry(u64(program_id), FileSys::ContentRecordType::Program);
        applet_nca) {
        if (auto const applet_id =
                [program_id] {
                    using namespace Service::AM;
                    switch (program_id) {
                    case AppletProgramId::OverlayDisplay:
                        return AppletId::OverlayDisplay;
                    case AppletProgramId::QLaunch:
                        return AppletId::QLaunch;
                    case AppletProgramId::Starter:
                        return AppletId::Starter;
                    case AppletProgramId::Auth:
                        return AppletId::Auth;
                    case AppletProgramId::Cabinet:
                        return AppletId::Cabinet;
                    case AppletProgramId::Controller:
                        return AppletId::Controller;
                    case AppletProgramId::DataErase:
                        return AppletId::DataErase;
                    case AppletProgramId::Error:
                        return AppletId::Error;
                    case AppletProgramId::NetConnect:
                        return AppletId::NetConnect;
                    case AppletProgramId::ProfileSelect:
                        return AppletId::ProfileSelect;
                    case AppletProgramId::SoftwareKeyboard:
                        return AppletId::SoftwareKeyboard;
                    case AppletProgramId::MiiEdit:
                        return AppletId::MiiEdit;
                    case AppletProgramId::Web:
                        return AppletId::Web;
                    case AppletProgramId::Shop:
                        return AppletId::Shop;
                    case AppletProgramId::PhotoViewer:
                        return AppletId::PhotoViewer;
                    case AppletProgramId::Settings:
                        return AppletId::Settings;
                    case AppletProgramId::OfflineWeb:
                        return AppletId::OfflineWeb;
                    case AppletProgramId::LoginShare:
                        return AppletId::LoginShare;
                    case AppletProgramId::WebAuth:
                        return AppletId::WebAuth;
                    case AppletProgramId::MyPage:
                        return AppletId::MyPage;
                    default:
                        return AppletId::None;
                    }
                }();
            applet_id != Service::AM::AppletId::None) {
            QtCommon::system->GetFrontendAppletHolder().SetCurrentAppletId(applet_id);
            if (cabinet_mode)
                QtCommon::system->GetFrontendAppletHolder().SetCabinetMode(*cabinet_mode);
            // ?
            auto const filename = QString::fromStdString((applet_nca->GetFullPath()));
            UISettings::values.roms_path = QFileInfo(filename).path().toStdString();
            BootGame(filename, LibraryAppletParameters(u64(program_id), applet_id));
        } else {
            QMessageBox::warning(this, tr("Unknown applet"),
                                 tr("Applet doesn't map to a known value."));
        }
    } else {
        QMessageBox::warning(this, tr("Record not found"),
                             tr("Applet not found. Please reinstall firmware."));
    }
}

void MainWindow::OnCreateHomeMenuDesktopShortcut() {
    QtCommon::Game::CreateHomeMenuShortcut(QtCommon::Game::ShortcutTarget::Desktop);
}

void MainWindow::OnCreateHomeMenuApplicationMenuShortcut() {
    QtCommon::Game::CreateHomeMenuShortcut(QtCommon::Game::ShortcutTarget::Applications);
}

QString MainWindow::ScreenshotFolder(const QString& title, u64 title_id) {
    QString name;
    for (const QChar c : title) {
        const bool refused = c < QLatin1Char{' '} || QStringLiteral("<>:\"/\\|?*").contains(c);
        name += refused ? QLatin1Char{' '} : c;
    }
    name = name.simplified();
    while (name.endsWith(QLatin1Char{'.'})) {
        name.chop(1);
    }
    if (name.isEmpty()) {
        name = QStringLiteral("%1").arg(title_id, 16, 16, QLatin1Char{'0'});
    }
    return QStringLiteral("%1/%2").arg(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::ScreenshotsDir)),
        name);
}

void MainWindow::OnScreenshotSaved(const QString& path) {
    game_bar->ShowScreenshot(!path.isEmpty());
    if (path.isEmpty()) {
        return;
    }
    HomeSounds::Play(HomeSounds::Sound::Accept);
    if (!std::exchange(show_screenshot, false) || ui->action_Fullscreen->isChecked()) {
        return; // Taken with the keyboard or the controller: the game keeps the screen
    }
#ifdef _WIN32
    // The folder, with the new picture chosen: the window already open there if there is one.
    const std::wstring file = QDir::toNativeSeparators(path).toStdWString();
    if (PIDLIST_ABSOLUTE item = ILCreateFromPathW(file.c_str())) {
        const HRESULT result = SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
        ILFree(item);
        if (SUCCEEDED(result)) {
            return;
        }
    }
#endif
    QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo{path}.absolutePath()));
}

void MainWindow::OnCaptureScreenshot() {
    if (QtCommon::emu_thread == nullptr || !QtCommon::emu_thread->IsRunning())
        return;

    const u64 title_id = QtCommon::system->GetApplicationProcessProgramID();
    // A folder for each game
    const auto screenshot_path = ScreenshotFolder(running_title, title_id);
    const auto date =
        QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd_hh-mm-ss-zzz"));
    QString filename = QStringLiteral("%1/%2_%3.png")
                           .arg(screenshot_path)
                           .arg(title_id, 16, 16, QLatin1Char{'0'})
                           .arg(date);

    if (!QDir{}.mkpath(screenshot_path)) {
        game_bar->ShowScreenshot(false);
        return;
    }

#ifdef _WIN32
    if (UISettings::values.enable_screenshot_save_as) {
        OnPauseGame();
        filename = QFileDialog::getSaveFileName(this, tr("Capture Screenshot"), filename,
                                                tr("PNG Image (*.png)"));
        OnStartGame();
        if (filename.isEmpty()) {
            return;
        }
    }
#endif
    render_window->CaptureScreenshot(filename);
}

#ifdef ENABLE_UPDATE_CHECKER
// A daily build is rebuilt under the same tag, so skipping one names its commit too.
static std::string SkippedUpdateKey(const Common::Net::Release& release) {
    if (release.commit.empty() || !UpdateChecker::ParseDailyTag(release.tag)) {
        return release.tag;
    }
    return release.tag + "@" + release.commit;
}

void MainWindow::CheckForUpdates(bool manual) {
    if (update_check_running) {
        // Report the check that is already in flight instead of starting another one
        update_check_manual |= manual;
        return;
    }

    update_check_channel =
        UpdateChecker::ChannelOfSetting(UISettings::values.update_channel.GetValue());
    update_check_running = true;
    update_check_manual = manual;
    update_future = QtConcurrent::run(
        [channel = update_check_channel, platform = UpdateChecker::DownloadPlatform(
                                             UISettings::values.update_variant.GetValue())]() {
            return UpdateChecker::Check(channel, platform);
        });
    update_watcher.setFuture(update_future);
}

void MainWindow::OnVersionManager() {
    VersionManagerDialog dialog(this);
    dialog.exec();
}

void MainWindow::OnCheckForUpdates() {
    if (tester_monitor) {
        tester_monitor->CheckNow();
        return;
    }
    if (!UpdateChecker::BuildChannel()) {
        QMessageBox::information(
            this, tr("Check for Updates"),
            tr("This build is not a tagged release or a daily build, so it does not check "
               "for updates."));
        return;
    }
    CheckForUpdates(true);
}

void MainWindow::OnEmulatorUpdateAvailable() {
    const bool manual = std::exchange(update_check_manual, false);
    update_check_running = false;

    const auto result = update_future.result();
    const auto channel = update_check_channel;
    const auto title = tr("Check for Updates");

    if (result.failure != UpdateChecker::Failure::None) {
        LOG_WARNING(Frontend, "Update check failed: {} (HTTP status {})",
                    static_cast<int>(result.failure), result.status);
        if (!manual) {
            return;
        }
        switch (result.failure) {
        case UpdateChecker::Failure::RateLimited:
            QMessageBox::warning(this, title,
                                 tr("GitHub is limiting requests from your network right now. "
                                    "Please try again later."));
            break;
        case UpdateChecker::Failure::Http:
            QMessageBox::warning(this, title,
                                 tr("GitHub answered with HTTP error %1. Please try again later.")
                                     .arg(result.status));
            break;
        case UpdateChecker::Failure::NotReleaseBuild:
            QMessageBox::information(
                this, title,
                tr("This build is not a tagged release or a daily build, so it does not check "
                   "for updates."));
            break;
        default:
            QMessageBox::warning(
                this, title,
                tr("Could not reach GitHub. Check your internet connection and try again."));
            break;
        }
        return;
    }

    if (!result.update) {
        if (manual) {
            QMessageBox::information(
                this, title,
                tr("You are running the newest version on the %1 channel (%2).")
                    .arg(UpdateDialog::ChannelName(channel),
                         QString::fromStdString(Common::BuildDisplayName())));
        }
        return;
    }

    const auto& release = *result.update;
    if (!manual) {
        if (UISettings::values.skipped_update.GetValue() == SkippedUpdateKey(release)) {
            return;
        }
        // Daily builds and tagged releases cannot be ordered, so a switch is as likely a downgrade
        // and is not offered at every startup.
        if (UpdateChecker::IsChannelSwitch(UpdateChecker::BuildTag(), release.tag)) {
            return;
        }
    }

    UpdateDialog dialog(release, channel, this);
    if (dialog.exec() == UpdateDialog::SkipVersion) {
        UISettings::values.skipped_update.SetValue(SkippedUpdateKey(release));
        config->SaveAllValues();
    }
}
#endif

void MainWindow::OnApplicationChanged(u64 program_id) {
    if (!emulation_running || program_id == 0)
        return;

    std::string title_name;
    std::string title_version;

    const FileSys::PatchManager pm(program_id, QtCommon::system->GetFileSystemController(),
                                   QtCommon::system->GetContentProvider());
    if (const auto metadata = pm.GetControlMetadata(); metadata.first != nullptr) {
        title_version = metadata.first->GetVersionString();
        title_name = metadata.first->GetApplicationName();
    }
    if (title_name.empty()) {
        title_name = fmt::format("{:016X}", program_id);
    }

    if (const auto* process = QtCommon::system->Kernel().ApplicationProcess(); process != nullptr) {
        const auto instruction_set_suffix = process->Is64Bit() ? tr("(64-bit)") : tr("(32-bit)");
        title_name =
            tr("%1 %2", "%1 is the title name. %2 indicates if the title is 64-bit or 32-bit")
                .arg(QString::fromStdString(title_name), instruction_set_suffix)
                .toStdString();
    }

    LOG_INFO(Frontend, "Now running: {:016X} | {} | {}", program_id, title_name, title_version);

    UpdateWindowTitle(title_name, title_version,
                      QtCommon::system->GPU().Renderer().GetDeviceVendor());

    // Switch to record playtime for the running program
    if (play_time_manager)
        play_time_manager->SetProgramId(program_id);
}

void MainWindow::UpdateWindowTitle(std::string_view title_name, std::string_view title_version,
                                   std::string_view gpu_vendor) {
    if (share != nullptr) {
        const QString title =
            QString::fromUtf8(title_name.data(), static_cast<qsizetype>(title_name.size()));
        share->SetTitle(title);
        hub->SetGame({title, title.isEmpty()
                                 ? 0
                                 : QtCommon::system->GetApplicationProcessProgramID()});
    }
    static const std::string build_id = std::string{Common::g_build_id};
    static const std::string yuzu_title = fmt::format("{} {}", ForkName, ForkVersion);

    const auto override_title =
        fmt::format(fmt::runtime(std::string(Common::g_title_bar_format_idle)), build_id);
    const auto window_title = override_title.empty() ? yuzu_title : override_title;

    if (title_name.empty()) {
        setWindowTitle(QString::fromStdString(window_title));
    } else {
        const auto run_title = [window_title, title_name, title_version, gpu_vendor]() {
            if (title_version.empty()) {
                return fmt::format("{} | {} | {}", window_title, title_name, gpu_vendor);
            }
            return fmt::format("{} | {} | {} | {}", window_title, title_name, title_version,
                               gpu_vendor);
        }();
        setWindowTitle(QString::fromStdString(run_title));
    }
}

std::string MainWindow::CreateTASFramesString(
    std::array<size_t, InputCommon::TasInput::PLAYER_NUMBER> frames) const {
    std::string string = "";
    size_t maxPlayerIndex = 0;
    for (size_t i = 0; i < frames.size(); i++) {
        if (frames[i] != 0) {
            if (maxPlayerIndex != 0)
                string += ", ";
            while (maxPlayerIndex++ != i)
                string += "0, ";
            string += std::to_string(frames[i]);
        }
    }
    return string;
}

QString MainWindow::GetTasStateDescription() const {
    auto [tas_status, current_tas_frame, total_tas_frames] = input_subsystem->GetTas()->GetStatus();
    std::string tas_frames_string = CreateTASFramesString(total_tas_frames);
    switch (tas_status) {
    case InputCommon::TasInput::TasState::Running:
        return tr("TAS state: Running %1/%2")
            .arg(current_tas_frame)
            .arg(QString::fromStdString(tas_frames_string));
    case InputCommon::TasInput::TasState::Recording:
        return tr("TAS state: Recording %1").arg(total_tas_frames[0]);
    case InputCommon::TasInput::TasState::Stopped:
        return tr("TAS state: Idle %1/%2")
            .arg(current_tas_frame)
            .arg(QString::fromStdString(tas_frames_string));
    default:
        return tr("TAS State: Invalid");
    }
}

void MainWindow::OnTasStateChanged() {
    bool is_running = false;
    bool is_recording = false;
    if (emulation_running) {
        const InputCommon::TasInput::TasState tas_status =
            std::get<0>(input_subsystem->GetTas()->GetStatus());
        is_running = tas_status == InputCommon::TasInput::TasState::Running;
        is_recording = tas_status == InputCommon::TasInput::TasState::Recording;
    }

    ui->action_TAS_Start->setText(is_running ? tr("&Stop Running") : tr("&Start"));
    ui->action_TAS_Record->setText(is_recording ? tr("Stop R&ecording") : tr("R&ecord"));

    ui->action_TAS_Start->setEnabled(emulation_running);
    ui->action_TAS_Record->setEnabled(emulation_running);
    ui->action_TAS_Reset->setEnabled(emulation_running);
}

void MainWindow::UpdateStatusBar() {
    if (QtCommon::emu_thread == nullptr || !QtCommon::system->IsPoweredOn()) {
        status_bar_update_timer.stop();
        return;
    }

    if (Settings::values.tas_enable)
        tas_label->setText(GetTasStateDescription());
    else
        tas_label->clear();

    {
        // The upscaler starts with the game's first frames: show it as soon as it runs.
        static unsigned shown_generation = ~0U;
        if (const unsigned generation = Common::UpscalerStatus::GetGeneration();
            generation != shown_generation) {
            shown_generation = generation;
            UpdateAAText();
        }
    }

    auto results = QtCommon::system->GetAndResetPerfStats();
    auto& shader_notify = QtCommon::system->GPU().ShaderNotify();
    const int shaders_building = shader_notify.ShadersBuilding();

    emit statsUpdated(results, shader_notify);

    if (shaders_building > 0) {
        shader_building_label->setText(tr("Building: %n shader(s)", "", shaders_building));
        shader_building_label->setVisible(true);
    } else {
        shader_building_label->setVisible(false);
    }
    UpdateShaderStatusOverlay();

    const auto res_info = Settings::values.resolution_info;
    const auto res_scale = res_info.up_factor;
    res_scale_label->setText(
        tr("Scale: %1x", "%1 is the resolution scaling factor").arg(res_scale));

    if (Settings::values.use_speed_limit.GetValue()) {
        emu_speed_label->setText(tr("Speed: %1% / %2%")
                                     .arg(results.emulation_speed * 100.0, 0, 'f', 0)
                                     .arg(Settings::SpeedLimit()));
    } else {
        emu_speed_label->setText(tr("Speed: %1%").arg(results.emulation_speed * 100.0, 0, 'f', 0));
    }

    QString fpsText = tr("Game: %1 FPS").arg(std::round(results.average_game_fps), 0, 'f', 0);
    if (!m_fpsSuffix.isEmpty())
        fpsText = fpsText % QStringLiteral(" (%1)").arg(m_fpsSuffix);

    game_fps_label->setText(fpsText);
    UpdateSessionTimer();
    LookAfterGame(results, shaders_building);

    emu_frametime_label->setText(tr("Frame: %1 ms").arg(results.frametime * 1000.0, 0, 'f', 2));

    game_bar->ShowFigures(
        static_cast<int>(std::round(results.average_game_fps)), results.frametime * 1000.0,
        UISettings::values.show_session_timer.GetValue() && session_timer.isValid()
            ? QTime{0, 0}.addMSecs(static_cast<int>(session_timer.elapsed())).toString(
                  QStringLiteral("H:mm:ss"))
            : QString{},
        shaders_building);
    res_scale_label->setVisible(true);
    emu_speed_label->setVisible(!Settings::values.use_multi_core.GetValue());
    game_fps_label->setVisible(true);
    emu_frametime_label->setVisible(true);
    firmware_label->setVisible(false);
}

void MainWindow::UpdateSessionTimer() {
    if (!session_timer_label) {
        return;
    }

    if (!session_timer.isValid() || !UISettings::values.show_session_timer.GetValue()) {
        session_timer_label->hide();
        return;
    }

    const auto seconds = session_timer.elapsed() / 1000;
    const auto time = QStringLiteral("%1:%2:%3")
                          .arg(seconds / 3600, 2, 10, QLatin1Char('0'))
                          .arg((seconds / 60) % 60, 2, 10, QLatin1Char('0'))
                          .arg(seconds % 60, 2, 10, QLatin1Char('0'));
    session_timer_label->setText(tr("Run: %1").arg(time));
    session_timer_label->show();
}

void MainWindow::UpdateGPUAccuracyButton() {
    const auto gpu_accuracy = Settings::values.gpu_accuracy.GetValue();
    const auto gpu_accuracy_text =
        ConfigurationShared::gpu_accuracy_texts_map.find(gpu_accuracy)->second;
    gpu_accuracy_button->setText(gpu_accuracy_text.toUpper());
    gpu_accuracy_button->setChecked(gpu_accuracy != Settings::GpuAccuracy::Low);
}

void MainWindow::UpdateGraphicsPathButton() {
    const auto path = Settings::values.graphics_path.GetValue();
    graphics_path_button->setText(
        ConfigurationShared::graphics_path_texts_map.find(path)->second.toUpper());
    graphics_path_button->setChecked(path == Settings::GraphicsPath::Hle);
}

void MainWindow::UpdateDockedButton() {
    SCOPE_EXIT {
        UpdateGameBar();
    };
    const auto console_mode = Settings::values.use_docked_mode.GetValue();
    dock_status_button->setChecked(Settings::IsDockedMode());
    dock_status_button->setText(
        ConfigurationShared::use_docked_mode_texts_map.find(console_mode)->second.toUpper());
}

void MainWindow::UpdateAPIText() {
    const auto api = Settings::values.renderer_backend.GetValue();
    const auto renderer_status_text =
        ConfigurationShared::renderer_backend_texts_map.find(api)->second;
    renderer_status_button->setText(renderer_status_text.toUpper());

    static unsigned upscaler_generation = ~0U;
    if (const unsigned generation = Common::UpscalerStatus::GetGeneration();
        generation != upscaler_generation) {
        upscaler_generation = generation;
        UpdateAAText();
    }
}

void MainWindow::UpdateFilterText() {
    const auto filter = Settings::values.scaling_filter.GetValue();
    const auto filter_text = ConfigurationShared::scaling_filter_texts_map.find(filter)->second;
    filter_status_button->setText(filter_text.toUpper());
}

void MainWindow::UpdateAAText() {
    SCOPE_EXIT {
        UpdateGameBar();
    };
    // The game's DLSS replacement (FSR 4.1, FSR 3.1, TAA) is its anti-aliasing and upscaling;
    // a left click turns it off and on, a right click picks the emulator's own filter.
    const std::string upscaler = Common::UpscalerStatus::Get();
    if (Common::UpscalerStatus::UserOff()) {
        {
            const auto aa_mode = Settings::values.anti_aliasing.GetValue();
            const QString aa =
                aa_mode == Settings::AntiAliasing::None
                    ? QString{}
                    : QStringLiteral(" + ") +
                          ConfigurationShared::anti_aliasing_texts_map.find(aa_mode)->second.toUpper();
            aa_status_button->setText(QStringLiteral("FSR OFF") + aa);
        }
        aa_status_button->setChecked(false);
        aa_status_button->setToolTip(tr("FSR is off: the game's own anti-aliasing runs. Click to "
                                        "turn FSR back on."));
        return;
    }
    if (!upscaler.empty()) {
        QString text = QString::fromStdString(upscaler).toUpper();
        const unsigned in_h = Common::UpscalerStatus::InHeight();
        const unsigned out_h = Common::UpscalerStatus::OutHeight();
        if (in_h != 0 && out_h != 0) {
            text += in_h == out_h ? QStringLiteral(" %1P").arg(out_h)
                                  : QStringLiteral(" %1P→%2P").arg(in_h).arg(out_h);
        }
        aa_status_button->setText(text);
        aa_status_button->setChecked(true);
        aa_status_button->setToolTip(tr("Replaces the game's DLSS. Click to turn it off; right "
                                        "click for the emulator's anti-aliasing filters."));
        return;
    }
    aa_status_button->setToolTip({});
    const auto aa_mode = Settings::values.anti_aliasing.GetValue();
    const auto aa_text = ConfigurationShared::anti_aliasing_texts_map.find(aa_mode)->second;
    aa_status_button->setText(aa_mode == Settings::AntiAliasing::None
                                  ? QStringLiteral(QT_TRANSLATE_NOOP("MainWindow", "NO AA"))
                                  : aa_text.toUpper());
}

#ifdef HAS_RESHADE
void MainWindow::UpdatePostShaderText() {
    const bool enabled = Settings::values.post_shader_enabled.GetValue();
    post_shader_status_button->setChecked(enabled);

    if (!enabled) {
        post_shader_status_button->setText(tr("NO FX"));
        return;
    }

    const std::string preset = VideoCore::GetActiveFxPreset();
    if (preset.empty()) {
        post_shader_status_button->setText(tr("FX"));
        return;
    }

    post_shader_status_button->setText(QString::fromStdString(preset).toUpper());
}
#endif

void MainWindow::UpdateVolumeUI() {
    SCOPE_EXIT {
        UpdateGameBar();
    };
    const auto volume_value = static_cast<int>(Settings::values.volume.GetValue());
    volume_slider->setValue(volume_value);
    if (Settings::values.audio_muted) {
        volume_button->setChecked(false);
        volume_button->setText(tr("VOLUME: MUTE"));
    } else {
        volume_button->setChecked(true);
        volume_button->setText(tr("VOLUME: %1%", "Volume percentage (e.g. 50%)").arg(volume_value));
    }
}

void MainWindow::UpdateStatusButtons() {
    renderer_status_button->setChecked(Settings::values.renderer_backend.GetValue() ==
                                       Settings::RendererBackend::Vulkan);
    UpdateAPIText();
    UpdateGPUAccuracyButton();
    UpdateGraphicsPathButton();
    UpdateDockedButton();
    UpdateFilterText();
    UpdateAAText();
    UpdateVolumeUI();
}

// TODO(crueter): Use this for game list stuff
void MainWindow::UpdateUISettings() {
    if (!ui->action_Fullscreen->isChecked()) {
        UISettings::values.geometry = saveGeometry();
        UISettings::values.renderwindow_geometry = render_window->saveGeometry();
    }
    UISettings::values.state = saveState();
    UISettings::values.single_window_mode = ui->action_Single_Window_Mode->isChecked();
    UISettings::values.fullscreen = ui->action_Fullscreen->isChecked();
    UISettings::values.show_filter_bar = ui->action_Show_Filter_Bar->isChecked();
    UISettings::values.show_status_bar = ui->action_Show_Status_Bar->isChecked();
    UISettings::values.show_perf_overlay = ui->action_Show_Performance_Overlay->isChecked();
    UISettings::values.show_shader_status_overlay =
        ui->action_Show_Shader_Status_Overlay->isChecked();

    UISettings::values.first_start = false;

    Settings::values.enable_overlay = ui->action_Enable_Overlay_Applet->isChecked();
}

void MainWindow::UpdateInputDrivers() {
    if (!input_subsystem)
        return;
    input_subsystem->PumpEvents();
}

void MainWindow::HideMouseCursor() {
    if (QtCommon::emu_thread == nullptr && UISettings::values.hide_mouse) {
        mouse_hide_timer.stop();
        ShowMouseCursor();
        return;
    }
    render_window->setCursor(QCursor(Qt::BlankCursor));
}

void MainWindow::ShowMouseCursor() {
    render_window->unsetCursor();
    if (QtCommon::emu_thread != nullptr && UISettings::values.hide_mouse)
        mouse_hide_timer.start();
}

void MainWindow::OnMouseActivity() {
    if (!Settings::values.mouse_panning) {
        ShowMouseCursor();
    }
}

void MainWindow::OnCheckFirmwareDecryption(bool prompt) {
    if (!ContentManager::AreKeysPresent() && !prompt) {
        // At startup only log it: loose ExeFS/RomFS dumps (all Switch 2 games so far) need no
        // keys, and a modal question blocked every unattended launch. Tools > Install Decryption
        // Keys still installs them.
        LOG_WARNING(Frontend, "Decryption keys are missing: NCA, NSP and XCI games need them");
    } else if (!ContentManager::AreKeysPresent()) {
        const auto res = QtCommon::Frontend::Warning(
            tr("Derivation Components Missing"),
            tr("Decryption keys are missing. Install them now?"),
            QtCommon::Frontend::StandardButton::Yes | QtCommon::Frontend::StandardButton::No);

        if (res == QtCommon::Frontend::StandardButton::Yes)
            OnInstallDecryptionKeys();
    }

    SetFirmwareVersion();
    UpdateMenuState();
}

#ifdef __unix__
void MainWindow::OnCheckGraphicsBackend() {
    const QString platformName = QGuiApplication::platformName();
    const QByteArray qtPlatform = qgetenv("QT_QPA_PLATFORM");

    if (platformName == QStringLiteral("xcb") || qtPlatform == "xcb")
        return;

    const bool isWayland =
        platformName.startsWith(QStringLiteral("wayland"), Qt::CaseInsensitive) ||
        qtPlatform.startsWith("wayland");
    if (!isWayland)
        return;

    const bool currently_hidden = UISettings::values.gui_hide_backend_warning.GetValue();
    if (currently_hidden)
        return;

    QMessageBox msgbox(this);
    msgbox.setWindowTitle(tr("Wayland Detected!"));
    msgbox.setText(
        tr("Wayland is known to have significant performance issues and mysterious bugs.\n"
           "It's recommended to use X11 instead.\n\n"
           "Would you like to force it for future launches?"));
    msgbox.setIcon(QMessageBox::Warning);

    QPushButton* okButton = msgbox.addButton(tr("Use X11"), QMessageBox::AcceptRole);
    msgbox.addButton(tr("Continue with Wayland"), QMessageBox::RejectRole);
    msgbox.setDefaultButton(okButton);

    QCheckBox* cb = new QCheckBox(tr("Don't show again"), &msgbox);
    cb->setChecked(currently_hidden);
    msgbox.setCheckBox(cb);

    msgbox.exec();

    const bool hide = cb->isChecked();
    if (hide != currently_hidden) {
        UISettings::values.gui_hide_backend_warning.SetValue(hide);
    }

    if (msgbox.clickedButton() == okButton) {
        UISettings::values.gui_force_x11.SetValue(true);
        GraphicsBackend::SetForceX11(true);
        QMessageBox::information(this, tr("Restart Required"),
                                 tr("Restart Eglantine to apply the X11 backend."));
    }
}
#endif

bool MainWindow::CheckFirmwarePresence() {
    return FirmwareManager::CheckFirmwarePresence(*QtCommon::system.get());
}

void MainWindow::SetFirmwareVersion() {
    const auto pair = FirmwareManager::GetFirmwareVersion(*QtCommon::system.get());
    const auto firmware_data = pair.first;
    const auto result = pair.second;

    if (result.IsError() || !CheckFirmwarePresence()) {
        LOG_INFO(Frontend, "Installed firmware: No firmware available");
        ui->menu_Applets->setEnabled(false);
        ui->menu_Create_Shortcuts->setEnabled(false);
        firmware_label->setVisible(false);
        home_view->SetFirmware({});
        return;
    }

    firmware_label->setVisible(true);
    ui->menu_Applets->setEnabled(true);
    ui->menu_Create_Shortcuts->setEnabled(true);

    const std::string display_version(firmware_data.display_version.data());
    const std::string display_title(firmware_data.display_title.data());

    // The firmware of a console updated since its keys were taken can't be read: its files are
    // there, but the games get stand-ins, and the version above is only that of the stand-in.
    const auto* const contents = QtCommon::system->GetFileSystemController().GetSystemNANDContents();
    const auto version_file =
        contents != nullptr
            ? contents->GetEntry(0x0100000000000809ULL, FileSys::ContentRecordType::Data)
            : nullptr;
    firmware_unreadable = version_file == nullptr ||
                          version_file->GetStatus() != Loader::ResultStatus::Success;
    if (firmware_unreadable) {
        LOG_WARNING(Frontend, "The installed firmware can't be read: its keys are missing or older "
                              "than it");
        firmware_label->setText(HomeText("Firmware: keys too old", "Firmware : clés trop anciennes"));
        home_view->SetFirmware(HomeText("can't be read, keys too old",
                                        "illisible, clés trop anciennes"));
        firmware_label->setToolTip({});
        return;
    }

    LOG_INFO(Frontend, "Installed firmware: {}", display_version);

    firmware_label->setText(QString::fromStdString(display_version));
    home_view->SetFirmware(QString::fromStdString(display_version));
    firmware_label->setToolTip(QString::fromStdString(display_title));
}

void MainWindow::SetFPSSuffix() {
    switch (Settings::values.current_speed_mode.GetValue()) {
    case Settings::SpeedMode::Slow:
        m_fpsSuffix = tr("Slow");
        break;
    case Settings::SpeedMode::Turbo:
        m_fpsSuffix = tr("Turbo");
        break;
    case Settings::SpeedMode::Standard:
        const bool limited = Settings::values.use_speed_limit.GetValue();
        m_fpsSuffix = limited ? QString{} : tr("Unlocked");
        break;
    }
}

bool MainWindow::SelectRomFSDumpTarget(const FileSys::ContentProvider& installed, u64 program_id,
                                       u64* selected_title_id, u8* selected_content_record_type) {
    using ContentInfo = std::tuple<u64, FileSys::TitleType, FileSys::ContentRecordType>;
    boost::container::flat_set<ContentInfo> available_title_ids;

    const auto RetrieveEntries = [&](FileSys::TitleType title_type,
                                     FileSys::ContentRecordType record_type) {
        const auto entries = installed.ListEntriesFilter(title_type, record_type);
        for (const auto& entry : entries) {
            if (FileSys::GetBaseTitleID(entry.title_id) == program_id &&
                installed.GetEntry(entry)->GetStatus() == Loader::ResultStatus::Success) {
                available_title_ids.insert({entry.title_id, title_type, record_type});
            }
        }
    };

    RetrieveEntries(FileSys::TitleType::Application, FileSys::ContentRecordType::Program);
    RetrieveEntries(FileSys::TitleType::Application, FileSys::ContentRecordType::HtmlDocument);
    RetrieveEntries(FileSys::TitleType::Application, FileSys::ContentRecordType::LegalInformation);
    RetrieveEntries(FileSys::TitleType::AOC, FileSys::ContentRecordType::Data);

    if (available_title_ids.empty()) {
        return false;
    }

    size_t title_index = 0;

    if (available_title_ids.size() > 1) {
        QStringList list;
        for (auto& [title_id, title_type, record_type] : available_title_ids) {
            const auto hex_title_id = QString::fromStdString(fmt::format("{:X}", title_id));
            if (record_type == FileSys::ContentRecordType::Program) {
                list.push_back(QStringLiteral("Program [%1]").arg(hex_title_id));
            } else if (record_type == FileSys::ContentRecordType::HtmlDocument) {
                list.push_back(QStringLiteral("HTML document [%1]").arg(hex_title_id));
            } else if (record_type == FileSys::ContentRecordType::LegalInformation) {
                list.push_back(QStringLiteral("Legal information [%1]").arg(hex_title_id));
            } else {
                list.push_back(
                    QStringLiteral("DLC %1 [%2]").arg(title_id & 0x7FF).arg(hex_title_id));
            }
        }

        bool ok;
        const auto res = QInputDialog::getItem(
            this, tr("Select RomFS Dump Target"),
            tr("Please select which RomFS you would like to dump."), list, 0, false, &ok);
        if (!ok) {
            return false;
        }

        title_index = list.indexOf(res);
    }

    const auto& [title_id, title_type, record_type] = *available_title_ids.nth(title_index);
    *selected_title_id = title_id;
    *selected_content_record_type = static_cast<u8>(record_type);
    return true;
}

bool MainWindow::ConfirmClose() {
    if (QtCommon::emu_thread == nullptr ||
        UISettings::values.confirm_before_stopping.GetValue() == ConfirmStop::Ask_Never)
        return true;

    if (!QtCommon::system->GetExitLocked() &&
        UISettings::values.confirm_before_stopping.GetValue() == ConfirmStop::Ask_Based_On_Game)
        return true;

    const auto text = tr("Are you sure you want to close Eglantine?");
    return question(this, tr("Eglantine"), text);
}

static void MakeMenuTranslucent(QMenu* menu);

bool MainWindow::eventFilter(QObject* watched, QEvent* event) {
    if (watched == error_applet && event->type() == QEvent::Close) {
        event->ignore();
        QTimer::singleShot(0, this, &QWidget::close);
        return true;
    }
    if (event->type() == QEvent::Polish) {
        if (auto* menu = qobject_cast<QMenu*>(watched)) {
            MakeMenuTranslucent(menu);
        }
    }
    if (!updating_theme && watched == qApp && event->type() == QEvent::ApplicationPaletteChange &&
        UISettings::values.theme == UISettings::system_theme) {
        QTimer::singleShot(0, this, [this] {
            if (UISettings::values.theme == UISettings::system_theme) {
                UpdateUITheme();
            }
        });
    }
    return QMainWindow::eventFilter(watched, event);
}

/// Confirms closing, waits for emulation to stop, then saves state and shuts down.
void MainWindow::closeEvent(QCloseEvent* event) {
    if (!close_pending) {
        // The confirmation runs a nested event loop, where another close request can arrive.
        if (std::exchange(close_confirming, true)) {
            event->ignore();
            return;
        }
        const bool confirmed = ConfirmClose();
        close_confirming = false;
        if (!confirmed) {
            event->ignore();
            return;
        }
    }
    close_pending = true;
    game_list->SetScanEnabled(false);
    if (shader_warm_dialog && shader_warm_dialog->IsRunning()) {
        // Joining the build on destruction would freeze the window: stop it, close once it ends.
        event->ignore();
        connect(shader_warm_dialog, &ShaderWarmDialog::BuildFinished, this, &MainWindow::close,
                static_cast<Qt::ConnectionType>(Qt::QueuedConnection | Qt::UniqueConnection |
                                                Qt::SingleShotConnection));
        shader_warm_dialog->close(); // Stops the build (ShaderWarmDialog::reject)
        return;
    }
    if (boot_in_progress) {
        event->ignore();
        return;
    }
    if (QtCommon::emu_thread && emulation_running) {
        event->ignore();
        if (!QtCommon::emu_thread->isRunning()) {
            OnEmulationStopped();
            return;
        }
        if (OnShutdownBegin()) {
            OnShutdownBeginDialog();
        }
        return;
    }
    LOG_INFO(Frontend, "Closing frontend after emulation cleanup");
    Veil(true); // Gone at once; what follows takes a moment
    share->Leave(); // Gives the controllers back before the settings are written
    online->Leave();

#ifdef YUZU_ENABLE_MCP
    // While the event loop still runs: in-flight requests may be waiting for this thread.
    StopMcpServer();
#endif

    UpdateUISettings();
    game_list->SaveInterfaceLayout();
    UISettings::SaveWindowState();
    hotkey_registry.SaveHotkeys();

    // Unload controllers early
    controller_dialog->UnloadController();
    game_list->UnloadController();
    home_navigation->UnloadController();

    // Shutdown session if the emu thread is active...
    if (QtCommon::emu_thread != nullptr)
        ShutdownGame();

    render_window->close();
    multiplayer_state->Close();
    QtCommon::system->HIDCore().UnloadInputDevices();
    Network::Shutdown();

    QWidget::closeEvent(event);
}

void MainWindow::resizeEvent(QResizeEvent* event) {
    FitMaximized();
    emit sizeChanged(event->size());
}

void MainWindow::moveEvent(QMoveEvent* event) {
    auto window_frame_height = frameGeometry().height() - geometry().height();
    emit positionChanged(event->pos() - QPoint{0, window_frame_height});
}

static bool IsSingleFileDropEvent(const QMimeData* mime) {
    return mime->hasUrls() && mime->urls().length() == 1;
}

void MainWindow::AcceptDropEvent(QDropEvent* event) {
    if (IsSingleFileDropEvent(event->mimeData())) {
        event->setDropAction(Qt::DropAction::LinkAction);
        event->accept();
    }
}

bool MainWindow::DropAction(QDropEvent* event) {
    if (!IsSingleFileDropEvent(event->mimeData())) {
        return false;
    }

    const QMimeData* mime_data = event->mimeData();
    const QString& filename = mime_data->urls().at(0).toLocalFile();

    if (emulation_running && QFileInfo(filename).suffix() == QStringLiteral("bin")) {
        // Amiibo
        LoadAmiibo(filename);
    } else {
        // Game
        if (ConfirmChangeGame()) {
            BootGame(filename, ApplicationAppletParameters());
        }
    }
    return true;
}

void MainWindow::dropEvent(QDropEvent* event) {
    DropAction(event);
}

void MainWindow::dragEnterEvent(QDragEnterEvent* event) {
    AcceptDropEvent(event);
}

void MainWindow::dragMoveEvent(QDragMoveEvent* event) {
    AcceptDropEvent(event);
}

bool MainWindow::ConfirmChangeGame() {
    if (QtCommon::emu_thread == nullptr)
        return true;

    // Use custom question to link controller navigation
    return question(
        this, tr("Eglantine"),
        tr("Are you sure you want to stop the emulation? Any unsaved progress will be lost."),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
}

bool MainWindow::ConfirmForceLockedExit() {
    if (QtCommon::emu_thread == nullptr)
        return true;

    const auto text =
        tr("The currently running application has requested Eglantine to not exit.\n\n"
           "Would you like to bypass this and exit anyway?");

    return question(this, tr("Eglantine"), text);
}

void MainWindow::RequestGameExit() {
    if (!QtCommon::system->IsPoweredOn())
        return;

    QtCommon::system->SetExitRequested(true);
    QtCommon::system->GetAppletManager().RequestExit();
}

#ifdef Q_OS_LINUX
/// Writes a KDE colour scheme matching `palette` and returns its path. KWin reads the scheme
/// named by the KDE_COLOR_SCHEME_PATH application property and paints server-side decorations
/// (the title bar and the window frame) with it, so they follow the in-app theme rather than the
/// desktop-wide colour scheme.
static QString WriteKdeDecorationScheme(const UISettings::Theme& theme, const QPalette& palette) {
    const auto color = [](const QColor& value) {
        return QStringLiteral("%1,%2,%3").arg(value.red()).arg(value.green()).arg(value.blue());
    };

    const QColor window = palette.color(QPalette::Window);
    const QColor alternate = palette.color(QPalette::AlternateBase);
    const QColor text = palette.color(QPalette::WindowText);
    const QColor inactive = palette.color(QPalette::Disabled, QPalette::WindowText);
    const QColor base = palette.color(QPalette::Base);
    const QColor button = palette.color(QPalette::Button);
    const QColor accent = palette.color(QPalette::Highlight);
    const QColor accent_text = palette.color(QPalette::HighlightedText);
    const QColor link = palette.color(QPalette::Link);
    const QColor visited = palette.color(QPalette::LinkVisited);
    const QColor negative(0xda, 0x44, 0x53);
    const QColor neutral(0xf6, 0x9c, 0x2c);
    const QColor positive(0x2e, 0xc4, 0x6b);

    const auto group = [&](const QString& section, const QColor& background,
                           const QColor& background_alt, const QColor& foreground,
                           const QColor& foreground_inactive) {
        QString out = QStringLiteral("[%1]\n").arg(section);
        out += QStringLiteral("BackgroundNormal=") + color(background) + QLatin1Char('\n');
        out += QStringLiteral("BackgroundAlternate=") + color(background_alt) + QLatin1Char('\n');
        out += QStringLiteral("DecorationFocus=") + color(accent) + QLatin1Char('\n');
        out += QStringLiteral("DecorationHover=") + color(accent) + QLatin1Char('\n');
        out += QStringLiteral("ForegroundActive=") + color(accent) + QLatin1Char('\n');
        out +=
            QStringLiteral("ForegroundInactive=") + color(foreground_inactive) + QLatin1Char('\n');
        out += QStringLiteral("ForegroundLink=") + color(link) + QLatin1Char('\n');
        out += QStringLiteral("ForegroundNegative=") + color(negative) + QLatin1Char('\n');
        out += QStringLiteral("ForegroundNeutral=") + color(neutral) + QLatin1Char('\n');
        out += QStringLiteral("ForegroundNormal=") + color(foreground) + QLatin1Char('\n');
        out += QStringLiteral("ForegroundPositive=") + color(positive) + QLatin1Char('\n');
        out += QStringLiteral("ForegroundVisited=") + color(visited) + QLatin1Char('\n');
        return out;
    };

    QString scheme = QStringLiteral("[General]\nName=%1\nColorScheme=%2\n")
                         .arg(QString::fromUtf8(theme.name), QString::fromUtf8(theme.id));
    scheme += QLatin1Char('\n') +
              group(QStringLiteral("Colors:Window"), window, alternate, text, inactive);
    scheme += QLatin1Char('\n') +
              group(QStringLiteral("Colors:Header"), window, alternate, text, inactive);
    scheme += QLatin1Char('\n') + group(QStringLiteral("Colors:Header][Inactive"), window,
                                        alternate, inactive, inactive);
    scheme += QLatin1Char('\n') +
              group(QStringLiteral("Colors:Button"), button, alternate, text, inactive);
    scheme +=
        QLatin1Char('\n') + group(QStringLiteral("Colors:View"), base, alternate, text, inactive);
    scheme += QLatin1Char('\n') +
              group(QStringLiteral("Colors:Selection"), accent, accent, accent_text, accent_text);
    scheme += QLatin1Char('\n') + group(QStringLiteral("Colors:Tooltip"),
                                        palette.color(QPalette::ToolTipBase), alternate,
                                        palette.color(QPalette::ToolTipText), inactive);
    scheme += QStringLiteral("\n[WM]\nactiveBackground=") + color(window) +
              QStringLiteral("\nactiveForeground=") + color(text) +
              QStringLiteral("\ninactiveBackground=") + color(window) +
              QStringLiteral("\ninactiveForeground=") + color(inactive) +
              QStringLiteral("\nframe=") + color(window) + QStringLiteral("\ninactiveFrame=") +
              color(window) + QLatin1Char('\n');

    const QString directory = QString::fromStdString(Common::FS::PathToUTF8String(
                                  Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir))) +
                              QStringLiteral("/kde-color-schemes");
    if (!QDir().mkpath(directory)) {
        return {};
    }
    const QString path =
        directory + QLatin1Char('/') + QString::fromUtf8(theme.id) + QStringLiteral(".colors");
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return {};
    }
    file.write(scheme.toUtf8());
    if (!file.commit()) {
        return {};
    }
    return path;
}
#endif

static QPalette MakePresetPalette(const UISettings::Theme& theme) {
    const bool dark = theme.dark;
    const auto color = [dark, branded = theme.branded](QRgb neutral_dark, QRgb neutral_light,
                                                       QRgb rose_dark, QRgb rose_light) {
        return QColor(branded ? (dark ? rose_dark : rose_light)
                              : (dark ? neutral_dark : neutral_light));
    };

    const auto window = color(0x2a2e32, 0xeff0f1, 0x5e0f24, 0xfff8fa);
    const auto base = color(0x1b1e20, 0xffffff, 0x4a0a1b, 0xfffdfd);
    const auto text = color(0xeff0f1, 0x232629, 0xffe8e4, 0x2c1821);
    const auto border = color(0x525960, 0xc0c6cb, 0xa84a62, 0xdbaebd);
    const auto accent = color(0x3daee9, 0x0076ad, 0xffd3cb, 0xc2185b);
    const auto disabled_text = color(0x90979e, 0x6d767e, 0xdab5c2, 0x815967);

    QPalette palette;
    palette.setColor(QPalette::Window, window);
    palette.setColor(QPalette::Base, base);
    palette.setColor(QPalette::AlternateBase, color(0x232629, 0xf5f6f7, 0x540d20, 0xfde8ee));
    palette.setColor(QPalette::Button, color(0x383e44, 0xfcfcfc, 0x7a1c35, 0xfffdfd));
    palette.setColor(QPalette::WindowText, text);
    palette.setColor(QPalette::Text, text);
    palette.setColor(QPalette::ButtonText, text);
    palette.setColor(QPalette::BrightText, Qt::white);
    palette.setColor(QPalette::PlaceholderText, disabled_text);
    palette.setColor(QPalette::ToolTipBase, base);
    palette.setColor(QPalette::ToolTipText, text);
    palette.setColor(QPalette::Light, color(0x474e55, 0xffffff, 0x99304a, 0xffffff));
    palette.setColor(QPalette::Midlight, color(0x3b4147, 0xf6f7f8, 0x8a2840, 0xf0d2dc));
    palette.setColor(QPalette::Mid, border);
    palette.setColor(QPalette::Dark, color(0x171a1c, 0x92999f, 0x36060f, 0xb48193));
    palette.setColor(QPalette::Shadow, color(0x101214, 0x6a737b, 0x24040b, 0x815967));
    palette.setColor(QPalette::Highlight, accent);
    palette.setColor(QPalette::HighlightedText, color(0x171a1c, 0xffffff, 0x4a0a1b, 0xffffff));
    palette.setColor(QPalette::Link, accent);
    palette.setColor(QPalette::LinkVisited, color(0xc5a4ee, 0x694798, 0xffabc0, 0x9e1b48));
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    palette.setColor(QPalette::Accent, accent);
#endif

    palette.setColor(QPalette::Disabled, QPalette::WindowText, disabled_text);
    palette.setColor(QPalette::Disabled, QPalette::Text, disabled_text);
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, disabled_text);
    palette.setColor(QPalette::Disabled, QPalette::Button, window);
    palette.setColor(QPalette::Disabled, QPalette::Highlight, border);
    palette.setColor(QPalette::Disabled, QPalette::HighlightedText, base);

    return palette;
}

static void MakeMenuTranslucent(QMenu* menu) {
    // A top-level QMenu paints its own window background, so a rounded style sheet border leaves
    // square corners unless the menu window itself is translucent.
    if (!menu->testAttribute(Qt::WA_TranslucentBackground)) {
        menu->setAttribute(Qt::WA_TranslucentBackground);
    }
}

void MainWindow::UpdateUITheme() {
    const QScopedValueRollback guard(updating_theme, true);
    // The windows left of the old interface have the colours of the console home.
    const auto& theme = UISettings::GetTheme("eglantine_dark");
    const bool use_system = false;
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    QGuiApplication::styleHints()->setColorScheme(use_system   ? Qt::ColorScheme::Unknown
                                                  : theme.dark ? Qt::ColorScheme::Dark
                                                               : Qt::ColorScheme::Light);
#endif
    const QPalette preset_palette = use_system ? QPalette{} : MakePresetPalette(theme);
#ifdef Q_OS_LINUX
    const bool kde_desktop = qEnvironmentVariable("XDG_CURRENT_DESKTOP")
                                 .contains(QStringLiteral("KDE"), Qt::CaseInsensitive);
    if (use_system || !kde_desktop) {
        qApp->setProperty("KDE_COLOR_SCHEME_PATH", QVariant());
    } else {
        const QString scheme = WriteKdeDecorationScheme(theme, preset_palette);
        qApp->setProperty("KDE_COLOR_SCHEME_PATH",
                          scheme.isEmpty() ? QVariant{} : QVariant(scheme));
    }
#endif
    qApp->setPalette(preset_palette);
#ifdef Q_OS_LINUX
    if (use_system) {
        auto request = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.portal.Desktop"),
            QStringLiteral("/org/freedesktop/portal/desktop"),
            QStringLiteral("org.freedesktop.portal.Settings"), QStringLiteral("Read"));
        request << QStringLiteral("org.freedesktop.appearance") << QStringLiteral("color-scheme");
        const QDBusReply<QDBusVariant> reply =
            QDBusConnection::sessionBus().call(request, QDBus::Block, 250);
        auto value = reply.isValid() ? reply.value().variant() : QVariant{};
        while (value.metaType() == QMetaType::fromType<QDBusVariant>()) {
            value = value.value<QDBusVariant>().variant();
        }
        const auto preference = value.toUInt();
        const auto system_palette = qApp->palette();
        const bool palette_dark = qGray(system_palette.color(QPalette::Window).rgb()) <
                                  qGray(system_palette.color(QPalette::WindowText).rgb());
        if ((preference == 1 && !palette_dark) || (preference == 2 && palette_dark)) {
            auto fallback = theme;
            fallback.dark = preference == 1;
            qApp->setPalette(MakePresetPalette(fallback));
        }
    }
#endif
    const auto palette = qApp->palette();
    const auto window = palette.color(QPalette::Window);
    const bool dark_check_ink = qGray(palette.color(QPalette::HighlightedText).rgb()) < 128;
    const bool window_color_changed = theme_window_color != window;
    theme_window_color = window;
    QFile stylesheet(QStringLiteral(":/appearance/widgets.qss"));
    if (stylesheet.open(QFile::ReadOnly)) {
        auto rules = QString::fromUtf8(stylesheet.readAll());
        rules.replace(QStringLiteral("@check-ink@"),
                      dark_check_ink ? QStringLiteral("dark") : QStringLiteral("light"));
        rules.replace(QStringLiteral("@menu-bar-background@"), window.name());
        // Eglantine themes fill both accuracy states with their own badge tint; the neutral and
        // system themes fill FAST with the palette accent and give ACCURATE an accent outline.
        const bool has_badge_tint = theme.gpu_fast_color != 0 && theme.gpu_accurate_color != 0;
        const std::string_view theme_id = theme.id;
        const auto accurate_text = [&theme_id]() -> QString {
            if (theme_id == "default_dark") {
                return QStringLiteral("white");
            }
            if (theme_id == "default_light") {
                return QStringLiteral("black");
            }
            return QStringLiteral("palette(button-text)");
        }();
        rules.replace(QStringLiteral("@gpu-accurate-text@"), accurate_text);
        if (has_badge_tint) {
            rules.replace(QStringLiteral("@gpu-accurate-background@"),
                          QColor(theme.gpu_accurate_color).name());
            rules.replace(QStringLiteral("@gpu-accurate-border@"), QStringLiteral("none"));
            rules.replace(QStringLiteral("@gpu-fast-background@"),
                          QColor(theme.gpu_fast_color).name());
            rules.replace(QStringLiteral("@gpu-fast-border@"), QStringLiteral("none"));
            rules.replace(QStringLiteral("@gpu-fast-text@"),
                          QStringLiteral("palette(button-text)"));
        } else {
            rules.replace(QStringLiteral("@gpu-accurate-background@"),
                          QStringLiteral("transparent"));
            rules.replace(QStringLiteral("@gpu-accurate-border@"),
                          QStringLiteral("2px solid palette(highlight)"));
            rules.replace(QStringLiteral("@gpu-fast-background@"),
                          QStringLiteral("palette(highlight)"));
            rules.replace(QStringLiteral("@gpu-fast-border@"),
                          QStringLiteral("2px solid transparent"));
            rules.replace(QStringLiteral("@gpu-fast-text@"),
                          QStringLiteral("palette(highlighted-text)"));
        }
        // What the controller is on
        rules += QStringLiteral(
            "\nQRadioButton, QCheckBox { border: 2px solid transparent; border-radius: 7px; "
            "padding: 2px; }"
            "\nQPushButton:focus, QToolButton:focus, QRadioButton:focus, QCheckBox:focus, "
            "QComboBox:focus, QAbstractSpinBox:focus, QLineEdit:focus, QAbstractItemView:focus, "
            "QSlider:focus, QGroupBox:focus { border: 2px solid #3d97ff; }");
        if (qApp->styleSheet() != rules) {
            qApp->setStyleSheet(rules);
        }
    }

    if (window_color_changed && isVisible() && windowHandle() &&
        QGuiApplication::platformName().startsWith(QStringLiteral("wayland")) &&
        !qEnvironmentVariable("XDG_CURRENT_DESKTOP")
             .contains(QStringLiteral("KDE"), Qt::CaseInsensitive)) {
        // Qt Wayland's client decoration reads the application palette when it is created, so
        // recreate it for every open window, not only the main one. KWin draws server-side
        // decorations and follows the KDE_COLOR_SCHEME_PATH hint set above instead.
        for (QWidget* top_level : QApplication::topLevelWidgets()) {
            auto* native_window = top_level->windowHandle();
            const auto type = top_level->windowType();
            if (!top_level->isVisible() || !native_window || type == Qt::Popup ||
                type == Qt::ToolTip) {
                continue;
            }
            const auto flags = native_window->flags();
            if (!flags.testFlag(Qt::FramelessWindowHint)) {
                native_window->setFlags(flags | Qt::FramelessWindowHint);
                native_window->setFlags(flags);
            }
        }
    }

    for (QWidget* widget : QApplication::allWidgets()) {
        if (auto* menu = qobject_cast<QMenu*>(widget)) {
            MakeMenuTranslucent(menu);
        }
    }

#ifdef _WIN32
    const bool titlebar_dark =
        qGray(window.rgb()) < qGray(palette.color(QPalette::WindowText).rgb());
    RemoveTitlebarFilter();
    ApplyGlobalDarkTitlebar(titlebar_dark);
#endif
}

void MainWindow::LoadTranslation() {
    qApp->removeTranslator(&french);
    bool loaded = false;
    const auto lang = UISettings::values.language.GetValue();
    const QString lang_str = QString::fromStdString(lang);

    for (const auto& dir : GetLanguageSearchDirectories()) {
        const bool is_resource = dir.startsWith(QLatin1Char{':'});
        if (is_resource || QDir(dir).exists()) {
            const QString path = dir.endsWith(QLatin1Char{'/'}) ? dir : dir + QLatin1Char{'/'};
            if (lang.empty()) {
                loaded = translator.load(QLocale(), {}, {}, path);
            } else {
                loaded = translator.load(lang_str, path);
            }
            if (loaded) {
                break;
            }
        }
    }

    if (loaded)
        qApp->installTranslator(&translator);
    else
        UISettings::values.language = std::string("en");

    // French comes with the program. "en" was written by the versions that had no other language.
    if (!loaded && (lang.starts_with("fr") || QLocale{}.language() == QLocale::French)) {
        french.Load();
        qApp->installTranslator(&french);
    }
}

void MainWindow::OnLanguageChanged(const QString& locale) {
    if (UISettings::values.language.GetValue() != std::string("en"))
        qApp->removeTranslator(&translator);

    QList<QAction*> actions = game_size_actions->actions();
    for (size_t i = 0; i < default_game_icon_sizes.size(); i++) {
        actions.at(i)->setText(GetTranslatedGameIconSize(i));
    }

    UISettings::values.language = locale.toStdString();
    LoadTranslation();
    ui->retranslateUi(this);
    multiplayer_state->retranslateUi();
    UpdateWindowTitle();
}

void MainWindow::SetDiscordEnabled([[maybe_unused]] bool state) {
#ifdef USE_DISCORD_PRESENCE
    if (state)
        discord_rpc = std::make_unique<DiscordRPC::DiscordImpl>(*QtCommon::system);
    else
        discord_rpc = std::make_unique<DiscordRPC::NullImpl>();
#else
    discord_rpc = std::make_unique<DiscordRPC::NullImpl>();
#endif
    discord_rpc->Update();
}

void MainWindow::SetGamemodeEnabled(bool state) {
    if (emulation_running) {
        if (state)
            Common::FeralGamemode::Start();
        else
            Common::FeralGamemode::Stop();
    }
}

Service::AM::FrontendAppletParameters MainWindow::ApplicationAppletParameters() {
    return Service::AM::FrontendAppletParameters{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
}

Service::AM::FrontendAppletParameters MainWindow::LibraryAppletParameters(
    u64 program_id, Service::AM::AppletId applet_id) {
    return Service::AM::FrontendAppletParameters{
        .program_id = program_id,
        .applet_id = applet_id,
        .applet_type = Service::AM::AppletType::LibraryApplet,
    };
}

void VolumeButton::wheelEvent(QWheelEvent* event) {

    int num_degrees = event->angleDelta().y() / 8;
    int num_steps = (num_degrees / 15) * scroll_multiplier;
    // Stated in QT docs: Most mouse types work in steps of 15 degrees, in which case the delta
    // value is a multiple of 120; i.e., 120 units * 1/8 = 15 degrees.

    if (num_steps > 0) {
        Settings::values.volume.SetValue(
            (std::min)(200, Settings::values.volume.GetValue() + num_steps));
    } else {
        Settings::values.volume.SetValue(
            (std::max)(0, Settings::values.volume.GetValue() + num_steps));
    }

    scroll_multiplier = (std::min)(MaxMultiplier, scroll_multiplier * 2);
    scroll_timer.start(100); // reset the multiplier if no scroll event occurs within 100 ms

    emit VolumeChanged();
    event->accept();
}

void VolumeButton::ResetMultiplier() {
    scroll_multiplier = 1;
}

#ifdef main
#undef main
#endif

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION 1
#include "video_core/vulkan_common/vma.h"
#endif
