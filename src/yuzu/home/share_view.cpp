// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <QKeyEvent>
#include <QLocale>
#include <QPainter>

#include "yuzu/home/share.h"
#include "yuzu/home/share_view.h"

namespace {
constexpr int HintMs = 7000, StillMs = 1500;

QString L(const char* english, const char* french) {
    static const bool in_french = QLocale{}.language() == QLocale::French;
    return QString::fromUtf8(in_french ? french : english);
}

QFont FontOf(qreal pixels, QFont::Weight weight) {
    QFont font{QStringLiteral("Segoe UI")};
    font.setPixelSize(std::max(8, static_cast<int>(pixels)));
    font.setWeight(weight);
    return font;
}
} // Anonymous namespace

ShareView::ShareView(Share& share_, std::function<void(int, bool)> keyboard_, QWidget* over)
    : QWidget{over}, share{share_}, keyboard{std::move(keyboard_)} {
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    hide();
    over->installEventFilter(this);
    connect(&share, &Share::Changed, this, &ShareView::Follow);
    // Comes from the thread that decodes.
    connect(
        &share, &Share::NewPicture, this,
        [this] {
            if (!drawing.exchange(true)) {
                QMetaObject::invokeMethod(
                    this,
                    [this] {
                        since_picture.start();
                        update();
                    },
                    Qt::QueuedConnection);
            }
        },
        Qt::DirectConnection);
    slow.setInterval(500);
    connect(&slow, &QTimer::timeout, this, qOverload<>(&QWidget::update));
    hide_mouse.setSingleShot(true);
    hide_mouse.setInterval(2500);
    connect(&hide_mouse, &QTimer::timeout, this, [this] { setCursor(Qt::BlankCursor); });
}

void ShareView::Follow() {
    const bool on = share.Now() == Share::State::Joined || share.Returning();
    if (on == isVisible()) {
        update();
        return;
    }
    asking = false;
    drawing = false;
    if (on) {
        since_picture.invalidate();
        since_start.start();
        setGeometry(parentWidget()->rect());
        show();
        raise();
        setFocus();
        slow.start();
        hide_mouse.start();
    } else {
        slow.stop();
        hide_mouse.stop();
        unsetCursor();
        hide();
        parentWidget()->setFocus();
    }
}

bool ShareView::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() == QEvent::Resize) {
        setGeometry(parentWidget()->rect());
    } else if (event->type() == QEvent::FocusIn && isVisible()) {
        setFocus();
    }
    return QWidget::eventFilter(watched, event);
}

void ShareView::Ask(bool on) {
    asking = on;
    update();
}

void ShareView::HandleKey(int key) {
    if (!asking) {
        if (key == Qt::Key_HomePage) {
            Ask(true);
        }
        return;
    }
    if (key == Qt::Key_Enter) {
        // Not from inside a key of the share itself.
        QMetaObject::invokeMethod(&share, [this] { share.Leave(); }, Qt::QueuedConnection);
    } else if (key == Qt::Key_Escape || key == Qt::Key_HomePage) {
        Ask(false);
    }
}

void ShareView::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape) {
        return HandleKey(asking ? Qt::Key_Escape : Qt::Key_HomePage);
    }
    if (asking && (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter)) {
        return HandleKey(Qt::Key_Enter);
    }
    if (!event->isAutoRepeat()) {
        keyboard(event->key(), true);
    }
}

void ShareView::keyReleaseEvent(QKeyEvent* event) {
    if (!event->isAutoRepeat()) {
        keyboard(event->key(), false);
    }
}

void ShareView::focusOutEvent(QFocusEvent*) {
    keyboard(0, false); // All of them
}

void ShareView::mouseMoveEvent(QMouseEvent*) {
    unsetCursor();
    hide_mouse.start();
}

