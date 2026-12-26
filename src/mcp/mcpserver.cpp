/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcpserver.h"

#include "protocol/protocol.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QStringList>

#include <exception>

namespace
{

bool isValidId(const QJsonValue &id)
{
    // JSON-RPC ids are strings or numbers. Booleans, objects, arrays and
    // an explicit null are invalid requests, answered with id null.
    return id.isString() || id.isDouble();
}

// Extracts params as an object. Returns false when params is present but
// is not an object; absent params yields an empty object.
bool paramsAsObject(const QJsonObject &message, QJsonObject &params)
{
    const QJsonValue value = message.value(QStringLiteral("params"));
    if (value.isUndefined()) {
        params = QJsonObject();
        return true;
    }
    if (!value.isObject()) {
        return false;
    }
    params = value.toObject();
    return true;
}

void addModernCacheFields(QJsonObject &result, bool modern)
{
    if (!modern) {
        return;
    }
    // Required by the modern revision on discover/list/read results. The
    // tool list can depend on session permissions later, so it is private
    // to this client and only briefly cacheable.
    result.insert(QStringLiteral("ttlMs"), 300000);
    result.insert(QStringLiteral("cacheScope"), QStringLiteral("private"));
}

QJsonObject toolErrorResult(const QString &text)
{
    QJsonObject content;
    content.insert(QStringLiteral("type"), QStringLiteral("text"));
    content.insert(QStringLiteral("text"), text);

    QJsonObject result;
    result.insert(QStringLiteral("content"), QJsonArray{content});
    result.insert(QStringLiteral("isError"), true);
    return result;
}

QString instructions()
{
    return QStringLiteral("mcplive is a video editor. Call app_status first to confirm the connection "
                          "and running mode. Times are integer frames at the project frame rate.");
}

} // namespace

