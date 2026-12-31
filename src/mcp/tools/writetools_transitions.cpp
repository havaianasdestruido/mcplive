/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "writetools_transitions.h"

#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "mcp/ids.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "assets/model/assetparametermodel.hpp"
#include "timeline2/model/compositionmodel.hpp"
#include "timeline2/model/timelinefunctions.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "transitions/transitionsrepository.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QUuid>

#include <cmath>
#include <memory>
#include <unordered_map>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers

// Strict argument typing (same rationale as writetools_effects):
// toString()/toInt() map wrong types to ""/0, which turned
// frame:"100" into frame 0, duration_frames:"25" into the default,
// direction:123 into "next" and sequence_id:123 into the active
// sequence. Caps keep frame arithmetic far from int overflow in the
// timeline model (duration INT_MAX reached requestResizeMix raw).
constexpr int kMaxFrame = 100000000;
constexpr int kMaxDurationFrames = 1000000;

bool stringArg(const QJsonObject &args, const QString &name, QString &out, QString &error)
{
    out.clear();
    if (!args.contains(name)) {
        return true;
    }
    if (!args.value(name).isString()) {
        error = QStringLiteral("%1 must be a string. Nothing was mutated; fix the argument type and retry.").arg(name);
        return false;
    }
    out = args.value(name).toString().trimmed();
    return true;
}

bool intArg(const QJsonObject &args, const QString &name, int fallback, int &out, QString &error)
{
    out = fallback;
    if (!args.contains(name)) {
        return true;
    }
    const QJsonValue value = args.value(name);
    const double v = value.toDouble();
    if (!value.isDouble() || !std::isfinite(v) || std::floor(v) != v || v < -2147483648.0 || v > 2147483647.0) {
        error = QStringLiteral("%1 must be an integer. Nothing was mutated; fix the argument type and retry.").arg(name);
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QUuid uuid;
    QString error;
};

/** Same sequence resolution as the other write tools. */
ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore->currentDoc();
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (project tool action=open/new), then retry.");
        return out;
    }
    QString sequenceId;
    if (!stringArg(args, QStringLiteral("sequence_id"), sequenceId, out.error)) {
        return out;
    }
    if (!sequenceId.isEmpty()) {
        QString uuidText = sequenceId;
        if (uuidText.startsWith(QLatin1String("sequence:"))) {
            uuidText = uuidText.mid(9);
        }
        out.uuid = QUuid(uuidText);
        if (out.uuid.isNull()) {
            out.error = QStringLiteral("sequence_id '%1' is not a valid sequence id. Use sequence:<uuid> as returned by the sequences tool.").arg(sequenceId);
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
        out.error = QStringLiteral("The open project has no sequence/timeline yet. Create a sequence first (sequences tool), then retry.");
        return out;
    }
    out.model = out.doc->getTimeline(out.uuid, true);
    if (!out.model) {
        out.error = QStringLiteral("Sequence %1 is not loaded in the open project. Omit sequence_id for the active sequence, or pass one from the sequences tool.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces));
    }
    return out;
}

/** Per-call display-id cache for list: every composition/mix repeats
 *  its track id (and compositions repeat type names), and each
 *  existingPersistentId() rebuilds the loaded-timeline list in ids.cpp
 *  before reading one MLT property. Keyed by kind+mint+session id;
 *  mint and non-mint never answer for each other (persistentIdFor may
 *  re-mint a duplicated UUID). Only used within one call, so nothing
 *  can go stale across mutations or projects. */
struct DisplayCache {
    std::unordered_map<long long, QString> ids;
    std::unordered_map<QString, QString> typeNames;
};

QString displayId(const QString &kind, int sessionId, bool mint, DisplayCache *cache = nullptr)
{
    long long key = 0;
    if (cache != nullptr && sessionId >= 0) {
        const long long kindCode = kind == QLatin1String("clip") ? 0 : kind == QLatin1String("track") ? 1 : 2;
        key = (kindCode << 34) | (mint ? (1LL << 33) : 0) | static_cast<long long>(sessionId);
        const auto cached = cache->ids.find(key);
        if (cached != cache->ids.end()) {
            return cached->second;
        }
    }
    const QString persistent = mint ? persistentIdFor(kind, sessionId) : existingPersistentId(kind, sessionId);
    QString result = QString(kind + QLatin1Char(':') + (persistent.isEmpty() ? QString::number(sessionId) : persistent));
    if (cache != nullptr && sessionId >= 0 && !persistent.isEmpty()) {
        // Session-form fallbacks are not cached: the entity may gain a
        // persistent id later in the same call sequence.
        cache->ids[key] = result;
    }
    return result;
}

QJsonObject baseResult(const ResolvedTimeline &timeline, const QString &action)
{
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + timeline.uuid.toString(QUuid::WithoutBraces)));
    return out;
}

