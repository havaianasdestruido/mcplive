/*
    SPDX-FileCopyrightText: 2021 Jean-Baptiste Mardelle <jb@kdenlive.org>

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "definitions.h"
#include "kdenlive_debug.h"

#include <QAtomicInt>
#include <QMutex>
#include <QObject>
#include <QRunnable>
#include <QUuid>

class AbstractTask : public QObject, public QRunnable
{
    Q_OBJECT
    friend class TaskManager;

public:
    enum JOBTYPE {
        NOJOBTYPE = 0,
        PROXYJOB = 1,
        CUTJOB = 2,
        STABILIZEJOB = 3,
        TRANSCODEJOB = 4,
        FILTERCLIPJOB = 5,
        THUMBJOB = 6,
        ANALYSECLIPJOB = 7,
        LOADJOB = 8,
        AUDIOTHUMBJOB = 9,
        SPEEDJOB = 10,
        CACHEJOB = 11,
        MASKJOB = 12,
        MELTJOB = 13
    };
    AbstractTask(const ObjectId &owner, JOBTYPE type, QObject* object);
    ~AbstractTask() override;
    static void closeAll();
    static void setPreferredPriority(qint64 pid);
    /** @brief Append a chunk of subprocess stderr to a job log, keeping
     * only the tail. FFmpeg -stats emits a progress line roughly twice
     * a second, so an unbounded log grows by megabytes over a long
     * proxy/transcode job (with reallocating copies on append) and is
     * then dumped whole into the failure dialog; the tail is the part
     * that explains a failure. */
    static void appendJobLogTail(QString &log, const QString &chunk);
    /** @brief Progress percent from an FFmpeg stderr chunk, or -1 when
     * the chunk carries none. @p durationSeconds is in/out: when 0, a
     * "Duration:" header in the chunk fills it (and no progress is
     * reported for that chunk, as before). Parses the LAST time= in
     * the chunk (a chunk can hold several stats lines; the last is
     * current) without section()/split()/simplified() allocations. */
    static int ffmpegProgressPercent(const QString &chunk, int &durationSeconds);
    /** @brief Progress percent from an MLT/melt stderr chunk
     * ("percentage: N"), or -1. */
    static int mltProgressPercent(const QString &chunk);
    const ObjectId ownerId() const;
    bool operator==(const AbstractTask& b);

protected:
    ObjectId m_owner;
    QObject* m_object;
    int m_progress{-1};
    QString m_description;
    bool m_successful;
    QAtomicInt m_isCanceled;
    QAtomicInt m_softDelete;
    QMutex m_runMutex;
    bool m_isForce;
    bool m_running;
    QUuid m_uuid;
    void run() override;
    void cleanup();

private:
    //QString cacheKey();
    JOBTYPE m_type;
    int m_priority;
    bool cancelJob(bool softDelete = false);
    bool isCanceled() const;

Q_SIGNALS:
    void jobCanceled();
};

/**
 * @brief When destroyed, notifies the taskManager that this task is done.
 */
class AbstractTaskDone {
public:
    AbstractTaskDone(int cid, AbstractTask *task)
        : m_cid(cid)
        , m_task(task) {}
    ~AbstractTaskDone();
private:
    int m_cid;
    AbstractTask *m_task;
};
