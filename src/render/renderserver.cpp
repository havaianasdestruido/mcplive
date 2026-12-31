/*
    SPDX-FileCopyrightText: 2021 Vincent Pinon <vpinon@kde.org>
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "renderserver.h"
#include "core.h"
#include "mainwindow.h"
#include <KLocalizedString>
#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>

namespace
{
// The renderer connects right after launch; an abort clicked in that
// window is delivered on registration. Older requests are dropped so
// they cannot abort a future job that happens to write the same file.
constexpr qint64 PendingAbortWindowMs = 30000;
} // namespace

RenderServer::RenderServer(QObject *parent)
    : QObject(parent)
{
    qWarning() << "Starting render server";
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    QString servername = QStringLiteral("org.kde.kdenlive-%1").arg(QCoreApplication::applicationPid());
    if (m_server.listen(servername)) {
        connect(&m_server, &QLocalServer::newConnection, this, &RenderServer::jobConnected);
    } else {
        pCore->displayMessage(i18n("Can't open communication with render job %1", servername), ErrorMessage);
        qWarning() << "Render server failed to listen on " << servername;
    }
    connect(pCore->window(), &MainWindow::abortRenderJob, this, &RenderServer::abortJob, Qt::QueuedConnection);
    connect(pCore->window(), &MainWindow::abortAllRenderJobs, this, &RenderServer::abortAllJobs, Qt::DirectConnection);
    connect(this, &RenderServer::setRenderingProgress, pCore->window(), &MainWindow::setRenderingProgress);
    connect(this, &RenderServer::setRenderingFinished, pCore->window(), &MainWindow::setRenderingFinished);
}

RenderServer::~RenderServer() {}

void RenderServer::jobConnected()
{
    QLocalSocket *socket = m_server.nextPendingConnection();
    connect(socket, &QLocalSocket::readyRead, this, &RenderServer::jobSent);
    connect(socket, &QLocalSocket::disconnected, this, [this, socket]() {
        // Handle what the job sent before it exited
        readMessages(socket);
        m_buffers.remove(socket);
        for (auto it = m_jobSocket.begin(); it != m_jobSocket.end();) {
            if (it.value() == socket) {
                it = m_jobSocket.erase(it);
            } else {
                ++it;
            }
        }
        socket->deleteLater();
    });
}

QList<QByteArray> RenderServer::takeMessages(QByteArray &buffer)
{
    // The jobs send indented JSON objects (QJsonDocument::toJson()), so a message ends with a line containing only "}"
    QList<QByteArray> messages;
    const QByteArray end("\n}\n");
    // Scan with an offset and drop the consumed prefix once, instead of
    // memmoving the remaining buffer for every message in a burst
    int offset = 0;
    int ix = buffer.indexOf(end, offset);
    while (ix >= 0) {
        messages << buffer.mid(offset, ix + end.size() - offset);
        offset = ix + end.size();
        ix = buffer.indexOf(end, offset);
    }
    if (offset > 0) {
        buffer.remove(0, offset);
    }
    return messages;
}

void RenderServer::jobSent()
{
    readMessages(qobject_cast<QLocalSocket *>(sender()));
}

void RenderServer::readMessages(QLocalSocket *socket)
{
    if (!socket || socket->bytesAvailable() <= 0) {
        return;
    }
    // A message can be split over several readyRead() signals, e.g. the job's log sent when it is finished
    QByteArray &buffer = m_buffers[socket];
    buffer.append(socket->readAll());
    const QList<QByteArray> messages = takeMessages(buffer);
    // After a GUI stall the socket can deliver a backlog of progress ticks
    // at once; only the newest one per job is worth a UI repaint. Hold a
    // progress message back until a non-progress message (or the end of
    // the batch) proves it is the latest.
    QJsonObject pendingProgress;
    bool hasPendingProgress = false;
    auto flushProgress = [&]() {
        if (hasPendingProgress) {
            handleJson(pendingProgress, socket);
            hasPendingProgress = false;
        }
    };
    for (const QByteArray &message : messages) {
        QJsonParseError error;
        const QJsonObject json = QJsonDocument::fromJson(message, &error).object();
        if (error.error != QJsonParseError::NoError) {
            pCore->displayMessage(i18n("Communication error with render job"), ErrorMessage);
            qWarning() << "RenderServer received error: " << error.errorString() << message;
            continue;
        }
        if (json.contains(QLatin1String("setRenderingProgress")) && !json.contains(QLatin1String("setRenderingFinished"))) {
            // Register the socket immediately (abort must work even if the
            // progress itself is coalesced away), defer only the emission
            if (json.contains(QLatin1String("url"))) {
                registerJobSocket(json.value(QLatin1String("url")).toString(), socket);
            }
            pendingProgress = json;
            hasPendingProgress = true;
            continue;
        }
        flushProgress();
        handleJson(json, socket);
    }
    flushProgress();
    // A job that never sends the "\n}\n" terminator (crashed mid-message,
    // or a hostile local client) would grow the residual buffer without
    // bound. Cap only the unterminated remainder, after processing any
    // complete messages, so a legitimate burst larger than the cap is
    // not dropped.
    if (buffer.size() > 16 * 1024 * 1024) {
        qWarning() << "RenderServer: dropping oversized unterminated message from render job";
        buffer.clear();
        socket->disconnectFromServer();
    }
}

void RenderServer::registerJobSocket(const QString &url, QLocalSocket *socket)
{
    if (url.isEmpty() || !socket) {
        return;
    }
    m_jobSocket[url] = socket;
    const qint64 requestedMs = m_pendingAborts.take(url);
    if (requestedMs > 0 && QDateTime::currentMSecsSinceEpoch() - requestedMs <= PendingAbortWindowMs) {
        socket->write("abort");
        socket->flush();
    }
}

void RenderServer::handleJson(const QJsonObject &json, QLocalSocket *socket)
{
    if (json.contains("url")) {
        registerJobSocket(json.value("url").toString(), socket);
    }
    if (json.contains("setRenderingProgress")) {
        const QJsonObject obj = json.value("setRenderingProgress").toObject();
        const auto url = obj.value("url").toString();
        const auto progress = obj.value("progress").toInt();
        const auto frame = obj.value("frame").toInt();
        const auto totalFrames = obj.value("totalFrames").toInt();
        Q_EMIT setRenderingProgress(url, progress, frame, totalFrames);
    }
    if (json.contains("setRenderingFinished")) {
        const QJsonObject obj = json.value("setRenderingFinished").toObject();
        const auto url = obj.value("url").toString();
        const auto status = obj.value("status").toInt();
        const auto error = obj.value("error").toString();
        Q_EMIT setRenderingFinished(url, status, error);
        m_jobSocket.remove(url);
        m_pendingAborts.remove(url);
    }
}

void RenderServer::abortJob(const QString &job)
{
    if (m_jobSocket.contains(job)) {
        m_jobSocket[job]->write("abort");
        m_jobSocket[job]->flush();
    } else {
        // The renderer may not have connected/registered yet (abort
        // clicked right after start). Remember the request and deliver
        // it on registration instead of dropping the cancellation and
        // letting the render run to completion.
        m_pendingAborts.insert(job, QDateTime::currentMSecsSinceEpoch());
        qWarning() << "Render job" << job << "not registered yet; abort will be sent when it connects";
    }
}

void RenderServer::abortAllJobs()
{
    for (auto i = m_jobSocket.cbegin(), end = m_jobSocket.cend(); i != end; ++i) {
        i.value()->write("abort");
        i.value()->flush();
    }
}