bool resolveClip(const TimelineItemModel &model, const QJsonObject &args, int &clipId, ToolResult &error)
{
    QString idText;
    QString typeError;
    if (!stringArg(args, QStringLiteral("clip_id"), idText, typeError)) {
        error = ToolResult::error(typeError);
        return false;
    }
    if (idText.isEmpty()) {
        error = ToolResult::error(QStringLiteral("clip_id is required for this action. Call timeline_get and pass a clip id (clip:<uuid> or clip:<session id>)."));
        return false;
    }
    const std::optional<ResolvedId> resolved = resolveId(idText);
    if (!resolved.has_value() || resolved->kind != QLatin1String("clip") || resolved->sessionId < 0 || !model.isClip(resolved->sessionId)) {
        error = ToolResult::error(QStringLiteral("stale_id: clip_id '%1' does not name a clip in this sequence. Call timeline_get for current clip ids and retry.").arg(idText));
        return false;
    }
    clipId = resolved->sessionId;
    return true;
}

bool resolveTrack(const TimelineItemModel &model, const QJsonObject &args, const QString &field, int &trackId, ToolResult &error)
{
    QString idText;
    QString typeError;
    if (!stringArg(args, field, idText, typeError)) {
        error = ToolResult::error(typeError);
        return false;
    }
    if (idText.isEmpty()) {
        error = ToolResult::error(QStringLiteral("%1 is required for this action. Call timeline_get and pass a track id (track:<uuid> or track:<session id>).").arg(field));
        return false;
    }
    const std::optional<ResolvedId> resolved = resolveId(idText);
    if (!resolved.has_value() || resolved->kind != QLatin1String("track") || resolved->sessionId < 0 || !model.isTrack(resolved->sessionId)) {
        error = ToolResult::error(QStringLiteral("stale_id: %1 '%2' does not name a track in this sequence. Call timeline_get for current track ids and retry.").arg(field, idText));
        return false;
    }
    trackId = resolved->sessionId;
    return true;
}

bool resolveComposition(const TimelineItemModel &model, const QJsonObject &args, int &compoId, ToolResult &error)
{
    QString idText;
    QString typeError;
    if (!stringArg(args, QStringLiteral("composition_id"), idText, typeError)) {
        error = ToolResult::error(typeError);
        return false;
    }
    if (idText.isEmpty()) {
        error = ToolResult::error(
            QStringLiteral("composition_id is required for this action. Call transition_edit action=list or timeline_get and pass composition:<uuid> (or the session form)."));
        return false;
    }
    const std::optional<ResolvedId> resolved = resolveId(idText);
    if (!resolved.has_value() || resolved->kind != QLatin1String("composition") || resolved->sessionId < 0 || !model.isComposition(resolved->sessionId)) {
        error = ToolResult::error(QStringLiteral("stale_id: composition_id '%1' does not name a composition in this sequence. Call transition_edit action=list for current ids and retry.")
                                      .arg(idText));
        return false;
    }
    compoId = resolved->sessionId;
    return true;
}

QString alignmentName(MixAlignment align)
{
    switch (align) {
    case MixAlignment::AlignLeft:
        return QStringLiteral("left");
    case MixAlignment::AlignRight:
        return QStringLiteral("right");
    case MixAlignment::AlignCenter:
        return QStringLiteral("center");
    default:
        return QStringLiteral("none");
    }
}

/** Mix state at the start of @p secondClipId (the clip after the cut),
 *  or an empty object when there is no mix there. */
QJsonObject mixJson(const TimelineItemModel &model, int secondClipId, bool mint, DisplayCache *cache = nullptr, int knownPartner = -2)
{
    const int partner = knownPartner != -2 ? knownPartner : model.getClipEndMixPartner(secondClipId);
    QJsonObject mix;
    if (partner < 0) {
        return mix;
    }
    mix.insert(QStringLiteral("kind"), QStringLiteral("mix"));
    mix.insert(QStringLiteral("first_clip_id"), displayId(QStringLiteral("clip"), partner, mint, cache));
    mix.insert(QStringLiteral("second_clip_id"), displayId(QStringLiteral("clip"), secondClipId, mint, cache));
    mix.insert(QStringLiteral("track_id"), displayId(QStringLiteral("track"), model.getClipTrackId(secondClipId), mint, cache));
    mix.insert(QStringLiteral("cut_frame"), model.getClipPosition(secondClipId) + model.getMixCutPos(secondClipId));
    mix.insert(QStringLiteral("duration_frames"), model.getEndMixDuration(partner));
    mix.insert(QStringLiteral("alignment"), alignmentName(model.getMixAlign(secondClipId)));
    return mix;
}

