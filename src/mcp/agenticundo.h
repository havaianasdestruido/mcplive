/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPair>
#include <QString>
#include <QStringList>

#include <memory>

class DocUndoStack;

namespace Mcp {

/**
 * @brief Undo one agent step from the agentic-mode audit trail (Phase 19).
 *
 * The live window shows every agent action as an event; the user can ask
 * to undo any of those steps, not just the most recent edit. This
 * registry is the mapping that makes that possible: each recorded agent
 * event remembers the exact range of entries it added to the document's
 * QUndoStack (a runMutation macro normally adds exactly one entry, but a
 * tool that pushes outside the macro adds more, and a no-op tool adds
 * none -- all three are recorded faithfully).
 *
 * Honest limitation, surfaced instead of hidden: QUndoStack is linear,
 * so there is no selective undo. Undoing a step that is not on top also
 * undoes every applied edit above it. When some of those later edits
 * were NOT made by the agent (presumed human edits made while the agent
 * worked), undoStep() refuses by default and returns a warning naming
 * them; the caller shows the warning and only retries with
 * AgenticUndoOptions::undoLaterHumanEdits after explicit confirmation.
 * Undone later edits stay redoable until a new edit truncates the redo
 * branch, which the warning also says.
 *
 * Integration (one call site, e.g. transaction.cpp runMutation or the
 * agentic event bus): bracket the mutation so the human-edit watcher
 * does not mistake the agent's own push for a human edit --
 *
 *     auto &undo = AgenticUndoRegistry::instance();
 *     const int before = undo.beginAgentStep();
 *     ... run the mutation (macro) ...
 *     undo.endAgentStep(event, before);   // only on success
 *
 * Callers that already snapshot stack->index() themselves may call
 * recordAgentStep(event, indexBefore) directly; assessment stays exact,
 * only the proactive humanEditAfterAgentStep signal can then fire for
 * the agent's own push before it is recorded.
 *
 * Records are bound to the DocUndoStack they were made on: switching
 * documents invalidates them (assessment reports it, nothing is undone
 * on the wrong document). Entry labels are re-checked at assessment
 * time, so an undo followed by a new edit reusing the same stack
 * indices is detected instead of undoing the wrong command.
 *
 * Main (GUI) thread only, like the rest of the MCP layer.
 */

/** One agent action as shown in the agentic audit trail. eventId may be
 *  empty (one is generated); agentId distinguishes simultaneous agents;
 *  label is the human-readable step name (defaults to the undo entry
 *  text, then toolName). timestampMs/revisionAfter are carried for the
 *  UI/audit trail and not used for undo decisions. */
struct AgenticStepEvent {
    QString eventId;
    QString agentId;
    QString toolName;
    QString label;
    qint64 timestampMs = 0;
    quint64 revisionAfter = 0;
};

/** One applied edit sitting above the step being assessed. agent=false
 *  means no recorded agent step covers it: a human edit (or an edit
 *  made before recording started) -- the case the warning exists for. */
struct AgenticLaterEdit {
    int stackIndex = -1;
    QString label;
    bool agent = false;
    QString eventId; // covering agent step, when agent=true
    QString agentId;
};

/** Dry-run answer for "what happens if I undo this step?" -- safe to
 *  call for every row of the audit trail on each refresh. */
struct AgenticUndoAssessment {
    bool found = false;
    bool canUndo = false;
    bool alreadyUndone = false;
    bool partiallyUndone = false;
    bool invalid = false; // wrong document, truncated stack, no entry
    bool hasHumanEditsAfter = false;
    bool needsConfirmation = false; // later edits would also be undone
    QString eventId;
    QString label;
    QString warning; // user-facing, set when needsConfirmation/invalid
    QString error;   // machine-facing reason when !found or invalid
    int firstIndex = -1;   // stack range [firstIndex, endIndex)
    int endIndex = -1;
    int currentIndex = -1; // stack->index() at assessment time
    QList<AgenticLaterEdit> laterEdits; // chronological, above the step

    QJsonObject toJson() const;
};

/** Explicit confirmations for undoing past later edits. Both default
 *  to false: undoStep() then mutates nothing and returns the warning. */
struct AgenticUndoOptions {
    bool undoLaterHumanEdits = false;
    bool undoLaterAgentSteps = false;
};

struct AgenticUndoResult {
    bool ok = false;
    bool undone = false;
    bool redone = false;
    QString eventId;
    QString warning;
    QString error;
    QStringList undoneLabels;      // top-first, incl. later edits
    QStringList undoneHumanLabels; // subset presumed human
    QStringList redoneLabels;      // redoStep only, bottom-first
    AgenticUndoAssessment assessment;

