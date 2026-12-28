/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "localsockettransport.h"

#include <QJsonDocument>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTimer>

namespace Mcp {

namespace {
// Same cap as the stdio transport: far above any legitimate MCP request
// for an editor, low enough that a broken client cannot exhaust memory
// with one endless line.
const int kMaxLineSize = 16 * 1024 * 1024;
// A client that has not authenticated within this window is dropped, so
// half-open connections cannot pile up on the GUI's socket.
const int kAuthTimeoutMs = 5000;
// Bridges are per-agent; a handful is plenty. Excess connections are
// closed immediately instead of queued unauthenticated.
const int kMaxClients = 16;

// Constant-time token comparison: the socket is same-user only, but the
// token is still a credential and timing oracles are free to avoid.
bool tokenMatches(const QString &presented, const QString &expected)
{
    const QByteArray a = presented.toUtf8();
    const QByteArray b = expected.toUtf8();
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (int i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a.at(i) ^ b.at(i));
    }
    return diff == 0;
}
} // namespace

LocalSocketTransport::LocalSocketTransport(QObject *parent)
    : QObject(parent)
    , m_server(new QLocalServer(this))
{
    connect(m_server, &QLocalServer::newConnection, this, &LocalSocketTransport::onNewConnection);
}

LocalSocketTransport::~LocalSocketTransport()
{
    close();
}

int LocalSocketTransport::maxLineSize()
{
    return kMaxLineSize;
}

bool LocalSocketTransport::listen(const QString &socketName, const QString &token, QString *error)
{
    auto fail = [error](const QString &message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };
    if (m_server->isListening()) {
        return fail(QStringLiteral("MCP local socket is already listening on \"%1\"; close it before listening again.").arg(m_socketName));
    }
    if (socketName.isEmpty()) {
        return fail(QStringLiteral("MCP local socket name is empty."));
    }
    if (token.isEmpty()) {
        return fail(QStringLiteral("Refusing to listen without an auth token."));
    }
    // Same OS user only; must be set before listen(). On Unix this also
    // restricts the socket file permissions.
    m_server->setSocketOptions(QLocalServer::UserAccessOption);
    // Clear a stale socket left by a crashed instance of the same user.
    QLocalServer::removeServer(socketName);
    if (!m_server->listen(socketName)) {
        return fail(QStringLiteral("Could not listen on MCP local socket \"%1\": %2").arg(socketName, m_server->errorString()));
    }
    m_socketName = socketName;
    m_token = token;
    return true;
}

void LocalSocketTransport::close()
{
    disconnectAll();
    if (m_server->isListening()) {
        m_server->close();
    }
    if (!m_socketName.isEmpty()) {
        QLocalServer::removeServer(m_socketName);
        m_socketName.clear();
    }
    m_token.clear();
}

bool LocalSocketTransport::isListening() const
{
    return m_server->isListening();
}

int LocalSocketTransport::clientCount() const
{
    int count = 0;
    for (const Client &client : m_clients) {
        if (client.authenticated) {
            ++count;
        }
    }
    return count;
}

void LocalSocketTransport::disconnectAll()
{
    // Copy the ids: dropClient() mutates m_clients and emits signals
    // whose handlers may call back into this transport.
    const QList<quint64> ids = m_clients.keys();
    for (quint64 id : ids) {
        dropClient(id);
    }
}

void LocalSocketTransport::sendMessage(quint64 clientId, const QJsonObject &message)
{
    auto it = m_clients.find(clientId);
    if (it == m_clients.end() || !it->authenticated) {
        return;
    }
    QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact);
    line.append('\n');
    writeLine(*it, line);
}

void LocalSocketTransport::broadcast(const QJsonObject &message)
{
    QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact);
    line.append('\n');
    for (Client &client : m_clients) {
        if (client.authenticated) {
            writeLine(client, line);
        }
    }
}

void LocalSocketTransport::onNewConnection()
{
    while (QLocalSocket *socket = m_server->nextPendingConnection()) {
        if (m_clients.size() >= kMaxClients) {
            socket->abort();
            socket->deleteLater();
            continue;
        }
        const quint64 id = m_nextClientId++;
        Client client;
        client.socket = socket;
        client.authTimer = new QTimer(this);
        client.authTimer->setSingleShot(true);
        client.authTimer->setInterval(kAuthTimeoutMs);
        m_clients.insert(id, client);
        connect(socket, &QLocalSocket::readyRead, this, [this, id]() { onClientReadable(id); });
        connect(socket, &QLocalSocket::disconnected, this, [this, id]() { onClientDisconnected(id); });
        connect(socket, &QLocalSocket::errorOccurred, this, [this, id](QLocalSocket::LocalSocketError) { dropClient(id); });
        connect(client.authTimer, &QTimer::timeout, this, [this, id]() {
            auto it = m_clients.find(id);
            if (it != m_clients.end() && !it->authenticated) {
                dropClient(id); // no auth line within the window
            }
        });
        client.authTimer->start();
    }
}

