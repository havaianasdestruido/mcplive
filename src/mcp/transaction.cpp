/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/transaction.h"

#include "core.h"
#include "doc/docundostack.hpp"
#include "mcp/ids.h"
#include "mcp/permissions.h"

#include <QJsonValue>

namespace Mcp {

namespace {

// Depth of nested runMutation calls on this (main) thread. Only the
// outermost call owns the macro, the gates and the rollback.
int &mutationDepth()
{
    static int depth = 0;
    return depth;
}

struct DepthGuard {
    DepthGuard() { ++mutationDepth(); }
    ~DepthGuard() { --mutationDepth(); }
};

QString &appModeStorage()
{
    static QString mode = QStringLiteral("headless");
    return mode;
}

int &clientCountStorage()
{
    static int count = 0;
    return count;
}

// Optimistic-concurrency gate with a machine-readable conflict code.
// (ids.h checkExpectedRevision has the same semantics; doing it here
// lets the structured result carry code:"revision_conflict" so clients
// can branch on it without parsing the message.)
bool checkRevisionGate(const QJsonObject &args, ToolResult &error)
{
    if (!args.contains(QStringLiteral("expected_revision"))) {
        return true;
    }
    const QJsonValue expected = args.value(QStringLiteral("expected_revision"));
    const quint64 current = currentRevision();
    if (expected.isDouble() && expected.toDouble() >= 0 && quint64(expected.toDouble()) == current) {
        return true;
    }
    QJsonObject detail;
    detail.insert(QStringLiteral("code"), QStringLiteral("revision_conflict"));
    detail.insert(QStringLiteral("expected_revision"), expected);
    detail.insert(QStringLiteral("current_revision"), static_cast<double>(current));
    detail.insert(QStringLiteral("retryable"), true);
    error = ToolResult::error(
        QStringLiteral("revision_conflict: the project changed since you read it (expected revision %1, current "
                       "revision is %2). Nothing was mutated. Re-read the timeline/project, then retry with "
                       "expected_revision %2 or omit it.")
            .arg(expected.isDouble() ? QString::number(quint64(expected.toDouble())) : QStringLiteral("?"))
            .arg(current),
        detail);
    return false;
}

ToolResult busyError(const QString &name)
{
    QJsonObject detail;
    detail.insert(QStringLiteral("code"), QStringLiteral("busy"));
    detail.insert(QStringLiteral("retryable"), true);
    detail.insert(QStringLiteral("current_revision"), static_cast<double>(currentRevision()));
    return ToolResult::error(
        QStringLiteral("busy: another mutation is still executing, so '%1' was not applied (mutations are "
                       "serialized; nothing was mutated). Retry the same call once the in-flight call returns, "
                       "ideally with expected_revision set to the current revision.")
            .arg(name),
        detail);
}

void stamp(ToolResult &result, bool dryRun)
{
    result.structured.insert(QStringLiteral("dry_run"), dryRun);
    // JSON numbers are doubles; revisions stay far below 2^53.
    result.structured.insert(QStringLiteral("revision"), static_cast<double>(currentRevision()));
}

} // namespace

ToolResult runMutation(const QString &name, const QJsonObject &args, const std::function<ToolResult(bool dryRun)> &fn)
{
    if (mutationDepth() > 0) {
        // Reentrant call: a second client dispatched while a mutation
        // pumped the event loop (e.g. bin_import waiting on loading).
        // Joining the outer macro would skip this call's permission and
        // revision gates and let one client's rollback undo the other.
        // Fail fast, mutate nothing; intentional nesting uses
        // runMutationNested().
        auditLog(name, args, false);
        return busyError(name);
    }
    DepthGuard guard;

    ToolResult error;
    setElicitationConfirmedForCurrentCall(false);
    if (!checkPermission(name, args, error)) {
        auditLog(name, args, false);
        return error;
    }
    if (!checkRevisionGate(args, error)) {
        auditLog(name, args, false);
        return error;
    }

    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool(false);
    if (dryRun) {
        ToolResult result = fn(true);
        stamp(result, true);
        auditLog(name, args, !result.isError);
        return result;
    }

    std::shared_ptr<DocUndoStack> stack = pCore ? pCore->undoStack() : nullptr;
    if (!stack) {
        // No document yet (project new/open): nothing to macro or roll
        // back with; fn must clean up after itself on error.
        ToolResult result = fn(false);
        stamp(result, false);
        auditLog(name, args, !result.isError);
        return result;
    }

    const int indexBefore = stack->index();
    stack->beginMacro(name);
    ToolResult result = fn(false);
    stack->endMacro();

    if (result.isError) {
        // Roll the whole macro back as one step. An empty macro (fn
        // failed before pushing anything) leaves no command behind, so
        // only undo when the stack actually grew past the start index.
        bool rolledBack = false;
        if (stack->index() > indexBefore) {
            stack->undo();
            rolledBack = stack->index() == indexBefore;
        }
        result.structured.insert(QStringLiteral("rolled_back"), rolledBack);
        stamp(result, false);
        auditLog(name, args, false);
        return result;
    }

    stamp(result, false);
    auditLog(name, args, true);
    return result;
}

ToolResult runMutationNested(const QString &name, const QJsonObject &args, const std::function<ToolResult(bool dryRun)> &fn)
{
    Q_UNUSED(name)
    if (mutationDepth() == 0) {
        return runMutation(name, args, fn); // no outer macro: full gates
    }
    return fn(args.value(QStringLiteral("dry_run")).toBool(false));
}

ToolResult runUndoStep(const QString &action, const QJsonObject &args)
{
    const bool isUndo = action == QLatin1String("undo");
    const QString name = QStringLiteral("history ") + action;
    if (mutationDepth() > 0) {
        auditLog(name, args, false);
        return busyError(name);
    }
    // Same gates as runMutation, but no macro: undo/redo move the stack
    // index and must not be grouped into a new command.
    DepthGuard guard;
    ToolResult error;
    if (!checkPermission(QStringLiteral("history"), args, error)) {
        auditLog(name, args, false);
        return error;
    }
    if (!checkRevisionGate(args, error)) {
        auditLog(name, args, false);
        return error;
    }
    const std::shared_ptr<DocUndoStack> stack = pCore ? pCore->undoStack() : nullptr;
    if (!stack) {
        auditLog(name, args, false);
        return ToolResult::error(QStringLiteral("No undo stack (no project open). Open a project first."));
    }
    if (isUndo && !stack->canUndo()) {
        auditLog(name, args, false);
        return ToolResult::error(QStringLiteral("Nothing to undo."));
    }
    if (!isUndo && !stack->canRedo()) {
        auditLog(name, args, false);
        return ToolResult::error(QStringLiteral("Nothing to redo."));
    }
    const QString label = isUndo ? stack->undoText() : stack->redoText();
    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool(false);
    if (!dryRun) {
        if (isUndo) {
            stack->undo();
        } else {
            stack->redo();
        }
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("label"), label);
    out.insert(QStringLiteral("canUndo"), stack->canUndo());
    out.insert(QStringLiteral("canRedo"), stack->canRedo());
    ToolResult result = ToolResult::ok(out);
    stamp(result, dryRun);
    auditLog(name, args, true);
    return result;
}

bool mutationInProgress()
{
    return mutationDepth() > 0;
}

void setAppMode(const QString &mode)
{
    appModeStorage() = mode;
}

QString appMode()
{
    return appModeStorage();
}

void noteClientConnected()
{
    ++clientCountStorage();
}

void noteClientDisconnected()
{
    if (clientCountStorage() > 0) {
        --clientCountStorage();
    }
}

int connectedClients()
{
    return clientCountStorage();
}

QJsonObject appStatusFields()
{
    QJsonObject fields;
    fields.insert(QStringLiteral("mode"), appMode());
    fields.insert(QStringLiteral("clients"), connectedClients());
    fields.insert(QStringLiteral("revision"), static_cast<double>(currentRevision()));
    fields.insert(QStringLiteral("mutation_in_progress"), mutationInProgress());
    return fields;
}

QJsonObject mutationArgsSchema(QJsonObject properties, QJsonArray required)
{
    properties.insert(QStringLiteral("dry_run"),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")},
                                  {QStringLiteral("description"),
                                   QStringLiteral("Validate and describe the change without applying it. "
                                                  "The result reports what would happen plus the current revision.")}});
    properties.insert(QStringLiteral("expected_revision"),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                  {QStringLiteral("minimum"), 0},
                                  {QStringLiteral("description"),
                                   QStringLiteral("Revision the caller last saw (from any tool result). "
                                                  "The call fails without mutating if the document has moved on; "
                                                  "re-read state and retry.")}});
    properties.insert(QStringLiteral("confirm_token"),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                  {QStringLiteral("description"),
                                   QStringLiteral("Confirmation token for destructive operations: call once "
                                                  "without it to get a summary plus token, then repeat the same "
                                                  "call with the token to execute.")}});
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("required"), required},
                       {QStringLiteral("additionalProperties"), false}};
}

} // namespace Mcp
