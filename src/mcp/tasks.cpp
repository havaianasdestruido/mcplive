/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "tasks.h"

#include "protocol/protocol.h"

#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QStringList>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <vector>

namespace
{

struct Entry {
    Mcp::Tasks::TaskRecord record;
    QString createdAt;
    QString lastUpdatedAt;
    QJsonValue progressToken; // undefined when unbound
    QJsonObject lastInput;    // last tasks/update params, for polling clients
};

QHash<QString, Entry> &registry()
{
    static QHash<QString, Entry> entries;
    return entries;
}

std::vector<QString> &insertionOrder()
{
    static std::vector<QString> order;
    return order;
}

Mcp::Tasks::SendFunction &progressSink()
{
    static Mcp::Tasks::SendFunction sink;
    return sink;
}

QString nowIso()
{
    return QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
}

bool isTerminal(Mcp::Tasks::Status status)
{
    return status == Mcp::Tasks::Status::Completed || status == Mcp::Tasks::Status::Failed
        || status == Mcp::Tasks::Status::Cancelled;
}

void touch(Entry &entry)
{
    entry.lastUpdatedAt = nowIso();
}

void emitProgress(const Entry &entry)
{
    if (!progressSink() || entry.progressToken.isUndefined() || entry.progressToken.isNull()) {
        return;
    }
    progressSink()(Mcp::Tasks::progressNotification(entry.progressToken, entry.record.progress, entry.record.total,
                                                    entry.record.statusMessage));
}

QJsonObject entryJson(const Entry &entry)
{
    const Mcp::Tasks::TaskRecord &r = entry.record;
    QJsonObject task;
    task.insert(QStringLiteral("taskId"), r.taskId);
    if (!r.jobId.isEmpty()) {
        task.insert(QStringLiteral("jobId"), r.jobId);
    }
    if (!r.kind.isEmpty()) {
        task.insert(QStringLiteral("kind"), r.kind);
    }
    if (!r.title.isEmpty()) {
        task.insert(QStringLiteral("title"), r.title);
    }
    task.insert(QStringLiteral("status"), Mcp::Tasks::statusName(r.status));
    if (!r.statusMessage.isEmpty()) {
        task.insert(QStringLiteral("statusMessage"), r.statusMessage);
    }
    task.insert(QStringLiteral("createdAt"), entry.createdAt);
    task.insert(QStringLiteral("lastUpdatedAt"), entry.lastUpdatedAt);
    task.insert(QStringLiteral("ttl"), r.ttlMs);
    task.insert(QStringLiteral("pollInterval"), r.pollIntervalMs);
    QJsonObject progress;
    progress.insert(QStringLiteral("progress"), r.progress);
    if (r.total > 0) {
        progress.insert(QStringLiteral("total"), r.total);
    }
    task.insert(QStringLiteral("progress"), progress);
    if (r.status == Mcp::Tasks::Status::Failed && !r.error.isEmpty()) {
        task.insert(QStringLiteral("error"), r.error);
    }
    return task;
}

} // namespace

