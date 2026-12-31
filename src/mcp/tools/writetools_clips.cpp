/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "writetools_clips.h"

#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "mcp/ids.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "timeline2/model/timelinefunctions.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "undohelper.hpp"

#include <KLocalizedString>

#include <QJsonArray>
#include <QJsonObject>
#include <QModelIndex>
#include <QString>
#include <QUuid>
#include <QUndoStack>

#include <algorithm>
#include <cmath>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// ------------------------------------------------------------- resolution

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QString error;
};

/** Same sequence resolution as the Phase 1 read tools (sequence_id
 *  optional, defaults to the active sequence), never loading anything. */
ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore->currentDoc();
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (project tool, action=open, or pass a .kdenlive file to `kdenlive --mcp <project>`), then retry.");
        return out;
    }
    QUuid uuid;
    const QString sequenceId = args.value(QStringLiteral("sequence_id")).toString().trimmed();
    if (!sequenceId.isEmpty()) {
        QString uuidText = sequenceId;
        if (uuidText.startsWith(QLatin1String("sequence:"))) {
            uuidText = uuidText.mid(9);
        }
        uuid = QUuid(uuidText);
        if (uuid.isNull()) {
            out.error = QStringLiteral("sequence_id '%1' is not a valid sequence id. Use sequence:<uuid> as returned by the sequences tool.").arg(sequenceId);
            return out;
        }
    } else {
        uuid = out.doc->activeUuid;
        if (uuid.isNull() && !out.doc->getTimelinesUuids().isEmpty()) {
            uuid = out.doc->getTimelinesUuids().first();
        }
    }
    if (uuid.isNull()) {
        out.error = QStringLiteral("The open project has no sequence yet. Create one with the sequences tool, then retry.");
        return out;
    }
    out.model = out.doc->getTimeline(uuid, true);
    if (!out.model) {
        out.error = QStringLiteral("Sequence %1 is not loaded in the open project. List sequences with the sequences tool and pass a loaded sequence_id, or omit it for the active sequence.")
                        .arg(uuid.toString(QUuid::WithoutBraces));
    }
    return out;
}

/** Per-batch resolution cache (timeline_batch only; nullptr for single
 *  ops). resolveId() on a persistent id scans every entity of that kind
 *  in every loaded sequence (ids.cpp), and persistentIdFor() re-scans
 *  plus refreshes the whole fingerprint map on every call, so a batch
 *  that touches the same clip/track/bin clip repeatedly paid that full
 *  scan per operation. Entries are revalidated with O(1) model lookups
 *  (isClip/isTrack/getClipByBinID) before use, so a clip removed by an
 *  earlier op in the batch still fails with the usual stale_id error.
 *  The cache lives for one batch call only: no cross-project staleness. */
struct IdCache {
    std::unordered_map<QString, int> clipIds;
    std::unordered_map<QString, int> trackIds;
    std::unordered_map<QString, QString> binIds;
    // (sessionId << 1) | mint -> display id; only persistent-backed
    // results are stored (a session-form fallback may become persistent
    // later in the same batch and must not be frozen).
    std::unordered_map<long long, QString> clipDisplayIds;
};

/** Resolve a clip id argument (clip:<uuid> persistent or clip:<session>)
 *  through ids.h and check the clip exists on this timeline. */
int resolveClip(const std::shared_ptr<TimelineItemModel> &model, const QJsonObject &args, const QString &key, QString &error, IdCache *cache = nullptr)
{
    const QString text = args.value(key).toString().trimmed();
    if (text.isEmpty()) {
        error = QStringLiteral("Missing %1. Pass a clip id as returned by timeline_get/clip_get (clip:<uuid> or clip:<session id>).").arg(key);
        return -1;
    }
    if (cache != nullptr) {
        const auto cached = cache->clipIds.find(text);
        if (cached != cache->clipIds.end()) {
            if (model->isClip(cached->second)) {
                return cached->second;
            }
            cache->clipIds.erase(cached); // removed earlier in the batch
        }
    }
    const auto resolved = resolveId(text);
    if (!resolved.has_value() || resolved->kind != QLatin1String("clip") || resolved->sessionId < 0) {
        error = QStringLiteral("stale_id: '%1' is not a known clip id in this session. Re-list the timeline with timeline_get and use a current clip id; persistent clip:<uuid> ids survive save/reopen, session ids do not.").arg(text);
        return -1;
    }
    if (!model->isClip(resolved->sessionId)) {
        error = QStringLiteral("Clip %1 does not exist on this sequence (it may have been removed, or belong to another sequence). Re-list with timeline_get.").arg(text);
        return -1;
    }
    if (cache != nullptr) {
        cache->clipIds[text] = resolved->sessionId;
    }
    return resolved->sessionId;
}

/** Resolve track_id (track:<session id> from timeline_get). */
int resolveTrack(const std::shared_ptr<TimelineItemModel> &model, const QJsonObject &args, const QString &key, QString &error, IdCache *cache = nullptr)
{
    const QString text = args.value(key).toString().trimmed();
    if (text.isEmpty()) {
        error = QStringLiteral("Missing %1. Pass a track id as returned by timeline_get (track:<id>).").arg(key);
        return -1;
    }
    int trackId = -1;
    if (cache != nullptr) {
        const auto cached = cache->trackIds.find(text);
        if (cached != cache->trackIds.end() && model->isTrack(cached->second)) {
            trackId = cached->second;
        }
    }
    if (trackId < 0) {
        const auto resolved = resolveId(text);
        if (!resolved.has_value() || resolved->kind != QLatin1String("track") || resolved->sessionId < 0 || !model->isTrack(resolved->sessionId)) {
            error = QStringLiteral("'%1' is not a track on this sequence. Re-list with timeline_get and use a current track:<id>.").arg(text);
            return -1;
        }
        trackId = resolved->sessionId;
        if (cache != nullptr) {
            cache->trackIds[text] = trackId;
        }
    }
    if (model->trackIsLocked(trackId)) {
        error = QStringLiteral("Track %1 is locked. Unlock it first (track_edit) or choose another track.").arg(text);
        return -1;
    }
    return trackId;
}

