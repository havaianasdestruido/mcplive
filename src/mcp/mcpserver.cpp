/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcpserver.h"

#include "permissions.h"
#include "prompts.h"
#include "tasks.h"
#include "protocol/protocol.h"
#if __has_include("notifications.h")
#include "notifications.h"
#define MCPLIVE_HAS_NOTIFICATIONS 1
#endif

#include <QByteArray>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QStringList>

#include <cstddef>

namespace
{

// Page size for tools/list, resources/list and prompts/list. The whole
// Phase 1 catalog fits in one page; pagination exists so growth past this
// needs no protocol change.
constexpr std::size_t PageSize = 50;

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

void addModernCacheFields(QJsonObject &result, bool modern, int ttlMs = 300000)
{
    if (!modern) {
        return;
    }
    // Required by the modern revision on discover/list/read results. The
    // catalog can depend on session permissions later, so it is private
    // to this client; resource contents pass ttlMs 0 because they mirror
    // live editor state and must never be served stale.
    result.insert(QStringLiteral("ttlMs"), ttlMs);
    result.insert(QStringLiteral("cacheScope"), QStringLiteral("private"));
}

// Cursors are opaque to clients: base64 of "offset:<n>". Anything else is
// a cursor this server never issued and is rejected, not guessed at.
QString encodeCursor(std::size_t offset)
{
    return QString::fromLatin1(QByteArray("offset:").append(QByteArray::number(static_cast<qulonglong>(offset))).toBase64());
}

bool decodeCursor(const QString &cursor, std::size_t &offset)
{
    const QByteArray decoded = QByteArray::fromBase64(cursor.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    // Canonical form is "offset:<n>"; a bare number is also accepted so
    // clients that fabricate cursors degrade gracefully instead of erroring.
    const QByteArray digits = decoded.startsWith("offset:") ? decoded.mid(7) : decoded;
    bool ok = false;
    const qulonglong value = digits.toULongLong(&ok);
    if (!ok) {
        return false;
    }
    offset = static_cast<std::size_t>(value);
    return true;
}

// Resolves the cursor param of a list request against a list of @p total
// entries. Absent/null/empty cursor means the first page (Phase 0 clients
// already send those). Returns false for malformed or out-of-range
// cursors; on success @p offset is the page start and @p nextCursor the
// cursor for the following page (empty when this page is the last).
bool pageRange(const QJsonObject &params, std::size_t total, std::size_t &offset, QString &nextCursor)
{
    offset = 0;
    nextCursor.clear();
    const QJsonValue cursorValue = params.value(QStringLiteral("cursor"));
    if (!cursorValue.isUndefined() && !cursorValue.isNull()) {
        if (!cursorValue.isString()) {
            return false;
        }
        const QString cursor = cursorValue.toString();
        if (!cursor.isEmpty() && !decodeCursor(cursor, offset)) {
            return false;
        }
    }
    // A cursor past the end (list shrank, or client probed) is an empty
    // final page, not an error; only malformed cursors are invalid.
    if (offset > total) {
        offset = total;
    }
    if (offset + PageSize < total) {
        nextCursor = encodeCursor(offset + PageSize);
    }
    return true;
}

QJsonObject toolDefinitionJson(const Mcp::ToolDef &def)
{
    QJsonObject tool;
    tool.insert(QStringLiteral("name"), def.name);
    if (!def.title.isEmpty()) {
        tool.insert(QStringLiteral("title"), def.title);
    }
    tool.insert(QStringLiteral("description"), def.description);
    tool.insert(QStringLiteral("inputSchema"), def.inputSchema);
    if (!def.outputSchema.isEmpty()) {
        tool.insert(QStringLiteral("outputSchema"), def.outputSchema);
    }
    if (!def.annotations.isEmpty()) {
        tool.insert(QStringLiteral("annotations"), def.annotations);
    }
    return tool;
}

QJsonObject resourceDefinitionJson(const Mcp::ResourceDef &def)
{
    QJsonObject resource;
    resource.insert(QStringLiteral("uri"), def.uri);
    resource.insert(QStringLiteral("name"), def.name);
    if (!def.title.isEmpty()) {
        resource.insert(QStringLiteral("title"), def.title);
    }
    if (!def.description.isEmpty()) {
        resource.insert(QStringLiteral("description"), def.description);
    }
    if (!def.mimeType.isEmpty()) {
        resource.insert(QStringLiteral("mimeType"), def.mimeType);
    }
    return resource;
}

// ToolResult -> tools/call result: text content always (the error message
// or the JSON payload), structuredContent whenever there is a payload,
// isError mirroring the registry result.
QJsonObject toolCallResultJson(const Mcp::ToolResult &toolResult)
{
    QString text;
    if (toolResult.isError && !toolResult.errorText.isEmpty()) {
        text = toolResult.errorText;
    } else {
        text = QString::fromUtf8(QJsonDocument(toolResult.structured).toJson(QJsonDocument::Compact));
    }
    QJsonObject content;
    content.insert(QStringLiteral("type"), QStringLiteral("text"));
    content.insert(QStringLiteral("text"), text);

    QJsonArray contents{content};
    // Phase 5 perception tools return an image: lift it to a real MCP
    // image content block (structuredContent keeps metadata; the base64
    // stays out of the text block to avoid doubling it).
    QString imageData;
    QString imageMime = QStringLiteral("image/png");
    const QJsonObject imageObj = toolResult.structured.value(QStringLiteral("image")).toObject();
    if (!imageObj.isEmpty()) {
        imageData = imageObj.value(QStringLiteral("data")).toString();
        imageMime = imageObj.value(QStringLiteral("mimeType")).toString(imageMime);
    } else if (toolResult.structured.contains(QStringLiteral("image_base64"))) {
        imageData = toolResult.structured.value(QStringLiteral("image_base64")).toString();
        imageMime = toolResult.structured.value(QStringLiteral("mime_type")).toString(imageMime);
    }
    if (!imageData.isEmpty() && !toolResult.isError) {
        QJsonObject image;
        image.insert(QStringLiteral("type"), QStringLiteral("image"));
        image.insert(QStringLiteral("data"), imageData);
        image.insert(QStringLiteral("mimeType"), imageMime);
        contents.append(image);
    }
    QJsonObject result;
    result.insert(QStringLiteral("content"), contents);
    if (!toolResult.structured.isEmpty() || !toolResult.isError) {
        result.insert(QStringLiteral("structuredContent"), toolResult.structured);
    }
    result.insert(QStringLiteral("isError"), toolResult.isError);
    return result;
}

bool elicitationEnabled()
{
    const QString value = qEnvironmentVariable("MCPLIVE_MCP_ELICITATION").trimmed().toLower();
    return value != QStringLiteral("off") && value != QStringLiteral("token") && value != QStringLiteral("false");
}

int elicitationTimeoutMs()
{
    bool ok = false;
    const int ms = qEnvironmentVariableIntValue("MCPLIVE_MCP_ELICITATION_TIMEOUT_MS", &ok);
    return ok && ms > 0 ? qBound(1000, ms, 600000) : 120000;
}

QString pendingResponseKey(const QJsonValue &id)
{
    return QString::fromUtf8(QJsonDocument(QJsonArray{id}).toJson(QJsonDocument::Compact));
}

QString confirmationMessage(const QString &tool, const QJsonObject &summary)
{
    return QStringLiteral("mcplive wants to run the destructive operation '%1' with arguments %2. "
                          "This cannot be undone by the agent alone (the editor undo history still applies). Approve?")
        .arg(tool, QString::fromUtf8(QJsonDocument(summary).toJson(QJsonDocument::Compact)));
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
    // app_status lives in the registry like every other tool, so list/call
    // have a single code path. The definition (schemas, annotations) is
    // the Phase 0 one, unchanged; only the handler moved.
    const QJsonObject definition = Protocol::appStatusToolDefinition();
    ToolDef def;
    def.name = definition.value(QStringLiteral("name")).toString();
    def.title = definition.value(QStringLiteral("title")).toString();
    def.description = definition.value(QStringLiteral("description")).toString();
    def.inputSchema = definition.value(QStringLiteral("inputSchema")).toObject();
    def.outputSchema = definition.value(QStringLiteral("outputSchema")).toObject();
    def.annotations = definition.value(QStringLiteral("annotations")).toObject();
    def.handler = [this](const QJsonObject &) { return ToolResult::ok(appStatus()); };
    m_registry.addTool(def);
}

ToolRegistry &Server::registry()
{
    return m_registry;
}

const ToolRegistry &Server::registry() const
{
    return m_registry;
}

void Server::setAppStatusProvider(std::function<QJsonObject()> provider)
{
    m_appStatusProvider = provider;
}

QString Server::logLevel() const
{
    return m_logLevel;
}

void Server::setElicitationHandler(ElicitationHandler handler)
{
    m_elicitationHandler = std::move(handler);
}

void Server::setNotificationsClientId(quint64 clientId)
{
    m_notificationsClientId = clientId;
}

bool Server::clientSupportsElicitation() const
{
    return Protocol::clientDeclaresElicitation(m_clientCapabilities);
}

std::optional<QJsonObject> Server::takePendingResponse(const QJsonValue &id)
{
    const auto it = m_pendingResponses.find(pendingResponseKey(id));
    if (it == m_pendingResponses.end()) {
        return std::nullopt;
    }
    const QJsonObject response = it.value();
    m_pendingResponses.erase(it);
    return response;
}

ConfirmationOutcome Server::confirmViaElicitation(const QString &tool, const QJsonObject &args, const QJsonObject &summary)
{
    Q_UNUSED(args);
    if (!m_elicitationHandler || m_elicitationInFlight) {
        return ConfirmationOutcome::Unavailable;
    }
    const QString id = QStringLiteral("mcplive-elicit-%1").arg(m_nextServerRequestId++);
    const QJsonObject request = Protocol::makeElicitationCreateRequest(id, confirmationMessage(tool, summary), summary);
    m_elicitationInFlight = true;
    std::optional<QJsonObject> response = m_elicitationHandler(request, elicitationTimeoutMs());
    m_elicitationInFlight = false;
    if (!response.has_value()) {
        // The handler may have pumped the response through
        // handleMessage() and left it in the pending table.
        response = takePendingResponse(id);
    }
    if (!response.has_value()) {
        qInfo("mcplive MCP: elicitation for '%s' timed out or disconnected; falling back to confirm_token",
              qPrintable(tool));
        return ConfirmationOutcome::Unavailable;
    }
    if (response->value(QStringLiteral("id")).toString() != id) {
        qWarning("mcplive MCP: elicitation response id mismatch for '%s'; falling back to confirm_token",
                 qPrintable(tool));
        return ConfirmationOutcome::Unavailable;
    }
    if (response->contains(QStringLiteral("error"))) {
        qInfo("mcplive MCP: client refused elicitation for '%s'; falling back to confirm_token", qPrintable(tool));
        return ConfirmationOutcome::Unavailable;
    }
    const QJsonValue result = response->value(QStringLiteral("result"));
    if (!result.isObject()) {
        return ConfirmationOutcome::Unavailable;
    }
    switch (Protocol::parseElicitationResult(result.toObject())) {
    case Protocol::ElicitationOutcome::Confirmed:
        return ConfirmationOutcome::Confirmed;
    case Protocol::ElicitationOutcome::Declined:
        return ConfirmationOutcome::Declined;
    case Protocol::ElicitationOutcome::Unavailable:
        return ConfirmationOutcome::Unavailable;
    }
    return ConfirmationOutcome::Unavailable;
}

QJsonObject Server::appStatus() const
{
    const QString effectiveVersion = !m_currentRequestedVersion.isEmpty() ? m_currentRequestedVersion : m_negotiatedProtocolVersion;
    QJsonObject status = Protocol::defaultAppStatus(effectiveVersion, m_initialized);
    if (m_appStatusProvider) {
        // The app builds with -fno-exceptions, so the provider must not
        // throw; there is no try/catch to hide behind here.
        const QJsonObject provided = m_appStatusProvider();
        for (auto it = provided.constBegin(); it != provided.constEnd(); ++it) {
            status.insert(it.key(), it.value());
        }
    }
    // The output schema promises name/version/mode as strings whatever
    // the provider did; protocol fields are the server's to state.
    if (!status.value(QStringLiteral("name")).isString()) {
        status.insert(QStringLiteral("name"), Protocol::serverName());
    }
    if (!status.value(QStringLiteral("version")).isString()) {
        status.insert(QStringLiteral("version"), Protocol::serverVersion());
    }
    if (!status.value(QStringLiteral("mode")).isString()) {
        status.insert(QStringLiteral("mode"), QStringLiteral("unknown"));
    }
    if (!effectiveVersion.isEmpty()) {
        status.insert(QStringLiteral("protocolVersion"), effectiveVersion);
    }
    status.insert(QStringLiteral("initialized"), m_initialized);
    return status;
}

std::optional<QJsonObject> Server::handleMessage(const QJsonObject &message)
{
    using namespace Protocol;

    const bool hasId = message.contains(QStringLiteral("id"));
    const QJsonValue id = hasId ? message.value(QStringLiteral("id")) : QJsonValue(QJsonValue::Null);
    const QJsonValue jsonrpc = message.value(QStringLiteral("jsonrpc"));
    const QJsonValue methodValue = message.value(QStringLiteral("method"));

    // Responses to server->client requests (legacy elicitation/create)
    // carry an id and result/error but no method. Correlate by id into
    // the pending table for the elicitation wait; never answer them.
    if (jsonrpc.isString() && jsonrpc.toString() == QStringLiteral("2.0") && !methodValue.isString() && hasId
        && isValidId(id)
        && (message.contains(QStringLiteral("result")) != message.contains(QStringLiteral("error")))) {
        if (m_pendingResponses.size() >= 64) {
            m_pendingResponses.erase(m_pendingResponses.begin());
        }
        m_pendingResponses.insert(pendingResponseKey(id), message);
        return std::nullopt;
    }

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
        } else if (method == QStringLiteral("notifications/cancelled")) {
            // Dispatch is synchronous on the serving thread, so there is
            // never an in-flight request to abort yet; real cancellation
            // arrives with async tools (Phase 2+). Log and move on.
            QJsonObject params;
            QString requestId;
            QString reason;
            if (paramsAsObject(message, params)) {
                const QJsonValue requestIdValue = params.value(QStringLiteral("requestId"));
                if (requestIdValue.isString()) {
                    requestId = requestIdValue.toString();
                } else if (requestIdValue.isDouble()) {
                    requestId = QString::number(requestIdValue.toDouble(), 'g', 17);
                }
                reason = params.value(QStringLiteral("reason")).toString();
            }
#ifdef MCPLIVE_HAS_NOTIFICATIONS
            if (Notifications::handleCancelled(m_notificationsClientId, message)) {
                return std::nullopt; // ended a subscriptions/listen
            }
#endif
            qInfo("mcplive MCP: notifications/cancelled for request %s (%s); nothing in flight to cancel",
                  qPrintable(requestId.isEmpty() ? QStringLiteral("<unknown>") : requestId),
                  qPrintable(reason.isEmpty() ? QStringLiteral("no reason given") : reason));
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
        m_clientCapabilities = capabilitiesValue.isObject() ? capabilitiesValue.toObject() : QJsonObject();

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
        result.insert(QStringLiteral("capabilities"), serverCapabilities(modern));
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
        const std::vector<ToolDef> &tools = m_registry.tools();
        std::size_t offset = 0;
        QString nextCursor;
        if (!pageRange(params, tools.size(), offset, nextCursor)) {
            return makeErrorResponse(id, ErrorInvalidParams, QStringLiteral("Invalid params: unknown cursor."));
        }
        QJsonArray page;
        for (std::size_t i = offset; i < tools.size() && i < offset + PageSize; ++i) {
            page.append(toolDefinitionJson(tools[i]));
        }
        QJsonObject result;
        result.insert(QStringLiteral("tools"), page);
        if (!nextCursor.isEmpty()) {
            result.insert(QStringLiteral("nextCursor"), nextCursor);
        }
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
        QJsonObject arguments;
        const QJsonValue argumentsValue = params.value(QStringLiteral("arguments"));
        if (!argumentsValue.isUndefined() && !argumentsValue.isNull()) {
            if (!argumentsValue.isObject()) {
                return makeErrorResponse(id, ErrorInvalidParams,
                                         QStringLiteral("Invalid params: arguments must be an object."));
            }
            arguments = argumentsValue.toObject();
        }
        // Modern MRTR confirmation: a destructive call from a client
        // that declared elicitation is answered input_required instead
        // of executing; the client retries with inputResponses +
        // requestState. Without the capability (or with
        // MCPLIVE_MCP_ELICITATION=off) the confirm_token flow inside
        // checkPermission is untouched.
        if (modern && elicitationEnabled() && clientDeclaresElicitation(modernClientCapabilities(message))
            && m_registry.findTool(name) != nullptr && confirmationWouldBeRequired(name, arguments)) {
            const QJsonObject summary = confirmationSummary(arguments);
            const QJsonValue inputResponsesValue = params.value(QStringLiteral("inputResponses"));
            const QJsonObject inputResponses = inputResponsesValue.isObject() ? inputResponsesValue.toObject() : QJsonObject();
            if (inputResponses.contains(confirmationInputKey())) {
                const QString state = params.value(QStringLiteral("requestState")).toString();
                if (!verifyRequestState(state, name, arguments)) {
                    return makeErrorResponse(id, ErrorInvalidParams,
                                             QStringLiteral("Invalid params: requestState is missing, expired or does "
                                                            "not match this call. Re-issue the destructive call "
                                                            "without inputResponses to start confirmation again."));
                }
                const QJsonValue answer = inputResponses.value(confirmationInputKey());
                const ElicitationOutcome outcome =
                    answer.isObject() ? parseElicitationResult(answer.toObject()) : ElicitationOutcome::Unavailable;
                if (outcome == ElicitationOutcome::Declined) {
                    QJsonObject structured;
                    structured.insert(QStringLiteral("code"), QStringLiteral("confirmation_declined"));
                    structured.insert(QStringLiteral("confirmation_declined"), true);
                    structured.insert(QStringLiteral("tool"), name);
                    structured.insert(QStringLiteral("summary"), summary);
                    return makeResultResponse(
                        id,
                        toolCallResultJson(ToolResult::error(
                            QStringLiteral("Confirmation declined: the user did not approve the destructive '%1' "
                                           "operation, so nothing was changed. Do not retry without the user "
                                           "asking for it again.")
                                .arg(name),
                            structured)),
                        modern);
                }
                if (outcome == ElicitationOutcome::Confirmed) {
                    // Consent proven by the verified requestState; hand
                    // the gate a tool-bound token so the rest of the
                    // permission flow (paths, audit) runs unchanged.
                    arguments.insert(QStringLiteral("confirm_token"), issueConfirmToken(name, summary));
                } else {
                    // Malformed answer: re-request rather than guess.
                    return makeResultResponse(id,
                                              makeInputRequiredResult(confirmationMessage(name, summary), summary,
                                                                      mintRequestState(name, arguments)),
                                              modern);
                }
            } else {
                return makeResultResponse(id,
                                          makeInputRequiredResult(confirmationMessage(name, summary), summary,
                                                                  mintRequestState(name, arguments)),
                                          modern);
            }
        }

        // Argument validation is the registry's job and comes back as an
        // isError tool result the model can read and self-correct; only
        // an unknown tool is a protocol error.
        m_currentRequestedVersion = requestedVersion;
        // Legacy elicitation: install the confirmation hook for this
        // dispatch only. Dispatch is serial on the main thread, so the
        // process-wide hook cannot leak into another client's call
        // except through the elicitation wait's message pumping, which
        // m_elicitationInFlight guards.
        const bool legacyElicitation = !modern && elicitationEnabled() && m_elicitationHandler
            && clientDeclaresElicitation(m_clientCapabilities) && !m_elicitationInFlight;
        if (legacyElicitation) {
            setConfirmationHook([this](const QString &tool, const QJsonObject &args, const QJsonObject &summary) {
                return confirmViaElicitation(tool, args, summary);
            });
        }
        const std::optional<ToolResult> toolResult = m_registry.callTool(name, arguments);
        if (legacyElicitation) {
            setConfirmationHook(ConfirmationHook());
        }
        m_currentRequestedVersion.clear();
        if (!toolResult.has_value()) {
            QJsonObject data;
            data.insert(QStringLiteral("name"), name);
            return makeErrorResponse(id, ErrorInvalidParams, QStringLiteral("Unknown tool: %1").arg(name), data);
        }
        // Phase 6 progress: if the client sent _meta.progressToken and
        // the call started a task (structuredContent.task_id/taskId),
        // bind them so job progress pushes notifications/progress.
        {
            const QJsonValue token =
                params.value(QStringLiteral("_meta")).toObject().value(QStringLiteral("progressToken"));
            QString taskId = toolResult->structured.value(QStringLiteral("task_id")).toString();
            if (taskId.isEmpty()) {
                taskId = toolResult->structured.value(QStringLiteral("taskId")).toString();
            }
            if (!taskId.isEmpty() && (token.isString() || token.isDouble())) {
                Tasks::bindProgressToken(taskId, token);
            }
        }
        return makeResultResponse(id, toolCallResultJson(*toolResult), modern);
    }

    if (method == QStringLiteral("resources/list")) {
        const std::vector<ResourceDef> &resources = m_registry.resources();
        std::size_t offset = 0;
        QString nextCursor;
        if (!pageRange(params, resources.size(), offset, nextCursor)) {
            return makeErrorResponse(id, ErrorInvalidParams, QStringLiteral("Invalid params: unknown cursor."));
        }
        QJsonArray page;
        for (std::size_t i = offset; i < resources.size() && i < offset + PageSize; ++i) {
            page.append(resourceDefinitionJson(resources[i]));
        }
        QJsonObject result;
        result.insert(QStringLiteral("resources"), page);
        if (!nextCursor.isEmpty()) {
            result.insert(QStringLiteral("nextCursor"), nextCursor);
        }
        addModernCacheFields(result, modern);
        return makeResultResponse(id, result, modern);
    }

    if (method == QStringLiteral("resources/templates/list")) {
        const std::vector<ResourceTemplateDef> &templates = m_registry.resourceTemplates();
        std::size_t offset = 0;
        QString nextCursor;
        if (!pageRange(params, templates.size(), offset, nextCursor)) {
            return makeErrorResponse(id, ErrorInvalidParams, QStringLiteral("Invalid params: unknown cursor."));
        }
        QJsonArray page;
        for (std::size_t i = offset; i < templates.size() && i < offset + PageSize; ++i) {
            page.append(templates[i].definition);
        }
        QJsonObject result;
        result.insert(QStringLiteral("resourceTemplates"), page);
        if (!nextCursor.isEmpty()) {
            result.insert(QStringLiteral("nextCursor"), nextCursor);
        }
        addModernCacheFields(result, modern);
        return makeResultResponse(id, result, modern);
    }

    if (method == QStringLiteral("resources/read")) {
        const QJsonValue uriValue = params.value(QStringLiteral("uri"));
        if (!uriValue.isString() || uriValue.toString().isEmpty()) {
            return makeErrorResponse(id, ErrorInvalidParams,
                                     QStringLiteral("Invalid params: resources/read requires a string uri."));
        }
        const QString uri = uriValue.toString();
        const ResourceDef *def = m_registry.findResource(uri);
        if (def == nullptr) {
            // Templated resources (Phase 7 frame resource): blob contents.
            const ResourceTemplateDef *tmpl = m_registry.findResourceTemplate(uri);
            if (tmpl != nullptr && tmpl->read) {
                const ToolResult readResult = tmpl->read(uri);
                if (readResult.isError) {
                    QJsonObject data;
                    data.insert(QStringLiteral("uri"), uri);
                    return makeErrorResponse(id, ErrorInternal,
                                             readResult.errorText.isEmpty() ? QStringLiteral("Failed to read resource: %1").arg(uri)
                                                                            : readResult.errorText,
                                             data);
                }
                QJsonObject content;
                content.insert(QStringLiteral("uri"), uri);
                content.insert(QStringLiteral("mimeType"),
                               readResult.structured.value(QStringLiteral("mimeType")).toString(QStringLiteral("application/octet-stream")));
                if (readResult.structured.contains(QStringLiteral("blob"))) {
                    content.insert(QStringLiteral("blob"), readResult.structured.value(QStringLiteral("blob")));
                } else {
                    content.insert(QStringLiteral("text"),
                                   QString::fromUtf8(QJsonDocument(readResult.structured).toJson(QJsonDocument::Compact)));
                }
                QJsonObject result;
                result.insert(QStringLiteral("contents"), QJsonArray{content});
                addModernCacheFields(result, modern, 0);
                return makeResultResponse(id, result, modern);
            }
        }
        if (def == nullptr || !def->read) {
            QJsonObject data;
            data.insert(QStringLiteral("uri"), uri);
            return makeErrorResponse(id, modern ? ErrorInvalidParams : ErrorResourceNotFound,
                                     QStringLiteral("Resource not found: %1. Call resources/list for the available URIs.").arg(uri), data);
        }
        const ToolResult readResult = def->read();
        if (readResult.isError) {
            // A failed read is a protocol-level error (resources have no
            // isError result shape); keep the actionable message.
            QJsonObject data;
            data.insert(QStringLiteral("uri"), uri);
            return makeErrorResponse(id, ErrorInternal,
                                     readResult.errorText.isEmpty() ? QStringLiteral("Failed to read resource: %1").arg(uri)
                                                                    : readResult.errorText,
                                     data);
        }
        QJsonObject content;
        content.insert(QStringLiteral("uri"), uri);
        content.insert(QStringLiteral("mimeType"),
                       def->mimeType.isEmpty() ? QStringLiteral("application/json") : def->mimeType);
        content.insert(QStringLiteral("text"),
                       QString::fromUtf8(QJsonDocument(readResult.structured).toJson(QJsonDocument::Compact)));
        QJsonObject result;
        result.insert(QStringLiteral("contents"), QJsonArray{content});
        addModernCacheFields(result, modern, 0);
        return makeResultResponse(id, result, modern);
    }

    if (method == QStringLiteral("prompts/list")) {
        const std::vector<PromptDef> &prompts = allPrompts();
        std::size_t offset = 0;
        QString nextCursor;
        if (!pageRange(params, prompts.size(), offset, nextCursor)) {
            return makeErrorResponse(id, ErrorInvalidParams, QStringLiteral("Invalid params: unknown cursor."));
        }
        QJsonArray page;
        for (std::size_t i = offset; i < prompts.size() && i < offset + PageSize; ++i) {
            page.append(promptDefinitionJson(prompts[i]));
        }
        QJsonObject result;
        result.insert(QStringLiteral("prompts"), page);
        if (!nextCursor.isEmpty()) {
            result.insert(QStringLiteral("nextCursor"), nextCursor);
        }
        addModernCacheFields(result, modern);
        return makeResultResponse(id, result, modern);
    }

    if (method == QStringLiteral("prompts/get")) {
        const QJsonValue nameValue = params.value(QStringLiteral("name"));
        if (!nameValue.isString() || nameValue.toString().isEmpty()) {
            return makeErrorResponse(id, ErrorInvalidParams,
                                     QStringLiteral("Invalid params: prompts/get requires a string name. Call prompts/list."));
        }
        QJsonObject arguments;
        const QJsonValue argumentsValue = params.value(QStringLiteral("arguments"));
        if (!argumentsValue.isUndefined() && !argumentsValue.isNull()) {
            if (!argumentsValue.isObject()) {
                return makeErrorResponse(id, ErrorInvalidParams,
                                         QStringLiteral("Invalid params: prompts/get arguments must be an object."));
            }
            arguments = argumentsValue.toObject();
        }
        QJsonObject result;
        QString error;
        if (!promptGetResult(nameValue.toString(), arguments, result, error)) {
            QJsonObject data;
            data.insert(QStringLiteral("name"), nameValue.toString());
            return makeErrorResponse(id, ErrorInvalidParams, error, data);
        }
        addModernCacheFields(result, modern);
        return makeResultResponse(id, result, modern);
    }

    if (method == QStringLiteral("completion/complete")) {
        const QJsonValue refValue = params.value(QStringLiteral("ref"));
        const QJsonValue argumentValue = params.value(QStringLiteral("argument"));
        if (!refValue.isObject() || !argumentValue.isObject()
            || !argumentValue.toObject().value(QStringLiteral("name")).isString()
            || !argumentValue.toObject().value(QStringLiteral("value")).isString()) {
            return makeErrorResponse(id, ErrorInvalidParams,
                                     QStringLiteral("Invalid params: completion/complete requires a ref object and an "
                                                    "argument object with string name and value."));
        }
        // Nothing to complete yet (no prompts, no templated resources);
        // an empty completion is the spec-shaped honest answer.
        QJsonObject completion;
        completion.insert(QStringLiteral("values"), QJsonArray());
        completion.insert(QStringLiteral("total"), 0);
        completion.insert(QStringLiteral("hasMore"), false);
        QJsonObject result;
        result.insert(QStringLiteral("completion"), completion);
        return makeResultResponse(id, result, modern);
    }

    if (method == QStringLiteral("logging/setLevel")) {
        static const QStringList levels = {QStringLiteral("debug"),   QStringLiteral("info"),    QStringLiteral("notice"),
                                           QStringLiteral("warning"), QStringLiteral("error"),   QStringLiteral("critical"),
                                           QStringLiteral("alert"),   QStringLiteral("emergency")};
        const QJsonValue levelValue = params.value(QStringLiteral("level"));
        if (!levelValue.isString() || !levels.contains(levelValue.toString())) {
            return makeErrorResponse(id, ErrorInvalidParams,
                                     QStringLiteral("Invalid params: logging/setLevel requires level to be one of: %1.")
                                         .arg(levels.join(QStringLiteral(", "))));
        }
        // Stored for the host/transports to honor; the server itself does
        // not emit log notifications yet.
        m_logLevel = levelValue.toString();
        return makeResultResponse(id, QJsonObject(), modern);
    }

    if (method.startsWith(QStringLiteral("tasks/"))) {
        // Phase 6 Tasks extension (modern only; legacy gets -32601
        // inside, pointing at the jobs tool).
        if (const std::optional<QJsonObject> taskResponse = Tasks::handleMessage(message, modern)) {
            return taskResponse;
        }
    }

    if (method == QStringLiteral("subscriptions/listen") || method == QStringLiteral("resources/subscribe")
        || method == QStringLiteral("resources/unsubscribe")) {
#ifdef MCPLIVE_HAS_NOTIFICATIONS
        // A5 contract: full message in, full response out (nullopt for
        // an accepted subscriptions/listen, which stays open). Era
        // mismatches and unregistered clients are answered there.
        if (method == QStringLiteral("subscriptions/listen")) {
            return Notifications::handleListen(m_notificationsClientId, message);
        }
        if (method == QStringLiteral("resources/subscribe")) {
            return Notifications::handleSubscribe(m_notificationsClientId, message);
        }
        return Notifications::handleUnsubscribe(m_notificationsClientId, message);
#else
        // notifications.h (A5) not in this build yet: honest stub, the
        // dispatch shape is final. Integration picks the real handler
        // up via __has_include with no further server changes.
        QJsonObject data;
        data.insert(QStringLiteral("method"), method);
        return makeErrorResponse(id, ErrorMethodNotFound,
                                 QStringLiteral("Method not found: %1 (notifications layer not in this build).").arg(method),
                                 data);
#endif
    }

    QJsonObject data;
    data.insert(QStringLiteral("method"), method);
    return makeErrorResponse(id, ErrorMethodNotFound, QStringLiteral("Method not found: %1").arg(method), data);
}

} // namespace Mcp
