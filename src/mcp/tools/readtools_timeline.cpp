/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "readtools_timeline.h"

#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "mcp/ids.h"
#include "mcp/tools/toolregistry.h"
#include "profiles/profilemodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QModelIndex>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers

QString prefixedId(const char *kind, int sessionId)
{
    return QString::fromLatin1(kind) + QLatin1Char(':') + QString::number(sessionId);
}

/** Display id: persistent UUID form when the entity already has one
 *  (Phase 2), session form otherwise. Reads never mint. */
QString displayId(const char *kind, int sessionId)
{
    const QString uuid = existingPersistentId(QLatin1String(kind), sessionId);
    return uuid.isEmpty() ? prefixedId(kind, sessionId) : QString(QLatin1String(kind) + QLatin1Char(':') + uuid);
}

/** Parse "clip:123" (kind must match expectedKind when given) or a bare
 *  integer. Returns -1 when unparsable. */
int parsePrefixedId(const QString &text, const char *expectedKind)
{
    QString number = text.trimmed();
    const int colon = number.indexOf(QLatin1Char(':'));
    if (colon >= 0) {
        if (expectedKind != nullptr && number.left(colon) != QLatin1String(expectedKind)) {
            return -1;
        }
        number = number.mid(colon + 1);
    }
    bool ok = false;
    const int value = number.toInt(&ok);
    return ok ? value : -1;
}

QJsonObject fpsJson()
{
    // Rational fps from the current profile; frames are the truth, this is
    // only for converting when a client really needs seconds.
    const std::unique_ptr<ProfileModel> &profile = pCore->getCurrentProfile();
    QJsonObject fps;
    if (profile) {
        fps.insert(QStringLiteral("num"), profile->frame_rate_num());
        fps.insert(QStringLiteral("den"), profile->frame_rate_den());
    }
    return fps;
}

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QUuid uuid;
    QString error;
};

/** Resolve sequence_id arg (optional) to a timeline model, read-only.
 *  getTimeline(uuid, allowEmpty=true) never loads or mutates; it returns
 *  nullptr for unknown uuids instead of asserting. */
ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore->currentDoc();
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (pass a .kdenlive file to `kdenlive --mcp <project>` or open one in the GUI), then retry.");
        return out;
    }
    const QString sequenceId = args.value(QStringLiteral("sequence_id")).toString().trimmed();
    if (!sequenceId.isEmpty()) {
        QString uuidText = sequenceId;
        if (uuidText.startsWith(QLatin1String("sequence:"))) {
            uuidText = uuidText.mid(9);
        }
        out.uuid = QUuid(uuidText);
        if (out.uuid.isNull()) {
            out.error = QStringLiteral("sequence_id '%1' is not a valid sequence id. Use the form sequence:<uuid> as returned by the sequences tool.").arg(sequenceId);
            return out;
        }
    } else {
        out.uuid = out.doc->activeUuid;
        if (out.uuid.isNull()) {
            const QList<QUuid> all = out.doc->getTimelinesUuids();
            if (!all.isEmpty()) {
                out.uuid = all.first();
            }
        }
    }
    if (out.uuid.isNull()) {
        out.error = QStringLiteral("The open project has no sequence/timeline yet. Create or open a sequence, then retry.");
        return out;
    }
    out.model = out.doc->getTimeline(out.uuid, true);
    if (!out.model) {
        QStringList available;
        for (const QUuid &uuid : out.doc->getTimelinesUuids()) {
            available.append(QLatin1String("sequence:") + uuid.toString(QUuid::WithoutBraces));
        }
        out.error = QStringLiteral("Sequence %1 is not loaded in the open project. Available: %2. Pass one of those as sequence_id, or omit sequence_id for the active sequence.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces), available.isEmpty() ? QStringLiteral("(none)") : available.join(QStringLiteral(", ")));
    }
    return out;
}

struct Page {
    int limit = 200;
    int offset = 0;
    QString error;
};

