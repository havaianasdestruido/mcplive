/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/jobs.h"

#include <QDateTime>
#include <QMutex>
#include <QMap>
#include <QMutexLocker>
#include <QUuid>

#include <algorithm>
#include <cmath>

namespace Mcp
{

namespace
{
constexpr int MaxRetainedJobs = 200;
// Progress notifications are coalesced: a multi-GB download reporting
// every network chunk would otherwise flood the change callback (and
// the Tasks progress notifications behind it) thousands of times.
// State changes (create/running/terminal) always notify immediately;
// progress notifies at most every 250 ms, or sooner on a >=1% jump or
// a message change. get()/list() always see the unthrottled state.
constexpr qint64 ProgressNotifyIntervalMs = 250;
constexpr double ProgressNotifyDelta = 0.01;

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}
} // namespace

QString jobStateName(JobState state)
{
    switch (state) {
    case JobState::Queued:
        return QStringLiteral("queued");
    case JobState::Running:
        return QStringLiteral("running");
    case JobState::Done:
        return QStringLiteral("done");
    case JobState::Failed:
        return QStringLiteral("failed");
    case JobState::Cancelled:
        return QStringLiteral("cancelled");
    }
    return QStringLiteral("queued");
}

bool jobStateIsTerminal(JobState state)
{
    return state == JobState::Done || state == JobState::Failed || state == JobState::Cancelled;
}

QJsonObject Job::toJson() const
{
    QJsonObject out;
    out.insert(QStringLiteral("id"), id);
    out.insert(QStringLiteral("kind"), kind);
    out.insert(QStringLiteral("state"), jobStateName(state));
    out.insert(QStringLiteral("progress"), progress);
    out.insert(QStringLiteral("message"), message);
    if (!error.isEmpty()) {
        out.insert(QStringLiteral("error"), error);
    }
    out.insert(QStringLiteral("created_ms"), double(createdMs));
    out.insert(QStringLiteral("updated_ms"), double(updatedMs));
    out.insert(QStringLiteral("elapsed_ms"), double(std::max<qint64>(0, updatedMs - createdMs)));
    if (bytesDone >= 0) {
        out.insert(QStringLiteral("bytes_done"), double(bytesDone));
    }
    if (bytesTotal > 0) {
        out.insert(QStringLiteral("bytes_total"), double(bytesTotal));
    }
    if (bytesPerSec > 0) {
        out.insert(QStringLiteral("bytes_per_sec"), bytesPerSec);
        if (bytesTotal > bytesDone && bytesDone >= 0 && !jobStateIsTerminal(state)) {
            out.insert(QStringLiteral("eta_seconds"), double(bytesTotal - bytesDone) / bytesPerSec);
        }
    }
    if (!result.isEmpty()) {
        out.insert(QStringLiteral("result"), result);
    }
    if (!detail.isEmpty()) {
        out.insert(QStringLiteral("detail"), detail);
    }
    return out;
}

struct JobRegistry::Impl {
    mutable QMutex mutex;
    std::vector<Job> jobs; // creation order, oldest first
    ChangeCallback callback;
    // Bounded tombstones of cancelled ids: a worker polling
    // isCancelled() must not flip back to false just because its
    // (terminal) job was pruned past MaxRetainedJobs.
    std::vector<QString> cancelledIds;
    // Last progress notification per job id (coalescing, see above).
    QMap<QString, qint64> lastProgressNotifyMs;
    QMap<QString, double> lastProgressNotified;

    Job *find(const QString &id)
    {
        for (Job &job : jobs) {
            if (job.id == id) {
                return &job;
            }
        }
        return nullptr;
    }

    void prune()
    {
        // Keep every active job; drop oldest terminal ones past the cap.
        while (int(jobs.size()) > MaxRetainedJobs) {
            auto it = std::find_if(jobs.begin(), jobs.end(), [](const Job &job) { return jobStateIsTerminal(job.state); });
            if (it == jobs.end()) {
                break;
            }
            lastProgressNotifyMs.remove(it->id);
            lastProgressNotified.remove(it->id);
            jobs.erase(it);
        }
    }

