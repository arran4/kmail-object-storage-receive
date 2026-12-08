// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "storage/s3client.h"
#include "storage/s3request_p.h"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QNetworkProxy>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>

#include <functional>

using namespace Qt::StringLiterals;
using namespace ObjectStorageMail;

namespace
{
struct Request {
    QByteArray method;
    QByteArray target;
    QMap<QByteArray, QByteArray> headers;
};

struct Response {
    int status = 200;
    QByteArray body = {};
    QMap<QByteArray, QByteArray> headers = {};
    bool disconnect = true;
};

class MockS3 : public QTcpServer
{
public:
    using Handler = std::function<void(const Request &, QTcpSocket *)>;

    explicit MockS3(Handler handler = {})
        : handler(std::move(handler))
    {
    }

    S3Config config() const
    {
        S3Config config;
        config.provider = S3Config::Provider::Custom;
        config.endpoint = QUrl(u"http://127.0.0.1:%1/fixture"_s.arg(serverPort()));
        if (!certificate.isNull()) {
            config.endpoint.setScheme(u"https"_s);
        }
        config.region = u"test-region"_s;
        config.bucket = u"inbox"_s;
        config.credentials = {"fixture-access-id", "fixture-secret"};
        config.allowInsecureHttp = true;
        config.attemptTimeoutMs = 5000;
        config.retryDelayMs = 10;
        return config;
    }

    static void send(QTcpSocket *socket, const Response &response)
    {
        QByteArray wire = "HTTP/1.1 " + QByteArray::number(response.status) + " Mock\r\n"
            "Connection: close\r\n";
        if (!response.headers.contains("Content-Length") && !response.headers.contains("Transfer-Encoding")) {
            wire += "Content-Length: " + QByteArray::number(response.body.size()) + "\r\n";
        }
        for (auto it = response.headers.cbegin(); it != response.headers.cend(); ++it) {
            wire += it.key() + ": " + it.value() + "\r\n";
        }
        socket->write(wire + "\r\n");
        socket->write(response.body);
        if (response.disconnect) {
            socket->disconnectFromHost();
        }
    }

    QList<Request> requests;
    Handler handler;
    QSslCertificate certificate;
    QSslKey key;

protected:
    void incomingConnection(qintptr descriptor) override
    {
        auto *tls = certificate.isNull() ? nullptr : new QSslSocket(this);
        auto *socket = tls ? tls : new QTcpSocket(this);
        if (!socket->setSocketDescriptor(descriptor)) {
            socket->deleteLater();
            return;
        }
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QTcpSocket::readyRead, this, [this, socket, buffer = QByteArray()]() mutable {
            buffer += socket->readAll();
            if (socket->property("receivedRequest").toBool() || !buffer.contains("\r\n\r\n")) {
                return;
            }
            socket->setProperty("receivedRequest", true);
            const auto lines = buffer.split('\n');
            const auto requestLine = lines.constFirst().split(' ');
            Request request{requestLine.value(0), requestLine.value(1), {}};
            for (auto line = lines.cbegin() + 1; line != lines.cend(); ++line) {
                const auto colon = line->indexOf(':');
                if (colon > 0) {
                    request.headers.insert(line->left(colon).toLower(), line->mid(colon + 1).trimmed());
                }
            }
            requests.append(request);
            if (handler) {
                handler(request, socket);
            }
        });
        if (tls) {
            tls->setLocalCertificate(certificate);
            tls->setPrivateKey(key);
            tls->setPeerVerifyMode(QSslSocket::VerifyNone);
            tls->startServerEncryption();
        }
    }
};

class ScopedSslConfiguration
{
public:
    ~ScopedSslConfiguration()
    {
        QSslConfiguration::setDefaultConfiguration(original);
    }

    const QSslConfiguration original = QSslConfiguration::defaultConfiguration();
};

