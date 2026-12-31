/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QString>
#include <QtGlobal>

namespace Mcp {

/**
 * Options for the headless MCP server (the `--mcp` / `--mcp-http` modes).
 *
 * Transports:
 * - @c stdio: serve JSON-RPC on stdin/stdout (`--mcp`). EOF on stdin ends
 *   the process, even if HTTP is also running: the stdio client owns the
 *   lifecycle, exactly as in Phase 0.
 * - @c httpEnabled (or @c httpPort != 0): additionally (or, without
 *   @c stdio, exclusively) serve Streamable HTTP on loopback
 *   (`--mcp-http <port>`). @c httpPort 0 with @c httpEnabled means an
 *   ephemeral OS-chosen port, printed on stderr at startup; prefer it
 *   over a fixed port, which can collide or be squatted. The bearer
 *   token (at least 32 characters) comes from the MCPLIVE_MCP_TOKEN
 *   environment variable
 *   (never from argv, where it would leak through the process list); with
 *   no token set the HTTP transport refuses to start and the process exits
 *   with an error instead of coming up unauthenticated. In HTTP-only mode
 *   there is no stdio EOF to end the process, so it runs until SIGINT or
 *   SIGTERM.
 *
 * Each transport gets its own Server instance (its own legacy session
 * state); both expose the same read tools over the same document. All
 * message handling is serialized on the main thread's event loop: one
 * request runs to completion before the next is dispatched, on either
 * transport. There is therefore no preemptive cancellation and no progress
 * reporting in this phase -- `notifications/cancelled` is accepted and
 * ignored by the server core, and a long-running tool simply delays the
 * requests queued behind it (HTTP clients may hit their own timeouts).
 * Real cancellation/progress needs an async tool model (Phase 2+).
 */
struct HeadlessOptions {
    /// Project file to open, or empty to start with no document open.
    /// A non-empty path that does not exist, or that fails to load, is a
    /// hard error: message on stderr, non-zero exit, no server.
    QString projectPath;
    /// Serve over stdin/stdout.
    bool stdio = true;
    /// Serve HTTP on loopback:httpPort; 0 means ephemeral when
    /// httpEnabled is set. A non-zero port implies httpEnabled.
    quint16 httpPort = 0;
    /// Serve HTTP even when httpPort is 0 (ephemeral port).
    bool httpEnabled = false;
};

/**
 * @brief Run the MCP server headless with the given transport options.
 *
 * Bootstraps the Kdenlive core without GUI (same pattern as `--render` /
 * `--verify-file`), optionally opens the project, registers the read tools
 * (project/timeline/media) on each server's tool registry, then serves
 * until the lifecycle condition above ends the event loop.
 *
 * The QApplication must already exist (created by main()); this function
 * runs its event loop and cleans the core up before returning. Log output
 * always goes to stderr, so stdout stays a pure protocol channel in stdio
 * mode (and stays clean in HTTP-only mode too).
 *
 * @return Process exit code (EXIT_SUCCESS / EXIT_FAILURE).
 */
int runHeadless(const HeadlessOptions &options);

/**
 * @brief Phase 0 entry point: stdio only, optional project.
 *
 * Kept so existing callers/tests keep compiling; equivalent to
 * runHeadless(HeadlessOptions{projectPath, true, 0}).
 */
int runHeadless(const QString &projectPath);

} // namespace Mcp
