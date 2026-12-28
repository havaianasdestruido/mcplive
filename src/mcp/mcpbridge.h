/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

namespace Mcp {

/**
 * @brief stdio <-> GUI bridge (`kdenlive --mcp-bridge`).
 *
 * MCP clients spawn a stdio server process; the live editor is a GUI
 * process that may already be running. This shim is the process the
 * client spawns: it finds the running GUI instance through the discovery
 * file (see discovery.h), authenticates to its local socket, then relays
 * NDJSON bytes between stdin/stdout and the socket without parsing them
 * (the auth handshake is the only line it understands).
 *
 * stdout carries only MCP messages: the real stdout is reserved via
 * reserveStdoutForMcp() and fd 1 is pointed at stderr, so stray library
 * printf()s cannot pollute the channel. All diagnostics go to stderr;
 * the discovery token is never logged.
 *
 * Lifecycle: stdin EOF ends the bridge cleanly (exit 0). No discovery
 * file, a refused/stale socket or a failed auth handshake is a clear
 * stderr error and a non-zero exit -- the bridge never opens a GUI or
 * starts a headless server as a fallback. If the GUI side closes the
 * socket mid-session, the bridge exits non-zero with a message.
 *
 * Requires a QCoreApplication (main() provides a QApplication); runs its
 * event loop until EOF/disconnect and returns the process exit code.
 */
int runBridge();

} // namespace Mcp
