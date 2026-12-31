/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "tools/toolregistry.h"

#include <QJsonObject>
#include <QString>

#include <functional>
#include <optional>

namespace Mcp
{

/**
 * Permission gate for MCP tool calls (PLAN.md section 8).
 *
 * Modes, from the MCPLIVE_MCP_PERMISSIONS environment variable
 * ("read-only" | "edit" | "full"; default "edit", the headless default.
 * An unrecognized value fails closed to ReadOnly and logs a warning):
 *
 * - ReadOnly: read tools only. Every mutation is refused, dry_run
 *   included, so the client learns the mode immediately instead of
 *   planning an edit the session may never apply.
 * - Edit: mutations allowed; file paths must stay inside the allowed
 *   roots; destructive operations need a confirm_token.
 * - Full: like Edit, plus paths outside the allowed roots are allowed.
 *   Destructive operations still need a confirm_token: "full" widens
 *   the filesystem reach, it does not waive confirmation.
 *
 * Allowed roots come from MCPLIVE_MCP_ROOTS (a list separated by the
 * platform path-list separator, ':' on POSIX). MCPLIVE_MCP_READ_ROOTS /
 * MCPLIVE_MCP_WRITE_ROOTS override it per direction when set. When no
 * roots are configured at all, the default is the process working
 * directory plus the user's home directory -- the headless server is
 * launched by the client from the project area, and home covers the
 * usual media locations, while system paths stay out of reach.
 *
 * Destructive confirmation flow (no elicitation needed): calling a
 * destructive operation without a confirm_token fails with a
 * ToolResult error whose structured payload carries
 * {code: "confirmation_required", confirm_token, summary,
 * expires_in_seconds}. The token is single-use, expires after
 * MCPLIVE_MCP_CONFIRM_TTL_SECONDS (default 300), and is bound to the
 * tool plus the exact arguments (minus confirm_token itself): the
 * client shows the summary, then repeats the identical call with
 * confirm_token added. Changing any argument invalidates the token.
 * issueConfirmToken() is the same mechanism for a tool that wants to
 * issue a token against its own summary (e.g. from a dry_run plan);
 * such tokens are bound to the tool only, so prefer the automatic
 * argument-bound flow where possible.
 *
 * Audit: auditLog() writes one compact JSON line per call to stderr
 * (which never pollutes the stdio protocol channel) and, when
 * MCPLIVE_MCP_AUDIT_LOG names a file, appends the same line there.
 * Argument values under keys that look like credentials are redacted
 * and long strings truncated; the log is a record of what was asked,
 * not a copy of the payload.
 *
 * Threading: like the rest of src/mcp/, calls are expected on the main
 * thread; internal state is mutex-guarded anyway.
 */
enum class PermissionMode { ReadOnly, Edit, Full };

PermissionMode permissionMode();
void setPermissionModeOverride(std::optional<PermissionMode> mode);
// True while a destructive call the user just approved via elicitation
// executes, so inner confirmation gates (discard unsaved changes,
// overwrite) do not ask a second time for the same approval.
bool elicitationConfirmedForCurrentCall();
void setElicitationConfirmedForCurrentCall(bool confirmed);
QString permissionModeName(PermissionMode mode);

// Gate one tool call. Returns true when the call may proceed; on false
// @p error holds an actionable ToolResult (permission_denied,
// outside_allowed_roots or confirmation_required) for the client.
// Known read tools/actions pass in every mode; unknown tools fail
// closed in ReadOnly. Path-looking arguments are checked against the
// allowed roots here so a tool that forgets still cannot escape them.
bool checkPermission(const QString &tool, const QJsonObject &args, ToolResult &error);

// True when @p path (canonicalized, symlinks of existing ancestors
// resolved, relative paths taken from the working directory) is inside
// the allowed roots for reading (@p write false) or writing. URLs and
// empty paths are never allowed. Full mode allows any local path.
bool pathAllowed(const QString &path, bool write);

// Atomically move a fully-written temp file (same directory) onto
// @p destPath without following a final-component symlink: with
// @p overwrite false the commit is an exclusive hard link, so a file
// (or symlink) created after the caller's exists() check is never
// truncated; with true it is a rename, which replaces the link
// itself rather than its target. Refuses when dest is a symlink or a
// non-regular file. On failure the temp file is removed and @p error
// explains why. (Parent-directory swaps remain a residual TOCTOU:
// the temp file is created in the destination directory, so a swapped
// parent redirects both temp and dest together.)
bool commitTempFile(const QString &tempPath, const QString &destPath, bool overwrite, QString &error);

// Issue a single-use confirm token for a destructive @p tool call,
// bound to the tool and expiring like the automatic flow. @p summary
// is kept for the audit log. Returns the token to hand to the client.
QString issueConfirmToken(const QString &tool, const QJsonObject &summary);

// Argument-bound variant for tools whose confirmation depends on the
// call content rather than destructiveness alone (Fase 17
// media_download: unknown/paid license). The token is single-use,
// expires like the automatic flow, and consumeBoundConfirmToken()
// refuses it when any argument besides confirm_token changed.
// @p summary is kept for the audit log and shown to the user.
QString issueBoundConfirmToken(const QString &tool, const QJsonObject &args, const QJsonObject &summary);
bool consumeBoundConfirmToken(const QString &token, const QString &tool, const QJsonObject &args, QString &reason);
// Clear the per-dispatch record of a centrally consumed confirm_token.
// The Server calls this around every tools/call dispatch so the
// idempotence window cannot leak into the next client's call.
void clearConsumedConfirmTokenForCurrentCall();

// Append one audit record for a finished (or refused) tool call.
void auditLog(const QString &tool, const QJsonObject &args, bool ok);

// --- Elicitation hook (Phase 3) ------------------------------------------
// When the client declared the elicitation capability, the Server
// installs a confirmation hook for the duration of one tools/call
// dispatch (dispatch is serial on the main thread). checkPermission
// consults it for destructive calls that carry no confirm_token:
// Confirmed lets the call proceed, Declined refuses it with
// confirmation_declined (no token is minted -- the user said no), and
// Unavailable falls back to the Phase 2 confirm_token flow unchanged.
// A presented confirm_token always takes the token path, hook or not.
enum class ConfirmationOutcome { Confirmed, Declined, Unavailable };
using ConfirmationHook = std::function<ConfirmationOutcome(const QString &tool, const QJsonObject &args, const QJsonObject &summary)>;
void setConfirmationHook(ConfirmationHook hook);
// Current hook, so a nested dispatch can save/restore instead of
// clearing an outer client's hook (multi-agent elicitation pump).
ConfirmationHook currentConfirmationHook();
// Drop every outstanding confirm_token (server stop / session end):
// tokens are process-global, so they must not outlive the session
// that was shown the summary.
void invalidateConfirmTokens();

// True when this call is destructive and would need confirmation
// (destructive classification, no confirm_token presented, mode allows
// mutations at all). The modern MRTR path in the Server uses this to
// decide whether to answer input_required instead of executing.
bool confirmationWouldBeRequired(const QString &tool, const QJsonObject &args);

// Redacted argument summary shown to the user for confirmation (same
// summarization as the audit log and the confirm_token flow).
QJsonObject confirmationSummary(const QJsonObject &args);

} // namespace Mcp
