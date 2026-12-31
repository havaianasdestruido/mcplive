/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "writetools_tracks.h"

#include "bin/model/markerlistmodel.hpp"
#include "core.h"
#include "definitions.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "mcp/ids.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "timeline2/model/timelineitemmodel.hpp"
#include "undohelper.hpp"
#include "utils/gentime.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <memory>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QUuid uuid;
    QString error;
};

/** Same sequence resolution as the read tools: optional sequence_id,
 *  default the active sequence; never loads or mutates. */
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
        out.error = QStringLiteral("The open project has no sequence/timeline yet. Create a sequence first (sequences tool), then retry.");
        return out;
    }
    out.model = out.doc->getTimeline(out.uuid, true);
    if (!out.model) {
        QStringList available;
        for (const QUuid &uuid : out.doc->getTimelinesUuids()) {
            available.append(QString(QLatin1String("sequence:") + uuid.toString(QUuid::WithoutBraces)));
        }
        out.error = QStringLiteral("Sequence %1 is not loaded in the open project. Available: %2. Pass one of those as sequence_id, or omit sequence_id for the active sequence.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces), available.isEmpty() ? QStringLiteral("(none)") : available.join(QStringLiteral(", ")));
    }
    return out;
}

QString trackKind(const TimelineItemModel &model, int trackId)
{
    if (model.isSubtitleTrack(trackId)) {
        return QStringLiteral("subtitle");
    }
    return model.isAudioTrack(trackId) ? QStringLiteral("audio") : QStringLiteral("video");
}

/** Track state as exposed to clients. @p mintId only after a real
 *  mutation: dry runs and validation must not mint persistent ids. */
QJsonObject trackJson(const TimelineItemModel &model, int trackId, bool mintId)
{
    QJsonObject track;
    const QString persistent = mintId ? persistentIdFor(QStringLiteral("track"), trackId) : existingPersistentId(QStringLiteral("track"), trackId);
    track.insert(QStringLiteral("id"),
                 persistent.isEmpty() ? QString(QLatin1String("track:") + QString::number(trackId)) : QString(QLatin1String("track:") + persistent));
    track.insert(QStringLiteral("session_id"), QString(QLatin1String("track:") + QString::number(trackId)));
    track.insert(QStringLiteral("kind"), trackKind(model, trackId));
    track.insert(QStringLiteral("index"), model.getTrackPosition(trackId));
    track.insert(QStringLiteral("name"), model.getTrackProperty(trackId, QStringLiteral("kdenlive:track_name")).toString());
    const int hide = model.getTrackProperty(trackId, QStringLiteral("hide")).toInt();
    track.insert(QStringLiteral("hidden"), (hide & 1) != 0);
    track.insert(QStringLiteral("muted"), (hide & 2) != 0);
    track.insert(QStringLiteral("locked"), model.getTrackProperty(trackId, QStringLiteral("kdenlive:locked_track")).toInt() != 0);
    track.insert(QStringLiteral("clips"), model.getTrackClipsCount(trackId));
    track.insert(QStringLiteral("compositions"), model.getTrackCompositionsCount(trackId));
    return track;
}

/** Resolve track_id arg (track:<uuid> or track:<session int>) to a live
 *  track session id, or an actionable error. */
bool resolveTrack(const TimelineItemModel &model, const QJsonObject &args, int &trackId, ToolResult &error)
{
    const QString idText = args.value(QStringLiteral("track_id")).toString().trimmed();
    if (idText.isEmpty()) {
        error = ToolResult::error(QStringLiteral("track_id is required for this action. Call timeline_get to list tracks and pass one of its track ids."));
        return false;
    }
    const std::optional<ResolvedId> resolved = resolveId(idText);
    if (!resolved.has_value() || resolved->kind != QLatin1String("track") || resolved->sessionId < 0 || !model.isTrack(resolved->sessionId)) {
        error = ToolResult::error(
            QStringLiteral("track_id '%1' does not name a track in this sequence. Call timeline_get for current track ids (they change when tracks are added/removed) and retry.").arg(idText));
        return false;
    }
    trackId = resolved->sessionId;
    return true;
}

QJsonObject baseResult(const ResolvedTimeline &timeline, const QString &action)
{
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + timeline.uuid.toString(QUuid::WithoutBraces)));
    return out;
}

