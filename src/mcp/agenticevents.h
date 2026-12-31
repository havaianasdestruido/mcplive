/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QDateTime>
#include <QMetaType>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <array>
#include <optional>

class QJsonObject;

namespace Mcp {

/**
 * One thing the agent just did (Phase 19, live agentic mode).
 *
 * Emitted by MCP tool call sites (or the transaction layer) after an
 * action lands, and consumed by the GUI to animate/show the edit as it
 * happens: move a ghost cursor to @p frame, highlight @p ids, append
 * @p summary to the activity feed. The event is a plain value snapshot;
 * it never owns document objects, so it stays valid after the entities
 * it names are edited again or deleted.
 *
 * Field conventions:
 *  - @p tool: MCP tool name that caused the action ("clip_add"), or ""
 *    for non-tool sources (undo/redo, permission prompts).
 *  - @p action: short verb, stable for filtering/animation choice
 *    ("add", "move", "trim", "delete", "undo", ...). Free-form by
 *    design; consumers must tolerate unknown values.
 *  - @p summary: one human-readable line, ready to display as-is
 *    ("Added clip 'intro.mp4' at 00:00:04:12"). No markup.
 *  - @p ids: persistent entity ids touched (ids.h format, e.g.
 *    "clip:<uuid>"), in the order the action touched them. May be
 *    empty for project-level actions.
 *  - @p frame: timeline frame the action is anchored at (start of the
 *    affected range), or -1 when the action has no timeline position.
 *  - @p revision: document revision AFTER the action (ids.h
 *    currentRevision()), or 0 when unknown/not applicable. Lets a
 *    consumer drop events that arrive after the document moved on.
 *  - @p timestamp: when the action completed, UTC. publish() fills it
 *    with the current time when left invalid.
 */
struct AgentEvent {
    QString tool;
    QString action;
    QString summary;
    QStringList ids;
    qint64 frame = -1;
    quint64 revision = 0;
    QDateTime timestamp;

    bool operator==(const AgentEvent &other) const = default;

    /** JSON form for logs / activity feeds / tests:
     *  {tool, action, summary, ids[], frame, revision, timestamp}
     *  with timestamp as ISO-8601 UTC with milliseconds ("" when
     *  invalid). revision is emitted as a JSON number, matching the
     *  rest of the MCP layer. */
    QJsonObject toJson() const;

    /** Inverse of toJson(); tolerant of missing fields (defaults
     *  above) and of a missing/unparseable timestamp (invalid). */
    static AgentEvent fromJson(const QJsonObject &json);
};

/**
 * Process-wide bus for AgentEvents (Phase 19).
 *
 * Singleton QObject: publishers call publish() (or the free
 * publishAgentEvent() below), GUI consumers connect to
 * eventPublished() and can replay the recent past from events() —
 * e.g. a panel opened mid-session shows the last actions instead of
 * starting blank. History is a fixed ring of the last RingCapacity
 * (500) events, oldest evicted first; it is session state only and
 * is never persisted with the project.
 *
 * Threading: the MCP layer runs on the main (GUI) thread and that is
 * the expected publisher/consumer arrangement (direct connections,
 * synchronous delivery in publish order). publish()/events()/clear()
 * are nevertheless safe to call from any thread: the ring is
 * mutex-guarded and the signal is emitted after the lock is
 * released, so a receiver may call back into events()/clear().
 * Cross-thread receivers get queued delivery (AgentEvent is a
 * registered metatype); direct receivers on a publishing worker
 * thread would run on that thread, so GUI code must connect with
 * Qt::QueuedConnection (or AutoConnection from the GUI thread) if
 * it ever publishes off-thread. Call instance() once from the GUI
 * thread before connecting UI, so the bus has GUI-thread affinity.
 */
class AgenticEventBus : public QObject
{
    Q_OBJECT
public:
    /** Events kept for replay; older ones are evicted silently. */
    static constexpr int RingCapacity = 500;

    static AgenticEventBus &instance();

    /** Append @p event to the ring and emit eventPublished().
     *  Fills timestamp with QDateTime::currentDateTimeUtc() when
     *  invalid. Returns the event as stored (timestamp filled), so
     *  callers can log exactly what consumers saw. */
    AgentEvent publish(AgentEvent event);

    /** Convenience overload for tool call sites. */
    AgentEvent publish(const QString &tool, const QString &action, const QString &summary, const QStringList &ids = {}, qint64 frame = -1,
                       quint64 revision = 0);

    /** Snapshot of the ring, oldest first. */
    QVector<AgentEvent> events() const;

    /** Last @p maxCount events, oldest first; maxCount <= 0 = none,
     *  larger than the ring = everything kept. */
    QVector<AgentEvent> recent(int maxCount) const;

    /** Most recent event, or nullopt when nothing was published yet
     *  (or after clear()). */
    std::optional<AgentEvent> latest() const;

    int size() const;
    bool isEmpty() const;

    /** Drop the whole history (document switch, session reset).
     *  Emits cleared() only when something was actually dropped. */
    void clear();

Q_SIGNALS:
    /** A new event landed in the ring; it is already visible via
     *  events()/latest() when this fires. */
    void eventPublished(const Mcp::AgentEvent &event);
    void cleared();

private:
    AgenticEventBus();
    ~AgenticEventBus() override = default;
    Q_DISABLE_COPY_MOVE(AgenticEventBus)

    mutable QMutex m_mutex;
    std::array<AgentEvent, RingCapacity> m_ring;
    int m_head = 0;  // next slot to write
    int m_count = 0; // valid slots, <= RingCapacity
};

/** Shorthand for AgenticEventBus::instance(). */
inline AgenticEventBus &agenticEvents()
{
    return AgenticEventBus::instance();
}

/** One-liner for tool/transaction call sites:
 *  publishAgentEvent("clip_add", "add", summary, {id}, frame, revision); */
inline AgentEvent publishAgentEvent(const QString &tool, const QString &action, const QString &summary, const QStringList &ids = {}, qint64 frame = -1,
                                    quint64 revision = 0)
{
    return AgenticEventBus::instance().publish(tool, action, summary, ids, frame, revision);
}

} // namespace Mcp

Q_DECLARE_METATYPE(Mcp::AgentEvent)
