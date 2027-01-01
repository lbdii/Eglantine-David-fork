// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#include <dwmapi.h>
#endif
#include <map>
#include <string_view>
#include <tuple>
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QTime>
#include <QWheelEvent>

#include "common/fs/safe_write.h"
#include "common/logging.h"
#include "yuzu/home/home_view.h"

namespace {
// Red grapes: a burgundy ground, pale rose ink, one gold for what is in progress.
const QColor Ground{0x5e, 0x0f, 0x24}, Ink{0xff, 0xe8, 0xe4}, Card{0x7a, 0x1c, 0x35},
    Soft{0x98, 0x30, 0x49}, Main{0xff, 0xd5, 0xcd}, OnMain{0x4a, 0x09, 0x19}, Dark{0x25, 0x06, 0x0f};
constexpr qreal TileRound = 0.075; ///< Of a picture's side


/// This screen's words: English, and French (the emulator's own translations do not have them).
QString T(const char* text) {
    const bool french = QLocale{}.language() == QLocale::French;
    static const std::map<std::string_view, const char*> words{
        {"Play with others",
         "Jouer à plusieurs"},
        {"less than a minute",
         "moins d'une minute"},
        {"%1 min",
         "%1 min"},
        {"%1 h %2",
         "%1 h %2"},
        {"Never played",
         "Jamais lancé"},
        {"%1 played",
         "%1 de jeu"},
        {"last time today",
         "dernière partie aujourd'hui"},
        {"last time yesterday",
         "dernière partie hier"},
        {"last time on %1",
         "dernière partie le %1"},
        {"All games",
         "Tous les jeux"},
        {"Controllers",
         "Manettes"},
        {"Quit",
         "Quitter"},
        {"Switch 1 firmware: %1",
         "Firmware Switch 1 : %1"},
        {"none",
         "aucun"},
        {"Switch 1 or 2",
         "Switch 1 ou 2"},
        {"In progress",
         "En cours"},
        {"Play",
         "Jouer"},
        {"Options",
         "Options"},
        {"Choose",
         "Choisir"},
        {"Change",
         "Changer"},
        {"Back",
         "Retour"},
        {"Close",
         "Fermer"},
        {"Space",
         "Espace"},
        {"Erase",
         "Effacer"},
        {"Capitals",
         "Majuscules"},
        {"Done",
         "Valider"},
        {"Type",
         "Écrire"},
        {"Add a folder",
         "Ajouter un dossier"},
        {"Look for new games",
         "Chercher de nouveaux jeux"},
        {"Settings",
         "Réglages"},
        {"Your games appear here by themselves, with their picture and their settings.",
         "Vos jeux apparaissent ici tout seuls, avec leur image et leurs réglages."},
        {"Looking for your games…",
         "Recherche de vos jeux…"},
        {"Add games",
         "Ajouter des jeux"},
        {"Resume",
         "Reprendre"},
        {"Back to the game",
         "Retour au jeu"},
        {"In progress, waiting for you",
         "En cours, le jeu vous attend"},
    };
    const auto it = french ? words.find(text) : words.end();
    return QString::fromUtf8(it != words.end() ? it->second : text);
}

QFont FontOf(qreal pixels, int weight) {
    QFont font{QStringLiteral("Segoe UI")};
    font.setPixelSize(std::max(1, static_cast<int>(std::lround(pixels))));
    font.setWeight(static_cast<QFont::Weight>(weight));
    return font;
}

QPainterPath Rounded(const QRectF& area, qreal radius) {
    QPainterPath path;
    path.addRoundedRect(area, radius, radius);
    return path;
}

/// The icon stretched, darkened and very soft: a scaled-down copy scaled up again.
QPixmap Backdrop(const QPixmap& icon) {
    if (icon.isNull()) {
        return {};
    }
    QImage small = icon.toImage().scaled(12, 12, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    small = small.scaled(96, 96, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    return QPixmap::fromImage(
        small.scaled(512, 512, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
}

/// Fills the area with the pixmap, cut to keep its proportions.
void Cover(QPainter& p, const QRectF& area, const QPixmap& pixmap) {
    if (pixmap.isNull() || area.isEmpty()) {
        return;
    }
    const QSizeF size = pixmap.size();
    const qreal scale = std::max(area.width() / size.width(), area.height() / size.height());
    const QSizeF part{area.width() / scale, area.height() / scale};
    p.drawPixmap(area, pixmap,
                 QRectF{(size.width() - part.width()) / 2, (size.height() - part.height()) / 2,
                        part.width(), part.height()});
}

QString Hours(quint64 seconds) {
    if (seconds < 60) {
        return T("less than a minute");
    }
    const quint64 minutes = seconds / 60;
    return minutes < 60 ? T("%1 min").arg(minutes)
                        : T("%1 h %2")
                              .arg(minutes / 60)
                              .arg(minutes % 60, 2, 10, QLatin1Char{'0'});
}
} // Anonymous namespace

/// Calls once for each picture the screen shows: a timer falls beside them, and what glides jerks.
class ScreenPace {
public:
    explicit ScreenPace([[maybe_unused]] QObject* to, [[maybe_unused]] std::function<void()> tick) {
#ifdef _WIN32
        thread = std::jthread{[to, tick = std::move(tick)](std::stop_token stop) {
            const auto waiting = std::make_shared<std::atomic_bool>();
            while (!stop.stop_requested()) {
                if (FAILED(DwmFlush())) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{7});
                }
                if (!waiting->exchange(true)) {
                    QMetaObject::invokeMethod(
                        to,
                        [waiting, tick] {
                            *waiting = false;
                            tick();
                        },
                        Qt::QueuedConnection);
                }
            }
        }};
#endif
    }

private:
    std::jthread thread;
};

HomeView::~HomeView() = default;

HomeView::HomeView(QString version_, QPixmap logo_, QString state_file_, QWidget* parent)
    : QWidget{parent}, version{std::move(version_)}, logo{std::move(logo_)},
      state_file{std::move(state_file_)} {
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMinimumSize(640, 400);
    animation.setTimerType(Qt::PreciseTimer); // The others come every 15.6 ms at best
    animation.setInterval(7);
    connect(&animation, &QTimer::timeout, this, &HomeView::Animate);
    clock.setInterval(5000);
    connect(&clock, &QTimer::timeout, this, &HomeView::Changed);
    clock.start();
    glow.setTimerType(Qt::PreciseTimer);
    glow.setInterval(16);
    connect(&glow, &QTimer::timeout, this, &HomeView::GlowRing);
    pace.start();
    LoadState();
}

qreal HomeView::PanelWidth() const {
    return full_panel ? static_cast<qreal>(width())
                      : std::min((wide_panel ? 860 : 620) * Unit(), static_cast<qreal>(width()));
}

qreal HomeView::Unit() const {
    return std::clamp(std::min(width() / 1600.0, height() / 900.0), 0.45, 3.0);
}

void HomeView::LoadState() {
    Common::FS::RestoreIfLost(state_file.toStdWString());
    QFile file{state_file};
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    const QJsonObject state = QJsonDocument::fromJson(file.readAll()).object();
    sounds = state[QStringLiteral("sounds")].toBool(true);
    console = state[QStringLiteral("console")].toInt(2) == 1 ? 1 : 2;
    const QJsonObject last = state[QStringLiteral("last_played")].toObject();
    for (auto it = last.begin(); it != last.end(); ++it) {
        played.emplace_back(it.key().toULongLong(nullptr, 16),
                            static_cast<qint64>(it.value().toDouble()));
    }
    LoadGames(state);
}

void HomeView::SaveState() const {
    QJsonObject last;
    for (const auto& [id, when] : played) {
        last[QString::number(id, 16)] = static_cast<double>(when);
    }
    QJsonArray games;
    std::vector<const Entry*> all;
    for (const auto* const list : {&entries, &others}) {
        for (const Entry& entry : *list) {
            all.push_back(&entry);
        }
    }
    for (const Entry* const each : all) {
        const Entry& entry = *each;
        const Game& game = entry.game;
        const auto mark = icon_marks.find(game.program_id);
        games.append(QJsonObject{
            {QStringLiteral("id"), QString::number(game.program_id, 16)},
            {QStringLiteral("path"), game.path},
            {QStringLiteral("title"), game.title},
            {QStringLiteral("version"), game.version},
            {QStringLiteral("launched"), static_cast<double>(entry.last_played)},
            {QStringLiteral("played"), static_cast<double>(game.play_seconds)},
            {QStringLiteral("console"), game.console},
            {QStringLiteral("icon"), mark != icon_marks.end() ? mark->second : QString{}},
        });
    }
    const QByteArray text = QJsonDocument{QJsonObject{{QStringLiteral("last_played"), last},
                                                      {QStringLiteral("games"), games},
                                                      {QStringLiteral("console"), console},
                                                      {QStringLiteral("sounds"), sounds}}}
                                .toJson();
    Common::FS::ReplaceSafely(state_file.toStdWString(), [&text](FILE* file) {
        return std::fwrite(text.constData(), 1, static_cast<size_t>(text.size()), file) ==
               static_cast<size_t>(text.size());
    });
}

QString HomeView::IconFile(quint64 program_id) const {
    return QFileInfo{state_file}.absolutePath() + QStringLiteral("/home_icons/%1.png").arg(program_id, 16, 16, QLatin1Char{'0'});
}

/// The games as they were last found: shown at once, before the disks are looked at, and when a
/// game was started from outside, which leaves no time for that.
void HomeView::LoadGames(const QJsonObject& state) {
    std::vector<Game> games;
    for (const QJsonValue& value : state[QStringLiteral("games")].toArray()) {
        const QJsonObject each = value.toObject();
        Game game{
            .program_id = each[QStringLiteral("id")].toString().toULongLong(nullptr, 16),
            .path = each[QStringLiteral("path")].toString(),
            .title = each[QStringLiteral("title")].toString(),
            .version = each[QStringLiteral("version")].toString(),
            .icon = {},
            .last_launch = static_cast<qint64>(each[QStringLiteral("launched")].toDouble()),
            .play_seconds = static_cast<quint64>(each[QStringLiteral("played")].toDouble()),
            .console = each[QStringLiteral("console")].toInt(2) == 1 ? 1 : 2,
        };
        if (!QFileInfo::exists(game.path)) {
            continue;
        }
        game.icon.load(IconFile(game.program_id));
        icon_marks[game.program_id] = each[QStringLiteral("icon")].toString();
        games.push_back(std::move(game));
    }
    if (!games.empty()) {
        loading_games = true;
        SetGames(std::move(games));
        loading_games = false;
    }
}

/// Tells a picture from another without comparing them whole.
static QString MarkOf(const QPixmap& icon) {
    if (icon.isNull()) {
        return {};
    }
    const QImage small = icon.toImage()
                             .scaled(24, 24, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                             .convertToFormat(QImage::Format_ARGB32);
    return QString::number(qHashBits(small.constBits(), static_cast<size_t>(small.sizeInBytes()), 1), 16);
}

void HomeView::SetGames(std::vector<Game> games) {
    for (const Game& game : games) {
        const QString mark = loading_games ? QString{} : MarkOf(game.icon);
        if (!loading_games && icon_marks[game.program_id] != mark) {
            icon_marks[game.program_id] = mark;
            const QString file = IconFile(game.program_id);
            QDir{}.mkpath(QFileInfo{file}.absolutePath());
            game.icon.save(file, "PNG");
        }
    }
    const quint64 kept = OnGame() ? entries[selected].game.program_id : 0;
    looked = true;
    entries.clear();
    others.clear();
    for (Game& game : games) {
        Entry entry;
        const auto it = std::ranges::find(played, game.program_id,
                                          &std::pair<quint64, qint64>::first);
        entry.last_played = std::max(it != played.end() ? it->second : 0, game.last_launch);
        entry.backdrop = Backdrop(game.icon);
        entry.game = std::move(game);
        (entry.game.console == console ? entries : others).push_back(std::move(entry));
    }
    // Played before this screen existed: the longest first, before those never played.
    for (auto* const list : {&entries, &others}) {
        std::ranges::stable_sort(*list, [](const Entry& a, const Entry& b) {
            return std::tuple{a.last_played, a.game.play_seconds} >
                   std::tuple{b.last_played, b.game.play_seconds};
        });
    }
    selected = 0;
    if (kept != 0) {
        for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
            selected = entries[i].game.program_id == kept ? i : selected;
        }
    }
    if (!loading_games) {
        SaveState();
    }
    Changed();
}

void HomeView::NotePlayed(quint64 program_id) {
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const auto it = std::ranges::find(played, program_id, &std::pair<quint64, qint64>::first);
    if (it != played.end()) {
        it->second = now;
    } else {
        played.emplace_back(program_id, now);
    }
    if (std::ranges::any_of(others, [program_id](const Entry& e) {
            return e.game.program_id == program_id;
        })) {
        ShowConsole(3 - console);
    }
    SaveState();
    const auto entry = std::ranges::find(entries, program_id,
                                         [](const Entry& e) { return e.game.program_id; });
    if (entry != entries.end()) {
        entry->last_played = now;
        std::rotate(entries.begin(), entry, entry + 1);
        selected = 0;
        zone = Zone::Games;
        CloseAllPages();
        panel_shown = 0;
        grid = false;
        slide = -1;
        Changed();
    }
}

QString HomeView::Subtitle(const Entry& entry) const {
    if (running != 0 && entry.game.program_id == running) {
        return T("In progress, waiting for you");
    }
    if (entry.last_played == 0 && entry.game.play_seconds == 0) {
        return T("Never played");
    }
    QString text = T("%1 played").arg(Hours(entry.game.play_seconds));
    if (entry.last_played != 0) {
        const QDate day = QDateTime::fromSecsSinceEpoch(entry.last_played).date();
        const qint64 days = day.daysTo(QDate::currentDate());
        text += QStringLiteral(" · ") + (days <= 0   ? T("last time today")
                                         : days == 1 ? T("last time yesterday")
                                                     : T("last time on %1").arg(
                                                           QLocale{}.toString(day, QLocale::ShortFormat)));
    }
    return text;
}


// ---- What the player does ----

void HomeView::ShowConsole(int which) {
    if (which == console || (which != 1 && which != 2)) {
        return;
    }
    console = which;
    std::swap(entries, others);
    selected = 0;
    slide = -1;
    ring_from = {};
    for (Entry& entry : others) {
        entry.tile = {};
    }
    if (!loading_games) {
        SaveState();
    }
    emit ConsoleChanged(console);
    Changed();
}

void HomeView::SetFirmware(const QString& text) {
    firmware = text;
    Changed();
}

void HomeView::Options() {
    if (OnGame()) {
        Chime(HomeSounds::Sound::Accept);
        emit OptionsRequested(entries[selected].game);
    }
}

void HomeView::Open(Page page) {
    if (!pages.empty()) {
        pages.back().row = row;
    }
    page.row = std::max(page.row, 0);
    wide_panel = page.wide;
    full_panel = page.picture != nullptr;
    row = page.row;
    scroll = 0;
    pages.push_back(std::move(page));
    Reload();
    frame.start();
    animation.start();
}

void HomeView::ClosePage() {
    if (pages.empty()) {
        return;
    }
    const auto closed = std::move(pages.back().closed);
    pages.pop_back();
    row = pages.empty() ? 0 : pages.back().row;
    wide_panel = pages.empty() ? wide_panel : pages.back().wide;
    full_panel = pages.empty() ? full_panel : pages.back().picture != nullptr;
    scroll = 0;
    if (closed) {
        closed();
    }
    Reload();
    frame.start();
    animation.start();
}

void HomeView::CloseAllPages() {
    while (!pages.empty()) {
        ClosePage();
    }
}

void HomeView::Reload() {
    // Kept until the end of the turn: this may be called by one of its rows.
    rows = pages.empty() || !pages.back().rows ? std::vector<Row>{} : pages.back().rows();
    const int count = static_cast<int>(rows.size());
    row = std::clamp(row, 0, std::max(count - 1, 0));
    while (row < count - 1 && rows[row].heading) {
        ++row;
    }
    Changed();
}

void HomeView::ChooseMain() {
    auto to = std::ranges::find_if(rows, [](const Row& r) { return r.main && !r.off; });
    if (to == rows.end()) {
        to = std::ranges::find_if(rows, [](const Row& r) { return r.act && !r.off; });
    }
    if (to != rows.end()) {
        row = static_cast<int>(to - rows.begin());
        Changed();
    }
}

void HomeView::SetRunning(quint64 program_id) {
    running = program_id;
    Changed();
}

void HomeView::SetMessage(QString text) {
    message = std::move(text);
    Changed();
}

void HomeView::SetSounds(bool on) {
    sounds = on;
    SaveState();
}

void HomeView::StepRow(int by) {
    if (row >= static_cast<int>(rows.size()) || !rows[row].step || rows[row].off) {
        return Chime(HomeSounds::Sound::Edge);
    }
    Chime(HomeSounds::Sound::Move);
    const auto step = rows[row].step;
    step(by);
    Reload();
}

void HomeView::ActRow() {
    if (row >= static_cast<int>(rows.size()) || rows[row].off) {
        return Chime(HomeSounds::Sound::Edge);
    }
    Chime(HomeSounds::Sound::Accept);
    const auto act = rows[row].act;
    const auto step = rows[row].step;
    if (act) {
        act();
    } else if (step) {
        step(1);
    }
    Reload();
}

void HomeView::Select(int index) {
    index = std::clamp(index, 0, Count() - 1);
    zone = Zone::Games;
    if (index != selected) {
        selected = index;
        // Going on, it goes on: from zero again at each step of a held direction, it jerked.
        if (!animation.isActive()) {
            frame.start();
            animation.start();
        }
    }
    Changed();
}

void HomeView::Spread(bool on) {
    grid = on;
    zone = Zone::Games;
    slide = -1; // Straight to its place
    ring_from = {};
    Changed();
}

void HomeView::Move(int dx, int dy) {
    if (!pages.empty()) {
        if (OnPicture()) { // Two columns
            const int half = row < static_cast<int>(rows.size()) ? rows[row].half : -1;
            const auto place = [&](int of, int upto) {
                return static_cast<int>(std::count_if(
                    rows.begin(), rows.begin() + upto,
                    [&](const Row& r) { return r.half == of && !r.heading; }));
            };
            const int to_half = dx == 0 ? half : dx < 0 ? 0 : 1;
            const int many = place(to_half, static_cast<int>(rows.size()));
            const int from = place(half, row);
            int to = dx == 0 ? from + dy : std::min(from, many - 1);
            if (to < 0 || to >= many || (dx != 0 && to_half == half)) {
                return Chime(HomeSounds::Sound::Edge);
            }
            for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
                if (rows[i].half == to_half && !rows[i].heading && to-- == 0) {
                    row = i;
                    break;
                }
            }
            Chime(HomeSounds::Sound::Move);
            return Changed();
        }
        if (dx != 0) {
            return StepRow(dx);
        }
        int to = row + dy;
        while (to >= 0 && to < static_cast<int>(rows.size()) && rows[to].heading) {
            to += dy;
        }
        if (to < 0 || to >= static_cast<int>(rows.size())) {
            return Chime(HomeSounds::Sound::Edge);
        }
        row = to;
        Chime(HomeSounds::Sound::Move);
        return Changed();
    }
    const auto where = [this] { return std::tuple{zone, selected, tool}; };
    const auto before = where();
    if (zone == Zone::Dock) {
        tool = std::clamp(tool + dx, 0, static_cast<int>(Tool::Count) - 1);
        zone = dy < 0 ? Zone::Games : zone;
    } else if (zone == Zone::Tabs) {
        if (dx != 0) {
            const int was = console;
            ShowConsole(dx < 0 ? 2 : 1); // As they are drawn: the Switch 2 first
            zone = Zone::Tabs;
            Chime(was != console ? HomeSounds::Sound::Move : HomeSounds::Sound::Edge);
            return;
        }
        zone = dy > 0 ? Zone::Games : zone;
    } else {
        const int to = selected + dx + dy * columns;
        if (dy < 0 && to < 0) {
            zone = Zone::Tabs;
        } else if (to >= 0 && to < Count()) {
            Select(to);
        } else if (dy > 0 && selected / columns < (Count() - 1) / columns) {
            Select(Count() - 1); // The last line is shorter
        } else if (dy > 0 && !grid) {
            zone = Zone::Dock;
        }
    }
    Chime(where() != before ? HomeSounds::Sound::Move : HomeSounds::Sound::Edge);
    Changed();
}

void HomeView::Accept() {
    if (!pages.empty()) {
        return ActRow();
    }
    if (zone == Zone::Tabs) {
        Chime(HomeSounds::Sound::Accept);
        zone = Zone::Games;
        return Changed();
    }
    if (zone == Zone::Dock) {
        Chime(HomeSounds::Sound::Accept);
        switch (static_cast<Tool>(tool)) {
        case Tool::AllGames:
            return Spread(true);
        case Tool::Controllers:
            return emit ControllersRequested();
        case Tool::Online:
            return emit OnlineRequested();
        case Tool::Search:
            return emit RefreshRequested();
        case Tool::Settings:
            return emit SettingsRequested();
        case Tool::Quit:
            return emit QuitRequested();
        case Tool::Count:
            return;
        }
    } else if (OnGame()) {
        Chime(HomeSounds::Sound::Start);
        emit PlayRequested(entries[selected].game.path, entries[selected].game.program_id);
    } else {
        Chime(HomeSounds::Sound::Accept);
        emit AddFolderRequested();
    }
}

void HomeView::Back() {
    if (!pages.empty()) {
        Chime(HomeSounds::Sound::Back);
        return ClosePage();
    }
    if (zone != Zone::Games) {
        Chime(HomeSounds::Sound::Back);
        zone = Zone::Games;
        Changed();
    } else if (grid) {
        Chime(HomeSounds::Sound::Back);
        Spread(false);
    }
}

void HomeView::HandleKey(int key) {
    if (!message.isEmpty() && !asking) { // A question asked meanwhile is on top
        return;
    }
    if (asking) {
        return AskKey(key);
    }
    if (typing) {
        return TypeKey(key);
    }
    switch (key) {
    case Qt::Key_Left:
        return Move(-1, 0);
    case Qt::Key_Right:
        return Move(1, 0);
    case Qt::Key_Up:
        return Move(0, -1);
    case Qt::Key_Down:
        return Move(0, 1);
    case Qt::Key_Enter:
    case Qt::Key_Return:
    case Qt::Key_Space:
        return Accept();
    case Qt::Key_Escape:
    case Qt::Key_Backspace:
        return Back();
    case Qt::Key_PageUp: // The controller's L and R
    case Qt::Key_PageDown:
        if (pages.empty()) {
            Chime(HomeSounds::Sound::Move);
            ShowConsole(3 - console);
        }
        return;
    case Qt::Key_X:
    case Qt::Key_Settings: // The controller's X
        return pages.empty() ? Options() : void();
    case Qt::Key_P:
    case Qt::Key_Menu: // The controller's +
        if (!pages.empty()) {
            Chime(HomeSounds::Sound::Back);
            return CloseAllPages();
        }
        Chime(HomeSounds::Sound::Accept);
        emit SettingsRequested();
        return;
    case Qt::Key_Home:
    case Qt::Key_HomePage: // The controller's Home
        if (!pages.empty()) {
            Chime(HomeSounds::Sound::Back);
            CloseAllPages();
        } else if (running != 0) {
            Chime(HomeSounds::Sound::Start);
            emit ResumeRequested();
        }
        return;
    default:
        return;
    }
}

bool HomeView::focusNextPrevChild(bool) {
    return false; // Tab is a key like another here
}

bool HomeView::event(QEvent* event) {
    if (event->type() == QEvent::ShortcutOverride && (keyboard_taker || typing)) {
        event->accept(); // A key to be noted, not the shortcut it may already be
        return true;
    }
    if (event->type() == QEvent::ShortcutOverride &&
        static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape &&
        (asking || !pages.empty() || grid || zone != Zone::Games)) {
        event->accept(); // One step back first; out of the full screen only from the first screen
        return true;
    }
    return QWidget::event(event);
}

void HomeView::keyReleaseEvent(QKeyEvent* event) {
    if (keyboard_taker && !event->isAutoRepeat()) {
        keyboard_taker(event->key(), false);
        return;
    }
    QWidget::keyReleaseEvent(event);
}

void HomeView::keyPressEvent(QKeyEvent* event) {
    if (keyboard_taker) {
        if (!event->isAutoRepeat()) {
            keyboard_taker(event->key(), true);
        }
        return;
    }
    if (typing && !asking) { // A real keyboard types for real
        const QString text = event->text();
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            EndTyping(true);
        } else if (event->key() == Qt::Key_Escape) {
            EndTyping(false);
        } else if (event->key() == Qt::Key_Backspace) {
            typing->text.chop(1);
            Changed();
        } else if (!text.isEmpty() && text[0].isPrint()) {
            if (typing->text.size() < typing->most) {
                typing->text += text;
                Changed();
            }
        } else {
            TypeKey(event->key());
        }
        return;
    }
    if (event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) {
        QWidget::keyPressEvent(event);
        return;
    }
    switch (event->key()) {
    case Qt::Key_F11:
        QWidget::keyPressEvent(event);
        return;
    default:
        HandleKey(event->key());
    }
}

