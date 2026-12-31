/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "workflow_tools.h"

#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "profiles/profilemodel.hpp"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "mcp/ids.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "timeline2/model/timelinefunctions.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "transitions/transitionsrepository.hpp"
#include "undohelper.hpp"

#include <KLocalizedString>

#include <QDateTime>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QModelIndex>
#include <QProcess>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers
// Mirrors writetools_clips/transitions resolution patterns (each tool file
// keeps its own copies; there is no shared internal header yet).

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QUuid uuid;
    QString error;
};

ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore->currentDoc();
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (project tool action=open/new), then retry.");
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
        out.error = QStringLiteral("The open project has no sequence yet. Create one with the sequences tool, then retry.");
        return out;
    }
    out.model = out.doc->getTimeline(out.uuid, true);
    if (!out.model) {
        out.error = QStringLiteral("Sequence %1 is not loaded in the open project. Omit sequence_id for the active sequence, or pass one from the sequences tool.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces));
    }
    return out;
}

bool resolveClip(const TimelineItemModel &model, const QJsonObject &args, const QString &key, int &clipId, QString &error)
{
    const QString text = args.value(key).toString().trimmed();
    if (text.isEmpty()) {
        error = QStringLiteral("Missing %1. Pass a clip id as returned by timeline_get/clip_get (clip:<uuid> or clip:<session id>).").arg(key);
        return false;
    }
    const std::optional<ResolvedId> resolved = resolveId(text);
    if (!resolved.has_value() || resolved->kind != QLatin1String("clip") || resolved->sessionId < 0 || !model.isClip(resolved->sessionId)) {
        error = QStringLiteral("stale_id: '%1' does not name a clip on this sequence. Re-list with timeline_get and use a current clip id.").arg(text);
        return false;
    }
    clipId = resolved->sessionId;
    return true;
}

bool resolveTrack(const TimelineItemModel &model, const QJsonObject &args, const QString &key, int &trackId, QString &error)
{
    const QString text = args.value(key).toString().trimmed();
    if (text.isEmpty()) {
        error = QStringLiteral("Missing %1. Pass a track id as returned by timeline_get (track:<id>).").arg(key);
        return false;
    }
    const std::optional<ResolvedId> resolved = resolveId(text);
    if (!resolved.has_value() || resolved->kind != QLatin1String("track") || resolved->sessionId < 0 || !model.isTrack(resolved->sessionId)) {
        error = QStringLiteral("'%1' is not a track on this sequence. Re-list with timeline_get and use a current track:<id>.").arg(text);
        return false;
    }
    if (model.trackIsLocked(resolved->sessionId)) {
        error = QStringLiteral("Track %1 is locked. Unlock it first (track_edit) or choose another track.").arg(text);
        return false;
    }
    trackId = resolved->sessionId;
    return true;
}

QString clipIdJson(int sessionId, bool mint)
{
    const QString persistent = mint ? persistentIdFor(QStringLiteral("clip"), sessionId)
                                    : existingPersistentId(QStringLiteral("clip"), sessionId);
    if (!persistent.isEmpty()) {
        return persistent.startsWith(QLatin1String("clip:")) ? persistent
                                                             : QString(QLatin1String("clip:") + persistent);
    }
    return QString(QLatin1String("clip:") + QString::number(sessionId));
}

QJsonObject clipSummary(const TimelineItemModel &model, int clipId, bool mint)
{
    QJsonObject out;
    out.insert(QStringLiteral("clip_id"), clipIdJson(clipId, mint));
    out.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(model.getClipTrackId(clipId))));
    out.insert(QStringLiteral("start_frame"), model.getClipPosition(clipId));
    out.insert(QStringLiteral("duration_frames"), model.getClipPlaytime(clipId));
    const auto inOut = model.getClipInOut(clipId);
    out.insert(QStringLiteral("in_frame"), inOut.first);
    out.insert(QStringLiteral("out_frame"), inOut.second);
    return out;
}

/** Clip session ids per requested track, sorted by position, in ONE
 *  scan of the item model. Calling a per-track scan for every track
 *  (batch_transitions default) is O(tracks x items); positions are
 *  captured once instead of being re-queried inside the sort
 *  comparator O(n log n) times. */
QHash<int, std::vector<int>> clipsByTrack(const TimelineItemModel &model, const std::vector<int> &trackIds)
{
    QHash<int, std::vector<std::pair<int, int>>> byTrack; // track -> {(position, id)}
    for (int trackId : trackIds) {
        byTrack.insert(trackId, {});
    }
    const int rows = model.rowCount();
    for (int row = 0; row < rows; ++row) {
        const QModelIndex trackIndex = model.index(row, 0);
        const int items = model.rowCount(trackIndex);
        for (int i = 0; i < items; ++i) {
            const int id = model.data(model.index(i, 0, trackIndex), TimelineModel::ItemIdRole).toInt();
            if (!model.isClip(id)) {
                continue;
            }
            auto it = byTrack.find(model.getClipTrackId(id));
            if (it != byTrack.end()) {
                it->push_back({model.getClipPosition(id), id});
            }
        }
    }
    QHash<int, std::vector<int>> out;
    for (auto it = byTrack.begin(); it != byTrack.end(); ++it) {
        auto &pairs = it.value();
        std::sort(pairs.begin(), pairs.end());
        std::vector<int> ids;
        ids.reserve(pairs.size());
        for (const auto &pair : pairs) {
            ids.push_back(pair.second);
        }
        out.insert(it.key(), std::move(ids));
    }
    return out;
}

QJsonObject baseResult(const ResolvedTimeline &tl, const QString &action)
{
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + tl.uuid.toString(QUuid::WithoutBraces)));
    return out;
}

