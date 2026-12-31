/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "mcp/tools/toolregistry.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <optional>

namespace Mcp
{
namespace AgenticConflict
{

/**
 * Human x agent write conflicts for live agentic mode (Phase 19).
 * Design and integration steps: dev-docs/mcp/agentic-conflicts.md.
 *
 * The problem this closes: document revision (ids.h currentRevision())
 * is one global counter with no author, and expected_revision is
 * optional in transaction.h. An agent that read revision 40, thought
 * for a minute while the human edited in the open window, and then
 * wrote WITHOUT expected_revision silently overwrote the human's work
 * (last writer wins). Even with expected_revision, the agent could not
 * tell whether the bump was the human, another agent, itself, an undo,
 * a document switch or an id mint, so it could not explain the clash
 * or warn anyone.
 *
 * This module adds, without ever mutating the document itself:
 *
 *  1. A bounded journal of revision events with author attribution
 *     (human / agent / system / unknown), actor id, label and the
 *     scopes touched (entity ids such as "clip:<uuid>", "track:<uuid>",
 *     "bin", "timeline"). The host records every bump; see
 *     ScopedAuthor for attributing agent mutations vs GUI edits.
 *  2. assess(): the pre-write gate. It is stricter than the legacy
 *     check in exactly the cases that used to lose human work:
 *       - expected_revision present and stale, and anything other than
 *         provably-only-this-actor intervened  -> blocked;
 *       - expected_revision absent with no proven baseline while a
 *         human is present (or edited recently), or absent but this
 *         actor's last-seen revision is stale and a human intervened
 *         since                                -> blocked;
 *       - expected_revision malformed or from the future (document
 *         switch / counter reset)              -> blocked;
 *       - any intervening revision with no journal entry counts as
 *         UNKNOWN, never as "probably fine"    -> blocked.
 *     A blocked assessment mutates nothing and its error says so; the
 *     only way forward is re-read, re-plan, and retry echoing the new
 *     current revision. There is deliberately no "force" flag and no
 *     advice to omit expected_revision to get past the gate.
 *  3. A warning surface for the cases that may proceed but must not be
 *     silent (unprotected legacy write, revision advanced only by the
 *     same actor, disjoint scopes): the warning rides in the tool
 *     result JSON, goes to the registered handler (GUI toast / MCP
 *     notification), and is kept in a small recent-warnings ring for
 *     app_status / the agentic-mode banner.
 *  4. A step re-check for animated/paused execution: capture the base
 *     revision when a step is planned, re-assess right before it is
 *     applied, so a human edit made while the agent was animating or
 *     waiting for approval stops the step instead of being clobbered.
 *
 * Threading: main (GUI) thread only, like the rest of src/mcp/.
 * This module is not wired into transaction.cpp / ids.cpp yet; the
 * integrator steps (CMake line, gate call, bump attribution) are
 * listed in the dev doc. Until then it changes no behaviour.
 */

enum class Author {
    Unknown, // bump nobody attributed: treated as "someone else"
    Human,   // GUI edit, GUI undo/redo
    Agent,   // MCP mutation (actorId says which client/agent)
    System,  // document switch, id minting, load healing
};

QString authorName(Author author);
Author authorFromName(const QString &name); // unknown name -> Unknown

/**
 * How hard assess() pushes back when expected_revision is absent.
 * Present-but-stale is blocked under every policy.
 */
enum class Policy {
    /** Legacy behaviour, but never silent: an absent expected_revision
     *  may proceed and carries an "unprotected_write" warning. Only
     *  for headless single-actor use; wrong for live GUI mode. */
    LegacyOptional,
    /** Default for live mode: absent expected_revision is blocked
     *  while a human is present or edited within the recent window,
     *  and blocked whenever this actor's last-seen revision proves a
     *  human intervened. Otherwise warns and proceeds. */
    RequireWhenHumanActive,
    /** Absent expected_revision is always blocked. For clients that
     *  are known to echo revisions (the Phase 19 end state). */
    AlwaysRequire,
};

QString policyName(Policy policy);
std::optional<Policy> policyFromName(const QString &name);
void setPolicy(Policy policy);
Policy policy();

/** One attributed revision bump. revision is ids.h currentRevision()
 *  AFTER the bump. scopes are opaque ids; empty means "unknown scope",
 *  which overlaps everything (fail closed). */
struct RevisionEvent {
    quint64 revision = 0;
    Author author = Author::Unknown;
    QString actorId; // agent/client id; empty for human/system
    QString label;   // undo label / tool name, for the warning text
    QStringList scopes;
    qint64 atMs = 0; // epoch ms
    QJsonObject toJson() const;
};

/**
 * Record one bump. Call from the single bump site (ids.cpp
 * bumpRevision) with currentAuthor()/currentActorId(), or explicitly
 * via noteHumanEdit()/noteAgentEdit(). Recording the same revision
 * twice merges (scopes union, Unknown upgraded, Human never
 * downgraded) because one macro can bump several times. The journal
 * is a bounded ring; revisions that fall out of it become "unknown"
 * to assess(), which blocks rather than guesses.
 */
void recordRevision(Author author, const QString &actorId, const QString &label, const QStringList &scopes = {});
void recordRevisionAt(quint64 revision, Author author, const QString &actorId, const QString &label, const QStringList &scopes, qint64 atMs);
void noteHumanEdit(const QString &label, const QStringList &scopes = {});
void noteAgentEdit(const QString &actorId, const QString &label, const QStringList &scopes = {});

/** Document switch: forget actor baselines and the journal (revisions
 *  from the old document prove nothing about the new one), then record
 *  a System event at the current revision. Warnings are kept. */
void noteDocumentSwitch();

/**
 * Attribution scope for the integrator (RAII, nestable): wrap an agent mutation
 * (transaction.cpp runMutation) in ScopedAuthor(Agent, actorId) and
 * every bump inside it is the agent's; GUI edits outside any scope get
 * the host default (setDefaultAuthor(Human) in the GUI host, Unknown
 * headless). Nested scopes restore the previous author. Main thread
 * only; the scope must not outlive the call it wraps.
 */
class ScopedAuthor
{
public:
    ScopedAuthor(Author author, QString actorId = {});
    ~ScopedAuthor();
    ScopedAuthor(const ScopedAuthor &) = delete;
    ScopedAuthor &operator=(const ScopedAuthor &) = delete;

};

void setDefaultAuthor(Author author);
Author currentAuthor();
QString currentActorId();

/** Human presence in the live window. The GUI host sets this while
 *  agentic mode is on; assess() also treats a human edit inside the
 *  recent window (default 30 s) as "human active" even without it. */
void setHumanPresent(bool present);
bool humanPresent();
void setHumanRecentWindowMs(qint64 ms);
qint64 humanRecentWindowMs();
bool humanRecentlyActive(qint64 nowMs = -1); // -1 = now

/**
 * Remember the newest revision an actor has demonstrably seen (call
 * after read tools and after its own successful mutations). This is
 * what lets assess() block an omitted expected_revision when the
 * actor's own baseline proves a human intervened. Bounded map.
 */
void noteActorSeen(const QString &actorId, quint64 revision);
std::optional<quint64> actorLastSeen(const QString &actorId);

/** Parse expected_revision out of tool args, distinguishing the three
 *  cases the legacy gate conflated. valid=false means present but not
 *  a non-negative integer (fraction, negative, string, > 2^53): that
 *  is a client bug and must block, not be treated as absent. */
struct ExpectedRevision {
    bool present = false;
    bool valid = true;
    quint64 value = 0;
};
ExpectedRevision parseExpectedRevision(const QJsonObject &args);

enum class Verdict {
    Clear,                   // proceed, nothing to warn about
    ClearWithWarning,        // proceed, warning MUST be surfaced
    Conflict,                // blocked: someone else moved the document
    MissingExpectedRevision, // blocked: no baseline while one is required
    InvalidExpectedRevision, // blocked: malformed or future revision
};

struct Assessment {
    Verdict verdict = Verdict::Clear;
    bool mayProceed = true;
    QString code;    // stable machine code, see dev doc table
    QString message; // human/agent-readable, actionable
    quint64 currentRevision = 0;
    std::optional<quint64> expectedRevision;
    std::optional<quint64> actorLastSeenRevision;
    bool humanIntervened = false;
    bool otherAgentIntervened = false;
    bool unknownIntervened = false; // unattributed or unjournaled bump
    bool scopeOverlap = false;      // intervening scopes touch the request
    QVector<RevisionEvent> intervening; // capped, oldest first
    int interveningTotal = 0;           // before capping

