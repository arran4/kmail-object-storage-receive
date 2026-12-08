// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "s3exactpathreply_p.h"

#include <QPointer>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QTimer>

#include <algorithm>
#include <cstring>

namespace ObjectStorageMail
{
namespace
{
constexpr qint64 maxHeaderSize = 64 * 1024;
constexpr qint64 bufferSize = 64 * 1024;

bool validHeaderName(const QByteArray &name)
{
    const QByteArray punctuation("!#$%&'*+-.^`_|~");
    return !name.isEmpty() && std::all_of(name.cbegin(), name.cend(), [&](char byte) {
        return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || punctuation.contains(byte);
    });
}

bool validHeaderValue(const QByteArray &value)
{
    return std::all_of(value.cbegin(), value.cend(), [](unsigned char byte) {
        return byte == '\t' || (byte >= 0x20 && byte != 0x7f);
    });
}

bool digits(const QByteArray &number, bool hex = false)
{
    return !number.isEmpty() && std::all_of(number.cbegin(), number.cend(), [hex](char byte) {
        return (byte >= '0' && byte <= '9') || (hex && ((byte >= 'A' && byte <= 'F') || (byte >= 'a' && byte <= 'f')));
    });
}

QNetworkReply::NetworkError networkError(QAbstractSocket::SocketError error)
{
    switch (error) {
    case QAbstractSocket::ConnectionRefusedError:
        return QNetworkReply::ConnectionRefusedError;
    case QAbstractSocket::HostNotFoundError:
        return QNetworkReply::HostNotFoundError;
    case QAbstractSocket::SslHandshakeFailedError:
    case QAbstractSocket::SslInvalidUserDataError:
    case QAbstractSocket::SslInternalError:
        return QNetworkReply::SslHandshakeFailedError;
    case QAbstractSocket::SocketTimeoutError:
        return QNetworkReply::TimeoutError;
    case QAbstractSocket::ProxyConnectionClosedError:
        return QNetworkReply::ProxyConnectionClosedError;
    case QAbstractSocket::ProxyConnectionTimeoutError:
        return QNetworkReply::ProxyTimeoutError;
    case QAbstractSocket::ProxyAuthenticationRequiredError:
        return QNetworkReply::ProxyAuthenticationRequiredError;
    default:
        return QNetworkReply::UnknownNetworkError;
    }
}
}

S3ExactPathReply::S3ExactPathReply(const QNetworkRequest &request, QNetworkAccessManager::Operation method, QObject *parent)
    : QNetworkReply(parent)
    , m_socket(request.url().scheme() == QStringLiteral("https") ? new QSslSocket(this) : new QTcpSocket(this))
{
    setUrl(request.url());
    setRequest(request);
    setOperation(method);
    open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    m_socket->setReadBufferSize(2 * bufferSize);
    connect(m_socket, &QTcpSocket::readyRead, this, &S3ExactPathReply::pump);
    connect(m_socket, &QTcpSocket::disconnected, this, [this] {
        m_eof = true;
        pump();
    });
    connect(m_socket, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError error) {
        // The disconnect can still leave unread response bytes in the socket.
        if (error != QAbstractSocket::RemoteHostClosedError) {
            finishReply(networkError(error));
        }
    });
    QTimer::singleShot(0, this, &S3ExactPathReply::start);
}

void S3ExactPathReply::start()
{
    if (isFinished()) {
        return;
    }
    if (auto *tls = qobject_cast<QSslSocket *>(m_socket)) {
        auto ssl = request().sslConfiguration();
        ssl.setAllowedNextProtocols({QSslConfiguration::NextProtocolHttp1_1});
        tls->setSslConfiguration(ssl);
        connect(tls, &QSslSocket::encrypted, this, &S3ExactPathReply::sendRequest);
        tls->connectToHostEncrypted(url().host(), url().port(443));
    } else {
        connect(m_socket, &QTcpSocket::connected, this, &S3ExactPathReply::sendRequest);
        m_socket->connectToHost(url().host(), url().port(80));
    }
}

void S3ExactPathReply::sendRequest()
{
    const auto target = url().toEncoded(QUrl::RemoveScheme | QUrl::RemoveAuthority | QUrl::RemoveFragment);
    QByteArray wire = operation() == QNetworkAccessManager::HeadOperation ? "HEAD " : "GET ";
    wire += target + " HTTP/1.1\r\nConnection: close\r\n";
    const auto signedRequest = request();
    for (const auto &name : signedRequest.rawHeaderList()) {
        wire += name + ": " + signedRequest.rawHeader(name) + "\r\n";
    }
    if (m_socket->write(wire + "\r\n") < 0) {
        finishReply(UnknownNetworkError);
    }
}

void S3ExactPathReply::abort()
{
    finishReply(OperationCanceledError);
}

qint64 S3ExactPathReply::bytesAvailable() const
{
    return m_payload.size() + QNetworkReply::bytesAvailable();
}

qint64 S3ExactPathReply::readData(char *data, qint64 maxSize)
{
    const auto count = std::min(maxSize, qint64(m_payload.size()));
    if (count == 0) {
        return isFinished() ? -1 : 0;
    }
    std::memcpy(data, m_payload.constData(), count);
    m_payload.remove(0, count);
    if (!isFinished() && !m_pumpScheduled && (m_eof || m_socket->bytesAvailable() > 0)) {
        m_pumpScheduled = true;
        QTimer::singleShot(0, this, [this] {
            m_pumpScheduled = false;
            pump();
        });
    }
    return count;
}

