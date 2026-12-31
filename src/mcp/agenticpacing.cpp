/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "agenticpacing.h"

#include <QDateTime>
#include <QJsonValue>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace Mcp
{
namespace AgenticPacing
{

QString modeName(Mode mode)
{
    switch (mode) {
    case Mode::Instant:
        return QStringLiteral("instant");
    case Mode::Accelerated:
        return QStringLiteral("accelerated");
    case Mode::RealTime:
        return QStringLiteral("real-time");
    }
    return QStringLiteral("accelerated");
}

bool modeFromName(const QString &name, Mode &out)
{
    const QString normalized = name.trimmed().toLower();
    if (normalized == QStringLiteral("instant")) {
        out = Mode::Instant;
        return true;
    }
    if (normalized == QStringLiteral("accelerated")) {
        out = Mode::Accelerated;
        return true;
    }
    if (normalized == QStringLiteral("real-time") || normalized == QStringLiteral("realtime") || normalized == QStringLiteral("real_time")) {
        out = Mode::RealTime;
        return true;
    }
    return false;
}

void PacingConfig::sanitize()
{
    if (!std::isfinite(speedFactor)) {
        speedFactor = 4.0;
    }
    speedFactor = std::clamp(speedFactor, 1.0, 32.0);
    frameFloorMs = std::clamp(frameFloorMs, 1, 250);
    minStepMs = std::clamp(minStepMs, frameFloorMs, 5000);
    maxStepMs = std::clamp(maxStepMs, minStepMs, 30000);
    maxPending = std::clamp(maxPending, 8, 100000);
    catchUpBacklog = std::clamp(catchUpBacklog, 1, maxPending);
    hardCoalesceBacklog = std::clamp(hardCoalesceBacklog, catchUpBacklog, maxPending);
}

QJsonObject PacingConfig::toJson() const
{
    return QJsonObject{{QStringLiteral("mode"), modeName(mode)},
                       {QStringLiteral("speedFactor"), speedFactor},
                       {QStringLiteral("minStepMs"), minStepMs},
                       {QStringLiteral("maxStepMs"), maxStepMs},
                       {QStringLiteral("frameFloorMs"), frameFloorMs},
                       {QStringLiteral("maxPending"), maxPending},
                       {QStringLiteral("catchUpBacklog"), catchUpBacklog},
                       {QStringLiteral("hardCoalesceBacklog"), hardCoalesceBacklog}};
}

void PacingConfig::applyJson(const QJsonObject &json, bool *ok)
{
    bool allOk = true;
    const auto applyInt = [&json, &allOk](const char *key, int &field) {
        const QJsonValue value = json.value(QLatin1String(key));
        if (value.isUndefined()) {
            return;
        }
        if (!value.isDouble()) {
            allOk = false;
            return;
        }
        field = value.toInt();
    };

    const QJsonValue modeValue = json.value(QStringLiteral("mode"));
    if (!modeValue.isUndefined()) {
        Mode parsed = mode;
        if (modeValue.isString() && modeFromName(modeValue.toString(), parsed)) {
            mode = parsed;
        } else {
            allOk = false;
        }
    }
    const QJsonValue speedValue = json.value(QStringLiteral("speedFactor"));
    if (!speedValue.isUndefined()) {
        if (speedValue.isDouble()) {
            speedFactor = speedValue.toDouble();
        } else {
            allOk = false;
        }
    }
    applyInt("minStepMs", minStepMs);
    applyInt("maxStepMs", maxStepMs);
    applyInt("frameFloorMs", frameFloorMs);
    applyInt("maxPending", maxPending);
    applyInt("catchUpBacklog", catchUpBacklog);
    applyInt("hardCoalesceBacklog", hardCoalesceBacklog);

    sanitize();
    if (ok != nullptr) {
        *ok = allOk;
    }
}

QJsonObject VisualStep::toJson() const
{
    return QJsonObject{{QStringLiteral("sequence"), static_cast<double>(sequence)},
                       {QStringLiteral("kind"), kind},
                       {QStringLiteral("label"), label},
                       {QStringLiteral("coalesceKey"), coalesceKey},
                       {QStringLiteral("barrier"), barrier},
                       {QStringLiteral("nominalDurationMs"), nominalDurationMs},
                       {QStringLiteral("payload"), payload},
                       {QStringLiteral("enqueuedAtMs"), static_cast<double>(enqueuedAtMs)}};
}

int effectiveDurationMs(const PacingConfig &configIn, int nominalDurationMs, int backlog)
{
    PacingConfig config = configIn;
    config.sanitize(); // public pure function: never trust raw fields
    if (config.mode == Mode::Instant) {
        return 0;
    }
    const int nominal = nominalDurationMs > 0 ? nominalDurationMs : kDefaultNominalMs;
    int duration = nominal;
    if (config.mode == Mode::Accelerated) {
        duration = static_cast<int>(std::lround(nominal / std::max(1.0, config.speedFactor)));
        duration = std::clamp(duration, config.frameFloorMs, config.maxStepMs);
    } else {
        duration = std::clamp(duration, config.minStepMs, config.maxStepMs);
    }

    // Catch-up: the further behind the replay is, the faster it runs,
    // so it converges on "now" instead of lagging a fast agent forever.
    if (backlog >= config.hardCoalesceBacklog) {
        return config.frameFloorMs;
    }
    if (backlog > config.catchUpBacklog) {
        const double scale = std::max(0.1, static_cast<double>(config.catchUpBacklog) / backlog);
        duration = static_cast<int>(std::lround(duration * scale));
        duration = std::max(duration, config.frameFloorMs);
    }
    return duration;
}

QJsonObject PacingStats::toJson() const
{
    return QJsonObject{{QStringLiteral("enqueued"), static_cast<double>(enqueued)},
                       {QStringLiteral("presented"), static_cast<double>(presented)},
                       {QStringLiteral("coalesced"), static_cast<double>(coalesced)},
                       {QStringLiteral("dropped"), static_cast<double>(dropped)},
                       {QStringLiteral("discarded"), static_cast<double>(discarded)}};
}

PacingQueue::PacingQueue(QObject *parent)
    : QObject(parent)
{
    m_config.sanitize();
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &PacingQueue::onTimer);
}

void PacingQueue::setPresenter(Presenter presenter)
{
    m_presenter = std::move(presenter);
}

bool PacingQueue::hasPresenter() const
{
    return static_cast<bool>(m_presenter);
}

PacingConfig PacingQueue::config() const
{
    return m_config;
}

void PacingQueue::setConfig(const PacingConfig &config)
{
    const Mode previousMode = m_config.mode;
    m_config = config;
    m_config.sanitize();
    enforceCap();
    if (m_config.mode != previousMode) {
        Q_EMIT modeChanged(m_config.mode);
    }
    if (m_paused || m_pending.empty()) {
        emitBacklogIfChanged();
        return;
    }
    if (m_config.mode == Mode::Instant) {
        // Drain next tick, not inline: setConfig may be called from
        // inside a mutation or a presenter callback.
        m_timer.stop();
        m_animating = false;
        armTimer(0);
    } else if (!m_animating) {
        armTimer(0);
    }
    // If a step is mid-animation in a non-instant mode, let its wait
    // finish; the new pacing applies from the next step.
    emitBacklogIfChanged();
}

void PacingQueue::setMode(Mode mode)
{
    PacingConfig config = m_config;
    config.mode = mode;
    setConfig(config);
}

Mode PacingQueue::mode() const
{
    return m_config.mode;
}

void PacingQueue::setSpeedFactor(double factor)
{
    PacingConfig config = m_config;
    config.speedFactor = factor;
    setConfig(config);
}

quint64 PacingQueue::enqueue(VisualStep step)
{
    ++m_stats.enqueued;
    step.enqueuedAtMs = QDateTime::currentMSecsSinceEpoch();

    // Coalesce into the newest pending step with the same key, unless
    // a barrier sits between them (that beat must stay visible) or
    // this step is itself a barrier (always its own beat). The older
    // step keeps its queue position and sequence; only its content is
    // replaced by the final state.
    if (!step.barrier && !step.coalesceKey.isEmpty()) {
        for (auto it = m_pending.rbegin(); it != m_pending.rend(); ++it) {
            if (it->barrier) {
                break;
            }
            if (it->coalesceKey == step.coalesceKey) {
                const quint64 sequence = it->sequence;
                it->kind = step.kind;
                it->label = step.label;
                it->nominalDurationMs = step.nominalDurationMs;
                it->payload = step.payload;
                it->enqueuedAtMs = step.enqueuedAtMs;
                ++m_stats.coalesced;
                emitBacklogIfChanged();
                return sequence;
            }
        }
    }

    step.sequence = m_nextSequence++;
    const quint64 sequence = step.sequence;
    m_pending.push_back(std::move(step));
    enforceCap();

    if (!m_paused && !m_animating && !m_presenting && !m_timer.isActive()) {
        // Next tick, never inline: enqueue must not re-enter the
        // presenter (or the GUI) from inside the caller's mutation.
        armTimer(0);
    }
    emitBacklogIfChanged();
    return sequence;
}

void PacingQueue::setPresentationPaused(bool paused)
{
    if (m_paused == paused) {
        return;
    }
    m_paused = paused;
    if (paused) {
        m_timer.stop();
        m_animating = false;
    } else if (!m_pending.empty()) {
        armTimer(0);
    }
}

bool PacingQueue::presentationPaused() const
{
    return m_paused;
}

bool PacingQueue::presentNext()
{
    if (m_pending.empty() || m_presenting) {
        return false;
    }
    VisualStep step = std::move(m_pending.front());
    m_pending.pop_front();
    const int backlog = static_cast<int>(m_pending.size());
    const int durationMs = effectiveDurationMs(m_config, step.nominalDurationMs, backlog);
    ++m_stats.presented;

    if (m_presenter) {
        // Copy: the callback may setPresenter(), which would destroy
        // the std::function currently executing.
        const Presenter presenter = m_presenter;
        m_presenting = true;
        presenter(step, durationMs);
        m_presenting = false;
    }
    Q_EMIT stepPresented(step.sequence, durationMs);
    emitBacklogIfChanged();
    if (m_pending.empty()) {
        m_timer.stop();
        m_animating = false;
        Q_EMIT queueDrained();
    } else if (!m_paused && !m_deferScheduling && !m_timer.isActive()) {
        // Manual presentNext()/flush() path (onTimer defers to its own
        // arm): keep the replay going after this step's duration.
        // Steps enqueued by the presenter land here too.
        m_animating = durationMs > 0;
        armTimer(durationMs);
    }
    return true;
}

void PacingQueue::flush()
{
    if (m_presenting) {
        return; // reentrant flush from the presenter: no busy loop
    }
    m_timer.stop();
    m_animating = false;
    collapseDuplicates();
    // Present final states only, at duration 0, regardless of mode.
    // A presenter that enqueues during flush appends to the queue;
    // those steps are flushed too, with a cap so a misbehaving
    // presenter cannot loop forever inside a shutdown path.
    const PacingConfig previous = m_config;
    m_config.mode = Mode::Instant;
    int guard = 0;
    while (!m_pending.empty() && guard++ < 100000) {
        presentNext();
    }
    m_config = previous;
    emitBacklogIfChanged();
}

void PacingQueue::discardPending()
{
    m_stats.discarded += static_cast<quint64>(m_pending.size());
    m_pending.clear();
    m_timer.stop();
    m_animating = false;
    emitBacklogIfChanged();
}

int PacingQueue::pendingCount() const
{
    return static_cast<int>(m_pending.size());
}

bool PacingQueue::isIdle() const
{
    return m_pending.empty() && !m_animating;
}

std::vector<VisualStep> PacingQueue::pendingSnapshot(int limit) const
{
    std::vector<VisualStep> snapshot;
    const int count = std::min(limit, pendingCount());
    snapshot.reserve(static_cast<size_t>(std::max(0, count)));
    for (int i = 0; i < count; ++i) {
        snapshot.push_back(m_pending[static_cast<size_t>(i)]);
    }
    return snapshot;
}

int PacingQueue::estimatedDrainMs() const
{
    long long total = 0;
    int backlog = pendingCount();
    for (const VisualStep &step : m_pending) {
        --backlog;
        total += effectiveDurationMs(m_config, step.nominalDurationMs, backlog);
    }
    return static_cast<int>(std::min<long long>(total, 3600000));
}

PacingStats PacingQueue::stats() const
{
    return m_stats;
}

QJsonObject PacingQueue::statusJson() const
{
    return QJsonObject{{QStringLiteral("config"), m_config.toJson()},
                       {QStringLiteral("pending"), pendingCount()},
                       {QStringLiteral("paused"), m_paused},
                       {QStringLiteral("estimatedDrainMs"), estimatedDrainMs()},
                       {QStringLiteral("stats"), m_stats.toJson()}};
}

void PacingQueue::armTimer(int delayMs)
{
    if (!m_timer.isActive()) {
        m_timer.start(std::max(0, delayMs));
    }
}

void PacingQueue::onTimer()
{
    if (m_paused) {
        return;
    }
    m_animating = false;
    if (m_pending.empty()) {
        emitBacklogIfChanged();
        return;
    }
    if (m_config.mode == Mode::Instant) {
        // Whole backlog this tick, capped so presenter-enqueued steps
        // cannot starve the event loop; the rest continues next tick.
        int presentedThisTick = 0;
        m_deferScheduling = true;
        while (!m_pending.empty() && presentedThisTick < 512) {
            if (!presentNext()) {
                break;
            }
            ++presentedThisTick;
        }
        m_deferScheduling = false;
        if (!m_pending.empty() && !m_paused) {
            armTimer(0);
        }
        return;
    }

    // Present one step, then wait its effective duration before the
    // next. The wait is what the user sees as the animation; the
    // document behind it is already final.
    const int backlogAfter = pendingCount() - 1;
    const int durationMs = effectiveDurationMs(m_config, m_pending.front().nominalDurationMs, backlogAfter);
    m_deferScheduling = true;
    presentNext();
    m_deferScheduling = false;
    if (!m_pending.empty() && !m_paused) {
        m_animating = true;
        armTimer(durationMs);
    }
}

int PacingQueue::collapseDuplicates()
{
    // Keep the last state of each coalesceKey within each
    // barrier-delimited segment. Scanning back-to-front, the first
    // (newest) occurrence of a key wins; older ones are removed.
    int removed = 0;
    std::vector<QString> seenKeys;
    for (auto it = m_pending.rbegin(); it != m_pending.rend();) {
        if (it->barrier) {
            seenKeys.clear();
            ++it;
            continue;
        }
        if (it->coalesceKey.isEmpty()) {
            ++it;
            continue;
        }
        if (std::find(seenKeys.begin(), seenKeys.end(), it->coalesceKey) != seenKeys.end()) {
            // Reverse-iterator erase: step to the element after the
            // erased one in forward order, erase, rebuild iterator.
            auto forward = std::next(it).base();
            forward = m_pending.erase(forward);
            it = std::deque<VisualStep>::reverse_iterator(forward);
            ++removed;
        } else {
            seenKeys.push_back(it->coalesceKey);
            ++it;
        }
    }
    m_stats.coalesced += static_cast<quint64>(removed);
    return removed;
}

void PacingQueue::enforceCap()
{
    if (pendingCount() <= m_config.maxPending) {
        return;
    }
    // First try to lose nothing but intermediate states.
    collapseDuplicates();
    // Still over: drop oldest visual steps, sparing barriers while
    // any non-barrier remains. The edits themselves already happened;
    // only their animation is lost, and it is counted, not silent.
    while (pendingCount() > m_config.maxPending) {
        auto victim = std::find_if(m_pending.begin(), m_pending.end(), [](const VisualStep &step) { return !step.barrier; });
        if (victim == m_pending.end()) {
            victim = m_pending.begin();
        }
        m_pending.erase(victim);
        ++m_stats.dropped;
    }
}

void PacingQueue::emitBacklogIfChanged()
{
    const int pending = pendingCount();
    if (pending != m_lastBacklogEmitted) {
        m_lastBacklogEmitted = pending;
        Q_EMIT backlogChanged(pending);
    }
}

} // namespace AgenticPacing
} // namespace Mcp
