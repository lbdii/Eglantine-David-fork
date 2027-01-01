// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <numbers>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>

#include "yuzu/home/avatars.h"

namespace Avatars {
namespace {
/// Everything is drawn on 256 x 256.
class Pen {
public:
    explicit Pen(QPainter& painter) : p{painter} {
        p.setPen(Qt::NoPen);
    }
    void Back(const char* top, const char* bottom) {
        QLinearGradient shade{0, 0, 0, 256};
        shade.setColorAt(0, QColor{QLatin1String{top}});
        shade.setColorAt(1, QColor{QLatin1String{bottom}});
        p.fillRect(0, 0, 256, 256, shade);
    }
    void Oval(const char* color, double x, double y, double w, double h) {
        p.setBrush(QColor{QLatin1String{color}});
        p.drawEllipse(QPointF{x, y}, w, h);
    }
    void Box(const char* color, double x, double y, double w, double h, double round = 0) {
        p.setBrush(QColor{QLatin1String{color}});
        p.drawRoundedRect(QRectF{x, y, w, h}, round, round);
    }
    void Shape(const char* color, std::initializer_list<QPointF> points) {
        p.setBrush(QColor{QLatin1String{color}});
        p.drawPolygon(QPolygonF{QList<QPointF>{points}});
    }
    void Curve(const char* color, double width, QPointF from, QPointF by, QPointF to) {
        QPainterPath path{from};
        path.quadTo(by, to);
        p.strokePath(path, QPen{QColor{QLatin1String{color}}, width, Qt::SolidLine, Qt::RoundCap,
                                Qt::RoundJoin});
    }
    void Line(const char* color, double width, QPointF from, QPointF to) {
        Curve(color, width, from, (from + to) / 2, to);
    }
    /// Two eyes with a light in each.
    void Eyes(double x, double y, double apart, double size) {
        for (const double side : {-apart, apart}) {
            Oval("#2b1d2e", x + side, y, size, size * 1.15);
            Oval("#ffffff", x + side + size * 0.3, y - size * 0.4, size * 0.35, size * 0.35);
        }
    }
    void Stars() {
        for (const auto& [x, y] : {std::pair{34, 40}, {212, 58}, {60, 196}, {226, 176}, {120, 22}}) {
            Oval("#fff3c9", x, y, 3, 3);
        }
    }
    QPainter& p;
};

void Fox(Pen& d) {
    d.Back("#ffd7a8", "#f79b6b");
    d.Shape("#c9502c", {{62, 116}, {70, 38}, {122, 88}});
    d.Shape("#c9502c", {{194, 116}, {186, 38}, {134, 88}});
    d.Shape("#e8703a", {{46, 112}, {210, 112}, {128, 222}});
    d.Oval("#e8703a", 128, 112, 82, 46);
    d.Shape("#fff4e6", {{46, 116}, {122, 158}, {128, 222}});
    d.Shape("#fff4e6", {{210, 116}, {134, 158}, {128, 222}});
    d.Eyes(128, 128, 36, 10);
    d.Oval("#2b1d2e", 128, 214, 13, 10);
}
void Owl(Pen& d) {
    d.Back("#3b3f7a", "#7a5ca8");
    d.Stars();
    d.Shape("#6b4a3a", {{62, 96}, {68, 42}, {116, 74}});
    d.Shape("#6b4a3a", {{194, 96}, {188, 42}, {140, 74}});
    d.Oval("#8a6048", 128, 150, 74, 88);
    d.Oval("#e9cfa6", 128, 178, 46, 54);
    d.Oval("#fff7e0", 98, 118, 34, 34);
    d.Oval("#fff7e0", 158, 118, 34, 34);
    d.Eyes(128, 118, 30, 16);
    d.Shape("#f2a33a", {{116, 136}, {140, 136}, {128, 160}});
}
void Whale(Pen& d) {
    d.Back("#bfe9f5", "#5fb7d8");
    d.Curve("#ffffff", 9, {112, 82}, {106, 44}, {80, 46});
    d.Curve("#ffffff", 9, {112, 82}, {118, 44}, {144, 46});
    d.Shape("#2f6f9f", {{190, 146}, {244, 86}, {232, 168}});
    d.Oval("#357fb3", 118, 148, 92, 62);
    d.Oval("#e6f5fa", 106, 178, 70, 30);
    d.Eyes(70, 140, 0, 9);
    d.Curve("#24567c", 6, {40, 164}, {60, 178}, {84, 168});
    d.Box("#3f9a86", 0, 210, 256, 46);
}
void Cactus(Pen& d) {
    d.Back("#ffe3b0", "#ffb886");
    d.Oval("#fff2cc", 196, 58, 26, 26);
    d.Box("#3f9b63", 96, 58, 64, 130, 32);
    d.Box("#3f9b63", 46, 104, 28, 54, 14);
    d.Box("#3f9b63", 56, 132, 60, 26, 13);
    d.Box("#3f9b63", 182, 86, 28, 54, 14);
    d.Box("#3f9b63", 142, 114, 60, 26, 13);
    d.Eyes(128, 108, 15, 7);
    d.Curve("#24603c", 5, {118, 126}, {128, 136}, {138, 126});
    d.Oval("#ff6f91", 128, 56, 14, 11);
    d.Shape("#a9573a", {{78, 176}, {178, 176}, {164, 234}, {92, 234}});
    d.Box("#c26a46", 70, 166, 116, 22, 6);
}
void Robot(Pen& d) {
    d.Back("#cfe0ea", "#8fa9bd");
    d.Line("#5b6f80", 7, {128, 68}, {128, 34});
    d.Oval("#ffb23e", 128, 32, 12, 12);
    d.Box("#5b6f80", 38, 110, 20, 48, 8);
    d.Box("#5b6f80", 198, 110, 20, 48, 8);
    d.Box("#eef3f6", 54, 68, 148, 122, 28);
    d.Box("#26384a", 72, 92, 112, 58, 22);
    d.Oval("#6ff0d2", 104, 121, 13, 15);
    d.Oval("#6ff0d2", 152, 121, 13, 15);
    for (const int x : {98, 120, 142}) {
        d.Box("#8fa9bd", x, 164, 14, 10, 3);
    }
    d.Box("#5b6f80", 98, 194, 60, 62, 10);
}
void Snail(Pen& d) {
    d.Back("#dff3c4", "#96cf86");
    d.Line("#d9a679", 9, {58, 130}, {46, 88});
    d.Line("#d9a679", 9, {76, 128}, {78, 84});
    d.Oval("#2b1d2e", 46, 84, 9, 9);
    d.Oval("#2b1d2e", 78, 80, 9, 9);
    d.Oval("#e8b98c", 66, 152, 30, 36);
    d.Box("#e8b98c", 50, 176, 176, 32, 16);
    d.Oval("#7b5ea7", 150, 126, 64, 64);
    d.Oval("#a98ad0", 150, 126, 46, 46);
    d.Oval("#7b5ea7", 154, 128, 30, 30);
    d.Oval("#d9c7ee", 156, 130, 13, 13);
    d.Curve("#a8714a", 5, {50, 160}, {60, 170}, {72, 162});
}
void Penguin(Pen& d) {
    d.Back("#d9f0ff", "#9fcdf0");
    d.Oval("#e9f7ff", 128, 246, 130, 34);
    d.Oval("#27364f", 60, 160, 18, 48);
    d.Oval("#27364f", 196, 160, 18, 48);
    d.Oval("#27364f", 128, 140, 70, 94);
    d.Oval("#ffffff", 128, 166, 50, 66);
    d.Oval("#ffffff", 104, 104, 26, 28);
    d.Oval("#ffffff", 152, 104, 26, 28);
    d.Eyes(128, 106, 20, 8);
    d.Shape("#ffa53a", {{112, 122}, {144, 122}, {128, 142}});
    d.Curve("#d94f5c", 18, {74, 152}, {128, 178}, {182, 152});
    d.Box("#d94f5c", 150, 158, 20, 44, 6);
}
void Axolotl(Pen& d) {
    d.Back("#a9e3dc", "#4faeb0");
    for (const int side : {-1, 1}) {
        for (const int k : {0, 1, 2}) {
            d.Line("#d9567f", 13, {128.0 + side * 66, 118.0 + k * 14},
                   {128.0 + side * 112, 78.0 + k * 38});
        }
    }
    d.Oval("#f6b6c8", 128, 136, 86, 66);
    d.Eyes(128, 126, 48, 9);
    d.Curve("#a94a68", 6, {94, 152}, {128, 178}, {162, 152});
    d.Oval("#f48aa6", 70, 154, 12, 8);
    d.Oval("#f48aa6", 186, 154, 12, 8);
}
void Rocket(Pen& d) {
    d.Back("#1f2450", "#573b86");
    d.Stars();
    d.p.save();
    d.p.translate(128, 128);
    d.p.rotate(35);
    d.p.translate(-128, -128);
    d.Shape("#ffb23e", {{106, 184}, {150, 184}, {128, 244}});
    d.Shape("#ff6b4a", {{116, 184}, {140, 184}, {128, 220}});
    d.Shape("#e2574c", {{98, 130}, {66, 190}, {100, 180}});
    d.Shape("#e2574c", {{158, 130}, {190, 190}, {156, 180}});
    d.Oval("#f4f6fb", 128, 118, 36, 78);
    d.Box("#c9d2e6", 98, 172, 60, 16, 6);
    d.Oval("#3a6ea5", 128, 104, 18, 18);
    d.Oval("#9fd3f0", 124, 100, 8, 8);
    d.p.restore();
}
void Balloon(Pen& d) {
    d.Back("#b8e2ff", "#eaf7ff");
    d.Oval("#ffffff", 44, 190, 40, 18);
    d.Oval("#ffffff", 216, 116, 34, 15);
    d.Line("#8a6048", 4, {92, 158}, {110, 204});
    d.Line("#8a6048", 4, {164, 158}, {146, 204});
    d.Shape("#3aa6a0", {{58, 122}, {198, 122}, {146, 184}, {110, 184}});
    d.Oval("#3aa6a0", 128, 98, 76, 74);
    d.Oval("#ffd166", 128, 98, 46, 74);
    d.Shape("#ffd166", {{84, 118}, {172, 118}, {140, 184}, {116, 184}});
    d.Oval("#ef6f6c", 128, 98, 17, 74);
    d.Shape("#ef6f6c", {{111, 104}, {145, 104}, {132, 184}, {124, 184}});
    d.Box("#a9713f", 106, 202, 44, 32, 6);
}
void Boat(Pen& d) {
    d.Back("#ffcf9f", "#ff9f8a");
    d.Oval("#fff0c2", 196, 72, 28, 28);
    d.Line("#7a4a32", 7, {124, 40}, {124, 182});
    d.Shape("#ffffff", {{132, 44}, {132, 166}, {212, 166}});
    d.Shape("#f3e1d2", {{116, 66}, {116, 166}, {56, 166}});
    d.Shape("#8a3f3a", {{42, 178}, {214, 178}, {184, 214}, {72, 214}});
    d.Box("#3d6f9e", 0, 206, 256, 50);
    d.Curve("#8fbfe0", 6, {20, 226}, {50, 216}, {80, 226});
    d.Curve("#8fbfe0", 6, {150, 238}, {180, 228}, {210, 238});
}
void Lighthouse(Pen& d) {
    d.Back("#24365e", "#5d6fa3");
    d.Shape("#fbe7a1", {{128, 76}, {0, 30}, {0, 112}});
    d.Shape("#fbe7a1", {{128, 76}, {256, 30}, {256, 112}});
    d.Shape("#f7f3ea", {{100, 96}, {156, 96}, {172, 222}, {84, 222}});
    d.Shape("#3c8f8a", {{96, 126}, {160, 126}, {164, 156}, {92, 156}});
    d.Shape("#3c8f8a", {{88, 186}, {168, 186}, {172, 216}, {84, 216}});
    d.Box("#2b2f45", 92, 90, 72, 12, 4);
    d.Box("#fff6c9", 108, 58, 40, 32, 4);
    d.Shape("#d9774a", {{98, 60}, {158, 60}, {128, 30}});
    d.Oval("#3b4a3f", 128, 244, 120, 30);
}
void Planet(Pen& d) {
    d.Back("#1b1c3a", "#3f2f63");
    d.Stars();
    d.p.save();
    d.p.translate(128, 128);
    d.p.rotate(-20);
    d.p.setPen(QPen{QColor{0xf0, 0xc9, 0x8a}, 13});
    d.p.setBrush(Qt::NoBrush);
    d.p.drawEllipse(QPointF{0, 0}, 108, 30);
    d.p.setPen(Qt::NoPen);
    d.Oval("#e07a5f", 0, 0, 62, 62);
    d.Oval("#f0a17f", -14, -26, 34, 9);
    d.Oval("#c85f48", 10, 34, 36, 9);
    d.p.setPen(QPen{QColor{0xf0, 0xc9, 0x8a}, 13});
    d.p.setBrush(Qt::NoBrush);
    d.p.drawArc(QRectF{-108, -30, 216, 60}, 180 * 16, 180 * 16);
    d.p.restore();
    d.p.setPen(Qt::NoPen);
}
void Crystal(Pen& d) {
    d.Back("#2a1f4a", "#5b3f86");
    d.Shape("#4fc3c9", {{66, 206}, {48, 140}, {70, 104}, {98, 142}, {100, 206}});
    d.Shape("#3aa0b0", {{70, 104}, {98, 142}, {100, 206}, {80, 206}});
    d.Shape("#7be0d6", {{160, 206}, {164, 126}, {190, 92}, {212, 134}, {196, 206}});
    d.Shape("#4fb9bd", {{190, 92}, {212, 134}, {196, 206}, {184, 206}});
    d.Shape("#c5f7ef", {{92, 212}, {86, 86}, {128, 32}, {170, 86}, {164, 212}});
    d.Shape("#8fe6de", {{128, 32}, {170, 86}, {164, 212}, {128, 212}});
    d.Shape("#ffffff", {{104, 92}, {122, 66}, {118, 110}, {106, 132}});
    d.Oval("#1f1738", 128, 220, 96, 16);
}
void Teapot(Pen& d) {
    d.Back("#ffe8ec", "#f7bccb");
    d.p.setBrush(Qt::NoBrush);
    d.p.setPen(QPen{QColor{0x5a, 0x7f, 0xc0}, 15});
    d.p.drawEllipse(QPointF{200, 142}, 28, 34);
    d.p.setPen(Qt::NoPen);
    d.Shape("#5a7fc0", {{70, 134}, {22, 96}, {42, 88}, {84, 176}});
    d.Oval("#6f94d6", 126, 150, 72, 60);
    d.Oval("#5a7fc0", 126, 96, 42, 13);
    d.Oval("#f2c14e", 126, 78, 11, 11);
    for (int i = 0; i < 6; ++i) {
        const double a = i * std::numbers::pi / 3;
        d.Oval("#ffffff", 126 + 20 * std::cos(a), 152 + 20 * std::sin(a), 12, 12);
    }
    d.Oval("#f2c14e", 126, 152, 11, 11);
    d.Curve("#ffffff", 6, {30, 76}, {16, 58}, {32, 44});
}
void Guitar(Pen& d) {
    d.Back("#ffe0a3", "#f2a65a");
    d.p.save();
    d.p.translate(128, 128);
    d.p.rotate(38);
    d.p.translate(-128, -128);
    d.Box("#5c3a2a", 116, 14, 24, 120, 4);
    d.Box("#3f261b", 110, 2, 36, 34, 6);
    d.Oval("#2f8f83", 128, 144, 42, 38);
    d.Oval("#2f8f83", 128, 194, 58, 48);
    d.Oval("#f7e6c4", 128, 166, 16, 16);
    d.Oval("#3f261b", 128, 166, 11, 11);
    d.Box("#3f261b", 104, 206, 48, 9, 3);
    for (const int x : {120, 125, 131, 136}) {
        d.Line("#fdf6e3", 1.6, {double(x), 20}, {double(x), 210});
    }
    d.p.restore();
}
void Compass(Pen& d) {
    d.Back("#d6eadf", "#84b8a2");
    d.Oval("#7a5230", 128, 136, 96, 96);
    d.Oval("#d8a657", 128, 136, 88, 88);
    d.Oval("#fff8e7", 128, 136, 72, 72);
    d.Box("#7a5230", 116, 20, 24, 24, 8);
    for (int i = 0; i < 8; ++i) {
        const double a = i * std::numbers::pi / 4;
        d.Oval("#7a5230", 128 + 60 * std::cos(a), 136 + 60 * std::sin(a), i % 2 ? 3 : 5,
               i % 2 ? 3 : 5);
    }
    d.Shape("#d1495b", {{158, 84}, {142, 146}, {114, 126}});
    d.Shape("#30475e", {{98, 188}, {142, 146}, {114, 126}});
    d.Oval("#d8a657", 128, 136, 8, 8);
}
void Kite(Pen& d) {
    d.Back("#c9ecff", "#8ed0f2");
    d.Oval("#ffffff", 50, 60, 36, 16);
    d.Oval("#ffffff", 206, 196, 40, 17);
    d.Shape("#ff8a5b", {{160, 26}, {216, 88}, {124, 108}});
    d.Shape("#ffd166", {{160, 26}, {124, 108}, {94, 60}});
    d.Shape("#7b6cd9", {{216, 88}, {124, 108}, {98, 166}});
    d.Shape("#4fb3a9", {{94, 60}, {124, 108}, {98, 166}});
    d.Curve("#5b6f80", 4, {98, 166}, {42, 180}, {66, 240});
    d.Shape("#ff8a5b", {{78, 178}, {58, 166}, {56, 190}});
    d.Shape("#7b6cd9", {{60, 206}, {38, 204}, {48, 224}});
}
void Lantern(Pen& d) {
    d.Back("#2d2440", "#6b3f5e");
    d.Oval("#7d4d5f", 128, 144, 100, 100);
    d.Oval("#a8695f", 128, 144, 78, 78);
    d.p.setBrush(Qt::NoBrush);
    d.p.setPen(QPen{QColor{0x2b, 0x1d, 0x2e}, 9});
    d.p.drawArc(QRectF{92, 22, 72, 72}, 0, 180 * 16);
    d.p.setPen(Qt::NoPen);
    d.Shape("#2b1d2e", {{88, 84}, {168, 84}, {150, 58}, {106, 58}});
    d.Box("#ffe9a8", 90, 84, 76, 112, 10);
    d.Shape("#ff9f45", {{128, 104}, {150, 152}, {128, 184}, {106, 152}});
    d.Shape("#fff3c9", {{128, 134}, {138, 158}, {128, 178}, {118, 158}});
    d.Box("#2b1d2e", 86, 84, 9, 112);
    d.Box("#2b1d2e", 161, 84, 9, 112);
    d.Box("#2b1d2e", 78, 192, 100, 20, 6);
}
void Grapes(Pen& d) {
    d.Back("#ffd9e0", "#c96b86");
    d.Line("#5c3a2a", 9, {128, 70}, {136, 28});
    d.Oval("#4f9e5a", 88, 62, 44, 20);
    d.Oval("#5fb56c", 172, 70, 40, 18);
    int row = 0;
    for (const int count : {4, 3, 2, 1}) {
        for (int i = 0; i < count; ++i) {
            const double x = 128 + (i - (count - 1) / 2.0) * 44, y = 104 + row * 36;
            d.Oval("#6d1230", x, y, 25, 25);
            d.Oval("#8e1f45", x - 3, y - 3, 19, 19);
            d.Oval("#f2b6c6", x - 9, y - 10, 5, 5);
        }
        ++row;
    }
}

struct Entry {
    Avatar avatar;
    void (*draw)(Pen&);
};
constexpr Entry Entries[] = {
    {{"Fox", "Renard"}, Fox},
    {{"Owl", "Hibou"}, Owl},
    {{"Whale", "Baleine"}, Whale},
    {{"Penguin", "Manchot"}, Penguin},
    {{"Axolotl", "Axolotl"}, Axolotl},
    {{"Snail", "Escargot"}, Snail},
    {{"Robot", "Robot"}, Robot},
    {{"Cactus", "Cactus"}, Cactus},
    {{"Grapes", "Raisin"}, Grapes},
    {{"Teapot", "Théière"}, Teapot},
    {{"Rocket", "Fusée"}, Rocket},
    {{"Planet", "Planète"}, Planet},
    {{"Hot-air balloon", "Montgolfière"}, Balloon},
    {{"Sailing boat", "Voilier"}, Boat},
    {{"Lighthouse", "Phare"}, Lighthouse},
    {{"Kite", "Cerf-volant"}, Kite},
    {{"Compass", "Boussole"}, Compass},
    {{"Lantern", "Lanterne"}, Lantern},
    {{"Crystals", "Cristaux"}, Crystal},
    {{"Guitar", "Guitare"}, Guitar},
};
} // Anonymous namespace

const std::vector<Avatar>& All() {
    static const std::vector<Avatar> all = [] {
        std::vector<Avatar> out;
        for (const Entry& each : Entries) {
            out.push_back(each.avatar);
        }
        return out;
    }();
    return all;
}

QImage Draw(int index, int side) {
    QImage out{side, side, QImage::Format_RGB32};
    out.fill(Qt::black);
    if (index < 0 || index >= static_cast<int>(std::size(Entries))) {
        return out;
    }
    QPainter painter{&out};
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(side / 256.0, side / 256.0);
    Pen pen{painter};
    Entries[index].draw(pen);
    return out;
}

QImage Fit(const QImage& picture) {
    const QImage large =
        picture.scaled(256, 256, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
    QImage out{256, 256, QImage::Format_RGB888};
    out.fill(Qt::white); // What was transparent
    QPainter painter{&out};
    painter.drawImage((256 - large.width()) / 2, (256 - large.height()) / 2, large);
    return out;
}

} // namespace Avatars