Page parsePage(const QJsonObject &args, int defaultLimit = 200)
{
    Page page;
    page.limit = defaultLimit;
    if (args.contains(QStringLiteral("limit"))) {
        page.limit = args.value(QStringLiteral("limit")).toInt(defaultLimit);
        if (page.limit < 1) {
            page.limit = 1;
        }
        if (page.limit > 1000) {
            page.limit = 1000;
        }
    }
    const QString cursor = args.value(QStringLiteral("cursor")).toString().trimmed();
    if (!cursor.isEmpty()) {
        bool ok = false;
        page.offset = cursor.toInt(&ok);
        if (!ok || page.offset < 0) {
            page.error = QStringLiteral("cursor '%1' is invalid. Pass the next_cursor value from the previous response verbatim, or omit cursor for the first page.").arg(cursor);
        }
    }
    return page;
}

/** Slice [offset, offset+limit) out of a flat item list and stamp paging
 *  fields onto the result object. */
QJsonArray pageSlice(const std::vector<QJsonObject> &items, const Page &page, QJsonObject &result)
{
    QJsonArray slice;
    const int total = int(items.size());
    const int begin = std::min(page.offset, total);
    const int end = std::min(begin + page.limit, total);
    for (int i = begin; i < end; ++i) {
        slice.append(items[size_t(i)]);
    }
    result.insert(QStringLiteral("total_items"), total);
    result.insert(QStringLiteral("returned_items"), end - begin);
    if (end < total) {
        result.insert(QStringLiteral("next_cursor"), QString::number(end));
    } else {
        result.insert(QStringLiteral("next_cursor"), QJsonValue::Null);
    }
    return slice;
}

QString clipTypeName(ClipType::ProducerType type)
{
    switch (type) {
    case ClipType::Audio:
        return QStringLiteral("audio");
    case ClipType::Video:
        return QStringLiteral("video");
    case ClipType::AV:
        return QStringLiteral("av");
    case ClipType::Color:
        return QStringLiteral("color");
    case ClipType::Image:
        return QStringLiteral("image");
    case ClipType::Text:
        return QStringLiteral("text");
    case ClipType::SlideShow:
        return QStringLiteral("slideshow");
    case ClipType::Virtual:
        return QStringLiteral("virtual");
    case ClipType::Playlist:
        return QStringLiteral("playlist");
    case ClipType::WebVfx:
        return QStringLiteral("webvfx");
    case ClipType::TextTemplate:
        return QStringLiteral("text_template");
    case ClipType::QText:
        return QStringLiteral("qtext");
    case ClipType::Composition:
        return QStringLiteral("composition");
    case ClipType::Track:
        return QStringLiteral("track");
    case ClipType::Qml:
        return QStringLiteral("qml");
    case ClipType::Animation:
        return QStringLiteral("animation");
    case ClipType::Timeline:
        return QStringLiteral("timeline");
    case ClipType::Unknown:
    default:
        return QStringLiteral("unknown");
    }
}

/** Effect summary from the model's roles: names joined with '/' plus the
 *  stack-level enabled flag. Per-effect enabled state is not exposed
 *  read-only without reaching into the effect stack internals, so each
 *  entry carries the stack flag and the object says so. */
QJsonObject effectsJson(const TimelineItemModel &model, const QModelIndex &index)
{
    QJsonObject out;
    QJsonArray effects;
    const bool stackEnabled = model.data(index, TimelineModel::EffectsEnabledRole).toBool();
    const QString names = model.data(index, TimelineModel::EffectNamesRole).toString();
    if (!names.isEmpty()) {
        for (const QString &name : names.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
            QJsonObject effect;
            effect.insert(QStringLiteral("name"), name);
            effect.insert(QStringLiteral("enabled"), stackEnabled);
            effects.append(effect);
        }
    }
    out.insert(QStringLiteral("effects"), effects);
    out.insert(QStringLiteral("effects_enabled"), stackEnabled);
    out.insert(QStringLiteral("effects_enabled_scope"), QStringLiteral("stack"));
    return out;
}

struct TrackRef {
    int id = -1;
    int index = -1; // row in the model = display order
    QModelIndex modelIndex;
};

std::vector<TrackRef> allTracks(const TimelineItemModel &model)
{
    std::vector<TrackRef> tracks;
    const int rows = model.rowCount();
    tracks.reserve(size_t(std::max(rows, 0)));
    for (int row = 0; row < rows; ++row) {
        TrackRef track;
        track.index = row;
        track.modelIndex = model.index(row, 0);
        track.id = model.data(track.modelIndex, TimelineModel::ItemIdRole).toInt();
        tracks.push_back(track);
    }
    return tracks;
}

