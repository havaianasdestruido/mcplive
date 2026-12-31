/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/ids.h"

#include "core.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "mcp/notifications.h"
#include "mcp/tools/toolregistry.h"
#include "assets/model/assetparametermodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QDebug>
#include <QHash>
#include <QJsonDocument>
#include <QModelIndex>
#include <QPointer>
#include <QUndoStack>
#include <QUuid>

#include <cmath>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

constexpr const char *kMcpIdProperty = "kdenlive:mcp_id";

bool isTimelineKind(const QString &kind)
{
    return kind == QLatin1String("clip") || kind == QLatin1String("track") || kind == QLatin1String("composition");
}

KdenliveDoc *doc()
{
    return pCore ? pCore->currentDoc() : nullptr;
}

// Defined with the revision counter below; refreshIdMap() (above it
// in this file) needs to know whether a mutation batch is open.
int &revisionBatchDepth();

// Set when refreshIdMap() defers to the end of the open revision
// batch; flushed by endRevisionBatch() / flushPersistentIdMap().
bool &idMapRefreshPending()
{
    static bool pending = false;
    return pending;
}

// Defined below; healLostId() flushes a deferred refresh first so a
// resolve in the same call stack sees a current fingerprint map (a07).
bool doRefreshIdMap();

/** Every loaded timeline model of the open document. Session ids are
 *  unique document-wide (KdenliveDoc::next_id), so searching all loaded
 *  sequences is correct and finds entities outside the active one. */
std::vector<std::shared_ptr<TimelineItemModel>> timelines()
{
    std::vector<std::shared_ptr<TimelineItemModel>> out;
    KdenliveDoc *d = doc();
    if (d == nullptr) {
        return out;
    }
    for (const QUuid &uuid : d->getTimelinesUuids()) {
        if (auto model = d->getTimeline(uuid, true)) {
            out.push_back(model);
        }
    }
    return out;
}

/** Read/write access to one entity's `kdenlive:mcp_id`. The MLT object
 *  is the one from spike §1: clip cut producer, track tractor,
 *  composition transition. */
struct EntityRef {
    int sessionId = -1;
    QString uuid; // current property value, normalized, "" if absent
    std::shared_ptr<TimelineItemModel> model; // owning timeline (fingerprint)
    std::function<void(const QString &)> write; // set property
};

QString normalizeUuid(const QString &raw)
{
    // Fast path: ids this server minted (and most project files) are
    // already canonical "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" lower
    // case. Scans call this once per entity, so skip the QUuid
    // parse+reformat (two allocations) for the common shape.
    const QString trimmed = raw.trimmed();
    if (trimmed.size() == 36 && trimmed.at(8) == QLatin1Char('-') && trimmed.at(13) == QLatin1Char('-')
        && trimmed.at(18) == QLatin1Char('-') && trimmed.at(23) == QLatin1Char('-')) {
        bool canonical = true;
        bool anyNonZero = false; // all-zero is QUuid::isNull, not an id
        for (int i = 0; i < 36 && canonical; ++i) {
            if (i == 8 || i == 13 || i == 18 || i == 23) {
                continue;
            }
            const QChar c = trimmed.at(i);
            canonical = (c >= QLatin1Char('0') && c <= QLatin1Char('9')) || (c >= QLatin1Char('a') && c <= QLatin1Char('f'));
            anyNonZero = anyNonZero || c != QLatin1Char('0');
        }
        canonical = canonical && anyNonZero;
        if (canonical) {
            return trimmed;
        }
    }
    const QUuid uuid(trimmed);
    return uuid.isNull() ? QString() : uuid.toString(QUuid::WithoutBraces);
}

/** EntityRef for one entity of one already-known timeline model, or
 *  nullopt when the id is not that kind on that model (or its MLT
 *  object is gone). Split out of findEntity so enumeration below can
 *  build refs in the same pass that discovers the ids instead of
 *  re-searching every timeline per entity. */