/** Second clip of the mix touching @p clipId (either side), or -1. */
int mixSecondClip(const TimelineItemModel &model, int clipId)
{
    if (model.getClipEndMixPartner(clipId) >= 0) {
        return clipId; // mix at this clip's start
    }
    // Mix at this clip's end: the partner after the cut is the clip
    // starting where this one would end without the mix overlap; the
    // model exposes it via the end partner of the following clip, so
    // scan the track for a clip whose start-mix partner is clipId.
    const int trackId = model.getClipTrackId(clipId);
    const int end = model.getClipEnd(clipId);
    for (int pos = qMax(0, end - 1); pos <= end + 1; ++pos) {
        const int candidate = model.getClipByPosition(trackId, pos);
        if (candidate > 0 && candidate != clipId && model.getClipEndMixPartner(candidate) == clipId) {
            return candidate;
        }
    }
    return -1;
}

QJsonObject compositionJson(const TimelineItemModel &model, int compoId, bool mint, DisplayCache *cache = nullptr)
{
    QJsonObject compo;
    compo.insert(QStringLiteral("id"), displayId(QStringLiteral("composition"), compoId, mint, cache));
    compo.insert(QStringLiteral("session_id"), QString(QLatin1String("composition:") + QString::number(compoId)));
    compo.insert(QStringLiteral("kind"), QStringLiteral("composition"));
    const std::shared_ptr<AssetParameterModel> params = model.getCompositionParameterModel(compoId);
    const QString type = params ? params->getAssetId() : QString();
    compo.insert(QStringLiteral("type"), type);
    QString typeName;
    if (cache != nullptr) {
        const auto cached = cache->typeNames.find(type);
        if (cached != cache->typeNames.end()) {
            typeName = cached->second;
        }
    }
    if (typeName.isEmpty()) {
        typeName = TransitionsRepository::get()->getName(type);
        if (cache != nullptr && !typeName.isEmpty()) {
            cache->typeNames[type] = typeName;
        }
    }
    compo.insert(QStringLiteral("name"), typeName);
    const int trackId = model.getCompositionTrackId(compoId);
    compo.insert(QStringLiteral("track_id"), displayId(QStringLiteral("track"), trackId, mint, cache));
    // ItemATrack via makeCompositionIndexFromID() costs
    // std::distance() over the track's composition map (plus the track
    // list), i.e. listing C compositions on one track was O(C^2). The
    // parameter model IS the CompositionModel, so read the forced
    // track directly; fall back to the model role if that ever changes.
    int aTrack = -1;
    if (const auto *compoModel = dynamic_cast<const CompositionModel *>(params.get())) {
        aTrack = compoModel->getForcedTrack();
    } else {
        aTrack = model.data(model.makeCompositionIndexFromID(compoId), TimelineModel::ItemATrack).toInt();
    }
    compo.insert(QStringLiteral("a_track_id"), aTrack >= 0 ? QJsonValue(displayId(QStringLiteral("track"), aTrack, mint, cache)) : QJsonValue::Null);
    compo.insert(QStringLiteral("start_frame"), model.getCompositionPosition(compoId));
    compo.insert(QStringLiteral("end_frame"), model.getCompositionEnd(compoId));
    compo.insert(QStringLiteral("duration_frames"), model.getCompositionPlaytime(compoId));
    return compo;
}

QStringList catalogIds(bool audio)
{
    const QVector<QPair<QString, QString>> pairs = TransitionsRepository::get()->getNamesByType(audio);
    QStringList ids;
    ids.reserve(pairs.size());
    for (const QPair<QString, QString> &pair : pairs) {
        ids.append(pair.first);
    }
    return ids;
}

ToolResult invalidType(const QString &type, bool audio)
{
    const QStringList ids = catalogIds(audio);
    return ToolResult::error(QStringLiteral("type '%1' is not a known %2 transition/composition. Valid types: %3. Omit type for the default (%4).")
                                 .arg(type, audio ? QStringLiteral("audio") : QStringLiteral("video"), ids.join(QStringLiteral(", ")),
                                      audio ? QStringLiteral("mix") : QStringLiteral("luma for mixes, the compositing transition for compositions")));
}

// ------------------------------------------------------------------- list

