// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QTimer>

#include "yuzu/home/game_bar.h"

namespace {
QString L(const char* english, const char* french) {
    const bool in_french = QLocale{}.language() == QLocale::French;
    return QString::fromUtf8(in_french ? french : english);
}

constexpr char Look[] = R"(
GameBar { background: #5e0f24; }
GameBar QPushButton {
    background: #7a1c35; color: #ffe8e4; border: none; border-radius: 13px;
    min-height: 26px; max-height: 26px; padding: 0 14px; font-weight: 600;
}
GameBar QPushButton:hover { background: #99304a; }
GameBar QPushButton:checked { background: #ffd3cb; color: #4a0a1b; }
GameBar QPushButton#home { background: #ffffff; color: #4a0a1b; }
GameBar QLabel { color: #ffe8e4; background: transparent; padding: 0 6px; }
GameBar QLabel#fps { font-weight: 700; }
GameBar QSlider { background: transparent; min-height: 26px; }
GameBar QSlider::groove:horizontal { height: 6px; border-radius: 3px; background: #3a0815; }
GameBar QSlider::sub-page:horizontal { height: 6px; border-radius: 3px; background: #ffd3cb; }
GameBar QSlider::handle:horizontal {
    width: 14px; height: 14px; margin: -4px 0; border-radius: 7px; background: #ffffff;
}
)";
} // Anonymous namespace

GameBar::GameBar(QWidget* parent) : QWidget{parent} {
    setAttribute(Qt::WA_StyledBackground);
    setStyleSheet(QString::fromUtf8(Look));
    auto* const line = new QHBoxLayout{this};
    line->setContentsMargins(10, 5, 10, 5);
    line->setSpacing(8);
    const auto button = [&](const QString& text, const QString& tip, auto signal) {
        auto* const made = new QPushButton{text};
        made->setFocusPolicy(Qt::NoFocus); // The keys stay with the game
        made->setToolTip(tip);
        connect(made, &QPushButton::clicked, this, signal);
        line->addWidget(made);
        return made;
    };
    home = button(L("Home", "Accueil"),
                  L("Back to the games, this one waits (Home on the controller)",
                    "Retour aux jeux, celui-ci attend (Home sur la manette)"),
                  &GameBar::HomePressed);
    home->setObjectName(QStringLiteral("home"));
    docked = button({}, L("Docked is sharper, handheld is lighter",
                          "Docké : plus net. Portable : plus léger"),
                    &GameBar::DockedPressed);
    fsr = button({}, L("Sharper picture, in place of the game's DLSS",
                       "Image plus nette, à la place du DLSS du jeu"),
                 &GameBar::FsrPressed);
    fsr->setCheckable(true);
    frame_rate = button({}, L("30, 60, 90 or 120; the emulation keeps its speed",
                              "30, 60, 90 ou 120 : la vitesse de l'émulation ne change pas"),
                        &GameBar::FrameRatePressed);
    frame_rate->setCheckable(true);
    mute = button({}, L("Turns the sound off and on", "Coupe et remet le son"),
                  &GameBar::MutePressed);
    volume = new QSlider{Qt::Horizontal};
    volume->setFocusPolicy(Qt::NoFocus);
    volume->setRange(0, 200);
    volume->setPageStep(10);
    volume->setFixedWidth(130);
    connect(volume, &QSlider::valueChanged, this, &GameBar::VolumeChanged);
    line->addWidget(volume);
    full_screen = button(L("Full screen", "Plein écran"), QStringLiteral("F11"),
                         &GameBar::FullScreenPressed);
    screenshot = button(L("Screenshot", "Capture"), {}, &GameBar::ScreenshotPressed);
    line->addStretch(1);
    for (QLabel** const label : {&shaders, &time, &ms, &fps}) {
        *label = new QLabel;
        line->addWidget(*label);
    }
    fps->setObjectName(QStringLiteral("fps"));
    shaders->hide();
}

void GameBar::Show(const State& state) {
    docked->setText(state.docked ? L("Docked", "Docké") : L("Handheld", "Portable"));
    fsr->setChecked(state.fsr_on);
    fsr->setToolTip(state.fsr_over
                        ? L("FSR over the picture of the game, which has no DLSS",
                            "FSR par-dessus l'image du jeu, qui n'a pas de DLSS")
                        : L("Sharper picture, in place of the game's DLSS",
                            "Image plus nette, à la place du DLSS du jeu"));
    fsr->setText(!state.fsr_on          ? L("FSR off", "FSR coupé")
                 : !state.fsr.isEmpty() ? state.fsr
                 : state.fsr_over       ? L("FSR: already full size", "FSR : déjà à la taille")
                                        : L("FSR waiting", "FSR en attente"));
    frame_rate->setChecked(state.frame_rate != 0);
    frame_rate->setText((state.frame_rate == 0
                             ? L("Frames: the game's", "Images/s : du jeu")
                             : L("%1 fps mode", "Mode %1 images/s").arg(state.frame_rate)) +
                        (state.frame_rate_waits ? L(" at the next start", " au prochain lancement")
                                                : QString{}));
    mute->setText(state.muted ? L("Muted", "Son coupé")
                              : L("Sound %1 %", "Son %1 %").arg(state.volume));
    const QSignalBlocker quiet{volume};
    volume->setValue(state.volume);
    volume->setEnabled(!state.muted);
    full_screen->setText(state.full_screen ? L("Window", "Fenêtre")
                                           : L("Full screen", "Plein écran"));
}

void GameBar::ShowFigures(int fps_, double ms_, const QString& time_, int shaders_) {
    fps->setText(L("%1 fps", "%1 images/s").arg(fps_));
    ms->setText(std::isfinite(ms_) ? QStringLiteral("%1 ms").arg(QLocale{}.toString(ms_, 'f', 1))
                                   : QString{});
    time->setText(time_);
    time->setVisible(!time_.isEmpty());
    shaders->setVisible(shaders_ > 0);
    shaders->setText(L("%1 shaders being compiled", "%1 shaders en cours").arg(shaders_));
}

void GameBar::ShowScreenshot(bool saved) {
    screenshot->setText(saved ? L("Saved ✓", "Capture enregistrée ✓")
                              : L("Not saved", "Capture impossible"));
    QTimer::singleShot(2500, screenshot,
                       [this] { screenshot->setText(L("Screenshot", "Capture")); });
}
