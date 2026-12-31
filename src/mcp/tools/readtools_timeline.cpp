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
QString displayId(const std::shared_ptr<TimelineItemModel> &model, const char *kind, int sessionId)
{
    // Model-hint overload: the no-model form rebuilds the loaded
    // timelines list per call, i.e. once per serialized clip.
    const QString uuid = existingPersistentId(model, QLatin1String(kind), sessionId);
    return uuid.isEmpty() ? prefixedId(kind, sessionId) : QString(QLatin1String(kind) + QLatin1Char(':') + uuid);
}

/** Parse "clip:123" (kind must match expectedKind when given) or a bare
 *  integer. Returns -1 when unparsable. */
int parsePrefixedId(const QString &text, const char *expectedKind)
{
    QStringView number = QStringView(text).trimmed();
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
            out.error = QStringLiteral("sequence_id '%1' is not a valid sequence id. Use the form sequence:<uuid> as returned by the sequences tool.").arg(sequenceId.left(128));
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
        const QList<QUuid> allUuids = out.doc->getTimelinesUuids();
        for (const QUuid &uuid : allUuids) {
            if (available.size() >= 20) {
                break; // giant project: do not inline every uuid into an error
            }
            available.append(QLatin1String("sequence:") + uuid.toString(QUuid::WithoutBraces));
        }
        QString availableText = available.isEmpty() ? QStringLiteral("(none)") : available.join(QStringLiteral(", "));
        if (allUuids.size() > available.size()) {
            availableText += QStringLiteral(", and %1 more (use the sequences tool)").arg(allUuids.size() - available.size());
        }
        out.error = QStringLiteral("Sequence %1 is not loaded in the open project. Available: %2. Pass one of those as sequence_id, or omit sequence_id for the active sequence.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces), availableText);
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
        bool digitsOnly = cursor.size() <= 10;
        for (const QChar c : cursor) {
            digitsOnly = digitsOnly && c.isDigit();
        }
        bool ok = false;
        page.offset = digitsOnly ? cursor.toInt(&ok) : -1;
        if (!ok || page.offset < 0) {
            page.error = QStringLiteral("cursor '%1' is invalid. Pass the next_cursor value from the previous response verbatim, or omit cursor for the first page.")
                             .arg(cursor.left(64));
        }
    }
    return page;
}

/** Window [begin, end) of a flat list of `total` items; stamps paging
 *  fields onto the result object. Callers serialize only this window:
 *  building a QJsonObject per item for the whole timeline and discarding
 *  everything outside the page was the dominant cost of the read tools. */
struct Window {
    int begin = 0;
    int end = 0;
};

