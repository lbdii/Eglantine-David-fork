// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <utility>
#include <memory>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUrl>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/fps_patch_running.h"
#include "yuzu/home/rate_patches.h"

namespace {
constexpr qint64 MostBytes = 1024 * 1024;

QDir FolderOf(u64 title_id) {
    return QDir{QString::fromStdString(
        Common::FS::PathToUTF8String(Core::FpsPatch::Folder(title_id)))};
}

QNetworkRequest Request(const QUrl& url) {
    QNetworkRequest request{url};
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Eglantine"));
    request.setTransferTimeout(15'000);
    return request;
}
} // Anonymous namespace

bool RatePatches::Listed(u64 title_id, u64 build_id) {
    static constexpr std::pair<u64, u64> List[]{
#include "yuzu/home/rate_patch_list.inc"
    };
    return std::ranges::binary_search(List, std::pair{title_id, build_id});
}

RatePatches::RatePatches(QObject* parent)
    : QObject{parent}, network{new QNetworkAccessManager{this}} {}

RatePatches::State RatePatches::Of(u64 title_id) {
    const auto [it, fresh] = states.try_emplace(title_id, State::Unknown);
    if (fresh && !FolderOf(title_id).entryList({QStringLiteral("*.yaml")}, QDir::Files).isEmpty()) {
        it->second = State::There;
    }
    return it->second;
}

void RatePatches::Set(u64 title_id, State state) {
    states[title_id] = state;
    emit Changed(title_id);
}

void RatePatches::Get(u64 title_id) {
    // (Once a session: new ones come now and then, for new versions of the games.)
    static std::map<u64, bool> asked;
    const State before = Of(title_id);
    if (before == State::Looking || (asked[title_id] && before != State::Failed)) {
        return;
    }
    asked[title_id] = true;
    if (before != State::There) {
        Set(title_id, State::Looking);
    }
    const QString id = QStringLiteral("%1").arg(title_id, 16, 16, QLatin1Char{'0'}).toUpper();
    QNetworkReply* const list = network->get(Request(
        QUrl{QStringLiteral("https://api.github.com/repos/masagrator/FPSLocker-Warehouse/contents/"
                            "SaltySD/plugins/FPSLocker/patches/%1")
                 .arg(id)}));
    connect(list, &QNetworkReply::finished, this, [this, list, title_id, before] {
        list->deleteLater();
        const int status = list->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 404) {
            return Set(title_id, before == State::There ? before : State::None);
        }
        if (list->error() != QNetworkReply::NoError) {
            LOG_WARNING(Frontend, "Frame rate patches of {:016X}: {}", title_id,
                        list->errorString().toStdString());
            return Set(title_id, before == State::There ? before : State::Failed);
        }
        static const QRegularExpression good{QStringLiteral("^[0-9A-Fa-f]{16}\\.yaml$")};
        std::vector<std::pair<QString, QUrl>> files;
        for (const QJsonValue& value : QJsonDocument::fromJson(list->readAll()).array()) {
            const QJsonObject file = value.toObject();
            const QString name = file[QStringLiteral("name")].toString();
            const QUrl url{file[QStringLiteral("download_url")].toString()};
            if (good.match(name).hasMatch() && url.scheme() == QStringLiteral("https") &&
                url.host() == QStringLiteral("raw.githubusercontent.com") && files.size() < 64) {
                files.emplace_back(name, url);
            }
        }
        if (files.empty()) {
            return Set(title_id, before == State::There ? before : State::None);
        }
        const auto left = std::make_shared<size_t>(files.size());
        const auto got = std::make_shared<size_t>(0);
        for (const auto& [name, url] : files) {
            QNetworkReply* const reply = network->get(Request(url));
            connect(reply, &QNetworkReply::finished, this,
                    [this, reply, name, title_id, left, got, before] {
                        reply->deleteLater();
                        const QByteArray text = reply->read(MostBytes + 1);
                        if (reply->error() == QNetworkReply::NoError && !text.isEmpty() &&
                            text.size() <= MostBytes) {
                            const QDir folder = FolderOf(title_id);
                            folder.mkpath(QStringLiteral("."));
                            QSaveFile file{folder.filePath(name.left(16).toUpper() +
                                                           QStringLiteral(".yaml"))};
                            if (file.open(QIODevice::WriteOnly) && file.write(text) == text.size() &&
                                file.commit()) {
                                ++*got;
                            }
                        }
                        if (--*left == 0) {
                            LOG_INFO(Frontend, "Frame rate patches of {:016X}: {} versions",
                                     title_id, *got);
                            Set(title_id, *got != 0 || before == State::There ? State::There
                                                                              : State::Failed);
                        }
                    });
        }
    });
}
