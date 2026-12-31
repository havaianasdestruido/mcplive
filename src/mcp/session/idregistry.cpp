/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "idregistry.h"

#include <QUuid>

namespace Mcp {

QString IdRegistry::normalize(const QString &uuid)
{
    const QUuid parsed(uuid);
    if (parsed.isNull()) {
        return QString();
    }
    return parsed.toString(QUuid::WithoutBraces);
}

QString IdRegistry::idForSessionId(int sessionId)
{
    if (sessionId < 0) {
        return QString();
    }
    const auto it = m_uuidBySessionId.constFind(sessionId);
    if (it != m_uuidBySessionId.constEnd()) {
        return it.value();
    }
    const QString uuid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_uuidBySessionId.insert(sessionId, uuid);
    m_sessionIdByUuid.insert(uuid, sessionId);
    return uuid;
}

void IdRegistry::bind(const QString &uuid, int sessionId)
{
    if (sessionId < 0) {
        return;
    }
    const QString normalized = normalize(uuid);
    if (normalized.isEmpty()) {
        return;
    }
    forget(sessionId);
    const auto previous = m_sessionIdByUuid.constFind(normalized);
    if (previous != m_sessionIdByUuid.constEnd()) {
        m_uuidBySessionId.remove(previous.value());
    }
    m_uuidBySessionId.insert(sessionId, normalized);
    m_sessionIdByUuid.insert(normalized, sessionId);
}

std::optional<int> IdRegistry::sessionIdFor(const QString &uuid) const
{
    const QString normalized = normalize(uuid);
    if (normalized.isEmpty()) {
        return std::nullopt;
    }
    const auto it = m_sessionIdByUuid.constFind(normalized);
    if (it == m_sessionIdByUuid.constEnd()) {
        return std::nullopt;
    }
    return it.value();
}

void IdRegistry::forget(int sessionId)
{
    const auto it = m_uuidBySessionId.constFind(sessionId);
    if (it == m_uuidBySessionId.constEnd()) {
        return;
    }
    m_sessionIdByUuid.remove(it.value());
    m_uuidBySessionId.remove(sessionId);
}

void IdRegistry::clear()
{
    m_uuidBySessionId.clear();
    m_sessionIdByUuid.clear();
}

int IdRegistry::size() const
{
    return m_uuidBySessionId.size();
}

} // namespace Mcp
