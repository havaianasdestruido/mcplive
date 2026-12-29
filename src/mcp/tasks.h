/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <functional>
#include <optional>

namespace Mcp
{
namespace Tasks
{

/**
 * MCP Tasks extension (io.modelcontextprotocol/tasks), modern era only
 * (2026-07-28; PLAN.md section 2.7 / D10). Long operations (render,
 * analysis, transcription -- the a2-jobs registry) are exposed as tasks
 * a client can poll instead of holding a request open for minutes.
 *
 * Shape notes (under-pinned on purpose): the dated extension schema is
 * not vendored in this repo, so field names follow the known MCP tasks
 * vocabulary (taskId, status, statusMessage, createdAt, lastUpdatedAt,
 * ttl, pollInterval) and the research notes in the plan: polling via
 * tasks/get, client input via tasks/update, cancellation via
 * tasks/cancel. tasks/list and tasks/result exist here as honest
 * conveniences (the modern extension reportedly drops both; list is a
 * superset a strict client never calls, result is non-blocking and
 * answers immediately with the task state or its stored result).
 * Verify against the dated schema before tightening (PLAN.md warning).
 *
 * Legacy era: no tasks. Dispatch answers -32601 pointing at the jobs
 * tool; the capability is advertised only in modern server/discover.
 *
 * Threading: main thread only, like the rest of the MCP layer. Job
 * progress callbacks from worker threads must hop to the main thread
 * before calling updateProgress()/complete()/fail().
 */

enum class Status {
    Working,
    InputRequired,
    Completed,
    Failed,
    Cancelled,
};

/** Wire name for a status: working/input_required/completed/failed/cancelled. */
QString statusName(Status status);

/** One task as the job layer registers it. taskId is minted by
 *  registerTask() when empty ("task:<uuid>"); jobId links back to the
 *  a2-jobs registry entry (may equal taskId). ttlMs/pollIntervalMs are
 *  hints echoed to the client. */
struct TaskRecord {
    QString taskId;
    QString jobId;
    QString kind; // render / analyze / transcribe / proxy / ...
    QString title;
    Status status = Status::Working;
    QString statusMessage;
    double progress = 0; // 0..total, or 0..1 when total <= 0
    double total = 0;    // <= 0 = unknown total
    int ttlMs = 3600000;
    int pollIntervalMs = 1000;
    QJsonObject result; // stored tools/call-shaped result on completion
    QString error;      // failure message when status == Failed
    // Cooperative cancel hook into the job layer; empty = cancel only
    // flips state (documented in the tasks/cancel result).
    std::function<void()> cancelHook;
    // Client input hook for tasks/update (e.g. MRTR answers); receives
    // the update params object. Empty = input stored, status unchanged.
    std::function<void(const QJsonObject &)> inputHook;
};

/** Register (or replace) a task; returns its taskId. createdAt /
 *  lastUpdatedAt are stamped here (UTC ISO-8601). Bounded registry:
 *  oldest terminal tasks are evicted past 256 entries. */
QString registerTask(TaskRecord record);

/** Job-layer progress callback target: update progress/message and, if
 *  a progressToken was bound via bindProgressToken(), emit
 *  notifications/progress to that client. Unknown ids are ignored. */
void updateProgress(const QString &taskId, double progress, double total, const QString &message = QString());
void setStatus(const QString &taskId, Status status, const QString &message = QString());
void complete(const QString &taskId, const QJsonObject &result, const QString &message = QString());
void fail(const QString &taskId, const QString &error);
bool cancel(const QString &taskId); // false when unknown or already terminal

bool exists(const QString &taskId);
int taskCount();
void reset(); // tests/shutdown

/** tasks/get result object for one task (empty when unknown). */
QJsonObject taskJson(const QString &taskId);

/** Capability object for modern server/discover:
 *  {"io.modelcontextprotocol/tasks": {}} under capabilities.extensions. */
QJsonObject extensionsCapability();

// --- Progress notifications ---------------------------------------------
// A client asks for progress by sending params._meta.progressToken on
// the tools/call that starts the job. The server hook binds that token
// to the task the call created; updateProgress() then pushes
// notifications/progress {progressToken, progress, total?, message?}
// through the sink. Works in both eras (legacy: stream/SSE; modern:
// the response stream) -- the sink is the transport send function.

using SendFunction = std::function<void(const QJsonObject &message)>;

/** Install the transport send function for progress notifications
 *  (headless stdio / GUI socket). Empty function clears it; progress
 *  is then only visible via tasks/get polling. */
void setProgressSink(SendFunction send);

/** Bind a client's progressToken (string or number) to a task. */
void bindProgressToken(const QString &taskId, const QJsonValue &progressToken);

/** Build one notifications/progress message (exposed for tests). */
QJsonObject progressNotification(const QJsonValue &progressToken, double progress, double total, const QString &message);

// --- Dispatch -------------------------------------------------------------
/**
 * Handles tasks/get|list|cancel|result|update. Full message in, full
 * response out; std::nullopt when the method is not a tasks method
 * (caller continues dispatch). @p modern false (legacy) answers every
 * tasks method with -32601 pointing at the jobs tool.
 */
std::optional<QJsonObject> handleMessage(const QJsonObject &message, bool modern);

} // namespace Tasks
} // namespace Mcp