void S3ExactPathReply::pump()
{
    if (isFinished()) {
        return;
    }
    while (m_stage != Stage::Complete && m_payload.size() < bufferSize) {
        if (m_stage == Stage::FixedBody || m_stage == Stage::ChunkBody || m_stage == Stage::CloseBody) {
            const auto limit = bufferSize - m_payload.size();
            const auto count = m_stage == Stage::CloseBody ? limit : std::min(limit, m_remaining);
            const auto block = m_socket->read(std::min(count, m_socket->bytesAvailable()));
            if (block.isEmpty()) {
                break;
            }
            m_payload += block;
            if (m_stage != Stage::CloseBody) {
                m_remaining -= block.size();
                if (m_remaining == 0) {
                    m_stage = m_stage == Stage::FixedBody ? Stage::Complete : Stage::ChunkEnd;
                }
            }
        } else {
            if (!m_socket->canReadLine() && m_socket->bytesAvailable() < maxHeaderSize) {
                break;
            }
            auto line = m_socket->readLine(maxHeaderSize + 1);
            if (!line.endsWith("\r\n") || line.size() > maxHeaderSize) {
                finishReply(ProtocolFailure);
                return;
            }
            line.chop(2);
            if (!readLine(line)) {
                finishReply(ProtocolFailure);
                return;
            }
        }
    }

    // Determine framing before emitting readyRead, since its slot can drain or
    // cancel the reply synchronously.
    const bool bounded = m_payload.size() == bufferSize;
    auto guard = QPointer(this);
    if (!m_payload.isEmpty()) {
        Q_EMIT readyRead();
    }
    if (!guard || isFinished()) {
        return;
    }
    if (m_stage == Stage::Complete || (m_stage == Stage::CloseBody && m_eof && m_socket->bytesAvailable() == 0)) {
        finishReply();
    } else if (m_eof && !bounded) {
        finishReply(RemoteHostClosedError);
    }
}

bool S3ExactPathReply::readLine(const QByteArray &line)
{
    if (m_stage == Stage::ChunkEnd) {
        m_stage = Stage::ChunkSize;
        return line.isEmpty();
    }
    if (m_stage == Stage::ChunkSize) {
        const auto semicolon = line.indexOf(';');
        const auto size = semicolon < 0 ? line : line.left(semicolon);
        bool ok = false;
        m_remaining = size.toLongLong(&ok, 16);
        m_stage = m_remaining == 0 ? Stage::Trailers : Stage::ChunkBody;
        return ok && digits(size, true);
    }

    m_headerBytes += line.size() + 2;
    if (m_headerBytes > maxHeaderSize) {
        return false;
    }
    if (m_stage == Stage::Status) {
        const auto code = line.mid(9, 3);
        m_status = code.toInt();
        m_stage = Stage::Headers;
        return (line.startsWith("HTTP/1.1 ") || line.startsWith("HTTP/1.0 ")) && digits(code) && code.size() == 3
            && m_status >= 100 && m_status <= 599 && (line.size() == 12 || line[12] == ' ');
    }
    if (line.isEmpty()) {
        if (m_stage == Stage::Trailers) {
            m_stage = Stage::Complete;
            return true;
        }
        return readHeaders();
    }

    const auto colon = line.indexOf(':');
    if (colon <= 0) {
        return false;
    }
    const auto name = line.left(colon);
    const auto rawValue = line.mid(colon + 1);
    if (!validHeaderName(name) || !validHeaderValue(rawValue)) {
        return false;
    }
    if (m_stage == Stage::Trailers || m_status < 200) {
        return true;
    }

    const auto lower = name.toLower();
    const auto value = rawValue.trimmed();
    if (lower == "content-length") {
        bool ok = false;
        const auto length = value.toLongLong(&ok);
        if (!ok || !digits(value) || (m_hasLength && m_remaining != length)) {
            return false;
        }
        m_remaining = length;
        m_hasLength = true;
    } else if (lower == "transfer-encoding") {
        if (m_chunked || value.toLower() != "chunked") {
            return false;
        }
        m_chunked = true;
    }
    setRawHeader(name, value);
    return true;
}

bool S3ExactPathReply::readHeaders()
{
    if (m_status < 200) {
        ++m_interimResponses;
        m_stage = Stage::Status;
        return m_status != 101 && m_interimResponses <= 8;
    }
    if (m_hasLength && m_chunked) {
        return false;
    }
    setAttribute(QNetworkRequest::HttpStatusCodeAttribute, m_status);
    if (operation() == QNetworkAccessManager::HeadOperation || m_status == 204 || m_status == 304) {
        m_stage = Stage::Complete;
    } else if (m_chunked) {
        m_stage = Stage::ChunkSize;
    } else if (m_hasLength) {
        m_stage = m_remaining == 0 ? Stage::Complete : Stage::FixedBody;
    } else {
        m_stage = Stage::CloseBody;
    }
    return true;
}

void S3ExactPathReply::finishReply(NetworkError code)
{
    if (isFinished()) {
        return;
    }
    setFinished(true);
    disconnect(m_socket, nullptr, this, nullptr);
    m_socket->abort();
    // The operation class reports these codes without exposing socket error strings.
    if (code != NoError) {
        setError(code, QStringLiteral("S3 HTTP transport failed"));
        auto guard = QPointer(this);
        Q_EMIT errorOccurred(code);
        if (!guard) {
            return;
        }
    }
    Q_EMIT finished();
}
}