    // Decide (under mutex) whether a progress update should notify.
    bool shouldNotifyProgress(const Job &job, bool messageChanged)
    {
        const qint64 lastMs = lastProgressNotifyMs.value(job.id, 0);
        const double lastProgress = lastProgressNotified.value(job.id, -1.0);
        const bool due = messageChanged || job.progress >= 1.0 || (job.updatedMs - lastMs >= ProgressNotifyIntervalMs)
                         || std::abs(job.progress - lastProgress) >= ProgressNotifyDelta;
        if (due) {
            lastProgressNotifyMs.insert(job.id, job.updatedMs);
            lastProgressNotified.insert(job.id, job.progress);
        }
        return due;
    }

    void notify(const QJsonObject &snapshot)
    {
        ChangeCallback cb;
        {
            QMutexLocker locker(&mutex);
            cb = callback;
        }
        if (cb) {
            cb(snapshot);
        }
    }
};

JobRegistry::JobRegistry()
    : m_impl(new Impl)
{
}

JobRegistry::~JobRegistry()
{
    delete m_impl;
}

JobRegistry &JobRegistry::instance()
{
    static JobRegistry registry;
    return registry;
}

QString JobRegistry::createCapped(const QString &kind, const QJsonObject &detail, std::function<void()> cancelCallback,
                                  int maxActive, QString &error)
{
    if (maxActive >= 1) {
        QMutexLocker locker(&m_impl->mutex);
        int active = 0;
        for (const Job &existing : m_impl->jobs) {
            if (existing.kind == (kind.isEmpty() ? QStringLiteral("job") : kind) && !jobStateIsTerminal(existing.state)) {
                ++active;
            }
        }
        if (active >= maxActive) {
            error = QStringLiteral("%1 %2 job(s) are already active (limit %3). Poll the jobs tool, cancel one, "
                                   "or wait for a job to finish before starting another.")
                        .arg(active)
                        .arg(kind.isEmpty() ? QStringLiteral("job") : kind)
                        .arg(maxActive);
            return {};
        }
        // Fall through to create() after releasing the lock would race
        // another capped start, so mint the job here under the lock.
        Job job;
        job.id = QString(QLatin1String("job:") + QUuid::createUuid().toString(QUuid::WithoutBraces));
        job.kind = kind.isEmpty() ? QStringLiteral("job") : kind;
        job.detail = detail;
        job.cancelCallback = std::move(cancelCallback);
        job.createdMs = nowMs();
        job.updatedMs = job.createdMs;
        m_impl->jobs.push_back(job);
        m_impl->prune();
        const QJsonObject snapshot = job.toJson();
        const QString id = job.id;
        locker.unlock();
        m_impl->notify(snapshot);
        return id;
    }
    return create(kind, detail, std::move(cancelCallback));
}

QString JobRegistry::create(const QString &kind, const QJsonObject &detail, std::function<void()> cancelCallback)
{
    Job job;
    job.id = QString(QLatin1String("job:") + QUuid::createUuid().toString(QUuid::WithoutBraces));
    job.kind = kind.isEmpty() ? QStringLiteral("job") : kind;
    job.detail = detail;
    job.cancelCallback = std::move(cancelCallback);
    job.createdMs = nowMs();
    job.updatedMs = job.createdMs;

    QJsonObject snapshot;
    {
        QMutexLocker locker(&m_impl->mutex);
        m_impl->jobs.push_back(job);
        m_impl->prune();
        snapshot = job.toJson();
    }
    m_impl->notify(snapshot);
    return job.id;
}