void HomeView::mousePressEvent(QMouseEvent* event) {
    const QPointF at = event->position();
    if (!message.isEmpty() && !asking) { // A question asked meanwhile is on top
        return;
    }
    if (asking) {
        for (size_t i = 0; i < answer_areas.size(); ++i) {
            if (answer_areas[i].contains(at)) {
                asking->at = static_cast<int>(i);
                return AskKey(Qt::Key_Enter);
            }
        }
        return;
    }
    if (typing) {
        for (size_t line = 0; line < letter_areas.size(); ++line) {
            for (size_t column = 0; column < letter_areas[line].size(); ++column) {
                if (letter_areas[line][column].contains(at)) {
                    typing->line = static_cast<int>(line);
                    typing->column = static_cast<int>(column);
                    return PressLetter();
                }
            }
        }
        return;
    }
    if (!pages.empty()) {
        for (size_t i = 0; i < row_areas.size(); ++i) {
            const QRectF& area = row_areas[i];
            if (!area.contains(at) || rows[i].heading) {
                continue;
            }
            row = static_cast<int>(i);
            Changed();
            // On the right of a choice, its arrows.
            if (rows[i].step && at.x() > area.right() - 320 * Unit()) {
                return StepRow(at.x() > area.right() - 160 * Unit() ? 1 : -1);
            }
            return ActRow();
        }
        if (at.x() < width() - PanelWidth()) {
            Back();
        }
        return;
    }
    // The last drawn is on top.
    for (auto it = spots.rbegin(); it != spots.rend(); ++it) {
        if (!it->area.contains(at)) {
            continue;
        }
        const Spot spot = *it;
        if (spot.zone == Zone::Games) {
            if (zone == Zone::Games && spot.index == selected) {
                return Accept();
            }
            Chime(HomeSounds::Sound::Move);
            return Select(spot.index);
        }
        if (spot.zone == Zone::Tabs) {
            Chime(HomeSounds::Sound::Move);
            zone = Zone::Games;
            return ShowConsole(spot.index);
        }
        zone = spot.zone;
        tool = spot.index;
        Changed();
        return Accept();
    }
}

