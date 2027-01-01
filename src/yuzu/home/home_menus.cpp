// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <map>
#include <set>
#include <array>
#include <cstdlib>
#include <QBuffer>
#include <QClipboard>
#include <QRegularExpression>
#include <QDateTime>
#include <QGuiApplication>
#include <QScreen>
#include <QSettings>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QImage>
#include <QSaveFile>
#include <QPixmap>
#include <QPainterPath>
#include <QPainter>
#include <QImageReader>
#include <QKeySequence>
#include <QLocale>
#include <QStandardPaths>

#include <fmt/format.h>

#ifdef _WIN32
#include <windows.h>
#undef LoadString
#undef GetMessage
#endif

#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/settings_input.h"
#include "core/core.h"
#include "core/file_sys/common_funcs.h"
#include "core/hle/service/acc/profile_manager.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/drivers/keyboard.h"
#include "input_common/main.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/util/game_art.h"
#include "qt_common/util/zip_folder.h"
#include "yuzu/home/avatars.h"
#include "yuzu/home/console_settings.h"
#include "yuzu/home/fork_version.h"
#include "yuzu/home/home_menus.h"
#include "yuzu/home/online.h"
#include "yuzu/home/share.h"
#include "yuzu/home/pad_notice.h"
#include "yuzu/configuration/configure_input_player_widget.h"
#include "yuzu/util/input_conflict.h"
#include "common/frame_rate_modes.h"

namespace {
using Core::HID::NpadStyleIndex;

QString L(const char* english, const char* french) {
    const bool in_french = QLocale{}.language() == QLocale::French;
    return QString::fromUtf8(in_french ? french : english);
}

int Number(const Settings::BasicSetting& setting) {
    return static_cast<int>(std::strtol(setting.ToString().c_str(), nullptr, 0));
}

QString Hours(quint64 seconds) {
    if (seconds == 0) {
        return L("Never played", "Jamais lancé");
    }
    if (seconds < 60) {
        return L("Less than a minute", "Moins d'une minute");
    }
    const quint64 minutes = seconds / 60;
    return minutes < 60 ? QStringLiteral("%1 min").arg(minutes)
                        : QStringLiteral("%1 h %2").arg(minutes / 60).arg(minutes % 60, 2, 10,
                                                                         QLatin1Char{'0'});
}

struct Style {
    NpadStyleIndex index;
    const char *english, *french;
};
constexpr std::array Styles{
    Style{NpadStyleIndex::Fullkey, "Pro Controller", "Manette Pro"},
    Style{NpadStyleIndex::JoyconDual, "Two Joy-Con", "Deux Joy-Con"},
    Style{NpadStyleIndex::JoyconLeft, "Left Joy-Con", "Joy-Con gauche"},
    Style{NpadStyleIndex::JoyconRight, "Right Joy-Con", "Joy-Con droit"},
    Style{NpadStyleIndex::Handheld, "Handheld", "Console portable"},
    Style{NpadStyleIndex::GameCube, "GameCube Controller", "Manette GameCube"},
};

/// The first player is two controllers: the first one, and the console held in the hands.
std::vector<Core::HID::EmulatedController*> Of(Core::HID::HIDCore& hid, int player) {
    std::vector out{hid.GetEmulatedControllerByIndex(static_cast<size_t>(player))};
    if (player == 0) {
        out.push_back(hid.GetEmulatedController(Core::HID::NpadIdType::Handheld));
    }
    return out;
}

/// The one of them in use.
Core::HID::EmulatedController* Used(Core::HID::HIDCore& hid, int player) {
    const auto all = Of(hid, player);
    return player == 0 && all[1]->IsConnected(true) ? all[1] : all[0];
}

/// Changes a player's controllers, then keeps and applies the result.
template <typename F>
void Change(Core::HID::HIDCore& hid, int player, F&& change) {
    const auto all = Of(hid, player);
    for (auto* const each : all) {
        each->EnableConfiguration();
    }
    change(all);
    for (auto* const each : all) {
        each->DisableConfiguration();
        each->SaveCurrentConfig();
    }
}
} // Anonymous namespace

HomeMenus::HomeMenus(HomeView* view_, Core::System& system_, InputCommon::InputSubsystem* input_,
                     Hooks hooks_, QObject* parent)
    : QObject{parent}, view{view_}, system{system_}, input{input_}, hooks{std::move(hooks_)} {
    listen_poll.setInterval(20);
    connect(&listen_poll, &QTimer::timeout, this, [this] {
        const Common::ParamPackage params = input->GetNextInput();
        if (params.Has("engine")) {
            const auto set = set_input;
            StopListening();
            set(params);
        }
    });
    listen_end.setSingleShot(true);
    connect(&listen_end, &QTimer::timeout, this, &HomeMenus::StopListening);
}

HomeMenus::~HomeMenus() = default;

// ---- Rows made from a setting ----

bool HomeMenus::Locked(const Settings::BasicSetting& setting) const {
    return hooks.running() != 0 && !setting.RuntimeModifiable();
}

HomeView::Row HomeMenus::Choice(Settings::BasicSetting& setting, QString title, QString detail,
                                Choices choices, bool own) {
    const bool locked = Locked(setting);
    const bool shared = own && setting.UsingGlobal();
    const u32 now = static_cast<u32>(Number(setting));
    const auto it = std::ranges::find(choices, now, &std::pair<u32, QString>::first);
    const QString name = it != choices.end() ? it->second : QString::number(now);
    const int at = shared ? -1 : static_cast<int>(it - choices.begin());
    return {
        .title = std::move(title),
        .detail = locked ? L("Close the game to change it.", "Fermez le jeu pour le changer.")
                         : std::move(detail),
        .value = shared ? L("As everywhere", "Comme partout") : name,
        .step =
            [this, &setting, choices, at, own](int by) {
                const int first = own ? -1 : 0, count = static_cast<int>(choices.size());
                int to = at + by;
                to = to < first ? count - 1 : to >= count ? first : to;
                if (own) {
                    setting.SetGlobal(to < 0);
                }
                if (to >= 0) {
                    setting.LoadString(std::to_string(choices[to].first));
                }
                own ? hooks.store_for_game() : hooks.save();
            },
        .off = locked,
    };
}

HomeView::Row HomeMenus::Switch(Settings::BasicSetting& setting, QString title, QString detail,
                                bool own) {
    if (own) {
        Row row = Choice(setting, std::move(title), std::move(detail), {}, true);
        const bool on = setting.ToString() == "true";
        row.value = setting.UsingGlobal() ? L("As everywhere", "Comme partout")
                    : on                  ? L("On", "Activé")
                                          : L("Off", "Désactivé");
        row.step = [this, &setting, on](int by) { // As everywhere, off, on
            const int at = setting.UsingGlobal() ? 0 : on ? 2 : 1;
            const int to = (at + by + 3) % 3;
            setting.SetGlobal(to == 0);
            if (to != 0) {
                setting.LoadString(to == 2 ? "true" : "false");
            }
            hooks.store_for_game();
        };
        return row;
    }
    const bool locked = Locked(setting), on = setting.ToString() == "true";
    return {
        .title = std::move(title),
        .detail = locked ? L("Close the game to change it.", "Fermez le jeu pour le changer.")
                         : std::move(detail),
        .step =
            [this, &setting, on](int) {
                setting.LoadString(on ? "false" : "true");
                hooks.save();
            },
        .check = on,
        .off = locked,
    };
}

HomeView::Row HomeMenus::Level(Settings::BasicSetting& setting, QString title, QString detail,
                               int step, QString unit) {
    const int now = Number(setting);
    const int least = static_cast<int>(std::strtol(setting.MinVal().c_str(), nullptr, 0));
    const int most = static_cast<int>(std::strtol(setting.MaxVal().c_str(), nullptr, 0));
    return {
        .title = std::move(title),
        .detail = std::move(detail),
        .value = QString::number(now) + unit,
        .step =
            [this, &setting, now, least, most, step](int by) {
                setting.LoadString(std::to_string(std::clamp(now + by * step, least, most)));
                hooks.save();
            },
        .level = most > least ? double(now - least) / (most - least) : 0,
        .off = Locked(setting),
    };
}

// ---- A game ----

static bool OneScreenOnly(u64 program_id);

void HomeMenus::OpenGame(const HomeView::Game& game) {
    view->Open({
        .title = game.title,
        .facts = {{L("Play time", "Temps de jeu"), Hours(game.play_seconds == 0 && game.last_launch != 0 ? 1 : game.play_seconds)},
                  {L("Version", "Version"),
                   game.version.isEmpty() ? QStringLiteral("1.0.0") : game.version}},
        .rows =
            [this, game] {
                const bool here = hooks.running() == game.program_id && game.program_id != 0;
                const bool any = hooks.running() != 0;
                std::vector<Row> rows;
                rows.push_back({.title = here ? L("Resume", "Reprendre") : L("Play", "Jouer"),
                                .act = [this, game] { hooks.play(game.path, game.program_id); },
                                .main = true});
                if (here) {
                    rows.push_back({.title = L("Close the game", "Fermer le jeu"),
                                    .detail = L("Save in the game first.",
                                                "Sauvegardez d'abord dans le jeu."),
                                    .act = [this] { hooks.stop_game(); }});
                }
                if (hub != nullptr && hub->Available() && !any &&
                    share->Now() == Share::State::Off && online->Now() == Online::State::Off) {
                    rows.push_back(
                        {.title = L("Play it with others", "Y jouer avec d'autres"),
                         .detail = OneScreenOnly(game.program_id)
                                       ? L("Joins a public game, or shares yours.",
                                           "Rejoint une partie publique, ou partage la vôtre.")
                                       : L("Joins a public room, or opens one. For the games with "
                                           "a local wireless mode.",
                                           "Rejoint un salon public, ou en ouvre un. Pour les jeux "
                                           "qui ont un mode sans fil local."),
                         .act = [this, game] { FindPlayers(game); }});
                }
                rows.push_back({.title = L("Prepare the game", "Préparer le jeu"),
                                .detail = L("Compiles its shaders ahead: no stutter the first time "
                                            "you reach an area.",
                                            "Compile ses shaders à l'avance, contre les saccades à "
                                            "la première visite d'une zone."),
                                .act = [this, game] { hooks.prepare(game.path, game.program_id); },
                                .off = any});
                rows.push_back({.title = L("Add-ons", "Add-ons"),
                                .detail = L("Updates, mods and extra content.",
                                            "Mises à jour, mods et contenus supplémentaires."),
                                .act = [this, game] { OpenAddons(game); }});
                rows.push_back({.title = L("Settings of this game", "Réglages de ce jeu"),
                                .detail = L("What differs from the other games.",
                                            "Ce qui change par rapport aux autres jeux."),
                                .act = [this, game] { OpenGameSettings(game); },
                                .off = any && !here});
                rows.push_back({.title = L("Change the picture", "Changer l'image"),
                                .act = [this, game] { OpenImage(game); }});
                rows.push_back({.title = L("Screenshots", "Captures"),
                                .detail = L("The folder of this game's pictures.",
                                            "Le dossier des captures de ce jeu."),
                                .act = [this, game] { hooks.screenshots(game); }});
                rows.push_back({.title = L("Saves", "Sauvegardes"),
                                .detail = L("Opens their folder on the computer.",
                                            "Ouvre leur dossier sur l'ordinateur."),
                                .act = [this, game] { hooks.saves(game.path, game.program_id); }});
                rows.push_back(
                    {.title = L("Delete compiled shaders", "Supprimer les shaders compilés"),
                     .detail = L("If the picture has glitches. They are made again as you play.",
                                 "En cas de défauts d'image. Ils seront refaits en jouant."),
                     .act = [this, game] { hooks.forget_shaders(game.path, game.program_id); },
                     .off = any});
                return rows;
            },
    });
}

void HomeMenus::OpenAddons(const HomeView::Game& game) {
    addons = hooks.addons(game.path, game.program_id);
    view->Open({
        .title = L("Add-ons", "Add-ons"),
        .rows =
            [this, game] {
                const bool locked = hooks.running() == game.program_id;
                std::vector<Row> rows;
                for (size_t i = 0; i < addons.size(); ++i) {
                    const auto toggle = [this, i, id = game.program_id] {
                        Addon& chosen = addons[i];
                        chosen.on = !chosen.on;
                        std::vector<std::string> disabled;
                        for (Addon& addon : addons) {
                            if (&addon != &chosen && chosen.on && chosen.update && addon.update) {
                                addon.on = false;
                            }
                            if (!addon.on) {
                                disabled.push_back(addon.key);
                            }
                        }
                        hooks.set_disabled_addons(id, std::move(disabled));
                    };
                    rows.push_back({.title = addons[i].name,
                                    .detail = addons[i].version,
                                    .act = toggle,
                                    .step = [toggle](int) { toggle(); },
                                    .check = addons[i].on,
                                    .off = locked});
                }
                if (addons.empty()) {
                    rows.push_back({.title = L("No add-on yet", "Pas encore d'add-on"),
                                    .detail = L("Updates and extra content are installed from "
                                                "Settings, Files.",
                                                "Les mises à jour et contenus s'installent depuis "
                                                "Réglages, Fichiers."),
                                    .off = true});
                }
                if (locked) {
                    rows.push_back({.title = L("The game is running", "Le jeu est en cours"),
                                    .detail = L("Close it to change its add-ons.",
                                                "Fermez-le pour changer ses add-ons."),
                                    .off = true});
                }
                return rows;
            },
    });
}

void HomeMenus::OpenGameSettings(const HomeView::Game& game) {
    const bool here = hooks.running() == game.program_id;
    settings_title = game.program_id;
    if (!here) { // Its values take the place of the shared ones while the page is open
        game_config = std::make_unique<QtConfig>(fmt::format("{:016X}", game.program_id),
                                                 Config::ConfigType::PerGameConfig);
    }
    view->Open({
        .title = game.title,
        .rows =
            [this, game, here] {
                std::vector<Row> rows = PictureRows(true);
                if (!here) {
                    rows.push_back(
                        {.title = L("All its settings", "Tous ses réglages"),
                         .detail = L("The complete window, for special cases.",
                                     "Tout le reste, pour les cas particuliers."),
                         .act =
                             [this, game] {
                                 view->ClosePage();
                                 hooks.all_game_settings(game.path, game.program_id);
                             }});
                }
                return rows;
            },
        .closed =
            [this] {
                if (game_config) {
                    game_config->SaveAllValues();
                    game_config.reset();
                    Settings::RestoreGlobalState(false);
                    hooks.save();
                }
            },
        .wide = true,
    });
}

void HomeMenus::OpenImage(const HomeView::Game& game) {
    const u64 id = game.program_id;
    view->Open({
        .title = L("Picture of the game", "Image du jeu"),
        .rows =
            [this, id, title = game.title] {
                std::vector<Row> rows;
                rows.push_back(
                    {.title = L("Choose a file", "Choisir un fichier"),
                     .act =
                         [this, id] {
                             Browse(L("Choose a picture", "Choisir une image"),
                                    QStandardPaths::writableLocation(
                                        QStandardPaths::PicturesLocation),
                                    {QStringLiteral("png"), QStringLiteral("jpg"),
                                     QStringLiteral("jpeg"), QStringLiteral("webp"),
                                     QStringLiteral("bmp")},
                                    [this, id](const QString& file) {
                                        QImage image{file};
                                        if (image.isNull()) {
                                            return;
                                        }
                                        if (std::max(image.width(), image.height()) > 1024) {
                                            image = image.scaled(1024, 1024, Qt::KeepAspectRatio,
                                                                 Qt::SmoothTransformation);
                                        }
                                        QByteArray bytes;
                                        QBuffer buffer{&bytes};
                                        buffer.open(QIODevice::WriteOnly);
                                        image.save(&buffer, "PNG");
                                        QtCommon::GameArt::SaveIcon(id, bytes);
                                        hooks.icon_changed(id);
                                    });
                         },
                     .main = true});
                rows.push_back({.title = L("Find it on the web", "La chercher sur internet"),
                                .detail = QStringLiteral("SteamGridDB"),
                                .act = [this, id, title] { hooks.find_icon(id, title); }});
                rows.push_back({.title = L("Back to the original one", "Revenir à l'originale"),
                                .act =
                                    [this, id] {
                                        QtCommon::GameArt::RemoveIcon(id);
                                        hooks.icon_changed(id);
                                    },
                                .off = !QtCommon::GameArt::HasIcon(id)});
                return rows;
            },
    });
}

// ---- Settings ----