void JobRegistry::markRunning(const QString &id, const QString &message)
{
    QJsonObject snapshot;
    {
        QMutexLocker locker(&m_impl->mutex);
        Job *job = m_impl->find(id);
        if (!job || job->state != JobState::Queued) {
            return;
        }
        job->state = JobState::Running;
        if (!message.isEmpty()) {
            job->message = message;
        }
        job->updatedMs = nowMs();
        snapshot = job->toJson();
    }
    m_impl->notify(snapshot);
}

void JobRegistry::updateProgress(const QString &id, double progress, const QString &message)
{
    if (!std::isfinite(progress)) {
        return; // NaN/inf from a worker's 0/0 must not poison the job
    }
    QJsonObject snapshot;
    bool notify = false;
    {
        QMutexLocker locker(&m_impl->mutex);
        Job *job = m_impl->find(id);
        if (!job || jobStateIsTerminal(job->state)) {
            return; // late progress after cancel/finish: ignore
        }
        job->state = JobState::Running;
        job->progress = std::clamp(progress, 0.0, 1.0);
        const bool messageChanged = !message.isEmpty() && message != job->message;
        if (!message.isEmpty()) {
            job->message = message;
        }
        job->updatedMs = nowMs();
        notify = m_impl->shouldNotifyProgress(*job, messageChanged);
        if (notify) {
            snapshot = job->toJson();
        }
    }
    if (notify) {
        m_impl->notify(snapshot);
    }
}

void JobRegistry::updateProgressBytes(const QString &id, qint64 bytesDone, qint64 bytesTotal, const QString &message)
{
    if (bytesDone < 0) {
        return;
    }
    QJsonObject snapshot;
    bool notify = false;
    {
        QMutexLocker locker(&m_impl->mutex);
        Job *job = m_impl->find(id);
        if (!job || jobStateIsTerminal(job->state)) {
            return;
        }
        const qint64 now = nowMs();
        // EMA rate over the interval since the previous byte report.
        // A lower done than before means the transfer restarted
        // (server ignored Range): reset the rate, never go negative.
        if (job->bytesDone >= 0 && bytesDone >= job->bytesDone && now > job->updatedMs) {
            const double instant = double(bytesDone - job->bytesDone) * 1000.0 / double(now - job->updatedMs);
            job->bytesPerSec = job->bytesPerSec > 0 ? 0.7 * job->bytesPerSec + 0.3 * instant : instant;
        } else if (bytesDone < job->bytesDone) {
            job->bytesPerSec = 0.0;
        }
        job->state = JobState::Running;
        job->bytesDone = bytesDone;
        if (bytesTotal > 0) {
            job->bytesTotal = bytesTotal;
            job->progress = std::clamp(double(bytesDone) / double(bytesTotal), 0.0, 1.0);
        }
        const bool messageChanged = !message.isEmpty() && message != job->message;
        if (!message.isEmpty()) {
            job->message = message;
        }
        job->updatedMs = now;
        notify = m_impl->shouldNotifyProgress(*job, messageChanged);
        if (notify) {
            snapshot = job->toJson();
        }
    }
    if (notify) {
        m_impl->notify(snapshot);
    }
}

QString JobRegistry::findActive(const QString &kind, const QString &detailKey, const QString &detailValue) const
{
    if (detailValue.isEmpty()) {
        return {}; // an absent detail key also reads as empty: never dedupe on it
    }
    QMutexLocker locker(&m_impl->mutex);
    for (const Job &job : m_impl->jobs) {
        if (job.kind == kind && !jobStateIsTerminal(job.state) && job.detail.contains(detailKey)
            && job.detail.value(detailKey).toString() == detailValue) {
            return job.id;
        }
    }
    return {};
}

bool JobRegistry::isCancelled(const QString &id) const
{
    QMutexLocker locker(&m_impl->mutex);
    for (const Job &job : m_impl->jobs) {
        if (job.id == id) {
            return job.state == JobState::Cancelled;
        }
    }
    return std::find(m_impl->cancelledIds.begin(), m_impl->cancelledIds.end(), id) != m_impl->cancelledIds.end();
}