void HomeView::wheelEvent(QWheelEvent* event) {
    if (event->angleDelta().y() == 0 || !message.isEmpty()) {
        return;
    }
    if (!pages.empty()) {
        Move(0, event->angleDelta().y() < 0 ? 1 : -1);
    } else {
        Select(selected + (event->angleDelta().y() < 0 ? 1 : -1));
    }
}

void HomeView::resizeEvent(QResizeEvent*) {
    Changed();
}

void HomeView::showEvent(QShowEvent*) {
    setFocus();
    glow.start();
#ifdef _WIN32
    screen_pace = std::make_unique<ScreenPace>(this, [this] { Tick(); });
    animation.setInterval(1000); // Only if the screen stops giving its pace
    glow.setInterval(1000);
#endif
}

void HomeView::hideEvent(QHideEvent*) {
    glow.stop();
    screen_pace.reset();
    scene = {}; // Windows' worth of memory, of no use to a game
    for (Entry& entry : entries) {
        entry.tile = {};
    }
    dirty = true;
}

void HomeView::Changed() {
    dirty = true;
    update();
}

void HomeView::Chime(HomeSounds::Sound sound) const {
    if (sounds) {
        HomeSounds::Play(sound);
    }
}

void HomeView::Tick() {
    if (animation.isActive()) {
        return Animate();
    }
    // The light around the choice is slow: 60 a second do, but its glide takes them all.
    if ((ring_move.isValid() && ring_move.elapsed() < 220) || !glowed.isValid() ||
        glowed.elapsed() >= 15) {
        glowed.start();
        GlowRing();
    }
}

void HomeView::Animate() {
    const qreal step = 1.0 - std::exp(-static_cast<qreal>(frame.restart()) / 70.0);
    bool moving = false;
    slide += (slide_goal - slide) * step;
    if (std::abs(slide_goal - slide) < 0.4) {
        slide = slide_goal;
    } else {
        moving = true;
    }
    const qreal goal = !pages.empty() ? 1.0 : 0.0;
    panel_shown += (goal - panel_shown) * step;
    if (std::abs(goal - panel_shown) < 0.004) {
        panel_shown = goal;
    } else {
        moving = true;
    }
    if (!moving) {
        animation.stop();
        if (drawn > 2) {
            LOG_INFO(Frontend, "Home: {} pictures, {:.1f} ms each to draw, {:.1f} ms the slowest",
                     drawn, drawing / drawn, slowest);
        }
        drawn = 0;
        drawing = slowest = 0;
    }
    Changed();
}

// ---- Drawing ----

void HomeView::SetRing(const QRectF& area, qreal radius) {
    const std::array<int, 4> choice =
        asking        ? std::array{-3, asking->at, 0, 0}
        : typing      ? std::array{-2, typing->line, typing->column, 0}
        : pages.empty() ? std::array{0, static_cast<int>(zone), selected, tool}
                      : std::array{static_cast<int>(pages.size()), row, 0, 0};
    if (choice != ring_choice) {
        ring_choice = choice;
        ring_from = ring;
        ring_from_radius = ring_radius;
        ring_move.start();
    }
    ring_goal = area;
    ring_goal_radius = radius;
}

/// Where the frame is on its way to the choice, which may be moving too: it arrives on time.
void HomeView::PlaceRing() {
    constexpr qreal Travel = 170;
    const qreal left =
        ring_from.isEmpty() || !ring_move.isValid()
            ? 0.0
            : 1.0 - std::min(1.0, static_cast<qreal>(ring_move.elapsed()) / Travel);
    const qreal keep = left * left * left;
    const auto between = [keep](qreal from, qreal to) { return to + (from - to) * keep; };
    ring.setCoords(between(ring_from.left(), ring_goal.left()),
                   between(ring_from.top(), ring_goal.top()),
                   between(ring_from.right(), ring_goal.right()),
                   between(ring_from.bottom(), ring_goal.bottom()));
    ring_radius = between(ring_from_radius, ring_goal_radius);
}

QRegion HomeView::RingRegion() const {
    const qreal out = 26 * Unit(), in = 22 * Unit();
    return QRegion{ring.adjusted(-out, -out, out, out).toAlignedRect()} -
           QRegion{ring.adjusted(in, in, -in, -in).toRect()};
}