QString clipIdJson(int sessionId, bool mint, IdCache *cache = nullptr)
{
    // mint and non-mint results are cached separately: persistentIdFor
    // may re-mint a duplicated UUID where existingPersistentId would
    // return the shared one, so one must never answer for the other.
    const long long key = (static_cast<long long>(sessionId) << 1) | (mint ? 1 : 0);
    if (cache != nullptr) {
        const auto cached = cache->clipDisplayIds.find(key);
        if (cached != cache->clipDisplayIds.end()) {
            return cached->second;
        }
    }
    // Persistent id when we may mint (real mutation) or one already
    // exists; dry runs never mint (reading must not mutate).
    const QString persistent = mint ? persistentIdFor(QStringLiteral("clip"), sessionId)
                                    : existingPersistentId(QStringLiteral("clip"), sessionId);
    QString result;
    if (!persistent.isEmpty()) {
        result = persistent.startsWith(QLatin1String("clip:")) ? persistent
                                                               : QString(QLatin1String("clip:") + persistent);
        if (cache != nullptr) {
            cache->clipDisplayIds[key] = result;
        }
    } else {
        result = QString(QLatin1String("clip:") + QString::number(sessionId));
    }
    return result;
}

// Frames are int in the model; INT_MAX positions overflow pos+playtime
// arithmetic in trim/split/insert. 100M frames is ~46 days at 25fps.
constexpr int kMaxFrame = 100000000;

bool frameInRange(int frame)
{
    return frame >= 0 && frame <= kMaxFrame;
}

QJsonObject clipSummary(const std::shared_ptr<TimelineItemModel> &model, int clipId, bool mint, IdCache *cache = nullptr)
{
    QJsonObject out;
    out.insert(QStringLiteral("clip_id"), clipIdJson(clipId, mint, cache));
    out.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(model->getClipTrackId(clipId))));
    out.insert(QStringLiteral("start_frame"), model->getClipPosition(clipId));
    out.insert(QStringLiteral("duration_frames"), model->getClipPlaytime(clipId));
    const auto inOut = model->getClipInOut(clipId);
    out.insert(QStringLiteral("in_frame"), inOut.first);
    out.insert(QStringLiteral("out_frame"), inOut.second);
    return out;
}

void collectTrackClipIds(const std::shared_ptr<TimelineItemModel> &model, const QModelIndex &trackIndex, std::unordered_set<int> &ids)
{
    const int items = model->rowCount(trackIndex);
    for (int i = 0; i < items; ++i) {
        const int id = model->data(model->index(i, 0, trackIndex), TimelineModel::ItemIdRole).toInt();
        if (model->isClip(id)) {
            ids.insert(id);
        }
    }
}

/** All clip session ids currently on the timeline (for split diffs). */
std::unordered_set<int> allClipIds(const std::shared_ptr<TimelineItemModel> &model)
{
    std::unordered_set<int> ids;
    const int tracks = model->rowCount();
    int items = 0;
    for (int row = 0; row < tracks; ++row) {
        items += model->rowCount(model->index(row, 0));
    }
    ids.reserve(static_cast<size_t>(items)); // upper bound; avoids rehashing
    for (int row = 0; row < tracks; ++row) {
        collectTrackClipIds(model, model->index(row, 0), ids);
    }
    return ids;
}

/** Clip session ids on the given tracks only (single-clip split diff:
 *  requestClipCut only splits group elements, which live on these
 *  tracks, so scanning every track of a large timeline is waste). */
std::unordered_set<int> clipIdsOnTracks(const std::shared_ptr<TimelineItemModel> &model, const std::vector<int> &trackIds)
{
    std::unordered_set<int> ids;
    int clips = 0;
    for (int trackId : trackIds) {
        clips += model->getTrackClipsCount(trackId);
    }
    ids.reserve(static_cast<size_t>(clips));
    for (int trackId : trackIds) {
        collectTrackClipIds(model, model->makeTrackIndexFromID(trackId), ids);
    }
    return ids;
}

/** Clip starting exactly at frame on the track, or -1. The only caller
 *  (roll) requires exact adjacency and rejected anything else, so the
 *  previous scan of every clip on every track (plus a locked hash
 *  lookup per clip) collapses to the model's per-track start lookup. */
int adjacentClipOnTrack(const std::shared_ptr<TimelineItemModel> &model, int trackId, int frame)
{
    return model->getClipByStartPosition(trackId, frame);
}

// ------------------------------------------------------------ operations
// Each exec* validates fully before mutating; with dryRun=true it only
// validates and describes. Returns false + actionable error on failure;
// a false return mid-mutation makes runMutation roll the macro back.

