/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "httptransport.h"

#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonValue>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>

namespace {

// Bounds. A local MCP endpoint has no reason to accept unbounded input: the
// header cap stops slow-loris style header dripping, the body cap is far
// above any legitimate JSON-RPC request (tool arguments, not media bytes),
// and the timeouts bound both a half-sent request and a handler that never
// answers.
const int kMaxHeaderBytes = 16 * 1024;
const qint64 kMaxBodyBytes = 16 * 1024 * 1024;
const int kMaxHeaders = 100;
const int kMaxConnections = 32;
const int kRequestTimeoutMs = 30 * 1000;
const int kResponseTimeoutMs = 300 * 1000;

bool isLoopbackName(const QByteArray &host)
{
    const QByteArray lower = host.toLower();
    return lower == "localhost" || lower == "127.0.0.1" || lower == "::1";
}

// Host must be a loopback name with an optional numeric port. Anything else
// (a DNS name that resolved to 127.0.0.1, userinfo, whitespace) is the
// DNS-rebinding shape this check exists to refuse.
bool isValidHostHeader(const QByteArray &value)
{
    const QByteArray host = value.trimmed();
    if (host.isEmpty() || host.contains(' ') || host.contains('@') || host.contains('/')) {
        return false;
    }
    QByteArray name;
    QByteArray port;
    if (host.startsWith('[')) {
        const int close = host.indexOf(']');
        if (close < 0) {
            return false;
        }
        name = host.mid(1, close - 1);
        const QByteArray rest = host.mid(close + 1);
        if (!rest.isEmpty()) {
            if (!rest.startsWith(':')) {
                return false;
            }
            port = rest.mid(1);
        }
    } else {
        const int colon = host.lastIndexOf(':');
        if (colon >= 0) {
            name = host.left(colon);
            port = host.mid(colon + 1);
        } else {
            name = host;
        }
    }
    if (!port.isEmpty()) {
        bool ok = false;
        const int parsed = port.toInt(&ok);
        if (!ok || parsed < 1 || parsed > 65535) {
            return false;
        }
    }
    return isLoopbackName(name);
}

// Origin is only sent by browsers. Native MCP clients usually omit it, which
// is fine; when present it must be a loopback http(s) origin without
// userinfo. "null" (sandboxed/opaque origin) is refused.
bool isValidOriginHeader(const QByteArray &value)
{
    const QByteArray origin = value.trimmed();
    if (origin.isEmpty() || origin == "null") {
        return false;
    }
    const QUrl url(QString::fromUtf8(origin));
    if (!url.isValid() || !url.userName().isEmpty() || !url.password().isEmpty()) {
        return false;
    }
    const QString scheme = url.scheme().toLower();
    if (scheme != QStringLiteral("http") && scheme != QStringLiteral("https")) {
        return false;
    }
    return isLoopbackName(url.host().toUtf8());
}

// Constant-time comparison so the token cannot be probed byte by byte
// through response timing, even on loopback.
bool constantTimeEquals(const QByteArray &a, const QByteArray &b)
{
    const int length = qMax(a.size(), b.size());
    unsigned char diff = static_cast<unsigned char>(a.size() != b.size());
    for (int i = 0; i < length; ++i) {
        const unsigned char ca = i < a.size() ? static_cast<unsigned char>(a.at(i)) : 0;
        const unsigned char cb = i < b.size() ? static_cast<unsigned char>(b.at(i)) : 0;
        diff = static_cast<unsigned char>(diff | (ca ^ cb));
    }
    return diff == 0;
}

bool acceptsJson(const QByteArray &accept)
{
    if (accept.trimmed().isEmpty()) {
        return true; // No Accept header: anything goes.
    }
    const QList<QByteArray> parts = accept.split(',');
    for (const QByteArray &part : parts) {
        const QByteArray mediaType = part.split(';').first().trimmed().toLower();
        if (mediaType == "application/json" || mediaType == "application/*" || mediaType == "*/*") {
            return true;
        }
    }
    return false;
}

} // namespace