/// A step of the frame around the choice: it glides to it, and its light goes round.
void HomeView::GlowRing() {
    if (!isActiveWindow()) {
        return;
    }
    if (animation.isActive()) {
        return; // Everything is drawn again at each of its steps
    }
    if (OnPicture() && (!pictured.isValid() || pictured.elapsed() >= 32)) {
        pictured.start(); // The buttons light up as they are pressed
        Changed();
        return;
    }
    const QRegion before = RingRegion();
    PlaceRing();
    update(before + RingRegion());
    if (ring_move.isValid() && ring_move.elapsed() > 400) {
        PrepareNeighbours();
    }
}

void HomeView::DrawRing(QPainter& p) {
    if (ring_goal.isEmpty()) {
        return;
    }
    const qreal u = Unit(), gap = 6 * u, seconds = pace.elapsed() / 1000.0;
    if (pages.empty() && panel_shown > 0) { // Under the panel sliding out
        p.setClipRect(QRectF{0, 0, width() - PanelWidth() * panel_shown, static_cast<qreal>(height())},
                      Qt::IntersectClip);
    }
    const QRectF line = ring.adjusted(-gap, -gap, gap, gap);
    const qreal round = std::min(ring_radius + gap, std::min(line.width(), line.height()) / 2);
    const qreal breath = 0.5 + 0.5 * std::sin(seconds * 3.2);
    p.setBrush(Qt::NoBrush);
    for (const auto& [wide, strong] : {std::pair{20.0, 26.0}, {13.0, 44.0}, {8.0, 70.0}}) {
        p.setPen(QPen(QColor{0x2b, 0x8c, 0xff, static_cast<int>(strong * (0.55 + 0.6 * breath))},
                      wide * u));
        p.drawRoundedRect(line, round, round);
    }
    QConicalGradient light{line.center(), -std::fmod(seconds * 150.0, 360.0)};
    const QColor deep{0x1f, 0x7a, 0xff}, bright{0xc4, 0xec, 0xff};
    light.setColorAt(0.0, bright);
    light.setColorAt(0.16, deep);
    light.setColorAt(0.42, deep);
    light.setColorAt(0.5, bright);
    light.setColorAt(0.66, deep);
    light.setColorAt(0.92, deep);
    light.setColorAt(1.0, bright);
    p.setPen(QPen(QBrush{light}, 5 * u));
    p.drawRoundedRect(line, round, round);
}

/// The scene is kept as a picture: the light around the choice moves without drawing it again.
void HomeView::paintEvent(QPaintEvent*) {
    QElapsedTimer spent;
    spent.start();
    const qreal ratio = devicePixelRatioF();
    if (dirty || scene.isNull()) {
        if (scene.size() != size() * ratio) {
            scene = QPixmap{size() * ratio};
            scene.setDevicePixelRatio(ratio);
        }
        QPainter p{&scene};
        DrawScene(p);
        dirty = false;
        PlaceRing();
    }
    QPainter p{this};
    p.setRenderHint(QPainter::Antialiasing);
    p.drawPixmap(0, 0, scene);
    DrawRing(p);
    p.end();
    if (animation.isActive()) {
        const double took = static_cast<double>(spent.nsecsElapsed()) / 1e6;
        ++drawn;
        drawing += took;
        slowest = std::max(slowest, took);
    }
}

void HomeView::DrawScene(QPainter& p) {
    ring_goal = {};
    p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform |
                     QPainter::TextAntialiasing);
    p.fillRect(rect(), Ground);
    spots.clear();
    const qreal u = Unit(), side = 52 * u;
    const QRectF inner{side, 20 * u, width() - 2 * side, height() - 26 * u};
    DrawTop(p, {inner.left(), inner.top(), inner.width(), 62 * u});
    const QRectF middle{inner.left(), inner.top() + 84 * u, inner.width(),
                        inner.height() - 84 * u - 66 * u};
    if (grid) {
        DrawGrid(p, middle);
    } else {
        constexpr qreal Dock = 150;
        DrawHome(p, middle.adjusted(0, 0, 0, -Dock * u));
        DrawDock(p, {middle.left(), middle.bottom() - Dock * u, middle.width(), Dock * u});
    }
    const QRectF hints{inner.left(), inner.bottom() - 54 * u, inner.width(), 50 * u};
    if (panel_shown > 0) {
        DrawPanel(p);
        if (!pages.empty() && !typing) {
            p.setClipRect(QRectF{0, 0, width() - PanelWidth() * panel_shown,
                                 static_cast<qreal>(height())});
            DrawHints(p, hints);
            p.setClipping(false);
        }
    } else if (!typing) {
        DrawHints(p, hints);
    }
    if (typing) {
        DrawTyping(p);
        DrawHints(p, hints);
    }
    if (asking) {
        DrawAsking(p);
    } else if (!message.isEmpty()) {
        DrawMessage(p);
    }
}

void HomeView::DrawTop(QPainter& p, const QRectF& area) {
    const qreal u = Unit();
    qreal x = area.left();
    if (!logo.isNull()) {
        p.drawPixmap(QRectF{x - 8 * u, area.top() - 6 * u, 74 * u, 74 * u}, logo,
                     QRectF{logo.rect()});
        x += 78 * u;
    }
    p.setPen(Ink);
    p.setFont(FontOf(27 * u, QFont::Bold));
    const QString name = QStringLiteral("Eglantine David'fork");
    p.drawText(QRectF{x, area.top(), area.width(), area.height()}, Qt::AlignVCenter, name);
    x += p.fontMetrics().horizontalAdvance(name) + 12 * u;
    p.setFont(FontOf(18 * u, QFont::Normal));
    p.drawText(QRectF{x, area.top() + 3 * u, area.width(), area.height()}, Qt::AlignVCenter,
               version);

    p.setFont(FontOf(27 * u, QFont::DemiBold));
    const QString time = QLocale{}.toString(QTime::currentTime(), QStringLiteral("HH:mm"));
    const qreal right = area.right() - p.fontMetrics().horizontalAdvance(time);
    p.drawText(QRectF{right, area.top(), area.right() - right, area.height()}, Qt::AlignVCenter,
               time);
    DrawTabs(p, area);
    p.setFont(FontOf(17 * u, QFont::Normal));
    p.setPen(QColor{Ink.red(), Ink.green(), Ink.blue(), 190});
    p.drawText(QRectF{area.left(), area.top(), right - area.left() - 28 * u, area.height()},
               Qt::AlignVCenter | Qt::AlignRight,
               T("Switch 1 firmware: %1").arg(firmware.isEmpty() ? T("none") : firmware));
}

/// One row of games for each console.
void HomeView::DrawTabs(QPainter& p, const QRectF& area) {
    const qreal u = Unit(), wide = 178 * u, high = 46 * u;
    const QRectF bar{area.center().x() - wide - 4 * u, area.center().y() - high / 2 - 4 * u,
                     2 * wide + 8 * u, high + 8 * u};
    p.setPen(Qt::NoPen);
    p.setBrush(QColor{255, 255, 255, 22});
    p.drawRoundedRect(bar, bar.height() / 2, bar.height() / 2);
    for (const int which : {2, 1}) {
        const QRectF tab{bar.left() + 4 * u + (which == 2 ? 0 : wide), bar.top() + 4 * u, wide,
                         high};
        const bool on = which == console;
        if (on) {
            p.setPen(Qt::NoPen);
            p.setBrush(Ink);
            p.drawRoundedRect(tab, high / 2, high / 2);
        }
        const int count = static_cast<int>((on ? entries : others).size());
        p.setPen(on ? Ground : Ink);
        p.setFont(FontOf(20 * u, QFont::DemiBold));
        p.drawText(tab, Qt::AlignCenter, QStringLiteral("Switch %1  ·  %2").arg(which).arg(count));
        spots.push_back({tab, Zone::Tabs, which});
        if (on && zone == Zone::Tabs && pages.empty()) {
            SetRing(tab, high / 2);
        }
    }
}

/// A picture at the size shown, corners included: made once, then only copied as things move.
void HomeView::PrepareTile(Entry& entry) const {
    const qreal ratio = devicePixelRatioF();
    const int pixels = std::max(1, static_cast<int>(std::lround(side * ratio)));
    if (entry.tile.width() == pixels) {
        return;
    }
    const QRectF all{0, 0, static_cast<qreal>(pixels), static_cast<qreal>(pixels)};
    QImage flat{pixels, pixels, QImage::Format_RGB32};
    flat.fill(Soft);
    QPainter p{&flat};
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    const QPixmap& picture = entry.game.icon.isNull() ? logo : entry.game.icon;
    if (entry.game.icon.hasAlphaChannel() || entry.game.icon.isNull()) {
        Cover(p, all, entry.backdrop);
        p.fillRect(all, QColor{Dark.red(), Dark.green(), Dark.blue(), 70});
    }
    if (!picture.isNull()) {
        const QImage scaled = picture.toImage().scaled(
            pixels, pixels, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
        p.drawImage(QPointF{(pixels - scaled.width()) / 2.0, (pixels - scaled.height()) / 2.0},
                    scaled);
    }
    p.end();
    QImage round{pixels, pixels, QImage::Format_ARGB32_Premultiplied};
    round.fill(Qt::transparent);
    QPainter q{&round};
    q.setRenderHint(QPainter::Antialiasing);
    q.setPen(Qt::NoPen);
    q.setBrush(QBrush{flat});
    q.drawRoundedRect(all, side * TileRound * ratio, side * TileRound * ratio);
    q.end();
    entry.tile = QPixmap::fromImage(std::move(round));
    entry.tile.setDevicePixelRatio(ratio);
}

/// The row goes where the choice asks, known only once it is laid out.
void HomeView::GlideToGoal() {
    if (slide < 0) {
        slide = slide_goal;
    } else if (std::abs(slide - slide_goal) > 0.4 && !animation.isActive()) {
        frame.start();
        animation.start();
    }
}

/// While nothing moves: the pictures of the games around, one a call. The far ones are let go.
void HomeView::PrepareNeighbours() {
    if (side <= 0 || !isVisible()) {
        return;
    }
    const int reach = 6 * columns;
    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        if (std::abs(i - selected) > reach + columns) {
            entries[i].tile = {};
        }
    }
    const int pixels = std::max(1, static_cast<int>(std::lround(side * devicePixelRatioF())));
    for (int away = 0; away <= reach; ++away) {
        for (const int i : {selected + away, selected - away}) {
            if (i >= 0 && i < static_cast<int>(entries.size()) &&
                entries[i].tile.width() != pixels) {
                PrepareTile(entries[i]);
                return;
            }
        }
    }
}

