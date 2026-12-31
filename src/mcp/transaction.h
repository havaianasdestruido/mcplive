/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "mcp/tools/toolregistry.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <functional>

namespace Mcp {

/**
 * @brief Run one write-tool mutation as a single named undo step.
 *
 * Every mutating tool handler must funnel through here instead of touching
 * the document directly. Guarantees, in order:
 *
 *  1. Permission gate (permissions.h checkPermission) — a denied call never
 *     reaches @p fn.
 *  2. Optimistic concurrency: if @p args carries expected_revision it must
 *     match ids.h currentRevision(), otherwise the call fails before any
 *     mutation with an actionable "re-read and retry" error.
 *  3. dry_run: when args["dry_run"] is true, @p fn is called with
 *     dryRun=true and MUST validate and describe the change without
 *     mutating anything (no undo push, no model change). The framework
 *     adds {dry_run:true, revision:<current>} to the result.
 *  4. Real run: @p fn(false) executes inside ONE QUndoStack macro named
 *     @p name, so everything it pushes (model Fun lambdas via
 *     Core::pushUndo and friends) becomes a single undo step in the GUI
 *     history, shared with the user. If @p fn returns an error result —
 *     even after partially mutating — the macro is rolled back with one
 *     undo() and the error gains {rolled_back:true, revision:<current>}.
 *     Contract for @p fn: every mutation must go through the undo stack;
 *     changes made outside it cannot be rolled back.
 *  5. On success the result gains {dry_run:false, revision:<new>} so the
 *     caller can chain expected_revision on the next call.
 *
 * Every outcome (denied, stale revision, dry run, success, rolled back)
 * is audit-logged via permissions.h auditLog.
 *
 * No document open (e.g. project new/open): there is no undo stack yet, so
 * @p fn runs without a macro; rollback is then @p fn's own responsibility
 * (it must not leave a half-open document behind on error).
 *
 * Serial queue / human-agent race (Phase 3): all transports dispatch on
 * the main thread, so calls are naturally serial -- EXCEPT reentrancy:
 * a mutation that pumps the event loop (bin_import waiting for clip
 * loading) lets a second client's message dispatch inside the first
 * mutation's macro. That used to silently join the macro, skipping the
 * permission/revision gates and making rollback undo the other client.
 * Now a reentrant runMutation fails fast with a retryable
 * {code:"busy", current_revision} error and mutates nothing; the client
 * retries after the in-flight call returns. Intentional nesting (a
 * batch tool calling other mutations) must use runMutationNested().
 *
 * @p fn must not throw and must report failure via ToolResult: the
 * app builds with -fno-exceptions, so there is no try/catch
 * containment here and an exception escaping @p fn unwinds through
 * frames with no cleanup registered (the depth/dry-run/batch guards
 * would not run). A fatal error inside @p fn takes the process down,
 * like anywhere else in the app.
 *
 * Main thread only, like every tool handler.
 */
ToolResult runMutation(const QString &name, const QJsonObject &args, const std::function<ToolResult(bool dryRun)> &fn);

/**
 * @brief Build a write tool's input schema with the framework arguments.
 *
 * Takes the tool's own @p properties / @p required and adds:
 *  - dry_run (boolean): validate + describe, do not mutate;
 *  - expected_revision (integer >= 0): fail if the document moved on;
 *  - confirm_token (string): token from a prior unconfirmed call,
 *    required by destructive operations (see permissions.h).
 * The result is a closed object schema (additionalProperties:false).
 */
QJsonObject mutationArgsSchema(QJsonObject properties, QJsonArray required);

/** @brief Explicitly nested mutation: joins the outer macro (batch tools).
 * The outer call already checked permissions/revision and owns rollback. */
ToolResult runMutationNested(const QString &name, const QJsonObject &args, const std::function<ToolResult(bool dryRun)> &fn);

/** @brief history undo/redo through the same gates as every mutation.
 * Undo/redo mutate the document, so they must not bypass permission
 * (read-only clients), expected_revision (human/agent race) or audit.
 * dry_run describes the step without taking it. @p action is
 * "undo" or "redo". Result: {action,label,canUndo,canRedo,revision}. */
ToolResult runUndoStep(const QString &action, const QJsonObject &args);

/** @brief True while a mutation is executing (app_status / busy checks). */
bool mutationInProgress();

/** @brief App mode for app_status: "headless" (default) or "gui".
 * The GUI host (Phase 3) calls setAppMode("gui") when it starts serving;
 * headless keeps the default. */
void setAppMode(const QString &mode);
QString appMode();

/** @brief Connected MCP client count for app_status. Transports that
 * accept multiple clients (local socket GUI server) call these on
 * connect/disconnect; stdio/HTTP headless may leave it at 0/1. */
void noteClientConnected();
void noteClientDisconnected();
int connectedClients();

/** @brief Fields every app_status provider should merge in:
 * {mode, clients, revision, mutation_in_progress}. Providers keep
 * owning version/projectOpen/projectPath. */
QJsonObject appStatusFields();

} // namespace Mcp