// ---------------------------------------------------------- remove_silences

struct FrameRange {
    int from = 0; // inclusive, timeline frames
    int to = 0;   // exclusive
};

/** Silence ranges in the clip's source file via ffmpeg silencedetect,
 *  mapped to timeline frames through the clip in-point.
 *
 *  Perf: only the clip window is decoded (-ss/-t; a 10 s slice of a
 *  2 h source no longer decodes 2 h), and raw ranges are cached
 *  in-process keyed by (path, size, mtime, noise, min, window), so
 *  the dry_run -> confirm repeat and re-runs with other padding do
 *  not re-decode. GUI-thread only, like the rest of the MCP tools. */
bool detectSilences(const ResolvedTimeline &tl, int clipId, double noiseDb, int minFrames, std::vector<FrameRange> &ranges, QString &error)
{
    const QString binId = tl.model->getClipBinId(clipId);
    std::shared_ptr<ProjectClip> binClip;
    if (!binId.isEmpty() && pCore->projectItemModel()) {
        binClip = pCore->projectItemModel()->getClipByBinID(binId);
    }
    const QString path = binClip ? binClip->url() : QString();
    const QFileInfo info(path);
    if (path.isEmpty() || !info.isFile()) {
        error = QStringLiteral("detect:true needs the clip's source file on disk, but it could not be resolved (missing media?). Relink it first (media_relink), or pass explicit silence_ranges instead.");
        return false;
    }
    double fps = 25.0;
    if (const auto &profile = pCore->getCurrentProfile(); profile && profile->frame_rate_den() > 0 && profile->frame_rate_num() > 0) {
        fps = double(profile->frame_rate_num()) / profile->frame_rate_den();
    }
    if (!std::isfinite(fps) || fps <= 0) {
        fps = 25.0;
    }
    const int clipPos = tl.model->getClipPosition(clipId);
    const int clipIn = std::max(0, tl.model->getClipInOut(clipId).first);
    const qint64 clipEnd64 = qint64(clipPos) + tl.model->getClipPlaytime(clipId);
    if (clipPos < 0 || clipEnd64 <= clipPos || clipEnd64 > 2147483647) {
        error = QStringLiteral("detect:true cannot run: the clip has an invalid timeline span (%1..%2). Check the clip with timeline_get, or pass explicit silence_ranges.")
                    .arg(clipPos)
                    .arg(clipEnd64);
        return false;
    }
    const int clipEnd = int(clipEnd64);
    const double windowStart = clipIn / fps;
    const double windowDuration = (clipEnd - clipPos) / fps;
    const double minSeconds = minFrames / fps;

    using RawRanges = std::vector<std::pair<double, double>>; // seconds, window-relative
    static QHash<QString, RawRanges> cache;
    const QString cacheKey = QStringLiteral("%1|%2|%3|%4|%5|%6|%7")
                                 .arg(path)
                                 .arg(info.size())
                                 .arg(info.lastModified().toMSecsSinceEpoch())
                                 .arg(noiseDb, 0, 'f', 1)
                                 .arg(minSeconds, 0, 'f', 3)
                                 .arg(windowStart, 0, 'f', 3)
                                 .arg(windowDuration, 0, 'f', 3);
    RawRanges raw;
    const auto cached = cache.constFind(cacheKey);
    if (cached != cache.constEnd()) {
        raw = cached.value();
    } else {
        QProcess ffmpeg;
        // Input seeking: timestamps in the log are window-relative.
        ffmpeg.start(QStringLiteral("ffmpeg"),
                     {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-ss"),
                      QString::number(windowStart, 'f', 3), QStringLiteral("-i"), path, QStringLiteral("-t"),
                      QString::number(windowDuration, 'f', 3), QStringLiteral("-vn"), QStringLiteral("-af"),
                      QStringLiteral("silencedetect=noise=%1dB:d=%2").arg(noiseDb, 0, 'f', 1).arg(minSeconds, 0, 'f', 3),
                      QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")});
        if (!ffmpeg.waitForStarted(5000)) {
            error = QStringLiteral("ffmpeg was not found on PATH; detect:true needs ffmpeg (silencedetect). Install ffmpeg, or pass explicit silence_ranges from media_analyze/a transcript instead.");
            return false;
        }
        QElapsedTimer elapsed;
        elapsed.start();
        while (!ffmpeg.waitForFinished(100)) {
            ffmpeg.setReadChannel(QProcess::StandardError);
            const qint64 bufferedStderr = ffmpeg.bytesAvailable();
            ffmpeg.setReadChannel(QProcess::StandardOutput);
            if (bufferedStderr > 16 * 1024 * 1024) {
                ffmpeg.kill();
                ffmpeg.waitForFinished(5000);
                error = QStringLiteral("ffmpeg silence detection on %1 produced excessive output and was stopped (raise min_frames). Pass explicit silence_ranges instead.").arg(path);
                return false;
            }
            if (elapsed.elapsed() >= 120000) {
                ffmpeg.kill();
                ffmpeg.waitForFinished(5000);
                error = QStringLiteral("ffmpeg silence detection timed out after 120s for %1. Pass explicit silence_ranges, or detect on a shorter clip.").arg(path);
                return false;
            }
        }
        if (ffmpeg.exitStatus() != QProcess::NormalExit || ffmpeg.exitCode() != 0) {
            error = QStringLiteral("ffmpeg silence detection failed for %1 (exit %2; no audio stream?). Pass explicit silence_ranges instead.")
                        .arg(path)
                        .arg(ffmpeg.exitCode());
            return false;
        }
        const QString output = QString::fromUtf8(ffmpeg.readAllStandardError());
        // Timestamps can be negative (start-time offsets); the old
        // [0-9.]+ silently dropped those silences.
        static const QRegularExpression startRe(QStringLiteral("silence_start:\\s*(-?[0-9.]+)"));
        static const QRegularExpression endRe(QStringLiteral("silence_end:\\s*(-?[0-9.]+)"));
        double pendingStart = -1;
        for (const QStringView line : QStringView(output).split(QLatin1Char('\n'))) {
            const QRegularExpressionMatch sm = startRe.match(line.toString());
            if (sm.hasMatch()) {
                pendingStart = sm.capturedView(1).toDouble();
                continue;
            }
            const QRegularExpressionMatch em = endRe.match(line.toString());
            if (em.hasMatch() && pendingStart >= 0) {
                raw.push_back({pendingStart, em.capturedView(1).toDouble()});
                pendingStart = -1;
            }
        }
        // Silence running to EOF has a start with no end.
        if (pendingStart >= 0) {
            raw.push_back({pendingStart, windowDuration});
        }
        if (cache.size() >= 64) {
            cache.clear(); // crude cap; entries are small
        }
        cache.insert(cacheKey, raw);
    }
    ranges.reserve(ranges.size() + raw.size());
    for (const auto &range : raw) {
        if (!std::isfinite(range.first) || !std::isfinite(range.second)) {
            continue;
        }
        const qint64 fromFrame = qint64(clipPos) + std::llround(std::clamp(range.first, -1e9, 1e9) * fps);
        const qint64 toFrame = qint64(clipPos) + std::llround(std::clamp(range.second, -1e9, 1e9) * fps);
        const FrameRange clamped{int(std::clamp<qint64>(fromFrame, clipPos, clipEnd)), int(std::clamp<qint64>(toFrame, clipPos, clipEnd))};
        if (clamped.to > clamped.from) {
            ranges.push_back(clamped);
        }
    }
    return true;
}

ToolResult removeSilences(const ResolvedTimeline &tl, const QJsonObject &args, bool dryRun)
{
    TimelineItemModel &model = *tl.model;
    int clipId = -1;
    QString error;
    if (!resolveClip(model, args, QStringLiteral("clip_id"), clipId, error)) {
        return ToolResult::error(error);
    }
    const int padding = args.value(QStringLiteral("padding_frames")).toInt(0);
    if (padding < 0 || padding > 100000000) {
        return ToolResult::error(QStringLiteral("padding_frames must be 0..100000000 (frames of silence kept on each side of a cut), got %1.").arg(padding));
    }
    const bool rippleAll = args.value(QStringLiteral("ripple_all_tracks")).toBool(true);
    const int clipPos = model.getClipPosition(clipId);
    const qint64 clipEnd64 = qint64(clipPos) + model.getClipPlaytime(clipId);
    if (clipPos < 0 || clipEnd64 <= clipPos || clipEnd64 > 2147483647) {
        return ToolResult::error(QStringLiteral("remove_silences cannot run: the clip has an invalid timeline span (%1..%2). Check it with timeline_get.")
                                     .arg(clipPos)
                                     .arg(clipEnd64));
    }
    const int clipEnd = int(clipEnd64);

    std::vector<FrameRange> ranges;
    QString source;
    if (args.value(QStringLiteral("detect")).toBool(false)) {
        const double noiseDb = args.value(QStringLiteral("noise_db")).toDouble(-40.0);
        const int minFrames = args.value(QStringLiteral("min_frames")).toInt(12);
        if (!std::isfinite(noiseDb) || noiseDb < -90.0 || noiseDb > 0.0) {
            return ToolResult::error(QStringLiteral("noise_db must be within [-90, 0] dB (default -40; lower = only near-digital silence counts), got %1.").arg(noiseDb));
        }
        if (minFrames < 1 || minFrames > 100000000) {
            return ToolResult::error(QStringLiteral("min_frames must be 1..100000000 (shortest silence worth cutting, default 12), got %1.").arg(minFrames));
        }
        if (!detectSilences(tl, clipId, noiseDb, minFrames, ranges, error)) {
            return ToolResult::error(error);
        }
        source = QStringLiteral("ffmpeg silencedetect");
    } else {
        const QJsonArray given = args.value(QStringLiteral("silence_ranges")).toArray();
        if (given.isEmpty()) {
            return ToolResult::error(QStringLiteral("Nothing to cut: pass silence_ranges [{from,to}, ...] in timeline frames (e.g. from media_analyze or a transcript), or detect:true to find silences with ffmpeg (noise_db/min_frames tune it)."));
        }
        for (int i = 0; i < given.size(); ++i) {
            const QJsonObject r = given.at(i).toObject();
            if (!r.contains(QStringLiteral("from")) || !r.contains(QStringLiteral("to"))) {
                return ToolResult::error(QStringLiteral("silence_ranges[%1] needs both \"from\" and \"to\" (timeline frames, to exclusive).").arg(i));
            }
            ranges.push_back({r.value(QStringLiteral("from")).toInt(), r.value(QStringLiteral("to")).toInt()});
        }
        source = QStringLiteral("silence_ranges");
    }

    // Apply padding (keep that much silence each side), clamp to the clip,
    // drop empties, sort and merge overlaps.
    std::vector<FrameRange> cuts;
    for (FrameRange r : ranges) {
        // qint64 math: explicit ranges/padding near INT_MAX used to
        // overflow signed int here (undefined behaviour).
        r.from = int(std::clamp<qint64>(qint64(r.from) + padding, clipPos, clipEnd));
        r.to = int(std::clamp<qint64>(qint64(r.to) - padding, clipPos, clipEnd));
        if (r.to > r.from) {
            cuts.push_back(r);
        }
    }
    std::sort(cuts.begin(), cuts.end(), [](const FrameRange &a, const FrameRange &b) { return a.from < b.from; });
    std::vector<FrameRange> merged;
    for (const FrameRange &r : cuts) {
        if (!merged.empty() && r.from <= merged.back().to) {
            merged.back().to = std::max(merged.back().to, r.to);
        } else {
            merged.push_back(r);
        }
    }

    QJsonObject out = baseResult(tl, QStringLiteral("remove_silences"));
    out.insert(QStringLiteral("clip"), clipSummary(model, clipId, false));
    out.insert(QStringLiteral("source"), source);
    out.insert(QStringLiteral("padding_frames"), padding);
    out.insert(QStringLiteral("ripple_all_tracks"), rippleAll);
    QJsonArray plan;
    int totalCut = 0;
    for (const FrameRange &r : merged) {
        QJsonObject entry;
        entry.insert(QStringLiteral("from"), r.from);
        entry.insert(QStringLiteral("to"), r.to);
        entry.insert(QStringLiteral("frames"), r.to - r.from);
        plan.append(entry);
        totalCut += r.to - r.from;
    }
    out.insert(QStringLiteral("cuts"), plan);
    out.insert(QStringLiteral("total_frames_removed"), totalCut);
    const int durationBefore = model.duration();
    out.insert(QStringLiteral("duration_before_frames"), durationBefore);
    out.insert(QStringLiteral("duration_after_frames"), durationBefore - totalCut);
    if (merged.empty()) {
        out.insert(QStringLiteral("note"), QStringLiteral("No silence range survived padding/clamping; nothing to cut. Lower padding_frames or noise_db threshold (detect) and retry."));
        return ToolResult::ok(out);
    }
    if (dryRun) {
        out.insert(QStringLiteral("would_remove_silences"), true);
        return ToolResult::ok(out);
    }

    // Right-to-left so earlier cut positions stay valid. Per range, per
    // track: split at both edges, then ripple-extract the middle piece
    // (requestClipExtractAndDeletion closes the gap on that track).
    // Extracting on every track keeps A/V and other tracks in sync;
    // compositions are NOT shifted (known limitation, see REPORT).
    std::vector<int> trackIds;
    if (rippleAll) {
        for (int tid : model.getAllTracksIds()) {
            if (!model.trackIsLocked(tid)) {
                trackIds.push_back(tid);
            }
        }
    } else {
        trackIds.push_back(model.getClipTrackId(clipId));
    }
    for (auto it = merged.rbegin(); it != merged.rend(); ++it) {
        for (int trackId : trackIds) {
            const int piece = model.getClipByPosition(trackId, it->from);
            if (piece <= 0 || !model.isClip(piece)) {
                continue; // gap on this track: nothing to extract
            }
            const int piecePos = model.getClipPosition(piece);
            const int pieceEnd = piecePos + model.getClipPlaytime(piece);
            if (pieceEnd < it->to) {
                return ToolResult::error(
                    QStringLiteral("Cut [%1,%2) crosses a clip boundary on track:%3 (clip ends at %4). Ranges must fit inside single clips per track; split the range at the boundary or trim it. The whole workflow was rolled back.")
                        .arg(it->from).arg(it->to).arg(trackId).arg(pieceEnd),
                    out);
            }
            if (it->to < pieceEnd && !TimelineFunctions::requestClipCut(tl.model, piece, it->to)) {
                return ToolResult::error(QStringLiteral("Could not split at frame %1 (locked track or mix in the way). The whole workflow was rolled back.").arg(it->to), out);
            }
            const int middle = model.getClipByPosition(trackId, it->from);
            if (middle <= 0 || !model.isClip(middle)) {
                return ToolResult::error(QStringLiteral("Lost the clip piece at frame %1 after splitting. The whole workflow was rolled back.").arg(it->from), out);
            }
            if (it->from > model.getClipPosition(middle) && !TimelineFunctions::requestClipCut(tl.model, middle, it->from)) {
                return ToolResult::error(QStringLiteral("Could not split at frame %1 (locked track or mix in the way). The whole workflow was rolled back.").arg(it->from), out);
            }
            const int target = model.getClipByPosition(trackId, it->from);
            Fun undo = []() { return true; };
            Fun redo = []() { return true; };
            if (target <= 0 || !model.requestClipExtractAndDeletion(target, undo, redo)) {
                return ToolResult::error(QStringLiteral("Ripple-extract of [%1,%2) on track:%3 failed. The whole workflow was rolled back.").arg(it->from).arg(it->to).arg(trackId), out);
            }
            pCore->pushUndo(undo, redo, i18n("Remove silence"));
        }
    }
    out.insert(QStringLiteral("applied_cuts"), int(merged.size()));
    out.insert(QStringLiteral("duration_after_frames"), model.duration());
    return ToolResult::ok(out);
}

// --------------------------------------------------------------- rough_cut

QString resolveBinClipId(const QString &binText, QString &error)
{
    QString binClipId;
    if (binText.startsWith(QLatin1String("bin:"))) {
        QString uuid = binText.mid(4);
        if (!uuid.startsWith(QLatin1Char('{'))) {
            uuid = QLatin1Char('{') + uuid + QLatin1Char('}');
        }
        binClipId = pCore->projectItemModel() ? pCore->projectItemModel()->getBinClipIdByUuid(uuid) : QString();
    } else {
        binClipId = binText;
    }
    if (binClipId.isEmpty() || !pCore->projectItemModel() || !pCore->projectItemModel()->getClipByBinID(binClipId)) {
        error = QStringLiteral("Bin clip '%1' not found. List the bin with bin_list and use a current bin:<uuid> id (import media first with bin_import if needed).").arg(binText);
        return QString();
    }
    return binClipId;
}

ToolResult roughCut(const ResolvedTimeline &tl, const QJsonObject &args, bool dryRun)
{
    TimelineItemModel &model = *tl.model;
    const QJsonArray segments = args.value(QStringLiteral("segments")).toArray();
    if (segments.isEmpty()) {
        return ToolResult::error(QStringLiteral("rough_cut needs segments: [{bin_id, in_frame, out_frame, label?}, ...] in playback order (e.g. built from a transcript). in/out are source frames, out inclusive."));
    }
    if (segments.size() > 500) {
        return ToolResult::error(QStringLiteral("segments has %1 entries; the cap is 500 per call. Split the rough cut into chunks.").arg(segments.size()));
    }
    int trackId = -1;
    QString error;
    if (args.contains(QStringLiteral("track_id"))) {
        if (!resolveTrack(model, args, QStringLiteral("track_id"), trackId, error)) {
            return ToolResult::error(error);
        }
    } else {
        // Default: first unlocked video track.
        for (int tid : model.getAllTracksIds()) {
            if (!model.isAudioTrack(tid) && !model.trackIsLocked(tid)) {
                trackId = tid;
                break;
            }
        }
        if (trackId < 0) {
            return ToolResult::error(QStringLiteral("No unlocked video track to build on. Pass track_id explicitly (timeline_get lists tracks), or unlock a video track."));
        }
    }
    int cursor = args.contains(QStringLiteral("start_frame")) ? args.value(QStringLiteral("start_frame")).toInt() : model.duration();
    if (cursor < 0) {
        return ToolResult::error(QStringLiteral("start_frame must be >= 0 (omit it to append at the end of the timeline), got %1.").arg(cursor));
    }

    struct Segment {
        QString binText;
        QString binClipId;
        int inFrame = 0;
        int outFrame = 0;
        QString label;
    };
    std::vector<Segment> parsed;
    parsed.reserve(size_t(segments.size()));
    QHash<QString, QString> binIdCache; // segments usually repeat one bin clip; resolution scans the bin
    QJsonArray plan;
    int planCursor = cursor;
    for (int i = 0; i < segments.size(); ++i) {
        const QJsonObject s = segments.at(i).toObject();
        Segment seg;
        seg.binText = s.value(QStringLiteral("bin_id")).toString().trimmed();
        seg.inFrame = s.value(QStringLiteral("in_frame")).toInt(-1);
        seg.outFrame = s.value(QStringLiteral("out_frame")).toInt(-1);
        seg.label = s.value(QStringLiteral("label")).toString();
        if (seg.binText.isEmpty() || seg.inFrame < 0 || seg.outFrame < seg.inFrame) {
            return ToolResult::error(QStringLiteral("segments[%1] needs bin_id plus in_frame <= out_frame (source frames, out inclusive). Got bin_id='%2' in=%3 out=%4.")
                                         .arg(i).arg(seg.binText).arg(seg.inFrame).arg(seg.outFrame));
        }
        seg.binClipId = binIdCache.value(seg.binText);
        if (seg.binClipId.isEmpty()) {
            seg.binClipId = resolveBinClipId(seg.binText, error);
            if (!seg.binClipId.isEmpty()) {
                binIdCache.insert(seg.binText, seg.binClipId);
            }
        }
        if (seg.binClipId.isEmpty()) {
            return ToolResult::error(QStringLiteral("segments[%1]: %2").arg(i).arg(error));
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("index"), i);
        entry.insert(QStringLiteral("bin_id"), seg.binText);
        entry.insert(QStringLiteral("in_frame"), seg.inFrame);
        entry.insert(QStringLiteral("out_frame"), seg.outFrame);
        entry.insert(QStringLiteral("start_frame"), planCursor);
        entry.insert(QStringLiteral("duration_frames"), seg.outFrame - seg.inFrame + 1);
        if (!seg.label.isEmpty()) {
            entry.insert(QStringLiteral("label"), seg.label);
        }
        plan.append(entry);
        planCursor += seg.outFrame - seg.inFrame + 1;
        parsed.push_back(seg);
    }

    QJsonObject out = baseResult(tl, QStringLiteral("rough_cut"));
    out.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(trackId)));
    out.insert(QStringLiteral("start_frame"), cursor);
    out.insert(QStringLiteral("end_frame"), planCursor);
    out.insert(QStringLiteral("segments"), plan);
    if (dryRun) {
        out.insert(QStringLiteral("would_build_rough_cut"), true);
        return ToolResult::ok(out);
    }

    QJsonArray placed;
    const TimelineMode::EditMode previousMode = model.editMode();
    model.setEditMode(TimelineMode::NormalEdit);
    for (size_t i = 0; i < parsed.size(); ++i) {
        const Segment &seg = parsed.at(i);
        int newId = -1;
        const bool ok = model.requestClipInsertion(seg.binClipId, trackId, cursor, newId, true, false, false);
        if (!ok || newId < 0) {
            model.setEditMode(previousMode);
            return ToolResult::error(
                QStringLiteral("segments[%1] could not be inserted at frame %2 on that track (occupied span, or the bin clip has no stream for this track type). Pick a free start_frame/track. The whole rough cut was rolled back.")
                    .arg(int(i)).arg(cursor),
                out);
        }
        // Same subclip dance as clip_insert: slip to in_frame, trim tail.
        if (seg.inFrame > 0 && model.requestClipSlip(newId, seg.inFrame, true, false) == 0) {
            model.setEditMode(previousMode);
            return ToolResult::error(QStringLiteral("segments[%1]: in_frame %2 is outside the source. The whole rough cut was rolled back.").arg(int(i)).arg(seg.inFrame), out);
        }
        const int wanted = seg.outFrame - seg.inFrame + 1;
        if (model.requestItemResize(newId, wanted, true, true, -1, false) < 0) {
            model.setEditMode(previousMode);
            return ToolResult::error(QStringLiteral("segments[%1]: out_frame %2 is past the source end. The whole rough cut was rolled back.").arg(int(i)).arg(seg.outFrame), out);
        }
        QJsonObject entry = clipSummary(model, newId, true);
        entry.insert(QStringLiteral("index"), int(i));
        if (!seg.label.isEmpty()) {
            entry.insert(QStringLiteral("label"), seg.label);
        }
        placed.append(entry);
        cursor += wanted;
    }
    model.setEditMode(previousMode);
    out.insert(QStringLiteral("placed"), placed);
    out.insert(QStringLiteral("end_frame"), cursor);
    return ToolResult::ok(out);
}

