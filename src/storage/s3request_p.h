// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include "s3client.h"

#include <QNetworkRequest>

#include <optional>

namespace ObjectStorageMail::S3Request
{
using Query = QList<QPair<QByteArray, QByteArray>>;
using Headers = QMap<QByteArray, QByteArray>;

QByteArray encode(const QByteArray &value, bool preserveSlashes = false);
QByteArray canonicalQuery(const Query &query);

// The path must already be S3-encoded. Headers must have lowercase names.
QByteArray sign(const QByteArray &method,
                const QByteArray &path,
                const QByteArray &query,
                const QByteArray &region,
                const S3Credentials &credentials,
                const QDateTime &now,
                Headers &headers);

std::optional<QNetworkRequest> prepare(const S3Config &config,
                                       const QByteArray &method,
                                       const QString &key,
                                       const Query &query,
                                       const QByteArray &ifMatch,
                                       const QDateTime &now);
}
