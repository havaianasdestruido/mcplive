/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "protocol.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>

namespace Mcp
{
namespace Protocol
{

QString modernProtocolVersion()
{
    return QStringLiteral("2026-07-28");
}

QStringList legacyProtocolVersions()
{
    return QStringList{QStringLiteral("2025-11-25"), QStringLiteral("2025-06-18"), QStringLiteral("2025-03-26")};
}

QStringList supportedProtocolVersions()
{
    QStringList versions;
    versions.append(modernProtocolVersion());
    versions.append(legacyProtocolVersions());
    return versions;
}

QString serverName()
{
    return QStringLiteral("mcplive");
}

QString serverVersion()
{
    // Version of the MCP layer itself, not of the editor. Phase 0 is the
    // first cut; integration may replace this with a build-provided value.
    return QStringLiteral("0.1.0");
}

QJsonObject serverInfo()
{
    QJsonObject info;
    info.insert(QStringLiteral("name"), serverName());
    info.insert(QStringLiteral("title"), QStringLiteral("mcplive"));
    info.insert(QStringLiteral("version"), serverVersion());
    return info;
}

QJsonObject serverCapabilities(bool modern)
{
    QJsonObject tools;
    tools.insert(QStringLiteral("listChanged"), false);

    QJsonObject resources;
    // Phase 3: resources/subscribe + subscriptions/listen dispatch to
    // Mcp::Notifications (notifications.h); listChanged stays false
    // until that layer actually pushes list changes.
    resources.insert(QStringLiteral("subscribe"), true);
    resources.insert(QStringLiteral("listChanged"), false);

    QJsonObject prompts;
    prompts.insert(QStringLiteral("listChanged"), false);

    QJsonObject capabilities;
    capabilities.insert(QStringLiteral("tools"), tools);
    capabilities.insert(QStringLiteral("resources"), resources);
    capabilities.insert(QStringLiteral("prompts"), prompts);
    capabilities.insert(QStringLiteral("completions"), QJsonObject());
    capabilities.insert(QStringLiteral("logging"), QJsonObject());
    if (modern) {
        // Phase 6: Tasks extension, modern era only. Kept inline here
        // (not via tasks.h) so the protocol layer stays dependency-free;
        // Tasks::extensionsCapability() returns the same object.
        QJsonObject extensions;
        extensions.insert(QStringLiteral("io.modelcontextprotocol/tasks"), QJsonObject());
        capabilities.insert(QStringLiteral("extensions"), extensions);
    }
    return capabilities;
}

QString requestedProtocolVersion(const QJsonObject &message)
{
    const QJsonValue paramsValue = message.value(QStringLiteral("params"));
    if (!paramsValue.isObject()) {
        return QString();
    }
    const QJsonValue metaValue = paramsValue.toObject().value(QStringLiteral("_meta"));
    if (!metaValue.isObject()) {
        return QString();
    }
    const QJsonObject meta = metaValue.toObject();
    const QJsonValue namespaced = meta.value(QStringLiteral("io.modelcontextprotocol/protocolVersion"));
    if (namespaced.isString()) {
        return namespaced.toString();
    }
    const QJsonValue plain = meta.value(QStringLiteral("protocolVersion"));
    if (plain.isString()) {
        return plain.toString();
    }
    return QString();
}

bool isModernRequest(const QJsonObject &message)
{
    return requestedProtocolVersion(message) == modernProtocolVersion();
}

bool validateModernMeta(const QJsonObject &message, QString &problem)
{
    const QJsonValue paramsValue = message.value(QStringLiteral("params"));
    if (!paramsValue.isObject()) {
        problem = QStringLiteral("params must be an object carrying _meta with "
                                 "io.modelcontextprotocol/protocolVersion and "
                                 "io.modelcontextprotocol/clientCapabilities.");
        return false;
    }
    const QJsonValue metaValue = paramsValue.toObject().value(QStringLiteral("_meta"));
    if (!metaValue.isObject()) {
        problem = QStringLiteral("params._meta is required in protocol version %1 and must be an object carrying "
                                 "io.modelcontextprotocol/protocolVersion and "
                                 "io.modelcontextprotocol/clientCapabilities.")
                      .arg(modernProtocolVersion());
        return false;
    }
    const QJsonObject meta = metaValue.toObject();
    const QString version = requestedProtocolVersion(message);
    if (version.isEmpty()) {
        problem = QStringLiteral("params._meta is missing io.modelcontextprotocol/protocolVersion "
                                 "(expected \"%1\").")
                      .arg(modernProtocolVersion());
        return false;
    }
    if (version != modernProtocolVersion()) {
        problem = QStringLiteral("params._meta io.modelcontextprotocol/protocolVersion is \"%1\", but this "
                                 "request uses the modern envelope; expected \"%2\". Legacy revisions use the "
                                 "initialize handshake instead.")
                      .arg(version, modernProtocolVersion());
        return false;
    }
    const QJsonValue capabilities = meta.value(QStringLiteral("io.modelcontextprotocol/clientCapabilities"));
    if (!capabilities.isObject()) {
        problem = QStringLiteral("params._meta is missing io.modelcontextprotocol/clientCapabilities "
                                 "(an object, possibly empty, declaring the client's capabilities).");
        return false;
    }
    const QJsonValue clientInfo = meta.value(QStringLiteral("io.modelcontextprotocol/clientInfo"));
    if (!clientInfo.isUndefined()) {
        if (!clientInfo.isObject()) {
            problem = QStringLiteral("params._meta io.modelcontextprotocol/clientInfo must be an object.");
            return false;
        }
        const QJsonObject info = clientInfo.toObject();
        const QJsonValue name = info.value(QStringLiteral("name"));
        const QJsonValue versionValue = info.value(QStringLiteral("version"));
        if ((!name.isUndefined() && !name.isString()) || (!versionValue.isUndefined() && !versionValue.isString())) {
            problem = QStringLiteral("params._meta io.modelcontextprotocol/clientInfo name and version "
                                     "must be strings when present.");
            return false;
        }
    }
    problem.clear();
    return true;
}

bool isRemovedInModern(const QString &method)
{
    static const QStringList removed = {
        QStringLiteral("initialize"),          QStringLiteral("ping"),
        QStringLiteral("logging/setLevel"),    QStringLiteral("resources/subscribe"),
        QStringLiteral("resources/unsubscribe"),
    };
    return removed.contains(method);
}

QJsonObject unsupportedVersionData(const QString &requestedVersion)
{
    QJsonArray supported;
    const QStringList versions = supportedProtocolVersions();
    for (const QString &version : versions) {
        supported.append(version);
    }
    QJsonObject data;
    data.insert(QStringLiteral("supported"), supported);
    data.insert(QStringLiteral("requested"), requestedVersion);
    return data;
}

QJsonObject makeResultResponse(const QJsonValue &id, const QJsonObject &result, bool modern)
{
    QJsonObject finalResult = result;
    if (modern && !finalResult.contains(QStringLiteral("resultType"))) {
        finalResult.insert(QStringLiteral("resultType"), QStringLiteral("complete"));
    }
    if (modern) {
        // Modern results identify the server in result _meta (spec PR
        // #3002); serverInfo in the result body stays for discover and
        // for clients that predate the _meta form.
        QJsonObject meta = finalResult.value(QStringLiteral("_meta")).toObject();
        if (!meta.contains(QStringLiteral("io.modelcontextprotocol/serverInfo"))) {
            meta.insert(QStringLiteral("io.modelcontextprotocol/serverInfo"), serverInfo());
            finalResult.insert(QStringLiteral("_meta"), meta);
        }
    }

    QJsonObject response;
    response.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    response.insert(QStringLiteral("id"), id);
    response.insert(QStringLiteral("result"), finalResult);
    return response;
}

QJsonObject makeErrorResponse(const QJsonValue &id, int code, const QString &message, const QJsonValue &data)
{
    QJsonObject error;
    error.insert(QStringLiteral("code"), code);
    error.insert(QStringLiteral("message"), message);
    if (!data.isUndefined()) {
        error.insert(QStringLiteral("data"), data);
    }

    QJsonObject response;
    response.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    response.insert(QStringLiteral("id"), id);
    response.insert(QStringLiteral("error"), error);
    return response;
}

QJsonObject appStatusToolDefinition()
{
    QJsonObject inputSchema;
    inputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    inputSchema.insert(QStringLiteral("properties"), QJsonObject());
    inputSchema.insert(QStringLiteral("additionalProperties"), false);

    QJsonObject nameProperty;
    nameProperty.insert(QStringLiteral("type"), QStringLiteral("string"));
    nameProperty.insert(QStringLiteral("description"), QStringLiteral("Server name. Always \"mcplive\"."));

    QJsonObject versionProperty;
    versionProperty.insert(QStringLiteral("type"), QStringLiteral("string"));
    versionProperty.insert(QStringLiteral("description"), QStringLiteral("Version of the MCP layer."));

    QJsonObject modeProperty;
    modeProperty.insert(QStringLiteral("type"), QStringLiteral("string"));
    modeProperty.insert(QStringLiteral("description"),
                        QStringLiteral("How the editor is running: \"headless\" (no window, launched by the MCP client), "
                                       "\"gui\" (attached to the open editor window), or \"unknown\" when the host did not report it."));

    QJsonObject protocolVersionProperty;
    protocolVersionProperty.insert(QStringLiteral("type"), QStringLiteral("string"));
    protocolVersionProperty.insert(QStringLiteral("description"), QStringLiteral("MCP protocol revision in effect for this session."));

    QJsonObject properties;
    properties.insert(QStringLiteral("name"), nameProperty);
    properties.insert(QStringLiteral("version"), versionProperty);
    properties.insert(QStringLiteral("mode"), modeProperty);
    properties.insert(QStringLiteral("protocolVersion"), protocolVersionProperty);

    QJsonObject outputSchema;
    outputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    outputSchema.insert(QStringLiteral("properties"), properties);
    outputSchema.insert(QStringLiteral("required"),
                        QJsonArray{QStringLiteral("name"), QStringLiteral("version"), QStringLiteral("mode")});
    // The host may report extra fields (open project, permissions, ...);
    // the schema must not reject them.
    outputSchema.insert(QStringLiteral("additionalProperties"), true);

    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), true);
    annotations.insert(QStringLiteral("destructiveHint"), false);
    annotations.insert(QStringLiteral("idempotentHint"), true);
    annotations.insert(QStringLiteral("openWorldHint"), false);

