/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

namespace Mcp {

/**
 * @brief Redirect all Qt log output (qDebug/qInfo/qWarning/qCritical/qFatal)
 * to stderr.
 *
 * In MCP stdio mode stdout is the protocol channel: a single stray log line
 * on stdout desynchronizes the client. Install this before any other
 * initialization (Core, MLT, GUI) so early warnings are captured too.
 *
 * Idempotent: only the first call installs the handler. This covers Qt
 * logging only; MLT/FFmpeg logging has its own controls and must be pointed
 * at stderr (or silenced) by the caller during startup.
 */
void installStderrLogRedirect();

/**
 * @brief Reserve the real stdout for MCP and point fd 1 at stderr (POSIX).
 *
 * Qt logging is not the only stdout polluter: MLT/FFmpeg print directly
 * (the avformat format/codec query dumps YAML to stdout, discovered when
 * the render-presets tool first ran). Duplicating the original stdout and
 * dup2()ing stderr over fd 1 makes every stray printf in any library land
 * in the log instead of the protocol channel. Returns the reserved fd to
 * hand to StdioTransport::setOutputFd(), or -1 on Windows/failure (caller
 * then keeps plain stdout). Call once, before Core/MLT initialization.
 */
int reserveStdoutForMcp();

} // namespace Mcp