QString trackKind(const TimelineItemModel &model, int trackId)
{
    if (model.isSubtitleTrack(trackId)) {
        return QStringLiteral("subtitle");
    }
    return model.isAudioTrack(trackId) ? QStringLiteral("audio") : QStringLiteral("video");
}

QJsonObject clipJson(const TimelineItemModel &model, int clipId, const TrackRef &track, bool includeEffects)
{
    QJsonObject clip;
    clip.insert(QStringLiteral("id"), displayId("clip", clipId));
    clip.insert(QStringLiteral("kind"), QStringLiteral("clip"));
    clip.insert(QStringLiteral("name"), model.getClipName(clipId));
    clip.insert(QStringLiteral("type"), clipTypeName(model.getClipState(clipId).second));
    const QString binId = model.getClipBinId(clipId);
    clip.insert(QStringLiteral("bin_id"), binId.isEmpty() ? QJsonValue::Null : QJsonValue(QString(QLatin1String("bin:") + binId)));
    clip.insert(QStringLiteral("track_id"), displayId("track", track.id));
    clip.insert(QStringLiteral("track_index"), track.index);
    clip.insert(QStringLiteral("track_kind"), trackKind(model, track.id));
    const int start = model.getClipPosition(clipId);
    const std::pair<int, int> inOut = model.getClipInOut(clipId);
    clip.insert(QStringLiteral("start_frame"), start);
    clip.insert(QStringLiteral("end_frame"), model.getClipEnd(clipId));
    clip.insert(QStringLiteral("duration_frames"), model.getClipPlaytime(clipId));
    clip.insert(QStringLiteral("in_frame"), inOut.first);
    clip.insert(QStringLiteral("out_frame"), inOut.second);
    clip.insert(QStringLiteral("speed"), model.getClipSpeed(clipId));
    clip.insert(QStringLiteral("grouped"), model.isInGroup(clipId));
    if (includeEffects) {
        const QJsonObject effects = effectsJson(model, model.makeClipIndexFromID(clipId));
        for (auto it = effects.constBegin(); it != effects.constEnd(); ++it) {
            clip.insert(it.key(), it.value());
        }
    }
    return clip;
}

QJsonObject compositionJson(const TimelineItemModel &model, int compoId, const TrackRef &track)
{
    QJsonObject compo;
    compo.insert(QStringLiteral("id"), displayId("composition", compoId));
    compo.insert(QStringLiteral("kind"), QStringLiteral("composition"));
    compo.insert(QStringLiteral("name"), model.data(model.makeCompositionIndexFromID(compoId), TimelineModel::NameRole).toString());
    compo.insert(QStringLiteral("track_id"), displayId("track", track.id));
    compo.insert(QStringLiteral("track_index"), track.index);
    compo.insert(QStringLiteral("track_kind"), trackKind(model, track.id));
    compo.insert(QStringLiteral("start_frame"), model.getCompositionPosition(compoId));
    compo.insert(QStringLiteral("end_frame"), model.getCompositionEnd(compoId));
    compo.insert(QStringLiteral("duration_frames"), model.getCompositionPlaytime(compoId));
    compo.insert(QStringLiteral("grouped"), model.isInGroup(compoId));
    return compo;
}

struct ItemRef {
    int id = -1;
    bool isComposition = false;
    TrackRef track;
};

/** Every clip/composition in the timeline, in track order then start
 *  frame, via the QAbstractItemModel interface (the model has no public
 *  id enumeration). */
std::vector<ItemRef> allItems(const TimelineItemModel &model)
{
    std::vector<ItemRef> items;
    for (const TrackRef &track : allTracks(model)) {
        std::vector<ItemRef> trackItems;
        const int rows = model.rowCount(track.modelIndex);
        for (int row = 0; row < rows; ++row) {
            const QModelIndex index = model.index(row, 0, track.modelIndex);
            const int id = model.data(index, TimelineModel::ItemIdRole).toInt();
            if (model.isClip(id)) {
                trackItems.push_back({id, false, track});
            } else if (model.isComposition(id)) {
                trackItems.push_back({id, true, track});
            }
        }
        std::sort(trackItems.begin(), trackItems.end(), [&model](const ItemRef &a, const ItemRef &b) {
            return model.getItemPosition(a.id) < model.getItemPosition(b.id);
        });
        items.insert(items.end(), trackItems.begin(), trackItems.end());
    }
    return items;
}