    /** Structured payload for the tool result: on success the caller
     *  merges this in (warning included); on block it is the error
     *  detail. Always carries mutated:false when blocked and
     *  overwrite_prevented:true when a human edit was protected. */
    QJsonObject toJson() const;
    /** Blocked assessment as a ToolResult error. code stays
     *  "revision_conflict" for the conflict verdict so existing
     *  clients that branch on it keep working; conflict_kind carries
     *  the finer distinction (human/agent/unknown/missing/invalid). */
    ToolResult toError() const;
};

struct CheckRequest {
    QString toolName;
    QString actorId;     // the writing agent/client; empty = anonymous
    QStringList scopes;  // what this write will touch; empty = unknown
    ExpectedRevision expected;
    /** Opt-in only, and only once scope capture is complete for GUI
     *  edits too: a stale write whose intervening events all have
     *  known, disjoint scopes proceeds with a warning instead of
     *  blocking. Default false = any human intervention blocks. */
    bool allowDisjointScopes = false;
    qint64 nowMs = -1; // -1 = now; injectable for tests
};

/** The pre-write gate. Pure read: never mutates the document, the
 *  journal or actor baselines. Call emitWarning() with the result so
 *  warnings and blocks reach the human, not just the agent. */
Assessment assess(const CheckRequest &request);
/** Convenience: build the request from raw tool args. */
Assessment assessArgs(const QString &toolName, const QJsonObject &args, const QString &actorId, const QStringList &scopes = {});

/**
 * Animated/paused step guard. beginStep() captures the base revision
 * when the step is planned or shown to the human; recheckStep() runs
 * assess() again right before applying, with the base as
 * expected_revision. If the human edited during the animation, the
 * approval wait or a pause, recheck blocks and the step must be
 * re-planned against the new state — never applied over the edit.
 */
struct Step {
    QString toolName;
    QString actorId;
    QStringList scopes;
    quint64 baseRevision = 0;
};
Step beginStep(const QString &toolName, const QString &actorId, const QStringList &scopes = {});
Assessment recheckStep(const Step &step);

/** Scope overlap: exact match, "*" on either side, empty (= unknown)
 *  on either side, or ancestor/descendant via '/' ("sequence:<uuid>"
 *  overlaps "sequence:<uuid>/track:<uuid>"). */
bool scopesOverlap(const QStringList &a, const QStringList &b);

/**
 * Warning surface. emitWarning() is a no-op for a clean Clear; for
 * ClearWithWarning and every block it appends to the recent-warnings
 * ring, calls the handler (GUI toast / banner / MCP notification —
 * host's choice) and logs via qWarning. The payload is
 * Assessment::toJson() plus tool and timestamp.
 */
using WarningHandler = std::function<void(const QJsonObject &warning)>;
void setWarningHandler(WarningHandler handler);
void emitWarning(const Assessment &assessment, const QString &toolName);
QJsonObject recentWarningsJson(); // {"warnings":[...]} newest last
void clearWarnings();

/** Snapshot for app_status / the agentic-mode banner:
 *  {policy, human_present, human_recently_active, current_revision,
 *   last_human_revision, last_agent_revision, journal_size,
 *   journal_coverage_from, recent_warnings:[...]}. */
QJsonObject statusJson();

/** Forget journal, baselines, presence, warnings and policy.
 *  Tests and server shutdown only. */
void reset();

} // namespace AgenticConflict
} // namespace Mcp