void JobRegistry::complete(const QString &id, const QJsonObject &result, const QString &message)
{
    QJsonObject snapshot;
    {
        QMutexLocker locker(&m_impl->mutex);
        Job *job = m_impl->find(id);
        if (!job || jobStateIsTerminal(job->state)) {
            return;
        }
        job->state = JobState::Done;
        job->cancelCallback = nullptr; // release captured process/state at terminal
        job->progress = 1.0;
        job->result = result;
        job->message = message.isEmpty() ? QStringLiteral("done") : message;
        job->updatedMs = nowMs();
        snapshot = job->toJson();
    }
    m_impl->notify(snapshot);
}

void JobRegistry::fail(const QString &id, const QString &error)
{
    fail(id, error, {});
}

void JobRegistry::fail(const QString &id, const QString &error, const QJsonObject &result)
{
    QJsonObject snapshot;
    {
        QMutexLocker locker(&m_impl->mutex);
        Job *job = m_impl->find(id);
        if (!job || jobStateIsTerminal(job->state)) {
            return;
        }
        job->state = JobState::Failed;
        job->cancelCallback = nullptr;
        job->error = error.left(4000);
        job->result = result;
        job->message = job->error;
        job->updatedMs = nowMs();
        snapshot = job->toJson();
    }
    m_impl->notify(snapshot);
}

bool JobRegistry::cancel(const QString &id, QString &error)
{
    std::function<void()> callback;
    QJsonObject snapshot;
    {
        QMutexLocker locker(&m_impl->mutex);
        Job *job = m_impl->find(id);
        if (!job) {
            error = QStringLiteral("No job with id '%1' exists. Call jobs action \"list\" to see current job ids "
                                   "(render/proxy/transcription jobs appear there while they run and after they finish).")
                        .arg(id);
            return false;
        }
        if (jobStateIsTerminal(job->state)) {
            error = QStringLiteral("Job '%1' is already %2, so there is nothing to cancel. Its final state and "
                                   "result stay available via jobs action \"status\"; start a new job if you need another run.")
                        .arg(id, jobStateName(job->state));
            return false;
        }
        job->state = JobState::Cancelled;
        job->message = QStringLiteral("cancelled");
        job->updatedMs = nowMs();
        callback = std::move(job->cancelCallback);
        job->cancelCallback = nullptr; // one-shot: never invoked twice
        m_impl->cancelledIds.push_back(id);
        if (int(m_impl->cancelledIds.size()) > MaxRetainedJobs) {
            m_impl->cancelledIds.erase(m_impl->cancelledIds.begin());
        }
        snapshot = job->toJson();
    }
    if (callback) {
        // Outside the lock: worker may report back into the registry.
        // No try/catch: the app builds with -fno-exceptions, so cancel
        // hooks must not throw (the job is already marked cancelled).
        callback();
    }
    m_impl->notify(snapshot);
    return true;
}

bool JobRegistry::get(const QString &id, Job &out) const
{
    QMutexLocker locker(&m_impl->mutex);
    for (const Job &job : m_impl->jobs) {
        if (job.id == id) {
            out = job;
            out.cancelCallback = nullptr;
            return true;
        }
    }
    return false;
}

std::vector<Job> JobRegistry::list() const
{
    QMutexLocker locker(&m_impl->mutex);
    std::vector<Job> out = m_impl->jobs;
    for (Job &job : out) {
        job.cancelCallback = nullptr; // snapshots must not retain captures
    }
    std::reverse(out.begin(), out.end()); // newest first
    return out;
}

int JobRegistry::activeCount() const
{
    QMutexLocker locker(&m_impl->mutex);
    int count = 0;
    for (const Job &job : m_impl->jobs) {
        if (!jobStateIsTerminal(job.state)) {
            ++count;
        }
    }
    return count;
}

void JobRegistry::setChangeCallback(ChangeCallback callback)
{
    QMutexLocker locker(&m_impl->mutex);
    m_impl->callback = std::move(callback);
}

} // namespace Mcp