QJsonObject itemJson(const TimelineItemModel &model, const ItemRef &item, bool includeEffects)
{
    return item.isComposition ? compositionJson(model, item.id, item.track) : clipJson(model, item.id, item.track, includeEffects);
}

QJsonObject sequenceHeader(const ResolvedTimeline &resolved)
{
    QJsonObject header;
    header.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + resolved.uuid.toString(QUuid::WithoutBraces)));
    header.insert(QStringLiteral("sequence_name"), resolved.model->property("visibleSequenceName").toString());
    header.insert(QStringLiteral("duration_frames"), resolved.model->duration());
    header.insert(QStringLiteral("fps"), fpsJson());
    header.insert(QStringLiteral("id_note"), QStringLiteral("clip:/track:/composition: ids are persistent UUIDs when the entity has one (kdenlive:mcp_id, minted lazily by write tools and saved with the project); the numeric form is a session id valid only for this running instance. Both forms are accepted as input."));
    return header;
}

// ------------------------------------------------------------------ schemas

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject intProp(const QString &description, int minimum, int maximum)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("integer"));
    prop.insert(QStringLiteral("description"), description);
    prop.insert(QStringLiteral("minimum"), minimum);
    prop.insert(QStringLiteral("maximum"), maximum);
    return prop;
}

QJsonObject boolProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject enumProp(const QString &description, const QStringList &values)
{
    QJsonObject prop = stringProp(description);
    QJsonArray array;
    for (const QString &value : values) {
        array.append(value);
    }
    prop.insert(QStringLiteral("enum"), array);
    return prop;
}

QJsonObject inputSchema(const QJsonObject &properties)
{
    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("additionalProperties"), false);
    return schema;
}

QJsonObject outputSchema()
{
    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("additionalProperties"), true);
    return schema;
}

QJsonObject readOnlyAnnotations()
{
    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), true);
    annotations.insert(QStringLiteral("destructiveHint"), false);
    annotations.insert(QStringLiteral("idempotentHint"), true);
    annotations.insert(QStringLiteral("openWorldHint"), false);
    return annotations;
}

QJsonObject sequenceIdProp()
{
    return stringProp(QStringLiteral("Sequence to read, as sequence:<uuid> (see the sequences tool). Omit for the active sequence."));
}

QJsonObject limitProp()
{
    return intProp(QStringLiteral("Maximum items to return in this page (default 200, max 1000)."), 1, 1000);
}

QJsonObject cursorProp()
{
    return stringProp(QStringLiteral("Opaque pagination cursor: pass next_cursor from the previous response verbatim. Omit for the first page."));
}

// ------------------------------------------------------------------ handlers

