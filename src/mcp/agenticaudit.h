/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QMutex>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>

#include <functional>
#include <optional>

namespace Mcp
{
namespace AgenticAudit
{

/**
 * Session history for the live agentic mode (PLAN.md Phase 19): an
 * append-only JSONL trail of what the agent did, plus loading, visual
 * replay planning/playback, and export.
 *
 * Relationship to the existing audit log (permissions.h auditLog):
 * that log is a flat stderr/file record of finished tool calls
 * ({ts, tool, ok, permission_mode, args}). This module is the richer,
 * session-scoped history the agentic window shows: session markers,
 * step start/finish/fail/refuse, pause/resume, undo/redo of agent
 * steps, and the state revision before/after each step (the gap
 * dev-docs/mcp/security.md section 7 calls out). It does not replace
 * auditLog; an integrator records into both, or migrates auditLog to
 * record here. Legacy auditLog lines can be loaded and replayed /
 * exported through this module (see parseJsonLines).
 *
 * On-disk format: JSON Lines, one compact JSON object per line,
 * UTF-8, schema version 1:
 *   {v, seq, session_id, ts, kind, tool, step_id, summary, ok,
 *    revision_before, revision_after, duration_ms, args, details}
 * Optional fields are omitted when unset. `seq` is monotonic within
 * the file (resumed across restarts when appending to an existing
 * file); `ts` is UTC ISO-8601 with milliseconds.
 *
 * Redaction: args/details are summarized on record and again on
 * export, with the same rules as permissions.cpp summarizeArgs
 * (credential-looking keys redacted, strings truncated at 200 chars,
 * arrays at 20 entries, nesting at depth 3). The history is a record
 * of what was asked, not a copy of the payload.
 *
 * Replay means VISUAL replay: re-presenting the recorded steps in
 * order with their relative timing (ghost cursor, step list, undo
 * trail) in the agentic window. It never re-executes tools: args are
 * redacted/truncated, destructive calls needed a confirm_token that
 * must not be replayed, and the document has moved on. Re-execution,
 * if ever wanted, is a new session through the normal permission
 * gate, not a replay.
 *
 * Threading: record()/events() are mutex-guarded and may be called
 * from any thread. The Replayer drives a QTimer and must live on a
 * thread with a running event loop (the GUI thread in practice).
 * Nothing here throws (the app builds with -fno-exceptions); failures
 * are reported through return values and error strings.
 */

enum class EventKind {
    SessionStarted,
    SessionEnded,
    StepStarted,
    StepCompleted,
    StepFailed,
    StepRefused, // permission / confirmation / revision gate said no
    StepUndone,
    StepRedone,
    Paused,
    Resumed,
    Note,
    Unknown, // kind string from a newer schema; preserved in kindRaw
};

QString eventKindName(EventKind kind);
EventKind eventKindFromName(const QString &name);

struct Event {
    quint64 seq = 0; // 0 until recorded/loaded
    QString sessionId;
    QDateTime timestampUtc;
    EventKind kind = EventKind::Note;
    QString kindRaw; // original kind string when kind == Unknown
    QString tool;    // MCP tool name, empty for session/pause markers
    QString stepId;  // stable per-step id chosen by the integrator
    QString summary; // one human-readable line for the trail UI
    std::optional<bool> ok;
    std::optional<qint64> revisionBefore;
    std::optional<qint64> revisionAfter;
    std::optional<qint64> durationMs;
    QJsonObject args;    // summarized (redacted/truncated) on record
    QJsonObject details; // summarized likewise; free-form extras

    QJsonObject toJson() const;
    // Parses one schema-v1 object. Returns nullopt and sets *error on
    // a structurally invalid record (missing kind/ts). Unknown kinds
    // and unknown fields are tolerated for forward compatibility.
    static std::optional<Event> fromJson(const QJsonObject &object, QString *error = nullptr);
};

// Same summarization as the audit log in permissions.cpp. Exposed so
// integrators can preview exactly what will be stored/shown.
QJsonObject summarizeForHistory(const QJsonObject &object);

struct LoadResult {
    QVector<Event> events; // file order preserved
    QStringList errors;    // one entry per skipped line, with line no.
    QStringList warnings;  // non-fatal: newer schema, seq regression
    int skippedLines = 0;
    bool ok() const { return errors.isEmpty(); }
};

// Parse JSONL content. Blank lines are ignored. Corrupt lines are
// skipped and reported, never fatal: a history truncated by a crash
// mid-write still yields every complete line before it. Legacy
// auditLog lines ({ts, tool, ok, permission_mode, args}, no kind)
// are imported as StepCompleted/StepFailed with the permission mode
// kept in details.
LoadResult parseJsonLines(const QByteArray &content);
LoadResult loadFile(const QString &path, QString *error = nullptr);

// Filter helper for the trail UI / export. Empty sessionId and empty
// kinds mean "no filtering on that axis".
QVector<Event> filterEvents(const QVector<Event> &events, const QString &sessionId = QString(),
                            const QVector<EventKind> &kinds = {});

struct Stats {
    int total = 0;
    int sessions = 0;
    int stepsCompleted = 0;
    int stepsFailed = 0;
    int stepsRefused = 0;
    int stepsUndone = 0;
    qint64 spanMs = 0; // last minus first timestamp, 0 if unknown
    QStringList toolsUsed; // sorted, unique, non-empty
};

Stats computeStats(const QVector<Event> &events);

/**
 * One session's history: in-memory ring plus optional JSONL file.
 *
 * The file is opened in append mode per record and flushed before
 * record() returns, so a crash loses at most the record being
 * written. Parent directories are NOT created implicitly; open()
 * fails with an actionable error instead, so a typo'd path cannot
 * silently scatter history files. Recording without a file (pure
 * in-memory, e.g. tests or a session the user opted out of
 * persisting) is supported: leave filePath empty.
 */
class Log
{
public:
    // Empty sessionId mints a fresh UUID. maxInMemory caps the ring
    // (oldest dropped, counted by droppedInMemory()); the file, when
    // configured, always keeps everything. 0 means unlimited.
    explicit Log(QString sessionId = QString(), int maxInMemory = 10000);

