/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QHash>
#include <QString>

#include <optional>

namespace Mcp {

/**
 * @brief Bidirectional map between stable MCP entity ids (UUID strings) and
 * the volatile integer ids the Kdenlive model uses within a session.
 *
 * The registry only owns the mapping. Persisting the UUID (as the MLT
 * property `kdenlive:mcp_id` on the entity's MLT object) and reading it back
 * on load is the caller's job; see dev-docs/mcp/spike-stable-ids.md for
 * where each entity kind stores it and which code paths must carry it over
 * when a producer/transition/filter is recreated.
 *
 * Thread affinity: NOT thread-safe. Use only from the main (GUI) thread,
 * like every other part of the document model. The MCP dispatcher already
 * serializes tool calls onto that thread, so no locking is needed or wanted
 * here.
 *
 * One instance per id namespace: Kdenlive session ids are NOT globally
 * unique. Timeline clips/tracks/compositions/groups/markers/subtitles share
 * the KdenliveDoc::next_id counter, bin items and effect items share the
 * AbstractTreeModel counter, and a mix has no id of its own (it is keyed by
 * the second clip's id). A single registry mixing those namespaces would
 * silently alias a clip with an effect. Keep one registry per namespace
 * (e.g. timeline, tree/effects, mixes) per document, and clear() it when
 * the document closes (KdenliveDoc resets next_id per document, so session
 * ids are reused across documents).
 *
 * UUID format: canonical QUuid string without braces, lower case
 * (QUuid::createUuid().toString(QUuid::WithoutBraces)). bind() and
 * sessionIdFor() accept braced/upper-case input and normalize it, so a
 * value read back from a project file written by another tool still hits.
 */
class IdRegistry
{
public:
    IdRegistry() = default;

    /**
     * Return the stable UUID for @p sessionId, minting and remembering a
     * fresh one if this session id has none yet. The caller is responsible
     * for writing a minted UUID to the entity's `kdenlive:mcp_id` property
     * if it should survive a save; until then it is session-only.
     */
    QString idForSessionId(int sessionId);

    /**
     * Bind an existing UUID (backfill on load) to @p sessionId.
     * Any previous binding of either side is replaced. If @p uuid was bound
     * to a different session id, that entity loses its mapping here: callers
     * loading a project must check sessionIdFor() first and mint a fresh id
     * for the duplicate instead (duplicated sequences/projects copy
     * `kdenlive:mcp_id` verbatim). Empty or invalid UUIDs are ignored.
     */
    void bind(const QString &uuid, int sessionId);

    /** Session id bound to @p uuid, or std::nullopt if unknown (stale id). */
    std::optional<int> sessionIdFor(const QString &uuid) const;

    /** Drop the mapping for @p sessionId, if any (entity deleted). */
    void forget(int sessionId);

    /** Drop every mapping (document closed). */
    void clear();

    /** Number of live mappings. For diagnostics/tests. */
    int size() const;

private:
    static QString normalize(const QString &uuid);

    QHash<int, QString> m_uuidBySessionId;
    QHash<QString, int> m_sessionIdByUuid;
};

} // namespace Mcp