namespace Mcp
{

Server::Server(QObject *parent)
    : QObject(parent)
{
}

void Server::setAppStatusProvider(std::function<QJsonObject()> provider)
{
    m_appStatusProvider = provider;
}

std::optional<QJsonObject> Server::handleMessage(const QJsonObject &message)
{
    using namespace Protocol;

    const bool hasId = message.contains(QStringLiteral("id"));
    const QJsonValue id = hasId ? message.value(QStringLiteral("id")) : QJsonValue(QJsonValue::Null);
    const QJsonValue jsonrpc = message.value(QStringLiteral("jsonrpc"));
    const QJsonValue methodValue = message.value(QStringLiteral("method"));

    // Structural validation first: a message that is not JSON-RPC 2.0 gets
    // -32600 even when it carries no id, because it cannot be told apart
    // from a malformed request. Well-formed notifications (below) are the
    // ones that never get a response.
    if (!jsonrpc.isString() || jsonrpc.toString() != QStringLiteral("2.0") || !methodValue.isString() || methodValue.toString().isEmpty()
        || (hasId && !isValidId(id))) {
        // Echo the id when it is determinable and valid; null only when
        // there is no usable id to echo (JSON-RPC 2.0 section 5).
        return makeErrorResponse(hasId && isValidId(id) ? id : QJsonValue(QJsonValue::Null), ErrorInvalidRequest,
                                 QStringLiteral("Invalid Request: expected a JSON-RPC 2.0 message with a string method "
                                                "and a string or number id."));
    }
    const QString method = methodValue.toString();
    const bool modern = isModernRequest(message);
    const QString requestedVersion = requestedProtocolVersion(message);

    // Notifications never get a response, known or unknown.
    if (!hasId || method.startsWith(QStringLiteral("notifications/"))) {
        if (method == QStringLiteral("notifications/initialized")) {
            m_initialized = true;
        }
        return std::nullopt;
    }

    // A client declaring a revision we do not speak gets a clear,
    // machine-readable refusal instead of silently misbehaving.
    if (!requestedVersion.isEmpty() && !supportedProtocolVersions().contains(requestedVersion)) {
        QJsonArray supported;
        const QStringList versions = supportedProtocolVersions();
        for (const QString &version : versions) {
            supported.append(version);
        }
        QJsonObject data;
        data.insert(QStringLiteral("supported"), supported);
        data.insert(QStringLiteral("requested"), requestedVersion);
        return makeErrorResponse(id, ErrorUnsupportedProtocolVersion,
                                 QStringLiteral("Unsupported protocol version: %1").arg(requestedVersion), data);
    }

    QJsonObject params;
    if (!paramsAsObject(message, params)) {
        return makeErrorResponse(id, ErrorInvalidParams, QStringLiteral("Invalid params: params must be an object."));
    }

    if (method == QStringLiteral("initialize")) {
        const QJsonValue versionValue = params.value(QStringLiteral("protocolVersion"));
        if (!versionValue.isString() || versionValue.toString().isEmpty()) {
            return makeErrorResponse(id, ErrorInvalidParams,
                                     QStringLiteral("Invalid params: initialize requires a string protocolVersion."));
        }
        const QJsonValue capabilitiesValue = params.value(QStringLiteral("capabilities"));
        if (!capabilitiesValue.isUndefined() && !capabilitiesValue.isObject()) {
            return makeErrorResponse(id, ErrorInvalidParams,
                                     QStringLiteral("Invalid params: capabilities must be an object."));
        }
        const QJsonValue clientInfoValue = params.value(QStringLiteral("clientInfo"));
        if (!clientInfoValue.isUndefined() && !clientInfoValue.isObject()) {
            return makeErrorResponse(id, ErrorInvalidParams,
                                     QStringLiteral("Invalid params: clientInfo must be an object."));
        }
        // Negotiation: echo a legacy revision we speak; otherwise answer
        // with the newest legacy revision and let the client decide
        // whether to continue or disconnect, per the MCP lifecycle.
        const QString requested = versionValue.toString();
        m_negotiatedProtocolVersion = legacyProtocolVersions().contains(requested) ? requested : legacyProtocolVersions().first();
        m_initialized = false;

        QJsonObject result;
        result.insert(QStringLiteral("protocolVersion"), m_negotiatedProtocolVersion);
        result.insert(QStringLiteral("capabilities"), serverCapabilities());
        result.insert(QStringLiteral("serverInfo"), serverInfo());
        result.insert(QStringLiteral("instructions"), instructions());
        return makeResultResponse(id, result, modern);
    }

    if (method == QStringLiteral("server/discover")) {
        QJsonArray supported;
        const QStringList versions = supportedProtocolVersions();
        for (const QString &version : versions) {
            supported.append(version);
        }
        QJsonObject result;
        result.insert(QStringLiteral("supportedVersions"), supported);
        result.insert(QStringLiteral("capabilities"), serverCapabilities());
        result.insert(QStringLiteral("serverInfo"), serverInfo());
        result.insert(QStringLiteral("instructions"), instructions());
        addModernCacheFields(result, modern);
        return makeResultResponse(id, result, modern);
    }

    if (method == QStringLiteral("ping")) {
        if (modern) {
            // ping was removed in the modern revision.
            return makeErrorResponse(id, ErrorMethodNotFound,
                                     QStringLiteral("Method not found: ping was removed in protocol version %1.")
                                         .arg(modernProtocolVersion()));
        }
        return makeResultResponse(id, QJsonObject(), modern);
    }

    if (method == QStringLiteral("tools/list")) {
        const QJsonValue cursorValue = params.value(QStringLiteral("cursor"));
        if (!cursorValue.isUndefined() && !cursorValue.isNull()
            && (!cursorValue.isString() || !cursorValue.toString().isEmpty())) {
            // Phase 0 has a single page; any cursor is one we never issued.
            return makeErrorResponse(id, ErrorInvalidParams, QStringLiteral("Invalid params: unknown cursor."));
        }
        QJsonObject result;
        result.insert(QStringLiteral("tools"), QJsonArray{appStatusToolDefinition()});
        addModernCacheFields(result, modern);
        return makeResultResponse(id, result, modern);
    }

    if (method == QStringLiteral("tools/call")) {
        const QJsonValue nameValue = params.value(QStringLiteral("name"));
        if (!nameValue.isString() || nameValue.toString().isEmpty()) {
            return makeErrorResponse(id, ErrorInvalidParams,
                                     QStringLiteral("Invalid params: tools/call requires a string name."));
        }
        const QString name = nameValue.toString();
        if (name != QStringLiteral("app_status")) {
            QJsonObject data;
            data.insert(QStringLiteral("name"), name);
            return makeErrorResponse(id, ErrorInvalidParams, QStringLiteral("Unknown tool: %1").arg(name), data);
        }
        QJsonObject arguments;
        const QJsonValue argumentsValue = params.value(QStringLiteral("arguments"));
        if (!argumentsValue.isUndefined() && !argumentsValue.isNull()) {
            if (!argumentsValue.isObject()) {
                return makeErrorResponse(id, ErrorInvalidParams,
                                         QStringLiteral("Invalid params: arguments must be an object."));
            }
            arguments = argumentsValue.toObject();
        }
        if (!arguments.isEmpty()) {
            // Argument problems are tool errors (isError), not protocol
            // errors, so the model can read them and self-correct.
            QStringList unknown = arguments.keys();
            unknown.sort();
            return makeResultResponse(id,
                                      toolErrorResult(QStringLiteral("app_status takes no arguments; unknown argument(s): %1.")
                                                          .arg(unknown.join(QStringLiteral(", ")))),
                                      modern);
        }

        const QString effectiveVersion = !requestedVersion.isEmpty() ? requestedVersion : m_negotiatedProtocolVersion;
        QJsonObject status = defaultAppStatus(effectiveVersion, m_initialized);
        if (m_appStatusProvider) {
            try {
                const QJsonObject provided = m_appStatusProvider();
                for (auto it = provided.constBegin(); it != provided.constEnd(); ++it) {
                    status.insert(it.key(), it.value());
                }
            } catch (const std::exception &e) {
                return makeResultResponse(
                    id, toolErrorResult(QStringLiteral("app_status provider failed: %1").arg(QString::fromUtf8(e.what()))), modern);
            } catch (...) {
                return makeResultResponse(id, toolErrorResult(QStringLiteral("app_status provider failed.")), modern);
            }
        }
        // The output schema promises name/version/mode as strings whatever
        // the provider did; protocol fields are the server's to state.
        if (!status.value(QStringLiteral("name")).isString()) {
            status.insert(QStringLiteral("name"), serverName());
        }
        if (!status.value(QStringLiteral("version")).isString()) {
            status.insert(QStringLiteral("version"), serverVersion());
        }
        if (!status.value(QStringLiteral("mode")).isString()) {
            status.insert(QStringLiteral("mode"), QStringLiteral("unknown"));
        }
        if (!effectiveVersion.isEmpty()) {
            status.insert(QStringLiteral("protocolVersion"), effectiveVersion);
        }
        status.insert(QStringLiteral("initialized"), m_initialized);

        QJsonObject content;
        content.insert(QStringLiteral("type"), QStringLiteral("text"));
        content.insert(QStringLiteral("text"), QString::fromUtf8(QJsonDocument(status).toJson(QJsonDocument::Compact)));

        QJsonObject result;
        result.insert(QStringLiteral("content"), QJsonArray{content});
        result.insert(QStringLiteral("structuredContent"), status);
        result.insert(QStringLiteral("isError"), false);
        return makeResultResponse(id, result, modern);
    }

    QJsonObject data;
    data.insert(QStringLiteral("method"), method);
    return makeErrorResponse(id, ErrorMethodNotFound, QStringLiteral("Method not found: %1").arg(method), data);
}

} // namespace Mcp
