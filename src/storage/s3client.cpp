// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "s3client.h"
#include "s3exactpathreply_p.h"
#include "s3request_p.h"
#include "s3response_p.h"

#include <QDir>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QSet>
#include <QTemporaryFile>
#include <QTimer>

#include <algorithm>

using namespace Qt::StringLiterals;

namespace ObjectStorageMail
{
namespace
{
constexpr int maxRetryDelayMs = 30000;
constexpr qint64 replyBufferSize = 64 * 1024;
constexpr qsizetype maxErrorBodySize = 64 * 1024;
// One response holds at most 1,000 keys of up to 1,024 bytes each before encoding.
constexpr qsizetype maxListPageSize = 16 * 1024 * 1024;

S3Error makeError(S3Error::Kind kind, const QString &message, int status = 0)
{
    S3Error error;
    error.kind = kind;
    error.message = message;
    error.httpStatus = status;
    return error;
}

bool retryableNetworkError(QNetworkReply::NetworkError error)
{
    switch (error) {
    case QNetworkReply::ConnectionRefusedError:
    case QNetworkReply::RemoteHostClosedError:
    case QNetworkReply::TimeoutError:
    case QNetworkReply::TemporaryNetworkFailureError:
    case QNetworkReply::ProxyConnectionClosedError:
    case QNetworkReply::ProxyTimeoutError:
    case QNetworkReply::UnknownNetworkError:
        return true;
    default:
        return false;
    }
}

bool retryableProviderError(const S3Error &error)
{
    return error.kind == S3Error::Kind::Provider
        && (error.httpStatus == 408 || error.httpStatus == 429 || error.httpStatus == 500 || error.httpStatus == 502 || error.httpStatus == 503
            || error.httpStatus == 504 || error.code == u"SlowDown" || error.code == u"Throttling" || error.code == u"RequestTimeout"
            || error.code == u"ThrottlingException" || error.code == u"InternalError" || error.code == u"ServiceUnavailable");
}

qint64 retryAfterMs(const QNetworkReply &reply)
{
    const auto header = reply.rawHeader("Retry-After");
    bool ok = false;
    const auto seconds = header.toLongLong(&ok);
    if (ok && seconds >= 0) {
        return std::min<qint64>(seconds, maxRetryDelayMs / 1000) * 1000;
    }
    const auto date = S3Response::httpDate(header);
    return date.isValid() ? QDateTime::currentDateTimeUtc().msecsTo(date) : 0;
}
}

class S3Job::Private
{
public:
    Private(S3Job *job, S3Client *client, Operation operation, const QString &keyOrPrefix, const S3ReadOptions &options)
        : q(job)
        , config(client->m_config)
        , network(client->m_network)
        , operation(operation)
        , keyOrPrefix(keyOrPrefix)
        , options(options)
        , deadline(new QTimer(job))
        , nextAttempt(new QTimer(job))
    {
        deadline->setSingleShot(true);
        deadline->setTimerType(Qt::PreciseTimer);
        QObject::connect(deadline, &QTimer::timeout, q, [this] {
            failAttempt(makeError(S3Error::Kind::Timeout, u"S3 request timed out."_s), true);
        });
        nextAttempt->setSingleShot(true);
        nextAttempt->setTimerType(Qt::PreciseTimer);
        QObject::connect(nextAttempt, &QTimer::timeout, q, [this] {
            startAttempt();
        });
        nextAttempt->start(0);
    }

    ~Private()
    {
        closeReply();
    }

    void closeReply()
    {
        deadline->stop();
        if (reply) {
            QObject::disconnect(reply, nullptr, q, nullptr);
            if (!reply->isFinished()) {
                reply->abort();
            }
            reply->deleteLater();
            reply = nullptr;
        }
    }

    void finish(const S3Error &error = {})
    {
        finished = true;
        resultError = error;
        nextAttempt->stop();
        closeReply();
        responseXml.clear();
        seenTokens.clear();
        token.clear();
        if (error.kind != S3Error::Kind::None) {
            objects.clear();
            object = {};
            download.reset();
        }
        Q_EMIT q->finished();
    }

