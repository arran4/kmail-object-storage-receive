// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QNetworkReply>

class QTcpSocket;

namespace ObjectStorageMail
{
// QNetworkAccessManager normalizes dot segments in both HTTP/1 and HTTP/2.
// This HTTP/1.1 transport uses the exact signed target when Qt would rewrite it.
class S3ExactPathReply final : public QNetworkReply
{
public:
    S3ExactPathReply(const QNetworkRequest &request, QNetworkAccessManager::Operation method, QObject *parent);

    void abort() override;
    qint64 bytesAvailable() const override;

protected:
    qint64 readData(char *data, qint64 maxSize) override;

private:
    enum class Stage { Status, Headers, FixedBody, CloseBody, ChunkSize, ChunkBody, ChunkEnd, Trailers, Complete };

    void start();
    void sendRequest();
    void pump();
    bool readLine(const QByteArray &line);
    bool readHeaders();
    void finishReply(NetworkError error = NoError);

    QTcpSocket *const m_socket;
    Stage m_stage = Stage::Status;
    QByteArray m_payload;
    qint64 m_remaining = 0;
    qsizetype m_headerBytes = 0;
    int m_status = 0;
    int m_interimResponses = 0;
    bool m_eof = false;
    bool m_hasLength = false;
    bool m_chunked = false;
    bool m_pumpScheduled = false;
};
}