std::optional<EntityRef> entityInModel(const std::shared_ptr<TimelineItemModel> &model, const QString &kind, int sessionId)
{
    if (kind == QLatin1String("clip") && model->isClip(sessionId)) {
        // getClipProducer asserts on unknown ids; isClip guards it.
        // It returns the cut producer (m_producer), never the parent.
        auto producer = model->getClipProducer(sessionId);
        if (!producer) {
            return std::nullopt;
        }
        EntityRef ref;
        ref.model = model;
        ref.sessionId = sessionId;
        const char *raw = producer->get(kMcpIdProperty);
        ref.uuid = normalizeUuid(raw ? QString::fromUtf8(raw) : QString());
        ref.write = [producer](const QString &uuid) { producer->set(kMcpIdProperty, uuid.toUtf8().constData()); };
        return ref;
    }
    if (kind == QLatin1String("track") && model->isTrack(sessionId)) {
        EntityRef ref;
        ref.model = model;
        ref.sessionId = sessionId;
        ref.uuid = normalizeUuid(model->getTrackProperty(sessionId, QLatin1String(kMcpIdProperty)).toString());
        ref.write = [model, sessionId](const QString &uuid) {
            model->setTrackProperty(sessionId, QLatin1String(kMcpIdProperty), uuid);
        };
        return ref;
    }
    if (kind == QLatin1String("composition") && model->isComposition(sessionId)) {
        // getCompositionPtr is protected; the parameter model is the
        // public handle and getAsset() is the transition itself.
        auto compo = model->getCompositionParameterModel(sessionId);
        if (!compo || compo->getAsset() == nullptr) {
            return std::nullopt;
        }
        EntityRef ref;
        ref.model = model;
        ref.sessionId = sessionId;
        const char *raw = compo->getAsset()->get(kMcpIdProperty);
        ref.uuid = normalizeUuid(raw ? QString::fromUtf8(raw) : QString());
        ref.write = [compo](const QString &uuid) { compo->getAsset()->set(kMcpIdProperty, uuid.toUtf8().constData()); };
        return ref;
    }
    return std::nullopt;
}

std::optional<EntityRef> findEntity(const QString &kind, int sessionId)
{
    for (const auto &model : timelines()) {
        if (auto ref = entityInModel(model, kind, sessionId)) {
            return ref;
        }
    }
    return std::nullopt;
}

/** Single-pass enumeration of every entity of one kind across loaded
 *  timelines, in the same order the old allSessionIds() produced
 *  (timelines in getTimelinesUuids order; tracks by row, clips and
 *  compositions row-major) -- first-bind dedupe and first-match
 *  resolve depend on that order. The visitor returns false to stop.
 *
 *  This replaces the old pattern of allSessionIds() + findEntity() per
 *  id, where every findEntity rebuilt timelines() and re-probed every
 *  model: O(entities x timelines) with a QVariant model->data() walk
 *  per entity, i.e. quadratic in project size on the mutation path
 *  (persistentIdFor -> refreshIdMap did it for all three kinds on
 *  every described clip/track/composition). Now: one timelines()
 *  build and one row walk per call, O(entities). */
void forEachEntityOfKind(const QString &kind, const std::function<bool(const EntityRef &)> &visitor)
{
    for (const auto &model : timelines()) {
        const int rows = model->rowCount();
        for (int row = 0; row < rows; ++row) {
            const QModelIndex trackIndex = model->index(row, 0);
            if (kind == QLatin1String("track")) {
                const int id = model->data(trackIndex, TimelineModel::ItemIdRole).toInt();
                if (const auto ref = entityInModel(model, kind, id)) {
                    if (!visitor(*ref)) {
                        return;
                    }
                }
                continue;
            }
            const int children = model->rowCount(trackIndex);
            for (int child = 0; child < children; ++child) {
                const QModelIndex index = model->index(child, 0, trackIndex);
                const int id = model->data(index, TimelineModel::ItemIdRole).toInt();
                if ((kind == QLatin1String("clip") && model->isClip(id)) ||
                    (kind == QLatin1String("composition") && model->isComposition(id))) {
                    if (const auto ref = entityInModel(model, kind, id)) {
                        if (!visitor(*ref)) {
                            return;
                        }
                    }
                }
            }
        }
    }
}

/** Single-pass enumeration of every entity of every kind (refreshIdMap).
 *  Per model and track row: the track, then its clips/compositions.
 *  Order across kinds differs from three forEachEntityOfKind passes,
 *  which is fine for building the fingerprint map (a JSON object). */
