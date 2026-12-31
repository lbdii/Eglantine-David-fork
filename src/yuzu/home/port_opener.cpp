// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <utility>
#include <QNetworkAccessManager>
#include <QNetworkInterface>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUdpSocket>
#include <QXmlStreamReader>

#include "common/logging.h"
#include "yuzu/home/port_opener.h"

namespace {
constexpr int SearchMs = 6000;
constexpr int LeaseSeconds = 7200;

/// Not an address of the internet: that of a home, or of a provider that shares one among many.
bool Inside(const QHostAddress& address) {
    static const std::pair<QHostAddress, int> ranges[]{
        {QHostAddress{QStringLiteral("10.0.0.0")}, 8},
        {QHostAddress{QStringLiteral("172.16.0.0")}, 12},
        {QHostAddress{QStringLiteral("192.168.0.0")}, 16},
        {QHostAddress{QStringLiteral("100.64.0.0")}, 10},
        {QHostAddress{QStringLiteral("169.254.0.0")}, 16},
        {QHostAddress{QStringLiteral("127.0.0.0")}, 8},
        {QHostAddress{QStringLiteral("0.0.0.0")}, 8},
    };
    for (const auto& range : ranges) {
        if (address.isInSubnet(range.first, range.second)) {
            return true;
        }
    }
    return false;
}

/// The text of the first element of that name.
QString Element(const QByteArray& xml, QLatin1String name) {
    QXmlStreamReader reader{xml};
    while (!reader.atEnd()) {
        if (reader.readNext() == QXmlStreamReader::StartElement && reader.name() == name) {
            return reader.readElementText(QXmlStreamReader::SkipChildElements).trimmed();
        }
    }
    return {};
}

/// This computer's address on the way to `there`.
QHostAddress LocalTowards(const QHostAddress& there, quint16 port) {
    QUdpSocket socket;
    socket.connectToHost(there, port == 0 ? 80 : port);
    socket.waitForConnected(200);
    return socket.localAddress();
}
} // Anonymous namespace

PortOpener::PortOpener(QObject* parent)
    : QObject{parent}, network{new QNetworkAccessManager{this}} {
    limit.setSingleShot(true);
    connect(&limit, &QTimer::timeout, this, [this] {
        if (control.isEmpty()) {
            LOG_INFO(Frontend, "Online: no router answers (UPnP)");
            AskService();
        }
    });
    renew.setInterval(LeaseSeconds * 1000 / 2);
    connect(&renew, &QTimer::timeout, this, [this] { AskOpening(LeaseSeconds); });
}

PortOpener::~PortOpener() = default;

void PortOpener::Open(quint16 port_, std::function<void(const Result&)> done_) {
    port = port_;
    done = std::move(done_);
    result = {};
    control.clear();
    seen.clear();
    if (known_router.isValid()) {
        ReadRouter(known_router);
    } else {
        Search();
    }
    limit.start(SearchMs);
}