Window pageWindow(int total, const Page &page, QJsonObject &result)
{
    const int begin = std::min(page.offset, total);
    const int end = std::min(begin + page.limit, total);
    result.insert(QStringLiteral("total_items"), total);
    result.insert(QStringLiteral("returned_items"), end - begin);
    if (end < total) {
        result.insert(QStringLiteral("next_cursor"), QString::number(end));
    } else {
        result.insert(QStringLiteral("next_cursor"), QJsonValue::Null);
    }
    return {begin, end};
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
/** Insert effect summary fields directly into `target` (no intermediate
 *  object copied key-by-key by the caller, no QStringList from split()). */
void insertEffects(QJsonObject &target, const TimelineItemModel &model, const QModelIndex &index)
{
    QJsonArray effects;
    const bool stackEnabled = model.data(index, TimelineModel::EffectsEnabledRole).toBool();
    const QString names = model.data(index, TimelineModel::EffectNamesRole).toString();
    QStringView rest(names);
    while (!rest.isEmpty()) {
        const int slash = rest.indexOf(QLatin1Char('/'));
        const QStringView name = slash < 0 ? rest : rest.left(slash);
        if (!name.isEmpty()) {
            QJsonObject effect;
            effect.insert(QStringLiteral("name"), QString(name));
            effect.insert(QStringLiteral("enabled"), stackEnabled);
            effects.append(effect);
        }
        if (slash < 0) {
            break;
        }
        rest = rest.mid(slash + 1);
    }
    target.insert(QStringLiteral("effects"), effects);
    target.insert(QStringLiteral("effects_enabled"), stackEnabled);
    target.insert(QStringLiteral("effects_enabled_scope"), QStringLiteral("stack"));
}

struct TrackRef {
    int id = -1;
    int index = -1; // row in the model = display order
    QModelIndex modelIndex;
    // Cached once per track instead of recomputed per clip: displayId()
    // resolves the persistent MLT id and trackKind() queries the model.
    QString displayIdCache;
    QString kindCache;
};

QString trackKind(const TimelineItemModel &model, int trackId)
{
    if (model.isSubtitleTrack(trackId)) {
        return QStringLiteral("subtitle");
    }
    return model.isAudioTrack(trackId) ? QStringLiteral("audio") : QStringLiteral("video");
}

std::vector<TrackRef> allTracks(const std::shared_ptr<TimelineItemModel> &modelPtr)
{
    const TimelineItemModel &model = *modelPtr;
    std::vector<TrackRef> tracks;
    const int rows = model.rowCount();
    tracks.reserve(size_t(std::max(rows, 0)));
    for (int row = 0; row < rows; ++row) {
        TrackRef track;
        track.index = row;
        track.modelIndex = model.index(row, 0);
        track.id = model.data(track.modelIndex, TimelineModel::ItemIdRole).toInt();
        track.displayIdCache = displayId(modelPtr, "track", track.id);
        track.kindCache = trackKind(model, track.id);
        tracks.push_back(std::move(track));
    }
    return tracks;
}

QJsonObject clipJson(const std::shared_ptr<TimelineItemModel> &modelPtr, int clipId, const TrackRef &track, bool includeEffects)
{
    const TimelineItemModel &model = *modelPtr;
    QJsonObject clip;
    clip.insert(QStringLiteral("id"), displayId(modelPtr, "clip", clipId));
    clip.insert(QStringLiteral("kind"), QStringLiteral("clip"));
    clip.insert(QStringLiteral("name"), model.getClipName(clipId));
    clip.insert(QStringLiteral("type"), clipTypeName(model.getClipState(clipId).second));
    const QString binId = model.getClipBinId(clipId);
    clip.insert(QStringLiteral("bin_id"), binId.isEmpty() ? QJsonValue::Null : QJsonValue(QString(QLatin1String("bin:") + binId)));
    clip.insert(QStringLiteral("track_id"), track.displayIdCache);
    clip.insert(QStringLiteral("track_index"), track.index);
    clip.insert(QStringLiteral("track_kind"), track.kindCache);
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
        insertEffects(clip, model, model.makeClipIndexFromID(clipId));
    }
    return clip;
}

QJsonObject compositionJson(const std::shared_ptr<TimelineItemModel> &modelPtr, int compoId, const TrackRef &track)
{
    const TimelineItemModel &model = *modelPtr;
    QJsonObject compo;
    compo.insert(QStringLiteral("id"), displayId(modelPtr, "composition", compoId));
    compo.insert(QStringLiteral("kind"), QStringLiteral("composition"));
    compo.insert(QStringLiteral("name"), model.data(model.makeCompositionIndexFromID(compoId), TimelineModel::NameRole).toString());
    compo.insert(QStringLiteral("track_id"), track.displayIdCache);
    compo.insert(QStringLiteral("track_index"), track.index);
    compo.insert(QStringLiteral("track_kind"), track.kindCache);
    compo.insert(QStringLiteral("start_frame"), model.getCompositionPosition(compoId));
    compo.insert(QStringLiteral("end_frame"), model.getCompositionEnd(compoId));
    compo.insert(QStringLiteral("duration_frames"), model.getCompositionPlaytime(compoId));
    compo.insert(QStringLiteral("grouped"), model.isInGroup(compoId));
    return compo;
}

struct ItemRef {
    int id = -1;
    bool isComposition = false;
    // Index into the caller's tracks vector, NOT a TrackRef copy: the
    // old by-value TrackRef duplicated two QStrings + a QModelIndex
    // (atomic refcount traffic) for every one of N items, and again on
    // every sort move / matches push_back.
    int trackIndex = -1;
    int position = 0; // cached at collection: sort compares ints, not model lookups
};

/** Every clip/composition in the timeline, in track order then start
 *  frame, via the QAbstractItemModel interface (the model has no public
 *  id enumeration). */