void HomeView::DrawTile(QPainter& p, int index, const QRectF& area) {
    const qreal u = Unit(), ratio = devicePixelRatioF(), round = side * TileRound;
    if (index < static_cast<int>(entries.size())) {
        PrepareTile(entries[index]);
        p.drawPixmap(QPointF{std::round(area.left() * ratio) / ratio,
                             std::round(area.top() * ratio) / ratio},
                     entries[index].tile);
        if (Running(index)) {
            p.setFont(FontOf(std::min(19 * u, side * 0.085), QFont::DemiBold));
            const QString words = T("In progress");
            const qreal high = p.fontMetrics().height() * 1.6;
            const qreal wide = p.fontMetrics().horizontalAdvance(words) + high * 1.1;
            const QRectF tag{area.center().x() - wide / 2, area.bottom() - high - side * 0.05,
                             wide, high};
            p.setPen(QPen(QColor{255, 255, 255, 150}, 1.5 * u));
            p.setBrush(QColor{0x3a, 0x0a, 0x1a, 235});
            p.drawRoundedRect(tag, high / 2, high / 2);
            p.setPen(Qt::white);
            p.drawText(tag, Qt::AlignCenter, words);
        }
    } else { // The one that adds games
        p.setPen(QPen(QColor{Ink.red(), Ink.green(), Ink.blue(), 90}, 2.5 * u, Qt::DashLine));
        p.setBrush(QColor{255, 255, 255, 14});
        p.drawRoundedRect(area.adjusted(1.5 * u, 1.5 * u, -1.5 * u, -1.5 * u), round, round);
        p.setPen(QPen(Ink, 6 * u, Qt::SolidLine, Qt::RoundCap));
        const QPointF c = area.center();
        const qreal arm = side * 0.09;
        p.drawLine(c - QPointF{arm, 0}, c + QPointF{arm, 0});
        p.drawLine(c - QPointF{0, arm}, c + QPointF{0, arm});
    }
    spots.push_back({area, Zone::Games, index});
    if (index == selected && pages.empty() && zone == Zone::Games) {
        SetRing(area, round);
    }
}

/// The games on as many lines as fit over the dock, the last played first. The pictures are as large
/// as it takes to see them all; only with many more games do the lines slide.
void HomeView::DrawHome(QPainter& p, const QRectF& area) {
    const qreal u = Unit(), gap = 18 * u, words = 78 * u;
    const QRectF lines = area.adjusted(0, words, 0, -6 * u);
    constexpr qreal Largest = 230, Smallest = 138;
    side = 0;
    for (int lined = 1; lined <= 6; ++lined) {
        const int across = (Count() + lined - 1) / lined;
        const qreal fits = std::min({Largest * u, (lines.width() - gap * (across - 1)) / across,
                                     (lines.height() - gap * (lined - 1)) / lined});
        if (fits > side + 1) {
            side = fits;
        }
    }
    side = std::max(side, Smallest * u);
    columns = std::max(1, static_cast<int>((lines.width() + gap + 1) / (side + gap)));
    const int many = (Count() - 1) / columns + 1;
    const qreal step = side + gap, total = step * many - gap;
    const qreal at = step * (selected / columns);
    const qreal most = std::max(0.0, total - lines.height());
    qreal goal = slide < 0 ? 0 : slide_goal;
    goal = std::min(goal, at - step * 0.3);
    goal = std::max(goal, at + side + step * 0.3 - lines.height());
    slide_goal = std::clamp(goal, 0.0, most);
    GlideToGoal();
    const QString title = OnGame() ? entries[selected].game.title
                          : looked ? T("Add games")
                                   : T("Looking for your games…");
    const QString under = OnGame() ? Subtitle(entries[selected])
                                   : T("Your games appear here by themselves, with their picture and their settings.");
    p.setFont(FontOf(32 * u, QFont::Bold));
    p.setPen(Ink);
    p.drawText(QRectF{area.left(), area.top() - 14 * u, area.width(), 46 * u},
               Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(title, Qt::ElideRight, static_cast<int>(area.width())));
    p.setFont(FontOf(18 * u, QFont::Normal));
    p.setPen(QColor{Ink.red(), Ink.green(), Ink.blue(), 190});
    p.drawText(QRectF{area.left(), area.top() + 30 * u, area.width(), 28 * u},
               Qt::AlignLeft | Qt::AlignVCenter, under);
    const qreal top = lines.top() + std::max(0.0, (lines.height() - total) * 0.4);
    p.save();
    if (most > 0) {
        p.setClipRect(QRectF{0, lines.top() - 14 * u, static_cast<qreal>(width()),
                             lines.height() + 20 * u});
    }
    for (int i = 0; i < Count(); ++i) {
        const QRectF tile{lines.left() + step * (i % columns), top - slide + step * (i / columns),
                          side, side};
        if (tile.bottom() >= lines.top() - 14 * u && tile.top() <= lines.bottom() + 6 * u) {
            DrawTile(p, i, tile);
        }
    }
    p.restore();
}

/// All the games, by lines: for those who have many.
void HomeView::DrawGrid(QPainter& p, const QRectF& area) {
    const qreal u = Unit(), gap = 22 * u, words = 62 * u;
    columns = std::clamp(static_cast<int>(area.width() / (240 * u)), 3, 12);
    side = (area.width() - gap * (columns - 1)) / columns;
    p.setPen(Ink);
    p.setFont(FontOf(30 * u, QFont::Bold));
    const QString title = OnGame() ? entries[selected].game.title : T("Add games");
    p.drawText(QRectF{area.left(), area.top() - 8 * u, area.width(), 44 * u},
               Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(title, Qt::ElideRight, static_cast<int>(area.width())));
    const QRectF lines = area.adjusted(0, words, 0, 0);
    const qreal step = side + gap, at = step * (selected / columns);
    const qreal most =
        std::max(0.0, step * ((Count() - 1) / columns + 1) - gap - lines.height() + 16 * u);
    qreal goal = slide < 0 ? 0 : slide_goal;
    goal = std::min(goal, at - 14 * u);
    goal = std::max(goal, at + side + 14 * u - lines.height());
    slide_goal = std::clamp(goal, 0.0, most);
    GlideToGoal();
    p.save();
    p.setClipRect(QRectF{0, lines.top() - 12 * u, static_cast<qreal>(width()), lines.height() + 12 * u});
    for (int i = 0; i < Count(); ++i) {
        const QRectF tile{lines.left() + step * (i % columns),
                          lines.top() - slide + step * (i / columns), side, side};
        if (tile.bottom() >= lines.top() - 12 * u && tile.top() <= lines.bottom()) {
            DrawTile(p, i, tile);
        }
    }
    p.restore();
}

void HomeView::DrawDock(QPainter& p, const QRectF& area) {
    const qreal u = Unit(), each = 58 * u, gap = 22 * u, pad = 18 * u;
    constexpr int Many = static_cast<int>(Tool::Count);
    const std::array<const char*, Many> names{"All games",          "Controllers", "Play with others",
                                              "Look for new games", "Settings",    "Quit"};
    const qreal wide = Many * each + (Many - 1) * gap + 2 * pad;
    const QRectF bar{area.center().x() - wide / 2, area.top() + 14 * u, wide, each + 2 * 10 * u};
    p.setPen(Qt::NoPen);
    p.setBrush(QColor{255, 255, 255, 22});
    p.drawRoundedRect(bar, bar.height() / 2, bar.height() / 2);
    for (int i = 0; i < Many; ++i) {
        const QRectF spot{bar.left() + pad + i * (each + gap), bar.top() + 10 * u, each, each};
        const QPointF c = spot.center();
        const bool chosen = pages.empty() && zone == Zone::Dock && tool == i;
        p.setPen(Qt::NoPen);
        p.setBrush(chosen ? QColor{Ink} : QColor{255, 255, 255, 20});
        p.drawEllipse(spot);
        const QColor line = chosen ? QColor{Ground} : QColor{Ink};
        const QPen pen{line, 3.2 * u, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin};
        const auto at = [&](qreal x, qreal y) { return c + QPointF{x * u, y * u}; };
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        switch (static_cast<Tool>(i)) {
        case Tool::AllGames:
            p.setPen(Qt::NoPen);
            p.setBrush(line);
            for (const auto& [x, y] : {std::pair{-12, -12}, {2, -12}, {-12, 2}, {2, 2}}) {
                p.drawRoundedRect(QRectF{at(x, y), QSizeF{10 * u, 10 * u}}, 2.5 * u, 2.5 * u);
            }
            break;
        case Tool::Controllers:
            p.drawRoundedRect(QRectF{at(-16, -9), QSizeF{32 * u, 19 * u}}, 9 * u, 9 * u);
            p.drawLine(at(-10, 0.5), at(-4, 0.5));
            p.drawLine(at(-7, -2.5), at(-7, 3.5));
            p.drawPoint(at(5, 2.5));
            p.drawPoint(at(9.5, -1.5));
            break;
        case Tool::Online: // Two players
            p.drawEllipse(at(-6, -6), 5 * u, 5 * u);
            p.drawArc(QRectF{at(-16, 3), QSizeF{20 * u, 20 * u}}, 0, 180 * 16);
            p.drawArc(QRectF{at(1, -10), QSizeF{9 * u, 9 * u}}, -100 * 16, 220 * 16);
            p.drawArc(QRectF{at(-1, 3), QSizeF{17 * u, 20 * u}}, 0, 75 * 16);
            if (online) {
                p.setPen(Qt::NoPen);
                p.setBrush(QColor{0x7d, 0xe0, 0x8c});
                p.drawEllipse(at(19, -19), 6 * u, 6 * u);
            }
            break;
        case Tool::Search:
            p.drawEllipse(at(-2.5, -2.5), 9 * u, 9 * u);
            p.drawLine(at(4.5, 4.5), at(12, 12));
            break;
        case Tool::Settings: // Three levels
            for (const auto& [y, x] : {std::pair{-9, 5}, {0, -5}, {9, 2}}) {
                p.drawLine(at(-13, y), at(13, y));
                p.setBrush(line);
                p.drawEllipse(at(x, y), 2.6 * u, 2.6 * u);
            }
            break;
        case Tool::Quit:
            p.drawArc(QRectF{at(-11, -10), QSizeF{22 * u, 22 * u}}, 125 * 16, 290 * 16);
            p.drawLine(at(0, -14), at(0, -2));
            break;
        case Tool::Count:
            break;
        }
        spots.push_back({spot, Zone::Dock, i});
        if (chosen) {
            SetRing(spot, each / 2);
            p.setPen(Ink);
            p.setFont(FontOf(19 * u, QFont::DemiBold));
            p.drawText(QRectF{c.x() - 200 * u, bar.bottom() + 12 * u, 400 * u, 30 * u},
                       Qt::AlignCenter, T(names[i]));
        }
    }
}