namespace Mcp {

HttpTransport::HttpTransport(QObject *parent)
    : QObject(parent)
    , m_server(new QTcpServer(this))
{
    connect(m_server, &QTcpServer::newConnection, this, &HttpTransport::onNewConnection);
}

HttpTransport::~HttpTransport()
{
    close();
}

bool HttpTransport::listen(quint16 port, const QString &bearerToken)
{
    if (m_server->isListening()) {
        qWarning("Mcp::HttpTransport: already listening on port %d", m_server->serverPort());
        return false;
    }
    if (bearerToken.isEmpty()) {
        qWarning("Mcp::HttpTransport: refusing to listen without a bearer token");
        return false;
    }
    // Loopback only, by construction: there is no parameter to bind wider.
    if (!m_server->listen(QHostAddress::LocalHost, port)) {
        qWarning("Mcp::HttpTransport: listen on 127.0.0.1:%d failed: %s", port, qPrintable(m_server->errorString()));
        return false;
    }
    m_bearerToken = bearerToken.toUtf8();
    return true;
}

void HttpTransport::close()
{
    m_server->close();
    const QList<QTcpSocket *> sockets = m_connections.keys();
    for (QTcpSocket *socket : sockets) {
        dropConnection(socket);
    }
    m_pending.clear();
    m_bearerToken.clear();
}

quint16 HttpTransport::serverPort() const
{
    return m_server->isListening() ? m_server->serverPort() : 0;
}

void HttpTransport::onNewConnection()
{
    while (m_server->hasPendingConnections()) {
        QTcpSocket *socket = m_server->nextPendingConnection();
        if (!socket) {
            continue;
        }
        if (m_connections.size() >= kMaxConnections) {
            sendError(socket, 503, "Service Unavailable", "too many concurrent connections");
            continue;
        }
        Connection &connection = m_connections[socket];
        connection.timer = new QTimer(socket);
        connection.timer->setSingleShot(true);
        connect(connection.timer, &QTimer::timeout, this, [this, socket]() { onTimeout(socket); });
        connection.timer->start(kRequestTimeoutMs);
        connect(socket, &QTcpSocket::readyRead, this, [this, socket]() { onReadyRead(socket); });
        connect(socket, &QTcpSocket::disconnected, this, [this, socket]() { onDisconnected(socket); });
    }
}

void HttpTransport::onReadyRead(QTcpSocket *socket)
{
    QHash<QTcpSocket *, Connection>::iterator it = m_connections.find(socket);
    if (it == m_connections.end() || it.value().awaitingResponse) {
        // One request per connection: anything pipelined after dispatch is
        // discarded, the connection closes with the response.
        socket->readAll();
        return;
    }
    it.value().buffer.append(socket->readAll());
    processBuffer(socket, it.value());
    // processBuffer may have dropped the connection (and the reference
    // above with it): do not touch it here.
}

void HttpTransport::onDisconnected(QTcpSocket *socket)
{
    if (m_connections.contains(socket)) {
        dropConnection(socket);
    }
}

void HttpTransport::onTimeout(QTcpSocket *socket)
{
    QHash<QTcpSocket *, Connection>::iterator it = m_connections.find(socket);
    if (it == m_connections.end()) {
        return;
    }
    if (it.value().awaitingResponse) {
        qWarning("Mcp::HttpTransport: handler did not answer request %llu in time",
                 static_cast<unsigned long long>(it.value().requestId));
        sendError(socket, 504, "Gateway Timeout", "the MCP handler did not produce a response in time");
    } else {
        sendError(socket, 408, "Request Timeout", "request was not delivered completely in time");
    }
}

bool HttpTransport::processBuffer(QTcpSocket *socket, Connection &connection)
{
    if (!connection.headersParsed) {
        const int headerEnd = connection.buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            if (connection.buffer.size() > kMaxHeaderBytes) {
                sendError(socket, 431, "Request Header Fields Too Large", "header block exceeds the size limit");
                return true;
            }
            return false; // Wait for more bytes.
        }
        connection.headerBytes = headerEnd + 4;
        if (connection.headerBytes > kMaxHeaderBytes) {
            sendError(socket, 431, "Request Header Fields Too Large", "header block exceeds the size limit");
            return true;
        }

        const QList<QByteArray> lines = connection.buffer.left(headerEnd).split('\n');
        // Request line: METHOD SP TARGET SP HTTP/x.y
        const QList<QByteArray> requestLine = lines.first().trimmed().split(' ');
        if (requestLine.size() != 3 || !requestLine.at(1).startsWith('/')) {
            sendError(socket, 400, "Bad Request", "malformed request line");
            return true;
        }
        connection.method = requestLine.at(0);
        connection.target = requestLine.at(1);
        const QByteArray version = requestLine.at(2);
        if (version != "HTTP/1.1" && version != "HTTP/1.0") {
            sendError(socket, 505, "HTTP Version Not Supported", "only HTTP/1.0 and HTTP/1.1 are supported");
            return true;
        }

        if (lines.size() - 1 > kMaxHeaders) {
            sendError(socket, 431, "Request Header Fields Too Large", "too many headers");
            return true;
        }
        for (int i = 1; i < lines.size(); ++i) {
            const QByteArray line = lines.at(i).trimmed();
            if (line.isEmpty()) {
                continue;
            }
            const int colon = line.indexOf(':');
            if (colon <= 0 || line.at(0) == ' ' || line.at(0) == '\t') {
                sendError(socket, 400, "Bad Request", "malformed header line");
                return true;
            }
            const QByteArray name = line.left(colon).trimmed().toLower();
            const QByteArray value = line.mid(colon + 1).trimmed();
            if (name.contains(' ') || name.contains('\t')) {
                sendError(socket, 400, "Bad Request", "malformed header name");
                return true;
            }
            // Duplicates of security/framing headers are a smuggling shape:
            // refuse instead of guessing which one wins.
            if (connection.headers.contains(name) && (name == "host" || name == "origin" || name == "authorization"
                                                      || name == "content-length" || name == "content-type"
                                                      || name == "transfer-encoding")) {
                sendError(socket, 400, "Bad Request", "duplicate header: " + name);
                return true;
            }
            connection.headers.insert(name, value);
        }
        connection.headersParsed = true;

        if (!validateHeaders(socket, connection)) {
            return true; // Answered with an error, or dispatched already.
        }
        // Headers are valid and this is a POST: honour Expect: 100-continue
        // so clients that wait for it actually send the body.
        if (connection.headers.value("expect").toLower() == "100-continue"
            && connection.buffer.size() < connection.headerBytes + connection.contentLength) {
            socket->write("HTTP/1.1 100 Continue\r\n\r\n");
            socket->flush();
            connection.sentContinue = true;
        }
    }