namespace Mcp
{
namespace Tasks
{

QString statusName(Status status)
{
    switch (status) {
    case Status::Working:
        return QStringLiteral("working");
    case Status::InputRequired:
        return QStringLiteral("input_required");
    case Status::Completed:
        return QStringLiteral("completed");
    case Status::Failed:
        return QStringLiteral("failed");
    case Status::Cancelled:
        return QStringLiteral("cancelled");
    }
    return QStringLiteral("working");
}

QString registerTask(TaskRecord record)
{
    // A worker's 0/0 must not poison the task JSON (same rule as jobs.cpp).
    if (!std::isfinite(record.progress)) {
        record.progress = 0;
    }
    if (!std::isfinite(record.total) || record.total < 0) {
        record.total = 0;
    }
    record.progress = std::max(0.0, record.total > 0 ? std::min(record.progress, record.total) : record.progress);
    record.ttlMs = std::clamp(record.ttlMs, 1000, 86400000);
    record.pollIntervalMs = std::clamp(record.pollIntervalMs, 100, 60000);
    if (record.taskId.isEmpty()) {
        record.taskId = QString(QLatin1String("task:") + QUuid::createUuid().toString(QUuid::WithoutBraces));
    }
    if (record.jobId.isEmpty()) {
        record.jobId = record.taskId;
    }
    Entry entry;
    entry.record = std::move(record);
    entry.createdAt = nowIso();
    entry.lastUpdatedAt = entry.createdAt;
    const QString taskId = entry.record.taskId;
    if (!registry().contains(taskId)) {
        insertionOrder().push_back(taskId);
    }
    registry().insert(taskId, std::move(entry));
    // Bound the registry: evict oldest terminal tasks past the cap so a
    // long session of renders cannot grow it without limit. Working
    // tasks are never evicted.
    while (registry().size() > 256) {
        bool evicted = false;
        for (auto it = insertionOrder().begin(); it != insertionOrder().end(); ++it) {
            const auto found = registry().find(*it);
            if (found != registry().end() && isTerminal(found->record.status)) {
                registry().erase(found);
                insertionOrder().erase(it);
                evicted = true;
                break;
            }
        }
        if (!evicted) {
            break;
        }
    }
    return taskId;
}

void updateProgress(const QString &taskId, double progress, double total, const QString &message)
{
    if (!std::isfinite(progress) || !std::isfinite(total)) {
        return;
    }
    const auto it = registry().find(taskId);
    if (it == registry().end() || isTerminal(it->record.status)) {
        return;
    }
    if (total > 0) {
        it->record.total = total;
    }
    it->record.progress = std::max(0.0, it->record.total > 0 ? std::min(progress, it->record.total) : progress);
    if (!message.isEmpty()) {
        it->record.statusMessage = message;
    }
    touch(*it);
    emitProgress(*it);
}

void setStatus(const QString &taskId, Status status, const QString &message)
{
    const auto it = registry().find(taskId);
    if (it == registry().end() || isTerminal(it->record.status)) {
        return; // terminal is final: a late worker must not resurrect a cancelled task
    }
    it->record.status = status;
    if (!message.isEmpty()) {
        it->record.statusMessage = message;
    }
    touch(*it);
    emitProgress(*it);
}

void complete(const QString &taskId, const QJsonObject &result, const QString &message)
{
    const auto it = registry().find(taskId);
    if (it == registry().end() || isTerminal(it->record.status)) {
        return;
    }
    it->record.status = Status::Completed;
    it->record.result = result;
    if (it->record.total > 0) {
        it->record.progress = it->record.total;
    }
    if (!message.isEmpty()) {
        it->record.statusMessage = message;
    }
    touch(*it);
    emitProgress(*it);
}

void fail(const QString &taskId, const QString &error)
{
    const auto it = registry().find(taskId);
    if (it == registry().end() || isTerminal(it->record.status)) {
        return;
    }
    it->record.status = Status::Failed;
    it->record.error = error;
    it->record.statusMessage = error;
    touch(*it);
    emitProgress(*it);
}

bool cancel(const QString &taskId)
{
    const auto it = registry().find(taskId);
    if (it == registry().end() || isTerminal(it->record.status)) {
        return false;
    }
    // Mark cancelled BEFORE the hook and copy the hook out: the hook may
    // re-enter (complete/cancel/register/reset), which would invalidate
    // `it` and let a late completion overwrite the cancellation.
    auto hook = std::move(it->record.cancelHook);
    it->record.cancelHook = nullptr;
    it->record.status = Status::Cancelled;
    it->record.statusMessage = QStringLiteral("Cancelled by client (tasks/cancel).");
    touch(*it);
    Entry snapshot = *it;
    if (hook) {
        hook();
    }
    emitProgress(snapshot);
    return true;
}

bool exists(const QString &taskId)
{
    return registry().contains(taskId);
}

int taskCount()
{
    return int(registry().size());
}

void reset()
{
    registry().clear();
    insertionOrder().clear();
    progressSink() = SendFunction();
}

QJsonObject taskJson(const QString &taskId)
{
    const auto it = registry().constFind(taskId);
    return it == registry().constEnd() ? QJsonObject() : entryJson(*it);
}

QJsonObject extensionsCapability()
{
    QJsonObject extensions;
    extensions.insert(QStringLiteral("io.modelcontextprotocol/tasks"), QJsonObject());
    return extensions;
}

void setProgressSink(SendFunction send)
{
    progressSink() = std::move(send);
}

void bindProgressToken(const QString &taskId, const QJsonValue &progressToken)
{
    const auto it = registry().find(taskId);
    if (it != registry().end()
        && ((progressToken.isString() && progressToken.toString().size() <= 256) || progressToken.isDouble())) {
        it->progressToken = progressToken;
    }
}

QJsonObject progressNotification(const QJsonValue &progressToken, double progress, double total, const QString &message)
{
    QJsonObject params;
    params.insert(QStringLiteral("progressToken"), progressToken);
    params.insert(QStringLiteral("progress"), std::isfinite(progress) ? std::max(0.0, progress) : 0.0);
    if (std::isfinite(total) && total > 0) {
        params.insert(QStringLiteral("total"), total);
    }
    if (!message.isEmpty()) {
        params.insert(QStringLiteral("message"), message);
    }
    QJsonObject notification;
    notification.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    notification.insert(QStringLiteral("method"), QStringLiteral("notifications/progress"));
    notification.insert(QStringLiteral("params"), params);
    return notification;
}

std::optional<QJsonObject> handleMessage(const QJsonObject &message, bool modern)
{
    const QString method = message.value(QStringLiteral("method")).toString();
    static const QStringList taskMethods = {QStringLiteral("tasks/get"), QStringLiteral("tasks/list"),
                                            QStringLiteral("tasks/cancel"), QStringLiteral("tasks/result"),
                                            QStringLiteral("tasks/update")};
    if (!taskMethods.contains(method)) {
        return std::nullopt;
    }
    const QJsonValue id = message.value(QStringLiteral("id"));
    if (!modern) {
        // Legacy tasks were experimental core with a different shape;
        // the plan (D10) is explicit: do not build on them. Poll the
        // jobs tool instead.
        QJsonObject data;
        data.insert(QStringLiteral("method"), method);
        return Protocol::makeErrorResponse(
            id, Protocol::ErrorMethodNotFound,
            QStringLiteral("Method not found: %1 is part of the modern io.modelcontextprotocol/tasks extension "
                           "(protocol 2026-07-28). On this legacy connection, poll long operations with the "
                           "jobs tool (action status/list) and cancel with jobs action cancel.")
                .arg(method),
            data);
    }

    const QJsonObject params = message.value(QStringLiteral("params")).toObject();

    if (method == QStringLiteral("tasks/list")) {
        // Bounded page (default 50, max 256) + decimal cursor, so a
        // session full of working tasks cannot return an unbounded payload.
        const QJsonObject listParams = message.value(QStringLiteral("params")).toObject();
        int limit = listParams.value(QStringLiteral("limit")).toInt(50);
        limit = std::clamp(limit, 1, 256);
        bool cursorOk = true;
        const int offset = listParams.value(QStringLiteral("cursor")).toString().toInt(&cursorOk);
        if (!listParams.value(QStringLiteral("cursor")).toString().isEmpty() && (!cursorOk || offset < 0)) {
            return Protocol::makeErrorResponse(id, Protocol::ErrorInvalidParams,
                                               QStringLiteral("Invalid params: tasks/list cursor must be the nextCursor value from a previous tasks/list response."));
        }
        QJsonArray tasks;
        int seen = 0;
        int total = 0;
        for (const QString &taskId : insertionOrder()) {
            const auto it = registry().constFind(taskId);
            if (it == registry().constEnd()) {
                continue;
            }
            ++total;
            if (seen++ < offset || int(tasks.size()) >= limit) {
                continue;
            }
            tasks.append(entryJson(*it));
        }
        QJsonObject result;
        result.insert(QStringLiteral("tasks"), tasks);
        result.insert(QStringLiteral("total"), total);
        if (offset + int(tasks.size()) < total) {
            result.insert(QStringLiteral("nextCursor"), QString::number(offset + int(tasks.size())));
        }
        return Protocol::makeResultResponse(id, result, true);
    }

    const QString taskId = params.value(QStringLiteral("taskId")).toString();
    if (taskId.isEmpty()) {
        return Protocol::makeErrorResponse(
            id, Protocol::ErrorInvalidParams,
            QStringLiteral("Invalid params: %1 requires a string taskId (the handle returned when the long "
                           "operation started, e.g. render start). Call tasks/list to see current tasks.")
                .arg(method));
    }
    const auto it = registry().find(taskId);
    if (it == registry().end()) {
        QJsonObject data;
        data.insert(QStringLiteral("taskId"), taskId);
        return Protocol::makeErrorResponse(
            id, Protocol::ErrorInvalidParams,
            QStringLiteral("Unknown task: %1. It may have finished and been evicted, or never existed; "
                           "call tasks/list for current tasks.")
                .arg(taskId),
            data);
    }

    if (method == QStringLiteral("tasks/get")) {
        QJsonObject result;
        result.insert(QStringLiteral("task"), entryJson(*it));
        return Protocol::makeResultResponse(id, result, true);
    }

    if (method == QStringLiteral("tasks/cancel")) {
        const bool cancelled = cancel(taskId);
        QJsonObject result;
        result.insert(QStringLiteral("task"), taskJson(taskId));
        result.insert(QStringLiteral("cancelled"), cancelled);
        if (!cancelled) {
            result.insert(QStringLiteral("note"),
                          QStringLiteral("Task was already in a terminal state; nothing to cancel."));
        }
        return Protocol::makeResultResponse(id, result, true);
    }

    if (method == QStringLiteral("tasks/result")) {
        // Non-blocking by design (the modern extension drops the
        // blocking legacy tasks/result): completed returns the stored
        // result, anything else returns the current state so the
        // client keeps polling tasks/get.
        QJsonObject result;
        result.insert(QStringLiteral("task"), entryJson(*it));
        if (it->record.status == Status::Completed) {
            result.insert(QStringLiteral("result"), it->record.result);
        } else if (it->record.status == Status::Failed) {
            result.insert(QStringLiteral("error"), it->record.error);
        } else {
            result.insert(QStringLiteral("note"),
                          QStringLiteral("Task is still %1; poll tasks/get every pollInterval ms instead of "
                                         "blocking on tasks/result.")
                              .arg(statusName(it->record.status)));
        }
        return Protocol::makeResultResponse(id, result, true);
    }

    // tasks/update: client -> server input for an input_required task.
    // Input for a task that is not waiting for it is refused, not
    // stored: otherwise any client could pre-answer (or flood) a task
    // it does not own, and the hook would fire out of state.
    if (it->record.status != Status::InputRequired) {
        QJsonObject result;
        result.insert(QStringLiteral("task"), entryJson(*it));
        result.insert(QStringLiteral("accepted"), false);
        result.insert(QStringLiteral("note"),
                      QStringLiteral("Task is not input_required; input was not stored or delivered."));
        return Protocol::makeResultResponse(id, result, true);
    }
    it->lastInput = params;
    // Copy hook out: it may re-enter and invalidate `it` (mcp a04).
    const auto inputHook = it->record.inputHook;
    if (inputHook) {
        inputHook(params);
        const auto refreshed = registry().find(taskId);
        if (refreshed == registry().end()) {
            return Protocol::makeErrorResponse(id, Protocol::ErrorInvalidParams,
                                               QStringLiteral("Unknown task: %1 (removed while handling tasks/update).").arg(taskId));
        }
        QJsonObject result;
        result.insert(QStringLiteral("task"), entryJson(*refreshed));
        result.insert(QStringLiteral("accepted"), true);
        touch(*refreshed);
        return Protocol::makeResultResponse(id, result, true);
    }
    if (it->record.status == Status::InputRequired && !it->record.inputHook) {
        // No consumer wired yet: acknowledge honestly, stay
        // input_required so the client does not assume progress.
        QJsonObject result;
        result.insert(QStringLiteral("task"), entryJson(*it));
        result.insert(QStringLiteral("accepted"), false);
        result.insert(QStringLiteral("note"),
                      QStringLiteral("Input stored, but this task has no input consumer wired; it remains "
                                     "input_required. Cancel with tasks/cancel if it cannot proceed."));
        touch(*it);
        return Protocol::makeResultResponse(id, result, true);
    }
    touch(*it);
    QJsonObject result;
    result.insert(QStringLiteral("task"), entryJson(*it));
    result.insert(QStringLiteral("accepted"), true);
    return Protocol::makeResultResponse(id, result, true);
}

} // namespace Tasks
} // namespace Mcp
