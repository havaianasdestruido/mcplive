/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>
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
     * Optional provider for the app_status tool, so the protocol layer
     * stays decoupled from the editor. The returned object is overlaid on
     * the default status (provider fields win); name/version/mode are
     * always present in the result. Pass an empty function to clear it.
     * The provider runs on the caller's thread and must not block.
     */
    void setAppStatusProvider(std::function<QJsonObject()> provider);

private:
    std::function<QJsonObject()> m_appStatusProvider;
    // Legacy revision negotiated in initialize; empty until then. Modern
    // requests carry their version per request and do not touch this.
    QString m_negotiatedProtocolVersion;
    bool m_initialized = false;
};

} // namespace Mcp
