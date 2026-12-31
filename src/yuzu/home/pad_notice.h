// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vector>
#include <QElapsedTimer>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QWidget>

/// "Player 1: DS5 controller", for a few seconds at the top right of the window, over the home as
/// over a game. Takes neither the keys, the mouse nor the focus.
class PadNotice : public QWidget {
    Q_OBJECT

public:
    /// `over`: any widget of the window it belongs to.
    explicit PadNotice(QWidget* over);

    /// `player` from 0, below 0 for a controller nobody holds.
    void Show(int player, const QString& device);

    /// Any other short news, with a letter in the disc.
    void Say(const QString& title, const QString& text);

    /// Advice on several lines, which stays longer.
    void Advise(const QString& title, const QString& text);

    /// "DS5 controller" for "DualSense Controller 0".
    static QString DeviceName(const QString& sdl_name);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    struct Line {
        int player;
        QString device;
        qint64 since;
        QString title{};  ///< Of Say
        bool long_{};     ///< Of Advise
        int height{62};
    };
    void Step();
    void Place();
    void Push(Line line);

    QPointer<QWidget> over;
    std::vector<Line> lines;
    QElapsedTimer clock;
    QTimer frames;
};