    if (connection.buffer.size() < connection.headerBytes + connection.contentLength) {
        if (connection.buffer.size() > kMaxHeaderBytes + kMaxBodyBytes) {
            sendError(socket, 413, "Payload Too Large", "request body exceeds the size limit");
            return true;
        }
        return false; // Wait for the rest of the body.
    }

    const QByteArray body = connection.buffer.mid(connection.headerBytes, static_cast<int>(connection.contentLength));
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        sendJsonRpcError(socket, 400, -32700, "Parse error: " + parseError.errorString().toUtf8());
        return true;
    }
    if (!document.isObject()) {
        // JSON-RPC batches are not part of MCP; a single object only.
        sendJsonRpcError(socket, 400, -32600, "Invalid Request: expected a single JSON-RPC object");
        return true;
    }

    const quint64 requestId = m_nextRequestId++;
    connection.requestId = requestId;
    connection.awaitingResponse = true;
    connection.buffer.clear();
    m_pending.insert(requestId, QPointer<QTcpSocket>(socket));
    connection.timer->start(kResponseTimeoutMs);
    // Last action: the integrator may answer synchronously from the slot,
    // which drops this connection and invalidates the reference.
    Q_EMIT messageReceived(document.object(), requestId);
    return true;
}

// Validates everything that can be decided from the headers. Returns true
// only for a well-formed POST whose body still has to be collected; every
// other outcome has already been answered here.
bool HttpTransport::validateHeaders(QTcpSocket *socket, Connection &connection)
{
    const QHash<QByteArray, QByteArray> &headers = connection.headers;

    if (!isValidHostHeader(headers.value("host"))) {
        qWarning("Mcp::HttpTransport: refused request with non-loopback Host header");
        sendError(socket, 403, "Forbidden", "Host header is not a loopback name");
        return false;
    }
    if (headers.contains("origin") && !isValidOriginHeader(headers.value("origin"))) {
        qWarning("Mcp::HttpTransport: refused request with non-loopback Origin header");
        sendError(socket, 403, "Forbidden", "Origin header is not a loopback origin");
        return false;
    }

    const QByteArray authorization = headers.value("authorization");
    const int space = authorization.indexOf(' ');
    const bool bearer = space > 0 && authorization.left(space).toLower() == "bearer";
    const QByteArray token = bearer ? authorization.mid(space + 1).trimmed() : QByteArray();
    if (!bearer || token.contains(' ') || !constantTimeEquals(token, m_bearerToken)) {
        sendError(socket, 401, "Unauthorized", "a valid bearer token is required",
                  "WWW-Authenticate: Bearer realm=\"mcplive-mcp\"\r\n");
        return false;
    }

    if (connection.method != "POST") {
        // Modern MCP over HTTP is POST-only: no standalone SSE stream (GET)
        // and no session to terminate (DELETE). SSE responses to a POST are
        // a later phase; see dev-docs/mcp/spike-http-transport.md.
        sendError(socket, 405, "Method Not Allowed", "only POST is supported on this endpoint", "Allow: POST\r\n");
        return false;
    }

    const QByteArray path = connection.target.split('?').first();
    if (path != "/mcp" && path != "/") {
        sendError(socket, 404, "Not Found", "the MCP endpoint is /mcp");
        return false;
    }

    const QByteArray contentType = headers.value("content-type").split(';').first().trimmed().toLower();
    if (contentType != "application/json") {
        sendError(socket, 415, "Unsupported Media Type", "Content-Type must be application/json");
        return false;
    }
    if (!acceptsJson(headers.value("accept"))) {
        sendError(socket, 406, "Not Acceptable", "this endpoint answers application/json only");
        return false;
    }

    if (headers.contains("transfer-encoding")) {
        // Chunked request bodies are not implemented; refusing also closes
        // the TE+CL smuggling combination.
        sendError(socket, 501, "Not Implemented", "chunked request bodies are not supported; send Content-Length");
        return false;
    }
    if (!headers.contains("content-length")) {
        sendError(socket, 411, "Length Required", "Content-Length is required");
        return false;
    }
    const QByteArray lengthValue = headers.value("content-length");
    bool ok = false;
    const qint64 length = lengthValue.toLongLong(&ok);
    if (!ok || length < 0 || lengthValue.contains(' ') || lengthValue.contains('+') || lengthValue.contains('-')) {
        sendError(socket, 400, "Bad Request", "malformed Content-Length");
        return false;
    }
    if (length > kMaxBodyBytes) {
        sendError(socket, 413, "Payload Too Large", "request body exceeds the size limit");
        return false;
    }
    connection.contentLength = length;
    return true;
}