ToolResult listTransitions(const QJsonObject &args)
{
    const ResolvedTimeline timeline = resolveTimeline(args);
    if (!timeline.error.isEmpty()) {
        return ToolResult::error(timeline.error);
    }
    const TimelineItemModel &model = *timeline.model;
    QJsonObject out = baseResult(timeline, QStringLiteral("list"));

    QJsonArray compositions;
    QJsonArray mixes;
    DisplayCache cache; // track ids / type names repeat across entries
    const int rows = model.rowCount();
    for (int row = 0; row < rows; ++row) {
        const QModelIndex trackIndex = model.index(row, 0);
        const int trackRows = model.rowCount(trackIndex);
        for (int i = 0; i < trackRows; ++i) {
            const QModelIndex index = model.index(i, 0, trackIndex);
            const int id = model.data(index, TimelineModel::ItemIdRole).toInt();
            if (model.isComposition(id)) {
                compositions.append(compositionJson(model, id, false, &cache));
            } else if (model.isClip(id)) {
                const int partner = model.getClipEndMixPartner(id);
                if (partner >= 0) {
                    mixes.append(mixJson(model, id, false, &cache, partner));
                }
            }
        }
    }
    out.insert(QStringLiteral("compositions"), compositions);
    out.insert(QStringLiteral("mixes"), mixes);
    QJsonObject catalog;
    QJsonArray video;
    for (const QString &id : catalogIds(false)) {
        video.append(id);
    }
    QJsonArray audio;
    for (const QString &id : catalogIds(true)) {
        audio.append(id);
    }
    catalog.insert(QStringLiteral("video"), video);
    catalog.insert(QStringLiteral("audio"), audio);
    out.insert(QStringLiteral("catalog"), catalog);
    return ToolResult::ok(out);
}

// ------------------------------------------------------------- transition