void forEachEntity(const std::function<void(const QString &kind, const EntityRef &)> &visitor)
{
    for (const auto &model : timelines()) {
        const int rows = model->rowCount();
        for (int row = 0; row < rows; ++row) {
            const QModelIndex trackIndex = model->index(row, 0);
            const int trackId = model->data(trackIndex, TimelineModel::ItemIdRole).toInt();
            if (const auto ref = entityInModel(model, QStringLiteral("track"), trackId)) {
                visitor(QStringLiteral("track"), *ref);
            }
            const int children = model->rowCount(trackIndex);
            for (int child = 0; child < children; ++child) {
                const QModelIndex index = model->index(child, 0, trackIndex);
                const int id = model->data(index, TimelineModel::ItemIdRole).toInt();
                if (model->isClip(id)) {
                    if (const auto ref = entityInModel(model, QStringLiteral("clip"), id)) {
                        visitor(QStringLiteral("clip"), *ref);
                    }
                }
                if (model->isComposition(id)) {
                    if (const auto ref = entityInModel(model, QStringLiteral("composition"), id)) {
                        visitor(QStringLiteral("composition"), *ref);
                    }
                }
            }
        }
    }
}

// ------------------------------------------------- load-carry healing
//
// Audit (Phase 7, spike-stable-ids §4): upstream load recreates the
// objects carrying kdenlive:mcp_id and copies only whitelists, so the
// property dies on load for tracks (meltBuilder setTrackProperty
// whitelist), compositions (CompositionModel::construct copies only
// asset params + force_track) and clips whose loaded producer is
// discarded by giveMasterAndGetTimelineProducer (shared master,
// disabled, timewarp/remap, placeholder). The explicit upstream
// carries are listed in the Phase 7 REPORT; until they land, ids.cpp
// self-heals: every mint/exposure refreshes a fingerprint map in the
// document property below (round-trips as
// kdenlive:docproperties.mcp_id_map; key must contain no dot, the
// loader splits on it), and resolveId() rebinds a lost UUID to the
// single entity whose fingerprint still matches and which carries no
// id yet. Ambiguous or stale fingerprints never bind.

constexpr const char *kIdMapProperty = "mcp_id_map";

/** Stable-enough identity of one entity across save/load. Position is
 *  part of it on purpose: a moved entity simply fails to heal (safe)
 *  instead of binding to whatever now sits at the old spot... unless
 *  an identical twin moved into the exact spot, which the
 *  exactly-one-candidate rule in healLostId() cannot distinguish. */
QString fingerprint(const QString &kind, const EntityRef &entity, bool legacy = false)
{
    if (!entity.model) {
        return QString();
    }
    const QString seq = entity.model->uuid().toString(QUuid::WithoutBraces);
    if (kind == QLatin1String("clip")) {
        auto producer = entity.model->getClipProducer(entity.sessionId);
        if (!producer) {
            return QString();
        }
        if (legacy) {
            // Pre-a31 format (no track): only used to heal maps written
            // by older builds. Identical clips at the same frame on
            // different tracks collide here, which made healLostId()
            // refuse every twin (measured: 1000/1000 video clip UUIDs
            // lost on reopen of a 16-track project, a31-large-project).
            return QStringLiteral("clip|%1|%2|%3|%4|%5|%6")
                .arg(seq, entity.model->getClipBinId(entity.sessionId))
                .arg(entity.model->getClipPosition(entity.sessionId))
                .arg(entity.model->getClipPlaytime(entity.sessionId))
                .arg(producer->get_in())
                .arg(producer->get_out());
        }
        // Track identity must be part of the fingerprint: position is
        // only a frame, so the same bin clip cut identically at the
        // same frame on N tracks (the normal multicam/stacked layout)
        // produced N identical fingerprints and healing never bound.
        // Track position/kind/name survive save/load; the session id
        // does not, so it must not be used here.
        const int trackId = entity.model->getClipTrackId(entity.sessionId);
        const int trackPos = trackId >= 0 ? entity.model->getTrackPosition(trackId) : -1;
        const int trackAudio = trackId >= 0 && entity.model->isAudioTrack(trackId) ? 1 : 0;
        const QString trackName = trackId >= 0
            ? entity.model->getTrackProperty(trackId, QStringLiteral("kdenlive:track_name")).toString()
            : QString();
        return QStringLiteral("clip|%1|%2|%3|%4|%5|%6|t%7|a%8|%9")
            .arg(seq, entity.model->getClipBinId(entity.sessionId))
            .arg(entity.model->getClipPosition(entity.sessionId))
            .arg(entity.model->getClipPlaytime(entity.sessionId))
            .arg(producer->get_in())
            .arg(producer->get_out())
            .arg(trackPos)
            .arg(trackAudio)
            .arg(trackName);
    }
    if (kind == QLatin1String("track")) {
        return QStringLiteral("track|%1|%2|%3|%4")
            .arg(seq)
            .arg(entity.model->getTrackPosition(entity.sessionId))
            .arg(entity.model->isAudioTrack(entity.sessionId) ? 1 : 0)
            .arg(entity.model->getTrackProperty(entity.sessionId, QStringLiteral("kdenlive:track_name")).toString());
    }
    if (kind == QLatin1String("composition")) {
        return QStringLiteral("composition|%1|%2|%3")
            .arg(seq)
            .arg(entity.model->getItemPosition(entity.sessionId))
            .arg(entity.model->getItemPlaytime(entity.sessionId));
    }
    return QString();
}