void HomeMenus::OpenSettings() {
    view->Open({
        .title = L("Settings", "Réglages"),
        .rows =
            [this] {
                const bool any = hooks.running() != 0;
                return std::vector<Row>{
                    {.title = L("Controllers and keyboard", "Manettes et clavier"),
                     .detail = L("Kind of controller, buttons, vibration.",
                                 "Type de manette, touches, vibrations."),
                     .act = [this] { OpenControllers(); }},
                    {.title = L("Shortcuts", "Raccourcis"),
                     .detail = L("Full screen, screenshot, sound, on the controller or keyboard.",
                                 "Plein écran, capture, son, à la manette ou au clavier."),
                     .act = [this] { OpenShortcuts(); }},
                    {.title = L("Picture", "Image"),
                     .detail = L("Docked or handheld, FSR. Each console has its own.",
                                 "Mode docké ou portable, FSR. Chaque console a les siens."),
                     .act = [this] { OpenPicture(); }},
                    {.title = L("Sound", "Son"), .act = [this] { OpenSound(); }},
                    {.title = L("Console", "Console"),
                     .detail = L("Language, region, user.", "Langue, région, utilisateur."),
                     .act = [this] { OpenConsole(); }},
                    {.title = L("Game folders", "Dossiers de jeux"),
                     .act = [this] { OpenFolders(); },
                     .off = any},
                    {.title = L("Updates and extra content", "Mises à jour et DLC"),
                     .detail = L("Folders your games take theirs from, without installing.",
                                 "Des dossiers où vos jeux prennent les leurs, sans installer."),
                     .act = [this] { OpenContentFolders(); },
                     .off = any},
                    {.title = L("Files", "Fichiers"),
                     .detail = L("Install an update, extra content, a firmware or keys.",
                                 "Installer une mise à jour, un contenu, un firmware, des clés."),
                     .act = [this] { OpenFiles(); },
                     .off = any},
                    {.title = L("Advanced settings", "Réglages avancés"),
                     .detail = L("Everything else. Best left alone when all goes well.",
                                 "Tout le reste. À ne pas toucher quand tout va bien."),
                     .act = [this] { hooks.all_settings(); }},
                    {.title = L("Make a report", "Créer un rapport"),
                     .detail = L("One file with the logs and the computer, to send when something "
                                 "goes wrong.",
                                 "Un seul fichier avec le journal et le matériel, à envoyer en cas "
                                 "de problème."),
                     .act = [this] { MakeReport(); }},
                    {.title = L("Look for a new version", "Chercher une nouvelle version"),
                     .detail = QStringLiteral("%1").arg(QString::fromUtf8(ForkVersion)),
                     .act = [this] { hooks.look_for_update(); },
                     .off = any},
                    {.title = L("First steps", "Personnalisation de départ"),
                     .detail = L("Name, languages, region.", "Nom, langues, région."),
                     .act = [this] { OpenWelcome({}); },
                     .off = any},
                    {.title = L("About", "À propos"), .act = [this] { hooks.about(); }},
                    {.title = L("Quit", "Quitter"), .act = [this] { hooks.quit(); }},
                };
            },
    });
}

namespace {
/// What the computer is, from Windows: also when no game has started.
QString ComputerText() {
    QString text = QStringLiteral("Eglantine David'fork %1\n%2\n%3, %4\n")
                       .arg(QString::fromUtf8(ForkVersion),
                            QDateTime::currentDateTime().toString(Qt::ISODate),
                            QSysInfo::prettyProductName(), QSysInfo::kernelVersion());
#ifdef _WIN32
    const QSettings processor{
        QStringLiteral("HKEY_LOCAL_MACHINE\\HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0"),
        QSettings::NativeFormat};
    text += QStringLiteral("Processor: %1, %2 threads\n")
                .arg(processor.value(QStringLiteral("ProcessorNameString")).toString().trimmed())
                .arg(QThread::idealThreadCount());
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory)) {
        text += QStringLiteral("Memory: %1 MiB, %2 free; with the page file %3 MiB, %4 free\n")
                    .arg(memory.ullTotalPhys >> 20)
                    .arg(memory.ullAvailPhys >> 20)
                    .arg(memory.ullTotalPageFile >> 20)
                    .arg(memory.ullAvailPageFile >> 20);
    }
    for (int i = 0; i < 16; ++i) {
        const QSettings card{
            QStringLiteral("HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Class\\"
                           "{4d36e968-e325-11ce-bfc1-08002be10318}\\%1")
                .arg(i, 4, 10, QLatin1Char{'0'}),
            QSettings::NativeFormat};
        const QString name = card.value(QStringLiteral("DriverDesc")).toString();
        if (!name.isEmpty()) {
            text += QStringLiteral("Graphics: %1, driver %2 (%3)\n")
                        .arg(name, card.value(QStringLiteral("DriverVersion")).toString(),
                             card.value(QStringLiteral("DriverDate")).toString());
        }
    }
    SYSTEM_POWER_STATUS power{};
    if (GetSystemPowerStatus(&power)) {
        text += QStringLiteral("On mains power: %1; battery: %2\n")
                    .arg(power.ACLineStatus == 1 ? QStringLiteral("yes") : QStringLiteral("no"),
                         (power.BatteryFlag & 128) != 0 ? QStringLiteral("none")
                                                        : QStringLiteral("yes"));
    }
#endif
    for (const QScreen* const screen : QGuiApplication::screens()) {
        text += QStringLiteral("Screen: %1x%2, %3 Hz, scale %4\n")
                    .arg(static_cast<int>(screen->size().width() * screen->devicePixelRatio()))
                    .arg(static_cast<int>(screen->size().height() * screen->devicePixelRatio()))
                    .arg(screen->refreshRate())
                    .arg(screen->devicePixelRatio());
    }
    return text;
}

/// Without the name of the Windows account, which is in every path under the user's folder.
QByteArray WithoutName(QByteArray text) {
    const QByteArray name = QDir::home().dirName().toUtf8();
    if (name.isEmpty()) {
        return text;
    }
    for (const char* const before : {"Users\\", "Users/", "Users\\\\"}) {
        const QByteArray whole = QByteArray{before} + name;
        const QByteArray hidden = QByteArray{before} + "...";
        text.replace(whole, hidden);
    }
    return text;
}

/// The start and the end of a log, where a long one says the most.
QByteArray LogText(const QString& path) {
    QFile file{path};
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    constexpr qint64 First = 4 << 20, Last = 24 << 20;
    QByteArray text = file.read(First);
    if (file.size() > First + Last) {
        file.seek(file.size() - Last);
        text += "\n[... cut ...]\n";
    }
    text += file.readAll();
    return WithoutName(std::move(text));
}

/// A settings file without its secrets, nor lines that name a person.
QByteArray SettingsText(const QString& path) {
    QFile file{path};
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    QByteArray kept;
    for (const QByteArray& line : file.readAll().split('\n')) {
        const QByteArray name = line.left(line.indexOf('=')).toLower();
        const bool hidden = std::ranges::any_of(
            std::array{"token", "username", "password", "nickname", "serial", "email", "recent",
                       "room_", "ip", "address", "account"},
            [&](const char* word) {
                return std::string_view{word} == "ip" ? name.endsWith("ip") || name.endsWith("_ip")
                                                      : name.contains(word);
            });
        if (!hidden) {
            kept += line + '\n';
        }
    }
    return WithoutName(std::move(kept));
}
} // Anonymous namespace

/// The code a friend has sent, when it is what was copied last.
static QString CopiedCode() {
    const QString text = QGuiApplication::clipboard()->text().trimmed();
    static const QRegularExpression brief{QStringLiteral("^[0-9A-Za-z]{4}-[0-9A-Za-z]{4}$")};
    return text.size() <= 24 && (brief.match(text).hasMatch() ||
                                 OnlineCode::From(text.toStdString()))
               ? text
               : QString{};
}

void HomeMenus::Say(const QString& title, const QString& text) {
    if (notice == nullptr) {
        notice = new PadNotice{view};
    }
    notice->Say(title, text);
}

