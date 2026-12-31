/*
    SPDX-FileCopyrightText: 2013-2021 Meltytech LLC
    SPDX-FileCopyrightText: 2021 Jean-Baptiste Mardelle <jb@kdenlive.org>

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "abstracttask.h"
#include "core.h"
#include "kdenlivesettings.h"

#ifdef Q_OS_UNIX
// on Unix systems we can use setpriority() to make proxy-rendering tasks lower
// priority
#include "sys/resource.h"
#endif

#ifdef Q_OS_WIN
// on Windows we can use SetPriorityClass() instead
#include <windows.h>
#endif

#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QList>
#include <QProcess>
#include <QRgb>
#include <QString>
#include <QThreadPool>
#include <QTime>
#include <QVariantList>

AbstractTask::AbstractTask(const ObjectId &owner, JOBTYPE type, QObject *object)
    : QRunnable()
    , m_owner(owner)
    , m_object(object)
    , m_isCanceled(false)
    , m_softDelete(false)
    , m_isForce(false)
    , m_running(false)
    , m_type(type)
{
    setAutoDelete(false);
    m_uuid = QUuid::createUuid();
    switch (type) {
    case AbstractTask::LOADJOB:
        m_priority = 10;
        break;
    case AbstractTask::MELTJOB:
    case AbstractTask::TRANSCODEJOB:
    case AbstractTask::PROXYJOB:
        m_priority = 8;
        break;
    case AbstractTask::FILTERCLIPJOB:
    case AbstractTask::STABILIZEJOB:
    case AbstractTask::ANALYSECLIPJOB:
    case AbstractTask::SPEEDJOB:
        m_priority = 5;
        break;
    default:
        m_priority = 5;
        break;
    }
}

bool AbstractTask::isCanceled() const
{
    return m_isCanceled;
}

bool AbstractTask::cancelJob(bool softDelete)
{
    if (m_isCanceled.testAndSetAcquire(0, 1)) {
        if (softDelete) {
            m_softDelete.testAndSetAcquire(0, 1);
        }
        Q_EMIT jobCanceled();
        return true;
    }
    return false;
}

const ObjectId AbstractTask::ownerId() const
{
    return m_owner;
}

AbstractTask::~AbstractTask() {}

bool AbstractTask::operator==(const AbstractTask &b)
{
    return m_owner == b.ownerId();
}

void AbstractTask::run()
{
    qDebug() << "============0\n\nABSTRACT TASKSTARTRING\n\n==================";
}

// Background tasks should not slow down the main UI too much. Unless the user
// has opted out, lower the priority of proxy and transcode tasks.
void AbstractTask::setPreferredPriority(qint64 pid)
{
    if (!KdenliveSettings::nice_tasks()) {
        qDebug() << "Not changing process priority for PID" << pid;
        return;
    }
#ifdef Q_OS_UNIX
    qDebug() << "Lowering task priority for PID" << pid;
    int err = setpriority(PRIO_PROCESS, pid, 10);
    if (err != 0) {
        qWarning() << "Failed to lower task priority for PID" << pid << " - error" << strerror(errno);
    }
#endif
#ifdef Q_OS_WIN
    HANDLE processHandle = OpenProcess(PROCESS_SET_INFORMATION, FALSE, pid);
    if (processHandle) {
        qDebug() << "Lowering priority for PID" << pid;
        SetPriorityClass(processHandle, BELOW_NORMAL_PRIORITY_CLASS);
        CloseHandle(processHandle);
    } else {
        qWarning() << "Could not get HANDLE for PID" << pid;
    }
#endif
}

AbstractTaskDone::~AbstractTaskDone() {
    pCore->taskManager.taskDone(m_cid, m_task);
}

void AbstractTask::appendJobLogTail(QString &log, const QString &chunk)
{
    constexpr int maxLogChars = 32768;
    constexpr int keptLogChars = 16384;
    log.append(chunk);
    if (log.size() > maxLogChars) {
        log.remove(0, log.size() - keptLogChars);
    }
}

namespace {
// Parse "HH:MM:SS.cc" (or a bare number of seconds) starting at @p pos
// in @p text, stopping at the first character that is not part of the
// timestamp. Returns seconds, or -1 when there is no digit at all.
int parseTimestampSeconds(const QString &text, int pos)
{
    int hours = 0;
    int minutes = 0;
    int part = 0;
    double current = 0;
    double fractionDivisor = 10;
    bool inFraction = false;
    bool anyDigit = false;
    while (pos < text.size() && text.at(pos) == QLatin1Char(' ')) {
        ++pos;
    }
    for (int i = pos; i < text.size(); ++i) {
        const QChar c = text.at(i);
        if (c.isDigit()) {
            anyDigit = true;
            const int digit = c.unicode() - '0';
            if (inFraction) {
                current += digit / fractionDivisor;
                fractionDivisor *= 10;
            } else {
                current = current * 10 + digit;
            }
        } else if (c == QLatin1Char(':') && part < 2 && !inFraction) {
            if (part == 0) {
                hours = int(current);
            } else {
                minutes = int(current);
            }
            ++part;
            current = 0;
        } else if (c == QLatin1Char('.') && !inFraction) {
            inFraction = true;
        } else {
            break;
        }
    }
    if (!anyDigit) {
        return -1;
    }
    if (part < 2) {
        // Bare seconds (or MM:SS, which FFmpeg does not emit here):
        // keep the old behaviour of taking the leading number.
        return part == 0 ? int(current) : hours * 60 + qRound(current);
    }
    return hours * 3600 + minutes * 60 + qRound(current);
}
} // namespace

int AbstractTask::ffmpegProgressPercent(const QString &chunk, int &durationSeconds)
{
    if (durationSeconds == 0) {
        const int at = chunk.indexOf(QLatin1String("Duration:"));
        if (at >= 0) {
            const int seconds = parseTimestampSeconds(chunk, at + 9);
            if (seconds > 0) {
                durationSeconds = seconds;
            }
        }
        return -1;
    }
    if (durationSeconds < 0) {
        return -1;
    }
    const int at = chunk.lastIndexOf(QLatin1String("time="));
    if (at < 0) {
        return -1;
    }
    const int progressSeconds = parseTimestampSeconds(chunk, at + 5);
    if (progressSeconds <= 0) {
        return -1;
    }
    return 100 * progressSeconds / durationSeconds;
}

int AbstractTask::mltProgressPercent(const QString &chunk)
{
    const int at = chunk.lastIndexOf(QLatin1String("percentage:"));
    if (at < 0) {
        return -1;
    }
    int pos = at + 11;
    while (pos < chunk.size() && chunk.at(pos) == QLatin1Char(' ')) {
        ++pos;
    }
    int value = 0;
    bool anyDigit = false;
    for (; pos < chunk.size() && chunk.at(pos).isDigit(); ++pos) {
        anyDigit = true;
        value = value * 10 + (chunk.at(pos).unicode() - '0');
    }
    return anyDigit ? value : -1;
}
