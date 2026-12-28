/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QString>

#include <optional>

namespace Mcp
{

/**
 * Discovery file for the live-GUI MCP server (Phase 3).
 *
 * When the GUI enables MCP it listens on a QLocalServer and publishes
 * how to reach it in `$XDG_RUNTIME_DIR/mcplive-mcp.json` (fallback:
 * QStandardPaths::RuntimeLocation, then TempLocation), mode 0600:
 *
 *   {"socket":"<QLocalServer name>","token":"<hex>","pid":<int>,"version":1}
 *
 * The bridge (`kdenlive --mcp-bridge`) reads it, connects, and its
 * first NDJSON line is the auth handshake {"mcplive_auth":"<token>"};
 * the server answers {"mcplive_auth":"ok"} or closes. The token is a
 * bearer secret for the local socket: it must never be logged, and the
 * file is written atomically with owner-only permissions before any
 * content lands in it.
 */
struct DiscoveryInfo {
    QString socketName;
    QString token;
    qint64 pid = 0;
};

/** Absolute path of the discovery file (does not create anything). */
QString discoveryFilePath();

/**
 * Atomically write @p info as the discovery file with 0600
 * permissions. Creates the runtime directory if needed. On failure
 * returns false and, when @p error is given, an actionable message
 * (never containing the token).
 */
bool writeDiscoveryFile(const DiscoveryInfo &info, QString *error = nullptr);

/**
 * Read and validate the discovery file. Returns std::nullopt when it
 * is missing, unreadable, malformed, an unsupported version, or has
 * an empty socket/token or non-positive pid. A returned value may
 * still be stale (GUI crashed); check isDiscoveryStale().
 */
std::optional<DiscoveryInfo> readDiscoveryFile();

/**
 * True when the process that published @p info is gone (or the info
 * is implausible), i.e. the file is a leftover from a crashed GUI and
 * connecting would fail. A live pid is not proof the socket answers,
 * only that it is worth trying.
 */
bool isDiscoveryStale(const DiscoveryInfo &info);

/**
 * Remove the discovery file. If it names a different, still-live pid
 * it is left alone (another instance owns it); our own or a stale
 * file is removed.
 */
void removeDiscoveryFile();

/** 64 hex chars (256 bits) from the system CSPRNG. */
QString generateToken();

} // namespace Mcp