ToolResult timelineGet(const QJsonObject &args)
{
    const Page page = parsePage(args);
    if (!page.error.isEmpty()) {
        return ToolResult::error(page.error);
    }
    const ResolvedTimeline resolved = resolveTimeline(args);
    if (!resolved.error.isEmpty()) {
        return ToolResult::error(resolved.error);
    }
    const TimelineItemModel &model = *resolved.model;
    const bool includeEffects = args.value(QStringLiteral("include_effects")).toBool(true);

    int onlyTrackId = -1;
    const QString trackArg = args.value(QStringLiteral("track_id")).toString().trimmed();
    if (!trackArg.isEmpty()) {
        onlyTrackId = parsePrefixedId(trackArg, "track");
        if (onlyTrackId < 0) {
            if (const auto resolvedId = resolveId(trackArg); resolvedId && resolvedId->kind == QLatin1String("track")) {
                onlyTrackId = resolvedId->sessionId;
            }
        }
        if (onlyTrackId < 0 || !model.isTrack(onlyTrackId)) {
            return ToolResult::error(QStringLiteral("track_id '%1' does not exist in this sequence. Call timeline_get without track_id to list tracks and their ids.").arg(trackArg));
        }
    }

    // Flatten items across tracks for stable pagination; tracks themselves
    // are few and always listed in full.
    std::vector<ItemRef> items = allItems(model);
    if (onlyTrackId >= 0) {
        items.erase(std::remove_if(items.begin(), items.end(), [onlyTrackId](const ItemRef &item) { return item.track.id != onlyTrackId; }), items.end());
    }
    std::vector<QJsonObject> itemObjects;
    itemObjects.reserve(items.size());
    for (const ItemRef &item : items) {
        itemObjects.push_back(itemJson(model, item, includeEffects));
    }

    QJsonObject result = sequenceHeader(resolved);
    const QJsonArray pageItems = pageSlice(itemObjects, page, result);

    // Re-group the page's items under their tracks.
    QJsonArray tracks;
    for (const TrackRef &track : allTracks(model)) {
        if (onlyTrackId >= 0 && track.id != onlyTrackId) {
            continue;
        }
        QJsonObject trackObject;
        trackObject.insert(QStringLiteral("id"), displayId("track", track.id));
        trackObject.insert(QStringLiteral("kind"), trackKind(model, track.id));
        trackObject.insert(QStringLiteral("index"), track.index);
        trackObject.insert(QStringLiteral("name"), model.getTrackFullName(track.id));
        trackObject.insert(QStringLiteral("locked"), model.data(track.modelIndex, TimelineModel::IsLockedRole).toBool());
        trackObject.insert(QStringLiteral("disabled"), model.data(track.modelIndex, TimelineModel::IsDisabledRole).toBool());
        trackObject.insert(QStringLiteral("duration_frames"), model.data(track.modelIndex, TimelineModel::DurationRole).toInt());
        trackObject.insert(QStringLiteral("clip_count"), model.getTrackClipsCount(track.id));
        trackObject.insert(QStringLiteral("composition_count"), model.getTrackCompositionsCount(track.id));
        if (includeEffects) {
            const QJsonObject effects = effectsJson(model, track.modelIndex);
            for (auto it = effects.constBegin(); it != effects.constEnd(); ++it) {
                trackObject.insert(it.key(), it.value());
            }
        }
        QJsonArray clips;
        QJsonArray compositions;
        for (const QJsonValue &value : pageItems) {
            const QJsonObject item = value.toObject();
            if (item.value(QStringLiteral("track_id")).toString() != displayId("track", track.id)) {
                continue;
            }
            if (item.value(QStringLiteral("kind")).toString() == QLatin1String("composition")) {
                compositions.append(item);
            } else {
                clips.append(item);
            }
        }
        trackObject.insert(QStringLiteral("clips"), clips);
        trackObject.insert(QStringLiteral("compositions"), compositions);
        tracks.append(trackObject);
    }
    result.insert(QStringLiteral("tracks"), tracks);
    result.insert(QStringLiteral("track_count"), model.getTracksCount());
    result.insert(QStringLiteral("clip_count"), model.getClipsCount());
    result.insert(QStringLiteral("composition_count"), model.getCompositionsCount());
    return ToolResult::ok(result);
}