    void startAttempt()
    {
        if (config.attemptTimeoutMs <= 0 || config.maxRetries < 0 || config.maxRetries > 10 || config.retryDelayMs < 0
            || !keyOrPrefix.isValidUtf16() || !options.versionId.isValidUtf16() || (operation != Operation::List && keyOrPrefix.isEmpty())) {
            finish(makeError(S3Error::Kind::Configuration, u"Invalid S3 operation settings."_s));
            return;
        }

        S3Request::Query query;
        if (operation == Operation::List) {
            query = {{"list-type", "2"}, {"encoding-type", "url"}};
            if (!keyOrPrefix.isEmpty()) {
                query.append({"prefix", keyOrPrefix.toUtf8()});
            }
            if (!token.isEmpty()) {
                query.append({"continuation-token", token.toUtf8()});
            }
        } else if (!options.versionId.isEmpty()) {
            query.append({"versionId", options.versionId.toUtf8()});
        }
        const auto method = operation == Operation::Head ? QByteArray("HEAD") : QByteArray("GET");
        const auto key = operation == Operation::List ? QString() : keyOrPrefix;
        const auto request = S3Request::prepare(config, method, key, query, options.ifMatch, QDateTime::currentDateTimeUtc());
        if (!request) {
            finish(makeError(S3Error::Kind::Configuration, u"Invalid S3 endpoint, bucket, region, credentials, or validator."_s));
            return;
        }

        responseXml.clear();
        const auto url = request->url();
        const auto methodType = operation == Operation::Head ? QNetworkAccessManager::HeadOperation : QNetworkAccessManager::GetOperation;
        if (url.path(QUrl::FullyEncoded) != url.adjusted(QUrl::NormalizePathSegments).path(QUrl::FullyEncoded)) {
            reply = new S3ExactPathReply(*request, methodType, network);
        } else {
            reply = operation == Operation::Head ? network->head(*request) : network->get(*request);
        }
        reply->setReadBufferSize(replyBufferSize);
        QObject::connect(reply, &QNetworkReply::readyRead, q, [this] {
            drain();
        });
        QObject::connect(reply, &QNetworkReply::finished, q, [this] {
            receive();
        });
        deadline->start(config.attemptTimeoutMs);
    }

    // Returns false if it has finished the job, which may delete it synchronously.
    bool drain()
    {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 200 && operation == Operation::Get) {
            if (!download) {
                download = std::make_unique<QTemporaryFile>(QDir::temp().filePath(u"kmail-object-storage-XXXXXX"_s));
                if (!download->open()) {
                    finish(makeError(S3Error::Kind::LocalIo, u"Could not open temporary storage for the S3 object."_s, status));
                    return false;
                }
            }
            while (reply->bytesAvailable() > 0) {
                const auto block = reply->read(replyBufferSize);
                if (block.isEmpty()) {
                    break;
                }
                if (download->write(block) != block.size()) {
                    finish(makeError(S3Error::Kind::LocalIo, u"Could not write the S3 object to temporary storage."_s, status));
                    return false;
                }
            }
        } else {
            const bool listing = operation == Operation::List && status == 200;
            const auto limit = listing ? maxListPageSize : maxErrorBodySize;
            while (reply->bytesAvailable() > 0) {
                const auto block = reply->read(replyBufferSize);
                if (block.isEmpty()) {
                    break;
                }
                const auto available = limit - responseXml.size();
                if (listing && block.size() > available) {
                    finish(makeError(S3Error::Kind::Protocol, u"S3 listing page exceeds its response limit."_s, status));
                    return false;
                }
                responseXml.append(QByteArrayView(block).first(std::min(available, block.size())));
            }
        }
        return true;
    }

    void failAttempt(const S3Error &error, bool retryable, qint64 serverDelay = 0)
    {
        if (!retryable || retries == config.maxRetries) {
            finish(error);
            return;
        }
        closeReply();
        download.reset();
        const auto backoff = qint64(config.retryDelayMs) * (1 << retries);
        const auto delay = std::clamp(std::max(backoff, serverDelay), qint64(0), qint64(maxRetryDelayMs));
        ++retries;
        nextAttempt->start(int(delay));
    }

    void receive()
    {
        if (!drain()) {
            return;
        }
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto networkError = reply->error();
        if (status != 0 && status != 200) {
            auto error = S3Response::error(*reply, responseXml, config.credentials);
            if (error.message.isEmpty()) {
                error.message = u"Unexpected S3 HTTP response (%1)."_s.arg(status);
            }
            failAttempt(error, retryableProviderError(error), retryAfterMs(*reply));
            return;
        }
        if (networkError != QNetworkReply::NoError) {
            auto kind = S3Error::Kind::Network;
            QString message = u"S3 network request failed (Qt error %1)."_s.arg(int(networkError));
            if (networkError == QNetworkReply::SslHandshakeFailedError) {
                kind = S3Error::Kind::Tls;
                message = u"S3 TLS handshake or certificate verification failed."_s;
            } else if (networkError == QNetworkReply::TimeoutError || networkError == QNetworkReply::ProxyTimeoutError) {
                kind = S3Error::Kind::Timeout;
                message = u"S3 request timed out."_s;
            } else if (networkError == QNetworkReply::ProtocolFailure) {
                kind = S3Error::Kind::Protocol;
                message = u"Invalid S3 HTTP response framing."_s;
            }
            failAttempt(makeError(kind, message, status), retryableNetworkError(networkError));
            return;
        }
        if (status != 200) {
            finish(makeError(S3Error::Kind::Protocol, u"Missing S3 HTTP status."_s));
            return;
        }

        if (operation == Operation::List) {
            receiveList();
        } else {
            receiveObject();
        }
    }

