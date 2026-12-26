/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>

class QTcpServer;
class QTcpSocket;
class QTimer;

namespace Mcp {

/**
 * @brief Minimal Streamable HTTP transport for the MCP server (Phase 0 skeleton).
 *
 * Deliberately hand-rolled on top of QTcpServer instead of the Qt HttpServer
 * module; see dev-docs/mcp/spike-http-transport.md for the comparison and the
 * reasoning. Not wired into main() yet.
 *
 * Behaviour (one request per connection, `Connection: close` always):
 * - binds only to 127.0.0.1, never to a routable interface;
 * - accepts a single POST with a JSON body at `/mcp` (or `/`) and answers
 *   with a single `application/json` response. Server-Sent Events streaming
 *   is NOT implemented in this phase: a request is answered with one JSON
 *   object, or with `202 Accepted` and no body when the integrator answers
 *   with an empty QJsonObject (the convention for JSON-RPC notifications);
 * - GET and DELETE are answered `405 Method Not Allowed` (modern era has no
 *   standalone SSE stream and no session termination request);
 * - `Host` and `Origin` are validated (DNS-rebinding protection), answering
 *   `403 Forbidden` for anything that is not a loopback name;
 * - a bearer token is mandatory: requests without
 *   `Authorization: Bearer <token>` get `401 Unauthorized`;
 * - header block, body size, connection count and the time to deliver a
 *   complete request / to produce a response are all bounded.
 *
 * Threading: like the rest of src/mcp/, this object is expected to live on
 * the main (GUI) thread. messageReceived() is emitted from the event loop;
 * the integrator must call sendResponse() exactly once per requestId, from
 * the same thread.
 */
class HttpTransport : public QObject
{
    Q_OBJECT
public:
    explicit HttpTransport(QObject *parent = nullptr);
    ~HttpTransport() override;

    /**
     * @brief Start listening on 127.0.0.1:@p port.
     *
     * @p port may be 0 to let the OS pick an ephemeral port (read it back
     * with serverPort()). @p bearerToken must not be empty; an empty token
     * is refused so the endpoint can never come up unauthenticated by
     * accident. Returns false if already listening or if the bind fails.
     */
    bool listen(quint16 port, const QString &bearerToken);

    /// Stop listening and drop every pending connection.
    void close();

    /// Actual bound port, or 0 when not listening.
    quint16 serverPort() const;

Q_SIGNALS:
    /**
     * @brief A complete, authenticated JSON-RPC message arrived.
     *
     * The integrator must answer with sendResponse() using the same
     * @p requestId. Answering with an empty QJsonObject produces
     * `202 Accepted` with no body (JSON-RPC notification convention).
     */
    void messageReceived(const QJsonObject &message, quint64 requestId);

public Q_SLOTS:
    /// Answer the request identified by @p requestId. Unknown ids are ignored.
    void sendResponse(quint64 requestId, const QJsonObject &message);

private:
    struct Connection {
        QByteArray buffer;
        QTimer *timer = nullptr;
        quint64 requestId = 0;
        bool headersParsed = false;
        bool awaitingResponse = false;
        bool sentContinue = false;
        qint64 contentLength = -1;
        int headerBytes = 0;
        QByteArray method;
        QByteArray target;
        QHash<QByteArray, QByteArray> headers;
    };

    void onNewConnection();
    void onReadyRead(QTcpSocket *socket);
    void onDisconnected(QTcpSocket *socket);
    void onTimeout(QTcpSocket *socket);
    // Returns true when the connection is finished (answered or dropped).
    bool processBuffer(QTcpSocket *socket, Connection &connection);
    bool validateHeaders(QTcpSocket *socket, Connection &connection);
    void sendError(QTcpSocket *socket, int status, const QByteArray &reason, const QByteArray &detail,
                   const QByteArray &extraHeaders = QByteArray());
    void sendJsonRpcError(QTcpSocket *socket, int status, int code, const QByteArray &message);
    void writeResponse(QTcpSocket *socket, int status, const QByteArray &reason, const QByteArray &body,
                       const QByteArray &extraHeaders = QByteArray());
    void dropConnection(QTcpSocket *socket);

    QTcpServer *m_server = nullptr;
    QByteArray m_bearerToken;
    QHash<QTcpSocket *, Connection> m_connections;
    QHash<quint64, QPointer<QTcpSocket>> m_pending;
    quint64 m_nextRequestId = 1;
};

} // namespace Mcp
