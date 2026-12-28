/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "permissions.h"
#include "tools/toolregistry.h"

#include <QHash>
#include <QJsonObject>
#include <QJsonValue>
#include <QObject>
#include <QString>

#include <functional>
#include <optional>

namespace Mcp
{

/**
 * Dual-era MCP server core: JSON-RPC 2.0 dispatch with no dependency on
 * the editor (no Core, no widgets; QtCore only).
 *
 * One instance serves one client session. It speaks the modern stateless
 * revision (2026-07-28, version declared per request in params._meta,
 * server/discover instead of a handshake) and the legacy revisions
 * (2025-11-25 / 2025-06-18 / 2025-03-26, initialize handshake). Modern
 * result fields (resultType, ttlMs, cacheScope) are emitted only when the
 * request declares the modern revision.
 *
 * Tools and resources live in the owned ToolRegistry: the host registers
 * the editor tools there before serving (app_status is pre-registered by
 * the server itself). Dispatch covers tools/list + tools/call (with
 * cursor pagination), resources/list + resources/read +
 * resources/templates/list, prompts/list, completion/complete and
 * logging/setLevel. There are no prompts or resource templates yet, so
 * those lists are honestly empty and completion returns no values.
 *
 * Transports own framing and parsing: they hand over one parsed message at
 * a time and write back the returned response, if any. Parse errors
 * (-32700) therefore belong to the transport, not to this class.
 *
 * Threading: not thread-safe. Call handleMessage() from one thread at a
 * time (the integration serializes calls on the main thread).
 */
class Server : public QObject
{
    Q_OBJECT
public:
    explicit Server(QObject *parent = nullptr);

    /**
     * Processes one parsed JSON-RPC message.
     * Returns the response object, or std::nullopt for notifications,
     * which never get a response.
     */
    std::optional<QJsonObject> handleMessage(const QJsonObject &message);

    /**
     * Registry holding every tool/resource this server exposes. The host
     * registers editor tools here before serving; app_status is already
     * present. Registering after serving started is safe on the serving
     * thread, but clients only learn about it on their next list call
     * (listChanged notifications are not sent).
     */
    ToolRegistry &registry();
    const ToolRegistry &registry() const;

    /**
     * Optional provider for the app_status tool, so the protocol layer
     * stays decoupled from the editor. The returned object is overlaid on
     * the default status (provider fields win); name/version/mode are
     * always present in the result. Pass an empty function to clear it.
     * The provider runs on the caller's thread and must not block and
     * must not throw (the app builds with -fno-exceptions).
     */
    void setAppStatusProvider(std::function<QJsonObject()> provider);

    /** Level last set via logging/setLevel ("info" until changed). */
    QString logLevel() const;

    /**
     * Legacy elicitation transport (Phase 3). When a legacy client
     * declared the elicitation capability in initialize and a handler
     * is installed, destructive tool calls without a confirm_token ask
     * the user via a server->client elicitation/create request instead
     * of minting a token. The handler receives the full request message
     * and must deliver it to the client (transport sendMessage) and
     * wait up to @p timeoutMs for the response, pumping incoming
     * messages through handleMessage() meanwhile (responses are stored
     * for takePendingResponse(); other requests dispatch normally).
     * Return the client's response message, or std::nullopt on
     * timeout/disconnect -- the confirmation then falls back to the
     * Phase 2 confirm_token flow. Without a handler, elicitation is
     * never attempted. Modern clients use MRTR instead and need no
     * handler. MCPLIVE_MCP_ELICITATION=off disables both eras.
     */
    using ElicitationHandler = std::function<std::optional<QJsonObject>(const QJsonObject &request, int timeoutMs)>;
    void setElicitationHandler(ElicitationHandler handler);

    /** True when this session's client declared elicitation support
     * (legacy: initialize capabilities; modern: per-request _meta,
     * so this reflects the last modern request seen). */
    bool clientSupportsElicitation() const;

    /** Notifications client id (Phase 3, Mcp::Notifications): the host
     * registers this session's bidirectional channel via
     * Notifications::registerClient(send) and passes the id here so
     * resources/subscribe|unsubscribe and subscriptions/listen dispatch
     * to the right client. 0 (default) = unregistered; those methods
     * then answer -32601 explicitly instead of dropping notifications. */
    void setNotificationsClientId(quint64 clientId);

    /** Response previously received for a server->client request id
     * (see setElicitationHandler), removed from the pending table. */
    std::optional<QJsonObject> takePendingResponse(const QJsonValue &id);

private:
    // Builds the app_status payload for the request being dispatched.
    QJsonObject appStatus() const;
    // Legacy elicitation round-trip for one destructive call; the
    // ConfirmationHook installed around tools/call dispatch.
    ConfirmationOutcome confirmViaElicitation(const QString &tool, const QJsonObject &args, const QJsonObject &summary);

    ToolRegistry m_registry;
    std::function<QJsonObject()> m_appStatusProvider;
    // Legacy revision negotiated in initialize; empty until then. Modern
    // requests carry their version per request and do not touch this.
    QString m_negotiatedProtocolVersion;
    // Version declared in _meta by the request currently being dispatched;
    // only meaningful while handleMessage() runs (tool handlers get no
    // request context, so app_status reads it from here).
    QString m_currentRequestedVersion;
    QString m_logLevel = QStringLiteral("info");
    bool m_initialized = false;
    // Legacy client capabilities from initialize (elicitation gate).
    QJsonObject m_clientCapabilities;
    ElicitationHandler m_elicitationHandler;
    // Responses to server->client requests, keyed by serialized id,
    // awaiting takePendingResponse(). Bounded; see handleMessage().
    QHash<QString, QJsonObject> m_pendingResponses;
    quint64 m_nextServerRequestId = 1;
    // Reentrancy guard: while an elicitation wait pumps messages, a
    // nested destructive call must not start a second elicitation.
    bool m_elicitationInFlight = false;
    quint64 m_notificationsClientId = 0;
};

} // namespace Mcp
