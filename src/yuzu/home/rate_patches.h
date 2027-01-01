// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <map>
#include <QObject>

#include "common/common_types.h"

class QNetworkAccessManager;

/// Gets the patches that keep a game's speed at another rate (core/fps_patch.h) from the
/// FPSLocker-Warehouse project, when the player asks for a rate for that game and only then.
class RatePatches : public QObject {
    Q_OBJECT

public:
    enum class State { Unknown, Looking, None, There, Failed };

    explicit RatePatches(QObject* parent = nullptr);

    /// One was there for this very version when this build was made.
    [[nodiscard]] static bool Listed(u64 title_id, u64 build_id);

    [[nodiscard]] State Of(u64 title_id);
    void Get(u64 title_id);

signals:
    void Changed(quint64 title_id);

private:
    void Set(u64 title_id, State state);

    QNetworkAccessManager* network;
    std::map<u64, State> states;
};
