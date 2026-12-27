/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "httptransport.h"

#include "../protocol/protocol.h"

#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonValue>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUuid>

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
// Bound on live legacy sessions. This is a single-user local endpoint and
// the bearer token already gates access; the cap only stops an
// authenticated-but-buggy client minting sessions forever. The oldest
// session is evicted (its next request gets the spec's 404 and it
// re-initializes).
const int kMaxSessions = 64;

// Revisions this server speaks, both eras. An MCP-Protocol-Version header
// naming anything else is refused with 400 instead of being silently
// misinterpreted.
bool isSupportedProtocolVersion(const QByteArray &version)
{
    return version == "2025-03-26" || version == "2025-06-18" || version == "2025-11-25"
        || version == "2026-07-28";
}

// Extra response headers come from the integrator, but a stray CR/LF in a
// name or value would split the response (header injection into our own
// framing). Names must be HTTP tokens; values must not carry controls.
bool isValidExtraHeader(const QByteArray &name, const QByteArray &value)
{
    if (name.isEmpty() || value.size() > 4096) {
        return false;
    }
    for (const char c : name) {
        const bool token = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || QByteArray("!#$%&'*+-.^_`|~").contains(c);
        if (!token) {
            return false;
        }
    }
    for (const char c : value) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u < 0x20 && c != '\t') || u == 0x7f) {
            return false;
        }
    }
    // Framing/cache headers are owned by the transport, and so are the
    // MCP session/version headers: only the transport may announce a
    // session id (it is what later validation checks) or echo a protocol
    // version.
    const QByteArray lower = name.toLower();
    return lower != "content-length" && lower != "content-type" && lower != "connection"
        && lower != "cache-control" && lower != "mcp-session-id" && lower != "mcp-protocol-version";
}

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
    m_sessions.clear();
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
    m_sessions.clear();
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
                                                      || name == "transfer-encoding" || name == "mcp-session-id"
                                                      || name == "mcp-protocol-version" || name == "mcp-method" || name == "mcp-name")) {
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

    const QJsonObject message = document.object();

    // Modern-era envelope validation. This lives in the transport
    // because only here can the HTTP status be chosen (400/404) and
    // only here are the mirror headers visible; the Server dispatch
    // itself stays era-agnostic apart from result shaping. Legacy
    // requests (no modern header/_meta, not server/discover) skip all
    // of it and keep the Phase 1 behaviour byte for byte.
    const QString method = message.value(QStringLiteral("method")).toString();
    const bool hasId = message.contains(QStringLiteral("id"));
    const QJsonValue requestIdValue = hasId ? message.value(QStringLiteral("id")) : QJsonValue(QJsonValue::Null);
    const QJsonValue echoId = (requestIdValue.isString() || requestIdValue.isDouble())
        ? requestIdValue
        : QJsonValue(QJsonValue::Null);
    const QByteArray headerVersion = connection.headers.value("mcp-protocol-version").trimmed();
    const QString metaVersion = Protocol::requestedProtocolVersion(message);
    const bool modernIndicated = headerVersion == Protocol::modernProtocolVersion().toUtf8()
        || metaVersion == Protocol::modernProtocolVersion()
        || method == QStringLiteral("server/discover");
    if (hasId) {
        auto headerMismatch = [this, socket, echoId](const QByteArray &header, const QString &headerValue,
                                                     const QString &bodyValue) {
            QJsonObject data;
            data.insert(QStringLiteral("header"), QString::fromUtf8(header));
            data.insert(QStringLiteral("headerValue"), headerValue);
            data.insert(QStringLiteral("bodyValue"), bodyValue);
            sendJsonRpcError(socket, 400, Protocol::ErrorHeaderMismatch,
                             QStringLiteral("Header mismatch: %1 header value '%2' does not match the "
                                            "request body value '%3'.")
                                 .arg(QString::fromUtf8(header), headerValue, bodyValue),
                             echoId, data);
        };
        // Mirror headers must agree with the body they mirror.
        const QByteArray methodHeader = connection.headers.value("mcp-method").trimmed();
        if (!methodHeader.isEmpty() && QString::fromUtf8(methodHeader) != method) {
            headerMismatch("Mcp-Method", QString::fromUtf8(methodHeader), method);
            return true;
        }
        const QByteArray nameHeader = connection.headers.value("mcp-name").trimmed();
        if (!nameHeader.isEmpty()) {
            const QJsonObject params = message.value(QStringLiteral("params")).toObject();
            QString expectedName;
            if (method == QStringLiteral("tools/call") || method == QStringLiteral("prompts/get")) {
                expectedName = params.value(QStringLiteral("name")).toString();
            } else if (method == QStringLiteral("resources/read")) {
                expectedName = params.value(QStringLiteral("uri")).toString();
            }
            if (!expectedName.isEmpty() && QString::fromUtf8(nameHeader) != expectedName) {
                headerMismatch("Mcp-Name", QString::fromUtf8(nameHeader), expectedName);
                return true;
            }
        }
        if (!headerVersion.isEmpty() && !metaVersion.isEmpty()
            && QString::fromUtf8(headerVersion) != metaVersion) {
            headerMismatch("MCP-Protocol-Version", QString::fromUtf8(headerVersion), metaVersion);
            return true;
        }
        // Unsupported revision, from whichever side declared it: the
        // error carries the supported list and echoes the request id.
        const QString declaredVersion = !metaVersion.isEmpty() ? metaVersion
                                                               : QString::fromUtf8(headerVersion);
        if (!declaredVersion.isEmpty()
            && !Protocol::supportedProtocolVersions().contains(declaredVersion)) {
            sendJsonRpcError(socket, 400, Protocol::ErrorUnsupportedProtocolVersion,
                             QStringLiteral("Unsupported protocol version: %1").arg(declaredVersion), echoId,
                             Protocol::unsupportedVersionData(declaredVersion));
            return true;
        }
        if (modernIndicated && Protocol::isRemovedInModern(method)) {
            QJsonObject data;
            data.insert(QStringLiteral("method"), method);
            sendJsonRpcError(socket, 404, Protocol::ErrorMethodNotFound,
                             QStringLiteral("Method not found: %1 was removed in protocol version %2.")
                                 .arg(method, Protocol::modernProtocolVersion()),
                             echoId, data);
            return true;
        }
        if (modernIndicated) {
            QString problem;
            if (!Protocol::validateModernMeta(message, problem)) {
                QJsonObject data;
                data.insert(QStringLiteral("field"), QStringLiteral("params._meta"));
                sendJsonRpcError(socket, 400, Protocol::ErrorInvalidParams,
                                 QStringLiteral("Invalid params: %1").arg(problem), echoId, data);
                return true;
            }
        }
    }

    // Legacy session bookkeeping, decided here because it depends on the
    // JSON-RPC method in the body. The transport owns this so the Server
    // stays transport-agnostic (stdio has no sessions).
    const QByteArray sessionHeader = connection.headers.value("mcp-session-id").trimmed();
    Pending pending;
    pending.socket = socket;
    pending.protocolVersion = isSupportedProtocolVersion(headerVersion) ? headerVersion : QByteArray();
    pending.modern = modernIndicated;
    if (message.value(QStringLiteral("method")).toString() == QStringLiteral("initialize")) {
        // Mint a session for this initialize. It is only announced (and
        // kept) if the integrator answers with a result, not an error:
        // see sendResponse(). A stale session id on the initialize itself
        // is ignored: re-initializing after a 404 is exactly how a client
        // recovers, and it may still be carrying the dead id.
        pending.newSessionId = QUuid::createUuid().toString(QUuid::WithoutBraces).toUtf8();
        m_sessions.append(pending.newSessionId);
        while (m_sessions.size() > kMaxSessions) {
            m_sessions.removeFirst();
        }
    } else if (!sessionHeader.isEmpty() && !m_sessions.contains(sessionHeader)) {
        // Unknown or terminated session: spec says 404, and the client
        // must start over with a fresh initialize.
        sendError(socket, 404, "Not Found", "unknown or terminated Mcp-Session-Id; send a new initialize request");
        return true;
    }
    // No session header on a non-initialize request is accepted: the
    // modern era is stateless and never initializes. Authentication is
    // the bearer token either way; the session id is correlation, not a
    // credential.

    const quint64 requestId = m_nextRequestId++;
    connection.requestId = requestId;
    connection.awaitingResponse = true;
    connection.buffer.clear();
    m_pending.insert(requestId, pending);
    connection.timer->start(kResponseTimeoutMs);
    // Last action: the integrator may answer synchronously from the slot,
    // which drops this connection and invalidates the reference.
    Q_EMIT messageReceived(message, requestId);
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

    // MCP-Protocol-Version is validated in processBuffer(), after the
    // body is parsed: the modern revision wants a JSON-RPC error that
    // echoes the request id (and header/body mismatch is -32020, not a
    // plain 400), which header-only validation cannot produce.

    const QByteArray path = connection.target.split('?').first();
    if (path != "/mcp" && path != "/") {
        sendError(socket, 404, "Not Found", "the MCP endpoint is /mcp");
        return false;
    }

    if (connection.method == "DELETE") {
        // Legacy session termination. Answered here, never dispatched:
        // the Server has no session concept.
        const QByteArray sessionHeader = headers.value("mcp-session-id").trimmed();
        if (sessionHeader.isEmpty()) {
            sendError(socket, 400, "Bad Request", "DELETE requires an Mcp-Session-Id header");
            return false;
        }
        if (!m_sessions.removeOne(sessionHeader)) {
            sendError(socket, 404, "Not Found", "unknown or terminated Mcp-Session-Id");
            return false;
        }
        writeResponse(socket, 202, "Accepted", QByteArray());
        return false;
    }
    if (connection.method != "POST") {
        // GET would open the standalone SSE stream; that is a later phase
        // (see dev-docs/mcp/spike-http-transport.md). Everything else is
        // simply not part of Streamable HTTP.
        sendError(socket, 405, "Method Not Allowed", "only POST (and DELETE to end a session) is supported on this endpoint",
                  "Allow: POST, DELETE\r\n");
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
    sendResponse(requestId, message, QList<QPair<QByteArray, QByteArray>>());
}

void HttpTransport::sendResponse(quint64 requestId, const QJsonObject &message,
                                 const QList<QPair<QByteArray, QByteArray>> &extraHeaders)
{
    QHash<quint64, Pending>::iterator it = m_pending.find(requestId);
    if (it == m_pending.end()) {
        qWarning("Mcp::HttpTransport: response for unknown request %llu ignored",
                 static_cast<unsigned long long>(requestId));
        return;
    }
    const Pending pending = it.value();
    m_pending.erase(it);

    // Transport-owned headers for this response. A minted session is
    // announced only on a successful initialize result; on a JSON-RPC
    // error (or an empty/notification answer) the session is discarded
    // silently so a failed handshake leaves nothing behind.
    QByteArray owned;
    QList<QByteArray> ownedNames;
    if (!pending.newSessionId.isEmpty()) {
        if (!message.isEmpty() && !message.contains(QStringLiteral("error"))) {
            owned += "Mcp-Session-Id: " + pending.newSessionId + "\r\n";
            ownedNames.append("mcp-session-id");
        } else {
            m_sessions.removeOne(pending.newSessionId);
        }
    }
    if (!pending.protocolVersion.isEmpty()) {
        owned += "MCP-Protocol-Version: " + pending.protocolVersion + "\r\n";
        ownedNames.append("mcp-protocol-version");
    }
    for (const QPair<QByteArray, QByteArray> &header : extraHeaders) {
        if (!isValidExtraHeader(header.first, header.second)
            || ownedNames.contains(header.first.toLower())) {
            qWarning("Mcp::HttpTransport: dropped invalid or transport-owned extra response header");
            continue;
        }
        owned += header.first + ": " + header.second.trimmed() + "\r\n";
        ownedNames.append(header.first.toLower());
    }

    QTcpSocket *socket = pending.socket.data();
    if (!socket) {
        return; // Client went away while the handler was working.
    }
    if (message.isEmpty()) {
        // Convention: empty object = JSON-RPC notification, no reply body.
        writeResponse(socket, 202, "Accepted", QByteArray(), owned);
        return;
    }
    // Modern revision: certain JSON-RPC errors also carry an HTTP
    // status. Unknown/removed method is 404; version, header-mismatch
    // and missing-capability errors are 400. Everything else (results,
    // tool isError payloads, legacy errors) stays 200.
    int status = 200;
    QByteArray reason = "OK";
    const QJsonObject errorObject = message.value(QStringLiteral("error")).toObject();
    if (!errorObject.isEmpty()) {
        const int code = errorObject.value(QStringLiteral("code")).toInt(0);
        if (pending.modern && code == Protocol::ErrorMethodNotFound) {
            status = 404;
            reason = "Not Found";
        } else if (code == Protocol::ErrorUnsupportedProtocolVersion
                   || code == Protocol::ErrorHeaderMismatch
                   || code == Protocol::ErrorMissingClientCapability) {
            status = 400;
            reason = "Bad Request";
        }
    }
    writeResponse(socket, status, reason, QJsonDocument(message).toJson(QJsonDocument::Compact), owned);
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

void HttpTransport::sendJsonRpcError(QTcpSocket *socket, int status, int code, const QString &message,
                                     const QJsonValue &id, const QJsonValue &data)
{
    const QJsonObject body = Protocol::makeErrorResponse(id, code, message, data);
    QByteArray reason = "Bad Request";
    if (status == 404) {
        reason = "Not Found";
    } else if (status == 200) {
        reason = "OK";
    }
    writeResponse(socket, status, reason, QJsonDocument(body).toJson(QJsonDocument::Compact));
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
    QHash<quint64, Pending>::iterator pending = m_pending.begin();
    while (pending != m_pending.end()) {
        if (pending.value().socket.data() == socket) {
            // A session minted for an initialize that never got its
            // response was never announced: do not leave it live.
            if (!pending.value().newSessionId.isEmpty()) {
                m_sessions.removeOne(pending.value().newSessionId);
            }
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
