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
#include <QJsonDocument>
#include <QModelIndex>
#include <QUndoStack>
#include <QUuid>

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
    const QUuid uuid(raw.trimmed());
    return uuid.isNull() ? QString() : uuid.toString(QUuid::WithoutBraces);
}

std::optional<EntityRef> findEntity(const QString &kind, int sessionId)
{
    for (const auto &model : timelines()) {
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
    }
    return std::nullopt;
}

/** All session ids of a kind across loaded timelines, via the item
 *  model interface (no public id enumeration on TimelineModel). */
std::vector<int> allSessionIds(const QString &kind)
{
    std::vector<int> out;
    for (const auto &model : timelines()) {
        const int rows = model->rowCount();
        for (int row = 0; row < rows; ++row) {
            const QModelIndex trackIndex = model->index(row, 0);
            if (kind == QLatin1String("track")) {
                out.push_back(model->data(trackIndex, TimelineModel::ItemIdRole).toInt());
                continue;
            }
            const int children = model->rowCount(trackIndex);
            for (int child = 0; child < children; ++child) {
                const QModelIndex index = model->index(child, 0, trackIndex);
                const int id = model->data(index, TimelineModel::ItemIdRole).toInt();
                if ((kind == QLatin1String("clip") && model->isClip(id)) ||
                    (kind == QLatin1String("composition") && model->isComposition(id))) {
                    out.push_back(id);
                }
            }
        }
    }
    return out;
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
QString fingerprint(const QString &kind, const EntityRef &entity)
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
        return QStringLiteral("clip|%1|%2|%3|%4|%5|%6")
            .arg(seq, entity.model->getClipBinId(entity.sessionId))
            .arg(entity.model->getClipPosition(entity.sessionId))
            .arg(entity.model->getClipPlaytime(entity.sessionId))
            .arg(producer->get_in())
            .arg(producer->get_out());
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
    const QJsonDocument parsed = QJsonDocument::fromJson(d->getDocumentProperty(QLatin1String(kIdMapProperty)).toUtf8());
    return parsed.isObject() ? parsed.object() : QJsonObject();
}

/** Refresh the fingerprint map for every entity that currently has an
 *  id. Called from persistentIdFor (mutation side only; reads never
 *  write document properties). Prunes entries whose UUID is no longer
 *  live, so deleted entities cannot resurrect onto a twin. */
void refreshIdMap()
{
    KdenliveDoc *d = doc();
    if (d == nullptr) {
        return;
    }
    QJsonObject map;
    for (const QString &kind : {QStringLiteral("clip"), QStringLiteral("track"), QStringLiteral("composition")}) {
        for (const int sessionId : allSessionIds(kind)) {
            const auto entity = findEntity(kind, sessionId);
            if (!entity || entity->uuid.isEmpty()) {
                continue;
            }
            const QString fp = fingerprint(kind, *entity);
            if (!fp.isEmpty()) {
                map.insert(entity->uuid, fp);
            }
        }
    }
    const QString serialized = QString::fromUtf8(QJsonDocument(map).toJson(QJsonDocument::Compact));
    if (d->getDocumentProperty(QLatin1String(kIdMapProperty)) != serialized) {
        // No setModified: same lazy-persist contract as minting.
        d->setDocumentProperty(QLatin1String(kIdMapProperty), serialized);
    }
}

/** Rebind a UUID lost on load. Returns the healed session id, or -1.
 *  Binds only when exactly one live entity matches the stored
 *  fingerprint and carries no id of its own. */
int healLostId(const QString &kind, const QString &uuid)
{
    const QString wanted = loadIdMap().value(uuid).toString();
    if (wanted.isEmpty() || !wanted.startsWith(kind + QLatin1Char('|'))) {
        return -1;
    }
    int match = -1;
    for (const int candidate : allSessionIds(kind)) {
        const auto entity = findEntity(kind, candidate);
        if (!entity || !entity->uuid.isEmpty()) {
            continue;
        }
        if (fingerprint(kind, *entity) == wanted) {
            if (match != -1) {
                return -1; // ambiguous twin: never guess
            }
            match = candidate;
        }
    }
    if (match == -1) {
        return -1;
    }
    const auto entity = findEntity(kind, match);
    if (!entity || !entity->write) {
        return -1;
    }
    entity->write(uuid);
    qWarning() << "MCP: healed lost" << kind << "id" << uuid << "on session id" << match << "(upstream load dropped kdenlive:mcp_id)";
    return match;
}

// ------------------------------------------------------------- revision

quint64 &revisionCounter()
{
    static quint64 counter = 0;
    return counter;
}

void bumpRevision()
{
    ++revisionCounter();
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
    if (!pCore || pCore->currentDoc() == nullptr) {
        return; // undoStack() dereferences the document
    }
    const auto stack = pCore->undoStack();
    if (stack && hooked.lock() == stack) {
        return;
    }
    hooked = stack;
    const QUndoStack *raw = stack.get();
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
        for (const int otherId : allSessionIds(kind)) {
            if (otherId == sessionId) {
                break; // we are the first bind
            }
            if (existingPersistentId(kind, otherId) == entity->uuid) {
                qWarning() << "MCP: duplicate" << kind << "id" << entity->uuid << "on session id" << sessionId << "; re-minting";
                entity->uuid.clear();
                break;
            }
        }
        if (!entity->uuid.isEmpty()) {
            refreshIdMap();
            return entity->uuid;
        }
    }
    const QString minted = QUuid::createUuid().toString(QUuid::WithoutBraces);
    entity->write(minted);
    // Deliberately no setModified: lazy backfill persists on next save
    // (spike §8). The revision still bumps — observable state changed.
    bumpRevision();
    refreshIdMap();
    return minted;
}

std::optional<ResolvedId> resolveId(const QString &id)
{
    const QString text = id.trimmed();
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

    bool numeric = false;
    const int sessionId = rest.toInt(&numeric);
    if (numeric) {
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
    for (const int candidate : allSessionIds(out.kind)) {
        if (existingPersistentId(out.kind, candidate) == out.uuid) {
            out.sessionId = candidate;
            out.persistent = true;
            return out;
        }
    }
    // Load-carry healing: upstream load may have dropped the property
    // (see healLostId). One unambiguous fingerprint match rebinds it.
    const int healed = healLostId(out.kind, out.uuid);
    if (healed != -1) {
        bumpRevision();
        refreshIdMap();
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

bool checkExpectedRevision(const QJsonObject &args, ToolResult &error)
{
    if (!args.contains(QStringLiteral("expected_revision"))) {
        return true;
    }
    const QJsonValue expected = args.value(QStringLiteral("expected_revision"));
    const quint64 current = currentRevision();
    if (expected.isDouble() && quint64(expected.toDouble()) == current) {
        return true;
    }
    QJsonObject detail;
    detail.insert(QStringLiteral("expected_revision"), expected);
    detail.insert(QStringLiteral("current_revision"), double(current));
    error = ToolResult::error(
        QStringLiteral("Stale expected_revision: the project changed since you read it (current revision is %1). Re-read the timeline/project, then retry with expected_revision %1 or omit it.")
            .arg(current),
        detail);
    return false;
}

} // namespace Mcp