void ShareView::paintEvent(QPaintEvent*) {
    drawing = false;
    QPainter p{this};
    const qreal u = std::min(width() / 1600.0, height() / 900.0);
    const QImage picture = share.Picture();
    const bool playing =
        !picture.isNull() && since_picture.isValid() && !share.Title().isEmpty();
    if (playing) {
        const QSizeF fitted = QSizeF{picture.size()}.scaled(QSizeF{size()},
                                                          Qt::KeepAspectRatio);
        const QRectF area{(width() - fitted.width()) / 2, (height() - fitted.height()) / 2,
                          fitted.width(), fitted.height()};
        for (const QRectF& side :
             {QRectF{0, 0, area.left() + 1, qreal(height())},
              QRectF{area.right() - 1, 0, width() - area.right() + 1, qreal(height())},
              QRectF{0, 0, qreal(width()), area.top() + 1},
              QRectF{0, area.bottom() - 1, qreal(width()), height() - area.bottom() + 1}}) {
            p.fillRect(side, Qt::black);
        }
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.drawImage(area, picture);
    } else {
        p.fillRect(rect(), QColor{0x5e, 0x0f, 0x24});
        p.setPen(QColor{0xff, 0xe8, 0xe4});
        p.setFont(FontOf(34 * u, QFont::Bold));
        p.drawText(rect(), Qt::AlignCenter,
                   share.Title().isEmpty()
                       ? L("The host is choosing a game…", "L'hôte choisit un jeu…")
                       : L("%1 is starting…", "%1 démarre…").arg(share.Title()));
    }
    p.setRenderHint(QPainter::Antialiasing);
    const auto line = [&](const QString& text, qreal at) {
        p.setFont(FontOf(20 * u, QFont::DemiBold));
        const QRectF needed =
            p.boundingRect(QRectF{0, 0, width() - 80 * u, 60 * u}, Qt::AlignLeft, text);
        const QRectF box{(width() - needed.width()) / 2 - 24 * u, at, needed.width() + 48 * u,
                         46 * u};
        p.setPen(Qt::NoPen);
        p.setBrush(QColor{0x3a, 0x08, 0x16, 225});
        p.drawRoundedRect(box, 23 * u, 23 * u);
        p.setPen(QColor{0xff, 0xe8, 0xe4});
        p.drawText(box, Qt::AlignCenter, text);
    };
    if (!asking && (share.Returning() || !share.Waiting().isEmpty())) {
        p.fillRect(rect(), QColor{0, 0, 0, 130});
        line(share.Returning()
                 ? L("The line was cut. Coming back to the game…   ·   Home or Escape: leave",
                     "Connexion coupée. Retour dans la partie…   ·   Home ou Échap : quitter")
                 : L("Waiting for %1. The game goes on as soon as they are back.",
                     "En attente de %1. La partie reprend dès son retour.")
                       .arg(share.Waiting()),
             height() / 2.0 - 23 * u);
    } else if (asking) {
        p.fillRect(rect(), QColor{0, 0, 0, 130});
        line(L("Leave the game?   A or Enter: leave   ·   B or Escape: go on playing",
               "Quitter la partie ?   A ou Entrée : quitter   ·   B ou Échap : continuer"),
             height() / 2.0 - 23 * u);
    } else if (since_start.elapsed() < HintMs) {
        line((share.Me() == 0
                  ? L("No controller is free: you watch", "Plus de manette libre : vous regardez")
                  : L("You hold controller %1", "Vous tenez la manette %1").arg(share.Me() + 1)) +
                 L("   ·   Home or Escape: leave   ·   %1 ms",
                   "   ·   Home ou Échap : quitter   ·   %1 ms")
                     .arg(share.Ping()),
             height() - 84 * u);
    } else if (playing && since_picture.elapsed() > StillMs) {
        line(L("The picture no longer comes: the host has paused, or the line is cut.",
               "L'image n'arrive plus : l'hôte a mis en pause, ou la liaison est coupée."),
             height() - 84 * u);
    }
}
