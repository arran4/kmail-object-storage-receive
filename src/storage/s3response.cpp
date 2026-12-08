// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "s3response_p.h"

#include <QNetworkReply>
#include <QStringDecoder>
#include <QXmlStreamReader>

using namespace Qt::StringLiterals;
using ObjectStorageMail::S3Error;

namespace ObjectStorageMail::S3Response
{
namespace
{
bool beginDocument(QXmlStreamReader &xml, QStringView root)
{
    while (!xml.atEnd()) {
        switch (xml.readNext()) {
        case QXmlStreamReader::DTD:
            return false;
        case QXmlStreamReader::StartElement:
            return xml.name() == root;
        default:
            break;
        }
    }
    return false;
}

bool endDocument(QXmlStreamReader &xml)
{
    while (!xml.atEnd()) {
        xml.readNext();
    }
    return !xml.hasError();
}

S3ObjectInfo readObject(QXmlStreamReader &xml)
{
    S3ObjectInfo object;
    while (xml.readNextStartElement()) {
        const auto name = xml.name();
        if (name == u"Key") {
            if (!object.key.isNull()) {
                xml.raiseError(u"Duplicate S3 object key element"_s);
                break;
            }
            object.key = xml.readElementText();
        } else if (name == u"ETag") {
            object.eTag = xml.readElementText().toUtf8();
        } else if (name == u"LastModified") {
            object.lastModified = QDateTime::fromString(xml.readElementText(), Qt::ISODateWithMs);
        } else if (name == u"Size") {
            bool ok = false;
            object.size = xml.readElementText().toLongLong(&ok);
            if (!ok || object.size < 0) {
                xml.raiseError(u"Invalid S3 object size"_s);
            }
        } else {
            xml.skipCurrentElement();
        }
    }
    if (object.key.isEmpty() && !xml.hasError()) {
        xml.raiseError(u"Missing S3 object key"_s);
    }
    return object;
}

bool isHex(char ch)
{
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f');
}

std::optional<QString> decodeKey(const QString &encoded)
{
    const auto bytes = encoded.toUtf8();
    for (qsizetype i = bytes.indexOf('%'); i != -1; i = bytes.indexOf('%', i + 3)) {
        if (i + 2 >= bytes.size() || !isHex(bytes[i + 1]) || !isHex(bytes[i + 2])) {
            return std::nullopt;
        }
    }
    QStringDecoder utf8(QStringDecoder::Utf8, QStringDecoder::Flag::ConvertInitialBom | QStringDecoder::Flag::Stateless);
    QString key = utf8(QByteArray::fromPercentEncoding(bytes));
    if (utf8.hasError()) {
        return std::nullopt;
    }
    return key;
}

bool readErrorXml(const QByteArray &body, S3Error &error)
{
    QXmlStreamReader xml(body);
    if (!beginDocument(xml, u"Error")) {
        return false;
    }

    while (xml.readNextStartElement()) {
        if (xml.name() == u"Code") {
            error.code = xml.readElementText();
        } else if (xml.name() == u"Message") {
            error.message = xml.readElementText();
        } else if (xml.name() == u"RequestId") {
            error.requestId = xml.readElementText();
        } else if (xml.name() == u"Region") {
            error.bucketRegion = xml.readElementText();
        } else {
            xml.skipCurrentElement();
        }
    }
    return endDocument(xml) && !error.code.isEmpty();
}

QString cleaned(QString value, const S3Credentials &credentials, const QByteArray &authorization)
{
    const auto signature = authorization.mid(authorization.lastIndexOf('=') + 1);
    for (const auto &sensitive : {authorization, signature, credentials.accessKeyId, credentials.secretAccessKey}) {
        if (!sensitive.isEmpty()) {
            value.replace(QString::fromUtf8(sensitive), u"[redacted]"_s, Qt::CaseInsensitive);
        }
    }
    return value.simplified().left(1024);
}
}

std::optional<ListPage> parseListPage(const QByteArray &body)
{
    QXmlStreamReader xml(body);
    if (!beginDocument(xml, u"ListBucketResult")) {
        return std::nullopt;
    }

    ListPage page;
    QString encoding;
    QString truncated;
    while (xml.readNextStartElement()) {
        if (xml.name() == u"Contents") {
            page.objects.append(readObject(xml));
        } else if (xml.name() == u"EncodingType") {
            if (!encoding.isNull()) {
                return std::nullopt;
            }
            encoding = xml.readElementText();
        } else if (xml.name() == u"IsTruncated") {
            if (!truncated.isNull()) {
                return std::nullopt;
            }
            truncated = xml.readElementText().trimmed();
        } else if (xml.name() == u"NextContinuationToken") {
            if (!page.nextToken.isNull()) {
                return std::nullopt;
            }
            page.nextToken = xml.readElementText();
        } else {
            xml.skipCurrentElement();
        }
    }
    if (!endDocument(xml) || (truncated != u"true" && truncated != u"false") || (!encoding.isEmpty() && encoding != u"url")) {
        return std::nullopt;
    }

    page.truncated = truncated == u"true";
    if (!page.truncated && !page.nextToken.isEmpty()) {
        return std::nullopt;
    }
    if (encoding == u"url") {
        for (auto &object : page.objects) {
            auto key = decodeKey(object.key);
            if (!key.has_value()) {
                return std::nullopt;
            }
            object.key = std::move(*key);
        }
    }
    return page;
}

QDateTime httpDate(const QByteArray &value)
{
    auto date = QString::fromLatin1(value);
    // Qt's RFC 2822 parser expects the numeric spelling of the UTC offset.
    if (date.endsWith(u" GMT")) {
        date.replace(date.size() - 3, 3, u"+0000"_s);
    }
    return QDateTime::fromString(date, Qt::RFC2822Date);
}

S3ObjectInfo objectInfo(const QNetworkReply &reply, const QString &key)
{
    S3ObjectInfo object;
    object.key = key;
    object.eTag = reply.rawHeader("ETag");
    object.lastModified = httpDate(reply.rawHeader("Last-Modified"));
    const auto length = reply.rawHeader("Content-Length");
    bool ok = false;
    const auto size = length.toLongLong(&ok);
    if (ok && size >= 0) {
        object.size = size;
    }
    object.versionId = QString::fromUtf8(reply.rawHeader("x-amz-version-id"));
    object.contentType = reply.rawHeader("Content-Type");
    object.contentEncoding = reply.rawHeader("Content-Encoding");
    for (const auto &[name, value] : reply.rawHeaderPairs()) {
        const auto lower = name.toLower();
        if (lower.startsWith("x-amz-meta-")) {
            object.userMetadata.insert(lower.mid(11), value);
        }
    }
    return object;
}

S3Error error(const QNetworkReply &reply, const QByteArray &body, const S3Credentials &credentials)
{
    const auto status = reply.attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    S3Error error;
    if (!readErrorXml(body, error)) {
        error = {};
    }
    error.httpStatus = status;
    if (status == 412) {
        error.kind = S3Error::Kind::PreconditionFailed;
    } else if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
        error.kind = S3Error::Kind::Redirect;
    } else if (status >= 400 || !error.code.isEmpty()) {
        error.kind = S3Error::Kind::Provider;
    } else {
        error.kind = S3Error::Kind::Protocol;
    }

    if (error.requestId.isEmpty()) {
        error.requestId = QString::fromUtf8(reply.rawHeader("x-amz-request-id"));
    }
    if (error.bucketRegion.isEmpty()) {
        error.bucketRegion = QString::fromUtf8(reply.rawHeader("x-amz-bucket-region"));
    }
    const auto authorization = reply.request().rawHeader("Authorization");
    error.code = cleaned(error.code, credentials, authorization);
    error.message = cleaned(error.message, credentials, authorization);
    error.requestId = cleaned(error.requestId, credentials, authorization);
    error.bucketRegion = cleaned(error.bucketRegion, credentials, authorization);
    return error;
}
}