bool execInsert(const ResolvedTimeline &tl, const QJsonObject &args, bool dryRun, QJsonObject &out, QString &error, IdCache *cache)
{
    const QString binText = args.value(QStringLiteral("bin_id")).toString().trimmed();
    if (binText.isEmpty()) {
        error = QStringLiteral("Missing bin_id. Pass a bin clip id as returned by bin_list (bin:<uuid>).");
        return false;
    }
    QString binClipId;
    if (cache != nullptr) {
        // getBinClipIdByUuid() rebuilds the recursive child-clip list
        // and linear-scans it; a batch inserting the same bin clip
        // repeatedly should pay that once. getClipByBinID() is a hash
        // lookup and revalidates the cached mapping.
        const auto cached = cache->binIds.find(binText);
        if (cached != cache->binIds.end() && pCore->projectItemModel()->getClipByBinID(cached->second)) {
            binClipId = cached->second;
        }
    }
    if (binClipId.isEmpty()) {
        if (binText.startsWith(QLatin1String("bin:"))) {
            // getControlUuid() is braced ("{uuid}"); ids we expose are not.
            QString uuid = binText.mid(4);
            if (!uuid.startsWith(QLatin1Char('{'))) {
                uuid = QLatin1Char('{') + uuid + QLatin1Char('}');
            }
            binClipId = pCore->projectItemModel()->getBinClipIdByUuid(uuid);
        } else {
            binClipId = binText; // numeric bin id, as the model uses internally
        }
    }
    if (binClipId.isEmpty() || !pCore->projectItemModel()->getClipByBinID(binClipId)) {
        error = QStringLiteral("Bin clip '%1' not found. List the bin with bin_list and use a current bin:<uuid> id (import media first with bin_import if needed).").arg(binText);
        return false;
    }
    if (cache != nullptr) {
        cache->binIds[binText] = binClipId;
    }
    const int trackId = resolveTrack(tl.model, args, QStringLiteral("track_id"), error, cache);
    if (trackId < 0) {
        return false;
    }
    const QString mode = args.value(QStringLiteral("mode")).toString(QStringLiteral("overwrite"));
    int position = args.value(QStringLiteral("frame")).toInt(-1);
    if (mode == QLatin1String("append")) {
        position = tl.model->duration();
    }
    if (!frameInRange(position)) {
        error = QStringLiteral("Missing/invalid frame: pass the target start frame (0..%1), or mode=append to place at the end of the timeline.").arg(kMaxFrame);
        return false;
    }
    const int inFrame = args.value(QStringLiteral("in_frame")).toInt(-1);
    const int outFrame = args.value(QStringLiteral("out_frame")).toInt(-1);
    if ((inFrame >= 0 && !frameInRange(inFrame)) || (outFrame >= 0 && !frameInRange(outFrame))) {
        error = QStringLiteral("in_frame/out_frame must be within 0..%1.").arg(kMaxFrame);
        return false;
    }
    if ((inFrame < 0) != (outFrame < 0) || (inFrame >= 0 && outFrame < inFrame)) {
        error = QStringLiteral("in_frame/out_frame must be given together with out_frame >= in_frame (source frames of the bin clip), or both omitted for the whole clip.");
        return false;
    }
    out.insert(QStringLiteral("bin_id"), binText);
    out.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(trackId)));
    out.insert(QStringLiteral("start_frame"), position);
    out.insert(QStringLiteral("mode"), mode);
    if (dryRun) {
        out.insert(QStringLiteral("would_insert"), true);
        return true;
    }
    const TimelineMode::EditMode previousMode = tl.model->editMode();
    tl.model->setEditMode(mode == QLatin1String("insert") ? TimelineMode::InsertEdit
                          : mode == QLatin1String("overwrite") ? TimelineMode::OverwriteEdit
                                                                : TimelineMode::NormalEdit);
    int newId = -1;
    const bool ok = tl.model->requestClipInsertion(binClipId, trackId, position, newId, true, false, false);
    tl.model->setEditMode(previousMode);
    if (!ok || newId < 0) {
        error = QStringLiteral("Insertion failed at frame %1 on that track (overlap with locked/mixed content, or the bin clip has no stream for this track type). Try another frame/track, or mode=insert to ripple existing clips right.").arg(position);
        return false;
    }
    if (inFrame >= 0) {
        // Subclip zone: slip the source window, then trim the tail.
        if (inFrame > 0 && tl.model->requestClipSlip(newId, inFrame, true, false) == 0) {
            error = QStringLiteral("Inserted, but could not slip to in_frame %1 (outside the source?). The whole operation was rolled back.").arg(inFrame);
            return false;
        }
        const int wanted = int(qint64(outFrame) - inFrame + 1);
        if (tl.model->requestItemResize(newId, wanted, true, true, -1, false) < 0) {
            error = QStringLiteral("Inserted, but could not trim to out_frame %1. The whole operation was rolled back.").arg(outFrame);
            return false;
        }
    }
    out = clipSummary(tl.model, newId, true, cache);
    out.insert(QStringLiteral("mode"), mode);
    return true;
}

bool execMove(const ResolvedTimeline &tl, const QJsonObject &args, bool dryRun, QJsonObject &out, QString &error, IdCache *cache)
{
    const int clipId = resolveClip(tl.model, args, QStringLiteral("clip_id"), error, cache);
    if (clipId < 0) {
        return false;
    }
    const int trackId = args.contains(QStringLiteral("track_id")) ? resolveTrack(tl.model, args, QStringLiteral("track_id"), error, cache)
                                                                    : tl.model->getClipTrackId(clipId);
    if (trackId < 0) {
        return false;
    }
    const int position = args.value(QStringLiteral("frame")).toInt(-1);
    if (!frameInRange(position)) {
        error = QStringLiteral("Missing/invalid frame: pass the target start frame (0..%1).").arg(kMaxFrame);
        return false;
    }
    const QString mode = args.value(QStringLiteral("mode")).toString(QStringLiteral("normal"));
    out = clipSummary(tl.model, clipId, false, cache);
    out.insert(QStringLiteral("to_track_id"), QString(QLatin1String("track:") + QString::number(trackId)));
    out.insert(QStringLiteral("to_frame"), position);
    out.insert(QStringLiteral("mode"), mode);
    if (dryRun) {
        out.insert(QStringLiteral("would_move"), true);
        return true;
    }
    const TimelineMode::EditMode previousMode = tl.model->editMode();
    tl.model->setEditMode(mode == QLatin1String("insert") ? TimelineMode::InsertEdit
                          : mode == QLatin1String("overwrite") ? TimelineMode::OverwriteEdit
                                                                : TimelineMode::NormalEdit);
    // Group/mirror A/V move together: requestClipMove defers to group move.
    const bool ok = tl.model->requestClipMove(clipId, trackId, position, true, true, true);
    tl.model->setEditMode(previousMode);
    if (!ok) {
        error = QStringLiteral("Move failed: the clip (or its A/V partner) does not fit at frame %1 on that track. Pick a free span (timeline_get shows occupancy), or mode=insert/overwrite.").arg(position);
        return false;
    }
    out = clipSummary(tl.model, clipId, true, cache);
    out.insert(QStringLiteral("mode"), mode);
    return true;
}

