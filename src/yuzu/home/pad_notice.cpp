// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <QFontMetrics>
#include <QLocale>
#include <QPainter>
#include <QRegularExpression>

#include "yuzu/home/pad_notice.h"

namespace {
QString L(const char* english, const char* french) {
    const bool in_french = QLocale{}.language() == QLocale::French;
    return QString::fromUtf8(in_french ? french : english);
}

constexpr qint64 Stays = 4000, Fades = 250; // ms
constexpr int CardWidth = 300, CardHeight = 62, Between = 8, Margin = 24;
constexpr size_t MostLines = 8;
} // Anonymous namespace

PadNotice::PadNotice(QWidget* over_)
    : QWidget{over_->window(), Qt::Tool | Qt::FramelessWindowHint | Qt::WindowTransparentForInput |
                                   Qt::WindowDoesNotAcceptFocus | Qt::NoDropShadowWindowHint},
      over{over_} {
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setFocusPolicy(Qt::NoFocus);
    clock.start();
    frames.setInterval(33);
    connect(&frames, &QTimer::timeout, this, &PadNotice::Step);
}

QString PadNotice::DeviceName(const QString& sdl_name) {
    const auto has = [&](const char* text) {
        return sdl_name.contains(QString::fromLatin1(text), Qt::CaseInsensitive);
    };
    const auto pad = [](const char* model) {
        return L("%1 controller", "Manette %1").arg(QString::fromLatin1(model));
    };
    if (has("dualsense edge")) {
        return pad("DS5 Edge");
    }
    if (has("dualsense") || has("ps5")) {
        return pad("DS5");
    }
    if (has("dualshock 4") || has("ps4")) {
        return pad("DS4");
    }
    if (has("dualshock 3") || has("ps3")) {
        return pad("DS3");
    }
    if (has("xbox 360")) {
        return pad("Xbox 360");
    }
    if (has("xbox")) {
        return pad("Xbox");
    }
    if (has("joy-con") || has("joycon")) {
        const bool left = has("left") || has("(l)"), right = has("right") || has("(r)");
        return left && !right   ? L("Left Joy-Con", "Joy-Con gauche")
               : right && !left ? L("Right Joy-Con", "Joy-Con droit")
                                : QStringLiteral("Joy-Con");
    }
    if (has("pro controller")) {
        return pad("Switch Pro");
    }
    if (has("gamecube")) {
        return pad("GameCube");
    }
    // The driver ends a name with the number of the port.
    static const QRegularExpression port{QStringLiteral("\\s+\\d+$")};
    QString name = sdl_name.trimmed();
    name.remove(port);
    return name.isEmpty() ? L("Controller", "Manette") : name;
}

void PadNotice::Show(int player, const QString& device) {
    std::erase_if(lines, [&](const Line& line) { return player >= 0 && line.player == player; });
    lines.push_back({player, device, clock.elapsed()});
    if (lines.size() > MostLines) {
        lines.erase(lines.begin());
    }
    Place();
}

void PadNotice::Place() {
    QWidget* const window = over ? over->window() : nullptr;
    if (window == nullptr || !window->isVisible() || window->isMinimized() || lines.empty()) {
        lines.clear();
        frames.stop();
        hide();
        return;
    }
    const QRect area{window->mapToGlobal(QPoint{0, 0}), window->size()};
    const int height = static_cast<int>(lines.size()) * (CardHeight + Between) - Between;
    setGeometry(area.right() - Margin - CardWidth, area.top() + Margin, CardWidth, height);
    if (!isVisible()) {
        show();
    }
    if (!frames.isActive()) {
        frames.start();
    }
    update();
}

void PadNotice::Step() {
    const qint64 now = clock.elapsed();
    const size_t before = lines.size();
    std::erase_if(lines, [&](const Line& line) { return now - line.since > Stays; });
    if (lines.size() != before || lines.empty()) {
        Place();
        return;
    }
    // Drawn again only while one comes or goes: nothing moves in between.
    if (std::ranges::any_of(lines, [&](const Line& line) {
            const qint64 age = now - line.since;
            return age < Fades * 2 || age > Stays - Fades * 2;
        })) {
        Place();
    }
}

void PadNotice::paintEvent(QPaintEvent*) {
    QPainter p{this};
    p.setRenderHint(QPainter::Antialiasing);
    const qint64 now = clock.elapsed();
    int top = 0;
    for (const Line& line : lines) {
        const qint64 age = now - line.since;
        const double in = std::clamp(static_cast<double>(age) / Fades, 0.0, 1.0);
        const double out = std::clamp(static_cast<double>(Stays - age) / Fades, 0.0, 1.0);
        p.setOpacity(std::min(in, out));
        const QRectF card{0.5, top + 0.5, width() - 1.0, CardHeight - 1.0};
        p.setPen(QPen{QColor{0x99, 0x30, 0x4a}, 1});
        p.setBrush(QColor{0x5e, 0x0f, 0x24, 245});
        p.drawRoundedRect(card, 16, 16);

        const QRectF disc{12, top + 12.0, 38, 38};
        p.setPen(Qt::NoPen);
        p.setBrush(QColor{0xff, 0xd3, 0xcb});
        p.drawEllipse(disc);
        QFont number = font();
        number.setPixelSize(20);
        number.setBold(true);
        p.setFont(number);
        p.setPen(QColor{0x4a, 0x0a, 0x1b});
        p.drawText(disc, Qt::AlignCenter,
                   line.player < 0 ? QStringLiteral("–") : QString::number(line.player + 1));

        QFont text = font();
        text.setPixelSize(16);
        text.setBold(true);
        p.setFont(text);
        p.setPen(QColor{0xff, 0xff, 0xff});
        const QRectF first{62, top + 10.0, width() - 74.0, 22};
        p.drawText(first, Qt::AlignLeft | Qt::AlignVCenter,
                   line.player < 0 ? L("Not used by a player", "Sans joueur")
                                   : L("Player %1", "Joueur %1").arg(line.player + 1));
        text.setPixelSize(14);
        text.setBold(false);
        p.setFont(text);
        p.setPen(QColor{0xff, 0xe8, 0xe4});
        const QRectF second{62, top + 32.0, width() - 74.0, 20};
        p.drawText(second, Qt::AlignLeft | Qt::AlignVCenter,
                   QFontMetrics{text}.elidedText(line.device, Qt::ElideRight,
                                                 static_cast<int>(second.width())));
        top += CardHeight + Between;
    }
}