    QJsonObject tool;
    tool.insert(QStringLiteral("name"), QStringLiteral("app_status"));
    tool.insert(QStringLiteral("title"), QStringLiteral("App status"));
    tool.insert(QStringLiteral("description"),
                QStringLiteral("Report the mcplive server status: name, MCP layer version, running mode "
                               "(headless or attached to the GUI) and the protocol revision in effect. "
                               "Read-only and side-effect free; call it first to confirm the connection "
                               "and learn how the editor is running before editing."));
    tool.insert(QStringLiteral("inputSchema"), inputSchema);
    tool.insert(QStringLiteral("outputSchema"), outputSchema);
    tool.insert(QStringLiteral("annotations"), annotations);
    return tool;
}

QJsonObject defaultAppStatus(const QString &protocolVersion, bool initialized)
{
    QJsonObject status;
    status.insert(QStringLiteral("name"), serverName());
    status.insert(QStringLiteral("version"), serverVersion());
    // The protocol layer does not know how the editor was launched; the
    // host reports it through the app status provider. "unknown" is the
    // honest default instead of guessing "headless".
    status.insert(QStringLiteral("mode"), QStringLiteral("unknown"));
    status.insert(QStringLiteral("serverInfo"), serverInfo());
    if (!protocolVersion.isEmpty()) {
        status.insert(QStringLiteral("protocolVersion"), protocolVersion);
    }
    status.insert(QStringLiteral("initialized"), initialized);
    return status;
}