ToolResult transitionEdit(const QJsonObject &args)
{
    QString action;
    QString actionError;
    if (!stringArg(args, QStringLiteral("action"), action, actionError)) {
        return ToolResult::error(actionError);
    }
    if (action == QLatin1String("list")) {
        return listTransitions(args); // read-only
    }
    static const QStringList knownActions = {QStringLiteral("add_mix"), QStringLiteral("update_mix"), QStringLiteral("remove_mix"),
                                             QStringLiteral("add_composition"), QStringLiteral("update_composition"),
                                             QStringLiteral("remove_composition")};
    if (!knownActions.contains(action)) {
        return ToolResult::error(QStringLiteral("Unknown action '%1'. Use one of: list, %2. Nothing was mutated.").arg(action, knownActions.join(QStringLiteral(", "))));
    }

    const bool destructive = action == QLatin1String("remove_mix") || action == QLatin1String("remove_composition");
    // Only intercept the clean first call: a wrong-typed dry_run or
    // confirm_token must reach runMutation/permissions and be refused
    // there, not silently treated as "no token, not a preview".
    const bool cleanFirstCall = !args.contains(QStringLiteral("confirm_token")) &&
                                (!args.contains(QStringLiteral("dry_run")) ||
                                 (args.value(QStringLiteral("dry_run")).isBool() && !args.value(QStringLiteral("dry_run")).toBool()));
    if (destructive && cleanFirstCall) {
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        QJsonObject summary = baseResult(timeline, action);
        ToolResult error;
        if (action == QLatin1String("remove_composition")) {
            int compoId = -1;
            if (!resolveComposition(*timeline.model, args, compoId, error)) {
                return error;
            }
            summary.insert(QStringLiteral("composition"), compositionJson(*timeline.model, compoId, false));
        } else {
            int clipId = -1;
            if (!resolveClip(*timeline.model, args, clipId, error)) {
                return error;
            }
            const int second = mixSecondClip(*timeline.model, clipId);
            if (second < 0) {
                return ToolResult::error(QStringLiteral("Clip %1 has no same-track mix to remove. Call transition_edit action=list to see existing mixes.").arg(clipId));
            }
            summary.insert(QStringLiteral("mix"), mixJson(*timeline.model, second, false));
        }
        summary.insert(QStringLiteral("requires_confirmation"), true);
        summary.insert(QStringLiteral("confirm_token"), issueBoundConfirmToken(QStringLiteral("transition_edit"), args, summary));
        summary.insert(QStringLiteral("hint"),
                       QStringLiteral("Re-call transition_edit with the same arguments plus confirm_token to proceed; one undo restores it."));
        return ToolResult::ok(summary);
    }

    return runMutation(QStringLiteral("transition_edit"), args, [&args, &action](bool dryRun) -> ToolResult {
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        TimelineItemModel &model = *timeline.model;
        QJsonObject out = baseResult(timeline, action);
        ToolResult error;

        if (action == QLatin1String("add_mix")) {
            int clipId = -1;
            if (!resolveClip(model, args, clipId, error)) {
                return error;
            }
            QString direction;
            QString typeError;
            if (!stringArg(args, QStringLiteral("direction"), direction, typeError)) {
                return ToolResult::error(typeError);
            }
            if (direction.isEmpty()) {
                direction = QStringLiteral("next");
            }
            if (direction != QLatin1String("next") && direction != QLatin1String("previous")) {
                return ToolResult::error(QStringLiteral("direction must be \"next\" (mix with the following clip, default) or \"previous\" (mix with the preceding clip), got '%1'.").arg(direction));
            }
            const int trackId = model.getClipTrackId(clipId);
            const bool audio = model.isAudioTrack(trackId);
            QString type;
            if (!stringArg(args, QStringLiteral("type"), type, typeError)) {
                return ToolResult::error(typeError);
            }
            if (type.isEmpty() || type == QLatin1String("crossfade") || type == QLatin1String("dissolve")) {
                type = audio ? QStringLiteral("mix") : QStringLiteral("luma");
            }
            if (!TransitionsRepository::get()->exists(type)) {
                return invalidType(type, audio);
            }
            if (TransitionsRepository::get()->isAudio(type) != audio && type != QLatin1String("luma") && type != QLatin1String("mix")) {
                return ToolResult::error(QStringLiteral("type '%1' is a %2 transition but the clip is on a %3 track. Valid %3 types: %4.")
                                             .arg(type, audio ? QStringLiteral("video") : QStringLiteral("audio"), audio ? QStringLiteral("audio") : QStringLiteral("video"),
                                                  catalogIds(audio).join(QStringLiteral(", "))));
            }
            int duration = 0;
            if (!intArg(args, QStringLiteral("duration_frames"), 0, duration, typeError)) {
                return ToolResult::error(typeError);
            }
            if (args.contains(QStringLiteral("duration_frames")) && (duration < 1 || duration > kMaxDurationFrames)) {
                return ToolResult::error(QStringLiteral("duration_frames must be 1..%1 when given (omit it for the project default mix duration), got %2.")
                                             .arg(kMaxDurationFrames)
                                             .arg(duration));
            }
            // Adjacency check with a teaching error: a mix needs two
            // clips touching at the cut on the same track.
            const int cut = direction == QLatin1String("next") ? model.getClipEnd(clipId) + 1 : model.getClipPosition(clipId);
            const int neighbor = model.getClipByPosition(trackId, direction == QLatin1String("next") ? cut : cut - 1);
            if (neighbor <= 0 || neighbor == clipId) {
                return ToolResult::error(
                    QStringLiteral("No adjacent clip %1 clip %2 on the same track at frame %3: a same-track mix needs two clips touching at the cut. Move/trim the clips so they touch (clip_move/clip_trim), or use add_composition between tracks.")
                        .arg(direction == QLatin1String("next") ? QStringLiteral("after") : QStringLiteral("before"))
                        .arg(clipId)
                        .arg(cut));
            }
            // Directional check only: mixSecondClip() probes up to three
            // positions with MLT playlist walks and, when mixes exist on
            // both sides, reported the start mix and let a duplicate
            // end mix through to mixClip(). The neighbor is already
            // known, so the cut's mix state is two O(1) partner lookups.
            const bool mixAtCut = direction == QLatin1String("next") ? model.getClipEndMixPartner(neighbor) == clipId
                                                                      : model.getClipEndMixPartner(clipId) >= 0;
            if (mixAtCut) {
                return ToolResult::error(QStringLiteral("There is already a mix at that cut. Use update_mix to change its duration/alignment, or remove_mix first."));
            }
            out.insert(QStringLiteral("type"), type);
            out.insert(QStringLiteral("direction"), direction);
            if (dryRun) {
                out.insert(QStringLiteral("would_add_mix"), true);
                out.insert(QStringLiteral("cut_frame"), cut);
                return ToolResult::ok(out);
            }
            if (!model.mixClip(clipId, type, direction == QLatin1String("next") ? 1 : -1)) {
                return ToolResult::error(
                    QStringLiteral("The timeline refused to create the mix (not enough handle footage on one side, or the clips do not touch). Trim the clips to expose handles and retry; see timeline_get for positions."));
            }
            // The second clip of the new mix is known from the
            // direction; no need to rediscover it by probing positions.
            const int second = direction == QLatin1String("next") ? neighbor : clipId;
            if (duration > 0 && second >= 0) {
                model.requestResizeMix(second, duration, MixAlignment::AlignCenter);
            }
            out.insert(QStringLiteral("mix"), second >= 0 ? mixJson(model, second, true) : QJsonObject());
            if (duration > 0 && second >= 0) {
                // requestResizeMix clamps to available handles and
                // reports nothing; surface the clamp instead of a
                // silent success at a different duration.
                const int actual = model.getEndMixDuration(model.getClipEndMixPartner(second));
                out.insert(QStringLiteral("requested_duration_frames"), duration);
                out.insert(QStringLiteral("actual_duration_frames"), actual);
                out.insert(QStringLiteral("duration_clamped"), actual != duration);
            }
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("update_mix")) {
            int clipId = -1;
            if (!resolveClip(model, args, clipId, error)) {
                return error;
            }
            const int second = mixSecondClip(model, clipId);
            if (second < 0) {
                return ToolResult::error(QStringLiteral("Clip %1 has no same-track mix. Create one with add_mix, or list mixes with action=list.").arg(clipId));
            }
            const bool hasDuration = args.contains(QStringLiteral("duration_frames"));
            int duration = model.getEndMixDuration(model.getClipEndMixPartner(second));
            QString typeError;
            if (!intArg(args, QStringLiteral("duration_frames"), duration, duration, typeError)) {
                return ToolResult::error(typeError);
            }
            if (duration < 1 || duration > kMaxDurationFrames) {
                return ToolResult::error(QStringLiteral("duration_frames must be 1..%1 (a mix keeps at least one frame; use remove_mix to delete it), got %2.")
                                             .arg(kMaxDurationFrames)
                                             .arg(duration));
            }
            QString alignment;
            if (!stringArg(args, QStringLiteral("alignment"), alignment, typeError)) {
                return ToolResult::error(typeError);
            }
            MixAlignment align = MixAlignment::AlignNone;
            if (!alignment.isEmpty()) {
                if (alignment == QLatin1String("center")) {
                    align = MixAlignment::AlignCenter;
                } else if (alignment == QLatin1String("left")) {
                    align = MixAlignment::AlignLeft;
                } else if (alignment == QLatin1String("right")) {
                    align = MixAlignment::AlignRight;
                } else {
                    return ToolResult::error(QStringLiteral("alignment must be \"center\", \"left\" or \"right\" (where the mix sits around the cut), got '%1'.").arg(alignment));
                }
            }
            if (!hasDuration && alignment.isEmpty()) {
                return ToolResult::error(QStringLiteral("Nothing to update: pass duration_frames and/or alignment (center/left/right)."));
            }
            out.insert(QStringLiteral("mix_before"), mixJson(model, second, false));
            if (!dryRun) {
                model.requestResizeMix(second, duration, align);
            }
            out.insert(QStringLiteral("mix"), mixJson(model, second, !dryRun));
            if (hasDuration && !dryRun) {
                const int actual = model.getEndMixDuration(model.getClipEndMixPartner(second));
                out.insert(QStringLiteral("requested_duration_frames"), duration);
                out.insert(QStringLiteral("actual_duration_frames"), actual);
                out.insert(QStringLiteral("duration_clamped"), actual != duration);
            }
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("remove_mix")) {
            int clipId = -1;
            if (!resolveClip(model, args, clipId, error)) {
                return error;
            }
            const int second = mixSecondClip(model, clipId);
            if (second < 0) {
                return ToolResult::error(QStringLiteral("Clip %1 has no same-track mix to remove. Call transition_edit action=list to see existing mixes.").arg(clipId));
            }
            out.insert(QStringLiteral("mix"), mixJson(model, second, false));
            if (!dryRun && !model.removeMix(second)) {
                return ToolResult::error(QStringLiteral("The timeline refused to remove the mix. Re-list mixes and retry."));
            }
            out.insert(QStringLiteral("removed"), !dryRun);
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("add_composition")) {
            int trackId = -1;
            if (!resolveTrack(model, args, QStringLiteral("track_id"), trackId, error)) {
                return error;
            }
            if (!args.contains(QStringLiteral("frame"))) {
                return ToolResult::error(QStringLiteral("frame (integer >= 0, composition start) is required for add_composition."));
            }
            int frame = 0;
            int duration = 25;
            QString typeError;
            if (!intArg(args, QStringLiteral("frame"), 0, frame, typeError) ||
                !intArg(args, QStringLiteral("duration_frames"), 25, duration, typeError)) {
                return ToolResult::error(typeError);
            }
            if (frame < 0 || frame > kMaxFrame) {
                return ToolResult::error(QStringLiteral("frame must be 0..%1, got %2.").arg(kMaxFrame).arg(frame));
            }
            if (duration < 1 || duration > kMaxDurationFrames) {
                return ToolResult::error(QStringLiteral("duration_frames must be 1..%1 (default 25), got %2.").arg(kMaxDurationFrames).arg(duration));
            }
            const bool audio = model.isAudioTrack(trackId);
            QString type;
            if (!stringArg(args, QStringLiteral("type"), type, typeError)) {
                return ToolResult::error(typeError);
            }
            if (type.isEmpty()) {
                type = audio ? QStringLiteral("mix") : TransitionsRepository::get()->getCompositingTransition();
            }
            if (!TransitionsRepository::get()->exists(type)) {
                return invalidType(type, audio);
            }
            if (TransitionsRepository::get()->isAudio(type) != audio) {
                return ToolResult::error(QStringLiteral("type '%1' is a %2 composition but track %3 is %4. Valid %4 types: %5.")
                                             .arg(type, audio ? QStringLiteral("video") : QStringLiteral("audio"))
                                             .arg(trackId)
                                             .arg(audio ? QStringLiteral("audio") : QStringLiteral("video"), catalogIds(audio).join(QStringLiteral(", "))));
            }
            if (model.getClipByPosition(trackId, frame) <= 0) {
                return ToolResult::error(
                    QStringLiteral("No clip on track %1 at frame %2: a composition sits on a clip and blends it with the track below. Pick a frame inside a clip on that track (timeline_get shows clip ranges).")
                        .arg(trackId)
                        .arg(frame));
            }
            out.insert(QStringLiteral("type"), type);
            if (dryRun) {
                out.insert(QStringLiteral("would_add_composition"), true);
                out.insert(QStringLiteral("start_frame"), frame);
                out.insert(QStringLiteral("duration_frames"), duration);
                return ToolResult::ok(out);
            }
            int compoId = -1;
            if (!model.requestCompositionInsertion(type, trackId, frame, duration, nullptr, compoId)) {
                return ToolResult::error(
                    QStringLiteral("The timeline refused the composition at frame %1 on track %2 (overlap with an existing composition, or no clip below to blend with). List compositions and retry.")
                        .arg(frame)
                        .arg(trackId));
            }
            out.insert(QStringLiteral("composition"), compositionJson(model, compoId, true));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("update_composition")) {
            int compoId = -1;
            if (!resolveComposition(model, args, compoId, error)) {
                return error;
            }
            const bool hasDuration = args.contains(QStringLiteral("duration_frames"));
            const bool hasFrame = args.contains(QStringLiteral("frame"));
            const bool hasATrack = args.contains(QStringLiteral("a_track_id"));
            if (!hasDuration && !hasFrame && !hasATrack) {
                return ToolResult::error(QStringLiteral("Nothing to update: pass duration_frames, frame (new start) and/or a_track_id (track blended underneath)."));
            }
            int duration = model.getCompositionPlaytime(compoId);
            int frame = model.getCompositionPosition(compoId);
            QString typeError;
            if (!intArg(args, QStringLiteral("duration_frames"), duration, duration, typeError) ||
                !intArg(args, QStringLiteral("frame"), frame, frame, typeError)) {
                return ToolResult::error(typeError);
            }
            if (duration < 1 || duration > kMaxDurationFrames) {
                return ToolResult::error(QStringLiteral("duration_frames must be 1..%1, got %2.").arg(kMaxDurationFrames).arg(duration));
            }
            if (frame < 0 || frame > kMaxFrame) {
                return ToolResult::error(QStringLiteral("frame must be 0..%1, got %2.").arg(kMaxFrame).arg(frame));
            }
            int aTrackId = -1;
            if (hasATrack && !resolveTrack(model, args, QStringLiteral("a_track_id"), aTrackId, error)) {
                return error;
            }
            out.insert(QStringLiteral("composition_before"), compositionJson(model, compoId, false));
            if (!dryRun) {
                if (hasFrame && frame != model.getCompositionPosition(compoId)) {
                    const int trackId = model.getCompositionTrackId(compoId);
                    if (!model.requestCompositionMove(compoId, trackId, frame)) {
                        return ToolResult::error(QStringLiteral("The timeline refused to move the composition to frame %1 (overlap or outside its clip). Re-list and retry.").arg(frame));
                    }
                }
                if (hasDuration && duration != model.getCompositionPlaytime(compoId)) {
                    const int reached = model.requestItemResize(compoId, duration, true);
                    if (reached < 0) {
                        return ToolResult::error(QStringLiteral("The timeline refused duration %1 for this composition (clamped by its clip). Try a shorter duration.").arg(duration));
                    }
                }
                if (hasATrack) {
                    TimelineFunctions::setCompositionATrack(timeline.model, compoId, aTrackId);
                }
            }
            out.insert(QStringLiteral("composition"), compositionJson(model, compoId, !dryRun));
            if (hasDuration && !dryRun) {
                const int actual = model.getCompositionPlaytime(compoId);
                out.insert(QStringLiteral("requested_duration_frames"), duration);
                out.insert(QStringLiteral("actual_duration_frames"), actual);
                out.insert(QStringLiteral("duration_clamped"), actual != duration);
            }
            if (hasFrame && !dryRun) {
                out.insert(QStringLiteral("requested_frame"), frame);
                out.insert(QStringLiteral("actual_frame"), model.getCompositionPosition(compoId));
            }
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("remove_composition")) {
            int compoId = -1;
            if (!resolveComposition(model, args, compoId, error)) {
                return error;
            }
            out.insert(QStringLiteral("composition"), compositionJson(model, compoId, false));
            if (!dryRun && !model.requestItemDeletion(compoId)) {
                return ToolResult::error(QStringLiteral("The timeline refused to delete the composition. Re-list compositions and retry."));
            }
            out.insert(QStringLiteral("removed"), !dryRun);
            return ToolResult::ok(out);
        }

        return ToolResult::error(
            QStringLiteral("Unknown action '%1'. Use one of: list, add_mix, update_mix, remove_mix, add_composition, update_composition, remove_composition.").arg(action));
    });
}