// -------------------------------------------------------------- sync_audio

ToolResult syncAudio(const ResolvedTimeline &tl, const QJsonObject &args, bool dryRun)
{
    TimelineItemModel &model = *tl.model;
    int clipId = -1;
    int referenceId = -1;
    QString error;
    if (!resolveClip(model, args, QStringLiteral("clip_id"), clipId, error)) {
        return ToolResult::error(error);
    }
    if (!resolveClip(model, args, QStringLiteral("reference_clip_id"), referenceId, error)) {
        return ToolResult::error(error);
    }
    if (clipId == referenceId) {
        return ToolResult::error(QStringLiteral("clip_id and reference_clip_id are the same clip. Pass the audio clip to move and a different reference clip (usually the camera/video clip) to align against."));
    }
    if (args.value(QStringLiteral("detect")).toBool(false)) {
        // Honest gate: no correlation engine in Phase 5.
        return ToolResult::error(QStringLiteral("sync_audio detect (waveform correlation) is not implemented yet. Measure the offset from the waveform tool / media_analyze beats, then call sync_audio with offset_frames (positive = audio starts after the reference)."));
    }
    if (!args.contains(QStringLiteral("offset_frames"))) {
        return ToolResult::error(QStringLiteral("sync_audio needs offset_frames: where the clip should start relative to the reference clip's start (0 = aligned heads, positive = later). Measure it with the waveform tool if unsure."));
    }
    const int offset = args.value(QStringLiteral("offset_frames")).toInt();
    const int referencePos = model.getClipPosition(referenceId);
    const int target = referencePos + offset;
    if (target < 0) {
        return ToolResult::error(QStringLiteral("offset_frames %1 would place the clip at frame %2 (before the timeline start). The reference starts at %3, so offset must be >= %4.")
                                     .arg(offset).arg(target).arg(referencePos).arg(-referencePos));
    }
    QJsonObject out = baseResult(tl, QStringLiteral("sync_audio"));
    out.insert(QStringLiteral("clip"), clipSummary(model, clipId, false));
    out.insert(QStringLiteral("reference"), clipSummary(model, referenceId, false));
    out.insert(QStringLiteral("offset_frames"), offset);
    out.insert(QStringLiteral("from_frame"), model.getClipPosition(clipId));
    out.insert(QStringLiteral("to_frame"), target);
    out.insert(QStringLiteral("shift_frames"), target - model.getClipPosition(clipId));
    if (dryRun) {
        out.insert(QStringLiteral("would_sync"), true);
        return ToolResult::ok(out);
    }
    const int trackId = model.getClipTrackId(clipId);
    if (!model.requestClipMove(clipId, trackId, target, true, true, true)) {
        return ToolResult::error(QStringLiteral("Move to frame %1 failed: the clip (or its group) does not fit there. Free the span first (timeline_get shows occupancy) or pick another offset.").arg(target), out);
    }
    out.insert(QStringLiteral("clip"), clipSummary(model, clipId, true));
    return ToolResult::ok(out);
}