QJsonObject loadIdMap()
{
    KdenliveDoc *d = doc();
    if (d == nullptr) {
        return QJsonObject();
    }
    const QString raw = d->getDocumentProperty(QLatin1String(kIdMapProperty));
    // The map only changes through refreshIdMap() below (or a document
    // switch/load, which changes the raw string); cache the parse keyed
    // by the raw value instead of re-parsing the whole JSON object on
    // every heal attempt. Main thread only, like everything here.
    static QString cachedRaw;
    static QJsonObject cachedMap;
    if (raw == cachedRaw) {
        return cachedMap;
    }
    const QJsonDocument parsed = QJsonDocument::fromJson(raw.toUtf8());
    cachedRaw = raw;
    cachedMap = parsed.isObject() ? parsed.object() : QJsonObject();
    return cachedMap;
}

/** Refresh the fingerprint map for every entity that currently has an
 *  id. Called from persistentIdFor (mutation side only; reads never
 *  write document properties). Prunes entries whose UUID is no longer
 *  live, so deleted entities cannot resurrect onto a twin. */
bool doRefreshIdMap()
{
    KdenliveDoc *d = doc();
    if (d == nullptr) {
        return false;
    }
    QJsonObject map;
    forEachEntity([&map](const QString &kind, const EntityRef &entity) {
        if (entity.uuid.isEmpty()) {
            return;
        }
        const QString fp = fingerprint(kind, entity);
        if (!fp.isEmpty()) {
            map.insert(entity.uuid, fp);
        }
    });
    // Skip the serialize + document-property compare when nothing
    // changed since the last refresh of this document: describing an
    // already-minted entity (the common mutation-result path) used to
    // re-serialize the whole map every call. The property value is
    // still verified against the cached serialization, so a document
    // switch (even reusing the same address) cannot skip a needed
    // write -- a different property string forces the slow path.
    static QJsonObject cachedMap;
    static QString cachedSerialized;
    if (map == cachedMap && d->getDocumentProperty(QLatin1String(kIdMapProperty)) == cachedSerialized) {
        return false;
    }
    const QString serialized = QString::fromUtf8(QJsonDocument(map).toJson(QJsonDocument::Compact));
    const bool changed = d->getDocumentProperty(QLatin1String(kIdMapProperty)) != serialized;
    if (changed) {
        // No setModified: same lazy-persist contract as minting.
        d->setDocumentProperty(QLatin1String(kIdMapProperty), serialized);
    }
    cachedMap = map;
    cachedSerialized = serialized;
    return changed;
}

/** Refresh the fingerprint map, coalesced per mutation: describing
 *  M entities in one mutation (timeline_batch, split all_tracks,
 *  interchange import) used to run the full O(entities) refresh --
 *  plus a whole-map JSON serialize -- M times. Inside a revision
 *  batch (runMutation) the refresh is deferred to endRevisionBatch,
 *  which runs one full refresh against the final (or rolled-back)
 *  state, so the persisted map is exactly what the last immediate
 *  refresh would have written. The only observable difference is
 *  mid-mutation: code that saves the project inside the same
 *  mutation must call flushPersistentIdMap() first (project
 *  save/snapshot do). Outside a batch this refreshes immediately,
 *  as before. */
void refreshIdMap()
{
    if (revisionBatchDepth() > 0) {
        idMapRefreshPending() = true;
        return;
    }
    doRefreshIdMap();
}

int &idMintingSuppressedDepth()
{
    static int depth = 0;
    return depth;
}