// ---------------------------------------------------------------- schemas

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject enumProp(const QJsonArray &values, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), QStringLiteral("string"));
    p.insert(QStringLiteral("enum"), values);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject intProp(const QString &description, int minimum)
{
    QJsonObject p = prop(QStringLiteral("integer"), description);
    p.insert(QStringLiteral("minimum"), minimum);
    return p;
}

} // namespace

void registerTransitionsWriteTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp({QStringLiteral("list"), QStringLiteral("add_mix"), QStringLiteral("update_mix"), QStringLiteral("remove_mix"),
                                QStringLiteral("add_composition"), QStringLiteral("update_composition"), QStringLiteral("remove_composition")},
                               QStringLiteral("list: mixes + compositions + type catalog (read-only). add_mix: same-track transition between touching clips (clip_id, direction, type, "
                                              "duration_frames). update_mix: duration_frames/alignment. remove_mix/remove_composition: destructive, confirm_token from a first call. "
                                              "add_composition: between-track blend on a clip (track_id, frame, duration_frames, type). update_composition: duration/frame/a_track_id.")));
    properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
    properties.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("clip:<uuid> or clip:<session id> from timeline_get. For mix actions; either side of the mix works for update/remove.")));
    properties.insert(QStringLiteral("composition_id"),
                      prop(QStringLiteral("string"), QStringLiteral("composition:<uuid> (persistent) or composition:<session id> from list/timeline_get. For update/remove_composition.")));
    properties.insert(QStringLiteral("track_id"), prop(QStringLiteral("string"), QStringLiteral("track:<uuid> or track:<session id>. For add_composition: the upper track holding the clip.")));
    properties.insert(QStringLiteral("a_track_id"), prop(QStringLiteral("string"), QStringLiteral("For update_composition: track blended underneath (a_track).")));
    properties.insert(QStringLiteral("direction"),
                      enumProp({QStringLiteral("next"), QStringLiteral("previous")}, QStringLiteral("For add_mix: mix with the following (default) or preceding clip.")));
    properties.insert(QStringLiteral("type"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Transition/composition type id from the list catalog (e.g. luma, wipe, composite, qtblend, mix). crossfade/dissolve are aliases. Omit for the default.")));
    properties.insert(QStringLiteral("frame"), intProp(QStringLiteral("Start frame: required for add_composition; new start for update_composition."), 0));
    properties.insert(QStringLiteral("duration_frames"),
                      intProp(QStringLiteral("Length in frames (>= 1). Mix default: project mix duration. Composition default: 25."), 1));
    properties.insert(QStringLiteral("alignment"),
                      enumProp({QStringLiteral("center"), QStringLiteral("left"), QStringLiteral("right")},
                               QStringLiteral("For update_mix: where the mix sits around the cut.")));
    ToolDef def;
    def.name = QStringLiteral("transition_edit");
    def.title = QStringLiteral("Edit transitions and compositions");
    def.description = QStringLiteral("Same-track mixes (crossfade/luma between touching clips) and between-track compositions: list/add/update/remove with duration and alignment. "
                                     "One undo step per call; dry_run previews; invalid types/durations are refused with the valid range/catalog. Removing needs confirm_token from a first call.");
    def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), true);
    def.handler = [](const QJsonObject &args) { return transitionEdit(args); };
    registry.addTool(def);
}

} // namespace Mcp