ToolResult clipGet(const QJsonObject &args)
{
    const Page page = parsePage(args, 50);
    if (!page.error.isEmpty()) {
        return ToolResult::error(page.error);
    }
    const ResolvedTimeline resolved = resolveTimeline(args);
    if (!resolved.error.isEmpty()) {
        return ToolResult::error(resolved.error);
    }
    const TimelineItemModel &model = *resolved.model;
    const QString idArg = args.value(QStringLiteral("id")).toString().trimmed();
    const QString nameArg = args.value(QStringLiteral("name")).toString().trimmed();
    if (idArg.isEmpty() == nameArg.isEmpty()) {
        return ToolResult::error(QStringLiteral("Pass exactly one of id (e.g. clip:<uuid>, clip:123 or composition:7, from timeline_get/timeline_find) or name (substring search)."));
    }

    QJsonObject result = sequenceHeader(resolved);
    if (!idArg.isEmpty()) {
        const bool wantComposition = idArg.startsWith(QLatin1String("composition:"));
        int sessionId = parsePrefixedId(idArg, wantComposition ? "composition" : "clip");
        if (sessionId < 0) {
            if (const auto resolvedId = resolveId(idArg);
                resolvedId && resolvedId->kind == (wantComposition ? QLatin1String("composition") : QLatin1String("clip"))) {
                sessionId = resolvedId->sessionId;
            }
        }
        if (sessionId < 0) {
            return ToolResult::error(QStringLiteral("id '%1' is malformed or stale. Use clip:<uuid>/clip:<sessionId> or composition:<uuid>/composition:<sessionId> exactly as returned by timeline_get/timeline_find.").arg(idArg));
        }
        for (const ItemRef &item : allItems(model)) {
            if (item.id == sessionId && item.isComposition == wantComposition) {
                result.insert(QStringLiteral("item"), itemJson(model, item, true));
                return ToolResult::ok(result);
            }
        }
        return ToolResult::error(QStringLiteral("%1 was not found in this sequence. Use timeline_find to locate the item by name, then retry with its current id.").arg(idArg));
    }

    std::vector<QJsonObject> matches;
    for (const ItemRef &item : allItems(model)) {
        const QJsonObject object = itemJson(model, item, true);
        if (object.value(QStringLiteral("name")).toString().contains(nameArg, Qt::CaseInsensitive)) {
            matches.push_back(object);
        }
    }
    result.insert(QStringLiteral("query"), nameArg);
    result.insert(QStringLiteral("matches"), pageSlice(matches, page, result));
    if (matches.empty()) {
        result.insert(QStringLiteral("hint"), QStringLiteral("No clip or composition name contains that text in this sequence. Try a shorter substring, timeline_find with a frame range, or another sequence_id."));
    }
    return ToolResult::ok(result);
}

ToolResult timelineFind(const QJsonObject &args)
{
    const Page page = parsePage(args);
    if (!page.error.isEmpty()) {
        return ToolResult::error(page.error);
    }
    const ResolvedTimeline resolved = resolveTimeline(args);
    if (!resolved.error.isEmpty()) {
        return ToolResult::error(resolved.error);
    }
    const TimelineItemModel &model = *resolved.model;
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    const QString kind = args.value(QStringLiteral("kind")).toString(QStringLiteral("any"));
    const QString trackKindFilter = args.value(QStringLiteral("track_kind")).toString(QStringLiteral("any"));
    const bool hasFrom = args.contains(QStringLiteral("frame_from"));
    const bool hasTo = args.contains(QStringLiteral("frame_to"));
    const int frameFrom = args.value(QStringLiteral("frame_from")).toInt(0);
    const int frameTo = args.value(QStringLiteral("frame_to")).toInt(0);
    if (hasFrom && hasTo && frameTo <= frameFrom) {
        return ToolResult::error(QStringLiteral("frame_to (%1) must be greater than frame_from (%2); the range is [frame_from, frame_to) in timeline frames.").arg(frameTo).arg(frameFrom));
    }

    std::vector<QJsonObject> matches;
    for (const ItemRef &item : allItems(model)) {
        const QString itemKind = item.isComposition ? QStringLiteral("composition") : QStringLiteral("clip");
        if (kind != QLatin1String("any") && kind != itemKind) {
            continue;
        }
        if (trackKindFilter != QLatin1String("any") && trackKindFilter != trackKind(model, item.track.id)) {
            continue;
        }
        const int start = model.getItemPosition(item.id);
        const int end = model.getItemEnd(item.id);
        if (hasFrom && end <= frameFrom) {
            continue;
        }
        if (hasTo && start >= frameTo) {
            continue;
        }
        QJsonObject object = itemJson(model, item, false);
        if (!query.isEmpty() && !object.value(QStringLiteral("name")).toString().contains(query, Qt::CaseInsensitive)) {
            continue;
        }
        matches.push_back(object);
    }

    QJsonObject result = sequenceHeader(resolved);
    QJsonObject filters;
    filters.insert(QStringLiteral("query"), query);
    filters.insert(QStringLiteral("kind"), kind);
    filters.insert(QStringLiteral("track_kind"), trackKindFilter);
    filters.insert(QStringLiteral("frame_from"), hasFrom ? QJsonValue(frameFrom) : QJsonValue::Null);
    filters.insert(QStringLiteral("frame_to"), hasTo ? QJsonValue(frameTo) : QJsonValue::Null);
    result.insert(QStringLiteral("filters"), filters);
    result.insert(QStringLiteral("matches"), pageSlice(matches, page, result));
    return ToolResult::ok(result);
}

} // namespace

