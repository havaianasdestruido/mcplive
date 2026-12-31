/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "tools/toolregistry.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QWaitCondition>

class QTimer;

namespace Mcp
{

/**
 * Pause/resume gate for MCP mutations (Phase 19, agentic live mode).
 *
 * The human watching the agent work in the editor window can pause the
 * agent: while paused, no MCP mutation may start. Read tools are never
 * gated (the human and the agent can keep inspecting the project), a
 * mutation already executing is never interrupted mid-macro (pausing
 * takes effect at the next mutation boundary, so the undo stack never
 * sees a half-applied step), and the human's own editing -- including
 * their Ctrl+Z -- is untouched: only calls funnelled through
 * runMutation()/runUndoStep() (transaction.h) consult this gate.
 *
 * Two ways for a mutation to meet a closed gate, because MCP dispatch
 * runs on the main (GUI) thread:
 *
 *  - checkMutation(): non-blocking. Returns false with a retryable
 *    ToolResult {code:"agentic_paused", retryable:true,
 *    retry_after_ms, paused_for_ms, auto_resume_in_ms?, reason?,
 *    generation} and mutates nothing. This is the recommended wiring
 *    on the main thread, mirroring the existing "busy" fail-fast in
 *    transaction.cpp: the client retries after the human resumes
 *    instead of holding a request (and the GUI thread) hostage for an
 *    unknown human-scale duration.
 *  - waitForResume(): blocks the calling thread until resume,
 *    auto-resume or timeout. On a worker thread this is a plain
 *    QWaitCondition wait. On the GUI thread it pumps the event loop in
 *    short slices (the elicitation precedent in mcpgui.cpp), because a
 *    frozen event loop could never deliver the human's Resume click.
 *    Pumping lets read tools and manual editing proceed; a second
 *    mutation arriving reentrantly on the same thread fails fast
 *    (returns false immediately) instead of nesting a second pump.
 *
 * Timeouts (all monotonic, QElapsedTimer; wall-clock changes cannot
 * extend or shorten a pause):
 *
 *  - Auto-resume: pause(reason, autoResumeAfterMs) with a positive
 *    value reopens the gate by itself when the deadline passes, so a
 *    forgotten pause cannot wedge the agent forever. The default (0)
 *    pauses until resume() -- the UI should pass an explicit deadline
 *    and show the countdown if it wants one, and can extend it by
 *    calling pause() again while already paused. Expiry is evaluated
 *    lazily on every gate query (correct even with no event loop
 *    running) and also driven by an internal QTimer so waiters and
 *    signal listeners wake up on time.
 *  - Wait timeout: waitForResume(timeoutMs) gives up after timeoutMs
 *    (<= 0 means "check once, do not wait"). Waits are clamped to
 *    kMaxWaitTimeoutMs so a caller cannot park a thread -- or, on the
 *    GUI thread, a pumped event loop -- indefinitely.
 *
 * dry_run is exempt: it mutates nothing, and letting the agent validate
 * a plan while paused is useful. The args overload of checkMutation()
 * implements the exemption; callers wiring waitForResume() must apply
 * the same check themselves (see REPORT integration snippet).
 *
 * Wiring order in runMutation()/runUndoStep() matters: consult the
 * gate BEFORE checkPermission() and the expected_revision gate.
 * Pausing must not burn a single-use confirm_token, and a revision
 * checked before a long wait would be stale by the time the gate
 * opens; both gates must evaluate the state the mutation will
 * actually run against.
 *
 * Threading: every public method is thread-safe (mutex + wait
 * condition). pause()/resume() are expected from the GUI thread,
 * checkMutation()/waitForResume() from wherever mutations dispatch.
 * Signals are emitted outside the internal lock; connect from the GUI
 * thread and Qt queues delivery when the change came from elsewhere.
 * Create/touch instance() first on the GUI thread so the auto-resume
 * QTimer lives there. Separate instances are independent (tests).
 */
struct AgenticGateStatus {
    bool paused = false;
    QString reason; // human-supplied, may be empty
    qint64 pausedForMs = 0; // 0 when running
    qint64 autoResumeInMs = -1; // -1: no auto-resume deadline
    quint64 generation = 0; // bumps on every pause/extend/resume
    int waitingCount = 0; // threads currently in waitForResume()
    QString waitingTool; // most recent waiter, empty when none