// ------------------------------------------------------------- track_edit

ToolResult trackEdit(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();

    // Destructive: removing a track deletes its clips/compositions.
    // First call (no token) only describes and issues the token.
    if (action == QLatin1String("remove") && args.value(QStringLiteral("confirm_token")).toString().isEmpty() && !args.value(QStringLiteral("dry_run")).toBool()) {
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        int trackId = -1;
        ToolResult error;
        if (!resolveTrack(*timeline.model, args, trackId, error)) {
            return error;
        }
        QJsonObject summary = baseResult(timeline, action);
        summary.insert(QStringLiteral("track"), trackJson(*timeline.model, trackId, false));
        summary.insert(QStringLiteral("requires_confirmation"), true);
        summary.insert(QStringLiteral("confirm_token"), issueBoundConfirmToken(QStringLiteral("track_edit"), args, summary));
        summary.insert(QStringLiteral("hint"),
                       QStringLiteral("Removing this track also deletes its clips and compositions. Re-call track_edit with the same arguments plus confirm_token to proceed; one undo restores everything."));
        return ToolResult::ok(summary);
    }

    return runMutation(QStringLiteral("track_edit"), args, [&args, &action](bool dryRun) -> ToolResult {
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        TimelineItemModel &model = *timeline.model;
        QJsonObject out = baseResult(timeline, action);

        if (action == QLatin1String("add")) {
            const QString kind = args.value(QStringLiteral("kind")).toString();
            if (kind != QLatin1String("video") && kind != QLatin1String("audio")) {
                return ToolResult::error(QStringLiteral("kind must be \"video\" or \"audio\" for action add (subtitle tracks are created by the subtitle tools). Retry with kind set."));
            }
            const int count = model.getTracksCount();
            const int position = args.contains(QStringLiteral("position")) ? args.value(QStringLiteral("position")).toInt() : -1;
            if (position < -1 || position > count) {
                return ToolResult::error(QStringLiteral("position %1 is out of range: this sequence has %2 tracks, so position must be 0..%2 (or omit it to append).").arg(position).arg(count));
            }
            const QString name = args.value(QStringLiteral("name")).toString();
            out.insert(QStringLiteral("kind"), kind);
            out.insert(QStringLiteral("position"), position < 0 ? count : position);
            if (dryRun) {
                out.insert(QStringLiteral("would_add"), true);
                return ToolResult::ok(out);
            }
            int newId = -1;
            if (!model.requestTrackInsertion(position, newId, name, kind == QLatin1String("audio"))) {
                return ToolResult::error(QStringLiteral("The timeline refused to insert a %1 track at position %2. Check the position against timeline_get and retry.").arg(kind).arg(position));
            }
            out.insert(QStringLiteral("track"), trackJson(model, newId, true));
            return ToolResult::ok(out);
        }

        int trackId = -1;
        ToolResult error;
        if (!resolveTrack(model, args, trackId, error)) {
            return error;
        }
        out.insert(QStringLiteral("track_before"), trackJson(model, trackId, false));

        if (action == QLatin1String("remove")) {
            if (model.getTracksCount() < 2) {
                return ToolResult::error(QStringLiteral("Cannot remove the last track of the sequence. Add another track first, then remove this one."));
            }
            if (dryRun) {
                out.insert(QStringLiteral("would_remove"), true);
                return ToolResult::ok(out);
            }
            if (!model.requestTrackDeletion(trackId)) {
                return ToolResult::error(QStringLiteral("The timeline refused to delete track %1. It may be the last track or locked by an operation; re-read timeline_get and retry.").arg(trackId));
            }
            out.insert(QStringLiteral("removed"), true);
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("rename")) {
            if (!args.contains(QStringLiteral("name"))) {
                return ToolResult::error(QStringLiteral("name is required for action rename (empty string clears the custom name)."));
            }
            const QString name = args.value(QStringLiteral("name")).toString();
            if (!dryRun) {
                model.setTrackName(trackId, name);
            }
            out.insert(QStringLiteral("track"), trackJson(model, trackId, !dryRun));
            if (dryRun) {
                out.insert(QStringLiteral("would_rename_to"), name);
            }
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("set_locked")) {
            if (!args.contains(QStringLiteral("locked"))) {
                return ToolResult::error(QStringLiteral("locked (true/false) is required for action set_locked."));
            }
            const bool locked = args.value(QStringLiteral("locked")).toBool();
            if (!dryRun) {
                model.setTrackLockedState(trackId, locked);
            }
            out.insert(QStringLiteral("track"), trackJson(model, trackId, !dryRun));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("set_muted") || action == QLatin1String("set_hidden")) {
            const bool mute = action == QLatin1String("set_muted");
            const QString field = mute ? QStringLiteral("muted") : QStringLiteral("hidden");
            if (!args.contains(field)) {
                return ToolResult::error(QStringLiteral("%1 (true/false) is required for action %2.").arg(field, action));
            }
            const bool value = args.value(field).toBool();
            // MLT "hide" is a bitmask: bit 1 = video hidden, bit 2 = audio
            // muted (TrackModel::isHidden/isMute). Preserve the other bit.
            const int bit = mute ? 2 : 1;
            const int before = model.getTrackProperty(trackId, QStringLiteral("hide")).toInt();
            const int after = value ? (before | bit) : (before & ~bit);
            if (!dryRun && after != before) {
                // setTrackProperty pushes no undo of its own; push one so
                // the mutation macro (and rollback) covers this change.
                model.setTrackProperty(trackId, QStringLiteral("hide"), QString::number(after));
                Fun undo = [modelPtr = timeline.model, trackId, before]() {
                    modelPtr->setTrackProperty(trackId, QStringLiteral("hide"), QString::number(before));
                    return true;
                };
                Fun redo = [modelPtr = timeline.model, trackId, after]() {
                    modelPtr->setTrackProperty(trackId, QStringLiteral("hide"), QString::number(after));
                    return true;
                };
                pCore->undoStack()->push(new FunctionalUndoCommand(undo, redo, mute ? QStringLiteral("Mute Track") : QStringLiteral("Hide Track")));
            }
            out.insert(QStringLiteral("track"), trackJson(model, trackId, !dryRun));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("move")) {
            const QString direction = args.value(QStringLiteral("direction")).toString();
            if (direction != QLatin1String("up") && direction != QLatin1String("down")) {
                return ToolResult::error(QStringLiteral("direction must be \"up\" or \"down\" for action move (one step; repeat the call to move further)."));
            }
            // Model swaps with the adjacent track; "up" in the UI is the
            // next track id in model order (requestTrackMove semantics).
            const bool up = direction == QLatin1String("up");
            const int targetId = up ? model.getNextTrackId(trackId) : model.getPreviousTrackId(trackId);
            if (targetId == trackId || !model.isTrack(targetId)) {
                return ToolResult::error(QStringLiteral("Track %1 is already at the %2 edge and cannot move %3.").arg(trackId).arg(up ? QStringLiteral("top") : QStringLiteral("bottom"), direction));
            }
            if (model.isAudioTrack(trackId) != model.isAudioTrack(targetId)) {
                return ToolResult::error(QStringLiteral("Track %1 cannot swap with the adjacent %2 track: tracks only reorder within their own kind.").arg(trackId).arg(trackKind(model, targetId)));
            }
            if (!dryRun && !model.requestTrackMove(timeline.model, trackId, up, true)) {
                return ToolResult::error(QStringLiteral("The timeline refused to move track %1 %2. Re-read timeline_get and retry.").arg(trackId).arg(direction));
            }
            out.insert(QStringLiteral("track"), trackJson(model, trackId, !dryRun));
            return ToolResult::ok(out);
        }

        return ToolResult::error(QStringLiteral("Unknown action '%1'. Use one of: add, remove, rename, set_locked, set_muted, set_hidden, move.").arg(action));
    });
}

