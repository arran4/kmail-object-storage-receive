// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "storage/s3request_p.h"

#include <QtTest>

using namespace Qt::StringLiterals;
using namespace ObjectStorageMail;

namespace
{
QDateTime exampleTime()
{
    return QDateTime::fromString(u"2013-05-24T00:00:00Z"_s, Qt::ISODate);
}

S3Config configFor(S3Config::Provider provider)
{
    S3Config config;
    config.provider = provider;
    config.bucket = u"mail-bucket"_s;
    config.credentials = {"fixture-id", "fixture-secret"};
    return config;
}
}

class S3RequestTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void awsVectors_data()
    {
        QTest::addColumn<QByteArray>("path");
        QTest::addColumn<QByteArray>("query");
        QTest::addColumn<QByteArray>("range");
        QTest::addColumn<QByteArray>("signature");

        // AWS S3 header-based SigV4 examples:
        // https://docs.aws.amazon.com/AmazonS3/latest/developerguide/sig-v4-header-based-auth.html
        QTest::newRow("get-object") << QByteArray("/test.txt") << QByteArray() << QByteArray("bytes=0-9")
                                   << QByteArray("f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41");
        QTest::newRow("get-bucket-lifecycle") << QByteArray("/") << QByteArray("lifecycle=") << QByteArray()
                                             << QByteArray("fea454ca298b7da1c68078a5d1bdbfbbe0d65c699e0f91ac7a200a0136783543");
        QTest::newRow("get-bucket-list") << QByteArray("/") << QByteArray("max-keys=2&prefix=J") << QByteArray()
                                        << QByteArray("34b48302e7b5fa45bde8084f4b7868a86f0a534bc59db6670ed5711ef69dc6f7");
    }

    void awsVectors()
    {
        QFETCH(QByteArray, path);
        QFETCH(QByteArray, query);
        QFETCH(QByteArray, range);
        QFETCH(QByteArray, signature);

        S3Request::Headers headers{{"host", "examplebucket.s3.amazonaws.com"}};
        if (!range.isEmpty()) {
            // Leading and trailing whitespace are canonicalized.
            headers.insert("range", " \t" + range + ' ');
        }
        const S3Credentials credentials{"AKIAIOSFODNN7EXAMPLE", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY"};
        const auto authorization = S3Request::sign("GET", path, query, "us-east-1", credentials, exampleTime(), headers);
        const QByteArray signedHeaders = range.isEmpty() ? "host;x-amz-content-sha256;x-amz-date" : "host;range;x-amz-content-sha256;x-amz-date";
        QCOMPARE(authorization,
                 "AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/20130524/us-east-1/s3/aws4_request,SignedHeaders=" + signedHeaders
                     + ",Signature=" + signature);
        QCOMPARE(headers.value("x-amz-date"), "20130524T000000Z");
    }

    void canonicalEncoding()
    {
        QCOMPARE(S3Request::canonicalQuery({{"z", " "}, {"a", "a=b&c?d+e%"}, {"a", "\xE6\x96\x87"}, {"/", "/"}, {"lifecycle", {}}}),
                 "%2F=%2F&a=%E6%96%87&a=a%3Db%26c%3Fd%2Be%25&lifecycle=&z=%20");
        QCOMPARE(S3Request::encode("/a//.././%+~! #?", true), "/a//.././%25%2B~%21%20%23%3F");
    }

    void endpoints()
    {
        using Provider = S3Config::Provider;
        using Addressing = S3Config::Addressing;

        auto config = configFor(Provider::Aws);
        auto request = S3Request::prepare(config, "GET", {}, {{"list-type", "2"}}, {}, exampleTime());
        QVERIFY(request);
        QCOMPARE(request->url().toEncoded(), "https://mail-bucket.s3.us-east-1.amazonaws.com/?list-type=2");
        QVERIFY(request->rawHeader("Authorization").contains("/us-east-1/s3/aws4_request"));

        config.region = u"cn-north-1"_s;
        config.addressing = Addressing::PathStyle;
        request = S3Request::prepare(config, "HEAD", u"raw/../mail"_s, {}, {}, exampleTime());
        QVERIFY(request);
        QCOMPARE(request->url().toEncoded(), "https://s3.cn-north-1.amazonaws.com.cn/mail-bucket/raw/../mail");
        QCOMPARE(request->rawHeader("host"), "s3.cn-north-1.amazonaws.com.cn");

        config = configFor(Provider::CloudflareR2);
        config.r2AccountId = u"0123456789abcdef0123456789abcdef"_s;
        request = S3Request::prepare(config, "GET", u"mail"_s, {}, {}, exampleTime());
        QVERIFY(request);
        QCOMPARE(request->url().toEncoded(), "https://0123456789abcdef0123456789abcdef.r2.cloudflarestorage.com/mail-bucket/mail");
        QVERIFY(request->rawHeader("Authorization").contains("/auto/s3/aws4_request"));

        config.endpoint = QUrl(u"https://r2.example.test:443"_s);
        config.region = u"us-east-1"_s;
        request = S3Request::prepare(config, "GET", {}, {}, {}, exampleTime());
        QVERIFY(request);
        QCOMPARE(request->url().toEncoded(), "https://r2.example.test/mail-bucket");
        QCOMPARE(request->rawHeader("host"), "r2.example.test");
        QVERIFY(request->rawHeader("Authorization").contains("/us-east-1/s3/aws4_request"));

        config = configFor(Provider::Custom);
        config.endpoint = QUrl(u"https://objects.example.test:9443/api/b%2F%3A/"_s);
        config.region = u"fixture-region"_s;
        config.addressing = Addressing::VirtualHost;
        request = S3Request::prepare(config, "GET", u"/邮件//../?+%2F#"_s, {{"versionId", "a/b+="}}, "\"opaque-tag\"", exampleTime());
        QVERIFY(request);
        QCOMPARE(request->url().toEncoded(), "https://mail-bucket.objects.example.test:9443/api/b%2F%3A//%E9%82%AE%E4%BB%B6//../%3F%2B%252F%23?versionId=a%2Fb%2B%3D");
        QCOMPARE(request->rawHeader("host"), "mail-bucket.objects.example.test:9443");
        QCOMPARE(request->rawHeader("if-match"), "\"opaque-tag\"");
        QVERIFY(request->rawHeader("Authorization").contains("SignedHeaders=host;if-match;x-amz-content-sha256;x-amz-date"));

        config.addressing = Addressing::PathStyle;
        config.endpoint = QUrl(u"http://[::1]:8080"_s);
        config.allowInsecureHttp = true;
        request = S3Request::prepare(config, "GET", u"mail"_s, {}, {}, exampleTime());
        QVERIFY(request);
        QCOMPARE(request->url().toEncoded(), "http://[::1]:8080/mail-bucket/mail");
        QCOMPARE(request->rawHeader("host"), "[::1]:8080");
    }

    void rejectsInvalidInputs()
    {
        auto config = configFor(S3Config::Provider::Custom);
        config.region = u"test"_s;
        for (const auto &endpoint : {u"http://localhost"_s, u"https://user@host"_s, u"https://@host"_s, u"https://host?prefix=other"_s,
                                     u"https://host#fragment"_s, u"file:///tmp/s3"_s, u"https://"_s, u"https://host:0"_s}) {
            config.endpoint = QUrl(endpoint);
            QVERIFY2(!S3Request::prepare(config, "GET", u"raw"_s, {}, {}, exampleTime()), qPrintable(endpoint));
        }
        config.endpoint = QUrl(u"https://host"_s);
        for (const auto &tag : {QByteArray("*"), QByteArray("\"etag\"\r\n"), QByteArray("W/\"tag\""), QByteArray("\"a\", \"b\"")}) {
            QVERIFY(!S3Request::prepare(config, "HEAD", u"raw"_s, {}, tag, exampleTime()));
        }
        config.credentials.accessKeyId = "invalid/id";
        QVERIFY(!S3Request::prepare(config, "GET", u"raw"_s, {}, {}, exampleTime()));
    }
};

QTEST_GUILESS_MAIN(S3RequestTest)
#include "s3request_test.moc"
