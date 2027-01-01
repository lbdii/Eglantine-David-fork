// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <functional>
#include <optional>
#include <map>
#include <memory>
#include <utility>
#include <vector>
#include <QDateTime>
#include <QElapsedTimer>
#include <QPixmap>
#include <QString>
#include <QTimer>
#include <QJsonObject>
#include <QWidget>
#include "yuzu/home/home_sounds.h"

class ScreenPace;

/// The console-like home screen: a row of square pictures, the name of the chosen game over it, and
/// a few round buttons under it. All the games can be spread out at once instead. Drawn by hand with QPainter, driven by the keyboard, the mouse or a controller (HandleKey takes the
/// keys of ControllerNavigation). It knows nothing of the emulator: the window gives it the games
/// and does what its signals ask for.
class HomeView : public QWidget {
    Q_OBJECT

public:
    struct Game {
        quint64 program_id{};
        QString path;
        QString title;
        QString version;
        QPixmap icon;
        qint64 last_launch{}; ///< Seconds since 1970, 0 when not known
        quint64 play_seconds{};
        int console{2}; ///< 1: of the first Switch
    };

    /// A line of a page: a button, a switch, a choice or a level, all worked with the same keys.
    struct Row {
        QString title, detail;
        QString value;                 ///< Shown on the right, between arrows when `step` is set
        std::function<void()> act;     ///< A
        std::function<void(int)> step; ///< Left and right: -1 and 1
        int check{-1};                 ///< 0 or 1: a switch, off or on
        double level{-1};              ///< 0 to 1: a bar
        bool main{};
        bool heading{};                ///< Only a title over the next ones
        bool note{};                   ///< With `heading`: a text, on as many lines as it takes
        bool off{};                    ///< Shown, but not to be changed now
        int half{-1};                  ///< On a page with a picture: 0 left of it, 1 right of it
        QString key;                   ///< There, the console's button: "A", "ZL", "up", "stick L"…
        int mark{-1};                  ///< There, what `picture` gets when it is chosen
    };
    struct Page {
        QString title;
        std::vector<std::pair<QString, QString>> facts;
        std::function<std::vector<Row>()> rows; ///< Asked again after each change
        std::function<void()> closed;
        int row{};
        bool wide{};
        /// Drawn in the middle of the window, its rows on both sides. `mark`: of the chosen one.
        std::function<void(QPainter& p, const QRectF& area, int mark)> picture;
    };

    explicit HomeView(QString version, QPixmap logo, QString state_file, QWidget* parent = nullptr);
    ~HomeView() override;

    /// The games found, in any order: shown from the last played one.
    void SetGames(std::vector<Game> games);
    [[nodiscard]] std::vector<Game> Games() const; ///< Of both consoles
    /// To call as a game starts, whoever started it.
    void NotePlayed(quint64 program_id);
    void HandleKey(int key);
    /// The games of the Switch 1 or 2: each has its own row.
    void ShowConsole(int which);
    [[nodiscard]] int Console() const {
        return console;
    }
    /// The version of the first Switch's firmware, empty for none.
    void SetFirmware(const QString& text);
    /// Puts a page over the current one; B goes back to it.
    void Open(Page page);
    void ClosePage();
    void CloseAllPages();
    /// Asks the page on top for its rows again.
    void Reload();
    [[nodiscard]] int PageCount() const {
        return static_cast<int>(pages.size());
    }
    /// The game that waits behind this screen, 0 for none.
    void SetRunning(quint64 program_id);
    /// A message over everything, that keeps the keys away; empty to take it off.
    void SetMessage(QString text);
    /// A question over everything; `chosen` gets the button, or -1 for B. `off`: the buttons that
    /// are grey and do nothing.
    void Ask(QString title, QString text, QStringList buttons, int first,
             std::function<void(int)> chosen, std::vector<int> off = {});
    /// Onto the button that goes on, else the first thing that does something
    void ChooseMain();
    [[nodiscard]] int RowCount() const {
        return static_cast<int>(rows.size());
    }
    /// The game of that number, on whichever console; none when it isn't here.
    [[nodiscard]] const Game* Find(quint64 program_id) const;
    /// With other players: a mark on the button.
    void SetOnline(bool on);
    void EndAsking(); ///< It has been answered elsewhere
    [[nodiscard]] bool Asking() const {
        return asking.has_value();
    }
    /// A keyboard on the screen, worked with a controller or a real one. `done` gets the text, and
    /// nothing is called when the player gives up.
    void AskText(QString title, QString text, int most, std::function<void(const QString&)> done);
    /// While set, the keyboard goes there (a key being chosen for a button).
    std::function<void(int key, bool pressed)> keyboard_taker;