bool execTrim(const ResolvedTimeline &tl, const QJsonObject &args, bool dryRun, QJsonObject &out, QString &error, IdCache *cache)
{
    const int clipId = resolveClip(tl.model, args, QStringLiteral("clip_id"), error, cache);
    if (clipId < 0) {
        return false;
    }
    const QString mode = args.value(QStringLiteral("mode")).toString(QStringLiteral("trim_out"));
    const int pos = tl.model->getClipPosition(clipId);
    const int playtime = tl.model->getClipPlaytime(clipId);
    out = clipSummary(tl.model, clipId, false, cache);
    out.insert(QStringLiteral("mode"), mode);

    if (mode == QLatin1String("slip")) {
        const int offset = args.value(QStringLiteral("offset_frames")).toInt(0);
        if (offset > kMaxFrame || offset < -kMaxFrame) {
            error = QStringLiteral("offset_frames must be within +/-%1.").arg(kMaxFrame);
            return false;
        }
        if (offset == 0) {
            error = QStringLiteral("slip needs a non-zero offset_frames (source window shift, position/duration unchanged).");
            return false;
        }
        if (dryRun) {
            out.insert(QStringLiteral("would_slip_by"), offset);
            return true;
        }
        if (tl.model->requestClipSlip(clipId, offset, true, false) == 0) {
            error = QStringLiteral("Slip of %1 frames failed: not enough source handle on that side. Reduce |offset_frames|.").arg(offset);
            return false;
        }
        out = clipSummary(tl.model, clipId, true, cache);
        out.insert(QStringLiteral("mode"), mode);
        return true;
    }

    const int frame = args.value(QStringLiteral("frame")).toInt(-1);
    if (!frameInRange(frame)) {
        error = QStringLiteral("Missing/invalid frame: pass the new edge frame (0..%2) for mode=%1.").arg(mode).arg(kMaxFrame);
        return false;
    }
    const bool right = mode != QLatin1String("trim_in") && mode != QLatin1String("ripple_in");
    const bool ripple = mode.startsWith(QLatin1String("ripple"));
    const int newSize = right ? (frame - pos) : ((pos + playtime) - frame);
    if (newSize < 1) {
        error = QStringLiteral("frame %1 would make the clip %2 frames long. The %3 edge must stay inside the clip span [%4, %5).")
                    .arg(frame).arg(newSize).arg(right ? QStringLiteral("right") : QStringLiteral("left")).arg(pos).arg(pos + playtime);
        return false;
    }
    int rollPartner = -1;
    if (mode == QLatin1String("roll")) {
        rollPartner = adjacentClipOnTrack(tl.model, tl.model->getClipTrackId(clipId), pos + playtime);
        if (rollPartner < 0 || tl.model->getClipPosition(rollPartner) != pos + playtime) {
            error = QStringLiteral("roll needs a clip directly adjacent after this one on the same track; none found. Use trim_out instead.");
            return false;
        }
        const int partnerSize = tl.model->getClipPlaytime(rollPartner) - (frame - (pos + playtime));
        if (partnerSize < 1) {
            error = QStringLiteral("Rolling to frame %1 would crush the next clip. Choose a frame before %2.").arg(frame).arg(pos + playtime + tl.model->getClipPlaytime(rollPartner));
            return false;
        }
    }
    if (dryRun) {
        out.insert(QStringLiteral("would_resize_to_frames"), newSize);
        return true;
    }
    int reached = -1;
    if (ripple) {
        reached = tl.model->requestItemRippleResize(tl.model, clipId, newSize, right, true, false, -1, false);
    } else {
        reached = tl.model->requestItemResize(clipId, newSize, right, true, -1, false);
    }
    if (reached < 0) {
        error = QStringLiteral("Trim failed (source handle exhausted or neighbor in the way). For trim_in you cannot extend before the source start; for trim_out not past the source end.");
        return false;
    }
    if (mode == QLatin1String("roll")) {
        const int partnerSize = tl.model->getClipPlaytime(rollPartner) - (tl.model->getClipPosition(clipId) + tl.model->getClipPlaytime(clipId) - tl.model->getClipPosition(rollPartner));
        if (tl.model->requestItemResize(rollPartner, partnerSize, false, true, -1, false) < 0) {
            error = QStringLiteral("Roll: first edge moved but the partner clip could not follow; the whole operation was rolled back.");
            return false;
        }
        out.insert(QStringLiteral("roll_partner"), clipSummary(tl.model, rollPartner, true, cache));
    }
    QJsonObject summary = clipSummary(tl.model, clipId, true, cache);
    for (auto it = out.begin(); it != out.end(); ++it) {
        if (!summary.contains(it.key())) {
            summary.insert(it.key(), it.value());
        }
    }
    out = summary;
    return true;
}