void LocalSocketTransport::onClientReadable(quint64 clientId)
{
    auto it = m_clients.find(clientId);
    if (it == m_clients.end()) {
        return;
    }
    it->buffer.append(it->socket->readAll());
    processBuffer(clientId, *it);
}

void LocalSocketTransport::onClientDisconnected(quint64 clientId)
{
    dropClient(clientId);
}

void LocalSocketTransport::processBuffer(quint64 clientId, Client &client)
{
    for (;;) {
        const int newline = client.buffer.indexOf('\n');
        if (newline < 0) {
            if (client.buffer.size() > kMaxLineSize) {
                if (client.authenticated) {
                    sendError(clientId, -32700, QStringLiteral("Parse error"),
                              QStringLiteral("line exceeds maximum size of %1 bytes").arg(kMaxLineSize));
                    client.buffer.clear();
                    client.discardingOversizedLine = true;
                } else {
                    dropClient(clientId); // oversized auth line: just close
                }
            }
            return;
        }
        const QByteArray line = client.buffer.left(newline);
        client.buffer.remove(0, newline + 1);
        if (client.discardingOversizedLine) {
            client.discardingOversizedLine = false;
            continue;
        }
        if (line.size() > kMaxLineSize) {
            if (client.authenticated) {
                sendError(clientId, -32700, QStringLiteral("Parse error"),
                          QStringLiteral("line exceeds maximum size of %1 bytes").arg(kMaxLineSize));
                continue;
            }
            dropClient(clientId);
            return;
        }
        processLine(clientId, client, line);
        // processLine may have dropped this client (bad auth) or a signal
        // handler may have disconnected it; re-check before continuing.
        if (!m_clients.contains(clientId)) {
            return;
        }
    }
}

void LocalSocketTransport::processLine(quint64 clientId, Client &client, const QByteArray &rawLine)
{
    QByteArray line = rawLine;
    if (line.endsWith('\r')) { // tolerate CRLF clients
        line.chop(1);
    }
    if (line.trimmed().isEmpty()) {
        return; // blank lines carry no message (also before auth)
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(line, &parseError);

    if (!client.authenticated) {
        // First real line must be the auth handshake; anything else
        // (bad JSON, non-object, wrong/missing token) closes silently.
        const bool ok = parseError.error == QJsonParseError::NoError && document.isObject() &&
                        tokenMatches(document.object().value(QStringLiteral("mcplive_auth")).toString(), m_token);
        if (!ok) {
            dropClient(clientId);
            return;
        }
        client.authenticated = true;
        client.authTimer->stop();
        writeLine(client, QByteArrayLiteral("{\"mcplive_auth\":\"ok\"}\n"));
        Q_EMIT clientConnected(clientId);
        return;
    }

    if (parseError.error != QJsonParseError::NoError) {
        sendError(clientId, -32700, QStringLiteral("Parse error"), parseError.errorString());
        return;
    }
    if (!document.isObject()) {
        sendError(clientId, -32600, QStringLiteral("Invalid Request"), QStringLiteral("message must be a JSON object"));
        return;
    }
    Q_EMIT messageReceived(clientId, document.object());
}

void LocalSocketTransport::sendError(quint64 clientId, int code, const QString &message, const QString &detail)
{
    QJsonObject error;
    error.insert(QStringLiteral("code"), code);
    error.insert(QStringLiteral("message"), message);
    if (!detail.isEmpty()) {
        error.insert(QStringLiteral("data"), detail);
    }
    QJsonObject response;
    response.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    response.insert(QStringLiteral("id"), QJsonValue::Null);
    response.insert(QStringLiteral("error"), error);
    sendMessage(clientId, response);
}

void LocalSocketTransport::writeLine(Client &client, const QByteArray &line)
{
    if (client.socket->state() == QLocalSocket::ConnectedState) {
        client.socket->write(line);
        client.socket->flush();
    }
}

void LocalSocketTransport::dropClient(quint64 clientId)
{
    auto it = m_clients.find(clientId);
    if (it == m_clients.end()) {
        return;
    }
    const bool wasConnected = it->authenticated;
    QLocalSocket *socket = it->socket;
    QTimer *authTimer = it->authTimer;
    m_clients.erase(it);
    authTimer->stop();
    authTimer->deleteLater();
    // Detach before closing so disconnected/errorOccurred cannot re-enter.
    socket->disconnect(this);
    socket->abort();
    socket->deleteLater();
    if (wasConnected) {
        Q_EMIT clientDisconnected(clientId);
    }
}

} // namespace Mcp
