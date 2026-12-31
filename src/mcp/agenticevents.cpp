/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/agenticevents.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QMutexLocker>

#include <utility>

namespace Mcp {

QJsonObject AgentEvent::toJson() const
{
    QJsonArray idArray;
    for (const QString &id : ids) {
        idArray.append(id);
    }
    QJsonObject json;
    json.insert(QStringLiteral("tool"), tool);
    json.insert(QStringLiteral("action"), action);
    json.insert(QStringLiteral("summary"), summary);
    json.insert(QStringLiteral("ids"), idArray);
    json.insert(QStringLiteral("frame"), frame);
    // Same convention as the rest of the MCP layer (transaction.cpp):
    // revision travels as a JSON number, not a string.
    json.insert(QStringLiteral("revision"), static_cast<double>(revision));
    json.insert(QStringLiteral("timestamp"), timestamp.isValid() ? timestamp.toUTC().toString(Qt::ISODateWithMs) : QString());
    return json;
}

AgentEvent AgentEvent::fromJson(const QJsonObject &json)
{
    AgentEvent event;
    event.tool = json.value(QStringLiteral("tool")).toString();
    event.action = json.value(QStringLiteral("action")).toString();
    event.summary = json.value(QStringLiteral("summary")).toString();
    const QJsonArray idArray = json.value(QStringLiteral("ids")).toArray();
    event.ids.reserve(idArray.size());
    for (const QJsonValue &id : idArray) {
        if (id.isString()) {
            event.ids.append(id.toString());
        }
    }
    event.frame = json.value(QStringLiteral("frame")).toVariant().toLongLong();
    if (!json.contains(QStringLiteral("frame"))) {
        event.frame = -1;
    }
    const double revision = json.value(QStringLiteral("revision")).toDouble(0.0);
    event.revision = revision > 0.0 && revision <= 9007199254740991.0 ? static_cast<quint64>(revision) : 0;
    const QString timestamp = json.value(QStringLiteral("timestamp")).toString();
    if (!timestamp.isEmpty()) {
        event.timestamp = QDateTime::fromString(timestamp, Qt::ISODateWithMs).toUTC();
    }
    return event;
}

AgenticEventBus::AgenticEventBus()
    : QObject(nullptr)
{
    // Queued cross-thread delivery of eventPublished() needs the
    // metatype registered; Q_DECLARE_METATYPE alone is not enough
    // for Qt::QueuedConnection argument marshalling.
    qRegisterMetaType<AgentEvent>();
}

AgenticEventBus &AgenticEventBus::instance()
{
    // Meyers singleton: parentless, lives until process exit. The
    // first call fixes thread affinity — GUI code should make that
    // call (see header).
    static AgenticEventBus bus;
    return bus;
}

AgentEvent AgenticEventBus::publish(AgentEvent event)
{
    // The ring bounds count, not bytes: one event with a megabyte
    // summary / id list would be retained and replayed to every
    // panel that opens. Cap fields at the bus boundary.
    event.tool = event.tool.left(128);
    event.action = event.action.left(64);
    event.summary = event.summary.left(512);
    if (event.ids.size() > 64) {
        event.ids = event.ids.mid(0, 64);
    }
    for (QString &id : event.ids) {
        id = id.left(128);
    }
    if (!event.timestamp.isValid()) {
        event.timestamp = QDateTime::currentDateTimeUtc();
    }
    {
        QMutexLocker locker(&m_mutex);
        m_ring[static_cast<size_t>(m_head)] = event;
        m_head = (m_head + 1) % RingCapacity;
        if (m_count < RingCapacity) {
            ++m_count;
        }
    }
    // Emit outside the lock: receivers may call events()/clear()/
    // publish() reentrantly.
    Q_EMIT eventPublished(event);
    return event;
}

AgentEvent AgenticEventBus::publish(const QString &tool, const QString &action, const QString &summary, const QStringList &ids, qint64 frame, quint64 revision)
{
    AgentEvent event;
    event.tool = tool;
    event.action = action;
    event.summary = summary;
    event.ids = ids;
    event.frame = frame;
    event.revision = revision;
    return publish(std::move(event));
}

QVector<AgentEvent> AgenticEventBus::events() const
{
    QMutexLocker locker(&m_mutex);
    QVector<AgentEvent> snapshot;
    snapshot.reserve(m_count);
    const int start = (m_head - m_count + RingCapacity) % RingCapacity;
    for (int i = 0; i < m_count; ++i) {
        snapshot.append(m_ring[static_cast<size_t>((start + i) % RingCapacity)]);
    }
    return snapshot;
}

QVector<AgentEvent> AgenticEventBus::recent(int maxCount) const
{
    if (maxCount <= 0) {
        return {};
    }
    QMutexLocker locker(&m_mutex);
    const int wanted = qMin(maxCount, m_count);
    QVector<AgentEvent> snapshot;
    snapshot.reserve(wanted);
    const int start = (m_head - wanted + RingCapacity) % RingCapacity;
    for (int i = 0; i < wanted; ++i) {
        snapshot.append(m_ring[static_cast<size_t>((start + i) % RingCapacity)]);
    }
    return snapshot;
}

std::optional<AgentEvent> AgenticEventBus::latest() const
{
    QMutexLocker locker(&m_mutex);
    if (m_count == 0) {
        return std::nullopt;
    }
    return m_ring[static_cast<size_t>((m_head - 1 + RingCapacity) % RingCapacity)];
}

int AgenticEventBus::size() const
{
    QMutexLocker locker(&m_mutex);
    return m_count;
}

bool AgenticEventBus::isEmpty() const
{
    return size() == 0;
}

void AgenticEventBus::clear()
{
    bool hadEvents = false;
    {
        QMutexLocker locker(&m_mutex);
        hadEvents = m_count > 0;
        // Release the strings/lists now instead of holding up to 500
        // stale summaries until the slots are overwritten.
        m_ring.fill(AgentEvent{});
        m_head = 0;
        m_count = 0;
    }
    if (hadEvents) {
        Q_EMIT cleared();
    }
}

} // namespace Mcp