bool clientDeclaresElicitation(const QJsonObject &clientCapabilities)
{
    return clientCapabilities.value(QStringLiteral("elicitation")).isObject();
}

QJsonObject modernClientCapabilities(const QJsonObject &message)
{
    const QJsonValue paramsValue = message.value(QStringLiteral("params"));
    if (!paramsValue.isObject()) {
        return QJsonObject();
    }
    const QJsonValue metaValue = paramsValue.toObject().value(QStringLiteral("_meta"));
    if (!metaValue.isObject()) {
        return QJsonObject();
    }
    const QJsonValue caps = metaValue.toObject().value(QStringLiteral("io.modelcontextprotocol/clientCapabilities"));
    return caps.isObject() ? caps.toObject() : QJsonObject();
}

QJsonObject elicitationConfirmParams(const QString &message, const QJsonObject &summary)
{
    QJsonObject confirmProperty;
    confirmProperty.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    confirmProperty.insert(QStringLiteral("title"), QStringLiteral("Confirm destructive operation"));
    confirmProperty.insert(QStringLiteral("description"),
                           QStringLiteral("True only if the user explicitly approves the operation described in the message."));
    confirmProperty.insert(QStringLiteral("default"), false);
    QJsonObject properties;
    properties.insert(QStringLiteral("confirm"), confirmProperty);
    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("confirm")});

    QJsonObject params;
    params.insert(QStringLiteral("message"), message);
    params.insert(QStringLiteral("requestedSchema"), schema);
    if (!summary.isEmpty()) {
        // Non-standard but harmless extra context for hosts that render
        // it; the message already carries the human-readable summary.
        QJsonObject meta;
        meta.insert(QStringLiteral("io.mcplive/summary"), summary);
        params.insert(QStringLiteral("_meta"), meta);
    }
    return params;
}

QJsonObject makeElicitationCreateRequest(const QJsonValue &id, const QString &message, const QJsonObject &summary)
{
    QJsonObject request;
    request.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    request.insert(QStringLiteral("id"), id);
    request.insert(QStringLiteral("method"), QStringLiteral("elicitation/create"));
    request.insert(QStringLiteral("params"), elicitationConfirmParams(message, summary));
    return request;
}

