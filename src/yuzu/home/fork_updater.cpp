// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <utility>
#include <vector>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>

#include "common/logging.h"
#include "qt_common/util/zip_folder.h"
#include "yuzu/home/fork_updater.h"
#include "yuzu/home/fork_version.h"

namespace {
constexpr char Releases[] =
    "https://api.github.com/repos/lbdii/Eglantine-David-fork/releases?per_page=15";
constexpr char Program[] = "eglantine.exe";
constexpr char OldFolder[] = "_ancienne_version";
constexpr char WorkFolder[] = "_mise_a_jour";
bool restart = false;

QNetworkRequest RequestFor(const QUrl& url) {
    QNetworkRequest request{url};
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("Eglantine-David-fork/%1").arg(QString::fromUtf8(ForkVersion)));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    return request;
}

/// Names that are never replaced: what the player has.
bool IsPlayers(const QString& name) {
    const QString first = name.section(QLatin1Char{'/'}, 0, 0).toLower();
    return first == QStringLiteral("user") || first == QStringLiteral("nx2_switches.txt") ||
           first.startsWith(QLatin1Char{'_'});
}

bool SameContent(const QString& a, const QString& b) {
    QFile one{a}, two{b};
    if (one.size() != two.size() || !one.open(QIODevice::ReadOnly) ||
        !two.open(QIODevice::ReadOnly)) {
        return false;
    }
    while (!one.atEnd()) {
        const QByteArray part = one.read(1 << 20);
        if (part.isEmpty() || part != two.read(part.size())) {
            return false;
        }
    }
    return true;
}
} // namespace

ForkUpdater::ForkUpdater(QObject* parent)
    : QObject{parent}, network{new QNetworkAccessManager{this}} {}

int ForkUpdater::NumberOf(const QString& name) {
    static const QRegularExpression form{QStringLiteral("^v?(\\d{1,7})$")};
    const auto match = form.match(name.trimmed());
    return match.hasMatch() ? match.captured(1).toInt() : 0;
}

void ForkUpdater::Check() {
    // EDEN_NX2_UPDATE_URL (tests): another list of releases.
    const QByteArray other = qgetenv("EDEN_NX2_UPDATE_URL");
    QNetworkRequest request = RequestFor(
        QUrl{other.isEmpty() ? QString::fromUtf8(Releases) : QString::fromUtf8(other)});
    request.setRawHeader("Accept", "application/vnd.github+json");
    request.setTransferTimeout(8000);
    QNetworkReply* const reply = network->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            LOG_INFO(Frontend, "New versions: {}", reply->errorString().toStdString());
            return emit Nothing(false);
        }
        int best = NumberOf(QString::fromUtf8(ForkVersion));
        QString notes;
        qint64 size = 0;
        address.clear();
        for (const QJsonValue& value : QJsonDocument::fromJson(reply->readAll()).array()) {
            const QJsonObject release = value.toObject();
            const QString name = release[QStringLiteral("tag_name")].toString();
            if (release[QStringLiteral("draft")].toBool() ||
                release[QStringLiteral("prerelease")].toBool() || NumberOf(name) <= best) {
                continue;
            }
            for (const QJsonValue& each : release[QStringLiteral("assets")].toArray()) {
                const QJsonObject asset = each.toObject();
                const QString file = asset[QStringLiteral("name")].toString().toLower();
                const QString sum = asset[QStringLiteral("digest")].toString();
                const QUrl url{asset[QStringLiteral("browser_download_url")].toString()};
                if (!file.endsWith(QStringLiteral(".zip")) ||
                    file.contains(QStringLiteral("source")) ||
                    !sum.startsWith(QStringLiteral("sha256:")) ||
                    (url.scheme() != QStringLiteral("https") &&
                     qEnvironmentVariableIsEmpty("EDEN_NX2_UPDATE_URL"))) {
                    continue;
                }
                best = NumberOf(name);
                tag = name;
                address = url;
                digest = sum.mid(7).toLatin1().toLower();
                size = static_cast<qint64>(asset[QStringLiteral("size")].toDouble());
                notes = release[QStringLiteral("body")].toString();
                break;
            }
        }
        if (address.isEmpty()) {
            return emit Nothing(true);
        }
        LOG_INFO(Frontend, "Version {} is out", tag.toStdString());
        emit Found(tag, notes, size);
    });
}

