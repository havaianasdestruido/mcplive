/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/agenticundo.h"

#include "core.h"
#include "doc/docundostack.hpp"
#include "mcp/permissions.h"

#include <QJsonValue>
#include <QUuid>

#include <optional>

namespace Mcp {

namespace {

QJsonArray laterEditsJson(const QList<AgenticLaterEdit> &edits)
{
    QJsonArray out;
    for (const AgenticLaterEdit &edit : edits) {
        QJsonObject row;
        row.insert(QStringLiteral("stackIndex"), edit.stackIndex);
        row.insert(QStringLiteral("label"), edit.label);
        row.insert(QStringLiteral("author"), edit.agent ? QStringLiteral("agent") : QStringLiteral("human"));
        if (edit.agent) {
            row.insert(QStringLiteral("eventId"), edit.eventId);
            row.insert(QStringLiteral("agentId"), edit.agentId);
        }
        out.append(row);
    }
    return out;
}

struct UndoGuard {
    bool &flag;
    bool acquired;
    explicit UndoGuard(bool &f) : flag(f), acquired(!f) { flag = true; }
    ~UndoGuard() { if (acquired) flag = false; }
};

void audit(const QString &action, const AgenticUndoResult &result)
{
    QJsonObject args;
    args.insert(QStringLiteral("event_id"), result.eventId);
    args.insert(QStringLiteral("undone"), result.undone);
    args.insert(QStringLiteral("redone"), result.redone);
    args.insert(QStringLiteral("undone_labels"), QJsonArray::fromStringList(result.undoneLabels));
    args.insert(QStringLiteral("undone_human_labels"), QJsonArray::fromStringList(result.undoneHumanLabels));
    args.insert(QStringLiteral("redone_labels"), QJsonArray::fromStringList(result.redoneLabels));
    if (!result.error.isEmpty()) {
        args.insert(QStringLiteral("error"), result.error);
    }
    auditLog(QStringLiteral("agentic_") + action, args, result.ok);
}

} // namespace

QJsonObject AgenticUndoAssessment::toJson() const
{
    QJsonObject out;
    out.insert(QStringLiteral("eventId"), eventId);
    out.insert(QStringLiteral("label"), label);
    out.insert(QStringLiteral("found"), found);
    out.insert(QStringLiteral("canUndo"), canUndo);
    out.insert(QStringLiteral("alreadyUndone"), alreadyUndone);
    out.insert(QStringLiteral("partiallyUndone"), partiallyUndone);
    out.insert(QStringLiteral("invalid"), invalid);
    out.insert(QStringLiteral("hasHumanEditsAfter"), hasHumanEditsAfter);
    out.insert(QStringLiteral("needsConfirmation"), needsConfirmation);
    out.insert(QStringLiteral("firstIndex"), firstIndex);
    out.insert(QStringLiteral("endIndex"), endIndex);
    out.insert(QStringLiteral("currentIndex"), currentIndex);
    out.insert(QStringLiteral("laterEdits"), laterEditsJson(laterEdits));
    if (!warning.isEmpty()) {
        out.insert(QStringLiteral("warning"), warning);
    }
    if (!error.isEmpty()) {
        out.insert(QStringLiteral("error"), error);
    }
    return out;
}

QJsonObject AgenticUndoResult::toJson() const
{
    QJsonObject out;
    out.insert(QStringLiteral("ok"), ok);
    out.insert(QStringLiteral("undone"), undone);
    out.insert(QStringLiteral("redone"), redone);
    out.insert(QStringLiteral("eventId"), eventId);
    out.insert(QStringLiteral("undoneLabels"), QJsonArray::fromStringList(undoneLabels));
    out.insert(QStringLiteral("undoneHumanLabels"), QJsonArray::fromStringList(undoneHumanLabels));
    out.insert(QStringLiteral("redoneLabels"), QJsonArray::fromStringList(redoneLabels));
    out.insert(QStringLiteral("assessment"), assessment.toJson());
    if (!warning.isEmpty()) {
        out.insert(QStringLiteral("warning"), warning);
    }
    if (!error.isEmpty()) {
        out.insert(QStringLiteral("error"), error);
    }
    return out;
}

AgenticUndoRegistry::AgenticUndoRegistry(QObject *parent)
    : QObject(parent)
{
}

AgenticUndoRegistry &AgenticUndoRegistry::instance()
{
    static AgenticUndoRegistry registry;
    return registry;
}

std::shared_ptr<DocUndoStack> AgenticUndoRegistry::currentStack() const
{
    // undoStack() dereferences the document (see ids.cpp).
    if (!pCore || pCore->currentDoc() == nullptr) {
        return nullptr;
    }
    return pCore->undoStack();
}

namespace {
// Stack-entry index key: records for a previous document's stack
// must never answer for the current one, so the stack identity is
// part of the key (pointer value only; the weak_ptr in the record
// is still checked before any undo).
quint64 stackEntryKey(const DocUndoStack *stack, int stackIndex)
{
    return (quint64(qHash(stack)) << 32) | quint64(quint32(stackIndex));
}
} // namespace

const AgenticUndoRegistry::Record *AgenticUndoRegistry::findRecord(const QString &eventId) const
{
    const auto it = m_recordByEventId.constFind(eventId);
    return it == m_recordByEventId.constEnd() ? nullptr : &m_records.at(*it);
}

void AgenticUndoRegistry::rebuildIndexes()
{
    m_recordByEventId.clear();
    m_recordByStackEntry.clear();
    for (int i = 0; i < m_records.size(); ++i) {
        const Record &record = m_records.at(i);
        m_recordByEventId.insert(record.event.eventId, i);
        if (record.noUndoEntry) {
            continue;
        }
        if (const auto stack = record.stack.lock()) {
            for (int e = record.firstIndex; e < record.endIndex; ++e) {
                // Later record wins a reused index, matching the old
                // scan only if it also matches the label; callers
                // re-check the label, and a label mismatch on the
                // newest record means no older record can be the
                // live one either (indices were truncated/reused).
                m_recordByStackEntry.insert(stackEntryKey(stack.get(), e), i);
            }
        }
    }
}

const AgenticUndoRegistry::Record *AgenticUndoRegistry::coveringRecord(int stackIndex, const DocUndoStack *stack) const
{
    const auto it = m_recordByStackEntry.constFind(stackEntryKey(stack, stackIndex));
    return it == m_recordByStackEntry.constEnd() ? nullptr : &m_records.at(*it);
}

void AgenticUndoRegistry::ensureWatcher()
{
    const std::shared_ptr<DocUndoStack> stack = currentStack();
    if (!stack || m_watched.lock() == stack) {
        return;
    }
    m_watched = stack;
    m_lastIndex = stack->index();
    connect(stack.get(), &QUndoStack::indexChanged, this, &AgenticUndoRegistry::onStackIndexChanged);
}

bool AgenticUndoRegistry::coveredByAgentStep(int stackIndex, const QString &label, const DocUndoStack *stack) const
{
    const Record *record = coveringRecord(stackIndex, stack);
    return record != nullptr && record->stack.lock().get() == stack &&
           record->entryLabels.value(stackIndex - record->firstIndex) == label;
}

void AgenticUndoRegistry::onStackIndexChanged(int newIndex)
{
    const std::shared_ptr<DocUndoStack> stack = m_watched.lock();
    if (!stack || sender() != stack.get()) {
        return; // stale connection from a previous document's stack
    }
    const int previous = m_lastIndex;
    m_lastIndex = newIndex;
    if (newIndex <= previous || m_agentDepth > 0) {
        return; // undo, or the agent's own push inside begin/end
    }
    // Index grew outside an agent bracket: each new applied entry is a
    // human edit, unless it redoes a recorded agent step.
    for (int i = previous; i < newIndex; ++i) {
        const QString label = stack->text(i);
        if (coveredByAgentStep(i, label, stack.get())) {
            continue;
        }
        Q_EMIT humanEditDetected(label);
        for (const Record &record : m_records) {
            if (!record.noUndoEntry && record.stack.lock() == stack && record.endIndex > 0 && record.endIndex <= i &&
                record.firstIndex < previous) {
                Q_EMIT humanEditAfterAgentStep(record.event.eventId, label);
            }
        }
    }
}

int AgenticUndoRegistry::beginAgentStep()
{
    ensureWatcher();
    ++m_agentDepth;
    const std::shared_ptr<DocUndoStack> stack = currentStack();
    return stack ? stack->index() : -1;
}

QString AgenticUndoRegistry::endAgentStep(const AgenticStepEvent &event, int indexBefore)
{
    if (m_agentDepth > 0) {
        --m_agentDepth;
    }
    return recordAgentStep(event, indexBefore);
}

void AgenticUndoRegistry::cancelAgentStep()
{
    if (m_agentDepth > 0) {
        --m_agentDepth;
    }
    if (const std::shared_ptr<DocUndoStack> stack = currentStack()) {
        m_lastIndex = stack->index();
    }
}

QString AgenticUndoRegistry::recordAgentStep(const AgenticStepEvent &event, int indexBefore)
{
    ensureWatcher();
    Record record;
    record.event = event;
    if (record.event.eventId.isEmpty()) {
        record.event.eventId = QStringLiteral("agent-step:") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    const std::shared_ptr<DocUndoStack> stack = currentStack();
    record.stack = stack;
    if (!stack) {
        record.noUndoEntry = true;
        record.note = tr("No document was open, so the step left no undo entry.");
    } else if (indexBefore < 0) {
        record.noUndoEntry = true;
        record.note = tr("The step was recorded without a stack snapshot, so it cannot be mapped to an undo entry.");
    } else if (stack->index() < indexBefore) {
        record.noUndoEntry = true;
        record.note = tr("The undo stack moved backwards during the step (rollback?), so there is nothing to undo for it.");
    } else if (stack->index() == indexBefore) {
        record.noUndoEntry = true;
        record.note = tr("The step changed nothing on the undo stack (no-op), so there is nothing to undo.");
        record.firstIndex = record.endIndex = indexBefore;
    } else {
        record.firstIndex = indexBefore;
        record.endIndex = stack->index();
        for (int i = record.firstIndex; i < record.endIndex; ++i) {
            record.entryLabels.append(stack->text(i));
        }
    }
    if (record.event.label.isEmpty()) {
        record.event.label = !record.entryLabels.isEmpty() ? record.entryLabels.first() : record.event.toolName;
    }
    // Idempotent re-record of the same event replaces the old mapping.
    bool replaced = false;
    if (const auto it = m_recordByEventId.constFind(record.event.eventId); it != m_recordByEventId.constEnd()) {
        m_records.removeAt(*it);
        replaced = true;
    }
    m_records.append(record);
    // Bounded trail: a long multi-agent session must not grow this
    // (and the O(n^2) stepsJson() scan over it) without limit. The
    // oldest steps lose their undo mapping first; their edits stay
    // on the shared stack and remain undoable via Ctrl+Z/history.
    bool pruned = false;
    while (m_records.size() > 512) {
        m_records.removeFirst();
        pruned = true;
    }
    if (replaced || pruned) {
        rebuildIndexes(); // removal/prune shifted indices
    } else {
        const int i = m_records.size() - 1;
        m_recordByEventId.insert(record.event.eventId, i);
        if (!record.noUndoEntry && stack) {
            for (int e = record.firstIndex; e < record.endIndex; ++e) {
                m_recordByStackEntry.insert(stackEntryKey(stack.get(), e), i);
            }
        }
    }
    if (stack) {
        m_lastIndex = stack->index();
    }
    Q_EMIT stepRecorded(record.event.eventId);
    return record.event.eventId;
}

AgenticUndoAssessment AgenticUndoRegistry::assessUndo(const QString &eventId) const
{
    AgenticUndoAssessment out;
    out.eventId = eventId;
    const Record *record = findRecord(eventId);
    if (!record) {
        out.invalid = true;
        out.error = tr("Unknown agent step \"%1\"; it was not recorded in this session.").arg(eventId);
        out.warning = out.error;
        return out;
    }
    out.found = true;
    out.label = record->event.label;
    out.firstIndex = record->firstIndex;
    out.endIndex = record->endIndex;
    if (record->noUndoEntry) {
        out.invalid = true;
        out.error = record->note;
        out.warning = record->note;
        return out;
    }
    const std::shared_ptr<DocUndoStack> stack = currentStack();
    if (!stack || record->stack.lock() != stack) {
        out.invalid = true;
        out.error = tr("This step belongs to a document that is no longer open, so it cannot be undone here.");
        out.warning = out.error;
        return out;
    }
    out.currentIndex = stack->index();
    // Re-validate the mapping: undo + a new edit truncates the redo
    // branch and reuses indices, so labels must still match exactly.
    if (record->endIndex > stack->count()) {
        out.invalid = true;
        out.error = tr("This step is no longer in the undo history (the redo branch was replaced by a newer edit).");
        out.warning = out.error;
        return out;
    }
    for (int i = record->firstIndex; i < record->endIndex; ++i) {
        if (stack->text(i) != record->entryLabels.value(i - record->firstIndex)) {
            out.invalid = true;
            out.error = tr("The undo history changed under this step (\"%1\" is now \"%2\"), so undoing it by position "
                           "would undo the wrong edit.")
                            .arg(record->entryLabels.value(i - record->firstIndex), stack->text(i));
            out.warning = out.error;
            return out;
        }
    }
    if (out.currentIndex <= record->firstIndex) {
        out.alreadyUndone = true;
        out.warning = tr("\"%1\" is already undone.").arg(out.label);
        return out;
    }
    out.canUndo = true;
    out.partiallyUndone = out.currentIndex < record->endIndex;
    for (int i = record->endIndex; i < out.currentIndex; ++i) {
        AgenticLaterEdit edit;
        edit.stackIndex = i;
        edit.label = stack->text(i);
        if (const Record *other = coveringRecord(i, stack.get());
            other != nullptr && other->event.eventId != eventId && other->stack.lock() == stack &&
            other->entryLabels.value(i - other->firstIndex) == edit.label) {
            edit.agent = true;
            edit.eventId = other->event.eventId;
            edit.agentId = other->event.agentId;
        }
        if (!edit.agent) {
            out.hasHumanEditsAfter = true;
        }
        out.laterEdits.append(edit);
    }
    out.needsConfirmation = !out.laterEdits.isEmpty();
    if (out.needsConfirmation) {
        QStringList humanLabels;
        QStringList agentLabels;
        for (const AgenticLaterEdit &edit : out.laterEdits) {
            (edit.agent ? agentLabels : humanLabels).append(edit.label);
        }
        QStringList parts;
        if (!humanLabels.isEmpty()) {
            parts.append(tr("%1 later edit(s) not made by the agent (possibly yours): %2")
                             .arg(humanLabels.size())
                             .arg(humanLabels.join(QStringLiteral(", "))));
        }
        if (!agentLabels.isEmpty()) {
            parts.append(tr("%1 later agent step(s): %2").arg(agentLabels.size()).arg(agentLabels.join(QStringLiteral(", "))));
        }
        out.warning = tr("Undoing \"%1\" also undoes %2. They stay redoable until a new edit replaces the redo branch.")
                          .arg(out.label, parts.join(QStringLiteral("; ")));
    }
    return out;
}

bool AgenticUndoRegistry::hasHumanEditsAfter(const QString &eventId) const
{
    return assessUndo(eventId).hasHumanEditsAfter;
}

AgenticUndoResult AgenticUndoRegistry::undoStep(const QString &eventId, const AgenticUndoOptions &options)
{
    UndoGuard guard(m_undoInProgress);
    if (!guard.acquired) {
        AgenticUndoResult busy;
        busy.eventId = eventId;
        busy.error = QStringLiteral("busy: an agent-step undo/redo is already executing; nothing was undone.");
        audit(QStringLiteral("undo_step"), busy);
        return busy;
    }
    ensureWatcher();
    AgenticUndoResult result;
    result.eventId = eventId;
    result.assessment = assessUndo(eventId);
    result.warning = result.assessment.warning;
    if (!result.assessment.canUndo) {
        result.error = result.assessment.alreadyUndone ? QStringLiteral("already_undone: ") + result.assessment.warning
                                                        : result.assessment.error;
        audit(QStringLiteral("undo_step"), result);
        return result;
    }
    bool hasLaterAgent = false;
    for (const AgenticLaterEdit &edit : result.assessment.laterEdits) {
        hasLaterAgent = hasLaterAgent || edit.agent;
    }
    if ((result.assessment.hasHumanEditsAfter && !options.undoLaterHumanEdits) ||
        (hasLaterAgent && !options.undoLaterAgentSteps)) {
        // The warning IS the answer: mutate nothing until the user
        // confirms undoing the later (human) edits too.
        result.error = QStringLiteral("confirmation_required: ") + result.assessment.warning;
        audit(QStringLiteral("undo_step"), result);
        return result;
    }
    const std::shared_ptr<DocUndoStack> stack = currentStack();
    const int target = result.assessment.firstIndex;
    ++m_agentDepth; // our own undo must not read as a human edit
    while (stack && stack->index() > target && stack->canUndo()) {
        const QString label = stack->undoText();
        const int before = stack->index();
        stack->undo();
        if (stack->index() >= before) {
            break; // command refused to move; stop instead of looping
        }
        result.undoneLabels.append(label);
    }
    --m_agentDepth;
    if (stack) {
        m_lastIndex = stack->index();
    }
    for (const AgenticLaterEdit &edit : result.assessment.laterEdits) {
        if (!edit.agent) {
            result.undoneHumanLabels.append(edit.label);
        }
    }
    result.undone = stack && stack->index() == target;
    result.ok = result.undone;
    if (!result.ok) {
        result.error = tr("Undo stopped at stack position %1 before reaching this step; %2 edit(s) were undone.")
                           .arg(stack ? stack->index() : -1)
                           .arg(result.undoneLabels.size());
        result.undoneHumanLabels.clear();
    } else {
        Q_EMIT stepUndone(eventId);
    }
    result.assessment = assessUndo(eventId);
    audit(QStringLiteral("undo_step"), result);
    return result;
}

AgenticUndoResult AgenticUndoRegistry::redoStep(const QString &eventId)
{
    UndoGuard guard(m_undoInProgress);
    if (!guard.acquired) {
        AgenticUndoResult busy;
        busy.eventId = eventId;
        busy.error = QStringLiteral("busy: an agent-step undo/redo is already executing; nothing was redone.");
        audit(QStringLiteral("redo_step"), busy);
        return busy;
    }
    ensureWatcher();
    AgenticUndoResult result;
    result.eventId = eventId;
    result.assessment = assessUndo(eventId);
    result.warning = result.assessment.warning;
    // Copy, not pointer: stack->redo() can pump events and a nested
    // recordAgentStep() may reallocate m_records under us.
    const Record *found = findRecord(eventId);
    const std::optional<Record> record = found ? std::optional<Record>(*found) : std::nullopt;
    const std::shared_ptr<DocUndoStack> stack = currentStack();
    if (!record || record->noUndoEntry || !stack || record->stack.lock() != stack || result.assessment.invalid) {
        result.error = result.assessment.error.isEmpty() ? tr("This step cannot be redone.") : result.assessment.error;
        audit(QStringLiteral("redo_step"), result);
        return result;
    }
    if (stack->index() < record->firstIndex) {
        result.error = tr("Earlier undone edits must be redone first (%1 before this step).")
                           .arg(record->firstIndex - stack->index());
        audit(QStringLiteral("redo_step"), result);
        return result;
    }
    if (stack->index() >= record->endIndex) {
        result.error = tr("\"%1\" is already applied.").arg(record->event.label);
        audit(QStringLiteral("redo_step"), result);
        return result;
    }
    ++m_agentDepth;
    while (stack->index() < record->endIndex && stack->canRedo()) {
        const QString label = stack->redoText();
        const int before = stack->index();
        stack->redo();
        if (stack->index() <= before) {
            break;
        }
        result.redoneLabels.append(label);
    }
    --m_agentDepth;
    m_lastIndex = stack->index();
    result.redone = stack->index() == record->endIndex;
    result.ok = result.redone;
    if (result.ok) {
        Q_EMIT stepRedone(eventId);
    } else {
        result.error = tr("Redo stopped at stack position %1 before finishing this step.").arg(stack->index());
    }
    result.assessment = assessUndo(eventId);
    audit(QStringLiteral("redo_step"), result);
    return result;
}

QJsonArray AgenticUndoRegistry::stepsJson() const
{
    QJsonArray out;
    for (const Record &record : m_records) {
        const AgenticUndoAssessment assessment = assessUndo(record.event.eventId);
        QJsonObject row;
        row.insert(QStringLiteral("eventId"), record.event.eventId);
        row.insert(QStringLiteral("agentId"), record.event.agentId);
        row.insert(QStringLiteral("toolName"), record.event.toolName);
        row.insert(QStringLiteral("label"), record.event.label);
        row.insert(QStringLiteral("timestampMs"), static_cast<double>(record.event.timestampMs));
        row.insert(QStringLiteral("revisionAfter"), static_cast<double>(record.event.revisionAfter));
        row.insert(QStringLiteral("canUndo"), assessment.canUndo);
        row.insert(QStringLiteral("alreadyUndone"), assessment.alreadyUndone);
        row.insert(QStringLiteral("hasHumanEditsAfter"), assessment.hasHumanEditsAfter);
        row.insert(QStringLiteral("needsConfirmation"), assessment.needsConfirmation);
        if (!assessment.warning.isEmpty()) {
            row.insert(QStringLiteral("warning"), assessment.warning);
        }
        out.append(row);
    }
    return out;
}

QPair<QString, QString> AgenticUndoRegistry::latestUndoable() const
{
    for (int i = m_records.size() - 1; i >= 0; --i) {
        const Record &record = m_records.at(i);
        if (assessUndo(record.event.eventId).canUndo) {
            return {record.event.eventId, record.event.label};
        }
    }
    return {};
}

int AgenticUndoRegistry::stepCount() const
{
    return m_records.size();
}

void AgenticUndoRegistry::forgetStep(const QString &eventId)
{
    if (const auto it = m_recordByEventId.constFind(eventId); it != m_recordByEventId.constEnd()) {
        m_records.removeAt(*it);
        rebuildIndexes();
    }
}

void AgenticUndoRegistry::clear()
{
    m_records.clear();
    m_recordByEventId.clear();
    m_recordByStackEntry.clear();
    m_agentDepth = 0;
    m_lastIndex = -1;
    // m_watched stays: the connection is sender-checked, and
    // ensureWatcher() re-seeds m_lastIndex on the next step.
}

} // namespace Mcp