/** Rebind a UUID lost on load. Returns the healed session id, or -1.
 *  Binds only when exactly one live entity matches the stored
 *  fingerprint and carries no id of its own. */
int healLostId(const QString &kind, const QString &uuid)
{
    if (idMintingSuppressedDepth() > 0) {
        return -1; // dry_run: resolving must not write kdenlive:mcp_id
    }
    if (idMapRefreshPending()) {
        // A mint/exposure earlier in this mutation deferred its
        // refresh; heal against the current map, not the stale one.
        idMapRefreshPending() = false;
        doRefreshIdMap();
    }
    const QString wanted = loadIdMap().value(uuid).toString();
    if (wanted.isEmpty() || !wanted.startsWith(kind + QLatin1Char('|'))) {
        return -1;
    }
    std::optional<EntityRef> match;
    bool ambiguous = false;
    forEachEntityOfKind(kind, [&](const EntityRef &entity) {
        if (!entity.uuid.isEmpty()) {
            return true;
        }
        if (fingerprint(kind, entity) == wanted) {
            if (match.has_value()) {
                ambiguous = true; // ambiguous twin: never guess
                return false;
            }
            match = entity;
        }
        return true;
    });
    if (ambiguous || !match.has_value()) {
        return -1;
    }
    // sec-a1: do NOT write the property here. resolveId() runs on
    // read paths (and in read-only sessions); healing used to mutate
    // the document and bump the revision from a read, and it
    // persisted a binding derived from the project file's own
    // mcp_id_map -- attacker-controlled input when the project came
    // from someone else. Return the session id only; the binding is
    // re-derived (and re-checked for ambiguity) on every resolve,
    // and persistentIdFor() on the mutation side mints/persists ids
    // through the normal path.
    qWarning() << "MCP: healed lost" << kind << "id" << uuid << "on session id" << match->sessionId << "(upstream load dropped kdenlive:mcp_id)";
    return match->sessionId;
}

// ------------------------------------------------- batch id index
//
// Inside one mutation (revision batch), resolveId() and the
// persistentIdFor() dedupe check each scanned every entity of the
// kind: a timeline_batch of M ops on distinct clips of an N-clip
// timeline paid O(M x N) entity visits (getClipProducer + MLT
// property read + uuid normalize per visit), and interchange import
// describing many existing clips paid the same. The index below is
// built lazily, per kind, on first need inside the batch (one
// O(entities of that kind) pass, enumeration order preserved so
// first-bind dedupe semantics are unchanged), updated on mint/heal,
// and dropped when the batch ends -- so it can never outlive the
// mutation (rollback included) or leak across documents. Hits are
// revalidated against the live entity; a miss or a stale hit falls
// back to the exact scan below and refreshes the entry, which keeps
// entities created/removed mid-batch correct. Mint-only mutations
// (clip_insert, OTIO placement) never build it.
struct BatchIdIndex {
    KdenliveDoc *doc = nullptr;
    QHash<QString, int> firstByKindUuid; // "kind|uuid" -> first session id
    // "kind|uuid" seen on 2+ live entities at build/scan time.
    // resolveId() must refuse duplicates (never guess which copy),
    // so the fast path needs this, not just the first bind (a06
    // reconciled with the later duplicate-refusal semantics).
    QHash<QString, bool> duplicateByKindUuid;
    QHash<QString, bool> builtKinds;
};

BatchIdIndex &batchIdIndex()
{
    static BatchIdIndex index;
    return index;
}

QString batchKey(const QString &kind, const QString &uuid)
{
    return kind + QLatin1Char('|') + uuid;
}

/** Build the per-kind index if inside a revision batch. Returns
 *  false outside a batch (callers keep the plain scan). */
bool ensureBatchIdIndex(const QString &kind)
{
    if (revisionBatchDepth() <= 0) {
        return false;
    }
    BatchIdIndex &index = batchIdIndex();
    if (index.doc != doc()) {
        index = BatchIdIndex();
        index.doc = doc();
    }
    if (!index.builtKinds.value(kind, false)) {
        index.builtKinds.insert(kind, true);
        forEachEntityOfKind(kind, [&index, &kind](const EntityRef &entity) {
            if (!entity.uuid.isEmpty()) {
                const QString key = batchKey(kind, entity.uuid);
                if (!index.firstByKindUuid.contains(key)) {
                    index.firstByKindUuid.insert(key, entity.sessionId); // first bind wins
                } else if (index.firstByKindUuid.value(key) != entity.sessionId) {
                    index.duplicateByKindUuid.insert(key, true);
                }
            }
            return true;
        });
    }
    return true;
}

