// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include "s3client.h"

#include <optional>

class QNetworkReply;

namespace ObjectStorageMail::S3Response
{
struct ListPage {
    QList<S3ObjectInfo> objects;
    QString nextToken;
    bool truncated = false;
};

std::optional<ListPage> parseListPage(const QByteArray &body);
QDateTime httpDate(const QByteArray &value);
S3ObjectInfo objectInfo(const QNetworkReply &reply, const QString &key);
S3Error error(const QNetworkReply &reply, const QByteArray &body, const S3Credentials &credentials);
}
