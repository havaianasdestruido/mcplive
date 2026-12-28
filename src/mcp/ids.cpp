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
            ref.sessionId = sessionId;
            const char *raw = producer->get(kMcpIdProperty);
            ref.uuid = normalizeUuid(raw ? QString::fromUtf8(raw) : QString());
            ref.write = [producer](const QString &uuid) { producer->set(kMcpIdProperty, uuid.toUtf8().constData()); };
            return ref;
        }
        if (kind == QLatin1String("track") && model->isTrack(sessionId)) {
            EntityRef ref;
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
            return entity->uuid;
        }
    }
    const QString minted = QUuid::createUuid().toString(QUuid::WithoutBraces);
    entity->write(minted);
    // Deliberately no setModified: lazy backfill persists on next save
    // (spike §8). The revision still bumps — observable state changed.
    bumpRevision();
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