bool execSplit(const ResolvedTimeline &tl, const QJsonObject &args, bool dryRun, QJsonObject &out, QString &error, IdCache *cache)
{
    const int frame = args.value(QStringLiteral("frame")).toInt(-1);
    if (frame < 1 || frame > kMaxFrame) {
        error = QStringLiteral("Missing/invalid frame: pass the split frame (> 0). To split at the playhead, read it from app_status/project and pass it explicitly.");
        return false;
    }
    const bool allTracks = args.value(QStringLiteral("all_tracks")).toBool(false);
    int clipId = -1;
    if (!allTracks) {
        clipId = resolveClip(tl.model, args, QStringLiteral("clip_id"), error, cache);
        if (clipId < 0) {
            return false;
        }
        const int pos = tl.model->getClipPosition(clipId);
        const int playtime = tl.model->getClipPlaytime(clipId);
        if (frame <= pos || frame >= pos + playtime) {
            error = QStringLiteral("Split frame %1 is outside the clip span (%2, %3) exclusive. Pick a frame strictly inside the clip.").arg(frame).arg(pos).arg(pos + playtime);
            return false;
        }
    }
    out.insert(QStringLiteral("frame"), frame);
    out.insert(QStringLiteral("all_tracks"), allTracks);
    if (dryRun) {
        out.insert(QStringLiteral("would_split"), true);
        return true;
    }
    // Single-clip cut: only group elements split, on their own tracks.
    // Restrict the before/after diff to those tracks instead of
    // scanning every item of the timeline twice. all_tracks (or a
    // clip with no resolvable track) keeps the full scan.
    std::vector<int> splitTracks;
    if (!allTracks) {
        for (int cid : tl.model->getGroupElements(clipId)) {
            if (!tl.model->isClip(cid)) {
                continue;
            }
            const int tid = tl.model->getClipTrackId(cid);
            if (tid >= 0 && tl.model->isTrack(tid)) {
                splitTracks.push_back(tid);
            }
        }
        std::sort(splitTracks.begin(), splitTracks.end());
        splitTracks.erase(std::unique(splitTracks.begin(), splitTracks.end()), splitTracks.end());
    }
    const std::unordered_set<int> before = splitTracks.empty() ? allClipIds(tl.model) : clipIdsOnTracks(tl.model, splitTracks);
    const bool ok = allTracks ? TimelineFunctions::requestClipCutAll(tl.model, frame)
                              : TimelineFunctions::requestClipCut(tl.model, clipId, frame);
    if (!ok) {
        error = QStringLiteral("Split at frame %1 failed (no clip spans that frame, or a locked track is involved).").arg(frame);
        return false;
    }
    QJsonArray created;
    for (int id : (splitTracks.empty() ? allClipIds(tl.model) : clipIdsOnTracks(tl.model, splitTracks))) {
        if (before.count(id) == 0) {
            created.append(clipSummary(tl.model, id, true, cache));
        }
    }
    out.insert(QStringLiteral("created_clips"), created);
    if (clipId >= 0 && tl.model->isClip(clipId)) {
        out.insert(QStringLiteral("clip"), clipSummary(tl.model, clipId, true, cache));
    }
    return true;
}

bool execRemove(const ResolvedTimeline &tl, const QJsonObject &args, bool dryRun, QJsonObject &out, QString &error, IdCache *cache)
{
    const int clipId = resolveClip(tl.model, args, QStringLiteral("clip_id"), error, cache);
    if (clipId < 0) {
        return false;
    }
    const QString mode = args.value(QStringLiteral("mode")).toString(QStringLiteral("lift"));
    out = clipSummary(tl.model, clipId, false, cache);
    out.insert(QStringLiteral("mode"), mode);
    out.insert(QStringLiteral("effect"), mode == QLatin1String("extract")
                                             ? QStringLiteral("clip removed and the gap closed (later clips ripple left)")
                                             : QStringLiteral("clip removed, gap left in place"));
    if (dryRun) {
        out.insert(QStringLiteral("would_remove"), true);
        return true;
    }
    bool ok = false;
    if (mode == QLatin1String("extract")) {
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        ok = tl.model->requestClipExtractAndDeletion(clipId, undo, redo);
        if (ok) {
            pCore->pushUndo(undo, redo, i18n("Extract clip"));
        }
    } else {
        ok = tl.model->requestItemDeletion(clipId, true);
    }
    if (!ok) {
        error = QStringLiteral("Remove failed (locked track or group constraints). Unlock the track or remove the whole group.");
        return false;
    }
    out.insert(QStringLiteral("removed"), true);
    return true;
}