void PortOpener::Search() {
    if (search != nullptr) {
        search->deleteLater();
    }
    search = new QUdpSocket{this};
    search->bind(QHostAddress::AnyIPv4, 0);
    search->setSocketOption(QAbstractSocket::MulticastTtlOption, 4);
    connect(search, &QUdpSocket::readyRead, this, [this, socket = search] {
        while (socket->hasPendingDatagrams()) {
            QByteArray data(static_cast<qsizetype>(socket->pendingDatagramSize()), '\0');
            QHostAddress from;
            socket->readDatagram(data.data(), data.size(), &from);
            for (const QByteArray& line : data.split('\n')) {
                if (line.left(9).toLower() != "location:") {
                    continue;
                }
                const QUrl url{QString::fromUtf8(line.mid(9).trimmed())};
                // A router speaks for itself only: the address asked is the one that answered.
                if (url.scheme() == QStringLiteral("http") &&
                    QHostAddress{url.host()}.isEqual(from, QHostAddress::TolerantConversion) &&
                    !seen.contains(url.toString())) {
                    seen.insert(url.toString());
                    ReadRouter(url);
                }
            }
        }
    });
    const auto ask = [this] {
        const QHostAddress group{QStringLiteral("239.255.255.250")};
        for (const char* const kind :
             {"urn:schemas-upnp-org:device:InternetGatewayDevice:1",
              "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
              "urn:schemas-upnp-org:service:WANIPConnection:1"}) {
            const QByteArray text = QByteArray{"M-SEARCH * HTTP/1.1\r\n"
                                               "HOST: 239.255.255.250:1900\r\n"
                                               "MAN: \"ssdp:discover\"\r\nMX: 2\r\nST: "} +
                                    kind + "\r\n\r\n";
            search->writeDatagram(text, group, 1900);
            search->writeDatagram(text, group, 1900);
        }
    };
    ask(); // By the usual way, then by each of the others.
    for (const QNetworkInterface& each : QNetworkInterface::allInterfaces()) {
        if (!each.flags().testFlag(QNetworkInterface::IsLoopBack) &&
            std::ranges::any_of(each.addressEntries(), [](const QNetworkAddressEntry& entry) {
                return entry.ip().protocol() == QAbstractSocket::IPv4Protocol;
            })) {
            search->setMulticastInterface(each);
            ask();
        }
    }
}

QList<QHostAddress> PortOpener::Addresses() {
    QList<QHostAddress> found;
    const QHostAddress usual = LocalTowards(QHostAddress{QStringLiteral("1.1.1.1")}, 53);
    if (!usual.isNull()) {
        found << usual;
    }
    for (const QHostAddress& each : QNetworkInterface::allAddresses()) {
        if (each.protocol() == QAbstractSocket::IPv4Protocol && !each.isLoopback() &&
            !found.contains(each)) {
            found << each;
        }
    }
    return found;
}

void PortOpener::ReadRouter(const QUrl& description) {
    QNetworkRequest request{description};
    request.setTransferTimeout(3000);
    QNetworkReply* const reply = network->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, description] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError || !control.isEmpty() || !done) {
            return;
        }
        QXmlStreamReader reader{reply->read(1 << 20)};
        QString kind, place, base;
        while (!reader.atEnd()) {
            const auto token = reader.readNext();
            if (token == QXmlStreamReader::StartElement) {
                if (reader.name() == QLatin1String{"serviceType"}) {
                    kind = reader.readElementText().trimmed();
                } else if (reader.name() == QLatin1String{"controlURL"}) {
                    place = reader.readElementText().trimmed();
                } else if (reader.name() == QLatin1String{"URLBase"}) {
                    base = reader.readElementText().trimmed();
                }
            } else if (token == QXmlStreamReader::EndElement &&
                       reader.name() == QLatin1String{"service"}) {
                if ((kind.contains(QStringLiteral(":WANIPConnection:")) ||
                     kind.contains(QStringLiteral(":WANPPPConnection:"))) &&
                    !place.isEmpty()) {
                    break;
                }
                kind.clear();
                place.clear();
            }
        }
        if (kind.isEmpty() || place.isEmpty()) {
            return;
        }
        const QUrl from = base.isEmpty() ? description : QUrl{base};
        const QUrl whole = from.resolved(QUrl{place});
        if (whole.host() != description.host()) {
            return;
        }
        control = whole;
        service = kind;
        result.local = LocalTowards(QHostAddress{description.host()},
                                    static_cast<quint16>(description.port(80)));
        LOG_INFO(Frontend, "Online: router found, {}", kind.toStdString());
        AskOpening(LeaseSeconds);
    });
}