// ----------------------------------------------------------------- guides

QJsonObject guideJson(const CommentedTime &guide, double fps)
{
    QJsonObject out;
    const int frame = guide.time().frames(fps);
    out.insert(QStringLiteral("id"), QString(QLatin1String("guide:") + QString::number(frame)));
    out.insert(QStringLiteral("frame"), frame);
    out.insert(QStringLiteral("comment"), guide.comment());
    out.insert(QStringLiteral("type"), guide.markerType());
    out.insert(QStringLiteral("duration_frames"), guide.duration().frames(fps));
    return out;
}

ToolResult guidesList(const QJsonObject &args)
{
    const ResolvedTimeline timeline = resolveTimeline(args);
    if (!timeline.error.isEmpty()) {
        return ToolResult::error(timeline.error);
    }
    const std::shared_ptr<MarkerListModel> model = timeline.model->getGuideModel();
    if (!model) {
        return ToolResult::error(QStringLiteral("This sequence has no guide model. Open the sequence in the GUI once, or pick another sequence_id."));
    }
    const double fps = pCore->getCurrentFps();
    const QList<CommentedTime> all = model->getAllMarkers();
    const int limit = qBound(1, args.value(QStringLiteral("limit")).toInt(200), 1000);
    bool cursorOk = true;
    const QString cursorText = args.value(QStringLiteral("cursor")).toString();
    const int offset = cursorText.isEmpty() ? 0 : qMax(0, cursorText.toInt(&cursorOk));
    if (!cursorOk) {
        return ToolResult::error(QStringLiteral("cursor is invalid. Pass the next_cursor value from the previous response verbatim, or omit cursor."));
    }
    QJsonArray guides;
    const int begin = qMin(offset, int(all.size()));
    const int end = qMin(begin + limit, int(all.size()));
    for (int i = begin; i < end; ++i) {
        guides.append(guideJson(all.at(i), fps));
    }
    QJsonObject out = baseResult(timeline, QStringLiteral("list"));
    out.insert(QStringLiteral("guides"), guides);
    out.insert(QStringLiteral("total_items"), int(all.size()));
    out.insert(QStringLiteral("next_cursor"), end < int(all.size()) ? QJsonValue(QString::number(end)) : QJsonValue::Null);
    return ToolResult::ok(out);
}

