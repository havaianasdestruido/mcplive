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
 * Nested runMutation (a batch tool calling other mutations) joins the
 * outer macro instead of starting a new one; only the outermost call
 * checks permissions/revision and performs rollback.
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

} // namespace Mcp
