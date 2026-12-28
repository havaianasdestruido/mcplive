/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QString>

#include <functional>
#include <memory>

namespace Mcp {

class Server;

/**
 * @brief Build a fully-registered MCP server (all read + write tools).
 *
 * Shared by the headless entry point (mcpheadless.cpp) and the live GUI
 * server (mcpgui.cpp) so both expose exactly the same tool surface over
 * the same document/undo stack. One Server per client/transport: legacy
 * negotiated state is never shared between connections.
 *
 * @param mode "headless" or "gui", reported by app_status.
 * @param clientCount optional live-client counter for app_status
 *        (GUI mode); when empty, app_status reports clients:1 for the
 *        single stdio/HTTP connection serving the request.
 */
std::unique_ptr<Server> makeMcpServer(const QString &mode, std::function<int()> clientCount = {});

} // namespace Mcp
