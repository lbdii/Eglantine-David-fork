// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QWidget>

class QLabel;
class QPushButton;
class QSlider;

/// The bar under a running game: what can be changed as it plays, and how well it runs. In the
/// colours of the console home.
class GameBar : public QWidget {
    Q_OBJECT

public:
    explicit GameBar(QWidget* parent = nullptr);

    struct State {
        bool docked{};
        bool fsr_on{};       ///< Asked for
        QString fsr;         ///< What runs in place of the game's DLSS, empty when nothing does
        bool fsr_never{};    ///< The game gives nothing to replace
        unsigned frame_rate{};   ///< Asked for, 0: the game's own
        bool frame_rate_fixed{}; ///< Another one would change the speed of the game
        bool frame_rate_waits{}; ///< Counts from the next start of the game
        int volume{};
        bool muted{};
        bool full_screen{};
    };
    void Show(const State& state);
    /// Frames shown in a second, milliseconds a frame takes, time since the start, shaders built.
    void ShowScreenshot(bool saved); ///< Says so on its button for a moment
    void ShowFigures(int fps, double ms, const QString& time, int shaders);

signals:
    void HomePressed();
    void DockedPressed();
    void FsrPressed();
    void FrameRatePressed();
    void MutePressed();
    void VolumeChanged(int percent);
    void FullScreenPressed();
    void ScreenshotPressed();

private:
    QPushButton *home, *docked, *fsr, *frame_rate, *mute, *full_screen, *screenshot;
    QSlider* volume;
    QLabel *shaders, *time, *ms, *fps;
};
