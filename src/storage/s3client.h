// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QUrl>

#include <memory>

class QIODevice;
class QNetworkAccessManager;

namespace ObjectStorageMail
{
class S3Client;

struct S3Credentials {
    QByteArray accessKeyId;
    QByteArray secretAccessKey;
};

struct S3Config {
    enum class Provider { Aws, CloudflareR2, Custom };
    enum class Addressing { ProviderDefault, PathStyle, VirtualHost };

    Provider provider = Provider::Aws;
    Addressing addressing = Addressing::ProviderDefault;
    QUrl endpoint; // Optional override for AWS or R2, required for Custom.
    QString region; // Defaults to us-east-1 for AWS and auto for R2.
    QString r2AccountId; // Used when an R2 endpoint override is absent.
    QString bucket;
    S3Credentials credentials;
    bool allowInsecureHttp = false; // Explicit opt-in for Custom endpoints only.

    int attemptTimeoutMs = 120000; // Wall-clock timeout per HTTP attempt.
    int maxRetries = 2; // Additional attempts per request or listing page, from 0 to 10.
    int retryDelayMs = 250; // Initial backoff, capped at 30 seconds.
};

struct S3ObjectInfo {
    QString key;
    QByteArray eTag; // Opaque HTTP entity tag, including its quotes.
    QDateTime lastModified;
    qint64 size = -1;
    QString versionId;
    QByteArray contentType;
    QByteArray contentEncoding;
    QMap<QByteArray, QByteArray> userMetadata; // Lowercase names without x-amz-meta-.
};

struct S3ReadOptions {
    QByteArray ifMatch; // A single quoted, strong ETag.
    QString versionId;
};

struct S3Error {
    enum class Kind {
        None,
        Configuration,
        Cancelled,
        Timeout,
        Network,
        Tls,
        Redirect,
        Provider,
        PreconditionFailed,
        Protocol,
        LocalIo,
    };

    Kind kind = Kind::None;
    int httpStatus = 0;
    QString code;
    QString message;
    QString requestId;
    QString bucketRegion;
};

// Jobs and their client are used from the same thread. Results become available
// at finished(); failed jobs expose no partial listing or body.
class S3Job : public QObject
{
    Q_OBJECT

public:
    ~S3Job() override;

    [[nodiscard]] bool isFinished() const;
    [[nodiscard]] const S3Error &error() const;
    [[nodiscard]] const QList<S3ObjectInfo> &objects() const;
    [[nodiscard]] const S3ObjectInfo &object() const;
    // GET returns a seekable, read-only device owned by the job, at position zero.
    [[nodiscard]] QIODevice *body() const;

public Q_SLOTS:
    void cancel();

Q_SIGNALS:
    void finished();

private:
    friend class S3Client;
    enum class Operation { List, Head, Get };
    S3Job(S3Client *client, Operation operation, const QString &keyOrPrefix, const S3ReadOptions &options);

    class Private;
    std::unique_ptr<Private> const d;
};

class S3Client : public QObject
{
public:
    explicit S3Client(const S3Config &config, QObject *parent = nullptr);

    // Returned jobs are children of the client. Connect finished() before returning
    // to the event loop. Delete a job when its results are no longer needed.
    [[nodiscard]] S3Job *listObjects(const QString &prefix = {});
    [[nodiscard]] S3Job *headObject(const QString &key, const S3ReadOptions &options = {});
    [[nodiscard]] S3Job *getObject(const QString &key, const S3ReadOptions &options = {});

private:
    friend class S3Job;
    const S3Config m_config;
    QNetworkAccessManager *const m_network;
};
}