bool execEdit(const ResolvedTimeline &tl, const QJsonObject &args, bool dryRun, QJsonObject &out, QString &error, IdCache *cache)
{
    const int clipId = resolveClip(tl.model, args, QStringLiteral("clip_id"), error, cache);
    if (clipId < 0) {
        return false;
    }
    const bool hasSpeed = args.contains(QStringLiteral("speed"));
    const bool hasEnabled = args.contains(QStringLiteral("enabled"));
    if (!hasSpeed && !hasEnabled) {
        error = QStringLiteral("Nothing to edit: pass speed (e.g. 0.5, 2.0) and/or enabled (true/false).");
        return false;
    }
    const double speed = args.value(QStringLiteral("speed")).toDouble(1.0);
    if (hasSpeed && (speed == 0.0 || speed < -100.0 || speed > 100.0)) {
        error = QStringLiteral("speed must be non-zero within [-100, 100] (negative = reverse). Got %1.").arg(speed);
        return false;
    }
    out = clipSummary(tl.model, clipId, false, cache);
    if (hasSpeed) {
        out.insert(QStringLiteral("speed"), speed);
    }
    if (hasEnabled) {
        out.insert(QStringLiteral("enabled"), args.value(QStringLiteral("enabled")).toBool());
    }
    if (dryRun) {
        out.insert(QStringLiteral("would_edit"), true);
        return true;
    }
    if (hasSpeed) {
        const bool pitch = args.value(QStringLiteral("pitch_compensate")).toBool(false);
        const bool changeDuration = args.value(QStringLiteral("change_duration")).toBool(true);
        if (!tl.model->requestClipTimeWarp(clipId, speed, pitch, changeDuration)) {
            error = QStringLiteral("Speed change to %1 failed (clip may have time remap active, or no room to change duration). Try change_duration=false.").arg(speed);
            return false;
        }
    }
    if (hasEnabled) {
        const bool enabled = args.value(QStringLiteral("enabled")).toBool();
        // Returns false when already in that state: not an error.
        TimelineFunctions::setClipsEnabled(tl.model, {clipId}, enabled);
    }
    QJsonObject summary = clipSummary(tl.model, clipId, true, cache);
    for (auto it = out.begin(); it != out.end(); ++it) {
        if (!summary.contains(it.key())) {
            summary.insert(it.key(), it.value());
        }
    }
    out = summary;
    return true;
}

using ExecFn = bool (*)(const ResolvedTimeline &, const QJsonObject &, bool, QJsonObject &, QString &, IdCache *);

ExecFn execForOp(const QString &op)
{
    if (op == QLatin1String("clip_insert")) return &execInsert;
    if (op == QLatin1String("clip_move")) return &execMove;
    if (op == QLatin1String("clip_trim")) return &execTrim;
    if (op == QLatin1String("clip_split")) return &execSplit;
    if (op == QLatin1String("clip_remove")) return &execRemove;
    if (op == QLatin1String("clip_edit")) return &execEdit;
    return nullptr;
}

ToolResult runOp(const QString &op, const QJsonObject &args)
{
    return runMutation(op, args, [op, args](bool dryRun) -> ToolResult {
        const ResolvedTimeline tl = resolveTimeline(args);
        if (!tl.model) {
            return ToolResult::error(tl.error);
        }
        QJsonObject out;
        QString error;
        if (!execForOp(op)(tl, args, dryRun, out, error, nullptr)) {
            return ToolResult::error(error, out);
        }
        return ToolResult::ok(out);
    });
}

/** Destructive gate: first call without confirm_token returns the token
 *  plus a summary instead of mutating (permissions.h flow). */
std::optional<ToolResult> confirmGate(const QString &tool, const QJsonObject &args, const QJsonObject &summary)
{
    if (!args.value(QStringLiteral("confirm_token")).toString().isEmpty()) {
        return std::nullopt; // token present: runMutation/A7 validates it
    }
    if (args.value(QStringLiteral("dry_run")).toBool(false)) {
        return std::nullopt; // dry runs never need confirmation
    }
    QJsonObject out = summary;
    out.insert(QStringLiteral("requires_confirmation"), true);
    out.insert(QStringLiteral("confirm_token"), issueBoundConfirmToken(tool, args, summary));
    out.insert(QStringLiteral("hint"), QStringLiteral("Nothing was changed. Repeat the same call with this confirm_token to execute."));
    return ToolResult::ok(out);
}

// --------------------------------------------------------------- schemas

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject enumProp(const QStringList &values, const QString &description)
{
    QJsonObject p = prop(QStringLiteral("string"), description);
    QJsonArray arr;
    for (const QString &v : values) {
        arr.append(v);
    }
    p.insert(QStringLiteral("enum"), arr);
    return p;
}

QJsonObject frameProp(const QString &description)
{
    QJsonObject p = prop(QStringLiteral("integer"), description);
    p.insert(QStringLiteral("minimum"), 0);
    p.insert(QStringLiteral("maximum"), kMaxFrame);
    return p;
}

void addCommon(QJsonObject &props)
{
    props.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("Sequence to edit (sequence:<uuid>); omit for the active sequence.")));
}

ToolDef makeTool(const QString &name, const QString &title, const QString &description, QJsonObject props, QJsonArray required,
                 std::function<ToolResult(const QJsonObject &)> handler)
{
    addCommon(props);
    ToolDef def;
    def.name = name;
    def.title = title;
    def.description = description;
    def.inputSchema = mutationArgsSchema(props, required);
    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false);
    annotations.insert(QStringLiteral("destructiveHint"), name == QLatin1String("clip_remove"));
    def.annotations = annotations;
    def.handler = std::move(handler);
    return def;
}

} // namespace