    QJsonObject toJson() const;
};

class AgenticUndoRegistry : public QObject
{
    Q_OBJECT
public:
    explicit AgenticUndoRegistry(QObject *parent = nullptr);

    /** Process-wide registry for the GUI/agentic host. Tests and
     *  headless runs may construct their own instance instead. */
    static AgenticUndoRegistry &instance();

    /** Start an agent mutation: hooks the human-edit watcher, suppresses
     *  it until endAgentStep(), returns stack->index() to pass back
     *  (-1 when no document/stack is open). */
    int beginAgentStep();

    /** Finish a successful agent mutation started with beginAgentStep().
     *  Records event -> stack range and returns the event id. Recording
     *  the same eventId twice replaces the earlier record (idempotent
     *  retry). A mutation that added no undo entry is recorded as such;
     *  assessing it explains there is nothing to undo. */
    QString endAgentStep(const AgenticStepEvent &event, int indexBefore);

    /** Abandon a beginAgentStep() bracket without recording (the
     *  mutation failed and was rolled back). Without this the
     *  human-edit watcher stays suppressed for the rest of the
     *  session and every later human edit reads as an agent edit. */
    void cancelAgentStep();

    /** recordAgentStep without the begin/end bracket, for callers that
     *  snapshot stack->index() themselves. indexBefore < 0 records a
     *  step with no undo entry. */
    QString recordAgentStep(const AgenticStepEvent &event, int indexBefore);

    /** What undoing this step would do right now. Never mutates. */
    AgenticUndoAssessment assessUndo(const QString &eventId) const;
    bool hasHumanEditsAfter(const QString &eventId) const;

    /** Undo this step (and, only with the matching options, the later
     *  edits above it). Refuses without mutating when confirmation is
     *  missing, the step is already undone, or its record no longer
     *  matches the stack. Audit-logged via permissions.h. */
    AgenticUndoResult undoStep(const QString &eventId, const AgenticUndoOptions &options = {});

    /** Redo a previously undone step, only when it is the next redoable
     *  range (linear stack: earlier undone edits must be redone first,
     *  which the error reports). Later edits undone alongside it stay
     *  redoable afterwards. */
    AgenticUndoResult redoStep(const QString &eventId);

    /** Audit-trail rows: recorded steps with live undo state, oldest
     *  first. */
    QJsonArray stepsJson() const;
    /** Newest step that canUndo right now, as {eventId, label};
     *  empty eventId when none. Scans newest-first and stops at the
     *  first hit, unlike stepsJson() which assesses every record --
     *  this is the per-event panel refresh path. */
    QPair<QString, QString> latestUndoable() const;
    int stepCount() const;
    void forgetStep(const QString &eventId);
    void clear();

Q_SIGNALS:
    void stepRecorded(const QString &eventId);
    /** A non-agent edit landed above an applied agent step: the UI can
     *  badge that step "human edits after this" immediately instead of
     *  only warning at undo time. */
    void humanEditAfterAgentStep(const QString &eventId, const QString &humanLabel);
    void humanEditDetected(const QString &humanLabel);
    void stepUndone(const QString &eventId);
    void stepRedone(const QString &eventId);

private:
    struct Record {
        AgenticStepEvent event;
        std::weak_ptr<DocUndoStack> stack;
        int firstIndex = -1;
        int endIndex = -1;
        QStringList entryLabels; // stack text per entry in the range
        bool noUndoEntry = false;
        QString note; // why noUndoEntry, when known
    };

    std::shared_ptr<DocUndoStack> currentStack() const;
    const Record *findRecord(const QString &eventId) const;
    bool coveredByAgentStep(int stackIndex, const QString &label, const DocUndoStack *stack) const;
    /** Record covering one stack entry, or nullptr. O(1) via
     *  m_recordByStackEntry; label is re-checked by the caller. */
    const Record *coveringRecord(int stackIndex, const DocUndoStack *stack) const;
    void rebuildIndexes();
    void ensureWatcher();
    void onStackIndexChanged(int newIndex);

    QList<Record> m_records; // chronological
    // Indexes over m_records, rebuilt on removal/prune and extended
    // on append (a06): findRecord/coveredByAgentStep/assessUndo used
    // to scan every recorded step per stack entry.
    QHash<QString, int> m_recordByEventId; // eventId -> m_records index
    QHash<quint64, int> m_recordByStackEntry; // (stack ptr hash, entry) -> index
    int m_agentDepth = 0;    // >0 inside begin/end or our own undo/redo
    bool m_undoInProgress = false; // undo/redo loop reentrancy guard
    std::weak_ptr<DocUndoStack> m_watched;
    int m_lastIndex = -1;
};

} // namespace Mcp
