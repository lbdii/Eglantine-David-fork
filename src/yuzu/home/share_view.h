// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <QElapsedTimer>
#include <QTimer>
#include <QWidget>

class Share;

/// The game of a host, over the whole home, for the player who joined it.
class ShareView : public QWidget {
    Q_OBJECT

public:
    /// `keyboard`: what is typed, for a player without a controller (key, pressed).
    ShareView(Share& share, std::function<void(int key, bool down)> keyboard, QWidget* over);

    /// The keys of the home, from a controller. Only Home does something, until it has asked.
    void HandleKey(int key);
    /// The controller serves to answer: the game must not see it. From any thread.
    [[nodiscard]] bool Asking() const {
        return asking;
    }

protected:
    void paintEvent(QPaintEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void Follow(); ///< Shown while joined
    void Ask(bool on);

    Share& share;
    std::function<void(int, bool)> keyboard;
    std::atomic<bool> asking{};
    QElapsedTimer since_picture, since_start;
    QTimer slow, hide_mouse;
    std::atomic<bool> drawing{}; ///< A picture waits to be drawn: the next ones replace it
};