ToolResult guides(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("list")) {
        return guidesList(args); // read-only: no mutation framework
    }
    return runMutation(QStringLiteral("guides"), args, [&args, &action](bool dryRun) -> ToolResult {
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        const std::shared_ptr<MarkerListModel> model = timeline.model->getGuideModel();
        if (!model) {
            return ToolResult::error(QStringLiteral("This sequence has no guide model. Open the sequence in the GUI once, or pick another sequence_id."));
        }
        const double fps = pCore->getCurrentFps();
        QJsonObject out = baseResult(timeline, action);

        if (action == QLatin1String("add")) {
            if (!args.contains(QStringLiteral("frame"))) {
                return ToolResult::error(QStringLiteral("frame (integer, >= 0) is required for action add."));
            }
            const int frame = args.value(QStringLiteral("frame")).toInt();
            if (frame < 0) {
                return ToolResult::error(QStringLiteral("frame must be >= 0, got %1.").arg(frame));
            }
            const QString comment = args.value(QStringLiteral("comment")).toString();
            const int type = args.contains(QStringLiteral("type")) ? args.value(QStringLiteral("type")).toInt() : -1;
            if (type != -1 && !pCore->markerTypes.contains(type)) {
                return ToolResult::error(QStringLiteral("type %1 is not a guide category in this project. Omit type for the default, or use an existing category index.").arg(type));
            }
            const int duration = args.value(QStringLiteral("duration_frames")).toInt(0);
            if (duration < 0) {
                return ToolResult::error(QStringLiteral("duration_frames must be >= 0 (0 = point guide)."));
            }
            out.insert(QStringLiteral("replaces_existing"), model->hasMarker(frame));
            if (!dryRun) {
                const bool ok = duration > 0 ? model->addRangeMarker(GenTime(frame, fps), GenTime(duration, fps), comment, type)
                                             : model->addMarker(GenTime(frame, fps), comment, type);
                if (!ok) {
                    return ToolResult::error(QStringLiteral("The guide model refused a guide at frame %1. Re-list guides and retry.").arg(frame));
                }
            }
            bool found = false;
            const CommentedTime guide = model->getMarker(frame, &found);
            out.insert(QStringLiteral("guide"), found ? guideJson(guide, fps)
                                                      : guideJson(CommentedTime(GenTime(frame, fps), comment, type < 0 ? 0 : type, GenTime(duration, fps)), fps));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("remove")) {
            if (!args.contains(QStringLiteral("frame"))) {
                return ToolResult::error(QStringLiteral("frame of the guide to remove is required. Call guides action=list to see guide frames."));
            }
            const int frame = args.value(QStringLiteral("frame")).toInt();
            bool found = false;
            const CommentedTime guide = model->getMarker(frame, &found);
            if (!found) {
                return ToolResult::error(QStringLiteral("No guide at frame %1. Call guides action=list for current guide frames and retry.").arg(frame));
            }
            out.insert(QStringLiteral("guide"), guideJson(guide, fps));
            if (!dryRun && !model->removeMarker(GenTime(frame, fps))) {
                return ToolResult::error(QStringLiteral("The guide model refused to remove the guide at frame %1. Re-list guides and retry.").arg(frame));
            }
            out.insert(QStringLiteral("removed"), !dryRun);
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("move")) {
            if (!args.contains(QStringLiteral("from_frame")) || !args.contains(QStringLiteral("to_frame"))) {
                return ToolResult::error(QStringLiteral("from_frame and to_frame are required for action move. Call guides action=list for current guide frames."));
            }
            const int from = args.value(QStringLiteral("from_frame")).toInt();
            const int to = args.value(QStringLiteral("to_frame")).toInt();
            if (to < 0) {
                return ToolResult::error(QStringLiteral("to_frame must be >= 0, got %1.").arg(to));
            }
            bool found = false;
            const CommentedTime guide = model->getMarker(from, &found);
            if (!found) {
                return ToolResult::error(QStringLiteral("No guide at frame %1. Call guides action=list for current guide frames and retry.").arg(from));
            }
            const QString comment = args.contains(QStringLiteral("comment")) ? args.value(QStringLiteral("comment")).toString() : guide.comment();
            const int type = args.contains(QStringLiteral("type")) ? args.value(QStringLiteral("type")).toInt() : guide.markerType();
            if (type != -1 && !pCore->markerTypes.contains(type)) {
                return ToolResult::error(QStringLiteral("type %1 is not a guide category in this project. Omit type to keep the guide's category, or use an existing category index.").arg(type));
            }
            const int duration = args.contains(QStringLiteral("duration_frames")) ? args.value(QStringLiteral("duration_frames")).toInt() : guide.duration().frames(fps);
            if (duration < 0) {
                return ToolResult::error(QStringLiteral("duration_frames must be >= 0 (0 = point guide)."));
            }
            out.insert(QStringLiteral("guide_before"), guideJson(guide, fps));
            out.insert(QStringLiteral("replaces_existing"), to != from && model->hasMarker(to));
            if (!dryRun && !model->editMarker(GenTime(from, fps), GenTime(to, fps), comment, type, GenTime(duration, fps))) {
                return ToolResult::error(QStringLiteral("The guide model refused to move the guide from frame %1 to %2. Re-list guides and retry.").arg(from).arg(to));
            }
            out.insert(QStringLiteral("guide"), guideJson(CommentedTime(GenTime(to, fps), comment, type, GenTime(duration, fps)), fps));
            return ToolResult::ok(out);
        }

        return ToolResult::error(QStringLiteral("Unknown action '%1'. Use one of: list, add, remove, move.").arg(action));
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

} // namespace

void registerTrackWriteTools(ToolRegistry &registry)
{
    {
        QJsonObject properties;
        properties.insert(QStringLiteral("action"),
                          enumProp({QStringLiteral("add"), QStringLiteral("remove"), QStringLiteral("rename"), QStringLiteral("set_locked"),
                                    QStringLiteral("set_muted"), QStringLiteral("set_hidden"), QStringLiteral("move")},
                                   QStringLiteral("add: create a track (kind, optional position/name). remove: delete track and its clips (destructive, needs confirm_token from a first call). "
                                                  "rename/set_locked/set_muted/set_hidden/move act on track_id.")));
        properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
        properties.insert(QStringLiteral("track_id"), prop(QStringLiteral("string"), QStringLiteral("track:<uuid> or track:<session id> from timeline_get. Required except for add.")));
        properties.insert(QStringLiteral("kind"), enumProp({QStringLiteral("video"), QStringLiteral("audio")}, QStringLiteral("Track kind for add.")));
        QJsonObject position = prop(QStringLiteral("integer"), QStringLiteral("Insert position 0..track count for add; omit to append at the end."));
        position.insert(QStringLiteral("minimum"), 0);
        properties.insert(QStringLiteral("position"), position);
        properties.insert(QStringLiteral("name"), prop(QStringLiteral("string"), QStringLiteral("Track name for add/rename (empty clears).")));
        properties.insert(QStringLiteral("locked"), prop(QStringLiteral("boolean"), QStringLiteral("For set_locked.")));
        properties.insert(QStringLiteral("muted"), prop(QStringLiteral("boolean"), QStringLiteral("For set_muted (audio).")));
        properties.insert(QStringLiteral("hidden"), prop(QStringLiteral("boolean"), QStringLiteral("For set_hidden (video).")));
        properties.insert(QStringLiteral("direction"), enumProp({QStringLiteral("up"), QStringLiteral("down")}, QStringLiteral("For move: one step within the same track kind.")));
        ToolDef def;
        def.name = QStringLiteral("track_edit");
        def.title = QStringLiteral("Edit tracks");
        def.description = QStringLiteral("Add/remove/rename/lock/mute/hide/reorder timeline tracks. One undo step per call; dry_run previews without mutating. "
                                         "Removing a track deletes its clips and needs confirm_token from a first call without one.");
        def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
        def.annotations.insert(QStringLiteral("readOnlyHint"), false);
        def.annotations.insert(QStringLiteral("destructiveHint"), true);
        def.handler = [](const QJsonObject &args) { return trackEdit(args); };
        registry.addTool(def);
    }
    {
        QJsonObject properties;
        properties.insert(QStringLiteral("action"),
                          enumProp({QStringLiteral("list"), QStringLiteral("add"), QStringLiteral("remove"), QStringLiteral("move")},
                                   QStringLiteral("list: read guides (paginated). add: frame + optional comment/type/duration_frames (range guide). "
                                                  "remove: frame. move: from_frame -> to_frame, preserving comment/type/duration unless overridden.")));
        properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
        QJsonObject frame = prop(QStringLiteral("integer"), QStringLiteral("Guide position in frames (>= 0) for add/remove."));
        frame.insert(QStringLiteral("minimum"), 0);
        properties.insert(QStringLiteral("frame"), frame);
        QJsonObject from = prop(QStringLiteral("integer"), QStringLiteral("Current guide frame for move."));
        from.insert(QStringLiteral("minimum"), 0);
        properties.insert(QStringLiteral("from_frame"), from);
        QJsonObject to = prop(QStringLiteral("integer"), QStringLiteral("New guide frame for move."));
        to.insert(QStringLiteral("minimum"), 0);
        properties.insert(QStringLiteral("to_frame"), to);
        properties.insert(QStringLiteral("comment"), prop(QStringLiteral("string"), QStringLiteral("Guide comment text.")));
        properties.insert(QStringLiteral("type"), prop(QStringLiteral("integer"), QStringLiteral("Guide category/type index; omit for the project default.")));
        QJsonObject duration = prop(QStringLiteral("integer"), QStringLiteral("Range-guide length in frames; 0 or omit for a point guide."));
        duration.insert(QStringLiteral("minimum"), 0);
        properties.insert(QStringLiteral("duration_frames"), duration);
        QJsonObject limit = prop(QStringLiteral("integer"), QStringLiteral("Page size for list (1..1000, default 200)."));
        limit.insert(QStringLiteral("minimum"), 1);
        limit.insert(QStringLiteral("maximum"), 1000);
        properties.insert(QStringLiteral("limit"), limit);
        properties.insert(QStringLiteral("cursor"), prop(QStringLiteral("string"), QStringLiteral("next_cursor from the previous list response.")));
        ToolDef def;
        def.name = QStringLiteral("guides");
        def.title = QStringLiteral("Timeline guides");
        def.description = QStringLiteral("List/add/remove/move timeline guides (markers) by frame. Mutations are one undo step; dry_run previews. "
                                         "Adding or moving onto an occupied frame replaces that guide (reported as replaces_existing).");
        def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
        def.annotations.insert(QStringLiteral("readOnlyHint"), false);
        def.annotations.insert(QStringLiteral("destructiveHint"), false);
        def.handler = [](const QJsonObject &args) { return guides(args); };
        registry.addTool(def);
    }
}

} // namespace Mcp