void PortOpener::Order(const QString& action, const QString& arguments,
                       std::function<void(int, const QByteArray&)> finished) {
    QNetworkRequest request{control};
    request.setTransferTimeout(4000);
    request.setHeader(QNetworkRequest::ContentTypeHeader,
                      QStringLiteral("text/xml; charset=\"utf-8\""));
    request.setRawHeader("SOAPAction", QStringLiteral("\"%1#%2\"").arg(service, action).toUtf8());
    const QString body =
        QStringLiteral("<?xml version=\"1.0\"?>\r\n"
                       "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                       "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"
                       "<u:%1 xmlns:u=\"%2\">%3</u:%1></s:Body></s:Envelope>\r\n")
            .arg(action, service, arguments);
    QNetworkReply* const reply = network->post(request, body.toUtf8());
    connect(reply, &QNetworkReply::finished, this, [reply, finished = std::move(finished)] {
        reply->deleteLater();
        finished(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
                 reply->read(1 << 16));
    });
}

void PortOpener::AskOpening(int seconds) {
    const QString arguments =
        QStringLiteral("<NewRemoteHost></NewRemoteHost><NewExternalPort>%1</NewExternalPort>"
                       "<NewProtocol>UDP</NewProtocol><NewInternalPort>%1</NewInternalPort>"
                       "<NewInternalClient>%2</NewInternalClient><NewEnabled>1</NewEnabled>"
                       "<NewPortMappingDescription>Eglantine</NewPortMappingDescription>"
                       "<NewLeaseDuration>%3</NewLeaseDuration>")
            .arg(port)
            .arg(result.local.toString())
            .arg(seconds);
    Order(QStringLiteral("AddPortMapping"), arguments,
          [this, seconds](int status, const QByteArray& answer) {
              if (status != 200 && seconds != 0) {
                  AskOpening(0); // Many routers only know openings without an end.
                  return;
              }
              result.opened = status == 200;
              if (!result.opened) {
                  LOG_WARNING(Frontend, "Online: the router refuses to open the port ({}, {})",
                              status, Element(answer, QLatin1String{"errorCode"}).toStdString());
              }
              if (result.opened && seconds != 0) {
                  renew.start();
              }
              if (done) {
                  AskAddress();
              }
          });
}

void PortOpener::AskAddress() {
    Order(QStringLiteral("GetExternalIPAddress"), {}, [this](int, const QByteArray& answer) {
        const QHostAddress address{Element(answer, QLatin1String{"NewExternalIPAddress"})};
        if (address.protocol() == QAbstractSocket::IPv4Protocol && !Inside(address)) {
            result.home = address;
            Finish();
            return;
        }
        result.shared = address.protocol() == QAbstractSocket::IPv4Protocol;
        AskService();
    });
}

void PortOpener::AskService() {
    if (address_service.isEmpty()) {
        Finish();
        return;
    }
    QNetworkRequest request{address_service};
    request.setTransferTimeout(4000);
    QNetworkReply* const reply = network->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        const QHostAddress address{QString::fromLatin1(reply->read(64)).trimmed()};
        if (reply->error() == QNetworkReply::NoError &&
            address.protocol() == QAbstractSocket::IPv4Protocol) {
            result.home = address;
        }
        Finish();
    });
}

void PortOpener::Finish() {
    limit.stop();
    if (search != nullptr) {
        search->deleteLater();
        search = nullptr;
    }
    if (result.local.isNull()) {
        // The one that goes out to the internet; nothing is sent.
        result.local = LocalTowards(QHostAddress{QStringLiteral("1.1.1.1")}, 53);
    }
    if (const auto call = std::exchange(done, nullptr)) {
        call(result);
    }
}

void PortOpener::Close() {
    limit.stop();
    renew.stop();
    done = nullptr;
    if (!control.isEmpty() && result.opened) {
        Order(QStringLiteral("DeletePortMapping"),
              QStringLiteral("<NewRemoteHost></NewRemoteHost><NewExternalPort>%1</NewExternalPort>"
                             "<NewProtocol>UDP</NewProtocol>")
                  .arg(port),
              [](int, const QByteArray&) {});
    }
    result.opened = false;
}
