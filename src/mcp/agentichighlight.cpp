/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "agentichighlight.h"

#include <QDateTime>
#include <QVariantMap>

#include <algorithm>

namespace Mcp {

AgenticHighlightModel::AgenticHighlightModel(QObject *parent)
    : QAbstractListModel(parent)
{
    m_tick.setInterval(kTickMs);
    // CoarseTimer: a 33ms fade tick does not need precise wakeups;
    // coarse lets the OS coalesce it with other timers while idle-ish.
    m_tick.setTimerType(Qt::CoarseTimer);
    connect(&m_tick, &QTimer::timeout, this, &AgenticHighlightModel::onTick);
}

qint64 AgenticHighlightModel::nowMs() const
{
    return m_clock ? m_clock() : QDateTime::currentMSecsSinceEpoch();
}

void AgenticHighlightModel::setClockForTest(std::function<qint64()> clock)
{
    m_clock = std::move(clock);
}

int AgenticHighlightModel::indexOf(int itemId) const
{
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries.at(i).itemId == itemId) {
            return i;
        }
    }
    return -1;
}

double AgenticHighlightModel::opacityAt(const Entry &entry, qint64 now)
{
    if (now >= entry.expiresMs) {
        return 0.0;
    }
    const qint64 fadeStart = entry.expiresMs - entry.fadeMs;
    if (entry.fadeMs <= 0 || now <= fadeStart) {
        return 1.0;
    }
    return static_cast<double>(entry.expiresMs - now) / static_cast<double>(entry.fadeMs);
}

int AgenticHighlightModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : count();
}

QVariant AgenticHighlightModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size()) {
        return {};
    }
    const Entry &entry = m_entries.at(index.row());
    const qint64 now = nowMs();
    switch (role) {
    case ItemIdRole:
        return entry.itemId;
    case EntityIdRole:
        return entry.entityId;
    case ColorRole:
        return entry.color;
    case LabelRole:
    case Qt::DisplayRole:
        return entry.label;
    case OpacityRole:
        return opacityAt(entry, now);
    case RemainingMsRole:
        return static_cast<int>(std::max<qint64>(0, entry.expiresMs - now));
    case ProgressRole:
        if (entry.durationMs <= 0) {
            return 1.0;
        }
        return std::clamp(static_cast<double>(now - entry.startedMs) / static_cast<double>(entry.durationMs), 0.0, 1.0);
    default:
        return {};
    }
}

QHash<int, QByteArray> AgenticHighlightModel::roleNames() const
{
    return {
        {ItemIdRole, "itemId"},
        {EntityIdRole, "entityId"},
        {ColorRole, "color"},
        {LabelRole, "label"},
        {OpacityRole, "opacity"},
        {RemainingMsRole, "remainingMs"},
        {ProgressRole, "progress"},
    };
}

QVariantList AgenticHighlightModel::highlights() const
{
    const qint64 now = nowMs();
    QVariantList list;
    list.reserve(m_entries.size());
    for (const Entry &entry : m_entries) {
        QVariantMap map;
        map.insert(QStringLiteral("itemId"), entry.itemId);
        map.insert(QStringLiteral("entityId"), entry.entityId);
        map.insert(QStringLiteral("color"), entry.color);
        map.insert(QStringLiteral("label"), entry.label);
        map.insert(QStringLiteral("opacity"), opacityAt(entry, now));
        map.insert(QStringLiteral("remainingMs"), static_cast<int>(std::max<qint64>(0, entry.expiresMs - now)));
        map.insert(QStringLiteral("durationMs"), entry.durationMs);
        list.append(map);
    }
    return list;
}

bool AgenticHighlightModel::highlight(int itemId, const QColor &color, int durationMs, const QString &label, const QString &entityId)
{
    if (itemId < 0) {
        return false;
    }
    const int duration = std::clamp(durationMs > 0 ? durationMs : m_defaultDurationMs, 1, kMaxDurationMs);
    const qint64 now = nowMs();

    Entry entry;
    entry.itemId = itemId;
    entry.entityId = entityId;
    entry.color = color.isValid() ? color : m_defaultColor;
    entry.label = label;
    entry.startedMs = now;
    entry.expiresMs = now + duration;
    entry.durationMs = duration;
    entry.fadeMs = std::clamp(m_fadeDurationMs, 0, duration);

    const int existing = indexOf(itemId);
    if (existing >= 0) {
        m_entries[existing] = entry;
        const QModelIndex idx = index(existing);
        Q_EMIT dataChanged(idx, idx);
        Q_EMIT highlightsChanged();
        bumpRevision();
        Q_EMIT highlightRefreshed(itemId);
        updateTimer();
        return true;
    }

    // Bound the list: evict soonest-to-expire rows before inserting.
    while (m_entries.size() >= m_maxHighlights && !m_entries.isEmpty()) {
        int oldest = 0;
        for (int i = 1; i < m_entries.size(); ++i) {
            if (m_entries.at(i).expiresMs < m_entries.at(oldest).expiresMs) {
                oldest = i;
            }
        }
        removeRowAt(oldest, false);
    }

    const int row = count();
    beginInsertRows(QModelIndex(), row, row);
    m_entries.append(entry);
    endInsertRows();
    Q_EMIT countChanged();
    Q_EMIT highlightsChanged();
    bumpRevision();
    Q_EMIT highlightAdded(itemId);
    updateTimer();
    return true;
}