void noteBatchId(const QString &kind, const QString &uuid, int sessionId, bool authoritative)
{
    BatchIdIndex &index = batchIdIndex();
    if (index.doc != doc() || !index.builtKinds.value(kind, false) || uuid.isEmpty()) {
        return;
    }
    const QString key = batchKey(kind, uuid);
    if (authoritative || !index.firstByKindUuid.contains(key)) {
        index.firstByKindUuid.insert(key, sessionId);
    }
}

void noteBatchDuplicate(const QString &kind, const QString &uuid)
{
    BatchIdIndex &index = batchIdIndex();
    if (index.doc == doc() && index.builtKinds.value(kind, false) && !uuid.isEmpty()) {
        index.duplicateByKindUuid.insert(batchKey(kind, uuid), true);
    }
}

void clearBatchIdIndex()
{
    batchIdIndex() = BatchIdIndex();
}

// ------------------------------------------------------------- revision

quint64 &revisionCounter()
{
    static quint64 counter = 0;
    return counter;
}

// While > 0, bumpRevision() still counts every change but defers the
// subscriber notification to endRevisionBatch(): one mutation macro
// pushes many undo commands (each firing indexChanged) plus possible
// id mints, and subscribers only ever need the final revision -- the
// 150 ms debounce in Notifications already coalesces delivery, this
// just stops re-arming its timer and re-scanning clients per push.
int &revisionBatchDepth()
{
    static int depth = 0;
    return depth;
}

bool &revisionNotifyPending()
{
    static bool pending = false;
    return pending;
}

void bumpRevision()
{
    ++revisionCounter();
    if (revisionBatchDepth() > 0) {
        revisionNotifyPending() = true;
        return;
    }
    // Phase 3: subscribed clients learn the document changed (human
    // edit, agent edit, undo/redo, document switch, id minting).
    // Debounced inside Notifications; no-op with no subscribers.
    Notifications::notifyRevisionChanged(revisionCounter());
}

/** Hook the current document's undo stack exactly once per stack.
 *  indexChanged fires on push/undo/redo — every mutation path that
 *  goes through the undo framework (all MCP writes, all GUI edits). */
void ensureRevisionHook()
{
    static std::weak_ptr<DocUndoStack> hooked;
    static QPointer<QUndoStack> hookedRaw;
    if (!pCore || pCore->currentDoc() == nullptr) {
        return; // undoStack() dereferences the document
    }
    const auto stack = pCore->undoStack();
    if (stack && hooked.lock() == stack) {
        return;
    }
    // Switching documents A->B->A must not stack a second connection
    // on A (each indexChanged would bump the revision twice).
    if (hookedRaw) {
        QObject::disconnect(hookedRaw, &QUndoStack::indexChanged, hookedRaw, nullptr);
    }
    hooked = stack;
    QUndoStack *raw = stack.get();
    hookedRaw = raw;
    bumpRevision(); // document switch (or first hook) invalidates echoes
    if (raw != nullptr) {
        QObject::connect(raw, &QUndoStack::indexChanged, raw, [](int) { bumpRevision(); });
    }
}

} // namespace

QString existingPersistentId(const QString &kind, int sessionId)
{
    if (!isTimelineKind(kind) || sessionId < 0) {
        return QString();
    }
    const auto entity = findEntity(kind, sessionId);
    return entity ? entity->uuid : QString();
}

QString existingPersistentId(const std::shared_ptr<TimelineItemModel> &model, const QString &kind, int sessionId)
{
    if (!model || !isTimelineKind(kind) || sessionId < 0) {
        return QString();
    }
    const auto entity = entityInModel(model, kind, sessionId);
    return entity ? entity->uuid : QString();
}