// -------------------------------------------------------- batch_transitions

ToolResult batchTransitions(const ResolvedTimeline &tl, const QJsonObject &args, bool dryRun)
{
    TimelineItemModel &model = *tl.model;
    const int duration = args.contains(QStringLiteral("duration_frames")) ? args.value(QStringLiteral("duration_frames")).toInt() : 0;
    if (duration < 0) {
        return ToolResult::error(QStringLiteral("duration_frames must be >= 1 when given (omit it for the project default mix duration), got %1.").arg(duration));
    }
    QString type = args.value(QStringLiteral("type")).toString().trimmed();
    std::vector<int> trackIds;
    QString error;
    if (args.contains(QStringLiteral("track_id"))) {
        int trackId = -1;
        if (!resolveTrack(model, args, QStringLiteral("track_id"), trackId, error)) {
            return ToolResult::error(error);
        }
        trackIds.push_back(trackId);
    } else {
        for (int tid : model.getAllTracksIds()) {
            if (!model.trackIsLocked(tid)) {
                trackIds.push_back(tid);
            }
        }
    }

    struct Cut {
        int trackId;
        int clipId; // left clip
        int cutFrame;
        bool hasMix;
    };
    std::vector<Cut> cuts;
    const QHash<int, std::vector<int>> byTrack = clipsByTrack(model, trackIds);
    for (int trackId : trackIds) {
        const std::vector<int> &clips = byTrack.constFind(trackId).value(); // present: clipsByTrack seeds every requested track
        for (size_t i = 0; i + 1 < clips.size(); ++i) {
            const int left = clips.at(i);
            const int right = clips.at(i + 1);
            const int cutFrame = model.getClipPosition(left) + model.getClipPlaytime(left);
            if (model.getClipPosition(right) != cutFrame) {
                continue; // gap: a mix needs touching clips
            }
            cuts.push_back({trackId, left, cutFrame, model.getClipEndMixPartner(left) >= 0});
        }
    }

    QJsonObject out = baseResult(tl, QStringLiteral("batch_transitions"));
    out.insert(QStringLiteral("type"), type.isEmpty() ? QStringLiteral("crossfade") : type);
    out.insert(QStringLiteral("duration_frames"), duration);
    QJsonArray plan;
    int todo = 0;
    for (const Cut &cut : cuts) {
        QJsonObject entry;
        entry.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(cut.trackId)));
        entry.insert(QStringLiteral("cut_frame"), cut.cutFrame);
        entry.insert(QStringLiteral("clip_id"), clipIdJson(cut.clipId, false));
        entry.insert(QStringLiteral("already_has_mix"), cut.hasMix);
        plan.append(entry);
        if (!cut.hasMix) {
            ++todo;
        }
    }
    out.insert(QStringLiteral("cuts"), plan);
    out.insert(QStringLiteral("mixes_to_add"), todo);
    if (cuts.empty()) {
        out.insert(QStringLiteral("note"), QStringLiteral("No adjacent (touching) clip pairs found on the selected track(s); a mix needs two clips touching at the cut. Close gaps first (clip_move) or check track_id."));
        return ToolResult::ok(out);
    }
    if (dryRun) {
        out.insert(QStringLiteral("would_add_mixes"), todo);
        return ToolResult::ok(out);
    }

    // Resolve/validate the mix type once per track kind, before any
    // mutation, instead of a repository lookup per cut.
    QString mixTypeFor[2]; // [video, audio]
    bool mixTypeIsAudio[2] = {false, true};
    for (int kind = 0; kind < 2; ++kind) {
        const bool audio = kind == 1;
        QString mixType = type;
        if (mixType.isEmpty() || mixType == QLatin1String("crossfade") || mixType == QLatin1String("dissolve")) {
            mixType = audio ? QStringLiteral("mix") : QStringLiteral("luma");
        }
        mixTypeFor[kind] = mixType;
        if (todo > 0 && !TransitionsRepository::get()->exists(mixType)) {
            return ToolResult::error(QStringLiteral("type '%1' is not a known transition. Use \"crossfade\" (default) or a catalog id from transition_edit action=list. The whole batch was rolled back.").arg(mixType), out);
        }
        mixTypeIsAudio[kind] = TransitionsRepository::get()->isAudio(mixType);
    }
    QJsonArray added;
    QJsonArray skipped;
    for (const Cut &cut : cuts) {
        if (cut.hasMix) {
            continue;
        }
        const bool audio = model.isAudioTrack(cut.trackId);
        const QString &mixType = mixTypeFor[audio ? 1 : 0];
        if (mixTypeIsAudio[audio ? 1 : 0] != audio && mixType != QLatin1String("luma") && mixType != QLatin1String("mix")) {
            QJsonObject entry;
            entry.insert(QStringLiteral("cut_frame"), cut.cutFrame);
            entry.insert(QStringLiteral("reason"), QString(QLatin1String("type is for ") + (audio ? QStringLiteral("video") : QStringLiteral("audio")) + QStringLiteral(" tracks")));
            skipped.append(entry);
            continue;
        }
        if (!model.mixClip(cut.clipId, mixType, 1)) {
            QJsonObject entry;
            entry.insert(QStringLiteral("cut_frame"), cut.cutFrame);
            entry.insert(QStringLiteral("reason"), QStringLiteral("not enough handle footage on one side of the cut"));
            skipped.append(entry);
            continue;
        }
        const int partner = model.getClipEndMixPartner(cut.clipId);
        if (duration > 0 && partner >= 0) {
            model.requestResizeMix(partner, duration, MixAlignment::AlignCenter);
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(cut.trackId)));
        entry.insert(QStringLiteral("cut_frame"), cut.cutFrame);
        entry.insert(QStringLiteral("type"), mixType);
        added.append(entry);
    }
    out.insert(QStringLiteral("added"), added);
    out.insert(QStringLiteral("skipped"), skipped);
    return ToolResult::ok(out);
}

