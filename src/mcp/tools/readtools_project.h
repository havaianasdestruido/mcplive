/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "mcp/tools/toolregistry.h"

namespace Mcp {

/** @brief Register the read-only project/sequences/bin tools and resources.
 *
 * Tools: `project` (action info|settings), `sequences` (action list|get),
 * `bin_list` (paginated). Resources: `mcplive://project/info`,
 * `mcplive://sequences`.
 *
 * All handlers are pure reads: they never mutate the document, never mark
 * it modified and never create timelines/bin items. They must be called on
 * the GUI/main thread (the MCP server serializes tool calls there).
 */
void registerProjectReadTools(ToolRegistry &registry);

/** @brief Phase 1 `project` read handler (info|settings), reused by the
 * Phase 2 write registration which supersedes the tool definition. */
ToolResult projectReadTool(const QJsonObject &args);

} // namespace Mcp
