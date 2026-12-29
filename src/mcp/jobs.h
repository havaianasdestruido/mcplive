/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include <QJsonObject>
#include <QString>

#include <functional>
#include <vector>

namespace Mcp
{

/**
 * Async job registry (Phase 6, PLAN.md §6.7).
 *
 * Long work (render, proxy, transcode, analysis, transcription) runs
 * OUTSIDE the GUI thread, so unlike the rest of the MCP layer this
 * registry is thread-safe: every method may be called from any thread.
 * Workers report progress/completion; the `jobs` tool (GUI thread)
 * lists/inspects/cancels; the Tasks extension (a5) subscribes to
 * change notifications to emit progress notifications.
 *
 * Lifecycle: queued -> running -> done | failed | cancelled.
 * Terminal states are final: late progress/completion from a worker
 * that lost a cancel race is ignored, never resurrects the job.
 *
 * Change callback: invoked (outside the internal lock, on the thread
 * that caused the change) with a JSON snapshot of the job after every
 * create/progress/state change. Callbacks must be cheap and must not
 * block; marshal to the GUI thread themselves if they need it.
 */
enum class JobState { Queued, Running, Done, Failed, Cancelled };

QString jobStateName(JobState state);
bool jobStateIsTerminal(JobState state);

struct Job {
    QString id; // "job:<uuid>"
    QString kind; // "render", "proxy", "transcode", "analyze", "transcription", ...
    JobState state = JobState::Queued;
    double progress = 0.0; // 0..1, clamped; 1 when done
    QString message; // latest human-readable status line
    QString error; // failure reason when state == Failed
    qint64 createdMs = 0; // epoch ms
    qint64 updatedMs = 0;
    QJsonObject result; // filled on completion (e.g. output path + validation)
    QJsonObject detail; // creator-supplied context (preset, output path, ...)
    std::function<void()> cancelCallback; // asks the worker to stop; may be empty

    QJsonObject toJson() const;
};

class JobRegistry
{
public:
    using ChangeCallback = std::function<void(const QJsonObject &jobJson)>;

    static JobRegistry &instance();

    /** Create a queued job; returns its "job:<uuid>" id. */
    QString create(const QString &kind, const QJsonObject &detail = {}, std::function<void()> cancelCallback = {});

    /** queued -> running (no-op from any other state). */
    void markRunning(const QString &id, const QString &message = {});

    /** Update progress 0..1 (+ optional message); implies running. */
    void updateProgress(const QString &id, double progress, const QString &message = {});

    void complete(const QString &id, const QJsonObject &result = {}, const QString &message = {});
    void fail(const QString &id, const QString &error);
    /** fail() keeping a structured result (e.g. render validation). */
    void fail(const QString &id, const QString &error, const QJsonObject &result);

    /**
     * Request cancellation: marks queued/running jobs cancelled and
     * invokes their cancel callback (outside the lock). Returns false
     * when the job does not exist or is already terminal; @p error
     * then teaches the caller what to do instead.
     */
    bool cancel(const QString &id, QString &error);

    bool get(const QString &id, Job &out) const;
    /** All jobs, newest first. Terminal jobs are pruned past a cap. */
    std::vector<Job> list() const;
    int activeCount() const;

    /** Register/replace the change callback (empty clears it). */
    void setChangeCallback(ChangeCallback callback);

private:
    JobRegistry();
    ~JobRegistry();
    JobRegistry(const JobRegistry &) = delete;
    JobRegistry &operator=(const JobRegistry &) = delete;

    struct Impl;
    Impl *m_impl;
};

} // namespace Mcp