ElicitationOutcome parseElicitationResult(const QJsonObject &result)
{
    const QString action = result.value(QStringLiteral("action")).toString();
    if (action == QStringLiteral("decline") || action == QStringLiteral("cancel")) {
        return ElicitationOutcome::Declined;
    }
    if (action != QStringLiteral("accept")) {
        return ElicitationOutcome::Unavailable;
    }
    const QJsonValue content = result.value(QStringLiteral("content"));
    if (!content.isObject()) {
        return ElicitationOutcome::Unavailable;
    }
    // An accept that does not affirmatively set confirm=true is a no:
    // destructive confirmation must never be inferred.
    return content.toObject().value(QStringLiteral("confirm")).toBool(false) ? ElicitationOutcome::Confirmed
                                                                             : ElicitationOutcome::Declined;
}

QString confirmationInputKey()
{
    return QStringLiteral("mcplive_confirm");
}

QJsonObject makeInputRequiredResult(const QString &message, const QJsonObject &summary, const QString &requestState)
{
    QJsonObject inputRequest;
    inputRequest.insert(QStringLiteral("method"), QStringLiteral("elicitation/create"));
    inputRequest.insert(QStringLiteral("params"), elicitationConfirmParams(message, summary));
    QJsonObject inputRequests;
    inputRequests.insert(confirmationInputKey(), inputRequest);

    QJsonObject result;
    result.insert(QStringLiteral("resultType"), QStringLiteral("input_required"));
    result.insert(QStringLiteral("inputRequests"), inputRequests);
    result.insert(QStringLiteral("requestState"), requestState);
    return result;
}

namespace
{

// Per-process secret for requestState HMACs. Never logged, never leaves
// the process; a restart invalidates outstanding states, which is fine
// (the client simply re-issues the destructive call).
QByteArray &requestStateSecret()
{
    static QByteArray secret = [] {
        QByteArray bytes(32, Qt::Uninitialized);
        QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(bytes.data()), bytes.size() / 4);
        return bytes;
    }();
    return secret;
}

QByteArray requestStateBinding(const QString &tool, const QJsonObject &arguments, qint64 expiresAtMs)
{
    QJsonObject bound = arguments;
    bound.remove(QStringLiteral("confirm_token"));
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(tool.toUtf8());
    hash.addData(QJsonDocument(bound).toJson(QJsonDocument::Compact));
    hash.addData(QByteArray::number(expiresAtMs));
    return hash.result();
}

} // namespace

QString mintRequestState(const QString &tool, const QJsonObject &arguments, int ttlSeconds)
{
    const qint64 expiresAtMs = QDateTime::currentMSecsSinceEpoch() + static_cast<qint64>(qBound(10, ttlSeconds, 3600)) * 1000;
    const QByteArray binding = requestStateBinding(tool, arguments, expiresAtMs);
    const QByteArray mac = QMessageAuthenticationCode::hash(binding, requestStateSecret(), QCryptographicHash::Sha256);
    // v1.<expiryMs>.<mac hex>; the binding itself is recomputed on verify.
    return QStringLiteral("v1.") + QString::number(expiresAtMs) + QLatin1Char('.') + QString::fromLatin1(mac.toHex());
}

bool verifyRequestState(const QString &state, const QString &tool, const QJsonObject &arguments)
{
    const QStringList parts = state.split(QLatin1Char('.'));
    if (parts.size() != 3 || parts.at(0) != QStringLiteral("v1")) {
        return false;
    }
    bool ok = false;
    const qint64 expiresAtMs = parts.at(1).toLongLong(&ok);
    if (!ok || expiresAtMs <= QDateTime::currentMSecsSinceEpoch()) {
        return false;
    }
    const QByteArray binding = requestStateBinding(tool, arguments, expiresAtMs);
    const QByteArray expected = QMessageAuthenticationCode::hash(binding, requestStateSecret(), QCryptographicHash::Sha256);
    // fromHex silently ignores non-hex characters, so validate the
    // exact shape first: 64 lowercase hex chars (SHA-256 MAC).
    const QString macHex = parts.at(2);
    if (macHex.size() != 64) {
        return false;
    }
    for (const QChar c : macHex) {
        if (!((c >= QLatin1Char('0') && c <= QLatin1Char('9')) || (c >= QLatin1Char('a') && c <= QLatin1Char('f')))) {
            return false;
        }
    }
    const QByteArray presented = QByteArray::fromHex(macHex.toLatin1());
    if (presented.size() != expected.size()) {
        return false;
    }
    // Constant-time compare: requestState is a bearer proof of consent.
    quint8 diff = 0;
    for (int i = 0; i < expected.size(); ++i) {
        diff |= static_cast<quint8>(presented.at(i)) ^ static_cast<quint8>(expected.at(i));
    }
    return diff == 0;
}


} // namespace Protocol
} // namespace Mcp