std::vector<ItemRef> allItems(const TimelineItemModel &model, const std::vector<TrackRef> &tracks, int onlyTrackId = -1)
{
    std::vector<ItemRef> items;
    // getClips/CompositionsCount are O(1) hash sizes: one allocation
    // for the whole timeline instead of growth reallocations + a
    // temporary vector per track.
    items.reserve(size_t(std::max(model.getClipsCount() + model.getCompositionsCount(), 0)));
    for (size_t trackIndex = 0; trackIndex < tracks.size(); ++trackIndex) {
        const TrackRef &track = tracks[trackIndex];
        if (onlyTrackId >= 0 && track.id != onlyTrackId) {
            continue; // track_id filter: never collect the other tracks
        }
        const size_t trackBegin = items.size();
        const int rows = model.rowCount(track.modelIndex);
        for (int row = 0; row < rows; ++row) {
            const QModelIndex index = model.index(row, 0, track.modelIndex);
            const int id = model.data(index, TimelineModel::ItemIdRole).toInt();
            if (model.isClip(id)) {
                items.push_back({id, false, int(trackIndex), model.getItemPosition(id)});
            } else if (model.isComposition(id)) {
                items.push_back({id, true, int(trackIndex), model.getItemPosition(id)});
            }
        }
        std::sort(items.begin() + std::ptrdiff_t(trackBegin), items.end(),
                  [](const ItemRef &a, const ItemRef &b) { return a.position < b.position; });
    }
    return items;
}

QJsonObject itemJson(const std::shared_ptr<TimelineItemModel> &model, const std::vector<TrackRef> &tracks, const ItemRef &item,
                     bool includeEffects)
{
    const TrackRef &track = tracks[size_t(item.trackIndex)];
    return item.isComposition ? compositionJson(model, item.id, track) : clipJson(model, item.id, track, includeEffects);
}

/** Name only, without building the full item JSON: the cheap pre-filter
 *  for name searches. */
QString itemName(const TimelineItemModel &model, const ItemRef &item)
{
    return item.isComposition ? model.data(model.makeCompositionIndexFromID(item.id), TimelineModel::NameRole).toString()
                              : model.getClipName(item.id);
}

/** Serialize only the page window of `items` into a JSON array. */
QJsonArray serializeWindow(const std::shared_ptr<TimelineItemModel> &model, const std::vector<TrackRef> &tracks,
                           const std::vector<ItemRef> &items, const Page &page, QJsonObject &result, bool includeEffects)
{
    const Window window = pageWindow(int(items.size()), page, result);
    QJsonArray array;
    for (int i = window.begin; i < window.end; ++i) {
        array.append(itemJson(model, tracks, items[size_t(i)], includeEffects));
    }
    return array;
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

QJsonObject stringProp(const QString &description, int maxLength = 512)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    prop.insert(QStringLiteral("maxLength"), maxLength);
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
    return stringProp(QStringLiteral("Sequence to read, as sequence:<uuid> (see the sequences tool). Omit for the active sequence."), 256);
}

QJsonObject limitProp()
{
    return intProp(QStringLiteral("Maximum items to return in this page (default 200, max 1000)."), 1, 1000);
}

