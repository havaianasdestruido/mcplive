/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/transaction.h"

#include "core.h"
#include "doc/docundostack.hpp"
#include "mcp/agenticgate.h"
#include "mcp/agenticevents.h"
#include "mcp/agenticundo.h"
#include "mcp/ids.h"
#include "mcp/permissions.h"
#include "undohelper.hpp"

#include <cmath>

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

// Dry-ness of the outermost mutation, inherited by nested calls: a
// nested call inside a dry run must never execute for real just
// because its own args omit dry_run (and vice versa it may stay dry
// inside a real mutation only when it asks to).
bool &outerDryRun()
{
    static bool dry = false;
    return dry;
}

struct DryRunGuard {
    explicit DryRunGuard(bool dry) { outerDryRun() = dry; setIdMintingSuppressed(dry); }
    ~DryRunGuard() { setIdMintingSuppressed(false); outerDryRun() = false; }
};

// The app is built with -fno-exceptions (KDE default), so there is no
// try/catch safety net here: fn must report failure via ToolResult,
// and a fatal error inside fn takes the process down like anywhere
// else in the app. Keep this indirection so call sites stay uniform.
ToolResult callFn(const QString &name, const std::function<ToolResult(bool)> &fn, bool dryRun)
{
    Q_UNUSED(name)
    return fn(dryRun);
}

// One subscriber notification per mutation, however many undo pushes
// (and id mints) it makes: revision counting is unchanged, delivery
// is coalesced to the final revision (ids.h beginRevisionBatch).
// RAII so the rollback undo below is inside the batch too and an
// early return cannot leak the batch depth.
// Elicitation consent is per-call state in a thread_local. Save and
// restore it around every mutation: a nested dispatch (second client
// pumped during elicitation / bin_import) must neither inherit the
// outer call's consent nor leave its own behind for the outer call's
// inner destructive gates, and a finished call must not leave a stale
// "confirmed" for the next tool that checks the flag before entering
// runMutation().
struct ElicitationFlagGuard {
    bool previous = elicitationConfirmedForCurrentCall();
    ElicitationFlagGuard() { setElicitationConfirmedForCurrentCall(false); }
    ~ElicitationFlagGuard() { setElicitationConfirmedForCurrentCall(previous); }
};