void AgenticHighlightModel::highlightMany(const QVariantList &itemIds, const QColor &color, int durationMs, const QString &label)
{
    for (const QVariant &id : itemIds) {
        bool ok = false;
        const int itemId = id.toInt(&ok);
        if (ok) {
            highlight(itemId, color, durationMs, label);
        }
    }
}

bool AgenticHighlightModel::removeHighlight(int itemId)
{
    const int row = indexOf(itemId);
    if (row < 0) {
        return false;
    }
    removeRowAt(row, false);
    updateTimer();
    return true;
}

void AgenticHighlightModel::clear()
{
    if (m_entries.isEmpty()) {
        return;
    }
    beginResetModel();
    m_entries.clear();
    endResetModel();
    Q_EMIT countChanged();
    Q_EMIT highlightsChanged();
    bumpRevision();
    updateTimer();
}

bool AgenticHighlightModel::contains(int itemId) const
{
    return indexOf(itemId) >= 0;
}

double AgenticHighlightModel::opacityFor(int itemId) const
{
    const int row = indexOf(itemId);
    return row < 0 ? 0.0 : opacityAt(m_entries.at(row), nowMs());
}

QColor AgenticHighlightModel::colorFor(int itemId) const
{
    const int row = indexOf(itemId);
    return row < 0 ? QColor() : m_entries.at(row).color;
}

QString AgenticHighlightModel::labelFor(int itemId) const
{
    const int row = indexOf(itemId);
    return row < 0 ? QString() : m_entries.at(row).label;
}

void AgenticHighlightModel::setDefaultDurationMs(int ms)
{
    ms = std::clamp(ms, 1, kMaxDurationMs);
    if (ms != m_defaultDurationMs) {
        m_defaultDurationMs = ms;
        Q_EMIT defaultsChanged();
    }
}

void AgenticHighlightModel::setFadeDurationMs(int ms)
{
    ms = std::clamp(ms, 0, kMaxDurationMs);
    if (ms != m_fadeDurationMs) {
        m_fadeDurationMs = ms;
        Q_EMIT defaultsChanged();
    }
}

void AgenticHighlightModel::setDefaultColor(const QColor &color)
{
    if (color.isValid() && color != m_defaultColor) {
        m_defaultColor = color;
        Q_EMIT defaultsChanged();
    }
}

void AgenticHighlightModel::setMaxHighlights(int max)
{
    m_maxHighlights = std::max(1, max);
    while (m_entries.size() > m_maxHighlights) {
        removeRowAt(0, false);
    }
    updateTimer();
}

void AgenticHighlightModel::removeRowAt(int row, bool expired)
{
    const int itemId = m_entries.at(row).itemId;
    beginRemoveRows(QModelIndex(), row, row);
    m_entries.removeAt(row);
    endRemoveRows();
    Q_EMIT countChanged();
    Q_EMIT highlightsChanged();
    bumpRevision();
    if (expired) {
        Q_EMIT highlightExpired(itemId);
    } else {
        Q_EMIT highlightRemoved(itemId);
    }
}

void AgenticHighlightModel::updateTimer()
{
    if (m_entries.isEmpty()) {
        m_tick.stop();
        return;
    }
    // a24: wake only when something visual can change. During the
    // hold phase opacity is a constant 1.0, so the old fixed 33ms
    // tick emitted dataChanged + bumpRevision() ~54 times per
    // default highlight for zero visual change, waking every QML
    // binding on revision/opacity. Sleep until the earliest fade
    // start (or expiry); tick at kTickMs only while a fade runs.
    // data() still computes remainingMs/progress live on read.
    const qint64 now = nowMs();
    qint64 nextWake = -1;
    for (const Entry &entry : m_entries) {
        const qint64 fadeStart = entry.expiresMs - entry.fadeMs;
        const qint64 wake = (entry.fadeMs > 0 && now < fadeStart) ? fadeStart : now + kTickMs;
        if (nextWake < 0 || wake < nextWake) {
            nextWake = wake;
        }
    }
    const int delay = static_cast<int>(std::clamp<qint64>(nextWake - now, 1, kMaxDurationMs));
    m_tick.setInterval(delay);
    m_tick.start();
}

void AgenticHighlightModel::bumpRevision()
{
    ++m_revision;
    Q_EMIT revisionChanged();
}

void AgenticHighlightModel::onTick()
{
    const qint64 now = nowMs();
    // Remove expired rows back-to-front so indices stay valid.
    for (int i = m_entries.size() - 1; i >= 0; --i) {
        if (now >= m_entries.at(i).expiresMs) {
            removeRowAt(i, true);
        }
    }
    // Emit only rows actually fading (contiguous ranges), and bump
    // revision only when a binding-visible value changed.
    bool emitted = false;
    for (int i = 0; i < m_entries.size();) {
        const Entry &entry = m_entries.at(i);
        const bool fading = entry.fadeMs > 0 && now > entry.expiresMs - entry.fadeMs;
        if (!fading) {
            ++i;
            continue;
        }
        int j = i;
        while (j + 1 < m_entries.size()) {
            const Entry &next = m_entries.at(j + 1);
            if (!(next.fadeMs > 0 && now > next.expiresMs - next.fadeMs)) {
                break;
            }
            ++j;
        }
        Q_EMIT dataChanged(index(i), index(j), {OpacityRole, RemainingMsRole, ProgressRole});
        emitted = true;
        i = j + 1;
    }
    if (emitted) {
        bumpRevision();
    }
    updateTimer();
}

} // namespace Mcp