// ------------------------------------------------------------------- tool

ToolResult editWorkflow(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    static const QStringList actions = {QStringLiteral("remove_silences"), QStringLiteral("rough_cut"), QStringLiteral("sync_audio"),
                                        QStringLiteral("batch_transitions")};
    if (!actions.contains(action)) {
        return ToolResult::error(QStringLiteral("Unknown edit_workflow action '%1'. Valid: remove_silences, rough_cut, sync_audio, batch_transitions.").arg(action));
    }
    return runMutation(QStringLiteral("edit_workflow"), args, [args, action](bool dryRun) -> ToolResult {
        const ResolvedTimeline tl = resolveTimeline(args);
        if (!tl.model) {
            return ToolResult::error(tl.error);
        }
        if (action == QLatin1String("remove_silences")) {
            return removeSilences(tl, args, dryRun);
        }
        if (action == QLatin1String("rough_cut")) {
            return roughCut(tl, args, dryRun);
        }
        if (action == QLatin1String("sync_audio")) {
            return syncAudio(tl, args, dryRun);
        }
        return batchTransitions(tl, args, dryRun);
    });
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

} // namespace

void registerWorkflowTools(ToolRegistry &registry)
{
    QJsonObject props;
    QJsonObject action = prop(QStringLiteral("string"), QStringLiteral("Workflow to run."));
    QJsonArray actionEnum;
    for (const QString &a : {QStringLiteral("remove_silences"), QStringLiteral("rough_cut"), QStringLiteral("sync_audio"), QStringLiteral("batch_transitions")}) {
        actionEnum.append(a);
    }
    action.insert(QStringLiteral("enum"), actionEnum);
    props.insert(QStringLiteral("action"), action);
    props.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("Sequence to edit (sequence:<uuid>); omit for the active sequence.")));

    // remove_silences
    props.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("remove_silences/sync_audio: clip to work on (clip:<uuid> from timeline_get).")));
    QJsonObject rangeSchema;
    rangeSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    rangeSchema.insert(QStringLiteral("description"), QStringLiteral("{from, to} timeline frames, to exclusive."));
    QJsonObject ranges = prop(QStringLiteral("array"), QStringLiteral("remove_silences: explicit silence ranges in timeline frames (from media_analyze/transcript). Alternative to detect:true."));
    ranges.insert(QStringLiteral("items"), rangeSchema);
    props.insert(QStringLiteral("silence_ranges"), ranges);
    props.insert(QStringLiteral("detect"), prop(QStringLiteral("boolean"), QStringLiteral("remove_silences: find silences with ffmpeg silencedetect on the clip source. sync_audio: not implemented (correlation) — returns a teaching error. Default false.")));
    QJsonObject noise = prop(QStringLiteral("number"), QStringLiteral("remove_silences detect: silence threshold in dB, [-90, 0], default -40."));
    noise.insert(QStringLiteral("minimum"), -90);
    noise.insert(QStringLiteral("maximum"), 0);
    props.insert(QStringLiteral("noise_db"), noise);
    QJsonObject minFrames = prop(QStringLiteral("integer"), QStringLiteral("remove_silences detect: shortest silence worth cutting, in frames. Default 12."));
    minFrames.insert(QStringLiteral("minimum"), 1);
    minFrames.insert(QStringLiteral("maximum"), 100000000);
    props.insert(QStringLiteral("min_frames"), minFrames);
    QJsonObject padding = prop(QStringLiteral("integer"), QStringLiteral("remove_silences: frames of silence kept on each side of every cut. Default 0."));
    padding.insert(QStringLiteral("minimum"), 0);
    padding.insert(QStringLiteral("maximum"), 100000000);
    props.insert(QStringLiteral("padding_frames"), padding);
    props.insert(QStringLiteral("ripple_all_tracks"), prop(QStringLiteral("boolean"), QStringLiteral("remove_silences: extract the range on every unlocked track (keeps A/V in sync). Default true; false cuts only the clip's track.")));

    // rough_cut
    QJsonObject segmentSchema;
    segmentSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    segmentSchema.insert(QStringLiteral("description"), QStringLiteral("{bin_id, in_frame, out_frame, label?} — source frames, out inclusive."));
    QJsonObject segments = prop(QStringLiteral("array"), QStringLiteral("rough_cut: ordered segments to lay down back-to-back (e.g. from a transcript). Max 500."));
    segments.insert(QStringLiteral("items"), segmentSchema);
    segments.insert(QStringLiteral("minItems"), 1);
    segments.insert(QStringLiteral("maxItems"), 500);
    props.insert(QStringLiteral("segments"), segments);
    props.insert(QStringLiteral("track_id"), prop(QStringLiteral("string"), QStringLiteral("rough_cut/batch_transitions: target track (track:<id>). rough_cut defaults to the first unlocked video track; batch_transitions defaults to all unlocked tracks.")));
    QJsonObject startFrame = prop(QStringLiteral("integer"), QStringLiteral("rough_cut: first segment start frame. Default: end of timeline (append)."));
    startFrame.insert(QStringLiteral("minimum"), 0);
    props.insert(QStringLiteral("start_frame"), startFrame);

    // sync_audio
    props.insert(QStringLiteral("reference_clip_id"), prop(QStringLiteral("string"), QStringLiteral("sync_audio: clip to align against (its start is the reference).")));
    props.insert(QStringLiteral("offset_frames"), prop(QStringLiteral("integer"), QStringLiteral("sync_audio: clip start relative to the reference start (0 = aligned heads, positive = later).")));

    // batch_transitions
    QJsonObject duration = prop(QStringLiteral("integer"), QStringLiteral("batch_transitions: mix duration in frames. Omit for the project default."));
    duration.insert(QStringLiteral("minimum"), 1);
    props.insert(QStringLiteral("duration_frames"), duration);
    props.insert(QStringLiteral("type"), prop(QStringLiteral("string"), QStringLiteral("batch_transitions: \"crossfade\" (default) or a transition catalog id from transition_edit action=list.")));

    ToolDef def;
    def.name = QStringLiteral("edit_workflow");
    def.title = QStringLiteral("Edit workflow");
    def.description = QStringLiteral("Compound editing workflows, each ONE undo step with dry_run plan: remove_silences (explicit ranges or ffmpeg detect, ripple-extract keeping tracks in sync; destructive — confirm_token flow), "
                                     "rough_cut (lay ordered {bin_id,in_frame,out_frame} segments back-to-back), sync_audio (move clip to reference start + offset_frames), "
                                     "batch_transitions (mix at every adjacent cut on a track). dry_run returns the detailed plan without applying.");
    def.inputSchema = mutationArgsSchema(props, {QStringLiteral("action")});
    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false);
    annotations.insert(QStringLiteral("destructiveHint"), true);
    def.annotations = annotations;
    def.handler = [](const QJsonObject &args) { return editWorkflow(args); };
    registry.addTool(def);
}

} // namespace Mcp
