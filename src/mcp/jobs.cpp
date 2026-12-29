/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/jobs.h"

#include <QDateTime>
#include <QMutex>
#include <QMutexLocker>
#include <QUuid>

#include <algorithm>

namespace Mcp
{

namespace
{
constexpr int MaxRetainedJobs = 200;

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
            jobs.erase(it);
        }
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
    QJsonObject snapshot;
    {
        QMutexLocker locker(&m_impl->mutex);
        Job *job = m_impl->find(id);
        if (!job || jobStateIsTerminal(job->state)) {
            return; // late progress after cancel/finish: ignore
        }
        job->state = JobState::Running;
        job->progress = std::clamp(progress, 0.0, 1.0);
        if (!message.isEmpty()) {
            job->message = message;
        }
        job->updatedMs = nowMs();
        snapshot = job->toJson();
    }
    m_impl->notify(snapshot);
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
        job->error = error;
        job->result = result;
        job->message = error;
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
        callback = job->cancelCallback;
        snapshot = job->toJson();
    }
    if (callback) {
        callback(); // outside the lock: worker may report back into the registry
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
            return true;
        }
    }
    return false;
}

std::vector<Job> JobRegistry::list() const
{
    QMutexLocker locker(&m_impl->mutex);
    std::vector<Job> out = m_impl->jobs;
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