void HomeView::DrawHints(QPainter& p, const QRectF& area) {
    const qreal u = Unit();
    qreal x = area.left();
    const auto hint = [&](const QString& key, const QString& what) {
        p.setFont(FontOf(16 * u, QFont::Bold));
        const qreal wide = std::max(32 * u, p.fontMetrics().horizontalAdvance(key) + 20 * u);
        const QRectF cap{x, area.center().y() - 16 * u, wide, 32 * u};
        p.setPen(Qt::NoPen);
        p.setBrush(Ink);
        p.drawRoundedRect(cap, 16 * u, 16 * u);
        p.setPen(Ground);
        p.drawText(cap, Qt::AlignCenter, key);
        x = cap.right() + 9 * u;
        p.setPen(Ink);
        p.setFont(FontOf(19 * u, QFont::Normal));
        p.drawText(QRectF{x, area.top(), area.width(), area.height()}, Qt::AlignVCenter, what);
        x += p.fontMetrics().horizontalAdvance(what) + 26 * u;
    };
    if (typing) {
        hint(QStringLiteral("A"), T("Type"));
        hint(QStringLiteral("B"), T("Erase"));
        hint(QStringLiteral("X"), T("Capitals"));
        hint(QStringLiteral("Y"), T("Space"));
        hint(QStringLiteral("+"), T("Done"));
        return;
    }
    if (!pages.empty()) {
        const Row* const now = row < static_cast<int>(rows.size()) ? &rows[row] : nullptr;
        if (now != nullptr && !now->off && (now->act || now->step)) {
            hint(QStringLiteral("A"), now->act ? T("Choose") : T("Change"));
        }
        if (now != nullptr && !now->off && now->step) {
            hint(QStringLiteral("‹ ›"), T("Change"));
        }
        hint(QStringLiteral("B"), T("Back"));
        hint(QStringLiteral("+"), T("Close"));
        return;
    }
    hint(QStringLiteral("A"), zone != Zone::Games ? T("Choose")
                              : !OnGame()         ? T("Add a folder")
                              : Running(selected) ? T("Resume")
                                                  : T("Play"));
    if (OnGame()) {
        hint(QStringLiteral("X"), T("Options"));
    }
    hint(QStringLiteral("L R"), T("Switch 1 or 2"));
    hint(QStringLiteral("+"), T("Settings"));
    if (grid) {
        hint(QStringLiteral("B"), T("Back"));
    }
    if (running != 0) {
        hint(QStringLiteral("Home"), T("Back to the game"));
    }
}

