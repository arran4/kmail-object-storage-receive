// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "s3request_p.h"

#include <QCryptographicHash>
#include <QHostAddress>
#include <QMessageAuthenticationCode>
#include <QRegularExpression>
#include <QSslConfiguration>

#include <algorithm>

using namespace Qt::StringLiterals;

namespace ObjectStorageMail::S3Request
{
namespace
{
QByteArray sha256(const QByteArray &data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
}

QByteArray hmac(const QByteArray &key, const QByteArray &data)
{
    return QMessageAuthenticationCode::hash(data, key, QCryptographicHash::Sha256);
}

bool validEntityTag(const QByteArray &tag)
{
    if (tag.isEmpty()) {
        return true;
    }
    // RFC entity-tag grammar. A wildcard or list would weaken the precondition.
    return tag.size() >= 2 && tag.front() == '"' && tag.back() == '"'
        && std::all_of(tag.cbegin() + 1, tag.cend() - 1, [](unsigned char byte) {
               return byte == 0x21 || (byte >= 0x23 && byte != 0x7f);
           });
}

bool isDnsBucket(const QString &bucket)
{
    static const QRegularExpression label(u"^[a-z0-9](?:[a-z0-9-]*[a-z0-9])?$"_s);
    const auto labels = bucket.split(u'.');
    return bucket.size() <= 63 && std::all_of(labels.cbegin(), labels.cend(), [](const QString &part) {
        return label.match(part).hasMatch();
    });
}

QByteArray canonicalBasePath(const QUrl &endpoint)
{
    // Decode and encode each segment independently so escaped slashes stay escaped.
    const auto segments = endpoint.path(QUrl::FullyEncoded).toLatin1().split('/');
    QList<QByteArray> encoded;
    encoded.reserve(segments.size());
    for (const auto &segment : segments) {
        encoded.append(encode(QByteArray::fromPercentEncoding(segment)));
    }
    return encoded.join('/');
}
}

QByteArray encode(const QByteArray &value, bool preserveSlashes)
{
    return value.toPercentEncoding(preserveSlashes ? QByteArray("/") : QByteArray());
}

QByteArray canonicalQuery(const Query &query)
{
    Query encoded;
    encoded.reserve(query.size());
    for (const auto &[name, value] : query) {
        encoded.append({encode(name), encode(value)});
    }
    std::sort(encoded.begin(), encoded.end());

    QList<QByteArray> fields;
    fields.reserve(encoded.size());
    for (const auto &[name, value] : encoded) {
        fields.append(name + '=' + value);
    }
    return fields.join('&');
}

QByteArray sign(const QByteArray &method,
                const QByteArray &path,
                const QByteArray &query,
                const QByteArray &region,
                const S3Credentials &credentials,
                const QDateTime &now,
                Headers &headers)
{
    static const auto emptyHash = sha256({});
    const auto timestamp = now.toUTC().toString(u"yyyyMMdd'T'HHmmss'Z'"_s).toLatin1();
    headers.insert("x-amz-content-sha256", emptyHash);
    headers.insert("x-amz-date", timestamp);

    QByteArray canonicalHeaders;
    for (auto it = headers.cbegin(); it != headers.cend(); ++it) {
        canonicalHeaders += it.key() + ':' + it.value().simplified() + '\n';
    }
    const auto signedHeaders = headers.keys().join(';');
    const auto canonicalRequest = method + '\n' + path + '\n' + query + '\n' + canonicalHeaders + '\n' + signedHeaders + '\n' + emptyHash;
    const auto date = timestamp.left(8);
    const auto scope = date + '/' + region + "/s3/aws4_request";
    const auto stringToSign = "AWS4-HMAC-SHA256\n" + timestamp + '\n' + scope + '\n' + sha256(canonicalRequest);

    const auto dateKey = hmac("AWS4" + credentials.secretAccessKey, date);
    const auto regionKey = hmac(dateKey, region);
    const auto serviceKey = hmac(regionKey, "s3");
    const auto signingKey = hmac(serviceKey, "aws4_request");
    const auto signature = hmac(signingKey, stringToSign).toHex();

    return "AWS4-HMAC-SHA256 Credential=" + credentials.accessKeyId + '/' + scope + ",SignedHeaders=" + signedHeaders + ",Signature=" + signature;
}

std::optional<QNetworkRequest> prepare(const S3Config &config,
                                       const QByteArray &method,
                                       const QString &key,
                                       const Query &query,
                                       const QByteArray &ifMatch,
                                       const QDateTime &now)
{
    using Provider = S3Config::Provider;
    using Addressing = S3Config::Addressing;
    static const QRegularExpression scopePart(u"\\A[A-Za-z0-9_-]+\\z"_s);
    static const QRegularExpression bucketName(u"\\A[A-Za-z0-9_.-]+\\z"_s);
    static const QRegularExpression accountId(u"\\A[0-9a-fA-F]{32}\\z"_s);

    auto region = config.region;
    if (region.isEmpty()) {
        if (config.provider == Provider::Aws) {
            region = u"us-east-1"_s;
        } else if (config.provider == Provider::CloudflareR2) {
            region = u"auto"_s;
        }
    }
    if (!scopePart.match(region).hasMatch() || !scopePart.match(QString::fromLatin1(config.credentials.accessKeyId)).hasMatch()
        || config.credentials.secretAccessKey.isEmpty() || !bucketName.match(config.bucket).hasMatch() || config.bucket == u"." || config.bucket == u".."
        || !key.isValidUtf16() || !validEntityTag(ifMatch)) {
        return std::nullopt;
    }

    auto endpoint = config.endpoint;
    if (endpoint.isEmpty()) {
        if (config.provider == Provider::Aws) {
            const auto domain = region.startsWith(u"cn-") ? u"amazonaws.com.cn"_s : u"amazonaws.com"_s;
            endpoint = QUrl(u"https://s3."_s + region + u'.' + domain);
        } else if (config.provider == Provider::CloudflareR2 && accountId.match(config.r2AccountId).hasMatch()) {
            endpoint = QUrl(u"https://"_s + config.r2AccountId + u".r2.cloudflarestorage.com"_s);
        }
    }

    const bool https = endpoint.scheme() == u"https";
    const bool permittedHttp = endpoint.scheme() == u"http" && config.provider == Provider::Custom && config.allowInsecureHttp;
    if (!endpoint.isValid() || endpoint.host().isEmpty() || endpoint.authority(QUrl::FullyEncoded).contains(u'@') || endpoint.hasQuery()
        || endpoint.hasFragment() || (!https && !permittedHttp) || endpoint.port() == 0) {
        return std::nullopt;
    }

    const bool virtualHost = config.addressing == Addressing::VirtualHost
        || (config.addressing == Addressing::ProviderDefault && config.provider == Provider::Aws);
    if (virtualHost) {
        if (!isDnsBucket(config.bucket) || !QHostAddress(endpoint.host()).isNull()) {
            return std::nullopt;
        }
        endpoint.setHost(config.bucket + u'.' + endpoint.host());
    }
    if (endpoint.port() == (https ? 443 : 80)) {
        endpoint.setPort(-1);
    }

    auto path = canonicalBasePath(endpoint);
    if (!path.endsWith('/')) {
        path += '/';
    }
    if (!virtualHost) {
        path += encode(config.bucket.toUtf8());
        if (!key.isEmpty()) {
            path += '/';
        }
    }
    path += encode(key.toUtf8(), true);

    const auto encodedQuery = canonicalQuery(query);
    const auto host = endpoint.authority(QUrl::FullyEncoded).toLatin1();
    endpoint.setPath(QString::fromLatin1(path), QUrl::StrictMode);
    if (!encodedQuery.isEmpty()) {
        endpoint.setQuery(QString::fromLatin1(encodedQuery), QUrl::StrictMode);
    }
    if (!endpoint.isValid() || endpoint.path(QUrl::FullyEncoded).toLatin1() != path || endpoint.query(QUrl::FullyEncoded).toLatin1() != encodedQuery) {
        return std::nullopt;
    }

    Headers headers{{"host", host}};
    if (!ifMatch.isEmpty()) {
        headers.insert("if-match", ifMatch);
    }
    const auto authorization = sign(method, path, encodedQuery, region.toLatin1(), config.credentials, now, headers);

    QNetworkRequest request(endpoint);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    // Explicit Accept-Encoding prevents Qt from transparently decoding stored bytes.
    request.setRawHeader("Accept-Encoding", "identity");
    request.setRawHeader("Authorization", authorization);
    for (auto it = headers.cbegin(); it != headers.cend(); ++it) {
        request.setRawHeader(it.key(), it.value());
    }
    if (https) {
        auto ssl = QSslConfiguration::defaultConfiguration();
        ssl.setPeerVerifyMode(QSslSocket::VerifyPeer);
        request.setSslConfiguration(ssl);
    }
    return request;
}
}
