/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

namespace Mcp {

class ToolRegistry;

/**
 * Register the project write tools: `project` (superset: info/settings + lifecycle)
 * (new/open/save/save_as/close) and `snapshot`
 * (create/list/restore/delete). Every mutation runs through
 * runMutation(); destructive paths (overwrite, discard unsaved
 * changes, snapshot restore/delete) require a confirm_token issued
 * by a first call without one. No path ever opens a dialog: missing
 * media, locked projects and overwrite conflicts are reported in
 * the tool result.
 */
void registerProjectWriteTools(ToolRegistry &registry);

} // namespace Mcp