namespace {
/// A button as it looks: the console's (`theirs` false) or the one of the player's controller.
/// Drawn from `x` to the right, or to the left when `back`. Returns its width.
qreal DrawKey(QPainter& p, qreal x, qreal middle, qreal high, const QString& name, bool theirs,
              bool back) {
    const auto is = [&](const char* english, const char* french) {
        return name == QString::fromUtf8(english) || name == QString::fromUtf8(french);
    };
    const QColor face = theirs ? QColor{0x25, 0x06, 0x0f} : Ink, line = theirs ? Ink : OnMain;
    const qreal r = high / 2;
    const auto disc = [&](const QColor& of) {
        const QRectF area{back ? x - high : x, middle - r, high, high};
        p.setPen(Qt::NoPen);
        p.setBrush(of);
        p.drawEllipse(area);
        return area.center();
    };
    const auto pen = [&](const QColor& of) {
        p.setPen(QPen(of, high * 0.085, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(Qt::NoBrush);
    };
    const qreal s = high * 0.22;
    if (is("Cross", "Croix")) {
        const QPointF c = disc(face);
        pen(QColor{0x8f, 0xb6, 0xff});
        p.drawLine(c + QPointF{-s, -s}, c + QPointF{s, s});
        p.drawLine(c + QPointF{-s, s}, c + QPointF{s, -s});
        return high;
    }
    if (is("Circle", "Rond")) {
        const QPointF c = disc(face);
        pen(QColor{0xff, 0x7d, 0x86});
        p.drawEllipse(c, s * 1.15, s * 1.15);
        return high;
    }
    if (is("Square", "Carré")) {
        const QPointF c = disc(face);
        pen(QColor{0xf3, 0x9c, 0xe0});
        p.drawRect(QRectF{c - QPointF{s, s}, c + QPointF{s, s}});
        return high;
    }
    if (is("Triangle", "Triangle")) {
        const QPointF c = disc(face);
        pen(QColor{0x6f, 0xe0, 0xc0});
        p.drawPolygon(QPolygonF{{c + QPointF{0, -s * 1.2}, c + QPointF{s * 1.2, s * 0.85},
                                 c + QPointF{-s * 1.2, s * 0.85}}});
        return high;
    }
    const int turn = is("up", "up") || is("Up", "Haut")          ? 0
                     : is("right", "right") || is("Right", "Droite") ? 90
                     : is("down", "down") || is("Down", "Bas")   ? 180
                     : is("left", "left") || is("Left", "Gauche") ? 270
                                                                  : -1;
    if (turn >= 0) { // The cross, with the side that counts
        const QPointF c = disc(face);
        p.save();
        p.translate(c);
        p.rotate(turn);
        const qreal arm = high * 0.115, reach = high * 0.34;
        QColor faint = line;
        faint.setAlpha(80);
        p.setPen(Qt::NoPen);
        p.setBrush(faint);
        p.drawRect(QRectF{-reach, -arm, 2 * reach, 2 * arm});
        p.drawRect(QRectF{-arm, arm, 2 * arm, reach - arm});
        p.setBrush(line);
        p.drawRect(QRectF{-arm, -reach, 2 * arm, reach - arm});
        p.restore();
        return high;
    }
    const bool stick = is("Stick", "Stick") || name.startsWith(QStringLiteral("stick ")),
               press = name.startsWith(QStringLiteral("press ")) || name == QStringLiteral("L3") ||
                       name == QStringLiteral("R3");
    if (stick || press) {
        const QPointF c = disc(face);
        pen(line);
        p.drawEllipse(c, high * 0.36, high * 0.36);
        p.setPen(Qt::NoPen);
        p.setBrush(line);
        p.drawEllipse(c, high * 0.25, high * 0.25);
        p.setPen(face);
        p.setFont(FontOf(high * (press && theirs ? 0.27 : 0.32), QFont::Bold));
        const QString words = !press ? (theirs ? QString{} : name.right(1))
                              : theirs ? name
                                       : name.right(1);
        p.drawText(QRectF{c.x() - r, c.y() - r, high, high}, Qt::AlignCenter, words);
        if (press && !theirs) { // Pushed in
            pen(line);
            p.drawLine(c + QPointF{-high * 0.14, high * 0.44}, c + QPointF{high * 0.14, high * 0.44});
        }
        return high;
    }
    if (name == QStringLiteral("home") || is("PS", "PS / Home")) {
        const QPointF c = disc(face);
        if (theirs) {
            p.setPen(line);
            p.setFont(FontOf(high * 0.4, QFont::Bold));
            p.drawText(QRectF{c.x() - r, c.y() - r, high, high}, Qt::AlignCenter,
                       QStringLiteral("PS"));
        } else {
            pen(line);
            p.drawPolyline(QPolygonF{{c + QPointF{-s * 1.3, -s * 0.1}, c + QPointF{0, -s * 1.2},
                                      c + QPointF{s * 1.3, -s * 0.1}}});
            p.drawPolyline(QPolygonF{{c + QPointF{-s * 0.85, 0}, c + QPointF{-s * 0.85, s},
                                      c + QPointF{s * 0.85, s}, c + QPointF{s * 0.85, 0}}});
        }
        return high;
    }
    if (name == QStringLiteral("capture")) {
        const QPointF c = disc(face);
        pen(line);
        p.drawRoundedRect(QRectF{c - QPointF{s * 1.2, s * 1.2}, c + QPointF{s * 1.2, s * 1.2}},
                          s * 0.4, s * 0.4);
        p.drawEllipse(c, s * 0.55, s * 0.55);
        return high;
    }
    // A word: round for one sign, else as long as it takes.
    p.setFont(FontOf(high * (name.size() <= 2 ? 0.5 : 0.42), QFont::Bold));
    const QString text = name.isEmpty() ? QStringLiteral("—") : name;
    const qreal wide =
        text.size() <= 1 ? high : std::max(high * 1.35, p.fontMetrics().horizontalAdvance(text) + high * 0.7);
    const QRectF area{back ? x - wide : x, middle - r, wide, high};
    p.setPen(Qt::NoPen);
    p.setBrush(face);
    p.drawRoundedRect(area, r, r);
    p.setPen(line);
    p.drawText(area, Qt::AlignCenter, text);
    return wide;
}
} // Anonymous namespace

/// A picture in the middle and its rows on both sides: the buttons of a controller.
void HomeView::DrawPicturePage(QPainter& p, const QRectF& area) {
    const qreal u = Unit(), in = 40 * u, wide = std::min(420 * u, area.width() * 0.3);
    const Page& page = pages.back();
    p.setPen(Ink);
    p.setFont(FontOf(38 * u, QFont::ExtraBold));
    p.drawText(QRectF{area.left() + in, 24 * u, area.width() - 2 * in, 56 * u},
               Qt::AlignLeft | Qt::AlignVCenter, page.title);
    const qreal top = 100 * u, bottom = height() - 76 * u;
    row_areas.assign(rows.size(), {});
    for (const int half : {0, 1}) {
        int many = 0, headings = 0;
        for (const Row& item : rows) {
            many += item.half == half && !item.heading ? 1 : 0;
            headings += item.half == half && item.heading ? 1 : 0;
        }
        if (many == 0) {
            continue;
        }
        const qreal left = half == 0 ? area.left() + in : area.right() - in - wide;
        const qreal gap = 7 * u, title = 34 * u;
        const qreal high = std::clamp((bottom - top - headings * title) / many - gap, 26 * u, 54 * u);
        qreal y = top;
        for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
            const Row& item = rows[i];
            if (item.half != half) {
                continue;
            }
            if (item.heading) {
                p.setPen(Main);
                p.setFont(FontOf(18 * u, QFont::Bold));
                p.drawText(QRectF{left + 4 * u, y, wide, title - 8 * u},
                           Qt::AlignLeft | Qt::AlignVCenter, item.title);
                y += title;
                continue;
            }
            const QRectF card{left, y, wide, high};
            y = card.bottom() + gap;
            row_areas[i] = card;
            const qreal key = high * 0.68, pad = high * 0.22, middle = card.center().y();
            p.setPen(Qt::NoPen);
            p.setBrush(i == row ? Soft : Card);
            p.drawRoundedRect(card, high * 0.32, high * 0.32);
            // Not on the pages where the rows are no buttons
            const bool keys = !item.key.isEmpty() || !item.value.isEmpty();
            const qreal from =
                card.left() + pad + 12 * u +
                (keys ? DrawKey(p, card.left() + pad, middle, key, item.key, false, false) : 0.0);
            const qreal to =
                card.right() - pad - 12 * u -
                (keys ? DrawKey(p, card.right() - pad, middle, key, item.value, true, true) : 0.0);
            p.setPen(Ink);
            p.setFont(FontOf(std::min(18 * u, high * 0.4), QFont::DemiBold));
            p.drawText(QRectF{from, card.top(), std::max(0.0, to - from), high},
                       Qt::AlignLeft | Qt::AlignVCenter,
                       p.fontMetrics().elidedText(item.title, Qt::ElideRight,
                                                  static_cast<int>(std::max(0.0, to - from))));
            if (i == row) {
                SetRing(card, high * 0.32);
            }
        }
    }
    const QRectF middle{area.left() + in + wide + 24 * u, top,
                        area.width() - 2 * (in + wide + 24 * u), bottom - top - 40 * u};
    if (!page.facts.empty()) {
        p.setPen(Ink);
        p.setFont(FontOf(20 * u, QFont::DemiBold));
        p.drawText(QRectF{middle.left(), middle.bottom(), middle.width(), 32 * u}, Qt::AlignCenter,
                   p.fontMetrics().elidedText(page.facts[0].second, Qt::ElideRight,
                                              static_cast<int>(middle.width())));
    }
    p.save();
    page.picture(p, middle, row < static_cast<int>(rows.size()) ? rows[row].mark : -1);
    p.restore();
}

void HomeView::DrawPanel(QPainter& p) {
    const qreal u = Unit();
    p.fillRect(rect(), QColor{0x1d, 0x04, 0x0b, static_cast<int>(176 * panel_shown)});
    const qreal wide = PanelWidth();
    const QRectF area{width() - wide * panel_shown, 0, wide, static_cast<qreal>(height())};
    p.fillRect(area, Ground);
    row_areas.clear();
    if (pages.empty()) {
        return; // Sliding out
    }
    if (OnPicture()) {
        return DrawPicturePage(p, area);
    }
    const Page& page = pages.back();
    const qreal in = 42 * u;
    const QRectF text = area.adjusted(in, 46 * u, -in, -in);
    const auto wrap = Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap;
    p.setPen(Ink);
    p.setFont(FontOf(42 * u, QFont::ExtraBold));
    qreal y = p.boundingRect(text, wrap, page.title).bottom() + 16 * u;
    p.drawText(text, wrap, page.title);
    if (!page.facts.empty()) {
        for (size_t i = 0; i < page.facts.size(); ++i) {
            const qreal part = text.width() / page.facts.size();
            const QRectF cell{text.left() + part * i, y, part, 56 * u};
            p.setFont(FontOf(16 * u, QFont::Normal));
            p.drawText(cell, Qt::AlignLeft | Qt::AlignTop, page.facts[i].first);
            p.setFont(FontOf(21 * u, QFont::DemiBold));
            p.drawText(cell, Qt::AlignLeft | Qt::AlignBottom, page.facts[i].second);
        }
        y += 76 * u;
    }
    const qreal pad = 20 * u, gap = 14 * u;
    const auto side_room = [&](const Row& item) { // What stands on the right
        return item.check >= 0 ? 84 * u : item.step || !item.value.isEmpty() ? text.width() * 0.42 : 0.0;
    };
    const auto room_of = [&](const Row& item, qreal at) {
        return QRectF{text.left() + pad, at, text.width() - 2 * pad - side_room(item), 400 * u};
    };
    p.setFont(FontOf(17 * u, QFont::Normal));
    std::vector<qreal> details, heights;
    qreal chosen_top = 0, chosen_bottom = 0, total = 0;
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        details.push_back(rows[i].detail.isEmpty()
                              ? 0
                              : p.boundingRect(room_of(rows[i], 0), wrap, rows[i].detail).height() +
                                    2 * u);
        if (rows[i].note) {
            heights.push_back(p.boundingRect(QRectF{text.left(), 0, text.width(), 4000 * u}, wrap,
                                             rows[i].title)
                                  .height() +
                              6 * u);
        } else {
            heights.push_back(rows[i].heading ? 40 * u : 62 * u + details[i]);
        }
        if (i == row) {
            chosen_top = total;
            chosen_bottom = total + heights[i];
        }
        total += heights[i] + gap;
    }
    // Longer than the window: the rows slide just as much as it takes to see the chosen one.
    const qreal seen = area.bottom() - 40 * u - y;
    p.setClipRect(QRectF{area.left(), y - gap, area.width(), area.height()});
    if (total - gap <= seen) {
        scroll = 0;
    } else {
        scroll = std::clamp(scroll, chosen_bottom - seen, chosen_top);
        scroll = std::clamp(scroll, 0.0, total - gap - seen);
    }
    y -= scroll;
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        const Row& item = rows[i];
        const QRectF card{text.left(), y, text.width(), heights[i]};
        y = card.bottom() + gap;
        row_areas.push_back(card);
        if (card.bottom() < 0 || card.top() > area.bottom()) {
            continue;
        }
        if (item.note) {
            p.setPen(Ink);
            p.setFont(FontOf(17 * u, QFont::Normal));
            p.drawText(card, wrap, item.title);
            continue;
        }
        if (item.heading) {
            p.setPen(Main);
            p.setFont(FontOf(18 * u, QFont::Bold));
            p.drawText(card, Qt::AlignLeft | Qt::AlignBottom, item.title);
            continue;
        }
        const QRectF room = room_of(item, card.top());
        p.setOpacity(item.off ? 0.5 : 1.0);
        p.setPen(Qt::NoPen);
        p.setBrush(item.main ? Main : Card);
        p.drawRoundedRect(card, 20 * u, 20 * u);
        const QColor ink = item.main ? OnMain : Ink;
        p.setPen(ink);
        p.setFont(FontOf(17 * u, QFont::Normal));
        p.drawText(room.translated(0, 45 * u), wrap, item.detail);
        p.setFont(FontOf(21 * u, QFont::DemiBold));
        p.drawText(QRectF{room.left(), card.top(), room.width(), details[i] > 0 ? 54 * u : 62 * u},
                   Qt::AlignVCenter,
                   p.fontMetrics().elidedText(item.title, Qt::ElideRight,
                                              static_cast<int>(room.width())));
        const QRectF side{card.right() - pad - side_room(item), card.top(), side_room(item),
                          card.height()};
        if (item.check >= 0) {
            const bool on = item.check == 1;
            const QRectF track{side.right() - 60 * u, side.center().y() - 16 * u, 60 * u, 32 * u};
            p.setPen(Qt::NoPen);
            p.setBrush(on ? QColor{0x2b, 0x8c, 0xff} : QColor{0, 0, 0, 90});
            p.drawRoundedRect(track, 16 * u, 16 * u);
            p.setBrush(Qt::white);
            const qreal knob = 24 * u;
            p.drawEllipse(QRectF{on ? track.right() - knob - 4 * u : track.left() + 4 * u,
                                 track.top() + 4 * u, knob, knob});
        } else if (side.width() > 0) {
            QRectF inside = side;
            if (item.step) { // Arrows
                p.setFont(FontOf(24 * u, QFont::Bold));
                p.drawText(side, Qt::AlignVCenter | Qt::AlignLeft, QStringLiteral("‹"));
                p.drawText(side, Qt::AlignVCenter | Qt::AlignRight, QStringLiteral("›"));
                inside = side.adjusted(22 * u, 0, -22 * u, 0);
            }
            if (item.level >= 0) {
                const QRectF bar{inside.left(), side.center().y() + 9 * u, inside.width(), 7 * u};
                p.setPen(Qt::NoPen);
                p.setBrush(QColor{0, 0, 0, 90});
                p.drawRoundedRect(bar, 3.5 * u, 3.5 * u);
                p.setBrush(QColor{0x2b, 0x8c, 0xff});
                p.drawRoundedRect(QRectF{bar.left(), bar.top(),
                                         bar.width() * std::clamp(item.level, 0.0, 1.0),
                                         bar.height()},
                                  3.5 * u, 3.5 * u);
                p.setPen(ink);
                inside.adjust(0, 0, 0, -18 * u);
            }
            p.setFont(FontOf(19 * u, QFont::DemiBold));
            p.drawText(inside, item.step ? Qt::AlignCenter : Qt::AlignVCenter | Qt::AlignRight,
                       p.fontMetrics().elidedText(item.value, Qt::ElideRight,
                                                  static_cast<int>(inside.width())));
        }
        p.setOpacity(1.0);
        if (i == row) {
            SetRing(card, 20 * u);
        }
    }
    p.setClipping(false);
}

// ---- A question over everything ----

void HomeView::Ask(QString title, QString text, QStringList buttons, int first,
                   std::function<void(int)> chosen, std::vector<int> off) {
    asking = Asked{std::move(title), std::move(text), std::move(buttons),
                   first,            std::move(chosen), std::move(off)};
    Chime(HomeSounds::Sound::Move);
    Changed();
}

std::vector<HomeView::Game> HomeView::Games() const {
    std::vector<Game> all;
    for (const auto* const list : {&entries, &others}) {
        for (const Entry& entry : *list) {
            // The tile that adds a folder is no game.
            if (entry.game.program_id != 0 && !entry.game.path.isEmpty()) {
                all.push_back(entry.game);
            }
        }
    }
    return all;
}

const HomeView::Game* HomeView::Find(quint64 program_id) const {
    for (const auto* const list : {&entries, &others}) {
        for (const Entry& entry : *list) {
            if (entry.game.program_id == program_id && program_id != 0) {
                return &entry.game;
            }
        }
    }
    return nullptr;
}

void HomeView::SetOnline(bool on) {
    if (online != on) {
        online = on;
        Changed();
    }
}

void HomeView::EndAsking() {
    asking.reset();
    answer_areas.clear();
    Changed();
}

void HomeView::AskKey(int key) {
    const int count = static_cast<int>(asking->buttons.size());
    int answer = 0;
    switch (key) {
    case Qt::Key_Left:
    case Qt::Key_Up:
    case Qt::Key_Right:
    case Qt::Key_Down: {
        const int to = asking->at + (key == Qt::Key_Right || key == Qt::Key_Down ? 1 : -1);
        Chime(to < 0 || to >= count ? HomeSounds::Sound::Edge : HomeSounds::Sound::Move);
        asking->at = std::clamp(to, 0, std::max(count - 1, 0));
        return Changed();
    }
    case Qt::Key_Enter:
    case Qt::Key_Return:
    case Qt::Key_Space:
        answer = asking->at;
        if (asking->Off(answer)) {
            return Chime(HomeSounds::Sound::Edge);
        }
        Chime(HomeSounds::Sound::Accept);
        break;
    case Qt::Key_Escape:
    case Qt::Key_Backspace:
        answer = -1;
        Chime(HomeSounds::Sound::Back);
        break;
    default:
        return;
    }
    // It may ask another question, or refuse to close.
    const auto chosen = asking->chosen;
    chosen(answer);
}

