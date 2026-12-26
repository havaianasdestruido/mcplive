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

} // namespace Mcp