    [[nodiscard]] bool SoundsOn() const {
        return sounds;
    }
    void SetSounds(bool on);

signals:
    void PlayRequested(const QString& path, quint64 program_id);
    void OptionsRequested(const HomeView::Game& game);
    void SettingsRequested();
    void ControllersRequested();
    void OnlineRequested();
    void QuitRequested();
    void AddFolderRequested();
    void RefreshRequested();
    void ConsoleChanged(int console);
    void ResumeRequested(); ///< Home, with a game behind

protected:
    void paintEvent(QPaintEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    bool event(QEvent* event) override;
    bool focusNextPrevChild(bool next) override;
    void mousePressEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    enum class Zone { Games, Dock, Tabs };
    enum class Tool { AllGames, Controllers, Online, Search, Settings, Quit, Count };
    struct Entry {
        Game game;
        qint64 last_played{}; ///< Seconds since 1970, 0: never
        QPixmap backdrop;     ///< The icon blurred, behind one with holes
        QPixmap tile;         ///< Ready to be copied, at the size shown
    };
    struct Spot { ///< Something the mouse can press
        QRectF area;
        Zone zone;
        int index;
    };

    int Count() const { ///< With the one that adds games
        return static_cast<int>(entries.size()) + 1;
    }
    bool OnGame() const {
        return selected < static_cast<int>(entries.size());
    }
    void Move(int dx, int dy);
    void Accept();
    void Back();
    void StepRow(int by);
    void ActRow();
    void Select(int index);
    void Animate();
    void LoadState();
    void SaveState() const;
    void LoadGames(const QJsonObject& state);
    QString IconFile(quint64 program_id) const;
    QString Subtitle(const Entry& entry) const;

    void Options();

    void Changed(); ///< The scene has to be drawn again
    void Chime(HomeSounds::Sound sound) const;

    void DrawScene(QPainter& p);
    void SetRing(const QRectF& area, qreal radius);
    void DrawRing(QPainter& p);
    void GlowRing();
    void PlaceRing();
    void PrepareTile(Entry& entry) const;
    void GlideToGoal();
    void Spread(bool on); ///< All the games at once, or the row
    void PrepareNeighbours();
    QRegion RingRegion() const;
    void DrawTop(QPainter& p, const QRectF& area);
    void DrawTabs(QPainter& p, const QRectF& area);
    void DrawTile(QPainter& p, int index, const QRectF& area);
    void DrawHome(QPainter& p, const QRectF& area);
    void DrawGrid(QPainter& p, const QRectF& area);
    void DrawDock(QPainter& p, const QRectF& area);
    void DrawHints(QPainter& p, const QRectF& area);
    void DrawPanel(QPainter& p);
    void DrawPicturePage(QPainter& p, const QRectF& area);
    [[nodiscard]] bool OnPicture() const {
        return !pages.empty() && pages.back().picture != nullptr;
    }
    void Tick(); ///< Once a picture of the screen
    void DrawMessage(QPainter& p);
    void DrawTyping(QPainter& p);
    void DrawAsking(QPainter& p);
    void AskKey(int key);
    void TypeKey(int key);   ///< The controller's keys, while a text is asked for
    void PressLetter();      ///< The key chosen on it
    void EndTyping(bool accepted);
    std::vector<QStringList> Letters() const;
    qreal PanelWidth() const;
    bool Running(int index) const {
        return running != 0 && index < static_cast<int>(entries.size()) &&
               entries[index].game.program_id == running;
    }
    qreal Unit() const; ///< One pixel of a 1600x900 window

    QString version;
    QPixmap logo;
    QString state_file;
    std::vector<Entry> entries; ///< Of the console shown
    std::vector<Entry> others;  ///< Of the other one
    int console{2};
    QString firmware;
    std::map<quint64, QString> icon_marks; ///< Of the pictures kept on disk
    bool loading_games{};
    bool looked = false; ///< The first search for games is over
    std::vector<std::pair<quint64, qint64>> played;
    std::vector<Spot> spots;
    std::vector<QRectF> row_areas;
    int selected{};
    int tool{};       ///< In the dock
    bool grid{};      ///< All the games at once
    int columns{6};   ///< Of them
    qreal slide{-1}, slide_goal{}; ///< Of the row, or of the lines of the grid
    std::vector<Page> pages; ///< The last one is on top
    std::vector<Row> rows;   ///< Of the page on top
    int row{};               ///< In it
    bool wide_panel{};       ///< Kept as it slides out
    qreal scroll{};          ///< Of its rows
    QString message;
    struct Typing {
        QString title, text;
        int most{};
        std::function<void(const QString&)> done;
        int line{2}, column{};
        bool capitals{true};
    };
    std::optional<Typing> typing;
    struct Asked {
        QString title, text;
        QStringList buttons;
        int at{};
        std::function<void(int)> chosen;
        std::vector<int> off;
        [[nodiscard]] bool Off(int button) const {
            return std::ranges::find(off, button) != off.end();
        }
    };
    std::optional<Asked> asking;
    bool online{};
    std::vector<QRectF> answer_areas;
    std::vector<std::vector<QRectF>> letter_areas;
    quint64 running{};
    Zone zone{Zone::Games};
    qreal panel_shown{}; ///< 0 to 1
    QTimer animation, clock, glow;
    QElapsedTimer frame, ring_move, pace, glowed, pictured;
    std::unique_ptr<ScreenPace> screen_pace;
    bool full_panel{};
    int drawn{}; ///< Pictures of the move going on, and their milliseconds
    double drawing{}, slowest{};
    qreal side{}; ///< Of a picture
    QPixmap scene;                      ///< All but the frame around the choice
    bool dirty = true;
    bool sounds = true;
    QRectF ring, ring_from, ring_goal; ///< The frame around the choice, gliding to its goal
    qreal ring_radius{}, ring_from_radius{}, ring_goal_radius{};
    std::array<int, 4> ring_choice{-1, 0, 0, 0};
};
