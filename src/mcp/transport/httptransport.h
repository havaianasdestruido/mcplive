/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QString>

class QTcpServer;
class QTcpSocket;
class QTimer;

namespace Mcp {

/**
 * @brief Minimal Streamable HTTP transport for the MCP server.
 *
 * Deliberately hand-rolled on top of QTcpServer instead of the Qt HttpServer
 * module; see dev-docs/mcp/spike-http-transport.md for the comparison and the
 * reasoning. Not wired into main() yet.
 *
 * Behaviour (one request per connection, `Connection: close` always):
 * - binds only to loopback (127.0.0.1, plus [::1] on the same port when
 *   IPv6 loopback is available), never to a routable interface. Dual
 *   binding matters on Windows/macOS, where `localhost` often resolves
 *   to ::1 first and not every MCP client falls back to IPv4;
 * - accepts a single POST with a JSON body at `/mcp` (or `/`) and answers
 *   with a single `application/json` response. Server-Sent Events streaming
 *   is NOT implemented in this phase: a request is answered with one JSON
 *   object, or with `202 Accepted` and no body when the integrator answers
 *   with an empty QJsonObject (the convention for JSON-RPC notifications);
 * - GET is answered `405 Method Not Allowed` (no standalone SSE stream yet;
 *   SSE responses are a later phase). DELETE terminates a legacy session
 *   (see below);
 * - legacy sessions: a POST whose JSON-RPC method is `initialize` is
 *   assigned a session id (UUID) returned in the `Mcp-Session-Id` response
 *   header. Later POSTs carrying an unknown/terminated `Mcp-Session-Id`
 *   get `404 Not Found` (the client must re-initialize, per spec); a
 *   DELETE with a valid `Mcp-Session-Id` ends that session (`202`).
 *   Requests without the header are accepted (modern era is stateless and
 *   never initializes); the bearer token remains the authentication gate;
 * - `MCP-Protocol-Version`, when present, must name a revision this server
 *   speaks (2025-03-26, 2025-06-18, 2025-11-25, 2026-07-28) and agree
 *   with the version in the body's `_meta`; a valid value is echoed on
 *   the response. Modern-era requests (header or `_meta` naming
 *   2026-07-28, or `server/discover`) are validated here, where the
 *   HTTP status can still be chosen: mirror-header mismatch
 *   (`MCP-Protocol-Version`/`Mcp-Method`/`Mcp-Name` vs body) is
 *   `400` + `-32020`, an unsupported version is `400` + `-32022` with
 *   `{supported, requested}` data, a missing/invalid `_meta` envelope
 *   is `400` + `-32602`, and a method removed in the modern revision
 *   (or any unknown method) is `404` + `-32601`. All such errors echo
 *   the request's JSON-RPC id;
 * - `Host` and `Origin` are validated (DNS-rebinding protection), answering
 *   `403 Forbidden` for anything that is not a loopback name; a port in
 *   `Host`, when present, must be the actual bound port. A validated
 *   loopback `Origin` is reflected in CORS headers and its `OPTIONS`
 *   preflight is answered before authentication (preflights carry no
 *   credentials; the bearer token still gates every actual request), so
 *   browser-based MCP clients on a loopback origin can connect;
 * - a bearer token is mandatory and must be at least 32 characters:
 *   requests without `Authorization: Bearer <token>` get
 *   `401 Unauthorized`;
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
     * with serverPort(); prefer this over a fixed, squattable port).
     * @p bearerToken must be at least 32 characters; a shorter token is
     * refused so the endpoint can never come up weakly authenticated by
     * accident. Returns false if already listening or if the bind fails;
     * listenError() then carries an actionable, token-free reason.
     */
    bool listen(quint16 port, const QString &bearerToken);

    /// Why the last listen() failed, or empty. Never contains the token.
    QString listenError() const;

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

    /**
     * @brief Answer with extra response headers.
     *
     * @p extraHeaders are emitted verbatim after the transport-owned
     * headers. Entries with malformed names/values (CR/LF, controls) or
     * names the transport owns (`Content-Length`, `Content-Type`,
     * `Connection`, `Cache-Control`, `Mcp-Session-Id`,
     * `MCP-Protocol-Version`) are dropped: only the transport announces
     * a session id or echoes a protocol version, since those are what
     * its own validation checks.
     */
    void sendResponse(quint64 requestId, const QJsonObject &message,
                      const QList<QPair<QByteArray, QByteArray>> &extraHeaders);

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
        // Validated loopback Origin, reflected in CORS response headers.
        QByteArray corsOrigin;
        QHash<QByteArray, QByteArray> headers;
    };

    // A dispatched POST waiting for the integrator's sendResponse().
    struct Pending {
        QPointer<QTcpSocket> socket;
        // Session id minted for an `initialize` request, emitted as
        // Mcp-Session-Id on the response unless the response is a
        // JSON-RPC error (then the session is discarded, not announced).
        QByteArray newSessionId;
        // Validated MCP-Protocol-Version request header, echoed back.
        QByteArray protocolVersion;
        // Modern-era request: sendResponse() maps JSON-RPC error codes
        // to the HTTP statuses the modern revision mandates.
        bool modern = false;
        QByteArray corsOrigin;
    };

    void onNewConnection(QTcpServer *server);
    void onReadyRead(QTcpSocket *socket);
    void onDisconnected(QTcpSocket *socket);
    void onTimeout(QTcpSocket *socket);
    // Returns true when the connection is finished (answered or dropped).
    bool processBuffer(QTcpSocket *socket, Connection &connection);
    bool validateHeaders(QTcpSocket *socket, Connection &connection);
    void sendError(QTcpSocket *socket, int status, const QByteArray &reason, const QByteArray &detail,
                   const QByteArray &extraHeaders = QByteArray());
    void sendJsonRpcError(QTcpSocket *socket, int status, int code, const QByteArray &message);
    // JSON-RPC error echoing the request id (and optional error.data),
    // with the HTTP reason phrase derived from @p status.
    void sendJsonRpcError(QTcpSocket *socket, int status, int code, const QString &message,
                          const QJsonValue &id, const QJsonValue &data);
    void writeResponse(QTcpSocket *socket, int status, const QByteArray &reason, const QByteArray &body,
                       const QByteArray &extraHeaders = QByteArray());
    void dropConnection(QTcpSocket *socket);

    QTcpServer *m_server = nullptr;
    QTcpServer *m_server6 = nullptr;
    QString m_listenError;
    QByteArray m_bearerToken;
    QHash<QTcpSocket *, Connection> m_connections;
    QHash<quint64, Pending> m_pending;
    // Live legacy session ids, oldest first (bounded; see .cpp). Cleared
    // by close(); a session also ends via DELETE or eviction.
    QList<QByteArray> m_sessions;
    quint64 m_nextRequestId = 1;
};

} // namespace Mcp