    QString sessionId() const;
    QString filePath() const;
    // Validates the path (parent must exist), resumes seq after the
    // highest seq already in the file, and remembers the path for
    // record(). Empty path detaches the file. Returns false + *error
    // on failure and leaves the previous configuration untouched.
    bool setFilePath(const QString &path, QString *error = nullptr);
    QString lastError() const;

    // Stamps seq/session/timestamp (when unset), summarizes
    // args/details, appends to memory and file. Returns the stored
    // event. A file failure does not lose the in-memory record; it is
    // reported via lastError() and *fileOk when given.
    Event record(Event event, bool *fileOk = nullptr);

    // Convenience markers so call sites stay one line each.
    Event beginSession(const QString &summary = QString(), const QJsonObject &details = {});
    Event endSession(const QString &summary = QString(), const QJsonObject &details = {});
    Event stepStarted(const QString &tool, const QString &stepId, const QString &summary,
                      const QJsonObject &args = {}, std::optional<qint64> revisionBefore = std::nullopt);
    Event stepFinished(const QString &tool, const QString &stepId, bool ok, const QString &summary,
                       std::optional<qint64> revisionAfter = std::nullopt,
                       std::optional<qint64> durationMs = std::nullopt, const QJsonObject &details = {});
    Event stepRefused(const QString &tool, const QString &stepId, const QString &summary,
                      const QJsonObject &details = {});
    Event paused(const QString &summary = QString());
    Event resumed(const QString &summary = QString());
    Event note(const QString &summary, const QJsonObject &details = {});

    QVector<Event> events() const;
    int droppedInMemory() const;

private:
    mutable QMutex m_mutex;
    QString m_sessionId;
    QString m_filePath;
    QString m_lastError;
    quint64 m_nextSeq = 1;
    int m_maxInMemory;
    int m_dropped = 0;
    QVector<Event> m_events;
};

// --- Replay ---------------------------------------------------------------

struct ReplayOptions {
    double speed = 1.0;      // 1 = recorded timing, 2 = twice as fast
    bool instant = false;    // every delay 0 (step through manually)
    qint64 minGapMs = 0;     // floor per inter-step delay
    qint64 maxGapMs = 2500;  // cap: idle thinking time is not replayed
    qint64 defaultGapMs = 350; // used when timestamps are missing/equal
    bool includeSessionMarkers = false;
    bool includeFailed = true; // failed/refused steps are part of the story
    bool includeNotes = true;
};

struct ReplayStep {
    Event event;
    qint64 delayBeforeMs = 0; // wait this long after the previous step
    qint64 offsetMs = 0;      // cumulative delay from replay start
};

// Pure function: recorded events -> timed plan. Input order is kept
// (the file's seq order is the truth; timestamps only set pacing).
QVector<ReplayStep> buildReplayPlan(const QVector<Event> &events, const ReplayOptions &options = {});

/**
 * Plays a replay plan on a QTimer, invoking a callback per step.
 * Pause/resume/stop and single-stepping map directly onto the
 * agentic window's transport controls. The callback runs on the
 * timer's thread and may call pause()/stop() reentrantly.
 */
class Replayer
{
public:
    using StepCallback = std::function<void(const ReplayStep &step, int index, int total)>;
    using FinishedCallback = std::function<void(bool completed)>; // false = stopped early

    Replayer();
    ~Replayer();
    Replayer(const Replayer &) = delete;
    Replayer &operator=(const Replayer &) = delete;

    // Replaces any current plan and starts from the first step.
    // An empty plan finishes immediately (completed=true).
    void start(QVector<ReplayStep> plan, StepCallback onStep, FinishedCallback onFinished = {});
    void pause();
    void resume();
    void stop(); // fires onFinished(false) if a plan was active
    // While paused (or before start), emit the next step immediately.
    // Returns false when there is nothing left to emit.
    bool stepOnce();

    bool isPlaying() const { return m_playing; }
    bool isPaused() const { return m_paused; }
    int nextIndex() const { return m_index; }
    int total() const { return m_plan.size(); }

private:
    void scheduleNext();
    void emitCurrent();

    QTimer m_timer;
    QVector<ReplayStep> m_plan;
    StepCallback m_onStep;
    FinishedCallback m_onFinished;
    int m_index = 0;
    bool m_playing = false;
    bool m_paused = false;
};

// --- Export ---------------------------------------------------------------

enum class ExportFormat {
    Json,      // {schema, exported_at, stats, events:[...]}
    JsonLines, // same lines as the on-disk history
    Markdown,  // human-readable session report (table + stats header)
    Csv,       // seq,ts,kind,tool,step_id,ok,summary,... for spreadsheets
};

QString exportFormatName(ExportFormat format);
std::optional<ExportFormat> exportFormatFromName(const QString &name);
QString exportFileExtension(ExportFormat format); // "json"/"jsonl"/"md"/"csv"

// Args/details are re-summarized on export, so exporting a history
// file written by something else cannot leak credential-looking
// values that were stored raw.
QByteArray exportEvents(const QVector<Event> &events, ExportFormat format);

// Atomic write (QSaveFile): a failed export never truncates an
// existing file. Parent directory must exist.
bool writeExport(const QVector<Event> &events, ExportFormat format, const QString &path,
                 QString *error = nullptr);

} // namespace AgenticAudit
} // namespace Mcp