    QJsonObject toJson() const;
};

class AgenticGate : public QObject
{
    Q_OBJECT
public:
    /** Suggested wait for waitForResume() callers that want one. */
    static constexpr int kDefaultWaitTimeoutMs = 30000;
    /** Hard cap for any single waitForResume() call. */
    static constexpr int kMaxWaitTimeoutMs = 120000;
    /** Hard cap for an auto-resume deadline (24 h). */
    static constexpr qint64 kMaxAutoResumeMs = 24LL * 60 * 60 * 1000;
    /** retry_after_ms suggested to clients when no deadline is known. */
    static constexpr qint64 kSuggestedRetryMs = 5000;

    explicit AgenticGate(QObject *parent = nullptr);
    ~AgenticGate() override;

    /** Process-wide gate the editor UI and the mutation funnel share. */
    static AgenticGate &instance();

    /**
     * Close the gate. @p reason is shown to the agent (and may be
     * shown in the UI); @p autoResumeAfterMs > 0 reopens the gate
     * automatically after that long (clamped to kMaxAutoResumeMs),
     * <= 0 pauses until resume(). Calling pause() while already
     * paused updates reason/deadline (deadline counts from this call)
     * -- that is how the UI extends a pause. Returns true when the
     * gate transitioned running -> paused, false when it was already
     * paused (state still updated).
     */
    bool pause(const QString &reason = {}, qint64 autoResumeAfterMs = 0);

    /** Reopen the gate and wake every waiter. False if not paused. */
    bool resume();

    /** pause()/resume() by flag, for a checkable UI action. */
    bool setPaused(bool paused, const QString &reason = {}, qint64 autoResumeAfterMs = 0);

    /** True while paused; an expired auto-resume deadline reads false. */
    bool isPaused() const;

    /** Snapshot for the UI / app_status. Expired pauses read running. */
    AgenticGateStatus status() const;

    /**
     * Non-blocking mutation gate. True: proceed. False: @p error is a
     * retryable "agentic_paused" ToolResult for the client and nothing
     * may be mutated. The args overload also passes dry_run calls.
     */
    bool checkMutation(const QString &tool, ToolResult &error) const;
    bool checkMutation(const QString &tool, const QJsonObject &args, ToolResult &error) const;

    /**
     * Block until the gate opens or @p timeoutMs passes (clamped to
     * kMaxWaitTimeoutMs; <= 0 checks once). True: gate is open, the
     * mutation may proceed (still re-run permission/revision gates --
     * the project may have changed while waiting). False: timed out
     * still paused, or a reentrant call on a thread already waiting;
     * pair with pausedError() for the client-facing result.
     * @p tool only labels the waiter in status().
     */
    bool waitForResume(int timeoutMs = kDefaultWaitTimeoutMs, const QString &tool = {});

    /** The retryable ToolResult checkMutation() produces, for callers
     * that waited (waitForResume) or otherwise gate manually. */
    ToolResult pausedError(const QString &tool) const;

Q_SIGNALS:
    /** Gate opened or closed (auto-resume included). Emitted outside
     * the lock, so under concurrent pause/resume it is a hint, not a
     * serialization: status() is authoritative. */
    void pausedChanged(bool paused);
    /** Any status change: pause, extend, resume, waiter count. */
    void statusChanged();

private:
    // Lazy auto-resume expiry. Caller holds m_mutex. Returns true when
    // this call performed the expiry transition (caller then wakes
    // waiters and emits signals after unlocking).
    bool expireIfDueLocked() const;
    // (Re)arm/stop the auto-resume QTimer on this object's thread.
    void armAutoResumeTimer(qint64 delayMs);
    void onAutoResumeTimer();

    mutable QMutex m_mutex;
    mutable QWaitCondition m_resumed;
    mutable bool m_paused = false;
    mutable QString m_reason;
    mutable QElapsedTimer m_pausedSince; // valid while m_paused
    mutable qint64 m_autoResumeAfterMs = 0; // 0: no deadline
    mutable quint64 m_generation = 0;
    mutable int m_waitingCount = 0;
    mutable QString m_waitingTool;
    QTimer *m_autoResumeTimer = nullptr;
};

} // namespace Mcp