QByteArray listPage(const QByteArray &contents, const QByteArray &token = {}, bool encoded = true)
{
    QByteArray body = "<?xml version=\"1.0\"?><ListBucketResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">";
    body += contents;
    if (encoded) {
        body += "<EncodingType>url</EncodingType>";
    }
    if (token.isNull()) {
        body += "<IsTruncated>false</IsTruncated>";
    } else {
        body += "<IsTruncated>true</IsTruncated><NextContinuationToken>" + token + "</NextContinuationToken>";
    }
    return body + "</ListBucketResult>";
}

QByteArray listObject(const QByteArray &key)
{
    return "<Contents><Key>" + key + "</Key><LastModified>2025-01-02T03:04:05.000Z</LastModified>"
        "<ETag>&quot;fixture-etag&quot;</ETag><Size>12345678901</Size></Contents>";
}

bool validWireSignature(const Request &request, const S3Config &config)
{
    S3Request::Headers headers{{"host", request.headers.value("host")}};
    if (request.headers.contains("if-match")) {
        headers.insert("if-match", request.headers.value("if-match"));
    }
    const auto timestamp = QDateTime::fromString(QString::fromLatin1(request.headers.value("x-amz-date")), u"yyyyMMdd'T'HHmmss'Z'"_s);
    const auto index = request.target.indexOf('?');
    const auto path = index < 0 ? request.target : request.target.left(index);
    const auto query = index < 0 ? QByteArray() : request.target.mid(index + 1);
    const auto signedValue = S3Request::sign(request.method, path, query, config.region.toLatin1(), config.credentials, timestamp, headers);
    return request.headers.value("authorization") == signedValue
        && request.headers.value("x-amz-content-sha256") == headers.value("x-amz-content-sha256");
}
}

