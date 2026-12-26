/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QString>

namespace Mcp {

/**
 * @brief Run the MCP server headless over stdio (the `--mcp` mode).
 *
 * Bootstraps the Kdenlive core without GUI (same pattern as `--render` /
 * `--verify-file`), optionally opens @p projectPath, then serves JSON-RPC
 * on stdin/stdout until the client disconnects (EOF on stdin).
 *
 * The QApplication must already exist (created by main()); this function
 * runs its event loop and cleans the core up before returning.
 *
 * @param projectPath Project file to open, or empty to start with no
 *                    document open.
 * @return Process exit code (EXIT_SUCCESS / EXIT_FAILURE).
 */
int runHeadless(const QString &projectPath);

} // namespace Mcp