void registerClipWriteTools(ToolRegistry &registry)
{
    {
        QJsonObject props;
        props.insert(QStringLiteral("bin_id"), prop(QStringLiteral("string"), QStringLiteral("Bin clip to insert (bin:<uuid> from bin_list).")));
        props.insert(QStringLiteral("track_id"), prop(QStringLiteral("string"), QStringLiteral("Target track (track:<id> from timeline_get). A/V clips mirror onto the paired track automatically.")));
        props.insert(QStringLiteral("frame"), frameProp(QStringLiteral("Start frame on the timeline. Required unless mode=append.")));
        props.insert(QStringLiteral("mode"), enumProp({QStringLiteral("overwrite"), QStringLiteral("insert"), QStringLiteral("append")},
                                                       QStringLiteral("overwrite: replace whatever is under the clip. insert: ripple existing clips right. append: place at the end of the timeline (frame ignored). Default overwrite.")));
        props.insert(QStringLiteral("in_frame"), frameProp(QStringLiteral("Subclip source in-point (with out_frame).")));
        props.insert(QStringLiteral("out_frame"), frameProp(QStringLiteral("Subclip source out-point, inclusive (with in_frame).")));
        registry.addTool(makeTool(QStringLiteral("clip_insert"), QStringLiteral("Insert clip"),
                                  QStringLiteral("Insert a bin clip onto the timeline at a frame. One undo step; dry_run validates without inserting. Returns the new clip_id."),
                                  props, {QStringLiteral("bin_id"), QStringLiteral("track_id")},
                                  [](const QJsonObject &args) { return runOp(QStringLiteral("clip_insert"), args); }));
    }
    {
        QJsonObject props;
        props.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("Clip to move (clip:<uuid> or clip:<session id>). A/V group moves together.")));
        props.insert(QStringLiteral("track_id"), prop(QStringLiteral("string"), QStringLiteral("Target track (track:<id>); omit to stay on the current track.")));
        props.insert(QStringLiteral("frame"), frameProp(QStringLiteral("New start frame.")));
        props.insert(QStringLiteral("mode"), enumProp({QStringLiteral("normal"), QStringLiteral("insert"), QStringLiteral("overwrite")},
                                                       QStringLiteral("normal: must fit in free space. insert: ripple right. overwrite: replace under it. Default normal.")));
        registry.addTool(makeTool(QStringLiteral("clip_move"), QStringLiteral("Move clip"),
                                  QStringLiteral("Move a clip to a frame/track. One undo step."),
                                  props, {QStringLiteral("clip_id"), QStringLiteral("frame")},
                                  [](const QJsonObject &args) { return runOp(QStringLiteral("clip_move"), args); }));
    }
    {
        QJsonObject props;
        props.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("Clip to trim.")));
        props.insert(QStringLiteral("mode"), enumProp({QStringLiteral("trim_in"), QStringLiteral("trim_out"), QStringLiteral("ripple_in"), QStringLiteral("ripple_out"),
                                                        QStringLiteral("roll"), QStringLiteral("slip")},
                                                       QStringLiteral("trim_in/trim_out: move that edge to frame. ripple_*: same, shifting later clips. roll: move the edit point with the adjacent next clip. slip: shift source window by offset_frames. Default trim_out.")));
        props.insert(QStringLiteral("frame"), frameProp(QStringLiteral("New edge frame (all modes except slip).")));
        props.insert(QStringLiteral("offset_frames"), prop(QStringLiteral("integer"), QStringLiteral("Slip offset in frames (mode=slip only).")));
        registry.addTool(makeTool(QStringLiteral("clip_trim"), QStringLiteral("Trim clip"),
                                  QStringLiteral("Trim/roll/ripple/slip a clip edge. One undo step."),
                                  props, {QStringLiteral("clip_id")},
                                  [](const QJsonObject &args) { return runOp(QStringLiteral("clip_trim"), args); }));
    }
    {
        QJsonObject props;
        props.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("Clip to split (required unless all_tracks). Group partners split too.")));
        props.insert(QStringLiteral("frame"), frameProp(QStringLiteral("Split frame, strictly inside the clip.")));
        props.insert(QStringLiteral("all_tracks"), prop(QStringLiteral("boolean"), QStringLiteral("Split every clip spanning frame, on all tracks. Default false.")));
        registry.addTool(makeTool(QStringLiteral("clip_split"), QStringLiteral("Split clip"),
                                  QStringLiteral("Split a clip at a frame. Returns created_clips with their new ids. One undo step."),
                                  props, {QStringLiteral("frame")},
                                  [](const QJsonObject &args) { return runOp(QStringLiteral("clip_split"), args); }));
    }
    {
        QJsonObject props;
        props.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("Clip to remove.")));
        props.insert(QStringLiteral("mode"), enumProp({QStringLiteral("lift"), QStringLiteral("extract")},
                                                       QStringLiteral("lift: remove, leave a gap. extract: remove and close the gap (ripple-delete). Default lift.")));
        registry.addTool(makeTool(QStringLiteral("clip_remove"), QStringLiteral("Remove clip"),
                                  QStringLiteral("Remove a clip from the timeline (bin clip is kept). Destructive: first call without confirm_token returns a token + summary and changes nothing; repeat with the token to execute."),
                                  props, {QStringLiteral("clip_id")},
                                  [](const QJsonObject &args) -> ToolResult {
                                      QJsonObject summary;
                                      summary.insert(QStringLiteral("clip_id"), args.value(QStringLiteral("clip_id")).toString());
                                      summary.insert(QStringLiteral("mode"), args.value(QStringLiteral("mode")).toString(QStringLiteral("lift")));
                                      if (const auto gate = confirmGate(QStringLiteral("clip_remove"), args, summary)) {
                                          return *gate;
                                      }
                                      return runOp(QStringLiteral("clip_remove"), args);
                                  }));
    }
    {
        QJsonObject props;
        props.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("Clip to edit.")));
        props.insert(QStringLiteral("speed"), prop(QStringLiteral("number"), QStringLiteral("Playback speed (1.0 normal, 0.5 half, 2.0 double, negative reverse).")));
        props.insert(QStringLiteral("pitch_compensate"), prop(QStringLiteral("boolean"), QStringLiteral("Pitch-compensate audio when changing speed. Default false.")));
        props.insert(QStringLiteral("change_duration"), prop(QStringLiteral("boolean"), QStringLiteral("Resize the clip to keep the same source range at the new speed. Default true.")));
        props.insert(QStringLiteral("enabled"), prop(QStringLiteral("boolean"), QStringLiteral("Enable/disable the clip on the timeline.")));
        registry.addTool(makeTool(QStringLiteral("clip_edit"), QStringLiteral("Edit clip"),
                                  QStringLiteral("Change clip speed and/or enabled state. One undo step."),
                                  props, {QStringLiteral("clip_id")},
                                  [](const QJsonObject &args) { return runOp(QStringLiteral("clip_edit"), args); }));
    }
    {
        QJsonObject props;
        QJsonObject opSchema;
        opSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
        opSchema.insert(QStringLiteral("description"),
                        QStringLiteral("One operation: {op: clip_insert|clip_move|clip_trim|clip_split|clip_remove|clip_edit, ...same arguments as that tool}. Ops run in order; later ops see earlier results (ids of clips created earlier in the batch are not known in advance — split/insert first in a separate call if you need their ids)."));
        QJsonObject ops = prop(QStringLiteral("array"), QStringLiteral("Operations to run atomically (max 100). All-or-nothing: any failure rolls the whole batch back; success is ONE undo step."));
        ops.insert(QStringLiteral("items"), opSchema);
        ops.insert(QStringLiteral("minItems"), 1);
        ops.insert(QStringLiteral("maxItems"), 100);
        props.insert(QStringLiteral("operations"), ops);
        registry.addTool(makeTool(QStringLiteral("timeline_batch"), QStringLiteral("Timeline batch"),
                                  QStringLiteral("Run a list of clip operations atomically as one undo step, with per-operation results. If the batch contains clip_remove, the confirm_token flow applies to the whole batch."),
                                  props, {QStringLiteral("operations")},
                                  [](const QJsonObject &args) -> ToolResult {
                                      const QJsonArray operations = args.value(QStringLiteral("operations")).toArray();
                                      bool hasRemove = false;
                                      for (const QJsonValue &v : operations) {
                                          if (v.toObject().value(QStringLiteral("op")).toString() == QLatin1String("clip_remove")) {
                                              hasRemove = true;
                                              break;
                                          }
                                      }
                                      if (hasRemove) {
                                          QJsonObject summary;
                                          summary.insert(QStringLiteral("operations"), operations.size());
                                          summary.insert(QStringLiteral("contains"), QStringLiteral("clip_remove"));
                                          if (const auto gate = confirmGate(QStringLiteral("timeline_batch"), args, summary)) {
                                              return *gate;
                                          }
                                      }
                                      return runMutation(QStringLiteral("timeline_batch"), args, [args, operations](bool dryRun) -> ToolResult {
                                          const ResolvedTimeline tl = resolveTimeline(args);
                                          if (!tl.model) {
                                              return ToolResult::error(tl.error);
                                          }
                                          QJsonArray results;
                                          IdCache cache; // shared across the batch; see IdCache
                                          for (int i = 0; i < operations.size(); ++i) {
                                              const QJsonObject opArgs = operations.at(i).toObject();
                                              const QString op = opArgs.value(QStringLiteral("op")).toString();
                                              const ExecFn exec = execForOp(op);
                                              if (exec == nullptr) {
                                                  return ToolResult::error(
                                                      QStringLiteral("Operation %1: unknown op '%2'. Valid: clip_insert, clip_move, clip_trim, clip_split, clip_remove, clip_edit. Nothing was applied (batch rolled back).")
                                                          .arg(i).arg(op));
                                              }
                                              // Batch ops bypass schema validation
                                              // (items schema is a bare object), so
                                              // reject non-integer / out-of-range
                                              // numerics here instead of letting
                                              // toInt() truncate 1.5 or 1e18.
                                              for (const char *field : {"frame", "in_frame", "out_frame", "offset_frames"}) {
                                                  const QJsonValue v = opArgs.value(QLatin1String(field));
                                                  if (!v.isUndefined()
                                                      && (!v.isDouble() || v.toDouble() != std::floor(v.toDouble())
                                                          || v.toDouble() < -kMaxFrame || v.toDouble() > kMaxFrame)) {
                                                      return ToolResult::error(
                                                          QStringLiteral("Operation %1 (%2): %3 must be an integer frame within +/-%4. Nothing was applied (batch rolled back).")
                                                              .arg(i).arg(op, QLatin1String(field)).arg(kMaxFrame));
                                                  }
                                              }
                                              if (opArgs.contains(QStringLiteral("speed"))) {
                                                  const QJsonValue v = opArgs.value(QStringLiteral("speed"));
                                                  if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                                                      return ToolResult::error(
                                                          QStringLiteral("Operation %1 (%2): speed must be a finite number. Nothing was applied (batch rolled back).").arg(i).arg(op));
                                                  }
                                              }
                                              QJsonObject opOut;
                                              QString error;
                                              // Dry-run validates each op against the
                                              // current state; ops depending on earlier
                                              // ops' effects may only fail for real.
                                              if (!exec(tl, opArgs, dryRun, opOut, error, &cache)) {
                                                  QJsonObject detail;
                                                  detail.insert(QStringLiteral("failed_operation"), i);
                                                  detail.insert(QStringLiteral("op"), op);
                                                  detail.insert(QStringLiteral("results"), results);
                                                  return ToolResult::error(
                                                      QStringLiteral("Operation %1 (%2) failed: %3 The whole batch was rolled back; no operation was applied.").arg(i).arg(op, error),
                                                      detail);
                                              }
                                              opOut.insert(QStringLiteral("op"), op);
                                              results.append(opOut);
                                          }
                                          QJsonObject out;
                                          out.insert(QStringLiteral("results"), results);
                                          out.insert(QStringLiteral("applied"), dryRun ? 0 : operations.size());
                                          return ToolResult::ok(out);
                                      });
                                  }));
    }
}

} // namespace Mcp