class S3ClientTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
        qputenv("TZ", "UTC");
    }

    void paginatedListing()
    {
        QByteArray contents;
        for (int i = 0; i < 999; ++i) {
            contents += listObject("in%2Fmail-" + QByteArray::number(i));
        }
        contents += listObject("in%2F%E9%82%AE%E4%BB%B6%2F..%2F%2F%2B%20%252F%00%0D%23%3F");
        const auto first = listPage(contents, "opaque+/%2F=&amp; ");
        const auto last = listPage(listObject("%EF%BB%BFin%2Flast"));
        MockS3 server;
        server.handler = [&](const Request &, QTcpSocket *socket) {
            if (server.requests.size() == 1) {
                MockS3::send(socket, {.body = first});
            } else if (server.requests.size() == 2) {
                MockS3::send(socket, {.status = 503, .body = "<Error><Code>SlowDown</Code></Error>"});
            } else {
                MockS3::send(socket, {.body = last});
            }
        };
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());
        auto *job = client.listObjects(u"in/+ %"_s);
        QSignalSpy done(job, &S3Job::finished);
        QVERIFY(!job->isFinished());

        QTRY_COMPARE(done.size(), 1);
        QCOMPARE(job->error().kind, S3Error::Kind::None);
        QCOMPARE(server.requests.size(), 3);
        QCOMPARE(server.requests[0].target, "/fixture/inbox?encoding-type=url&list-type=2&prefix=in%2F%2B%20%25");
        QCOMPARE(server.requests[1].target,
                 "/fixture/inbox?continuation-token=opaque%2B%2F%252F%3D%26%20&encoding-type=url&list-type=2&prefix=in%2F%2B%20%25");
        QCOMPARE(server.requests[2].target, server.requests[1].target);
        for (const auto &request : server.requests) {
            QCOMPARE(request.method, "GET");
            QVERIFY(validWireSignature(request, server.config()));
        }

        QCOMPARE(job->objects().size(), 1001);
        QCOMPARE(job->objects().front().key, u"in/mail-0"_s);
        QCOMPARE(job->objects()[999].key, u"in/邮件/..//+ %2F\0\r#?"_s);
        QCOMPARE(job->objects().back().key, u"\uFEFFin/last"_s);
        QCOMPARE(job->objects().back().eTag, "\"fixture-etag\"");
        QCOMPARE(job->objects().back().size, 12345678901);
        QCOMPARE(job->objects().back().lastModified, QDateTime::fromString(u"2025-01-02T03:04:05Z"_s, Qt::ISODate));
        QVERIFY(!job->body());
    }

    void listingFailure_data()
    {
        QTest::addColumn<int>("status");
        QTest::addColumn<QByteArray>("body");
        QTest::addColumn<S3Error::Kind>("kind");

        QTest::newRow("provider-error") << 403 << QByteArray("<Error><Code>AccessDenied</Code></Error>") << S3Error::Kind::Provider;
        QTest::newRow("embedded-provider-error") << 200 << QByteArray("<Error><Code>AccessDenied</Code></Error>") << S3Error::Kind::Provider;
        QTest::newRow("invalid-xml") << 200 << QByteArray("<ListBucketResult><Contents>") << S3Error::Kind::Protocol;
        QTest::newRow("extra-root") << 200 << (listPage({}) + "<another/>") << S3Error::Kind::Protocol;
        QTest::newRow("invalid-escape") << 200 << listPage(listObject("key%2x")) << S3Error::Kind::Protocol;
        QTest::newRow("invalid-utf8") << 200 << listPage(listObject("key%C3")) << S3Error::Kind::Protocol;
        QTest::newRow("repeat-token") << 200 << listPage({}, "page-2") << S3Error::Kind::Protocol;
        QTest::newRow("missing-token") << 200 << listPage({}, "") << S3Error::Kind::Protocol;
        QTest::newRow("contradictory-truncation")
            << 200 << QByteArray("<ListBucketResult><IsTruncated>false</IsTruncated><NextContinuationToken>next</NextContinuationToken></ListBucketResult>")
            << S3Error::Kind::Protocol;
        QTest::newRow("duplicate-truncation")
            << 200 << QByteArray("<ListBucketResult><IsTruncated>true</IsTruncated><IsTruncated>false</IsTruncated></ListBucketResult>")
            << S3Error::Kind::Protocol;
    }

    void listingFailure()
    {
        QFETCH(int, status);
        QFETCH(QByteArray, body);
        QFETCH(S3Error::Kind, kind);

        MockS3 server;
        server.handler = [&](const Request &, QTcpSocket *socket) {
            if (server.requests.size() == 1) {
                MockS3::send(socket, {.body = listPage(listObject("literal+%2F&amp;"), "page-2", false)});
            } else {
                MockS3::send(socket, {.status = status, .body = body});
            }
        };
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());
        auto *job = client.listObjects();
        QTRY_VERIFY(job->isFinished());
        QCOMPARE(job->error().kind, kind);
        QCOMPARE(job->error().httpStatus, status);
        QCOMPARE(server.requests.size(), 2);
        QVERIFY(job->objects().isEmpty());
    }

    void listingWithoutEncoding()
    {
        MockS3 server([](const Request &, QTcpSocket *socket) {
            MockS3::send(socket, {.body = listPage(listObject("literal+%2F&amp;"), {}, false)});
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());
        auto *job = client.listObjects();
        QTRY_VERIFY(job->isFinished());
        QCOMPARE(job->error().kind, S3Error::Kind::None);
        QCOMPARE(job->objects().size(), 1);
        QCOMPARE(job->objects().constFirst().key, u"literal+%2F&"_s);
    }

    void headAndGet()
    {
        const auto message = "Subject: Synthetic fixture\r\nContent-Type: application/octet-stream\r\n\r\n"_ba
            + QByteArray::fromHex("00ff800d0a");
        const auto key = u"/.././nested//邮件+ %2F?&#\\\0\r"_s;
        const S3ReadOptions options{"\"v-opaque\"", u"version/+?=%"_s};
        MockS3 server([&](const Request &request, QTcpSocket *socket) {
            MockS3::send(socket,
                         {.body = request.method == "HEAD" ? QByteArray() : message,
                          .headers = {{"Content-Length", QByteArray::number(message.size())},
                                      {"Content-Type", "message/rfc822"},
                                      {"ETag", options.ifMatch},
                                      {"Last-Modified", "Thu, 02 Jan 2025 03:04:05 GMT"},
                                      {"X-Amz-Version-Id", options.versionId.toUtf8()},
                                      {"X-Amz-Meta-Fixture", "opaque value"}}});
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());
        auto *head = client.headObject(key, options);
        auto *get = client.getObject(key, options);
        QTRY_VERIFY(head->isFinished() && get->isFinished());
        QCOMPARE(server.requests.size(), 2);
        QVERIFY(server.requests[0].method != server.requests[1].method);
        for (const auto &request : server.requests) {
            QCOMPARE(request.target, "/fixture/inbox//.././nested//%E9%82%AE%E4%BB%B6%2B%20%252F%3F%26%23%5C%00%0D?versionId=version%2F%2B%3F%3D%25");
            QCOMPARE(request.headers.value("host"), "127.0.0.1:" + QByteArray::number(server.serverPort()));
            QCOMPARE(request.headers.value("if-match"), options.ifMatch);
            QCOMPARE(request.headers.value("accept-encoding"), "identity");
            QVERIFY(validWireSignature(request, server.config()));
        }
        for (auto *job : {head, get}) {
            QCOMPARE(job->error().kind, S3Error::Kind::None);
            QCOMPARE(job->object().key, key);
            QCOMPARE(job->object().eTag, options.ifMatch);
            QCOMPARE(job->object().size, message.size());
            QCOMPARE(job->object().versionId, options.versionId);
            QCOMPARE(job->object().contentType, "message/rfc822");
            QCOMPARE(job->object().userMetadata.value("fixture"), "opaque value");
            QCOMPARE(job->object().lastModified, QDateTime::fromString(u"2025-01-02T03:04:05Z"_s, Qt::ISODate));
        }
        QVERIFY(!head->body());
        QVERIFY(get->body());
        QVERIFY(!get->body()->isWritable());
        QCOMPARE(get->body()->pos(), 0);
        QCOMPARE(get->body()->readAll(), message);
    }

    void downloadRetryAndLargeBody_data()
    {
        QTest::addColumn<QString>("key");
        QTest::newRow("normal") << u"large"_s;
        QTest::newRow("exact-path") << u"folder/../large"_s;
    }

    void downloadRetryAndLargeBody()
    {
        QFETCH(QString, key);
        QByteArray message(9 * 1024 * 1024 + 41, Qt::Uninitialized);
        for (qsizetype i = 0; i < message.size(); ++i) {
            message[i] = char(i % 251);
        }
        MockS3 server;
        server.handler = [&](const Request &, QTcpSocket *socket) {
            if (server.requests.size() == 1) {
                MockS3::send(socket, {.body = QByteArray(128 * 1024, 'x'), .headers = {{"Content-Length", QByteArray::number(message.size())}}});
            } else {
                MockS3::send(socket, {.body = message, .headers = {{"Content-Encoding", "gzip"}}});
            }
        };
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());
        auto *job = client.getObject(key);

        QTRY_VERIFY(job->isFinished());
        QCOMPARE(job->error().kind, S3Error::Kind::None);
        QCOMPARE(server.requests.size(), 2);
        QCOMPARE(job->object().size, message.size());
        QCOMPARE(job->object().contentEncoding, "gzip");
        QVERIFY(job->body());
        QCryptographicHash result(QCryptographicHash::Sha256);
        QVERIFY(result.addData(job->body()));
        QCOMPARE(result.result(), QCryptographicHash::hash(message, QCryptographicHash::Sha256));
    }

    void emptyAndChunkedObjects_data()
    {
        QTest::addColumn<QString>("prefix");
        QTest::newRow("normal") << u""_s;
        QTest::newRow("exact-path") << u"folder/./"_s;
    }

    void emptyAndChunkedObjects()
    {
        QFETCH(QString, prefix);
        MockS3 server([](const Request &request, QTcpSocket *socket) {
            if (request.target.endsWith("/chunked")) {
                MockS3::send(socket, {.body = "3\r\nA\0B\r\n2\r\n\r\n\r\n0\r\n\r\n"_ba, .headers = {{"Transfer-Encoding", "chunked"}}});
            } else {
                MockS3::send(socket, {});
            }
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());

        auto *empty = client.getObject(prefix + u"empty"_s);
        auto *chunked = client.getObject(prefix + u"chunked"_s);
        QTRY_VERIFY(empty->isFinished() && chunked->isFinished());
        QCOMPARE(empty->error().kind, S3Error::Kind::None);
        QCOMPARE(chunked->error().kind, S3Error::Kind::None);
        QCOMPARE(empty->object().size, 0);
        QCOMPARE(chunked->object().size, 5);
        QVERIFY(empty->body());
        QVERIFY(chunked->body());
        QCOMPARE(empty->body()->readAll(), QByteArray());
        QCOMPARE(chunked->body()->readAll(), "A\0B\r\n"_ba);
    }

    void exactPathFraming()
    {
        MockS3 server([](const Request &request, QTcpSocket *socket) {
            if (request.target.endsWith("/close-delimited")) {
                socket->write("HTTP/1.1 103 Early Hints\r\nLink: </sample>\r\n\r\n"
                              "HTTP/1.0 200 OK\r\nContent-Type: message/rfc822\r\n\r\nexact bytes");
                socket->disconnectFromHost();
            } else if (request.target.endsWith("/bad-chunk")) {
                MockS3::send(socket, {.body = "1\r\nx\r\nnot-hex\r\n", .headers = {{"Transfer-Encoding", "chunked"}}});
            } else {
                MockS3::send(socket, {.body = {}, .headers = {{"Transfer-Encoding", "chunked"}, {"Content-Length", "10"}}});
            }
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());
        auto *closeDelimited = client.getObject(u"folder/../close-delimited"_s);
        auto *badChunk = client.getObject(u"folder/../bad-chunk"_s);
        auto *ambiguous = client.getObject(u"folder/../bad-length"_s);
        QTRY_VERIFY(closeDelimited->isFinished() && badChunk->isFinished() && ambiguous->isFinished());
        QCOMPARE(closeDelimited->error().kind, S3Error::Kind::None);
        QVERIFY(closeDelimited->body());
        QCOMPARE(closeDelimited->body()->readAll(), "exact bytes");
        for (auto *job : {badChunk, ambiguous}) {
            QCOMPARE(job->error().kind, S3Error::Kind::Protocol);
            QVERIFY(!job->body());
        }
        QCOMPARE(server.requests.size(), 3);
    }

    void staleValidators()
    {
        MockS3 server([](const Request &request, QTcpSocket *socket) {
            if (request.target.endsWith("stale")) {
                MockS3::send(socket,
                             {.status = 412,
                              .body = "<Error><Code>PreconditionFailed</Code><Message>Stale fixture</Message><RequestId>example-412</RequestId></Error>"});
            } else {
                MockS3::send(socket, {.body = "different revision", .headers = {{"ETag", "\"different\""}, {"x-amz-version-id", "different"}}});
            }
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());

        auto *get = client.getObject(u"stale"_s, {"\"old\"", {}});
        auto *head = client.headObject(u"stale"_s, {"\"old\"", {}});
        auto *wrongETag = client.getObject(u"ignored-etag"_s, {"\"old\"", {}});
        auto *wrongVersion = client.getObject(u"ignored-version"_s, {{}, u"old"_s});
        QTRY_VERIFY(get->isFinished() && head->isFinished() && wrongETag->isFinished() && wrongVersion->isFinished());

        for (auto *job : {get, head, wrongETag, wrongVersion}) {
            QCOMPARE(job->error().kind, S3Error::Kind::PreconditionFailed);
            QVERIFY(!job->body());
            QVERIFY(job->object().key.isEmpty());
        }
        QCOMPARE(get->error().httpStatus, 412);
        QCOMPARE(get->error().code, u"PreconditionFailed"_s);
        QCOMPARE(get->error().requestId, u"example-412"_s);
        QCOMPARE(head->error().httpStatus, 412);
        QCOMPARE(wrongETag->error().httpStatus, 200);
        QCOMPARE(wrongVersion->error().httpStatus, 200);
        QCOMPARE(server.requests.size(), 4);
    }

    void providerErrorsAndRetryBound()
    {
        MockS3 server([](const Request &request, QTcpSocket *socket) {
            const auto signature = request.headers.value("authorization").split('=').constLast();
            MockS3::send(socket,
                         {.status = 503,
                          .body = "<Error><Code>SlowDown</Code><Message>fixture-access-id fixture-secret " + signature
                              + "</Message></Error>",
                          .headers = {{"x-amz-request-id", "example-503"}, {"x-amz-bucket-region", "another-region"}}});
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));
        auto config = server.config();
        config.retryDelayMs = 30;
        S3Client client(config);

        QElapsedTimer timer;
        timer.start();
        auto *job = client.getObject(u"fixture-private-key"_s);
        QTRY_VERIFY(job->isFinished());
        QCOMPARE(server.requests.size(), 3);
        QVERIFY(timer.elapsed() >= 70);
        QCOMPARE(job->error().kind, S3Error::Kind::Provider);
        QCOMPARE(job->error().httpStatus, 503);
        QCOMPARE(job->error().code, u"SlowDown"_s);
        QCOMPARE(job->error().requestId, u"example-503"_s);
        QCOMPARE(job->error().bucketRegion, u"another-region"_s);
        QCOMPARE(job->error().message, u"[redacted] [redacted] [redacted]"_s);
        QVERIFY(!job->body());
    }

    void honoursRetryAfter()
    {
        QElapsedTimer timer;
        qint64 secondAttempt = 0;
        MockS3 server;
        server.handler = [&](const Request &, QTcpSocket *socket) {
            if (server.requests.size() == 1) {
                timer.start();
                MockS3::send(socket, {.status = 429, .headers = {{"Retry-After", "1"}}});
            } else {
                secondAttempt = timer.elapsed();
                MockS3::send(socket, {.body = listPage({})});
            }
        };
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());
        auto *job = client.listObjects();
        QTRY_VERIFY(job->isFinished());
        QCOMPARE(job->error().kind, S3Error::Kind::None);
        QCOMPARE(server.requests.size(), 2);
        QVERIFY(secondAttempt >= 900);
    }

    void rejectsRedirect_data()
    {
        QTest::addColumn<QString>("key");
        QTest::newRow("normal") << u"object"_s;
        QTest::newRow("exact-path") << u"folder/../object"_s;
    }

    void rejectsRedirect()
    {
        QFETCH(QString, key);
        MockS3 destination;
        QVERIFY(destination.listen(QHostAddress::LocalHost));
        MockS3 server([&](const Request &, QTcpSocket *socket) {
            MockS3::send(socket,
                         {.status = 307,
                          .headers = {{"Location", destination.config().endpoint.toEncoded()}, {"x-amz-bucket-region", "hint"}}});
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());
        auto *job = client.getObject(key);
        QTRY_VERIFY(job->isFinished());
        QCOMPARE(job->error().kind, S3Error::Kind::Redirect);
        QCOMPARE(job->error().httpStatus, 307);
        QCOMPARE(job->error().bucketRegion, u"hint"_s);
        QCOMPARE(server.requests.size(), 1);
        QVERIFY(destination.requests.isEmpty());
    }

    void timeout()
    {
        MockS3 server([](const Request &, QTcpSocket *socket) {
            MockS3::send(socket, {.body = "unfinished", .headers = {{"Content-Length", "10000"}}, .disconnect = false});
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));
        auto config = server.config();
        config.attemptTimeoutMs = 150;
        config.maxRetries = 1;
        S3Client client(config);

        auto *job = client.getObject(u"slow"_s);
        QSignalSpy done(job, &S3Job::finished);
        QTRY_COMPARE(done.size(), 1);
        QCOMPARE(job->error().kind, S3Error::Kind::Timeout);
        QCOMPARE(server.requests.size(), 2);
        QVERIFY(!job->body());
    }

    void cancellation()
    {
        MockS3 server;
        server.handler = [&](const Request &request, QTcpSocket *socket) {
            if (request.target.contains("list-type") && !request.target.contains("continuation-token")) {
                MockS3::send(socket, {.body = listPage(listObject("first"), "next")});
            } else if (request.target.endsWith("backoff")) {
                MockS3::send(socket, {.status = 503, .headers = {{"Retry-After", "1"}}});
            } else {
                MockS3::send(socket, {.body = "unfinished", .headers = {{"Content-Length", "10000"}}, .disconnect = false});
            }
        };
        QVERIFY(server.listen(QHostAddress::LocalHost));
        S3Client client(server.config());

        auto *queued = client.getObject(u"queued"_s);
        QSignalSpy queuedDone(queued, &S3Job::finished);
        queued->cancel();
        QCOMPARE(queuedDone.size(), 1);
        QCOMPARE(queued->error().kind, S3Error::Kind::Cancelled);
        QVERIFY(server.requests.isEmpty());

        auto *list = client.listObjects();
        QSignalSpy listDone(list, &S3Job::finished);
        QTRY_COMPARE(server.requests.size(), 2);
        QVERIFY(list->objects().isEmpty());
        list->cancel();
        QCOMPARE(listDone.size(), 1);
        QVERIFY(list->objects().isEmpty());
        QCOMPARE(list->error().kind, S3Error::Kind::Cancelled);

        auto *inFlight = client.getObject(u"folder/../active"_s);
        auto *backoff = client.getObject(u"backoff"_s);
        QSignalSpy activeDone(inFlight, &S3Job::finished);
        QSignalSpy backoffDone(backoff, &S3Job::finished);
        QTRY_COMPARE(server.requests.size(), 4);
        QVERIFY(!inFlight->body());
        inFlight->cancel();
        backoff->cancel();
        QTest::qWait(1100);
        for (auto *job : {inFlight, backoff}) {
            QCOMPARE(job->error().kind, S3Error::Kind::Cancelled);
            QVERIFY(!job->body());
        }
        QCOMPARE(activeDone.size(), 1);
        QCOMPARE(backoffDone.size(), 1);
        QCOMPARE(server.requests.size(), 4);
    }

    void deletionAbortsRequest()
    {
        int disconnected = 0;
        MockS3 server([&](const Request &, QTcpSocket *socket) {
            connect(socket, &QTcpSocket::disconnected, this, [&] {
                ++disconnected;
            });
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));
        auto client = std::make_unique<S3Client>(server.config());
        auto *job = client->getObject(u"cancel-on-destruction"_s);
        QTRY_COMPARE(server.requests.size(), 1);
        delete job;
        QTRY_COMPARE(disconnected, 1);

        QPointer<S3Job> second = client->getObject(u"client-destruction"_s);
        QTRY_COMPARE(server.requests.size(), 2);
        client.reset();
        QVERIFY(second.isNull());
        QTRY_COMPARE(disconnected, 2);
    }

    void tlsCertificateVerification()
    {
        if (!QSslSocket::supportsSsl()) {
            QSKIP("Qt TLS backend unavailable");
        }
        MockS3 server([](const Request &, QTcpSocket *socket) {
            MockS3::send(socket, {.body = "fixture"});
        });
        // A synthetic loopback certificate and key with SAN 127.0.0.1.
        server.certificate = QSslCertificate(R"(-----BEGIN CERTIFICATE-----
MIIBqTCCAU+gAwIBAgIBATAKBggqhkjOPQQDAjAoMSYwJAYDVQQDDB1TMyBzeW50
aGV0aWMgbG9vcGJhY2sgZml4dHVyZTAgFw0yMDAxMDEwMDAwMDBaGA8yMDUwMDEw
MTAwMDAwMFowKDEmMCQGA1UEAwwdUzMgc3ludGhldGljIGxvb3BiYWNrIGZpeHR1
cmUwWTATBgcqhkjOPQIBBggqhkjOPQMBBwNCAAShRxaDOul7M6wIasdZnjaAVOa9
VLExcFupO3ef+QqXHFO4eh13dGdWcYxXhGpGzw+uuLlmv6ohNhgvwHWlWo+po2gw
ZjAPBgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIChDATBgNVHSUEDDAKBggr
BgEFBQcDATAPBgNVHREECDAGhwR/AAABMB0GA1UdDgQWBBRHDs/wL45M5rbzSF/X
Tol20XmwRDAKBggqhkjOPQQDAgNIADBFAiEAl9J5x3nzSawi+hP4GabYFD5cdTZo
9D9E9UBrEdKITQYCIGVWWPvDHyrRESjQEgfWw0XlxyWkTuxygm2c4YR5nY+y
-----END CERTIFICATE-----
)");
        server.key = QSslKey(R"(-----BEGIN EC PRIVATE KEY-----
MHcCAQEEIJ5yhL5JwbNBKSeKax2MV9IkUiQ2d7tBCtR70oS/9JyroAoGCCqGSM49
AwEHoUQDQgAEoUcWgzrpezOsCGrHWZ42gFTmvVSxMXBbqTt3n/kKlxxTuHodd3Rn
VnGMV4RqRs8Prri5Zr+qITYYL8B1pVqPqQ==
-----END EC PRIVATE KEY-----
)", QSsl::Ec);
        QVERIFY(!server.certificate.isNull());
        QVERIFY(!server.key.isNull());
        QVERIFY(server.listen(QHostAddress::LocalHost));

        const ScopedSslConfiguration scope;
        for (const auto &key : {u"ordinary"_s, u"folder/../exact"_s}) {
            S3Client client(server.config());
            auto *get = client.getObject(key);
            QTRY_VERIFY(get->isFinished());
            QCOMPARE(get->error().kind, S3Error::Kind::Tls);
        }
        QVERIFY(server.requests.isEmpty());

        auto trusted = scope.original;
        trusted.addCaCertificate(server.certificate);
        QSslConfiguration::setDefaultConfiguration(trusted);
        for (const auto &key : {u"ordinary"_s, u"folder/../exact"_s}) {
            S3Client client(server.config());
            auto *get = client.getObject(key);
            QTRY_VERIFY(get->isFinished());
            QCOMPARE(get->error().kind, S3Error::Kind::None);
            QVERIFY(get->body());
            QCOMPARE(get->body()->readAll(), "fixture");
        }
        QCOMPARE(server.requests.size(), 2);
        QCOMPARE(server.requests[1].target, "/fixture/inbox/folder/../exact");
        QVERIFY(validWireSignature(server.requests[1], server.config()));

        auto wrongHost = server.config();
        wrongHost.endpoint.setHost(u"localhost"_s);
        for (const auto &key : {u"ordinary"_s, u"folder/../exact"_s}) {
            S3Client client(wrongHost);
            auto *get = client.getObject(key);
            QTRY_VERIFY(get->isFinished());
            QCOMPARE(get->error().kind, S3Error::Kind::Tls);
        }
        QCOMPARE(server.requests.size(), 2);
    }
};

QTEST_GUILESS_MAIN(S3ClientTest)
#include "s3client_test.moc"