void ForkUpdater::Download() {
    const QDir home{QCoreApplication::applicationDirPath()};
    const QString work = home.filePath(QString::fromUtf8(WorkFolder));
    QDir{work}.removeRecursively();
    if (!home.mkpath(QString::fromUtf8(WorkFolder))) {
        return emit Failed(QStringLiteral("write"));
    }
    const QString archive = work + QStringLiteral("/version.zip");
    auto file = std::make_shared<QFile>(archive);
    auto sum = std::make_shared<QCryptographicHash>(QCryptographicHash::Sha256);
    if (!file->open(QIODevice::WriteOnly)) {
        return emit Failed(QStringLiteral("write"));
    }
    QNetworkRequest request = RequestFor(address);
    request.setTransferTimeout(30000); // Without a byte
    QNetworkReply* const reply = network->get(request);
    connect(reply, &QNetworkReply::readyRead, this, [reply, file, sum] {
        const QByteArray part = reply->readAll();
        sum->addData(part);
        file->write(part);
    });
    connect(reply, &QNetworkReply::downloadProgress, this, [this](qint64 got, qint64 all) {
        if (all > 0) {
            emit Progress(static_cast<int>(got * 100 / all));
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, file, sum, archive, work] {
        reply->deleteLater();
        const QByteArray last = reply->readAll();
        sum->addData(last);
        const bool written = file->write(last) == last.size() && file->flush();
        file->close();
        QString why;
        if (reply->error() != QNetworkReply::NoError) {
            LOG_ERROR(Frontend, "New version: {}", reply->errorString().toStdString());
            why = QStringLiteral("network");
        } else if (!written) {
            why = QStringLiteral("write");
        } else if (sum->result().toHex() != digest) {
            why = QStringLiteral("damaged");
        } else {
            Install(archive, why);
        }
        QDir{work}.removeRecursively();
        why.isEmpty() ? emit Ready() : emit Failed(why);
    });
}

/// The files in use can be renamed by Windows, not replaced: the old ones move away, the new ones
/// take their names, and everything goes back if one of them can't.
bool ForkUpdater::Install(const QString& archive, QString& why) {
    const QString out = QFileInfo{archive}.absolutePath() + QStringLiteral("/fichiers");
    QDir{}.mkpath(out);
    if (!QtCommon::Compress::UnzipFolder(archive, out)) {
        why = QStringLiteral("damaged");
        return false;
    }
    QString from;
    for (QDirIterator it{out, {QString::fromUtf8(Program)}, QDir::Files,
                         QDirIterator::Subdirectories};
         it.hasNext();) {
        const QString folder = QFileInfo{it.next()}.absolutePath();
        from = from.isEmpty() || folder.size() < from.size() ? folder : from;
    }
    if (from.isEmpty()) {
        why = QStringLiteral("damaged");
        return false;
    }
    const QDir source{from}, home{QCoreApplication::applicationDirPath()};
    QDir old{home.filePath(QString::fromUtf8(OldFolder))};
    old.removeRecursively();
    std::vector<std::pair<QString, QString>> moved; // From, to
    const auto move = [&moved](const QString& a, const QString& b) {
        QDir{}.mkpath(QFileInfo{b}.absolutePath());
        if (!QFile::rename(a, b)) {
            LOG_ERROR(Frontend, "New version: {} stays", a.toStdString());
            return false;
        }
        moved.emplace_back(a, b);
        return true;
    };
    bool good = true;
    for (QDirIterator it{from, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories};
         good && it.hasNext();) {
        const QString name = source.relativeFilePath(it.next());
        if (IsPlayers(name)) {
            continue;
        }
        const QString here = home.filePath(name);
        if (SameContent(source.filePath(name), here)) {
            continue;
        }
        good = (!QFileInfo::exists(here) || move(here, old.filePath(name))) &&
               move(source.filePath(name), here);
    }
    if (!good) {
        for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
            QFile::rename(it->second, it->first);
        }
        why = QStringLiteral("write");
        return false;
    }
    LOG_INFO(Frontend, "Version {} installed: {} files moved", tag.toStdString(), moved.size());
    return true;
}

bool ForkUpdater::Clean() {
    bool all = true;
    const QDir home{QCoreApplication::applicationDirPath()};
    for (const char* const each : {OldFolder, WorkFolder}) {
        QDir folder{home.filePath(QString::fromUtf8(each))};
        // A link to somewhere else is not ours.
        if (!folder.exists() || QFileInfo{folder.path()}.isSymLink() ||
            QFileInfo{folder.path()}.isJunction()) {
            continue;
        }
        const bool gone = folder.removeRecursively();
        LOG_INFO(Frontend, "Left by the update, {}: {}", each, gone ? "erased" : "still in use");
        all = all && gone;
    }
    return all;
}

void ForkUpdater::AskRestart() {
    restart = true;
}

void ForkUpdater::RestartIfAsked() {
    if (restart) {
        QProcess::startDetached(QCoreApplication::applicationDirPath() + QLatin1Char{'/'} +
                                    QString::fromUtf8(Program),
                                {}, QCoreApplication::applicationDirPath());
    }
}