QString persistentIdFor(const QString &kind, int sessionId)
{
    if (!isTimelineKind(kind) || sessionId < 0) {
        return QString();
    }
    auto entity = findEntity(kind, sessionId);
    if (!entity) {
        return QString();
    }
    if (!entity->uuid.isEmpty()) {
        // Dedupe (spike §7): first bind wins. If another live entity of
        // this kind already carries the same UUID, this one is a copy
        // (duplicated sequence / imported project) and gets re-minted.
        bool duplicate = false;
        bool decided = false;
        if (ensureBatchIdIndex(kind)) {
            const auto &first = batchIdIndex().firstByKindUuid;
            const auto it = first.constFind(batchKey(kind, entity->uuid));
            if (it != first.constEnd()) {
                if (*it == sessionId) {
                    decided = true; // we are the first bind
                } else if (const auto other = findEntity(kind, *it); other && other->uuid == entity->uuid) {
                    duplicate = true; // earlier live bind, revalidated
                    decided = true;
                }
                // Stale first bind (removed mid-batch): scan decides.
            }
            // Absent from the index: created after the build, and an
            // undescribed copy could precede us -- scan decides.
        }
        if (!decided) {
            int firstOther = -1;
            forEachEntityOfKind(kind, [&](const EntityRef &other) {
                if (other.sessionId == sessionId) {
                    return false; // we are the first bind; stop scanning
                }
                if (other.uuid == entity->uuid) {
                    duplicate = true;
                    firstOther = other.sessionId;
                    return false;
                }
                return true;
            });
            noteBatchId(kind, entity->uuid, duplicate ? firstOther : sessionId, true);
            if (duplicate) {
                noteBatchDuplicate(kind, entity->uuid);
            }
        }
        if (duplicate) {
            qWarning() << "MCP: duplicate" << kind << "id" << entity->uuid << "on session id" << sessionId << "; re-minting";
            entity->uuid.clear();
        }
        if (!entity->uuid.isEmpty()) {
            refreshIdMap();
            return entity->uuid;
        }
    }
    if (idMintingSuppressedDepth() > 0) {
        return QString(); // dry_run: never mint (would bump revision)
    }
    const QString minted = QUuid::createUuid().toString(QUuid::WithoutBraces);
    entity->write(minted);
    // Deliberately no setModified: lazy backfill persists on next save
    // (spike §8). The revision still bumps — observable state changed.
    bumpRevision();
    noteBatchId(kind, minted, sessionId, false);
    refreshIdMap();
    return minted;
}

std::optional<ResolvedId> resolveId(const QString &id)
{
    // No trimming (sec-b4): " clip:123 " and friends are not ids this
    // server issued. Accepting aliases makes logs, summaries and
    // confirm bindings describe a different string than the entity
    // acted on.
    const QString &text = id;
    const int colon = text.indexOf(QLatin1Char(':'));
    if (colon <= 0 || colon == text.size() - 1) {
        return std::nullopt;
    }
    ResolvedId out;
    out.kind = text.left(colon);
    const QString rest = text.mid(colon + 1);

    if (out.kind == QLatin1String("bin") || out.kind == QLatin1String("sequence")) {
        // Already persistent upstream; passthrough (existence is the
        // caller's check — bin/sequence lookups live in their tools).
        out.uuid = normalizeUuid(rest);
        if (out.uuid.isEmpty()) {
            return std::nullopt;
        }
        out.persistent = true;
        return out;
    }
    if (!isTimelineKind(out.kind)) {
        return std::nullopt;
    }

    // Canonical session ids only: decimal, no sign, no leading zeros,
    // no surrounding whitespace (QString::toInt accepts all of those,
    // so clip:+0123 / clip: 123 used to alias clip:123).
    bool numeric = !rest.isEmpty() && rest.size() <= 10
        && (rest.size() == 1 || rest.at(0) != QLatin1Char('0'));
    for (const QChar c : rest) {
        numeric = numeric && c >= QLatin1Char('0') && c <= QLatin1Char('9');
    }
    bool parsed = false;
    const int sessionId = numeric ? rest.toInt(&parsed) : -1;
    if (numeric && parsed) {
        if (!findEntity(out.kind, sessionId)) {
            return std::nullopt; // stale session id
        }
        out.sessionId = sessionId;
        out.uuid = existingPersistentId(out.kind, sessionId);
        out.persistent = !out.uuid.isEmpty();
        return out;
    }

    out.uuid = normalizeUuid(rest);
    if (out.uuid.isEmpty()) {
        return std::nullopt;
    }
    int foundSessionId = -1;
    bool duplicate = false;
    bool decided = false;
    if (ensureBatchIdIndex(out.kind)) {
        const BatchIdIndex &index = batchIdIndex();
        const QString key = batchKey(out.kind, out.uuid);
        if (index.duplicateByKindUuid.value(key, false)) {
            duplicate = true;
            decided = true;
        } else if (const auto it = index.firstByKindUuid.constFind(key); it != index.firstByKindUuid.constEnd()) {
            // Revalidate: the entity may have been removed (or its id
            // re-minted) by an earlier op in this batch. A stale hit
            // falls back to the exact scan below.
            if (const auto live = findEntity(out.kind, *it); live && live->uuid == out.uuid) {
                foundSessionId = *it;
                decided = true;
            }
        }
        // Absent from the index: created after the build -- scan decides.
    }
    if (!decided) {
        forEachEntityOfKind(out.kind, [&](const EntityRef &candidate) {
            if (candidate.uuid == out.uuid) {
                if (foundSessionId != -1) {
                    duplicate = true; // copied entity: never guess which one
                    return false;
                }
                foundSessionId = candidate.sessionId;
            }
            return true;
        });
        if (duplicate) {
            noteBatchDuplicate(out.kind, out.uuid);
        } else if (foundSessionId != -1) {
            noteBatchId(out.kind, out.uuid, foundSessionId, true);
        }
    }
    if (duplicate) {
        qWarning() << "MCP: duplicate" << out.kind << "id" << out.uuid << "; refusing to resolve (expose ids via a mutation to re-mint the copy)";
        return std::nullopt;
    }
    if (foundSessionId != -1) {
        out.sessionId = foundSessionId;
        out.persistent = true;
        return out;
    }
    // Load-carry healing: upstream load may have dropped the property
    // (see healLostId). One unambiguous fingerprint match rebinds it.
    const int healed = healLostId(out.kind, out.uuid);
    if (healed != -1) {
        noteBatchId(out.kind, out.uuid, healed, true);
        // No bumpRevision()/refreshIdMap(): resolving is a read
        // (sec-a1, see healLostId).
        out.sessionId = healed;
        out.persistent = true;
        return out;
    }
    return std::nullopt; // stale_id: uuid not in the open project
}

