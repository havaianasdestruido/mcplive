/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>
#include <QString>

#include <optional>

namespace Mcp {

struct ToolResult;

/**
 * Persistent entity ids + document revision (Phase 2, contract frozen in
 * PROTOCOL.md; design in dev-docs/mcp/spike-stable-ids.md).
 *
 * Timeline entities (clip/track/composition) carry a UUID in the MLT
 * property `kdenlive:mcp_id` on the object that serializes with them:
 * the clip's cut producer (never its shared parent), the track tractor,
 * the composition transition. Minting is lazy: the first mutation-side
 * exposure (persistentIdFor) creates it; reads never mint
 * (existingPersistentId). Minting does NOT mark the document modified —
 * ids persist on the next save, whoever triggers it; until then a
 * reopened project may mint different ids (spike §8).
 *
 * Bin clips and sequences already have persistent UUIDs
 * (kdenlive:control_uuid / kdenlive:uuid) and are not minted here;
 * resolveId accepts them as passthrough.
 *
 * Session ids from Phase 1 (`clip:123`) keep resolving within the
 * session. All functions run on the main (GUI) thread and tolerate
 * "no project open" (empty/nullopt, never crash).
 *
 * Load carry (Phase 7 audit): upstream load recreates tracks,
 * compositions and some clip producers copying only whitelists, which
 * drops `kdenlive:mcp_id`. Until the explicit upstream carries land,
 * persistentIdFor refreshes a fingerprint map in the document
 * property `mcp_id_map` and resolveId rebinds a lost UUID when
 * exactly one id-less entity still matches its fingerprint.
 */

/** UUID (without braces) for kind+sessionId, minting `kdenlive:mcp_id`
 *  on the entity if needed. Returns "" when the entity does not exist
 *  or the kind has no persistent id (effect/group/mix/folder in v1).
 *  Duplicate UUIDs (duplicated sequence, imported project): first bind
 *  wins; a later duplicate is re-minted and its property rewritten. */
QString persistentIdFor(const QString &kind, int sessionId);

/** Existing UUID for kind+sessionId, "" if none. Never mints, never
 *  mutates — safe for read tools. */
QString existingPersistentId(const QString &kind, int sessionId);

struct ResolvedId {
    QString kind;
    int sessionId = -1; // -1 for bin/sequence passthrough
    QString uuid;       // without braces, "" for pure session ids
    bool persistent = false;
};

/** Resolve `clip:<uuid>`, `clip:123` (also track/composition, plus
 *  bin:<uuid>/sequence:<uuid> passthrough). nullopt = malformed,
 *  unknown kind, or stale id (uuid not present in the open project /
 *  session id not found). */
std::optional<ResolvedId> resolveId(const QString &id);

/** Monotonic document revision: bumps on every undo-stack change
 *  (edit/undo/redo), on document switch, and when an id is minted.
 *  Only equality matters; clients echo it back as expected_revision. */
quint64 currentRevision();

/** If args carries expected_revision and it differs from
 *  currentRevision(), fills error (actionable, includes the current
 *  revision) and returns false. Absent expected_revision = no check. */
bool checkExpectedRevision(const QJsonObject &args, ToolResult &error);

} // namespace Mcp