QJsonObject cursorProp()
{
    return stringProp(QStringLiteral("Opaque pagination cursor: pass next_cursor from the previous response verbatim. Omit for the first page."), 64);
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
            return ToolResult::error(QStringLiteral("track_id '%1' does not exist in this sequence. Call timeline_get without track_id to list tracks and their ids.").arg(trackArg.left(128)));
        }
    }

    // Flatten items across tracks for stable pagination; tracks themselves
    // are few and always listed in full.
    const std::vector<TrackRef> tracks = allTracks(resolved.model);
    const std::vector<ItemRef> items = allItems(model, tracks, onlyTrackId);

    QJsonObject result = sequenceHeader(resolved);
    // Slice the refs first; only the delivered page is ever serialized.
    const Window window = pageWindow(int(items.size()), page, result);

    // Re-group the page under its tracks in ONE pass over the window,
    // bucketing by track index: O(page + tracks). The previous loop
    // rescanned the whole window per track -- O(tracks * page) int
    // compares despite the comment claiming O(tracks + page).
    std::vector<QJsonArray> clipBuckets(tracks.size());
    std::vector<QJsonArray> compositionBuckets(tracks.size());
    for (int i = window.begin; i < window.end; ++i) {
        const ItemRef &item = items[size_t(i)];
        QJsonArray &bucket = item.isComposition ? compositionBuckets[size_t(item.trackIndex)] : clipBuckets[size_t(item.trackIndex)];
        bucket.append(itemJson(resolved.model, tracks, item, includeEffects));
    }
    QJsonArray trackArray;
    for (size_t trackIndex = 0; trackIndex < tracks.size(); ++trackIndex) {
        const TrackRef &track = tracks[trackIndex];
        if (onlyTrackId >= 0 && track.id != onlyTrackId) {
            continue;
        }
        QJsonObject trackObject;
        trackObject.insert(QStringLiteral("id"), track.displayIdCache);
        trackObject.insert(QStringLiteral("kind"), track.kindCache);
        trackObject.insert(QStringLiteral("index"), track.index);
        trackObject.insert(QStringLiteral("name"), model.getTrackFullName(track.id));
        trackObject.insert(QStringLiteral("locked"), model.data(track.modelIndex, TimelineModel::IsLockedRole).toBool());
        trackObject.insert(QStringLiteral("disabled"), model.data(track.modelIndex, TimelineModel::IsDisabledRole).toBool());
        trackObject.insert(QStringLiteral("duration_frames"), model.data(track.modelIndex, TimelineModel::DurationRole).toInt());
        trackObject.insert(QStringLiteral("clip_count"), model.getTrackClipsCount(track.id));
        trackObject.insert(QStringLiteral("composition_count"), model.getTrackCompositionsCount(track.id));
        if (includeEffects) {
            insertEffects(trackObject, model, track.modelIndex);
        }
        trackObject.insert(QStringLiteral("clips"), clipBuckets[trackIndex]);
        trackObject.insert(QStringLiteral("compositions"), compositionBuckets[trackIndex]);
        trackArray.append(trackObject);
    }
    result.insert(QStringLiteral("tracks"), trackArray);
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
            return ToolResult::error(QStringLiteral("id '%1' is malformed or stale. Use clip:<uuid>/clip:<sessionId> or composition:<uuid>/composition:<sessionId> exactly as returned by timeline_get/timeline_find.").arg(idArg.left(128)));
        }
        // Direct scan with early exit: locating one item needs neither
        // the full item vector nor per-track sorting.
        const std::vector<TrackRef> tracks = allTracks(resolved.model);
        for (size_t trackIndex = 0; trackIndex < tracks.size(); ++trackIndex) {
            const TrackRef &track = tracks[trackIndex];
            const int rows = model.rowCount(track.modelIndex);
            for (int row = 0; row < rows; ++row) {
                const QModelIndex index = model.index(row, 0, track.modelIndex);
                if (model.data(index, TimelineModel::ItemIdRole).toInt() != sessionId) {
                    continue;
                }
                const bool isComposition = model.isComposition(sessionId);
                if (!isComposition && !model.isClip(sessionId)) {
                    continue;
                }
                if (isComposition == wantComposition) {
                    result.insert(QStringLiteral("item"),
                                  itemJson(resolved.model, tracks, {sessionId, isComposition, int(trackIndex), model.getItemPosition(sessionId)}, true));
                    return ToolResult::ok(result);
                }
            }
        }
        return ToolResult::error(QStringLiteral("%1 was not found in this sequence. Use timeline_find to locate the item by name, then retry with its current id.").arg(idArg.left(128)));
    }

    // Filter on the cheap name first; serialize only the delivered page.
    const std::vector<TrackRef> tracks = allTracks(resolved.model);
    std::vector<ItemRef> matches;
    for (const ItemRef &item : allItems(model, tracks)) {
        if (itemName(model, item).contains(nameArg, Qt::CaseInsensitive)) {
            matches.push_back(item);
        }
    }
    result.insert(QStringLiteral("query"), nameArg);
    result.insert(QStringLiteral("matches"), serializeWindow(resolved.model, tracks, matches, page, result, true));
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

    const std::vector<TrackRef> tracks = allTracks(resolved.model);
    std::vector<ItemRef> matches;
    for (const ItemRef &item : allItems(model, tracks)) {
        if (kind != QLatin1String("any") && kind != (item.isComposition ? QLatin1String("composition") : QLatin1String("clip"))) {
            continue;
        }
        if (trackKindFilter != QLatin1String("any") && trackKindFilter != tracks[size_t(item.trackIndex)].kindCache) {
            continue;
        }
        const int start = item.position;
        const int end = model.getItemEnd(item.id);
        if (hasFrom && end <= frameFrom) {
            continue;
        }
        if (hasTo && start >= frameTo) {
            continue;
        }
        if (!query.isEmpty() && !itemName(model, item).contains(query, Qt::CaseInsensitive)) {
            continue;
        }
        matches.push_back(item);
    }

    QJsonObject result = sequenceHeader(resolved);
    QJsonObject filters;
    filters.insert(QStringLiteral("query"), query);
    filters.insert(QStringLiteral("kind"), kind);
    filters.insert(QStringLiteral("track_kind"), trackKindFilter);
    filters.insert(QStringLiteral("frame_from"), hasFrom ? QJsonValue(frameFrom) : QJsonValue::Null);
    filters.insert(QStringLiteral("frame_to"), hasTo ? QJsonValue(frameTo) : QJsonValue::Null);
    result.insert(QStringLiteral("filters"), filters);
    result.insert(QStringLiteral("matches"), serializeWindow(resolved.model, tracks, matches, page, result, false));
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
