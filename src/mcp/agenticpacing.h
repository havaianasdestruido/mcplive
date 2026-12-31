/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>

#include <deque>
#include <functional>
#include <vector>

namespace Mcp
{
namespace AgenticPacing
{

/**
 * Presentation pacing for the live agentic mode (Phase 19, PLAN.md).
 *
 * The one hard rule of this module: **pacing never delays a mutation.**
 * By the time a VisualStep is enqueued, the edit it describes has
 * already been applied to the document by the normal MCP write path
 * (transaction/undo included). This queue only schedules the *visual
 * replay* of that edit in the editor window — ghost cursor travel,
 * clip highlight, cut/move/effect animation, "agent is doing X" label.
 *
 * Consequences of that rule, all deliberate:
 *  - enqueue() is non-blocking and never runs the presenter inline, so
 *    it is safe to call from inside a mutation: it appends/replaces in
 *    a deque, arms a timer and returns. Presentation happens later,
 *    from the event loop (or from an explicit presentNext()/flush()).
 *  - There is no backpressure. If the agent edits faster than the
 *    window can animate, the queue coalesces and then drops *visual*
 *    steps; the document is always already correct. Dropping a step
 *    loses an animation, never an edit.
 *  - Pausing presentation (user wants to look around) pauses only the
 *    animation. Mutations keep landing; the backlog coalesces and can
 *    be flushed or discarded on resume.
 *  - With no presenter installed (headless, window closed) steps still
 *    drain and are counted, so the queue can never grow unboundedly
 *    just because nobody is watching.
 *
 * Modes (PLAN.md Fase 19: "tempo real, acelerado, instantâneo"):
 *  - Instant:    every step presented with duration 0, whole backlog
 *                drained on the next event-loop tick. Final visual
 *                state only, no animation.
 *  - Accelerated: nominal step durations divided by speedFactor
 *                (default 4x), floored at one frame so motion stays
 *                readable instead of strobing.
 *  - RealTime:   nominal durations as authored, clamped to
 *                [minStepMs, maxStepMs] so a tiny or huge nominal
 *                value cannot make the replay invisible or stuck.
 *
 * Catch-up: in Accelerated/RealTime, once the backlog passes
 * catchUpBacklog the effective durations shrink proportionally, and
 * past hardCoalesceBacklog every step collapses to one frame. The
 * replay therefore always converges back to "now" instead of lagging
 * further and further behind a fast agent.
 *
 * Coalescing: steps sharing a non-empty coalesceKey (convention:
 * "<kind>:<entity-id>", e.g. "move:clip:42", "effect:clip:42:blur")
 * describe successive states of the same visual thing. A newer step
 * replaces the pending older one in place — same queue position, so
 * ordering against other entities is preserved — and only the final
 * state is animated. A step with barrier=true (cut, delete, undo,
 * sequence switch: moments the user must see happen) is never
 * coalesced away and blocks coalescing across it, so e.g.
 * move -> cut -> move stays three visible beats.
 *
 * Threading: main (GUI) thread only, like the rest of the MCP layer.
 * The presenter callback runs on that thread, must return quickly,
 * must be purely visual (never mutate the document — the mutation
 * already happened) and may enqueue further steps; re-entrant
 * enqueue during presentation is handled.
 */

enum class Mode {
    Instant,
    Accelerated,
    RealTime,
};

/** "instant" | "accelerated" | "real-time" (stable wire/config names). */
QString modeName(Mode mode);
/** Parses modeName() output plus "realtime"/"real_time" aliases.
 *  Returns false (and leaves @p out untouched) on unknown input. */
bool modeFromName(const QString &name, Mode &out);

/** Nominal duration used when a step does not author one. */
inline constexpr int kDefaultNominalMs = 450;

struct PacingConfig {
    Mode mode = Mode::Accelerated;
    double speedFactor = 4.0; ///< Accelerated only; clamped [1, 32].
    int minStepMs = 90; ///< RealTime floor.
    int maxStepMs = 1600; ///< RealTime/Accelerated ceiling per step.
    int frameFloorMs = 16; ///< Accelerated/catch-up floor (~60 fps).
    int maxPending = 240; ///< Hard cap; overflow coalesces, then drops.
    int catchUpBacklog = 24; ///< Backlog where durations start shrinking.
    int hardCoalesceBacklog = 96; ///< Backlog where steps become 1 frame.

    /** Clamp every field into a sane range (call after editing). */
    void sanitize();
    QJsonObject toJson() const;
    /** Partial update from JSON (settings / future MCP tool params):
     *  absent keys keep the current values, unknown keys are ignored,
     *  wrong-typed or unknown-mode values set *ok=false and are
     *  skipped. Always sanitizes before returning. */
    void applyJson(const QJsonObject &json, bool *ok = nullptr);
};

/** One visual replay beat for an already-applied mutation. */
struct VisualStep {
    quint64 sequence = 0; ///< Assigned by the queue on enqueue.
    QString kind; ///< "move", "cut", "effect", "cursor", ... (free-form)
    QString label; ///< Human line for the agentic HUD ("Cortando clipe…").
    QString coalesceKey; ///< Empty = never coalesce. See header docs.
    bool barrier = false; ///< Must be seen; never coalesced away/across.
    int nominalDurationMs = kDefaultNominalMs; ///< RealTime duration.
    QJsonObject payload; ///< Opaque presenter data (ids, rects, colors).
    qint64 enqueuedAtMs = 0; ///< Stamped by the queue (epoch ms).