quint64 currentRevision()
{
    ensureRevisionHook();
    return revisionCounter();
}

void beginRevisionBatch()
{
    ++revisionBatchDepth();
}

bool flushPersistentIdMap()
{
    if (idMapRefreshPending()) {
        idMapRefreshPending() = false;
        return doRefreshIdMap();
    }
    return false;
}

void endRevisionBatch()
{
    if (revisionBatchDepth() > 0) {
        --revisionBatchDepth();
    }
    if (revisionBatchDepth() == 0) {
        clearBatchIdIndex(); // never outlives the mutation
        // One full fingerprint-map refresh per mutation, against the
        // final state (rollback included), before subscribers are
        // told the new revision.
        flushPersistentIdMap();
    }
    if (revisionBatchDepth() == 0 && revisionNotifyPending()) {
        revisionNotifyPending() = false;
        Notifications::notifyRevisionChanged(revisionCounter());
    }
}

bool checkExpectedRevision(const QJsonObject &args, ToolResult &error)
{
    if (!args.contains(QStringLiteral("expected_revision"))) {
        return true;
    }
    const QJsonValue expected = args.value(QStringLiteral("expected_revision"));
    const quint64 current = currentRevision();
    // Exact integer only (sec-a1): quint64(5.5) truncated to 5 and
    // passed a revision check the client never actually made.
    const double expectedValue = expected.toDouble(-1);
    if (expected.isDouble() && expectedValue >= 0 && expectedValue <= 9007199254740991.0
        && expectedValue == static_cast<double>(quint64(expectedValue))
        && quint64(expectedValue) == current) {
        return true;
    }
    QJsonObject detail;
    detail.insert(QStringLiteral("code"), QStringLiteral("revision_conflict"));
    detail.insert(QStringLiteral("retryable"), true);
    detail.insert(QStringLiteral("expected_revision"), expected);
    detail.insert(QStringLiteral("current_revision"), double(current));
    error = ToolResult::error(
        QStringLiteral("Stale expected_revision: the project changed since you read it (current revision is %1). Re-read the timeline/project, then retry with expected_revision %1 or omit it.")
            .arg(current),
        detail);
    return false;
}

void bumpDocumentRevision()
{
    bumpRevision();
}

void setIdMintingSuppressed(bool suppressed)
{
    int &depth = idMintingSuppressedDepth();
    depth = suppressed ? depth + 1 : qMax(0, depth - 1);
}

} // namespace Mcp