/// The games with several players on one console, but no local wireless mode: a room is of no use to
/// them, one screen for all is. (Without the first digits, which tell a console's edition, and the
/// last ones, the parts of a game.)
static bool OneScreenOnly(u64 program_id) {
    constexpr std::array<u64, 3> games{
        0x965017338000, // Super Mario Party Jamboree
        0x74A01BF12000, // Donkey Kong Bananza
        0x4D300C5AE000, // Kirby and the Forgotten Land
    };
    return std::ranges::find(games, program_id & 0x0000'FFFF'FFFF'F000ULL) != games.end();
}

void HomeMenus::NoticeOnline(bool nintendo_asked) {
    const u64 game = hooks.running();
    if (game == 0) {
        told_game = 0;
        return;
    }
    const auto advise = [this](const QString& title, const QString& text) {
        if (notice == nullptr) {
            notice = new PadNotice{view};
        }
        notice->Advise(title, text);
    };
    const bool in_room = online->Now() == Online::State::Hosting ||
                         online->Now() == Online::State::Joined;
    if (nintendo_asked) {
        advise(L("Nintendo's servers can't be reached", "Serveurs de Nintendo inaccessibles"),
               (OneScreenOnly(game)
                    ? L("Go back. To play this game with friends: Home, Play with others, Share my "
                        "game.",
                        "Revenez en arrière. Pour jouer à ce jeu avec vos amis : Home, Jouer à "
                        "plusieurs, Partager ma partie.")
                : in_room
                    ? L("Go back, then choose the game's local wireless mode.",
                        "Revenez en arrière, puis choisissez le mode sans fil local du jeu.")
                    : L("Go back. To play with friends: Home, Play with others, Open a room, then "
                        "the game's local wireless mode.",
                        "Revenez en arrière. Pour jouer avec vos amis : Home, Jouer à plusieurs, "
                        "Ouvrir un salon, puis le mode sans fil local du jeu.")) +
                   L(" If the game asks the same question again, answer no; if it keeps waiting, "
                     "close it from Home.",
                     " Si le jeu repose la même question, répondez Non ; s'il reste en attente, "
                     "fermez-le depuis Home."));
    } else if (in_room && OneScreenOnly(game) && told_game != game) {
        told_game = game;
        advise(L("This game is played on one screen", "Ce jeu se joue sur un seul écran"),
               L("Its players share one console, even if its menu says local wireless. The one who "
                 "hosts: Home, Play with others, Share my game.",
                 "Il se joue à plusieurs sur une même console, même si son menu parle de sans fil "
                 "local. Celui qui reçoit : Home, Jouer à plusieurs, Partager ma partie."));
    }
}

void HomeMenus::ShareInstead() {
    online->Leave();
    share->Host(false);
    AgainOnline();
}

void HomeMenus::OpenOnline() {
    hub->SetName(UserName());
    hub->Refresh();
    view->Open({
        .title = L("Play with others", "Jouer à plusieurs"),
        .rows = [this] { return share->Now() == Share::State::Off ? OnlineRows() : ShareRows(); },
    });
}

void HomeMenus::AgainOnline() {
    view->ClosePage();
    OpenOnline();
}

void HomeMenus::JoinCode(const QString& text) {
    const auto letters = std::ranges::count_if(
        text, [](QChar letter) { return letter.isLetterOrNumber(); });
    if (hub->Available() && letters == 8) {
        return JoinTarget({.code = text});
    }
    const auto code = OnlineCode::From(text.toStdString());
    if (code && Share::IsShare(*code)) {
        share->Join(text, UserName());
    } else { // Says what is wrong with it too
        online->Join(text, UserName());
    }
}

void HomeMenus::HoldForGuest(int player, const QString& name, bool in) {
    in ? void(guest_players.insert(player)) : void(guest_players.erase(player));
    if (notice == nullptr) {
        notice = new PadNotice{view};
    }
    notice->Show(player, in ? name : L("%1 has left", "%1 est parti").arg(name));
}

/// The code of a room or of a shared game, to send to the friends.
static HomeView::Row CodeRow(HomeView* view, const QString& code) {
    return {.title = code.isEmpty() ? L("Opening the way…", "Ouverture du passage…") : code,
            .detail = code.isEmpty()
                          ? QString{}
                      : code.size() < 12
                          ? L("Your code. Choose it to copy it, then send it to your friends.",
                              "Votre code. Choisissez-le pour le copier, puis envoyez-le à vos "
                              "amis.")
                          : L("Your code. Choose it to copy it, then send it to your friends. It "
                              "stays the same next time.",
                              "Votre code. Choisissez-le pour le copier, puis envoyez-le à vos "
                              "amis. Il reste le même la prochaine fois."),
            .act =
                [view, code] {
                    if (code.isEmpty()) {
                        return;
                    }
                    QGuiApplication::clipboard()->setText(code);
                    view->Ask(L("Code copied", "Code copié"),
                              L("Paste it in a message to your friends.",
                                "Collez-le dans un message à vos amis."),
                              {QStringLiteral("OK")}, 0, [view](int) { view->EndAsking(); });
                },
            .main = true};
}

/// The same where friends come by the list: only for somebody who isn't one.
HomeMenus::Row HomeMenus::OtherCodeRow(const QString& code) {
    return {.title = L("Code: %1", "Code : %1").arg(code),
            .detail = L("For somebody who isn't among your friends. Choose it to copy it.",
                        "Pour quelqu'un qui n'est pas dans vos amis. Choisissez-le pour le "
                        "copier."),
            .act = [this, code] {
                QGuiApplication::clipboard()->setText(code);
                Say(L("Code", "Code"), L("Copied", "Copié"));
            }};
}

std::vector<HomeMenus::Row> HomeMenus::ShareRows() {
    using State = Share::State;
    std::vector<Row> rows;
    if (share->Now() == State::Joining || share->Now() == State::Joined) {
        rows.push_back({.title = L("Looking for the game…", "Recherche de la partie…"),
                        .off = true});
        rows.push_back({.title = L("Give up", "Abandonner"), .act = [this] { share->Leave(); }});
        return rows;
    }
    const bool by_friends = hub->Connected();
    if (!by_friends || share->Code().isEmpty()) {
        rows.push_back(CodeRow(view, share->Code()));
    } else {
        for (Row& row : InviteRows()) {
            rows.push_back(std::move(row));
        }
    }
    if (!share->Warning().isEmpty()) {
        rows.push_back({.title = share->Warning(), .heading = true, .note = true});
    }
    const auto players = share->Players();
    rows.push_back({.title = L("Players", "Joueurs"), .heading = true});
    rows.push_back({.title = L("%1 (you)", "%1 (vous)").arg(UserName()),
                    .detail = L("Controller 1", "Manette 1"),
                    .off = true});
    for (const Share::Player& each : players) {
        rows.push_back({.title = each.name,
                        .detail = L("Controller %1, %2 ms away", "Manette %1, à %2 ms")
                                      .arg(each.player + 1)
                                      .arg(each.ping),
                        .act = [this, each] {
                            AskPutOut(each.name, [this, each] { share->PutOut(each.player); });
                        }});
    }
    rows.push_back({.title = L("Start the game and choose its mode for several players on one "
                               "console. Leave its window visible: it is what your friends see.",
                               "Lancez le jeu et choisissez son mode à plusieurs sur une même "
                               "console. Laissez sa fenêtre visible : c'est ce que voient vos "
                               "amis."),
                    .heading = true,
                    .note = true});
    if (by_friends && !share->Code().isEmpty()) {
        rows.push_back(OtherCodeRow(share->Code()));
    }
    rows.push_back({.title = L("Stop sharing", "Arrêter le partage"), .act = [this] {
                        share->Leave();
                        AgainOnline();
                    }});
    return rows;
}

std::vector<HomeMenus::Row> HomeMenus::OnlineRows() {
    using State = Online::State;
    std::vector<Row> rows;
    if (online->Now() == State::Off) {
        if (hub->Available()) {
            for (Row& row : HubRows()) {
                rows.push_back(std::move(row));
            }
        }
        rows.push_back({.title = L("On the same screen", "Sur le même écran"), .heading = true});
        rows.push_back({.title = L("Share my game", "Partager ma partie"),
                        .detail = L("As on one console: your friends see your game and hold "
                                    "controllers 2 to 4. They don't need to have it.",
                                    "Comme sur une seule console : vos amis voient votre jeu et "
                                    "tiennent les manettes 2 à 4. Eux n'ont pas besoin du jeu."),
                        .act =
                            [this] {
                                AskWho([this](bool open) {
                                    share->Host(open);
                                    AgainOnline();
                                });
                            },
                        .main = !hub->Available()});
        rows.push_back({.title = L("Each on their own screen", "Chacun sur son écran"),
                        .heading = true});
        rows.push_back({.title = L("Open a room", "Ouvrir un salon"),
                        .detail = L("For the games with a local wireless mode, which then works "
                                    "over the internet. Each player needs the game.",
                                    "Pour les jeux qui ont un mode sans fil local, qui passe alors "
                                    "par internet. Chacun doit avoir le jeu."),
                        .act = [this] { AskRoom(); }});
        rows.push_back({.title = L("Other ways to join", "Autres façons de rejoindre"),
                        .heading = true});
        if (hub->Connected()) {
            const auto count = hub->Rooms().size();
            rows.push_back({.title = L("Public rooms", "Salons publics"),
                            .detail = count == 0   ? L("None at the moment.", "Aucun pour l'instant.")
                                      : count == 1 ? L("One room open.", "Un salon ouvert.")
                                                   : L("%1 rooms open.", "%1 salons ouverts.")
                                                         .arg(count),
                            .act = [this] { OpenPublic(); }});
        }
        rows.push_back({.title = L("With a code", "Avec un code"),
                        .detail = L("Of a shared game or of a room.",
                                    "D'une partie partagée ou d'un salon."),
                        .act = [this] {
                            view->AskText(L("The code", "Le code"), CopiedCode(), 24,
                                          [this](const QString& code) { JoinCode(code); });
                        }});
        if (hub->Available()) {
            if (hub->Enabled()) {
                rows.push_back({.title = L("Disconnect", "Se déconnecter"),
                                .detail = L("Your friends no longer see you.",
                                            "Vos amis ne vous voient plus."),
                                .act = [this] {
                                    hub->Enable(false);
                                    view->Reload();
                                }});
            }
            return rows;
        }
        for (const Online::Friend& each : online->Friends()) {
            rows.push_back({.title = each.name,
                            .detail = each.last == 0
                                          ? L("Never played together", "Jamais joué ensemble")
                                          : L("Last time: %1", "Dernière fois : %1")
                                                .arg(QLocale{}.toString(
                                                    QDateTime::fromSecsSinceEpoch(each.last).date(),
                                                    QLocale::ShortFormat)),
                            .act = [this, code = each.code] { OpenFriend(code); }});
        }
        rows.push_back({.title = L("Add a friend", "Ajouter un ami"),
                        .detail = L("With the code of their room.", "Avec le code de son salon."),
                        .act = [this] { AskFriend({}); }});
        return rows;
    }
    const bool hosting = online->Now() == State::Hosting || online->Now() == State::Opening;
    const bool by_friends = hub->Connected() && !online->Code().isEmpty();
    if (hosting) {
        if (hooks.running() != 0 && OneScreenOnly(hooks.running())) {
            rows.push_back({.title = L("Share my game", "Partager ma partie"),
                            .detail = L("This game is played by several on one console. Your "
                                        "friends then join you again.",
                                        "Ce jeu se joue à plusieurs sur une même console. Vos amis "
                                        "vous rejoignent ensuite à nouveau."),
                            .act = [this] { ShareInstead(); },
                            .main = true});
        }
        if (by_friends) {
            for (Row& row : InviteRows()) {
                rows.push_back(std::move(row));
            }
        } else {
            rows.push_back(CodeRow(view, online->Code()));
        }
        if (!online->Warning().isEmpty()) {
            rows.push_back({.title = online->Warning(), .heading = true, .note = true});
        }
    } else if (online->Now() == State::Joining) {
        rows.push_back({.title = L("Looking for the room…", "Recherche du salon…"), .off = true});
    }
    const std::vector<Online::Member> members = online->Members();
    if (!members.empty()) {
        rows.push_back({.title = L("Players", "Joueurs"), .heading = true});
    }
    for (const Online::Member& each : members) {
        const HomeView::Game* const game = view->Find(each.program_id);
        const bool same = game != nullptr && !each.me && hooks.running() == 0;
        // Two versions of a game don't see each other in local wireless.
        const auto mine = std::ranges::find(members, true, &Online::Member::me);
        const bool other_version = !each.me && mine != members.end() && each.program_id != 0 &&
                                   mine->program_id == each.program_id &&
                                   !mine->version.isEmpty() && !each.version.isEmpty() &&
                                   mine->version != each.version;
        const bool can_go = hosting && !each.me;
        rows.push_back(
            {.title = each.me ? L("%1 (you)", "%1 (vous)").arg(each.name) : each.name,
             .detail = other_version ? L("Version %1 of the game, you have %2: the same is needed.",
                                         "Version %1 du jeu, vous avez la %2 : il faut la même.")
                                           .arg(each.version, mine->version)
                       : each.game.isEmpty() ? L("On the home screen", "Sur l'accueil")
                       : same              ? L("Plays %1. Choose to start it too.",
                                               "Joue à %1. Choisissez pour le lancer aussi.")
                                      .arg(each.game)
                                           : L("Plays %1", "Joue à %1").arg(each.game),
             .act = same ? std::function<void()>{[this, copy = *game] {
                 hooks.play(copy.path, copy.program_id);
             }}
                    : can_go
                        ? std::function<void()>{[this, name = each.name] {
                              AskPutOut(name, [this, name] { online->PutOut(name); });
                          }}
                        : std::function<void()>{},
             .off = !same && !can_go});
    }
    if (members.size() > 1) {
        rows.push_back({.title = L("Send a message", "Envoyer un message"),
                        .detail = L("Ready-made, to all the players.",
                                    "Tout prêt, à tous les joueurs."),
                        .act = [this] { OpenPhrases(); }});
    }
    if (online->Now() == State::Joined || online->Now() == State::Hosting) {
        rows.push_back({.title = L("Start the game, then choose its local wireless mode: the others "
                                   "show up as if they were beside you.",
                                   "Lancez le jeu, puis choisissez son mode sans fil local : les "
                                   "autres apparaissent comme s'ils étaient à côté de vous."),
                        .heading = true,
                        .note = true});
    }
    if (hosting && by_friends) {
        rows.push_back(OtherCodeRow(online->Code()));
    }
    if (online->Now() == State::Joined && !hub->Available() &&
        std::ranges::none_of(online->Friends(), [&](const Online::Friend& each) {
            return each.code == online->Code();
        })) {
        rows.push_back({.title = L("Keep this room among the friends",
                                   "Garder ce salon dans les amis"),
                        .act = [this] { AskFriend(online->Code()); }});
    }
    rows.push_back({.title = hosting ? L("Close the room", "Fermer le salon")
                                     : L("Leave", "Quitter le salon"),
                    .act = [this] {
                        online->Leave();
                        AgainOnline();
                    }});
    return rows;
}

void HomeMenus::AskRoom() {
    const auto open_room = [this] {
        AskWho([this](bool open) {
            online->Host(UserName(), open);
            AgainOnline();
        });
    };
    if (hooks.running() == 0 || !OneScreenOnly(hooks.running())) {
        return open_room();
    }
    view->Ask(L("This game is played on one screen", "Ce jeu se joue sur un seul écran"),
              L("Its players share one console, so a room is of no use to it. Share your game "
                "instead: your friends see it and hold the other controllers.",
                "Il se joue à plusieurs sur une même console : un salon ne lui sert à rien. "
                "Partagez plutôt votre partie : vos amis la voient et tiennent les autres "
                "manettes."),
              {L("Share my game", "Partager ma partie"), L("Open a room", "Ouvrir un salon"),
               L("Cancel", "Annuler")},
              0, [this, open_room](int answer) {
                  view->EndAsking();
                  if (answer == 0) {
                      AskWho([this](bool open) {
                          share->Host(open);
                          AgainOnline();
                      });
                  } else if (answer == 1) {
                      open_room();
                  }
              });
}

void HomeMenus::AskWho(std::function<void(bool open)> host) {
    if (!hub->Connected()) {
        return host(false);
    }
    view->Ask(L("Who can come?", "Qui peut venir ?"),
              L("Private: your friends, and those you give the code to.\n\nPublic: anybody, from the "
                "list of rooms, where your name and the game are shown.",
                "Privé : vos amis, et ceux à qui vous donnez le code.\n\nPublic : tout le monde, "
                "depuis la liste des salons, où l'on voit votre pseudo et le jeu."),
              {L("Private", "Privé"), L("Public", "Public"), L("Cancel", "Annuler")}, 0,
              [this, host = std::move(host)](int answer) {
                  view->EndAsking();
                  if (answer == 0 || answer == 1) {
                      host(answer == 1);
                  }
              });
}

void HomeMenus::JoinTarget(const Hub::Target& target) {
    if (share->Now() != Share::State::Off || online->Now() != Online::State::Off) {
        return;
    }
    hub->Look(target, std::nullopt, std::nullopt, [this, target](const Hub::Found& found) {
        if (found.error.isEmpty()) {
            if (found.kind == Hub::Kind::Share) {
                share->JoinThrough(target, UserName());
            } else {
                online->JoinThrough(target, UserName());
            }
            return;
        }
        play_next.reset();
        view->Ask(L("Play with others", "Jouer à plusieurs"),
                  found.error == QStringLiteral("full")
                      ? L("The room is full.", "Le salon est complet.")
                  : found.error == QStringLiteral("nobody")
                      ? L("There is no such room: it is closed, or the code is wrong.",
                          "Ce salon n'existe pas : il est fermé, ou le code est faux.")
                      : L("The server of the rooms doesn't answer.",
                          "Le serveur des salons ne répond pas."),
                  {QStringLiteral("OK")}, 0, [this](int) { view->EndAsking(); });
    });
}

QString HomeMenus::Doing(const Hub::Friend& who) const {
    if (!who.online) {
        return L("Not connected", "Pas connecté");
    }
    const QString game = who.game.program_id != 0
                             ? L("Plays %1", "Joue à %1").arg(who.game.title)
                             : L("On the home screen", "Sur l'accueil");
    return who.in_room ? L("%1 · room open, %2 of %3", "%1 · salon ouvert, %2 sur %3")
                             .arg(game)
                             .arg(who.players)
                             .arg(who.most)
                       : game;
}

std::vector<HomeMenus::Row> HomeMenus::HubRows() {
    std::vector<Row> rows;
    if (!hub->Enabled()) {
        rows.push_back({.title = L("Connect", "Se connecter"),
                        .detail = L("For the public rooms and to see your friends. They see your "
                                    "name and the game you play; nobody else does.",
                                    "Pour les salons publics et voir vos amis. Eux seuls voient "
                                    "votre pseudo et le jeu auquel vous jouez."),
                        .act = [this] {
                            hub->Enable(true);
                            view->Reload();
                        },
                        .main = true});
        return rows;
    }
    rows.push_back({.title = L("Friends", "Amis"), .heading = true});
    if (!hub->Connected()) {
        rows.push_back({.title = L("The server of the rooms doesn't answer yet…",
                                   "Le serveur des salons ne répond pas encore…"),
                        .heading = true,
                        .note = true});
    }
    for (const Hub::Known& each : hub->Invitations()) {
        rows.push_back({.title = L("%1 invites you", "%1 vous invite").arg(each.name),
                        .detail = each.game.title,
                        .act = [this, id = each.id] {
                            hub->Forget(id);
                            JoinTarget({.host = id});
                        },
                        .main = true});
    }
    for (const Hub::Known& each : hub->Asking()) {
        rows.push_back({.title = L("%1 wants to be your friend", "%1 veut être votre ami")
                                     .arg(each.name),
                        .act = [this, each] { AskKnown(each.id, each.name); },
                        .main = true});
    }
    std::vector<Hub::Friend> friends = hub->Friends();
    std::ranges::stable_sort(friends, [](const Hub::Friend& a, const Hub::Friend& b) {
        return a.online != b.online ? a.online : a.in_room && !b.in_room;
    });
    for (const Hub::Friend& each : friends) {
        rows.push_back({.title = each.name.isEmpty() ? Hub::Spaced(each.id) : each.name,
                        .detail = Doing(each),
                        .act = [this, id = each.id] { OpenKnown(id); },
                        .main = each.online && each.in_room});
    }
    rows.push_back({.title = L("Add a friend", "Ajouter un ami"),
                    .detail = L("With their friend code.", "Avec son code ami."),
                    .act = [this] {
                        view->AskText(L("The friend code", "Le code ami"), {}, 16,
                                      [this](const QString& code) {
                                          if (std::ranges::count_if(code, [](QChar letter) {
                                                  return letter.isLetterOrNumber();
                                              }) !=
                                              12) {
                                              return view->Ask(
                                                  L("Add a friend", "Ajouter un ami"),
                                                  L("A friend code has 12 letters or numbers.",
                                                    "Un code ami compte 12 lettres ou chiffres."),
                                                  {QStringLiteral("OK")}, 0,
                                                  [this](int) { view->EndAsking(); });
                                          }
                                          hub->Add(code, {});
                                      });
                    }});
    rows.push_back({.title = L("Your friend code: %1", "Votre code ami : %1").arg(hub->Id()),
                    .detail = L("Choose it to copy it.", "Choisissez-le pour le copier."),
                    .act = [this] {
                        QGuiApplication::clipboard()->setText(hub->Id());
                        Say(L("Friend code", "Code ami"), L("Copied", "Copié"));
                    }});
    return rows;
}

std::vector<HomeMenus::Row> HomeMenus::InviteRows() {
    std::vector<Row> rows;
    if (!hub->Connected()) {
        return rows;
    }
    if (hub->IsPublic()) {
        rows.push_back({.title = L("This room is in the public list.",
                                   "Ce salon est dans la liste publique."),
                        .heading = true,
                        .note = true});
    }
    for (const Hub::Friend& each : hub->Friends()) {
        if (each.online) {
            rows.push_back({.title = L("Invite %1", "Inviter %1").arg(each.name),
                            .detail = Doing(each),
                            .act = [this, id = each.id, name = each.name] {
                                hub->Invite(id);
                                Say(name, L("Invitation sent", "Invitation envoyée"));
                            }});
        }
    }
    return rows;
}

void HomeMenus::OpenPhrases() {
    view->Open({
        .title = L("Send a message", "Envoyer un message"),
        .rows =
            [this] {
                std::vector<Row> rows;
                const QStringList phrases = Online::Phrases();
                for (int i = 0; i < phrases.size(); ++i) {
                    rows.push_back({.title = phrases[i], .act = [this, i] {
                                        online->Speak(i);
                                        view->ClosePage();
                                        Say(L("Message sent", "Message envoyé"),
                                            Online::Phrases()[i]);
                                    }});
                }
                return rows;
            },
    });
}

void HomeMenus::AskPutOut(const QString& name, std::function<void()> put_out) {
    view->Ask(name,
              L("Put this player out? They can't come back before you open again.",
                "Faire sortir ce joueur ? Il ne pourra pas revenir avant votre prochaine "
                "ouverture."),
              {L("Cancel", "Annuler"), L("Put out", "Faire sortir")}, 0,
              [this, put_out = std::move(put_out)](int answer) {
                  view->EndAsking();
                  if (answer == 1) {
                      put_out();
                  }
              });
}

void HomeMenus::HostAndPlay(const HomeView::Game& game, bool open) {
    play_next = game;
    if (OneScreenOnly(game.program_id)) {
        share->Host(open);
    } else {
        online->Host(UserName(), open);
    }
    FollowRoom(false);
}

void HomeMenus::FollowRoom(bool failed) {
    if (!play_next) {
        return;
    }
    const auto room = online->Now();
    const auto shared = share->Now();
    if (failed) {
        play_next.reset();
    } else if (shared == Share::State::Joined) { // The host's game is the one
        play_next.reset();
    } else if (room == Online::State::Joined || room == Online::State::Hosting ||
               shared == Share::State::Hosting) {
        const HomeView::Game game = *std::exchange(play_next, std::nullopt);
        if (hooks.running() == 0) {
            hooks.play(game.path, game.program_id);
        }
    }
}

void HomeMenus::FindPlayers(const HomeView::Game& game) {
    if (!hub->Connected()) {
        return OpenOnline();
    }
    hub->Refresh();
    view->SetMessage(L("Looking for players…", "Recherche de joueurs…"));
    QTimer::singleShot(1200, this, [this, game] {
        view->SetMessage({});
        const bool one_screen = OneScreenOnly(game.program_id);
        std::vector<Hub::Room> rooms = hub->Rooms();
        std::erase_if(rooms, [&](const Hub::Room& each) {
            return each.game.program_id >> 16 != game.program_id >> 16 ||
                   each.players >= each.most ||
                   (each.kind == Hub::Kind::Share) != one_screen;
        });
        if (rooms.empty()) {
            view->Ask(game.title,
                      L("No public room for this game at the moment.\n\nOpen one? Public: anybody "
                        "sees it in the list. Private: only your friends.",
                        "Aucun salon public pour ce jeu en ce moment.\n\nEn ouvrir un ? Public : "
                        "tout le monde le voit dans la liste. Privé : seulement vos amis."),
                      {L("Public", "Public"), L("Private", "Privé"), L("Cancel", "Annuler")}, 0,
                      [this, game](int answer) {
                          view->EndAsking();
                          if (answer == 0 || answer == 1) {
                              HostAndPlay(game, answer == 0);
                          }
                      });
            return;
        }
        // The fullest that still has room: the game starts sooner there.
        const Hub::Room room = *std::ranges::max_element(rooms, {}, &Hub::Room::players);
        view->Ask(game.title,
                  L("%1's room is open: %2 of %3 players.", "Le salon de %1 est ouvert : %2 "
                                                            "joueurs sur %3.")
                      .arg(room.name)
                      .arg(room.players)
                      .arg(room.most),
                  {L("Join", "Rejoindre"), L("Open mine", "Ouvrir le mien"),
                   L("Cancel", "Annuler")},
                  0, [this, game, room](int answer) {
                      view->EndAsking();
                      if (answer == 0) {
                          play_next = game;
                          JoinTarget({.host = room.host});
                      } else if (answer == 1) {
                          HostAndPlay(game, true);
                      }
                  });
    });
}

void HomeMenus::OpenPublic() {
    hub->Refresh();
    public_shown = true;
    if (!public_again.isActive()) {
        public_again.disconnect();
        connect(&public_again, &QTimer::timeout, this, [this] {
            if (std::exchange(public_shown, false) && view->isVisible()) {
                hub->Refresh(); // Its answer shows the page again, which says that it is there.
            } else {
                public_again.stop();
            }
        });
        public_again.start(10'000);
    }
    view->Open({
        .title = L("Public rooms", "Salons publics"),
        .rows =
            [this] {
                std::vector<Row> rows;
                public_shown = true;
                rows.push_back({.title = L("Look again", "Actualiser"),
                                .act = [this] { hub->Refresh(); }});
                // Those this player can join as they are, first.
                std::vector<Hub::Room> rooms = hub->Rooms();
                const auto ready = [this](const Hub::Room& room) {
                    return room.players < room.most &&
                           (room.kind == Hub::Kind::Share ||
                            view->Find(room.game.program_id) != nullptr);
                };
                std::ranges::stable_sort(rooms, [&](const auto& a, const auto& b) {
                    return ready(a) && !ready(b);
                });
                for (const Hub::Room& each : rooms) {
                    const bool shared = each.kind == Hub::Kind::Share;
                    const QString what =
                        shared ? L("one screen for all", "même écran")
                        : view->Find(each.game.program_id) != nullptr
                            ? L("you have the game", "vous avez le jeu")
                        : each.game.program_id == 0 ? L("each with the game", "chacun avec le jeu")
                                                    : L("you don't have the game",
                                                        "vous n'avez pas le jeu");
                    rows.push_back(
                        {.title = each.game.title.isEmpty() ? L("No game yet", "Pas encore de jeu")
                                                            : each.game.title,
                         .detail = L("%1 · %2 of %3 players · %4", "%1 · %2 joueurs sur %3 · %4")
                                       .arg(each.name)
                                       .arg(each.players)
                                       .arg(each.most)
                                       .arg(what),
                         .act =
                             [this, host = each.host] {
                                 view->ClosePage();
                                 JoinTarget({.host = host});
                             },
                         .off = each.players >= each.most});
                }
                if (rooms.empty()) {
                    rows.push_back({.title = L("No public room is open. Open one: it shows up here "
                                               "at the others'.",
                                               "Aucun salon public n'est ouvert. Ouvrez-en un : il "
                                               "apparaîtra ici chez les autres."),
                                    .heading = true,
                                    .note = true});
                }
                return rows;
            },
    });
}

void HomeMenus::AskKnown(const QString& id, const QString& name) {
    view->Ask(L("%1 wants to be your friend", "%1 veut être votre ami").arg(name),
              L("You will see each other's name and game, and can join each other.",
                "Vous verrez chacun le pseudo et le jeu de l'autre, et pourrez vous rejoindre."),
              {L("Accept", "Accepter"), L("Refuse", "Refuser"), L("Later", "Plus tard")}, 0,
              [this, id, name](int answer) {
                  view->EndAsking();
                  if (answer == 0) {
                      hub->Add(id, name);
                  } else if (answer == 1) {
                      hub->Refuse(id);
                  }
              });
}

void HomeMenus::OpenKnown(const QString& id) {
    const auto find = [this, id]() -> const Hub::Friend* {
        const auto& all = hub->Friends();
        const auto it = std::ranges::find(all, id, &Hub::Friend::id);
        return it == all.end() ? nullptr : &*it;
    };
    const Hub::Friend* const chosen = find();
    if (chosen == nullptr) {
        return;
    }
    view->Open({
        .title = chosen->name.isEmpty() ? Hub::Spaced(id) : chosen->name,
        .facts = {{L("Friend code", "Code ami"), Hub::Spaced(id)}},
        .rows =
            [this, id, find] {
                const Hub::Friend* const now = find();
                const bool room = now != nullptr && now->online && now->in_room;
                return std::vector<Row>{
                    {.title = L("Join", "Rejoindre"),
                     .detail = now != nullptr ? Doing(*now) : QString{},
                     .act =
                         [this, id] {
                             view->ClosePage();
                             JoinTarget({.host = id});
                         },
                     .main = room,
                     .off = !room},
                    {.title = L("Take off the friends", "Retirer des amis"),
                     .act =
                         [this, id] {
                             view->ClosePage();
                             hub->Remove(id);
                         }},
                };
            },
    });
}

void HomeMenus::AskFriend(const QString& known) {
    const auto name = [this](const QString& code) {
        if (!OnlineCode::From(code.toStdString())) {
            return online->KeepFriend(code, {}); // Says what is wrong
        }
        view->AskText(L("Your friend's name", "Le nom de votre ami"), {}, 20,
                      [this, code](const QString& text) {
                          online->KeepFriend(code, text.trimmed().isEmpty() ? L("Friend", "Ami")
                                                                          : text.trimmed());
                          view->Reload();
                      });
    };
    if (!known.isEmpty()) {
        return name(known);
    }
    view->AskText(L("The code of your friend's room", "Le code du salon de votre ami"), CopiedCode(), 24,
                  name);
}

void HomeMenus::OpenFriend(const QString& code) {
    const auto find = [this, code]() -> const Online::Friend* {
        const auto& all = online->Friends();
        const auto it = std::ranges::find(all, code, &Online::Friend::code);
        return it == all.end() ? nullptr : &*it;
    };
    const Online::Friend* const chosen = find();
    if (chosen == nullptr) {
        return;
    }
    view->Open({
        .title = chosen->name,
        .facts = {{L("Code", "Code"), chosen->code}},
        .rows =
            [this, code] {
                return std::vector<Row>{
                    {.title = L("Join", "Rejoindre"),
                     .detail = L("When their room is open.", "Quand son salon est ouvert."),
                     .act =
                         [this, code] {
                             view->ClosePage();
                             JoinCode(code);
                         },
                     .main = true},
                    {.title = L("New code", "Nouveau code"),
                     .detail = L("After their address has changed.",
                                 "Quand son adresse internet a changé."),
                     .act =
                         [this] {
                             view->ClosePage();
                             AskFriend({});
                         }},
                    {.title = L("Take off the friends", "Retirer des amis"),
                     .act =
                         [this, code] {
                             view->ClosePage();
                             online->ForgetFriend(code);
                         }},
                };
            },
    });
}

void HomeMenus::MakeReport() {
    using Common::FS::EdenPath;
    const auto folder = [](EdenPath path) {
        return QString::fromStdString(Common::FS::GetEdenPathString(path));
    };
    view->SetMessage(L("Making the report…", "Création du rapport…"));
    QTimer::singleShot(30, this, [this, folder] {
        view->repaint();
        const QTemporaryDir work;
        const auto put = [&work](const QString& name, const QByteArray& text) {
            if (text.isEmpty()) {
                return;
            }
            const QString path = work.filePath(name);
            QDir{}.mkpath(QFileInfo{path}.absolutePath());
            if (QFile file{path}; file.open(QIODevice::WriteOnly)) {
                file.write(text);
            }
        };
        put(QStringLiteral("ordinateur.txt"), ComputerText().toUtf8());
        const QDir logs{folder(EdenPath::LogDir)};
        for (const char* const name : {"eden_log.txt", "eden_log.txt.old.txt", "eden_log.txt.old2.txt",
                                     "eden_log.txt.old3.txt", "eden_log.txt.old4.txt",
                                     "eden_log.txt.old5.txt", "crash.txt", "hang_report.txt"}) {
            put(QString::fromUtf8(name), LogText(logs.filePath(QString::fromUtf8(name))));
        }
        const QDir config{folder(EdenPath::ConfigDir)};
        put(QStringLiteral("reglages/qt-config.ini"),
            SettingsText(config.filePath(QStringLiteral("qt-config.ini"))));
        const QDir custom{config.filePath(QStringLiteral("custom"))};
        for (const QString& name : custom.entryList({QStringLiteral("*.ini")}, QDir::Files)) {
            put(QStringLiteral("reglages/custom/") + name, SettingsText(custom.filePath(name)));
        }
        put(QStringLiteral("reglages/nx2_switches.txt"),
            SettingsText(QDir{folder(EdenPath::EdenDir)}.filePath(QStringLiteral("nx2_switches.txt"))));

        QString desk = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
        if (desk.isEmpty() || !QFileInfo{desk}.isWritable()) {
            desk = logs.absolutePath();
        }
        const QString path = QDir{desk}.filePath(
            QStringLiteral("Rapport Eglantine %1.zip")
                .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH-mm"))));
        const bool made = work.isValid() && QtCommon::Compress::ZipFolder(path, work.path());
        LOG_INFO(Frontend, "Report made: {}", made);
        view->SetMessage({});
        view->Ask(L("Report", "Rapport"),
                  made ? L("The report is on the desktop: %1", "Le rapport est sur le bureau : %1")
                             .arg(QFileInfo{path}.fileName())
                       : L("The report could not be written.", "Le rapport n'a pas pu être écrit."),
                  {QStringLiteral("OK")}, 0, [this](int) { view->EndAsking(); });
    });
}

HomeView::Row HomeMenus::FrameRateRow(bool own) {
    using namespace Common::FrameRateModes;
    const u64 title = own ? settings_title : hooks.running();
    auto& setting = Settings::values.nx2_frame_rate;
    Choices choices{{0, L("The game's own", "Celles du jeu")}};
    for (const u32 mode : Modes) {
        // For all the games: only what some were measured with.
        if (mode != Game && (title == 0 ? mode == Thirty : hooks.offers_rate(title, mode))) {
            choices.emplace_back(mode, QString::number(mode));
        }
    }
    const u32 now = setting.GetValue();
    const bool chosen = now != Game && !(own && setting.UsingGlobal());
    using Patch = Hooks::RatePatch;
    const Patch patch = title != 0 && chosen ? hooks.rate_patch(title) : Patch::Unknown;
    const QString detail =
        title == 0      ? L("Only used by the games measured to keep their speed with it.",
                            "Ne sert qu'aux jeux dont la vitesse a été vérifiée avec.")
        : AtLoad(title) ? L("The game keeps its speed. Counts from its next start.",
                            "Le jeu garde sa vitesse. Compte à partir du prochain lancement.")
        : !chosen       ? L("The emulation keeps its speed whatever is chosen.",
                            "La vitesse de l'émulation ne change jamais.")
        : hooks.rate_has_addon(title, now)
            ? L("With the add-on made for it. Counts from the next start.",
                "Avec l'add-on prévu pour. Compte à partir du prochain lancement.")
        : patch == Patch::InUse
            ? L("The game keeps its speed: patch made for it (FPSLocker).",
                "Le jeu garde sa vitesse : correctif fait pour lui (FPSLocker).")
        : patch == Patch::There
            ? L("A patch made for this game keeps its speed (FPSLocker). Counts from the next "
                "start.",
                "Un correctif fait pour ce jeu garde sa vitesse (FPSLocker). Compte à partir du "
                "prochain lancement.")
        : KeepsSpeed(title, now)
            ? L("The game keeps its speed.", "Le jeu garde sa vitesse.")
        : patch == Patch::Looking
            ? L("Looking for a patch that keeps the game's speed…",
                "Recherche d'un correctif qui garde la vitesse du jeu…")
        : patch == Patch::OtherVersion
            ? L("A patch exists, but not for this version of the game: it may run faster or "
                "slower.",
                "Un correctif existe, mais pas pour cette version du jeu : il peut accélérer ou "
                "ralentir.")
        : patch == Patch::Failed
            ? L("The patches could not be looked for (no Internet?): the game may run faster or "
                "slower.",
                "Les correctifs n'ont pas pu être cherchés (pas d'Internet ?) : le jeu peut "
                "accélérer ou ralentir.")
            : L("To be tried: if the game runs faster or slower, take its own again, or add a "
                "\"%1 FPS\" add-on.",
                "À essayer : si le jeu accélère ou ralentit, remettez « Celles du jeu », ou ajoutez "
                "un add-on « %1 FPS ».")
                  .arg(now);
    Row row = Choice(setting, L("Frames a second", "Images par seconde"), detail, choices, own);
    if (title != 0) {
        row.step = [this, title, &setting, step = std::move(row.step)](int by) {
            step(by);
            hooks.rate_chosen(title, setting.GetValue());
        };
    }
    return row;
}

std::vector<HomeView::Row> HomeMenus::PictureRows(bool own) {
    auto& v = Settings::values;
    std::vector<Row> rows;
    if (own) {
        rows.push_back(Choice(v.use_docked_mode, L("Console mode", "Mode de la console"),
                              L("Docked is sharper, handheld is lighter.",
                                "Docké : plus net. Portable : plus léger."),
                              {{0, L("Handheld", "Portable")}, {1, L("Docked", "Docké")}}, true));
    } else {
        const bool docked = Settings::IsDockedMode();
        rows.push_back({.title = L("Console mode", "Mode de la console"),
                        .detail = L("Docked is sharper, handheld is lighter.",
                                    "Docké : plus net. Portable : plus léger."),
                        .value = docked ? L("Docked", "Docké") : L("Handheld", "Portable"),
                        .step = [this](int) { hooks.toggle_docked(); }});
    }
    if (hooks.running() != 0 && hooks.fsr_own()) {
        const bool on = hooks.fsr_on();
        rows.push_back({.title = L("FSR (sharper picture)", "FSR (image plus nette)"),
                        .detail = L("In place of the game's DLSS.", "À la place du DLSS du jeu."),
                        .step = [this, on](int) { hooks.set_fsr(!on); },
                        .check = on});
    } else {
        rows.push_back(Choice(v.nx2_screen_fsr, L("FSR for any game", "FSR pour tous les jeux"),
                              L("When the screen is larger than the game's picture. FSR 4.1: "
                                "Radeon RX 7000 and 9000, FSR 1 elsewhere. Games with a DLSS have "
                                "theirs.",
                                "Quand l'écran est plus grand que l'image du jeu. FSR 4.1 : Radeon "
                                "RX 7000 et 9000, sinon FSR 1. Les jeux à DLSS ont déjà le leur."),
                              {{0, L("Off", "Coupé")},
                               {1, L("FSR 1, light", "FSR 1, léger")},
                               {2, L("FSR 4.1, to be compared", "FSR 4.1, à comparer")}},
                              own));
    }
    rows.push_back(FrameRateRow(own));
    rows.push_back(Choice(v.anti_aliasing, L("Extra smoothing", "Lissage en plus"),
                          L("Over the game's own picture. Not useful with FSR.",
                            "Par-dessus l'image du jeu. Inutile avec le FSR."),
                          {{0, L("None", "Aucun")},
                           {1, QStringLiteral("FXAA")},
                           {2, QStringLiteral("SMAA")}},
                          own));
    rows.push_back(Choice(v.max_anisotropy, L("Textures at an angle", "Netteté des textures"),
                          L("Ground and walls seen from the side.",
                            "Sols et murs vus de biais."),
                          {{0, L("Automatic", "Automatique")},
                           {1, L("As the game asks", "Celle du jeu")},
                           {2, QStringLiteral("x2")},
                           {3, QStringLiteral("x4")},
                           {4, QStringLiteral("x8")},
                           {5, QStringLiteral("x16")}},
                          own));
    rows.push_back(Choice(v.gpu_accuracy, L("Accuracy", "Précision"),
                          L("High if effects are missing.", "Élevée si des effets manquent."),
                          {{0, L("Fast", "Rapide")}, {1, L("High", "Élevée")}}, own));
    rows.push_back(Choice(v.aspect_ratio, L("Shape of the picture", "Format de l'image"), {},
                          {{0, QStringLiteral("16:9")},
                           {1, QStringLiteral("4:3")},
                           {2, QStringLiteral("21:9")},
                           {3, QStringLiteral("16:10")},
                           {4, L("Fill the window", "Remplir la fenêtre")}},
                          own));
    rows.push_back(Choice(v.vsync_mode, L("Vertical sync", "Synchronisation verticale"),
                          L("FIFO never tears; Immediate reacts the fastest.",
                            "FIFO : jamais d'image coupée. Immédiate : la plus réactive."),
                          {{0, L("Immediate", "Immédiate")},
                           {1, QStringLiteral("Mailbox")},
                           {2, QStringLiteral("FIFO")},
                           {3, L("Relaxed FIFO", "FIFO souple")}},
                          own));
    return rows;
}

void HomeMenus::OpenPicture() {
    view->Open({
        .title = L("Picture, Switch %1", "Image, Switch %1").arg(ConsoleSettings::Current()),
        .rows =
            [this] {
                std::vector<Row> rows = PictureRows(false);
                const bool full = hooks.fullscreen();
                rows.insert(rows.begin(), {.title = L("Full screen", "Plein écran"),
                                           .step = [this, full](int) { hooks.set_fullscreen(!full); },
                                           .check = full});
                const bool care = hooks.care();
                rows.push_back(
                    {.title = L("Adjust games by itself", "Correction automatique"),
                     .detail = L("When a game runs badly, what helped others is tried on it, "
                                 "measured, and only kept if it helps.",
                                 "Quand un jeu tourne mal, ce qui a aidé les autres est essayé, "
                                 "mesuré, et gardé seulement si ça aide."),
                     .step = [this, care](int) { hooks.set_care(!care); },
                     .check = care});
                const bool overlay = hooks.overlay();
                rows.push_back({.title = L("Performance figures", "Mesures de performance"),
                                .detail = L("Over the game.", "Par-dessus le jeu."),
                                .step = [this, overlay](int) { hooks.set_overlay(!overlay); },
                                .check = overlay});
                return rows;
            },
        .wide = true,
    });
}

void HomeMenus::OpenSound() {
    view->Open({
        .title = L("Sound", "Son"),
        .rows =
            [this] {
                auto& v = Settings::values;
                const bool sounds = view->SoundsOn();
                return std::vector<Row>{
                    Level(v.volume, L("Volume", "Volume"), {}, 5, QStringLiteral(" %")),
                    Switch(v.audio_muted, L("Mute", "Couper le son"), {}),
                    Choice(v.sound_index, L("Speakers", "Haut-parleurs"), {},
                           {{0, L("Mono", "Mono")},
                            {1, L("Stereo", "Stéréo")},
                            {2, L("Surround", "Surround")}}),
                    Switch(UISettings::values.mute_when_in_background,
                           L("Mute in the background", "Couper en arrière-plan"),
                           L("When another window is in front.",
                             "Quand une autre fenêtre est devant.")),
                    {.title = L("Navigation sounds", "Sons de navigation"),
                     .step = [this, sounds](int) { view->SetSounds(!sounds); },
                     .check = sounds},
                };
            },
        .wide = true,
    });
}

QString HomeMenus::UserName() const {
    Service::Account::ProfileManager& profiles = system.GetProfileManager();
    Service::Account::ProfileBase profile{};
    const auto id = profiles.GetUser(Settings::values.current_user.GetValue());
    if (!id || !profiles.GetProfileBase(*id, profile)) {
        return L("None", "Aucun");
    }
    const char* const name = reinterpret_cast<const char*>(profile.username.data());
    return QString::fromUtf8(
        name, static_cast<int>(qstrnlen(name, static_cast<uint>(profile.username.size()))));
}

HomeView::Row HomeMenus::HomeLanguageRow() {
    const bool french = QLocale{}.language() == QLocale::French;
    return {.title = L("Language of the emulator", "Langue de l'émulateur"),
            .value = french ? QStringLiteral("Français") : QStringLiteral("English"),
            .step = [this, french](int) {
                hooks.set_language(french ? QStringLiteral("en") : QStringLiteral("fr"));
            }};
}

HomeView::Row HomeMenus::GameLanguageRow() {
    auto& v = Settings::values;
    return Choice(v.language_index, L("Language of the games", "Langue des jeux"), {},
                           {{2, QStringLiteral("Français")},
                            {1, QStringLiteral("English (US)")},
                            {12, QStringLiteral("English (UK)")},
                            {3, QStringLiteral("Deutsch")},
                            {4, QStringLiteral("Italiano")},
                            {5, QStringLiteral("Español")},
                            {14, QStringLiteral("Español (Latinoamérica)")},
                            {13, QStringLiteral("Français (Canada)")},
                            {8, QStringLiteral("Nederlands")},
                            {9, QStringLiteral("Português")},
                            {17, QStringLiteral("Português (Brasil)")},
                            {10, QStringLiteral("Русский")},
                            {18, QStringLiteral("Polski")},
                            {0, QStringLiteral("日本語")},
                            {7, QStringLiteral("한국어")},
                            {15, QStringLiteral("简体中文")},
                            {16, QStringLiteral("繁體中文")},
                            {19, QStringLiteral("ไทย")}});
}

HomeView::Row HomeMenus::RegionRow() {
    auto& v = Settings::values;
    return Choice(v.region_index, L("Region", "Région"), {},
                           {{2, L("Europe", "Europe")},
                            {1, L("United States", "États-Unis")},
                            {0, L("Japan", "Japon")},
                            {3, L("Australia", "Australie")},
                            {4, L("China", "Chine")},
                            {5, L("Korea", "Corée")},
                            {6, L("Taiwan", "Taïwan")}});
}

void HomeMenus::OpenWelcome(std::function<void()> done) {
    view->Open({
        .title = L("Welcome", "Bienvenue"),
        .rows =
            [this] {
                return std::vector<Row>{
                    {.title = L("A few choices before playing. They can be changed later in "
                                "Settings, Console.",
                                "Quelques choix avant de jouer. Ils se changent plus tard dans "
                                "Réglages, Console."),
                     .heading = true,
                     .note = true},
                    {.title = L("Your name", "Votre nom"),
                     .detail = L("Seen in the games.", "Affiché dans les jeux."),
                     .value = UserName(),
                     .act =
                         [this] {
                             view->AskText(L("Your name", "Votre nom"), UserName(), 10,
                                           [this](const QString& chosen) {
                                               const auto id = system.GetProfileManager().GetUser(
                                                   Settings::values.current_user.GetValue());
                                               if (id) {
                                                   RenameUser(*id, chosen);
                                               }
                                           });
                         }},
                    {.title = L("Your picture", "Votre image"),
                     .detail = L("Twenty to choose from, or your own. The games show it to the "
                                 "other players.",
                                 "Vingt au choix, ou la vôtre. Les jeux la montrent aux autres "
                                 "joueurs."),
                     .act =
                         [this] {
                             if (const auto id = system.GetProfileManager().GetUser(
                                     Settings::values.current_user.GetValue())) {
                                 ChooseUserPicture(*id);
                             }
                         }},
                    HomeLanguageRow(),
                    GameLanguageRow(),
                    RegionRow(),
                    {.title = L("Start", "C'est parti"),
                     .act = [this] { view->ClosePage(); },
                     .main = true},
                };
            },
        .closed = std::move(done),
        .wide = true,
    });
}

namespace {
bool SamePad(const Common::ParamPackage& a, const Common::ParamPackage& b) {
    return a.Get("engine", "") == b.Get("engine", "") && a.Get("port", 0) == b.Get("port", 0) &&
           (a.Get("guid", "") == b.Get("guid", "") || a.Get("guid2", "-") == b.Get("guid", ""));
}
std::string PadKey(const Common::ParamPackage& pad) {
    return pad.Get("guid", "") + ":" + pad.Get("port", "0");
}
} // Anonymous namespace

bool HomeMenus::HoldsPad(int player) const {
    if (guest_players.contains(player)) {
        return true;
    }
    const auto* const used = Used(system.HIDCore(), player);
    if (!used->IsConnected(true)) {
        return false;
    }
    const auto pads = Pads();
    return std::ranges::any_of(used->GetMappedDevices(), [&](const auto& device) {
        const std::string engine = device.Get("engine", "");
        if (engine.empty() || engine == "keyboard" || engine == "mouse") {
            return false;
        }
        return engine != "sdl" ||
               std::ranges::any_of(pads, [&](const auto& pad) { return SamePad(pad, device); });
    });
}

std::vector<Common::ParamPackage> HomeMenus::Pads() const {
    std::vector<Common::ParamPackage> pads;
    for (const Common::ParamPackage& device : input->GetInputDevices()) {
        if (device.Get("engine", "") == "sdl" && input->IsController(device)) {
            pads.push_back(device);
        }
    }
    // Two Joy-Con that make a pair come a third time, as the pair: that one is kept.
    std::vector<Common::ParamPackage> pairs;
    std::ranges::copy_if(pads, std::back_inserter(pairs),
                         [](const auto& pad) { return pad.Has("guid2"); });
    std::erase_if(pads, [&](const Common::ParamPackage& pad) {
        return !pad.Has("guid2") &&
               std::ranges::any_of(pairs, [&](const auto& pair) { return SamePad(pair, pad); });
    });
    return pads;
}

void HomeMenus::NoticeControllers() {
    if (set_input) { // A button being chosen
        return;
    }
    const auto pads = Pads();
    std::set<std::string> now;
    for (const auto& pad : pads) {
        now.insert(PadKey(pad));
    }
    std::erase_if(noticed_pads, [&](const std::string& pad) { return !now.contains(pad); });
    if (notice == nullptr) {
        notice = new PadNotice{view};
    }
    constexpr int Players = 8;
    for (const auto& pad : pads) {
        if (!noticed_pads.insert(PadKey(pad)).second) {
            continue;
        }
        int holder = -1;
        for (int player = 0; player < Players && holder < 0; ++player) {
            const auto* const used = Used(system.HIDCore(), player);
            const auto devices = used->GetMappedDevices();
            if (used->IsConnected(true) &&
                std::ranges::any_of(devices, [&](const auto& d) { return SamePad(pad, d); })) {
                holder = player;
            }
        }
        const QString name =
            PadNotice::DeviceName(QString::fromStdString(pad.Get("display", "")));
        LOG_INFO(Frontend, "Controller \"{}\" ({}): player {}", pad.Get("display", ""),
                 name.toStdString(), holder + 1);
        notice->Show(holder, name);
    }
    // As the program opens, the keyboard too when the first player has only that.
    if (!noticed_once && pads.empty()) {
        const auto* const first = Used(system.HIDCore(), 0);
        if (first->IsConnected(true)) {
            notice->Show(0, L("Keyboard", "Clavier"));
        }
    }
    noticed_once = true;
}

void HomeMenus::AssignControllers() {
    if (!UISettings::values.auto_controllers.GetValue() || set_input) { // A button being chosen
        return;
    }
    const auto same = SamePad;
    const auto key = PadKey;
    const std::vector<Common::ParamPackage> pads = Pads();
    if (static bool started{}; !started) {
        // The keyboard is chosen until the program closes: a controller that is there when it opens
        // is the first player's, not the second's.
        started = true;
        if (!pads.empty()) {
            UISettings::values.keyboard_chosen = false;
        }
    }
    std::set<std::string> now;
    for (const auto& pad : pads) {
        now.insert(key(pad));
    }
    std::erase_if(seen_pads, [&](const std::string& pad) { return !now.contains(pad); });

    constexpr int Players = 4;
    enum class Held { Nothing, Keyboard, Gone, Pad };
    const auto held = [&](int player) {
        if (guest_players.contains(player)) {
            return Held::Pad;
        }
        const auto* const used = Used(system.HIDCore(), player);
        if (!used->IsConnected(true)) {
            return Held::Nothing;
        }
        const auto devices = used->GetMappedDevices();
        for (const auto& device : devices) {
            const std::string engine = device.Get("engine", "");
            if (engine == "keyboard" || engine == "mouse") {
                continue;
            }
            return engine != "sdl" || std::ranges::any_of(pads, [&](const auto& pad) {
                       return same(pad, device);
                   })
                       ? Held::Pad
                       : Held::Gone;
        }
        return Held::Keyboard;
    };
    for (const auto& pad : pads) {
        if (!seen_pads.insert(key(pad)).second) {
            continue;
        }
        bool taken = false;
        for (int player = 0; player < Players && !taken; ++player) {
            const auto* const used = Used(system.HIDCore(), player);
            const auto devices = used->GetMappedDevices();
            taken = used->IsConnected(true) &&
                    std::ranges::any_of(devices, [&](const auto& d) { return same(pad, d); });
        }
        for (int player = 0; player < Players && !taken; ++player) {
            const Held has = held(player);
            const bool free = has == Held::Nothing || has == Held::Gone ||
                              (has == Held::Keyboard &&
                               !(player == 0 && UISettings::values.keyboard_chosen.GetValue()));
            if (free) {
                LOG_INFO(Frontend, "{} goes to player {}", pad.Get("display", "?"), player + 1);
                ApplyDevice(player, pad);
                given.insert(player);
                taken = true;
                view->Reload();
            }
        }
    }
    // Those that came with a controller leave with it; the first one stays.
    if (hooks.running() == 0) {
        for (int player = 1; player < Players; ++player) {
            if (given.contains(player) && held(player) == Held::Gone) {
                Change(system.HIDCore(), player,
                       [](const auto& all) { all[0]->Disconnect(); });
                given.erase(player);
                hooks.save();
                view->Reload();
            }
        }
    }
}

void HomeMenus::OpenConsole() {
    view->Open({
        .title = L("Console", "Console"),
        .rows =
            [this] {
                const QString user = UserName();
                return std::vector<Row>{
                    {.title = L("User", "Utilisateur"),
                     .value = user,
                     .act = [this] { OpenUsers(); },
                     .off = hooks.running() != 0},
                    HomeLanguageRow(),
                    GameLanguageRow(),
                    RegionRow(),
                    Switch(UISettings::values.pause_when_in_background,
                           L("Pause in the background", "Pause en arrière-plan"),
                           L("When another window is in front.",
                             "Quand une autre fenêtre est devant.")),
                    {.title = L("Show my games on Discord", "Afficher mes jeux sur Discord"),
                     .detail = L("Friends see the game and the time played.",
                                 "Vos amis voient le jeu et le temps de la partie."),
                     .step =
                         [this](int) {
                             const bool on = !UISettings::values.enable_discord_presence.GetValue();
                             UISettings::values.enable_discord_presence = on;
                             hooks.set_discord(on);
                             hooks.save();
                         },
                     .check = UISettings::values.enable_discord_presence.GetValue()},
                    Switch(UISettings::values.check_for_updates,
                           L("Look for new versions", "Chercher les nouvelles versions"),
                           L("Each time the emulator starts.", "À chaque ouverture de l'émulateur.")),
                };
            },
        .wide = true,
    });
}

void HomeMenus::OpenUsers() {
    view->Open({
        .title = L("User", "Utilisateur"),
        .rows =
            [this] {
                std::vector<Row> rows;
                Service::Account::ProfileManager& profiles = system.GetProfileManager();
                for (s32 i = 0; i < static_cast<s32>(profiles.GetUserCount()); ++i) {
                    Service::Account::ProfileBase profile{};
                    const auto id = profiles.GetUser(static_cast<size_t>(i));
                    if (!id || !profiles.GetProfileBase(*id, profile)) {
                        continue;
                    }
                    const char* const name = reinterpret_cast<const char*>(profile.username.data());
                    rows.push_back(
                        {.title = QString::fromUtf8(
                             name, static_cast<int>(qstrnlen(
                                       name, static_cast<uint>(profile.username.size())))),
                         .act =
                             [this, i] {
                                 Settings::values.current_user = i;
                                 hooks.save();
                             },
                         .check = Settings::values.current_user.GetValue() == i});
                }
                const auto current = profiles.GetUser(
                    static_cast<size_t>(Settings::values.current_user.GetValue()));
                Service::Account::ProfileBase now{};
                if (current && profiles.GetProfileBase(*current, now)) {
                    const char* const name = reinterpret_cast<const char*>(now.username.data());
                    const QString text = QString::fromUtf8(
                        name, static_cast<int>(
                                  qstrnlen(name, static_cast<uint>(now.username.size()))));
                    rows.push_back({.title = L("Rename %1", "Renommer %1").arg(text),
                                    .act = [this, id = *current, text] {
                                        view->AskText(L("Name of the user", "Nom de l'utilisateur"),
                                                      text, 10, [this, id](const QString& chosen) {
                                                          RenameUser(id, chosen);
                                                      });
                                    }});
                    rows.push_back({.title = L("Picture of %1", "Image de %1").arg(text),
                                    .act = [this, id = *current] { ChooseUserPicture(id); }});
                }
                rows.push_back(
                    {.title = L("New user", "Nouvel utilisateur"),
                     .act =
                         [this] {
                             view->AskText(
                                 L("Name of the user", "Nom de l'utilisateur"), {}, 10,
                                 [this](const QString& name) {
                                     if (name.trimmed().isEmpty()) {
                                         return;
                                     }
                                     auto& all = system.GetProfileManager();
                                     if (all.CreateNewUser(Common::UUID::MakeRandom(),
                                                           name.trimmed().toStdString())
                                             .IsSuccess()) {
                                         all.WriteUserSaveFile();
                                     }
                                 });
                         },
                     .off = profiles.GetUserCount() >= Service::Account::MAX_USERS});
                return rows;
            },
    });
}

void HomeMenus::RenameUser(const Common::UUID& id, const QString& name) {
    auto& profiles = system.GetProfileManager();
    Service::Account::ProfileBase profile{};
    const QByteArray text = name.trimmed().toUtf8();
    if (text.isEmpty() || !profiles.GetProfileBase(id, profile)) {
        return;
    }
    // Cut between two characters: their bytes may be more than there is room for.
    qsizetype size = std::min<qsizetype>(text.size(), profile.username.size());
    while (size > 0 && size < text.size() && (static_cast<u8>(text[size]) & 0xc0) == 0x80) {
        --size;
    }
    profile.username.fill(0);
    std::copy_n(text.begin(), size, profile.username.begin());
    if (profiles.SetProfileBase(id, profile)) {
        profiles.WriteUserSaveFile();
    }
}

static std::filesystem::path UserPictureFile(const Common::UUID& id) {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
           fmt::format("system/save/8000000000000010/su/avators/{}.jpg", id.FormattedString());
}

bool HomeMenus::KeepUserPicture(const Common::UUID& id, const QImage& picture) {
    if (picture.isNull()) {
        view->Ask(L("Picture", "Image"),
                  L("This file isn't a picture that can be read.",
                    "Ce fichier n'est pas une image lisible."),
                  {QStringLiteral("OK")}, 0, [this](int) { view->EndAsking(); });
        return false;
    }
    const auto path = UserPictureFile(id);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    // The games take a JPEG of 256 x 256, of 128 KiB at most.
    QByteArray data;
    for (int quality = 95; quality >= 50; quality -= 15) {
        data.clear();
        QBuffer buffer{&data};
        buffer.open(QIODevice::WriteOnly);
        Avatars::Fit(picture).save(&buffer, "JPG", quality);
        if (!data.isEmpty() && data.size() <= 0x20000) {
            break;
        }
    }
    QSaveFile file{QString::fromStdString(Common::FS::PathToUTF8String(path))};
    const bool kept = !data.isEmpty() && file.open(QIODevice::WriteOnly) &&
                      file.write(data) == data.size() && file.commit();
    if (kept) {
        Say(L("Picture", "Image"), L("Changed", "Changée"));
    } else {
        LOG_ERROR(Frontend, "Picture of the user: {} bytes, {}", data.size(),
                  file.errorString().toStdString());
        view->Ask(L("Picture", "Image"),
                  L("It couldn't be written in the emulator's folder.",
                    "Impossible de l'écrire dans le dossier de l'émulateur."),
                  {QStringLiteral("OK")}, 0, [this](int) { view->EndAsking(); });
    }
    return kept;
}

void HomeMenus::ChooseUserPicture(const Common::UUID& id) {
    const auto pictures = std::make_shared<std::vector<QPixmap>>();
    for (int i = 0; i < static_cast<int>(Avatars::All().size()); ++i) {
        pictures->push_back(QPixmap::fromImage(Avatars::Draw(i, 512)));
    }
    const auto now = std::make_shared<QPixmap>(
        QString::fromStdString(Common::FS::PathToUTF8String(UserPictureFile(id))));
    view->Open({
        .title = L("Your picture", "Votre image"),
        .rows =
            [this, id, pictures] {
                std::vector<Row> rows;
                const auto& all = Avatars::All();
                const int half = static_cast<int>(all.size()) / 2;
                for (int i = 0; i < static_cast<int>(all.size()); ++i) {
                    rows.push_back({.title = L(all[i].english, all[i].french),
                                    .act =
                                        [this, id, i] {
                                            if (KeepUserPicture(id, Avatars::Draw(i))) {
                                                view->ClosePage();
                                            }
                                        },
                                    .half = i < half ? 0 : 1,
                                    .mark = i});
                    if (i == half - 1) {
                        rows.push_back({.title = L("My own picture…", "Mon image…"),
                                        .act = [this, id] { ImportUserPicture(id); },
                                        .half = 0});
                    }
                }
                rows.push_back({.title = L("Those of the firmware…", "Celles du firmware…"),
                                .act = [this, id] { OpenFirmwarePictures(id); },
                                .half = 1});
                return rows;
            },
        .picture =
            [pictures, now](QPainter& p, const QRectF& area, int mark) {
                DrawChosen(p, area,
                           mark >= 0 && mark < static_cast<int>(pictures->size())
                               ? (*pictures)[static_cast<size_t>(mark)]
                               : *now);
            },
    });
}

void HomeMenus::DrawChosen(QPainter& p, const QRectF& area, const QPixmap& picture) {
    if (picture.isNull()) {
        return;
    }
    const qreal side = std::min({area.width(), area.height(), 420.0});
    const QRectF square{area.center().x() - side / 2, area.center().y() - side / 2, side, side};
    QPainterPath round;
    round.addRoundedRect(square, side * 0.12, side * 0.12);
    p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    p.setClipPath(round);
    p.drawPixmap(square, picture, QRectF{picture.rect()});
}

void HomeMenus::ImportUserPicture(const Common::UUID& id) {
    Browse(L("Choose a picture", "Choisir une image"), {},
           {QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
            QStringLiteral("bmp"), QStringLiteral("webp"), QStringLiteral("gif")},
           [this, id](const QString& file) {
               QImageReader reader{file};
               reader.setAutoTransform(true); // As the phone that took it was held
               const QSize size = reader.size();
               if (size.width() > 4096 || size.height() > 4096) {
                   reader.setScaledSize(size.scaled(2048, 2048, Qt::KeepAspectRatio));
               }
               if (KeepUserPicture(id, reader.read())) {
                   view->ClosePage();
               }
           });
}

void HomeMenus::OpenFirmwarePictures(const Common::UUID& id) {
    const auto pictures = std::make_shared<std::vector<QImage>>(Avatars::FromFirmware(system));
    if (pictures->empty()) {
        view->Ask(L("Those of the firmware", "Celles du firmware"),
                  L("None could be read: install the firmware and its keys first, in Settings, "
                    "Files.",
                    "Aucune n'a pu être lue : installez d'abord le firmware et ses clés, dans "
                    "Réglages, Fichiers."),
                  {QStringLiteral("OK")}, 0, [this](int) { view->EndAsking(); });
        return;
    }
    constexpr int Shown = 20;
    const auto first = std::make_shared<int>(0);
    view->Open({
        .title = L("Those of the firmware", "Celles du firmware"),
        .rows =
            [this, id, pictures, first] {
                std::vector<Row> rows;
                const int all = static_cast<int>(pictures->size());
                const int end = std::min(all, *first + Shown);
                for (int i = *first; i < end; ++i) {
                    rows.push_back({.title = L("Picture %1", "Image %1").arg(i + 1),
                                    .act =
                                        [this, id, i, pictures] {
                                            const QImage chosen =
                                                (*pictures)[static_cast<size_t>(i)];
                                            if (KeepUserPicture(id, chosen)) {
                                                view->ClosePage();
                                                view->ClosePage();
                                            }
                                        },
                                    .half = i - *first < Shown / 2 ? 0 : 1,
                                    .mark = i});
                }
                if (all > Shown) {
                    rows.push_back({.title = L("Next (%1 of %2)", "Suivantes (%1 sur %2)")
                                                 .arg(*first / Shown + 1)
                                                 .arg((all + Shown - 1) / Shown),
                                    .act =
                                        [this, first, all] {
                                            *first = *first + Shown < all ? *first + Shown : 0;
                                            view->Reload();
                                        },
                                    .half = 1});
                }
                return rows;
            },
        .picture =
            [pictures](QPainter& p, const QRectF& area, int mark) {
                if (mark >= 0 && mark < static_cast<int>(pictures->size())) {
                    DrawChosen(p, area,
                               QPixmap::fromImage((*pictures)[static_cast<size_t>(mark)]));
                }
            },
    });
}

void HomeMenus::AddFolder() {
    Browse(L("Choose a game folder", "Choisir un dossier de jeux"), {}, {},
           [this](const QString& folder) {
               UISettings::GameDir dir{folder.toStdString(), false, true};
               if (!UISettings::values.game_dirs.contains(dir)) {
                   UISettings::values.game_dirs.append(dir);
                   hooks.save();
                   hooks.games_changed();
               }
           });
}

void HomeMenus::OpenFolders() {
    view->Open({
        .title = L("Game folders", "Dossiers de jeux"),
        .rows =
            [this] {
                std::vector<Row> rows{
                    {.title = L("Add a folder", "Ajouter un dossier"),
                     .act = [this] { AddFolder(); },
                     .main = true},
                    {.title = L("Look for new games", "Chercher de nouveaux jeux"),
                     .act = [this] { hooks.games_changed(); }},
                };
                for (const UISettings::GameDir& dir : UISettings::values.game_dirs) {
                    const QString path = QString::fromStdString(dir.path);
                    if (path == QStringLiteral("SDMC") || path == QStringLiteral("UserNAND") ||
                        path == QStringLiteral("SysNAND")) {
                        continue;
                    }
                    rows.push_back({.title = QDir::toNativeSeparators(path),
                                    .detail = L("Press to take it off the list. Nothing is deleted.",
                                                "Appuyez pour le retirer de la liste. Rien n'est "
                                                "supprimé."),
                                    .act =
                                        [this, dir] {
                                            UISettings::values.game_dirs.removeOne(dir);
                                            hooks.save();
                                            hooks.games_changed();
                                        }});
                }
                return rows;
            },
        .wide = true,
    });
}

void HomeMenus::AddContentFolder(const QString& folder) {
    const std::string path = QDir::fromNativeSeparators(QDir{folder}.absolutePath()).toStdString();
    auto& dirs = Settings::values.external_content_dirs;
    if (std::ranges::find(dirs, path) == dirs.end()) {
        dirs.push_back(path);
        hooks.save();
        hooks.contents_changed();
    }
}

/// Folders beside the games whose name says what they hold, and that nobody added yet.
static QStringList LikelyContentFolders() {
    static const QRegularExpression likely{
        QStringLiteral("update|dlc|patch|mise.?.?.?jour|^maj$|add-?on|extension|contenu"),
        QRegularExpression::CaseInsensitiveOption};
    const auto& taken = Settings::values.external_content_dirs;
    QStringList found;
    for (const UISettings::GameDir& dir : UISettings::values.game_dirs) {
        const QDir games{QString::fromStdString(dir.path)};
        if (!games.exists() || !games.isAbsolute()) { // The console's own storage has no path.
            continue;
        }
        QList<QDir> places{games};
        if (QDir above = games; above.cdUp() && !above.isRoot()) {
            places.append(above);
        }
        for (const QDir& place : places) {
            for (const QString& name : place.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
                const QString path = place.absoluteFilePath(name);
                if (name.contains(likely) && !found.contains(path) &&
                    std::ranges::none_of(taken, [&path](const std::string& dir_path) {
                        const QString known = QString::fromStdString(dir_path);
                        return path == known || path.startsWith(known + QLatin1Char{'/'});
                    })) {
                    found.append(path);
                }
            }
        }
    }
    return found.mid(0, 6);
}

void HomeMenus::OpenContentFolders() {
    view->Open({
        .title = L("Updates and extra content", "Mises à jour et DLC"),
        .rows =
            [this] {
                std::vector<Row> rows{
                    {.title = L("Choose folders: each game takes its own updates and extra contents "
                                "from them by itself. Nothing is installed nor copied, so leave the "
                                "files there. Subfolders count too.",
                                "Choisissez des dossiers : chaque jeu y prend tout seul ses mises à "
                                "jour et ses DLC. Rien n'est installé ni copié, laissez donc les "
                                "fichiers en place. Les sous-dossiers comptent aussi."),
                     .heading = true,
                     .note = true},
                    {.title = L("Add a folder", "Ajouter un dossier"),
                     .act =
                         [this] {
                             Browse(L("Choose a folder of updates or extra contents",
                                      "Choisir un dossier de mises à jour ou de DLC"),
                                    {}, {}, [this](const QString& folder) {
                                        AddContentFolder(folder);
                                    });
                         },
                     .main = true},
                };
                for (const QString& folder : LikelyContentFolders()) {
                    rows.push_back({.title = L("Add %1", "Ajouter %1")
                                                 .arg(QDir::toNativeSeparators(folder)),
                                    .detail = L("Found beside your games.",
                                                "Trouvé à côté de vos jeux."),
                                    .act = [this, folder] { AddContentFolder(folder); }});
                }
                const auto& dirs = Settings::values.external_content_dirs;
                if (dirs.empty()) {
                    return rows;
                }
                const FileSys::ExternalContentSummary found = hooks.contents();
                rows.push_back({.title = L("What was found", "Voir ce qui a été trouvé"),
                                .act = [this] { OpenContentsFound(); }});
                rows.push_back({.title = L("Look again", "Chercher de nouveau"),
                                .act = [this] { hooks.contents_changed(); }});
                rows.push_back({.title = L("Your folders", "Vos dossiers"), .heading = true});
                for (const std::string& dir : dirs) {
                    const QString path = QString::fromStdString(dir);
                    const auto folder =
                        std::ranges::find_if(found.folders, [&path](const auto& one) {
                            return QDir{QString::fromStdString(one.path)} == QDir{path};
                        });
                    rows.push_back(
                        {.title = QDir::toNativeSeparators(path),
                         .detail =
                             folder == found.folders.end()
                                 ? L("This folder can't be found. Press to take it off the list.",
                                     "Ce dossier est introuvable. Appuyez pour le retirer de la "
                                     "liste.")
                                 : L("Updates: %1, extra contents: %2. Press to take it off the "
                                     "list, nothing is deleted.",
                                     "Mises à jour : %1, DLC : %2. Appuyez pour le retirer de la "
                                     "liste, rien n'est supprimé.")
                                       .arg(folder->updates.size())
                                       .arg(folder->contents.size()),
                         .act =
                             [this, dir] {
                                 std::erase(Settings::values.external_content_dirs, dir);
                                 hooks.save();
                                 hooks.contents_changed();
                             }});
                }
                return rows;
            },
        .wide = true,
    });
}

void HomeMenus::OpenContentsFound() {
    view->Open({
        .title = L("What was found", "Contenus trouvés"),
        .rows =
            [this] {
                const FileSys::ExternalContentSummary found = hooks.contents();
                // By game: whether there is an update, how many extra contents.
                std::map<u64, std::pair<bool, std::set<u64>>> games;
                for (const auto& folder : found.folders) {
                    for (const u64 id : folder.updates) {
                        games[FileSys::GetBaseTitleID(id)].first = true;
                    }
                    for (const u64 id : folder.contents) {
                        games[FileSys::GetBaseTitleID(id)].second.insert(id);
                    }
                }
                std::vector<Row> rows, others;
                for (const auto& [id, contents] : games) {
                    QStringList parts;
                    if (contents.first) {
                        parts.append(L("update", "mise à jour"));
                    }
                    if (!contents.second.empty()) {
                        parts.append(L("extra contents: %1", "DLC : %1")
                                         .arg(contents.second.size()));
                    }
                    const HomeView::Game* const game = view->Find(id);
                    (game != nullptr ? rows : others)
                        .push_back({.title = game != nullptr
                                                 ? game->title
                                                 : QStringLiteral("%1").arg(
                                                       id, 16, 16, QLatin1Char{'0'}).toUpper(),
                                    .detail = parts.join(QStringLiteral(", "))});
                }
                std::ranges::sort(rows, {}, &Row::title);
                if (rows.empty()) {
                    rows.push_back({.title = L("Nothing for the games you have.",
                                               "Rien pour les jeux que vous avez."),
                                    .heading = true,
                                    .note = true});
                }
                const auto list = [&rows](const QString& title,
                                          const std::vector<std::string>& names) {
                    if (names.empty()) {
                        return;
                    }
                    rows.push_back({.title = title, .heading = true, .note = true});
                    for (const std::string& name : names) {
                        rows.push_back({.title = QString::fromStdString(name)});
                    }
                };
                list(L("Can't be read in place: these .nsz files are packed in one piece. Install "
                       "them from \"Files\", or unpack them to .nsp.",
                       "Illisibles sur place : ces .nsz sont compressés d'un seul bloc. "
                       "Installez-les depuis « Fichiers », ou décompressez-les en .nsp."),
                     found.solid);
                list(L("Can't be read: damaged, or your keys are too old.",
                       "Illisibles : fichiers abîmés, ou clés trop anciennes."),
                     found.unreadable);
                list(L("Without any update nor extra content: put games in a folder of games.",
                       "Sans mise à jour ni DLC : mettez les jeux dans un dossier de jeux."),
                     found.complete);
                if (!others.empty()) {
                    rows.push_back({.title = L("For games that are not in your library",
                                               "Pour des jeux absents de votre bibliothèque"),
                                    .heading = true});
                    rows.insert(rows.end(), others.begin(), others.end());
                }
                return rows;
            },
        .wide = true,
    });
}

void HomeMenus::OpenFiles() {
    view->Open({
        .title = L("Files", "Fichiers"),
        .rows =
            [this] {
                return std::vector<Row>{
                    {.title = L("Install an update or extra content",
                                "Installer une mise à jour ou un contenu"),
                     .detail = L("A file ending in nsp, nsz, xci, xcz or nca.",
                                 "Un fichier nsp, nsz, xci, xcz ou nca."),
                     .act =
                         [this] {
                             Browse(L("Choose the file", "Choisir le fichier"),
                                    QStandardPaths::writableLocation(
                                        QStandardPaths::DownloadLocation),
                                    {QStringLiteral("nsp"), QStringLiteral("nsz"),
                                     QStringLiteral("xci"), QStringLiteral("xcz"),
                                     QStringLiteral("nca")},
                                    hooks.install);
                         },
                     .main = true},
                    {.title = L("Install a firmware", "Installer un firmware"),
                     .act = [this] { hooks.firmware(); }},
                    {.title = L("Install keys", "Installer des clés"),
                     .detail = hooks.old_keys && hooks.old_keys()
                                   ? L("Yours are older than the installed firmware, which can't "
                                       "be read: take them again from your console (prod.keys). "
                                       "Without it, no Mii characters nor console pictures.",
                                       "Les vôtres sont plus anciennes que le firmware installé, "
                                       "qui est donc illisible : refaites-les depuis votre "
                                       "console (prod.keys). En attendant, pas de Mii ni "
                                       "d'images de la console.")
                                   : QString{},
                     .act = [this] { hooks.keys(); }},
                    {.title = L("Prepare all the games", "Préparer tous les jeux"),
                     .detail = L("Compiles their shaders one game after the other, against the "
                                 "stutters of the first times. Best left on its own: it takes "
                                 "several minutes a game, and goes on from where it was stopped.",
                                 "Compile leurs shaders, un jeu après l'autre, contre les saccades "
                                 "des premières fois. À laisser tourner : comptez plusieurs "
                                 "minutes par jeu, et reprise là où ça s'est arrêté."),
                     .act =
                         [this] {
                             while (view->PageCount() > 0) {
                                 view->ClosePage();
                             }
                             hooks.prepare_all();
                         },
                     .off = hooks.running() != 0},
                    {.title = L("Folder of the logs", "Dossier des journaux"),
                     .detail = L("Opens it on the computer.", "L'ouvre sur l'ordinateur."),
                     .act = [this] { hooks.logs(); }},
                };
            },
    });
}

void HomeMenus::Browse(QString title, QString folder, QStringList kinds,
                       std::function<void(const QString&)> pick, std::function<void()> closed) {
    // The pages of the folders gone through stand one over the other: B goes up again.
    const int depth = view->PageCount();
    const auto open = [this, title, kinds, pick, depth, closed](const auto& self,
                                                                QString at) -> void {
        view->Open({
            .title = at.isEmpty() ? title : QDir::toNativeSeparators(at),
            .rows =
                [this, kinds, pick, depth, self, at] {
                    std::vector<Row> rows;
                    const auto choose = [this, pick, depth](const QString& path) {
                        while (view->PageCount() > depth) {
                            view->ClosePage();
                        }
                        pick(path);
                    };
                    const auto enter = [self](const QString& path) {
                        return [self, path] { self(self, path); };
                    };
                    if (at.isEmpty()) {
                        for (const auto& [where, name] :
                             {std::pair{QStandardPaths::DownloadLocation,
                                        L("Downloads", "Téléchargements")},
                              {QStandardPaths::DesktopLocation, L("Desktop", "Bureau")},
                              {QStandardPaths::DocumentsLocation, L("Documents", "Documents")}}) {
                            const QString path = QStandardPaths::writableLocation(where);
                            if (!path.isEmpty() && QFileInfo::exists(path)) {
                                rows.push_back({.title = name, .act = enter(path)});
                            }
                        }
                        for (const QFileInfo& disk : QDir::drives()) {
                            rows.push_back(
                                {.title = L("Disk %1", "Disque %1")
                                              .arg(QDir::toNativeSeparators(disk.absolutePath())),
                                 .act = enter(disk.absolutePath())});
                        }
                        return rows;
                    }
                    if (kinds.isEmpty()) {
                        rows.push_back({.title = L("Choose this folder", "Choisir ce dossier"),
                                        .act = [choose, at] { choose(at); },
                                        .main = true});
                    }
                    const QDir dir{at};
                    for (const QFileInfo& each :
                         dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
                        rows.push_back({.title = each.fileName(),
                                        .value = QStringLiteral("›"),
                                        .act = enter(each.absoluteFilePath())});
                    }
                    if (!kinds.isEmpty()) {
                        QStringList filter;
                        for (const QString& kind : kinds) {
                            filter << QStringLiteral("*.") + kind;
                        }
                        for (const QFileInfo& each :
                             dir.entryInfoList(filter, QDir::Files, QDir::Name)) {
                            rows.push_back(
                                {.title = each.fileName(),
                                 .detail = QLocale{}.formattedDataSize(each.size()),
                                 .act = [choose, path = each.absoluteFilePath()] { choose(path); }});
                        }
                    }
                    if (rows.empty()) {
                        rows.push_back({.title = L("Nothing here", "Rien ici"), .off = true});
                    }
                    return rows;
                },
            .closed = at.isEmpty() ? closed : std::function<void()>{},
            .wide = true,
        });
    };
    open(open, QString{});
    if (!folder.isEmpty() && QFileInfo::exists(folder)) {
        open(open, folder);
    }
}

QString HomeMenus::BrowseNow(const QString& title, const QString& folder,
                             const QStringList& kinds) {
    QEventLoop loop;
    QString chosen;
    Browse(
        title, folder, kinds, [&chosen](const QString& path) { chosen = path; },
        [&loop] { loop.quit(); });
    loop.exec();
    return chosen;
}

// ---- Shortcuts ----

namespace {
/// Those that still have a use without the old window.
std::vector<std::pair<std::string, QString>> ShortcutNames() {
    return {
        {"Continue/Pause Emulation", L("Pause and go on", "Pause et reprise")},
        {"Stop Emulation", L("Close the game", "Fermer le jeu")},
        {"Restart Emulation", L("Start the game again", "Relancer le jeu")},
        {"Exit Eglantine", L("Quit Eglantine", "Quitter Eglantine")},
        {"Fullscreen", L("Full screen", "Plein écran")},
        {"Exit Fullscreen", L("Leave full screen", "Quitter le plein écran")},
        {"Capture Screenshot", L("Screenshot", "Capture")},
        {"Change Docked Mode", L("Docked or handheld", "Docké ou portable")},
        {"Audio Volume Up", L("Louder", "Monter le son")},
        {"Audio Volume Down", L("Quieter", "Baisser le son")},
        {"Audio Mute/Unmute", L("Sound off", "Couper le son")},
        {"Toggle Performance Overlay", L("Performance figures", "Mesures de performance")},
        {"Toggle Framerate Limit", L("Speed limit", "Limite de vitesse")},
        {"Toggle Turbo Speed", L("Faster", "Vitesse turbo")},
        {"Toggle Slow Speed", L("Slower", "Vitesse lente")},
        {"Change GPU Mode", L("Accuracy of the picture", "Précision de l'image")},
        {"Toggle Mouse Panning", L("Mouse as a stick", "Souris comme stick")},
    };
}

UISettings::Shortcut* FindShortcut(const std::string& name) {
    const auto it = std::ranges::find(UISettings::values.shortcuts, name,
                                      &UISettings::Shortcut::name);
    return it != UISettings::values.shortcuts.end() ? &*it : nullptr;
}

QString ControllerKeys(const std::string& keys) {
    QStringList names;
    for (const QString& key : QString::fromStdString(keys).split(QLatin1Char{'+'},
                                                                 Qt::SkipEmptyParts)) {
        static const std::map<QString, QString> shown{
            {QStringLiteral("Dpad_Up"), L("Up", "Haut")},
            {QStringLiteral("Dpad_Down"), L("Down", "Bas")},
            {QStringLiteral("Dpad_Left"), L("Left", "Gauche")},
            {QStringLiteral("Dpad_Right"), L("Right", "Droite")},
            {QStringLiteral("Left_Stick"), L("Left stick", "Stick gauche")},
            {QStringLiteral("Right_Stick"), L("Right stick", "Stick droit")},
            {QStringLiteral("Plus"), QStringLiteral("+")},
            {QStringLiteral("Minus"), QStringLiteral("−")},
            {QStringLiteral("Screenshot"), L("Capture", "Capture")},
        };
        const auto it = shown.find(key);
        names << (it != shown.end() ? it->second : key);
    }
    return names.join(QStringLiteral(" · "));
}

QString KeyboardKeys(const std::string& keys) {
    return QKeySequence::fromString(QString::fromStdString(keys), QKeySequence::NativeText)
        .toString(QKeySequence::NativeText);
}

/// In the words HotkeyRegistry reads.
std::string HeldButtons(const Core::HID::EmulatedController& controller) {
    const auto pad = controller.GetNpadButtons();
    const std::pair<bool, const char*> all[]{
        {controller.GetHomeButtons().home != 0, "Home"},
        {controller.GetCaptureButtons().capture != 0, "Screenshot"},
        {pad.a != 0, "A"},
        {pad.b != 0, "B"},
        {pad.x != 0, "X"},
        {pad.y != 0, "Y"},
        {pad.l != 0, "L"},
        {pad.r != 0, "R"},
        {pad.zl != 0, "ZL"},
        {pad.zr != 0, "ZR"},
        {pad.left != 0, "Dpad_Left"},
        {pad.right != 0, "Dpad_Right"},
        {pad.up != 0, "Dpad_Up"},
        {pad.down != 0, "Dpad_Down"},
        {pad.stick_l != 0, "Left_Stick"},
        {pad.stick_r != 0, "Right_Stick"},
        {pad.minus != 0, "Minus"},
        {pad.plus != 0, "Plus"},
    };
    std::string held;
    for (const auto& [down, name] : all) {
        if (down) {
            held += (held.empty() ? "" : "+") + std::string{name};
        }
    }
    return held;
}
} // Anonymous namespace

void HomeMenus::OpenShortcuts() {
    view->Open({
        .title = L("Shortcuts", "Raccourcis"),
        .rows =
            [this] {
                std::vector<Row> rows;
                for (const auto& [name, title] : ShortcutNames()) {
                    const auto* const it = FindShortcut(name);
                    if (it == nullptr) {
                        continue;
                    }
                    QStringList keys{ControllerKeys(it->shortcut.controller_keyseq),
                                     KeyboardKeys(it->shortcut.keyseq)};
                    keys.removeAll(QString{});
                    rows.push_back({.title = title,
                                    .value = keys.isEmpty() ? L("None", "Aucun")
                                                            : keys.join(QStringLiteral("   |   ")),
                                    .act = [this, name, title] { OpenShortcut(name, title); }});
                }
                return rows;
            },
        .wide = true,
    });
}

void HomeMenus::OpenShortcut(const std::string& name, const QString& title) {
    view->Open({
        .title = title,
        .rows =
            [this, name, title] {
                std::vector<Row> rows;
                const auto* const it = FindShortcut(name);
                if (it == nullptr) {
                    return rows;
                }
                const auto side = [&](bool keyboard, QString label, QString detail, QString now) {
                    rows.push_back({.title = std::move(label),
                                    .detail = std::move(detail),
                                    .value = now.isEmpty() ? L("None", "Aucun") : now,
                                    .act = [this, name, title, keyboard] {
                                        ListenShortcut(keyboard, title,
                                                       [this, name, keyboard](const std::string& k) {
                                                           SetShortcut(name, keyboard, k);
                                                       });
                                    }});
                };
                side(false, L("On the controller", "À la manette"),
                     L("One or several buttons held together.",
                       "Un ou plusieurs boutons tenus ensemble."),
                     ControllerKeys(it->shortcut.controller_keyseq));
                side(true, L("On the keyboard", "Au clavier"), {},
                     KeyboardKeys(it->shortcut.keyseq));
                rows.push_back({.title = L("None on the controller", "Aucun à la manette"),
                                .act = [this, name] { SetShortcut(name, false, {}); },
                                .off = it->shortcut.controller_keyseq.empty()});
                rows.push_back({.title = L("None on the keyboard", "Aucun au clavier"),
                                .act = [this, name] { SetShortcut(name, true, {}); },
                                .off = it->shortcut.keyseq.empty()});
                const auto first = std::ranges::find(UISettings::default_hotkeys, name,
                                                     &UISettings::Shortcut::name);
                if (first != UISettings::default_hotkeys.end()) {
                    rows.push_back({.title = L("As at first", "Comme à l'origine"),
                                    .detail = ControllerKeys(first->shortcut.controller_keyseq) +
                                              QStringLiteral("   |   ") +
                                              KeyboardKeys(first->shortcut.keyseq),
                                    .act = [this, name, keys = first->shortcut] {
                                        SetShortcut(name, false, keys.controller_keyseq);
                                        SetShortcut(name, true, keys.keyseq);
                                    }});
                }
                return rows;
            },
        .wide = true,
    });
}

void HomeMenus::SetShortcut(const std::string& name, bool keyboard, const std::string& keys) {
    const auto of = [keyboard](UISettings::Shortcut& it) -> std::string& {
        return keyboard ? it.shortcut.keyseq : it.shortcut.controller_keyseq;
    };
    auto* const mine = FindShortcut(name);
    if (mine == nullptr) {
        return;
    }
    const auto write = [this, of, mine_name = name, keys] {
        of(*FindShortcut(mine_name)) = keys;
        hooks.shortcuts_changed();
        view->Reload();
    };
    const auto other = std::ranges::find_if(UISettings::values.shortcuts, [&](auto& it) {
        return !keys.empty() && &it != mine && of(it) == keys;
    });
    if (other == UISettings::values.shortcuts.end()) {
        return write();
    }
    const auto names = ShortcutNames();
    const auto shown = std::ranges::find(names, other->name, &std::pair<std::string, QString>::first);
    const QString title = shown != names.end()
                              ? shown->second
                              : QCoreApplication::translate("Hotkeys", other->name.c_str());
    view->Ask(L("Already used", "Déjà utilisé"),
              L("This is the shortcut for “%1”. Take it from there?",
                "C'est le raccourci de « %1 ». Le lui retirer ?")
                  .arg(title),
              {L("Yes", "Oui"), L("No", "Non")}, 1,
              [this, write, of, taken = other->name](int answer) {
                  view->EndAsking();
                  if (answer == 0) {
                      of(*FindShortcut(taken)).clear();
                      write();
                  }
              });
}

void HomeMenus::ListenShortcut(bool keyboard, const QString& title,
                               std::function<void(const std::string&)> set) {
    hooks.use_shortcuts(false);
    view->SetMessage((keyboard ? L("Press the keys for “%1”", "Appuyez sur les touches pour « %1 »")
                               : L("Hold the buttons for “%1”, then let go",
                                   "Tenez les boutons pour « %1 », puis relâchez"))
                         .arg(title));
    auto* const wait = new QTimer{this};
    auto* const end = new QTimer{wait};
    const auto finish = [this, wait, set](const std::string& keys) {
        wait->stop();
        wait->deleteLater();
        view->keyboard_taker = {};
        // What was just chosen must neither move this screen nor do its work now.
        QTimer::singleShot(350, this, [this, set, keys] {
            view->SetMessage({});
            hooks.use_shortcuts(true);
            if (!keys.empty()) {
                set(keys);
            }
        });
    };
    end->setSingleShot(true);
    connect(end, &QTimer::timeout, wait, [finish] { finish({}); });
    end->start(7000);
    if (keyboard) {
        view->keyboard_taker = [finish, held = std::set<int>{}, done = false](int key,
                                                                             bool pressed) mutable {
            const bool more = key == Qt::Key_Control || key == Qt::Key_Shift ||
                              key == Qt::Key_Alt || key == Qt::Key_Meta;
            if (more) {
                pressed ? (void)held.insert(key) : (void)held.erase(key);
            } else if (pressed && !done && key != 0 && key != Qt::Key_unknown) {
                done = true;
                Qt::KeyboardModifiers with;
                with.setFlag(Qt::ControlModifier, held.contains(Qt::Key_Control));
                with.setFlag(Qt::ShiftModifier, held.contains(Qt::Key_Shift));
                with.setFlag(Qt::AltModifier, held.contains(Qt::Key_Alt));
                with.setFlag(Qt::MetaModifier, held.contains(Qt::Key_Meta));
                const std::string keys =
                    QKeySequence{QKeyCombination{with, static_cast<Qt::Key>(key)}}
                        .toString(QKeySequence::NativeText)
                        .toStdString();
                // Out of here first: this goes with it.
                QTimer::singleShot(0, [finish, keys] { finish(keys); });
            }
        };
        return;
    }
    connect(wait, &QTimer::timeout, this,
            [this, finish, most = std::string{}, free = false]() mutable {
                const std::string held = HeldButtons(
                    *system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1));
                if (!free) { // The one that opened this is let go first
                    free = held.empty();
                } else if (held.size() > most.size()) {
                    most = held;
                } else if (held.empty() && !most.empty()) {
                    finish(most);
                }
            });
    wait->start(15);
}

// ---- Controllers ----

void HomeMenus::OpenControllers() {
    view->Open({
        .title = L("Controllers and keyboard", "Manettes et clavier"),
        .rows =
            [this] {
                auto& v = Settings::values;
                std::vector<Row> rows;
                for (int i = 0; i < 4; ++i) {
                    const auto* const used = Used(system.HIDCore(), i);
                    const bool on = used->IsConnected(true);
                    rows.push_back({.title = L("Player %1", "Joueur %1").arg(i + 1),
                                    .detail = on ? DeviceText(i) : QString{},
                                    .value = on ? QStringLiteral("›") : L("Off ›", "Absent ›"),
                                    .act = [this, i] { OpenPlayer(i); }});
                }
                rows.push_back(Switch(UISettings::values.auto_controllers,
                                      L("By themselves", "Toutes seules"),
                                      L("A controller plugged in takes the next player's place.",
                                        "Une manette branchée prend la place du joueur suivant.")));
                rows.push_back({.title = L("Vibration", "Vibrations"), .heading = true});
                rows.push_back(Switch(v.vibration_enabled, L("Vibration", "Vibrations"), {}));
                rows.push_back(Level(v.hd_rumble_gain, L("Strength", "Force"),
                                     L("Joy-Con and Pro Controller.", "Joy-Con et manette Pro."), 10,
                                     QStringLiteral(" %")));
                rows.push_back(Switch(v.dualsense_hd_haptics,
                                      L("Fine DualSense vibration", "Vibrations fines DualSense"),
                                      L("PlayStation 5 controller, on a cable.",
                                        "Manette PlayStation 5, branchée par câble.")));
                rows.push_back({.title = L("Motion", "Mouvements"), .heading = true});
                rows.push_back(Switch(v.motion_enabled, L("Motion sensor", "Détection de mouvement"),
                                      {}));
                return rows;
            },
        .wide = true,
    });
}

QString HomeMenus::DeviceText(int player) const {
    const auto devices = Used(system.HIDCore(), player)->GetMappedDevices();
    if (devices.empty()) {
        return L("No device", "Aucun appareil");
    }
    const Common::ParamPackage& mapped = devices.front();
    const std::string engine = mapped.Get("engine", "");
    if (engine == "keyboard" || engine == "mouse") {
        return L("Keyboard", "Clavier");
    }
    for (const Common::ParamPackage& device : input->GetInputDevices()) {
        if (device.Get("engine", "") == engine && device.Get("port", 0) == mapped.Get("port", 0) &&
            (device.Get("guid", "") == mapped.Get("guid", "") ||
             device.Get("guid2", "") == mapped.Get("guid", ""))) {
            return QString::fromStdString(device.Get("display", engine));
        }
    }
    return L("Not plugged in", "Non branchée");
}

void HomeMenus::SetType(int player, int by) {
    auto& hid = system.HIDCore();
    const NpadStyleIndex now = Used(hid, player)->GetNpadStyleIndex(true);
    // Only the first player holds the console in the hands.
    const int count = static_cast<int>(Styles.size());
    int at = static_cast<int>(std::ranges::find(Styles, now, &Style::index) - Styles.begin());
    do {
        at = (at + by + count) % count;
    } while (player != 0 && Styles[at].index == NpadStyleIndex::Handheld);
    const NpadStyleIndex type = Styles[at].index;
    const bool connected = Used(hid, player)->IsConnected(true);
    Change(hid, player, [&](const auto& all) {
        for (auto* const each : all) {
            each->SetNpadStyleIndex(type);
        }
        if (player == 0 && connected) {
            const bool held = type == NpadStyleIndex::Handheld;
            all[held ? 0 : 1]->Disconnect();
            all[held ? 1 : 0]->Connect(true);
        }
    });
    if (type == NpadStyleIndex::Handheld && Settings::IsDockedMode()) {
        hooks.toggle_docked(); // The console can't be held and docked
        undocked_by_type = true;
    } else if (type != NpadStyleIndex::Handheld && std::exchange(undocked_by_type, false) &&
               !Settings::IsDockedMode()) {
        // Going past "Handheld" in the list left every game in the console's small picture.
        hooks.toggle_docked();
    }
    hooks.save();
}

void HomeMenus::OpenPlayer(int player) {
    view->Open({
        .title = L("Player %1", "Joueur %1").arg(player + 1),
        .rows =
            [this, player] {
                auto& hid = system.HIDCore();
                const auto* const used = Used(hid, player);
                const bool on = used->IsConnected(true);
                const auto style =
                    std::ranges::find(Styles, used->GetNpadStyleIndex(true), &Style::index);
                std::vector<Row> rows;
                if (player != 0) { // The first one is always there, to work this screen
                    rows.push_back({.title = L("Plays", "Participe"),
                                    .step =
                                        [this, player, on](int) {
                                            Change(system.HIDCore(), player, [&](const auto& all) {
                                                on ? all[0]->Disconnect() : all[0]->Connect(true);
                                            });
                                            hooks.save();
                                        },
                                    .check = on});
                }
                rows.push_back({.title = L("Device", "Appareil"),
                                .detail = L("What you hold: a controller, or the keyboard.",
                                            "Ce que vous tenez : une manette ou le clavier."),
                                .value = DeviceText(player),
                                .act = [this, player] { OpenDevices(player); }});
                rows.push_back({.title = L("The game sees", "Le jeu voit"),
                                .detail = L("The kind of Switch controller.",
                                            "Le type de manette Switch."),
                                .value = style != Styles.end() ? L(style->english, style->french)
                                                               : QString{},
                                .step = [this, player](int by) { SetType(player, by); }});
                rows.push_back({.title = L("Buttons", "Touches"),
                                .detail = L("Choose what each button does.",
                                            "Choisir ce que fait chaque touche."),
                                .value = QStringLiteral("›"),
                                .act = [this, player] { OpenButtons(player); }});
                return rows;
            },
        .wide = true,
    });
}

void HomeMenus::OpenDevices(int player) {
    view->Open({
        .title = L("Device of player %1", "Appareil du joueur %1").arg(player + 1),
        .rows =
            [this, player] {
                std::vector<Row> rows;
                const QString now = DeviceText(player);
                Common::ParamPackage keyboard;
                keyboard.Set("engine", "keyboard");
                rows.push_back({.title = L("Keyboard", "Clavier"),
                                .detail = L("With the usual keys.", "Avec les touches habituelles."),
                                .act =
                                    [this, player, keyboard] {
                                        ApplyDevice(player, keyboard);
                                        if (player == 0) {
                                            UISettings::values.keyboard_chosen = true;
                                            hooks.save();
                                        }
                                        view->ClosePage();
                                    },
                                .check = now == L("Keyboard", "Clavier")});
                for (const Common::ParamPackage& device : input->GetInputDevices()) {
                    if (!input->IsController(device)) {
                        continue; // "Any", the keyboard and the mouse
                    }
                    const QString name = QString::fromStdString(device.Get("display", "?"));
                    rows.push_back({.title = name,
                                    .act =
                                        [this, player, device] {
                                            if (player == 0) {
                                                UISettings::values.keyboard_chosen = false;
                                            }
                                            ApplyDevice(player, device);
                                            view->ClosePage();
                                        },
                                    .check = now == name});
                }
                rows.push_back({.title = L("Look again", "Chercher à nouveau"),
                                .detail = L("After plugging one in.",
                                            "Après avoir branché une manette."),
                                .act = [this] { input->ReloadInputDevices(); }});
                return rows;
            },
        .wide = true,
    });
}

void HomeMenus::ApplyDevice(int player, const Common::ParamPackage& device) {
    const bool keyboard = device.Get("engine", "") == "keyboard";
    Change(system.HIDCore(), player, [&](const auto& all) {
        for (auto* const each : all) {
            for (int i = 0; i < Settings::NativeButton::NumButtons; ++i) {
                each->SetButtonParam(i, keyboard ? Common::ParamPackage{InputCommon::GenerateKeyboardParam(
                                                       QtConfig::default_buttons[i])}
                                                 : Common::ParamPackage{});
            }
            for (int i = 0; i < Settings::NativeAnalog::NumAnalogs; ++i) {
                Common::ParamPackage stick;
                if (keyboard) {
                    stick.Set("engine", "analog_from_button");
                    constexpr std::array sides{"up", "down", "left", "right"};
                    for (size_t side = 0; side < sides.size(); ++side) {
                        stick.Set(sides[side], InputCommon::GenerateKeyboardParam(
                                                   QtConfig::default_analogs[i][side]));
                    }
                    stick.Set("modifier", InputCommon::GenerateKeyboardParam(
                                              QtConfig::default_stick_mod[i]));
                }
                each->SetStickParam(i, stick);
            }
            for (int i = 0; i < Settings::NativeMotion::NumMotions; ++i) {
                each->SetMotionParam(i, keyboard ? Common::ParamPackage{InputCommon::GenerateKeyboardParam(
                                                       QtConfig::default_motions[i])}
                                                 : Common::ParamPackage{});
            }
            if (!keyboard) {
                for (const auto& [index, param] : input->GetButtonMappingForDevice(device)) {
                    each->SetButtonParam(index, param);
                }
                for (const auto& [index, param] : input->GetAnalogMappingForDevice(device)) {
                    each->SetStickParam(index, param);
                }
                for (const auto& [index, param] : input->GetMotionMappingForDevice(device)) {
                    each->SetMotionParam(index, param);
                }
            }
        }
        // The first player too, when neither of its two controllers is there: it was given one that
        // stayed unplugged, and nothing answered until the next start.
        if (player != 0 || !Used(system.HIDCore(), 0)->IsConnected(true)) {
            all[0]->Connect(true);
        }
    });
    hooks.save();
}

QString HomeMenus::InputText(const Common::ParamPackage& param) const {
    if (!param.Has("engine")) {
        return L("None", "Aucune");
    }
    if (param.Get("engine", "") == "keyboard") {
        switch (const int code = param.Get("code", 0)) {
        case Qt::Key_Shift:
            return L("Shift", "Maj");
        case Qt::Key_Control:
            return QStringLiteral("Ctrl");
        case Qt::Key_Alt:
            return QStringLiteral("Alt");
        case Qt::Key_Meta:
            return QStringLiteral("Windows");
        default:
            return QKeySequence(code).toString(QKeySequence::NativeText);
        }
    }
    using Name = Common::Input::ButtonNames;
    static const std::map<Name, std::pair<const char*, const char*>> names{
        {Name::ButtonLeft, {"Left", "Gauche"}},
        {Name::ButtonRight, {"Right", "Droite"}},
        {Name::ButtonDown, {"Down", "Bas"}},
        {Name::ButtonUp, {"Up", "Haut"}},
        {Name::TriggerZ, {"Z", "Z"}},
        {Name::TriggerR, {"R", "R"}},
        {Name::TriggerL, {"L", "L"}},
        {Name::TriggerZR, {"ZR", "ZR"}},
        {Name::TriggerZL, {"ZL", "ZL"}},
        {Name::TriggerSR, {"SR", "SR"}},
        {Name::TriggerSL, {"SL", "SL"}},
        {Name::ButtonStickL, {"Left stick", "Stick gauche"}},
        {Name::ButtonStickR, {"Right stick", "Stick droit"}},
        {Name::ButtonA, {"A", "A"}},
        {Name::ButtonB, {"B", "B"}},
        {Name::ButtonX, {"X", "X"}},
        {Name::ButtonY, {"Y", "Y"}},
        {Name::ButtonStart, {"Start", "Start"}},
        {Name::ButtonPlus, {"+", "+"}},
        {Name::ButtonMinus, {"-", "-"}},
        {Name::ButtonHome, {"Home", "Home"}},
        {Name::ButtonCapture, {"Capture", "Capture"}},
        {Name::L1, {"L1", "L1"}},
        {Name::L2, {"L2", "L2"}},
        {Name::L3, {"L3", "L3"}},
        {Name::R1, {"R1", "R1"}},
        {Name::R2, {"R2", "R2"}},
        {Name::R3, {"R3", "R3"}},
        {Name::Circle, {"Circle", "Rond"}},
        {Name::Cross, {"Cross", "Croix"}},
        {Name::Square, {"Square", "Carré"}},
        {Name::Triangle, {"Triangle", "Triangle"}},
        {Name::Share, {"Share", "Share"}},
        {Name::Options, {"Options", "Options"}},
        {Name::Home, {"PS / Home", "PS / Home"}},
        {Name::Touch, {"Touchpad", "Pavé tactile"}},
    };
    if (const auto it = names.find(input->GetButtonName(param)); it != names.end()) {
        return L(it->second.first, it->second.second);
    }
    // SDL numbers the buttons of a PlayStation controller: vendor 054c in its identifier.
    if (const std::string guid = param.Get("guid", "");
        guid.size() >= 12 && guid.substr(8, 4) == "4c05") {
        static constexpr std::array<std::pair<const char*, const char*>, 17> sony{{
            {"Cross", "Croix"},      {"Circle", "Rond"},       {"Square", "Carré"},
            {"Triangle", "Triangle"}, {"Create", "Create"},     {"PS", "PS"},
            {"Options", "Options"},  {"L3", "L3"},             {"R3", "R3"},
            {"L1", "L1"},            {"R1", "R1"},             {"Up", "Haut"},
            {"Down", "Bas"},         {"Left", "Gauche"},       {"Right", "Droite"},
            {"Touchpad", "Pavé tactile"}, {"Microphone", "Micro"},
        }};
        if (const int at = param.Get("button", -1); at >= 0 && at < static_cast<int>(sony.size())) {
            return L(sony[at].first, sony[at].second);
        }
        if (const int axis = param.Get("axis", -1); axis == 4 || axis == 5) {
            return axis == 4 ? QStringLiteral("L2") : QStringLiteral("R2");
        }
    }
    if (param.Has("axis_x")) {
        return L("Stick", "Stick");
    }
    if (param.Has("axis")) {
        return L("Axis %1", "Axe %1").arg(QString::fromStdString(param.Get("axis", "")));
    }
    if (param.Has("button")) {
        return L("Button %1", "Bouton %1").arg(QString::fromStdString(param.Get("button", "")));
    }
    if (param.Has("hat")) {
        return L("Arrows", "Croix directionnelle");
    }
    return QString::fromStdString(param.Get("engine", ""));
}

void HomeMenus::Listen(QString what, bool stick,
                       std::function<void(const Common::ParamPackage&)> set) {
    set_input = std::move(set);
    view->SetMessage(what);
    // Once the button that opened this is let go.
    QTimer::singleShot(350, this, [this, stick] {
        view->keyboard_taker = [this](int key, bool pressed) {
            pressed ? input->GetKeyboard()->PressKey(key) : input->GetKeyboard()->ReleaseKey(key);
        };
        input->BeginMapping(stick ? InputCommon::Polling::InputType::Stick
                                  : InputCommon::Polling::InputType::Button);
        listen_poll.start();
        listen_end.start(6000);
    });
}

void HomeMenus::StopListening() {
    listen_poll.stop();
    listen_end.stop();
    input->StopMapping();
    set_input = {};
    view->keyboard_taker = {};
    input->GetKeyboard()->ReleaseAllKeys();
    // The button just chosen must not also work this screen.
    QTimer::singleShot(350, this, [this] {
        view->SetMessage({});
        view->Reload();
    });
}

void HomeMenus::OpenButtons(int player) {
    view->Open({
        .title = L("Buttons of player %1", "Touches du joueur %1").arg(player + 1),
        .facts = {{QString{}, DeviceText(player)}},
        .rows =
            [this, player] {
                namespace B = Settings::NativeButton;
                const auto* const used = Used(system.HIDCore(), player);
                const NpadStyleIndex type = used->GetNpadStyleIndex(true);
                const bool left = type != NpadStyleIndex::JoyconRight;
                const bool right = type != NpadStyleIndex::JoyconLeft;
                const bool single = !left || !right;
                std::vector<Row> rows;
                int half = 0;
                const auto heading = [&](QString title) {
                    rows.push_back({.title = std::move(title), .heading = true, .half = half});
                };
                const auto button = [&](int index, QString name, const char* key = "",
                                        bool plain = false) {
                    rows.push_back(
                        {.title = plain ? QString{} : name,
                         .value = InputText(used->GetButtonParam(index)),
                         .act =
                             [this, player, index, name] {
                                 Listen(L("Press the button for “%1”",
                                          "Appuyez sur la touche pour « %1 »")
                                            .arg(name),
                                        false, [this, player, index](const Common::ParamPackage& p) {
                                            Change(system.HIDCore(), player, [&](const auto& all) {
                                                for (auto* const each : all) {
                                                    InputConflict::Free(*each, p);
                                                    each->SetButtonParam(index, p);
                                                }
                                            });
                                            hooks.save();
                                        });
                             },
                         .half = half,
                         .key = QString::fromLatin1(key),
                         .mark = index});
                };
                constexpr int Sticks = 1000; // Marks of the picture
                const QString stick_key = QStringLiteral("stick ");
                const auto stick = [&](int index, QString name) {
                    const QString key =
                        stick_key + QLatin1Char{index == Settings::NativeAnalog::LStick ? 'L' : 'R'};
                    const Common::ParamPackage now = used->GetStickParam(index);
                    const bool keys = now.Get("engine", "") == "analog_from_button";
                    if (!keys) {
                        rows.push_back(
                            {.title = name,
                             .value = InputText(now),
                             .act =
                                 [this, player, index, name] {
                                     Listen(L("Push the stick for “%1”: right, then up",
                                              "Poussez le stick pour « %1 » : à droite, puis en haut")
                                                .arg(name),
                                            true,
                                            [this, player, index](const Common::ParamPackage& p) {
                                                Change(system.HIDCore(), player,
                                                       [&](const auto& all) {
                                                           for (auto* const each : all) {
                                                               InputConflict::Free(*each, p);
                                                               each->SetStickParam(index, p);
                                                           }
                                                       });
                                                hooks.save();
                                            });
                                 },
                             .half = half,
                             .key = key,
                             .mark = Sticks + index});
                        return;
                    }
                    for (const auto& [side, side_name] :
                         {std::pair{"up", L("up", "haut")}, {"down", L("down", "bas")},
                          {"left", L("left", "gauche")}, {"right", L("right", "droite")}}) {
                        const QString full = name + QStringLiteral(" · ") + side_name;
                        rows.push_back(
                            {.title = full,
                             .value = InputText(Common::ParamPackage{now.Get(side, "")}),
                             .act =
                                 [this, player, index, side = std::string{side}, full] {
                                     Listen(L("Press the key for “%1”",
                                              "Appuyez sur la touche pour « %1 »")
                                                .arg(full),
                                            false,
                                            [this, player, index,
                                             side](const Common::ParamPackage& p) {
                                                Change(system.HIDCore(), player,
                                                       [&](const auto& all) {
                                                           for (auto* const each : all) {
                                                               InputConflict::Free(*each, p);
                                                               auto whole = each->GetStickParam(index);
                                                               whole.Set(side, p.Serialize());
                                                               each->SetStickParam(index, whole);
                                                           }
                                                       });
                                                hooks.save();
                                            });
                                 },
                             .half = half,
                             .key = key,
                             .mark = Sticks + index});
                    }
                };
                if (left) {
                    half = 0;
                    heading(L("Left side", "Côté gauche"));
                    button(B::ZL, QStringLiteral("ZL"), "ZL", true);
                    button(B::L, QStringLiteral("L"), "L", true);
                    button(B::Minus, QStringLiteral("-"), "-", true);
                    stick(Settings::NativeAnalog::LStick, L("Left stick", "Stick gauche"));
                    button(B::LStick, L("Pressed", "Appui"), "press L");
                    button(B::DUp, L("Up", "Haut"), "up");
                    button(B::DDown, L("Down", "Bas"), "down");
                    button(B::DLeft, L("Left", "Gauche"), "left");
                    button(B::DRight, L("Right", "Droite"), "right");
                    button(B::Screenshot, L("Capture", "Capture"), "capture");
                }
                if (right) {
                    half = 1;
                    heading(L("Right side", "Côté droit"));
                    button(B::ZR, QStringLiteral("ZR"), "ZR", true);
                    button(B::R, QStringLiteral("R"), "R", true);
                    button(B::Plus, QStringLiteral("+"), "+", true);
                    button(B::A, QStringLiteral("A"), "A", true);
                    button(B::B, QStringLiteral("B"), "B", true);
                    button(B::X, QStringLiteral("X"), "X", true);
                    button(B::Y, QStringLiteral("Y"), "Y", true);
                    stick(Settings::NativeAnalog::RStick, L("Right stick", "Stick droit"));
                    button(B::RStick, L("Pressed", "Appui"), "press R");
                    button(B::Home, QStringLiteral("Home"), "home");
                }
                if (single || type == NpadStyleIndex::JoyconDual) {
                    if (left) {
                        half = 0;
                        button(B::SLLeft, L("Left Joy-Con", "Joy-Con gauche"), "SL");
                        button(B::SRLeft, L("Left Joy-Con", "Joy-Con gauche"), "SR");
                    }
                    if (right) {
                        half = 1;
                        button(B::SLRight, L("Right Joy-Con", "Joy-Con droit"), "SL");
                        button(B::SRRight, L("Right Joy-Con", "Joy-Con droit"), "SR");
                    }
                }
                return rows;
            },
        .closed = [this] { pad_picture.reset(); },
        .wide = true,
        .picture =
            [this, player, shown = -2](QPainter& p, const QRectF& area, int mark) mutable {
                if (!pad_picture) {
                    pad_picture = std::make_unique<PlayerControlPreview>(nullptr);
                    pad_picture->SetController(Used(system.HIDCore(), player));
                    shown = -2;
                }
                if (mark != shown) { // The chosen one blinks
                    shown = mark;
                    pad_picture->EndMapping();
                    if (mark >= 1000) {
                        pad_picture->BeginMappingAnalog(static_cast<std::size_t>(mark - 1000));
                    } else if (mark >= 0) {
                        pad_picture->BeginMappingButton(static_cast<std::size_t>(mark));
                    }
                }
                pad_picture->Draw(p, area, 6.0);
            },
    });
}
