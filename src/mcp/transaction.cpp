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
        // Nested call (e.g. timeline_batch): join the outer macro. The
        // outer call already checked permissions/revision and owns
        // rollback; propagate the outer dry-run flag from args as-is.
        return fn(args.value(QStringLiteral("dry_run")).toBool(false));
    }
    DepthGuard guard;

    ToolResult error;
    if (!checkPermission(name, args, error)) {
        auditLog(name, args, false);
        return error;
    }
    if (!checkExpectedRevision(args, error)) {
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