void HomeView::DrawAsking(QPainter& p) {
    const qreal u = Unit();
    p.fillRect(rect(), QColor{0x1d, 0x04, 0x0b, 205});
    const qreal wide =
        std::min((asking->buttons.size() > 3 ? 1080 : 820) * u, width() - 120 * u);
    const auto wrap = Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap;
    const QRectF room{0, 0, wide, 4000 * u};
    p.setFont(FontOf(30 * u, QFont::Bold));
    const qreal title = asking->title.isEmpty()
                            ? 0
                            : p.boundingRect(room, wrap, asking->title).height() + 16 * u;
    p.setFont(FontOf(20 * u, QFont::Normal));
    const qreal text = p.boundingRect(room, wrap, asking->text).height();
    const qreal high = title + text + 30 * u + 60 * u;
    const QRectF card{(width() - wide) / 2 - 44 * u, (height() - high) / 2 - 40 * u, wide + 88 * u,
                      high + 80 * u};
    p.setPen(Qt::NoPen);
    p.setBrush(Ground);
    p.drawRoundedRect(card, 34 * u, 34 * u);
    const QRectF in = card.adjusted(44 * u, 40 * u, -44 * u, -40 * u);
    p.setPen(Ink);
    p.setFont(FontOf(30 * u, QFont::Bold));
    p.drawText(in, wrap, asking->title);
    p.setFont(FontOf(20 * u, QFont::Normal));
    p.drawText(in.adjusted(0, title, 0, 0), wrap, asking->text);
    answer_areas.clear();
    p.setFont(FontOf(21 * u, QFont::DemiBold));
    const int count = static_cast<int>(asking->buttons.size());
    const qreal gap = 16 * u, each = std::min((wide - (count - 1) * gap) / std::max(count, 1), 300 * u);
    for (int i = 0; i < count; ++i) {
        const QRectF area{in.left() + i * (each + gap), in.bottom() - 60 * u, each, 60 * u};
        answer_areas.push_back(area);
        p.setOpacity(asking->Off(i) ? 0.35 : 1.0);
        p.setPen(Qt::NoPen);
        p.setBrush(Card);
        p.drawRoundedRect(area, 20 * u, 20 * u);
        p.setPen(Ink);
        p.drawText(area, Qt::AlignCenter,
                   p.fontMetrics().elidedText(asking->buttons[i], Qt::ElideRight,
                                              static_cast<int>(each - 20 * u)));
        p.setOpacity(1.0);
        if (i == asking->at) {
            SetRing(area, 20 * u);
        }
    }
}

// ---- The keyboard on the screen ----

void HomeView::AskText(QString title, QString text, int most,
                       std::function<void(const QString&)> done) {
    Typing now;
    now.title = std::move(title);
    now.capitals = text.isEmpty();
    now.text = std::move(text);
    now.most = most;
    now.done = std::move(done);
    typing = std::move(now);
    setFocus();
    Changed();
}

std::vector<QStringList> HomeView::Letters() const {
    const bool french = QLocale{}.language() == QLocale::French;
    std::vector<QStringList> lines;
    const auto line = [&](const char* letters) {
        QStringList keys;
        for (const QChar letter : QString::fromUtf8(letters)) {
            keys << (typing && typing->capitals ? QString{letter.toUpper()} : QString{letter});
        }
        lines.push_back(std::move(keys));
    };
    line("1234567890");
    line("éèàùçêîôûë");
    line(french ? "azertyuiop" : "qwertyuiop");
    line(french ? "qsdfghjklm" : "asdfghjkl'");
    line(french ? "wxcvbn-_.'" : "zxcvbnm-_.");
    lines.push_back({T("Capitals"), T("Space"), T("Erase"), T("Done")});
    return lines;
}

void HomeView::EndTyping(bool accepted) {
    const Typing ended = std::move(*typing);
    typing.reset();
    letter_areas.clear();
    if (accepted && ended.done) {
        Chime(HomeSounds::Sound::Accept);
        ended.done(ended.text);
    } else {
        Chime(HomeSounds::Sound::Back);
    }
    Reload();
}

void HomeView::PressLetter() {
    const auto lines = Letters();
    const int last = static_cast<int>(lines.size()) - 1;
    if (typing->line < last) {
        if (typing->text.size() >= typing->most) {
            return Chime(HomeSounds::Sound::Edge);
        }
        typing->text += lines[typing->line][typing->column];
        typing->capitals = false; // As on a telephone: the first letter only
    } else if (typing->column == 0) {
        typing->capitals = !typing->capitals;
    } else if (typing->column == 1) {
        return TypeKey(Qt::Key_Favorites);
    } else if (typing->column == 2) {
        typing->text.chop(1);
    } else {
        return EndTyping(true);
    }
    Chime(HomeSounds::Sound::Accept);
    Changed();
}

void HomeView::TypeKey(int key) {
    const auto lines = Letters();
    const int count = static_cast<int>(lines.size());
    const auto across = [&](int line) { return static_cast<int>(lines[line].size()); };
    switch (key) {
    case Qt::Key_Left:
    case Qt::Key_Right: {
        const int wide = across(typing->line);
        typing->column = (typing->column + (key == Qt::Key_Right ? 1 : -1) + wide) % wide;
        Chime(HomeSounds::Sound::Move);
        break;
    }
    case Qt::Key_Up:
    case Qt::Key_Down: {
        const int from = across(typing->line);
        typing->line = (typing->line + (key == Qt::Key_Down ? 1 : -1) + count) % count;
        const int to = across(typing->line); // Lines have more or fewer keys: the one above
        typing->column = std::clamp((2 * typing->column + 1) * to / (2 * from), 0, to - 1);
        Chime(HomeSounds::Sound::Move);
        break;
    }
    case Qt::Key_Enter:
    case Qt::Key_Return:
        return PressLetter();
    case Qt::Key_Escape: // B: the last letter, then out
        if (typing->text.isEmpty()) {
            return EndTyping(false);
        }
        typing->text.chop(1);
        Chime(HomeSounds::Sound::Back);
        break;
    case Qt::Key_Settings: // X
        typing->capitals = !typing->capitals;
        Chime(HomeSounds::Sound::Move);
        break;
    case Qt::Key_Favorites: // Y
        if (typing->text.size() < typing->most) {
            typing->text += QLatin1Char{' '};
            Chime(HomeSounds::Sound::Accept);
        }
        break;
    case Qt::Key_Menu: // +
        return EndTyping(true);
    case Qt::Key_HomePage:
        return EndTyping(false);
    default:
        return;
    }
    Changed();
}

void HomeView::DrawTyping(QPainter& p) {
    const qreal u = Unit();
    p.fillRect(rect(), QColor{0x1d, 0x04, 0x0b, 205});
    const qreal key = 82 * u, gap = 12 * u;
    const auto lines = Letters();
    const qreal wide = 10 * key + 9 * gap, high = 146 * u + lines.size() * (key * 0.86 + gap) - gap;
    const QRectF card{(width() - wide) / 2 - 44 * u, (height() - high) / 2 - 54 * u, wide + 88 * u,
                      high + 64 * u};
    p.setPen(Qt::NoPen);
    p.setBrush(Ground);
    p.drawRoundedRect(card, 34 * u, 34 * u);
    const QRectF in = card.adjusted(44 * u, 32 * u, -44 * u, -32 * u);
    p.setPen(Ink);
    p.setFont(FontOf(26 * u, QFont::Bold));
    p.drawText(in, Qt::AlignLeft | Qt::AlignTop, typing->title);
    const QRectF field{in.left(), in.top() + 48 * u, in.width(), 74 * u};
    p.setPen(Qt::NoPen);
    p.setBrush(QColor{0, 0, 0, 90});
    p.drawRoundedRect(field, 18 * u, 18 * u);
    p.setPen(Qt::white);
    p.setFont(FontOf(32 * u, QFont::DemiBold));
    p.drawText(field.adjusted(24 * u, 0, -24 * u, 0), Qt::AlignVCenter | Qt::AlignLeft,
               p.fontMetrics().elidedText(typing->text + QStringLiteral("▏"), Qt::ElideLeft,
                                          static_cast<int>(field.width() - 48 * u)));
    qreal y = field.bottom() + 24 * u;
    letter_areas.assign(lines.size(), {});
    for (int line = 0; line < static_cast<int>(lines.size()); ++line) {
        const int count = static_cast<int>(lines[line].size());
        const qreal each = (in.width() - (count - 1) * gap) / count;
        for (int column = 0; column < count; ++column) {
            const QRectF area{in.left() + column * (each + gap), y, each, key * 0.86};
            letter_areas[line].push_back(area);
            const bool done = line == static_cast<int>(lines.size()) - 1 && column == count - 1;
            const bool held = line == static_cast<int>(lines.size()) - 1 && column == 0 &&
                              typing->capitals;
            p.setPen(Qt::NoPen);
            p.setBrush(done || held ? Main : Card);
            p.drawRoundedRect(area, 16 * u, 16 * u);
            p.setPen(done || held ? OnMain : Ink);
            p.setFont(FontOf((count > 4 ? 28 : 21) * u, QFont::DemiBold));
            p.drawText(area, Qt::AlignCenter, lines[line][column]);
            if (line == typing->line && column == typing->column) {
                SetRing(area, 16 * u);
            }
        }
        y += key * 0.86 + gap;
    }
}

void HomeView::DrawMessage(QPainter& p) {
    const qreal u = Unit();
    // Under the controller, whose button to press blinks.
    const bool low = OnPicture();
    if (!low) {
        p.fillRect(rect(), QColor{0x1d, 0x04, 0x0b, 200});
    }
    p.setFont(FontOf((low ? 24 : 30) * u, QFont::Bold));
    const QRectF room{width() * 0.2, low ? height() * 0.76 : 0.0, width() * 0.6,
                      low ? height() * 0.24 : static_cast<qreal>(height())};
    const QRectF text = p.boundingRect(room, Qt::AlignCenter | Qt::TextWordWrap, message);
    const QRectF card = text.adjusted(-48 * u, -36 * u, 48 * u, 36 * u);
    p.setPen(Qt::NoPen);
    p.setBrush(Card);
    p.drawRoundedRect(card, 28 * u, 28 * u);
    p.setPen(Ink);
    p.drawText(text, Qt::AlignCenter | Qt::TextWordWrap, message);
    SetRing(card, 28 * u);
}