    void receiveList()
    {
        auto page = S3Response::parseListPage(responseXml);
        if (!page) {
            auto error = S3Response::error(*reply, responseXml, config.credentials);
            if (error.kind == S3Error::Kind::Provider) {
                failAttempt(error, retryableProviderError(error), retryAfterMs(*reply));
            } else {
                finish(makeError(S3Error::Kind::Protocol, u"Invalid S3 listing response."_s, 200));
            }
            return;
        }
        if (page->truncated && (page->nextToken.isEmpty() || seenTokens.contains(page->nextToken))) {
            finish(makeError(S3Error::Kind::Protocol, u"S3 listing returned a missing or repeated continuation token."_s, 200));
            return;
        }

        for (auto &entry : page->objects) {
            objects.append(std::move(entry));
        }
        if (!page->truncated) {
            finish();
            return;
        }
        token = std::move(page->nextToken);
        seenTokens.insert(token);
        retries = 0;
        closeReply();
        nextAttempt->start(0);
    }

    void receiveObject()
    {
        object = S3Response::objectInfo(*reply, keyOrPrefix);
        if ((!options.ifMatch.isEmpty() && object.eTag != options.ifMatch)
            || (!options.versionId.isEmpty() && object.versionId != options.versionId)) {
            finish(makeError(S3Error::Kind::PreconditionFailed, u"S3 returned a different or missing object validator."_s, 200));
            return;
        }
        if (download) {
            const auto size = download->size();
            if (object.size >= 0 && size != object.size) {
                failAttempt(makeError(S3Error::Kind::Protocol, u"S3 object length does not match the response header."_s, 200), true);
                return;
            }
            if (!download->flush()) {
                finish(makeError(S3Error::Kind::LocalIo, u"Could not flush the S3 object to temporary storage."_s, 200));
                return;
            }
            download->close();
            if (!static_cast<QFile &>(*download).open(QIODevice::ReadOnly)) {
                finish(makeError(S3Error::Kind::LocalIo, u"Could not reopen the downloaded S3 object."_s, 200));
                return;
            }
            object.size = size;
        }
        finish();
    }

    S3Job *const q;
    const S3Config config;
    QNetworkAccessManager *const network;
    const Operation operation;
    const QString keyOrPrefix;
    const S3ReadOptions options;
    QTimer *const deadline;
    QTimer *const nextAttempt;
    QPointer<QNetworkReply> reply;
    QByteArray responseXml;
    QString token;
    QSet<QString> seenTokens;
    int retries = 0;
    bool finished = false;
    S3Error resultError;
    QList<S3ObjectInfo> objects;
    S3ObjectInfo object;
    std::unique_ptr<QTemporaryFile> download;
};

S3Job::S3Job(S3Client *client, Operation operation, const QString &keyOrPrefix, const S3ReadOptions &options)
    : QObject(client)
    , d(std::make_unique<Private>(this, client, operation, keyOrPrefix, options))
{
}

S3Job::~S3Job() = default;

bool S3Job::isFinished() const
{
    return d->finished;
}

const S3Error &S3Job::error() const
{
    return d->resultError;
}

const QList<S3ObjectInfo> &S3Job::objects() const
{
    static const QList<S3ObjectInfo> empty;
    return d->finished ? d->objects : empty;
}

const S3ObjectInfo &S3Job::object() const
{
    static const S3ObjectInfo empty;
    return d->finished ? d->object : empty;
}

QIODevice *S3Job::body() const
{
    return d->finished ? d->download.get() : nullptr;
}

void S3Job::cancel()
{
    if (!d->finished) {
        d->finish(makeError(S3Error::Kind::Cancelled, u"S3 operation cancelled."_s));
    }
}

S3Client::S3Client(const S3Config &config, QObject *parent)
    : QObject(parent)
    , m_config(config)
    , m_network(new QNetworkAccessManager(this))
{
}

S3Job *S3Client::listObjects(const QString &prefix)
{
    return new S3Job(this, S3Job::Operation::List, prefix, {});
}

S3Job *S3Client::headObject(const QString &key, const S3ReadOptions &options)
{
    return new S3Job(this, S3Job::Operation::Head, key, options);
}

S3Job *S3Client::getObject(const QString &key, const S3ReadOptions &options)
{
    return new S3Job(this, S3Job::Operation::Get, key, options);
}
}