struct RevisionBatchGuard {
    RevisionBatchGuard() { beginRevisionBatch(); }
    ~RevisionBatchGuard() { endRevisionBatch(); }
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
// dry_run must be a real boolean: toBool() maps "true"/1/null to
// false, which would execute a mutation the caller believed was a
// preview (e.g. effect_edit remove dry_run:"true").
bool parseDryRun(const QJsonObject &args, bool &dryRun, ToolResult &error)
{
    dryRun = false;
    if (!args.contains(QStringLiteral("dry_run"))) {
        return true;
    }
    if (!args.value(QStringLiteral("dry_run")).isBool()) {
        error = ToolResult::error(QStringLiteral("dry_run must be a boolean (true previews without applying, false applies); nothing was mutated."));
        return false;
    }
    dryRun = args.value(QStringLiteral("dry_run")).toBool();
    return true;
}

bool checkRevisionGate(const QJsonObject &args, ToolResult &error)
{
    if (!args.contains(QStringLiteral("expected_revision"))) {
        return true;
    }
    const QJsonValue expected = args.value(QStringLiteral("expected_revision"));
    const quint64 current = currentRevision();
    // Exact integer equality without a truncating/UB cast (sec-b4):
    // 5.9 must not pass as revision 5, and 1e30 must not be cast to
    // quint64 (out-of-range floating-to-integer conversion is UB).
    if (expected.isDouble() && expected.toDouble() == static_cast<double>(current)) {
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
            .arg(expected.isDouble() ? QString::number(expected.toDouble(), 'g', 17) : QStringLiteral("?"))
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
    ElicitationFlagGuard elicitationGuard;

    ToolResult error;
    bool dryRun = false;
    if (!parseDryRun(args, dryRun, error)) {
        auditLog(name, args, false);
        return error;
    }
    // Human pause gate first (Phase 19): a paused agent must not burn
    // a single-use confirm_token or be judged against a revision that
    // will be stale by resume time. dry_run is exempt inside the gate.
    if (!AgenticGate::instance().checkMutation(name, args, error)) {
        auditLog(name, args, false);
        return error;
    }
    // Revision before permission (sec-b4): a stale call must not burn
    // a single-use confirm_token, mint one, or prompt the user via
    // elicitation for an operation that will be refused anyway.
    if (!checkRevisionGate(args, error)) {
        auditLog(name, args, false);
        return error;
    }
    if (!checkPermission(name, args, error)) {
        auditLog(name, args, false);
        return error;
    }

    DryRunGuard dryGuard(dryRun);
    if (dryRun) {
        ToolResult result = callFn(name, fn, true);
        stamp(result, true);
        auditLog(name, args, !result.isError);
        return result;
    }

    std::shared_ptr<DocUndoStack> stack = pCore ? pCore->undoStack() : nullptr;
    if (!stack) {
        // No document yet (project new/open): nothing to macro or roll
        // back with; fn must clean up after itself on error.
        RevisionBatchGuard batch;
        const int undoBefore = AgenticUndoRegistry::instance().beginAgentStep();
        ToolResult result = callFn(name, fn, false);
        if (result.isError) {
            AgenticUndoRegistry::instance().cancelAgentStep();
        } else {
            AgenticStepEvent step;
            step.toolName = name;
            step.label = name;
            step.revisionAfter = currentRevision();
            result.structured.insert(QStringLiteral("agent_step_id"),
                                     AgenticUndoRegistry::instance().endAgentStep(step, undoBefore));
            publishAgentEvent(name, args.value(QStringLiteral("action")).toString(QStringLiteral("mutation")), name, {}, -1,
                              currentRevision());
        }
        stamp(result, false);
        auditLog(name, args, !result.isError);
        return result;
    }

    const int indexBefore = stack->index();
    // Batch spans fn, endMacro and the possible rollback undo: all of
    // it is one logical change, subscribers hear about it once.
    RevisionBatchGuard batch;
    const int undoBefore = AgenticUndoRegistry::instance().beginAgentStep();
    stack->beginMacro(name);
    ToolResult result = callFn(name, fn, false);
    stack->endMacro();

    if (result.isError) {
        // Roll the whole macro back as one step. An empty macro (fn
        // failed before pushing anything) leaves no command behind, so
        // only undo when the stack actually grew past the start index.
        // Nothing pushed means nothing to roll back (validation
        // failed first): that is a clean rollback, not a failure.
        // rolled_back=false is reserved for the stack not returning
        // to its start index.
        bool rolledBack = false;
        if (stack->index() > indexBefore) {
            stack->undo();
            rolledBack = stack->index() == indexBefore;
            if (rolledBack && stack->canRedo()) {
                // QUndoStack has no drop-redo API: without this, a
                // later history redo (GUI or MCP) resurrects the
                // failed, half-applied macro. Pushing a no-op
                // truncates the redo branch; undoing it leaves only
                // the harmless no-op redoable.
                stack->push(new FunctionalUndoCommand([]() { return true; }, []() { return true; },
                                                      QStringLiteral("Rolled back failed mutation")));
                stack->undo();
            }
        }
        rolledBack = stack->index() == indexBefore;
        AgenticUndoRegistry::instance().cancelAgentStep();
        result.structured.insert(QStringLiteral("rolled_back"), rolledBack);
        if (stack->index() != indexBefore) {
            // fn moved the stack backwards (undid prior work) or the
            // rollback undo did not land: say so instead of letting
            // callers trust "rolled back" prose in the error text.
            result.structured.insert(QStringLiteral("rollback_incomplete"), true);
        }
        stamp(result, false);
        auditLog(name, args, false);
        return result;
    }

    {
        AgenticStepEvent step;
        step.toolName = name;
        step.label = name;
        step.revisionAfter = currentRevision();
        result.structured.insert(QStringLiteral("agent_step_id"),
                                 AgenticUndoRegistry::instance().endAgentStep(step, undoBefore));
        publishAgentEvent(name, args.value(QStringLiteral("action")).toString(QStringLiteral("mutation")), name, {}, -1,
                          currentRevision());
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
    bool dryRun = false;
    ToolResult error;
    if (!parseDryRun(args, dryRun, error)) {
        return error;
    }
    return callFn(name, fn, outerDryRun() || dryRun);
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
    ElicitationFlagGuard elicitationGuard;
    ToolResult error;
    bool dryRun = false;
    if (!parseDryRun(args, dryRun, error)) {
        auditLog(name, args, false);
        return error;
    }
    if (!AgenticGate::instance().checkMutation(name, args, error)) {
        auditLog(name, args, false);
        return error;
    }
    if (!checkRevisionGate(args, error)) {
        auditLog(name, args, false);
        return error;
    }
    if (!checkPermission(QStringLiteral("history"), args, error)) {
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
    if (!dryRun) {
        publishAgentEvent(QStringLiteral("history"), action, name + QStringLiteral(": ") + label, {}, -1, currentRevision());
    }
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
    fields.insert(QStringLiteral("agentic"), AgenticGate::instance().status().toJson());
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