    QJsonObject toJson() const;
};

/**
 * Effective on-screen duration of one step. Pure function (no queue
 * state) so the pacing policy is unit-testable without an event loop.
 * @p backlog is the number of steps still pending behind this one.
 * Instant always returns 0.
 */
int effectiveDurationMs(const PacingConfig &config, int nominalDurationMs, int backlog);

struct PacingStats {
    quint64 enqueued = 0;
    quint64 presented = 0;
    quint64 coalesced = 0; ///< Pending steps replaced by a newer state.
    quint64 dropped = 0; ///< Visual steps lost to overflow (never edits).
    quint64 discarded = 0; ///< Pending steps thrown away on purpose.

    QJsonObject toJson() const;
};

/**
 * FIFO of pending visual steps with mode-based pacing.
 *
 * Presentation model: presentNext() pops the front step, hands it to
 * the presenter with its effective duration, then waits that duration
 * (QTimer) before presenting the following step. In Instant mode the
 * wait is 0 and the whole backlog drains in one tick, capped per tick
 * so a presenter that enqueues cannot starve the event loop.
 */
class PacingQueue : public QObject
{
    Q_OBJECT
public:
    /** Receives each step exactly once, in order, with the duration
     *  the animation should take (0 = show final state immediately).
     *  Purely visual; see the threading/contract notes above. */
    using Presenter = std::function<void(const VisualStep &step, int durationMs)>;

    explicit PacingQueue(QObject *parent = nullptr);

    void setPresenter(Presenter presenter);
    bool hasPresenter() const;

    PacingConfig config() const;
    /** Replaces the config (sanitized). Takes effect from the next
     *  step; switching to Instant drains the backlog next tick, and
     *  any in-progress wait is shortened to match the new mode. */
    void setConfig(const PacingConfig &config);
    void setMode(Mode mode);
    Mode mode() const;
    /** Accelerated speed multiplier, clamped [1, 32]. */
    void setSpeedFactor(double factor);

    /**
     * Queue the visual replay of an already-applied mutation.
     * Non-blocking, never presents inline, never fails: on overflow
     * the oldest visual steps are coalesced/dropped instead.
     * Returns the sequence number of the step that will be presented
     * (the pre-existing one when this step coalesced into it).
     */
    quint64 enqueue(VisualStep step);

    /** Pause/resume the *animation only*. Mutations are unaffected;
     *  steps keep enqueueing (and coalescing) while paused. */
    void setPresentationPaused(bool paused);
    bool presentationPaused() const;

    /** Present the front step right now, ignoring the timer. Works
     *  while paused (single-step button). False when queue is empty. */
    bool presentNext();
    /** Collapse duplicates, then present everything left at duration
     *  0, synchronously. For shutdown, window close, "skip animation".
     *  Explicit caller choice — the only synchronous drain. */
    void flush();
    /** Throw the pending animation away (document untouched). */
    void discardPending();

    int pendingCount() const;
    bool isIdle() const; ///< Nothing pending and nothing animating.
    /** Copy of up to @p limit pending steps, front first (HUD "next"). */
    std::vector<VisualStep> pendingSnapshot(int limit = 8) const;
    /** Rough ms until the backlog finishes at the current mode. */
    int estimatedDrainMs() const;
    PacingStats stats() const;
    /** Config + stats + backlog, for HUD/debug/MCP status surfaces. */
    QJsonObject statusJson() const;

Q_SIGNALS:
    void modeChanged(Mcp::AgenticPacing::Mode mode);
    void backlogChanged(int pending);
    void stepPresented(quint64 sequence, int durationMs);
    void queueDrained();

private:
    void armTimer(int delayMs);
    void onTimer();
    /** Collapse same-key duplicates (barrier-segmented), keeping the
     *  last state of each key. Returns how many steps were removed. */
    int collapseDuplicates();
    void enforceCap();
    void emitBacklogIfChanged();

    PacingConfig m_config;
    Presenter m_presenter;
    std::deque<VisualStep> m_pending;
    QTimer m_timer;
    quint64 m_nextSequence = 1;
    PacingStats m_stats;
    bool m_paused = false;
    bool m_animating = false; ///< A step was presented, wait in progress.
    bool m_presenting = false; ///< Inside the presenter callback.
    bool m_deferScheduling = false; ///< onTimer owns the next arm.
    int m_lastBacklogEmitted = 0;
};

} // namespace AgenticPacing
} // namespace Mcp
