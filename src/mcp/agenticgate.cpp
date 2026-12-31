/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/agenticgate.h"

#include <QCoreApplication>
#include <QMutexLocker>
#include <QPointer>
#include <QThread>
#include <QTimer>

namespace Mcp
{

namespace
{

// Depth of waitForResume() on this thread. A mutation dispatched
// reentrantly while the GUI thread pumps events inside a wait must
// fail fast instead of nesting a second pump (same policy as the
// reentrant-mutation "busy" error in transaction.cpp).
thread_local int waitDepth = 0;

struct WaitDepthGuard {
    WaitDepthGuard() { ++waitDepth; }
    ~WaitDepthGuard() { --waitDepth; }
};

ToolResult makePausedError(const QString &tool, const AgenticGateStatus &status)
{
    QJsonObject detail;
    detail.insert(QStringLiteral("code"), QStringLiteral("agentic_paused"));
    detail.insert(QStringLiteral("retryable"), true);
    detail.insert(QStringLiteral("paused"), true);
    detail.insert(QStringLiteral("tool"), tool);
    // JSON numbers are doubles; generations/pauses stay far below 2^53.
    detail.insert(QStringLiteral("generation"), static_cast<double>(status.generation));
    detail.insert(QStringLiteral("paused_for_ms"), static_cast<double>(status.pausedForMs));
    if (status.autoResumeInMs >= 0) {
        detail.insert(QStringLiteral("auto_resume_in_ms"), static_cast<double>(status.autoResumeInMs));
    }
    if (!status.reason.isEmpty()) {
        detail.insert(QStringLiteral("reason"), status.reason);
    }
    // Poll again soon enough to notice an early manual resume, but do
    // not tell the client to hammer a gate with a known long deadline.
    const qint64 retryAfterMs = status.autoResumeInMs >= 0 ? qMin<qint64>(status.autoResumeInMs, 30000) : AgenticGate::kSuggestedRetryMs;
    detail.insert(QStringLiteral("retry_after_ms"), static_cast<double>(retryAfterMs));

    QString message = QStringLiteral("agentic_paused: the human paused agent edits in the editor, so '%1' was not applied (nothing was mutated). "
                                     "Read tools and dry_run still work. Retry this call after the human resumes")
                          .arg(tool);
    if (status.autoResumeInMs >= 0) {
        message += QStringLiteral(", or in about %1 s when the pause auto-resumes").arg((status.autoResumeInMs + 999) / 1000);
    }
    message += QStringLiteral(".");
    if (!status.reason.isEmpty()) {
        message += QStringLiteral(" Pause reason: %1").arg(status.reason);
    }
    return ToolResult::error(message, detail);
}

} // namespace

QJsonObject AgenticGateStatus::toJson() const
{
    QJsonObject out;
    out.insert(QStringLiteral("paused"), paused);
    if (!reason.isEmpty()) {
        out.insert(QStringLiteral("reason"), reason);
    }
    out.insert(QStringLiteral("paused_for_ms"), static_cast<double>(pausedForMs));
    // -1 (no deadline) is emitted explicitly so app_status consumers
    // can tell "no auto-resume" apart from "field not provided".
    out.insert(QStringLiteral("auto_resume_in_ms"), static_cast<double>(autoResumeInMs));
    out.insert(QStringLiteral("generation"), static_cast<double>(generation));
    out.insert(QStringLiteral("waiting_count"), waitingCount);
    if (!waitingTool.isEmpty()) {
        out.insert(QStringLiteral("waiting_tool"), waitingTool);
    }
    return out;
}

AgenticGate::AgenticGate(QObject *parent)
    : QObject(parent)
{
}

AgenticGate::~AgenticGate() = default;

AgenticGate &AgenticGate::instance()
{
    static AgenticGate gate;
    return gate;
}

bool AgenticGate::expireIfDueLocked() const
{
    if (!m_paused || m_autoResumeAfterMs <= 0 || !m_pausedSince.isValid() || m_pausedSince.elapsed() < m_autoResumeAfterMs) {
        return false;
    }
    m_paused = false;
    m_reason.clear();
    m_autoResumeAfterMs = 0;
    m_pausedSince.invalidate();
    ++m_generation;
    return true;
}

void AgenticGate::armAutoResumeTimer(qint64 delayMs)
{
    if (QThread::currentThread() != thread()) {
        // QTimer may only be touched from its own thread; queue the
        // (re)arm there. Lazy expiry keeps the gate correct meanwhile.
        const QPointer<AgenticGate> self(this);
        QMetaObject::invokeMethod(
            this,
            [self, delayMs]() {
                if (self) {
                    self->armAutoResumeTimer(delayMs);
                }
            },
            Qt::QueuedConnection);
        return;
    }
    if (!m_autoResumeTimer) {
        m_autoResumeTimer = new QTimer(this);
        m_autoResumeTimer->setSingleShot(true);
        connect(m_autoResumeTimer, &QTimer::timeout, this, &AgenticGate::onAutoResumeTimer);
    }
    if (delayMs <= 0) {
        m_autoResumeTimer->stop();
    } else {
        m_autoResumeTimer->start(static_cast<int>(qMin<qint64>(delayMs, kMaxAutoResumeMs)));
    }
}

void AgenticGate::onAutoResumeTimer()
{
    bool expired = false;
    qint64 rearmMs = 0;
    {
        QMutexLocker locker(&m_mutex);
        expired = expireIfDueLocked();
        if (!expired && m_paused && m_autoResumeAfterMs > 0 && m_pausedSince.isValid()) {
            // Fired early (pause was extended after this timer was
            // armed): rearm for the remainder of the new deadline.
            rearmMs = m_autoResumeAfterMs - m_pausedSince.elapsed();
        }
    }
    if (expired) {
        m_resumed.wakeAll();
        Q_EMIT pausedChanged(false);
        Q_EMIT statusChanged();
    } else if (rearmMs > 0) {
        armAutoResumeTimer(rearmMs);
    }
}

bool AgenticGate::pause(const QString &reason, qint64 autoResumeAfterMs)
{
    bool expired = false;
    bool transitioned = false;
    qint64 deadlineMs = 0;
    {
        QMutexLocker locker(&m_mutex);
        expired = expireIfDueLocked();
        transitioned = !m_paused;
        m_paused = true;
        m_reason = reason;
        deadlineMs = autoResumeAfterMs > 0 ? qMin<qint64>(autoResumeAfterMs, kMaxAutoResumeMs) : 0;
        m_autoResumeAfterMs = deadlineMs;
        m_pausedSince.restart();
        ++m_generation;
    }
    if (expired) {
        m_resumed.wakeAll();
        Q_EMIT pausedChanged(false);
    }
    armAutoResumeTimer(deadlineMs);
    if (transitioned) {
        Q_EMIT pausedChanged(true);
    }
    Q_EMIT statusChanged();
    return transitioned;
}

bool AgenticGate::resume()
{
    bool expired = false;
    bool transitioned = false;
    {
        QMutexLocker locker(&m_mutex);
        expired = expireIfDueLocked();
        if (m_paused) {
            m_paused = false;
            m_reason.clear();
            m_autoResumeAfterMs = 0;
            m_pausedSince.invalidate();
            ++m_generation;
            transitioned = true;
        }
    }
    if (!transitioned && !expired) {
        return false;
    }
    armAutoResumeTimer(0);
    m_resumed.wakeAll();
    Q_EMIT pausedChanged(false);
    Q_EMIT statusChanged();
    return transitioned;
}

bool AgenticGate::setPaused(bool paused, const QString &reason, qint64 autoResumeAfterMs)
{
    return paused ? pause(reason, autoResumeAfterMs) : resume();
}

bool AgenticGate::isPaused() const
{
    bool expired = false;
    bool paused = false;
    {
        QMutexLocker locker(&m_mutex);
        expired = expireIfDueLocked();
        paused = m_paused;
    }
    if (expired) {
        // Signals are non-const; the gate object itself never is in
        // practice (instance() and UI-owned gates are mutable).
        auto *self = const_cast<AgenticGate *>(this);
        m_resumed.wakeAll();
        Q_EMIT self->pausedChanged(false);
        Q_EMIT self->statusChanged();
    }
    return paused;
}

AgenticGateStatus AgenticGate::status() const
{
    AgenticGateStatus out;
    bool expired = false;
    {
        QMutexLocker locker(&m_mutex);
        expired = expireIfDueLocked();
        out.paused = m_paused;
        out.reason = m_reason;
        out.generation = m_generation;
        out.waitingCount = m_waitingCount;
        out.waitingTool = m_waitingTool;
        if (m_paused && m_pausedSince.isValid()) {
            out.pausedForMs = m_pausedSince.elapsed();
            if (m_autoResumeAfterMs > 0) {
                out.autoResumeInMs = qMax<qint64>(0, m_autoResumeAfterMs - out.pausedForMs);
            }
        }
    }
    if (expired) {
        auto *self = const_cast<AgenticGate *>(this);
        m_resumed.wakeAll();
        Q_EMIT self->pausedChanged(false);
        Q_EMIT self->statusChanged();
    }
    return out;
}

bool AgenticGate::checkMutation(const QString &tool, ToolResult &error) const
{
    const AgenticGateStatus snapshot = status();
    if (!snapshot.paused) {
        return true;
    }
    error = makePausedError(tool, snapshot);
    return false;
}

bool AgenticGate::checkMutation(const QString &tool, const QJsonObject &args, ToolResult &error) const
{
    if (args.value(QStringLiteral("dry_run")).toBool(false)) {
        return true; // validates only, mutates nothing
    }
    return checkMutation(tool, error);
}

ToolResult AgenticGate::pausedError(const QString &tool) const
{
    return makePausedError(tool, status());
}

bool AgenticGate::waitForResume(int timeoutMs, const QString &tool)
{
    if (!isPaused()) {
        return true; // open gate: even a reentrant caller may proceed
    }
    if (waitDepth > 0) {
        return false; // reentrant mutation: fail fast, never nest pumps
    }
    const WaitDepthGuard depthGuard;
    const qint64 budgetMs = qBound<qint64>(qint64(0), qint64(timeoutMs), qint64(kMaxWaitTimeoutMs));
    const bool onGuiThread = QCoreApplication::instance() && QThread::currentThread() == QCoreApplication::instance()->thread();

    QElapsedTimer waited;
    waited.start();
    bool counted = false;
    bool announceWaiter = false;
    bool expired = false;
    bool result = false;
    while (true) {
        qint64 sliceMs = 0;
        {
            QMutexLocker locker(&m_mutex);
            expired = expireIfDueLocked() || expired;
            if (!m_paused) {
                result = true;
                break;
            }
            const qint64 remainingMs = budgetMs - waited.elapsed();
            if (remainingMs <= 0) {
                result = false;
                break;
            }
            if (!counted) {
                counted = true;
                announceWaiter = true;
                ++m_waitingCount;
                m_waitingTool = tool;
            }
            sliceMs = remainingMs;
            if (m_autoResumeAfterMs > 0 && m_pausedSince.isValid()) {
                // Wake at the auto-resume deadline even if the QTimer
                // cannot fire (no event loop on the gate's thread).
                sliceMs = qMin<qint64>(sliceMs, qMax<qint64>(1, m_autoResumeAfterMs - m_pausedSince.elapsed()));
            }
            if (!onGuiThread) {
                m_resumed.wait(&m_mutex, static_cast<unsigned long>(sliceMs));
                continue;
            }
        }
        // GUI thread: pump events so the human's Resume click (and
        // read tools / manual editing) can actually happen. Signals
        // are emitted unlocked: a slot may query the gate.
        if (announceWaiter) {
            announceWaiter = false;
            Q_EMIT statusChanged();
        }
        if (QCoreApplication::closingDown()) {
            break; // result stays false: never start a mutation at shutdown
        }
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, static_cast<int>(qMin<qint64>(sliceMs, 50)));
    }

    if (counted) {
        {
            QMutexLocker locker(&m_mutex);
            --m_waitingCount;
            if (m_waitingCount <= 0) {
                m_waitingCount = 0;
                m_waitingTool.clear();
            }
        }
        Q_EMIT statusChanged();
    }
    if (expired) {
        m_resumed.wakeAll();
        Q_EMIT pausedChanged(false);
        Q_EMIT statusChanged();
    }
    return result;
}

} // namespace Mcp