void HttpTransport::sendResponse(quint64 requestId, const QJsonObject &message)
{
    QHash<quint64, QPointer<QTcpSocket>>::iterator it = m_pending.find(requestId);
    if (it == m_pending.end()) {
        qWarning("Mcp::HttpTransport: response for unknown request %llu ignored",
                 static_cast<unsigned long long>(requestId));
        return;
    }
    QTcpSocket *socket = it.value().data();
    m_pending.erase(it);
    if (!socket) {
        return; // Client went away while the handler was working.
    }
    if (message.isEmpty()) {
        // Convention: empty object = JSON-RPC notification, no reply body.
        writeResponse(socket, 202, "Accepted", QByteArray());
        return;
    }
    writeResponse(socket, 200, "OK", QJsonDocument(message).toJson(QJsonDocument::Compact));
}

void HttpTransport::sendError(QTcpSocket *socket, int status, const QByteArray &reason, const QByteArray &detail,
                              const QByteArray &extraHeaders)
{
    QJsonObject body;
    body.insert(QStringLiteral("error"), QString::fromUtf8(detail));
    writeResponse(socket, status, reason, QJsonDocument(body).toJson(QJsonDocument::Compact), extraHeaders);
}

void HttpTransport::sendJsonRpcError(QTcpSocket *socket, int status, int code, const QByteArray &message)
{
    QJsonObject error;
    error.insert(QStringLiteral("code"), code);
    error.insert(QStringLiteral("message"), QString::fromUtf8(message));
    QJsonObject body;
    body.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    body.insert(QStringLiteral("id"), QJsonValue::Null);
    body.insert(QStringLiteral("error"), error);
    writeResponse(socket, status, "Bad Request", QJsonDocument(body).toJson(QJsonDocument::Compact));
}

void HttpTransport::writeResponse(QTcpSocket *socket, int status, const QByteArray &reason, const QByteArray &body,
                                  const QByteArray &extraHeaders)
{
    QByteArray response = "HTTP/1.1 " + QByteArray::number(status) + ' ' + reason + "\r\n";
    if (!body.isEmpty()) {
        response += "Content-Type: application/json\r\n";
    }
    response += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    response += "Cache-Control: no-store\r\n";
    response += extraHeaders;
    response += "Connection: close\r\n\r\n";
    response += body;
    socket->write(response);
    socket->flush();
    dropConnection(socket);
}

void HttpTransport::dropConnection(QTcpSocket *socket)
{
    QHash<QTcpSocket *, Connection>::iterator it = m_connections.find(socket);
    if (it != m_connections.end()) {
        if (it.value().timer) {
            it.value().timer->stop();
        }
        m_connections.erase(it);
    }
    // Any pending request on this socket can no longer be answered.
    QHash<quint64, QPointer<QTcpSocket>>::iterator pending = m_pending.begin();
    while (pending != m_pending.end()) {
        if (pending.value().data() == socket) {
            pending = m_pending.erase(pending);
        } else {
            ++pending;
        }
    }
    if (socket->state() == QAbstractSocket::UnconnectedState) {
        socket->deleteLater();
        return;
    }
    // Let Qt flush the response before the socket dies: disconnectFromHost
    // waits for pending bytes, disconnected() then schedules deletion. The
    // backstop timer covers a client that never reads.
    connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    QPointer<QTcpSocket> guard(socket);
    QTimer::singleShot(5000, socket, [guard]() {
        if (guard) {
            guard->abort();
        }
    });
    socket->disconnectFromHost();
}

} // namespace Mcp
