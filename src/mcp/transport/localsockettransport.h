/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>

class QLocalServer;
class QLocalSocket;
class QTimer;

namespace Mcp {

/**
 * @brief MCP transport over a local socket (QLocalServer) for the live GUI.
 *
 * The GUI instance listens on a per-user local socket
 * (QLocalServer::UserAccessOption: only the same OS user may connect) and
 * `kdenlive --mcp-bridge` proxies a client's stdio to it. Framing is the
 * same NDJSON as the stdio transport: one compact JSON object per line,
 * 16 MiB maximum line size, malformed JSON answered with -32700 and a
 * non-object with -32600 (id null), blank lines ignored, CRLF tolerated.
 *
 * Authentication: the first line a client sends must be
 * `{"mcplive_auth":"<token>"}` with the token from the discovery file.
 * The server replies `{"mcplive_auth":"ok"}` and only then treats the
 * client as connected (clientConnected/clientCount count authenticated
 * clients only); a wrong token, a malformed first line, or no auth line
 * within 5 seconds closes the connection without a reply. The token is
 * never logged.
 *
 * Threading: everything runs on the thread that owns this object (the GUI
 * main thread); tool execution stays serialized there as in headless mode.
 */
class LocalSocketTransport : public QObject
{
    Q_OBJECT
public:
    explicit LocalSocketTransport(QObject *parent = nullptr);
    ~LocalSocketTransport() override;

    /**
     * @brief Start listening on @p socketName requiring @p token.
     *
     * Removes any stale socket file of the same name first. Refuses an
     * empty token (the GUI server must never run unauthenticated) and
     * refuses to listen twice; call close() first to re-listen. On
     * failure returns false and, when @p error is given, fills it with a
     * human-readable reason (never containing the token).
     */
    bool listen(const QString &socketName, const QString &token, QString *error = nullptr);

    /** @brief Stop listening and disconnect every client. Idempotent. */
    void close();

    bool isListening() const;

    /** @brief Number of authenticated clients. */
    int clientCount() const;

    /** @brief Disconnect every client (authenticated or still handshaking);
     * the server keeps listening. */
    void disconnectAll();

    /** @brief Send one message to one authenticated client; unknown or
     * unauthenticated ids are ignored. Also serves server->client requests
     * (elicitation): correlation by JSON-RPC id is the Server's job. */
    void sendMessage(quint64 clientId, const QJsonObject &message);

    /** @brief Send one message to every authenticated client
     * (notifications: resources/updated, list_changed, ...). */
    void broadcast(const QJsonObject &message);

    /** @brief Maximum accepted input line size in bytes (without '\n'). */
    static int maxLineSize();

Q_SIGNALS:
    void messageReceived(quint64 clientId, const QJsonObject &message);
    void clientConnected(quint64 clientId);    // after successful auth
    void clientDisconnected(quint64 clientId); // only for connected clients

private:
    struct Client {
        QLocalSocket *socket = nullptr;
        QTimer *authTimer = nullptr;
        QByteArray buffer;
        qsizetype scanOffset = 0; // prefix of buffer known to hold no '\n'
        bool authenticated = false;
        bool discardingOversizedLine = false;
    };

    void onNewConnection();
    void onClientReadable(quint64 clientId);
    void onClientDisconnected(quint64 clientId);
    void processBuffer(quint64 clientId, Client &client);
    void processLine(quint64 clientId, Client &client, const QByteArray &line);
    void sendError(quint64 clientId, int code, const QString &message, const QString &detail);
    void writeLine(Client &client, const QByteArray &line, bool flush = true);
    void dropClient(quint64 clientId); // close + cleanup, emits if connected

    QLocalServer *m_server = nullptr;
    QString m_socketName;
    QString m_token;
    QHash<quint64, Client> m_clients;
    quint64 m_nextClientId = 1;
};

} // namespace Mcp