void registerTimelineReadTools(ToolRegistry &registry)
{
    {
        ToolDef def;
        def.name = QStringLiteral("timeline_get");
        def.title = QStringLiteral("Get timeline");
        def.description = QStringLiteral("Read a sequence's timeline: every track (kind, name, locked/disabled, effects) with its clips and compositions (session id, name, type, bin id, start/end/duration/in/out in integer frames, speed, effect names). Paginated over the flattened item list via limit/cursor; tracks are always listed in full. Read-only.");
        QJsonObject properties;
        properties.insert(QStringLiteral("sequence_id"), sequenceIdProp());
        properties.insert(QStringLiteral("track_id"), stringProp(QStringLiteral("Only return this track, as track:<sessionId> from a previous timeline_get. Omit for all tracks.")));
        properties.insert(QStringLiteral("include_effects"), boolProp(QStringLiteral("Include effect name summaries for tracks and clips (default true).")));
        properties.insert(QStringLiteral("limit"), limitProp());
        properties.insert(QStringLiteral("cursor"), cursorProp());
        def.inputSchema = inputSchema(properties);
        def.outputSchema = outputSchema();
        def.annotations = readOnlyAnnotations();
        def.handler = [](const QJsonObject &args) { return timelineGet(args); };
        registry.addTool(std::move(def));
    }
    {
        ToolDef def;
        def.name = QStringLiteral("clip_get");
        def.title = QStringLiteral("Get clip");
        def.description = QStringLiteral("Read one timeline item by id (clip:<sessionId> or composition:<sessionId> from timeline_get/timeline_find), or search items by name substring (returns paginated matches). Frames are integers; effects are name summaries. Read-only.");
        QJsonObject properties;
        properties.insert(QStringLiteral("sequence_id"), sequenceIdProp());
        properties.insert(QStringLiteral("id"), stringProp(QStringLiteral("Item id: clip:<sessionId> or composition:<sessionId>. Exactly one of id/name.")));
        properties.insert(QStringLiteral("name"), stringProp(QStringLiteral("Case-insensitive name substring to search. Exactly one of id/name.")));
        properties.insert(QStringLiteral("limit"), limitProp());
        properties.insert(QStringLiteral("cursor"), cursorProp());
        def.inputSchema = inputSchema(properties);
        def.outputSchema = outputSchema();
        def.annotations = readOnlyAnnotations();
        def.handler = [](const QJsonObject &args) { return clipGet(args); };
        registry.addTool(std::move(def));
    }
    {
        ToolDef def;
        def.name = QStringLiteral("timeline_find");
        def.title = QStringLiteral("Find in timeline");
        def.description = QStringLiteral("Search clips/compositions in a sequence by name substring, kind, track kind and/or overlapping frame range [frame_from, frame_to). Returns paginated matches sorted by track then start frame, without effect summaries (use clip_get for detail). Read-only.");
        QJsonObject properties;
        properties.insert(QStringLiteral("sequence_id"), sequenceIdProp());
        properties.insert(QStringLiteral("query"), stringProp(QStringLiteral("Case-insensitive name substring. Omit to match any name.")));
        properties.insert(QStringLiteral("kind"), enumProp(QStringLiteral("Item kind filter (default any)."), {QStringLiteral("any"), QStringLiteral("clip"), QStringLiteral("composition")}));
        properties.insert(QStringLiteral("track_kind"), enumProp(QStringLiteral("Track kind filter (default any)."), {QStringLiteral("any"), QStringLiteral("video"), QStringLiteral("audio"), QStringLiteral("subtitle")}));
        properties.insert(QStringLiteral("frame_from"), intProp(QStringLiteral("Only items ending after this timeline frame (range start, inclusive)."), 0, 2000000000));
        properties.insert(QStringLiteral("frame_to"), intProp(QStringLiteral("Only items starting before this timeline frame (range end, exclusive)."), 0, 2000000000));
        properties.insert(QStringLiteral("limit"), limitProp());
        properties.insert(QStringLiteral("cursor"), cursorProp());
        def.inputSchema = inputSchema(properties);
        def.outputSchema = outputSchema();
        def.annotations = readOnlyAnnotations();
        def.handler = [](const QJsonObject &args) { return timelineFind(args); };
        registry.addTool(std::move(def));
    }
}

} // namespace Mcp
