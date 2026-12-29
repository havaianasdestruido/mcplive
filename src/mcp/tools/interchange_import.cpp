/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "interchange_import.h"

#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "mcp/ids.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "profiles/profilemodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "transitions/transitionsrepository.hpp"
#include "undohelper.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QModelIndex>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QUrl>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// Untrusted-input caps (PLAN §8): an .otio from a third party must not
// be able to make the editor allocate unbounded structures.
constexpr qint64 kMaxOtioBytes = 32 * 1024 * 1024;
constexpr int kMaxTracks = 64;
constexpr int kMaxItemsPerTrack = 2000;
constexpr int kMaxTotalClips = 2000;
constexpr int kMaxNameChars = 512;
constexpr double kMaxSeconds = 24.0 * 3600.0; // one day of timeline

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
        out.error = QStringLiteral("No project is open. Open a project first (project tool action=open/new), then retry import_otio.");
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

double projectFps()
{
    if (const auto &profile = pCore->getCurrentProfile(); profile && profile->frame_rate_den() > 0 && profile->frame_rate_num() > 0) {
        return double(profile->frame_rate_num()) / profile->frame_rate_den();
    }
    return 25.0;
}

// ------------------------------------------------------------ OTIO parsing

struct OtioClip {
    QString name;
    QString mediaPath; // canonical absolute, empty when missing/skipped
    QString missingReason;
    int startFrame = 0;    // timeline position
    int inFrame = 0;       // source in (project fps)
    int durationFrames = 0;
};

struct OtioTransition {
    int afterClipIndex = -1; // index into track clips (left clip)
    int durationFrames = 0;
    QString type;
};

struct OtioTrack {
    QString name;
    bool audio = false;
    std::vector<OtioClip> clips;
    std::vector<OtioTransition> transitions;
    int durationFrames = 0;
};

struct OtioPlan {
    QString timelineName;
    std::vector<OtioTrack> tracks;
    QJsonArray missing;
    QJsonArray skipped;
    int durationFrames = 0;
    int clipCount = 0;
};

QString schemaOf(const QJsonObject &obj)
{
    return obj.value(QStringLiteral("OTIO_SCHEMA")).toString();
}

bool schemaIs(const QJsonObject &obj, const QString &prefix)
{
    const QString schema = schemaOf(obj);
    return schema == prefix || schema.startsWith(prefix + QLatin1Char('.'));
}

QString cappedName(const QJsonObject &obj)
{
    return obj.value(QStringLiteral("name")).toString().left(kMaxNameChars);
}

/** RationalTime -> project frames. Returns -1 on invalid input. */
int rationalToFrames(const QJsonValue &value, double fps)
{
    if (!value.isObject()) {
        return -1;
    }
    const QJsonObject obj = value.toObject();
    const double rate = obj.value(QStringLiteral("rate")).toDouble(0);
    const double v = obj.value(QStringLiteral("value")).toDouble(-1);
    if (!std::isfinite(rate) || !std::isfinite(v) || rate <= 0 || rate > 1000 || v < 0 || v / rate > kMaxSeconds) {
        return -1;
    }
    return int(std::llround(v * fps / rate));
}

void addSkipped(OtioPlan &plan, const QString &what, const QString &reason)
{
    QJsonObject entry;
    entry.insert(QStringLiteral("what"), what.left(kMaxNameChars));
    entry.insert(QStringLiteral("reason"), reason);
    plan.skipped.append(entry);
}

/** Resolve an OTIO target_url to a canonical local path. Empty +
 *  reason set when it is missing, remote, or outside allowed roots. */
QString resolveMediaPath(const QString &targetUrl, const QDir &otioDir, QString &reason)
{
    QString path = targetUrl.trimmed();
    if (path.isEmpty()) {
        reason = QStringLiteral("empty target_url");
        return QString();
    }
    if (path.startsWith(QLatin1String("file:"), Qt::CaseInsensitive)) {
        const QUrl url(path);
        path = url.toLocalFile();
        if (path.isEmpty()) {
            reason = QStringLiteral("file: URL does not name a local file");
            return QString();
        }
    } else if (path.contains(QLatin1String("://"))) {
        // Never fetch remote media from an untrusted timeline (§8).
        reason = QStringLiteral("remote URL refused (only local files inside the allowed roots are imported)");
        return QString();
    }
    QFileInfo info(path);
    if (info.isRelative()) {
        info = QFileInfo(otioDir, path);
    }
    const QString canonical = info.canonicalFilePath();
    if (canonical.isEmpty() || !info.exists() || !info.isFile()) {
        reason = QStringLiteral("file does not exist: %1").arg(info.absoluteFilePath());
        return QString();
    }
    if (!pathAllowed(canonical, false)) {
        reason = QStringLiteral("outside allowed roots (MCPLIVE_MCP_ROOTS): %1").arg(canonical);
        return QString();
    }
    return canonical;
}

bool parseOtio(const QJsonObject &root, const QDir &otioDir, double fps, OtioPlan &plan, QString &error)
{
    if (!schemaIs(root, QStringLiteral("Timeline"))) {
        error = QStringLiteral("Not an OTIO timeline: root OTIO_SCHEMA is '%1', expected Timeline.*. Export a .otio timeline (not a clip/stack fragment) and retry.")
                    .arg(schemaOf(root));
        return false;
    }
    plan.timelineName = cappedName(root);
    const QJsonObject stack = root.value(QStringLiteral("tracks")).toObject();
    if (!schemaIs(stack, QStringLiteral("Stack"))) {
        error = QStringLiteral("OTIO timeline has no tracks Stack. The file may be truncated or from an unsupported OTIO version.");
        return false;
    }
    const QJsonArray trackArray = stack.value(QStringLiteral("children")).toArray();
    if (trackArray.isEmpty()) {
        error = QStringLiteral("OTIO timeline contains no tracks. Nothing to import.");
        return false;
    }
    if (trackArray.size() > kMaxTracks) {
        error = QStringLiteral("OTIO timeline has %1 tracks; the import cap is %2. Split the timeline and import in parts.").arg(trackArray.size()).arg(kMaxTracks);
        return false;
    }

    for (const QJsonValue &trackValue : trackArray) {
        const QJsonObject trackObj = trackValue.toObject();
        if (!schemaIs(trackObj, QStringLiteral("Track"))) {
            addSkipped(plan, schemaOf(trackObj), QStringLiteral("only Track children of the timeline stack are imported (nested stacks are skipped)"));
            continue;
        }
        OtioTrack track;
        track.name = cappedName(trackObj);
        const QString kind = trackObj.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("Audio")) {
            track.audio = true;
        } else if (kind != QLatin1String("Video") && !kind.isEmpty()) {
            addSkipped(plan, track.name, QStringLiteral("track kind '%1' is not Video/Audio").arg(kind.left(64)));
            continue;
        }
        const QJsonArray children = trackObj.value(QStringLiteral("children")).toArray();
        if (children.size() > kMaxItemsPerTrack) {
            error = QStringLiteral("Track '%1' has %2 items; the import cap is %3 per track.").arg(track.name).arg(children.size()).arg(kMaxItemsPerTrack);
            return false;
        }
        int cursor = 0;
        for (const QJsonValue &childValue : children) {
            const QJsonObject child = childValue.toObject();
            if (schemaIs(child, QStringLiteral("Gap"))) {
                const QJsonObject range = child.value(QStringLiteral("source_range")).toObject();
                const int dur = rationalToFrames(range.value(QStringLiteral("duration")), fps);
                if (dur < 0) {
                    addSkipped(plan, cappedName(child), QStringLiteral("gap with invalid source_range duration"));
                    continue;
                }
                cursor += dur;
                continue;
            }
            if (schemaIs(child, QStringLiteral("Transition"))) {
                const int inOff = rationalToFrames(child.value(QStringLiteral("in_offset")), fps);
                const int outOff = rationalToFrames(child.value(QStringLiteral("out_offset")), fps);
                if (track.clips.empty() || inOff < 0 || outOff < 0 || inOff + outOff < 1) {
                    addSkipped(plan, cappedName(child),
                               QStringLiteral("transition not between two clips or with invalid in/out offsets"));
                    continue;
                }
                OtioTransition tr;
                tr.afterClipIndex = int(track.clips.size()) - 1;
                tr.durationFrames = inOff + outOff;
                tr.type = child.value(QStringLiteral("transition_type")).toString().left(64);
                track.transitions.push_back(tr);
                continue;
            }
            if (!schemaIs(child, QStringLiteral("Clip"))) {
                addSkipped(plan, cappedName(child).isEmpty() ? schemaOf(child) : cappedName(child),
                           QStringLiteral("unsupported OTIO item %1 (only Clip/Gap/Transition are imported)").arg(schemaOf(child)));
                continue;
            }
            if (plan.clipCount >= kMaxTotalClips) {
                error = QStringLiteral("OTIO timeline exceeds the %1-clip import cap. Split it and import in parts.").arg(kMaxTotalClips);
                return false;
            }
            OtioClip clip;
            clip.name = cappedName(child);
            clip.startFrame = cursor;

            const QJsonObject range = child.value(QStringLiteral("source_range")).toObject();
            const QJsonObject mediaRef = child.value(QStringLiteral("media_reference")).toObject();
            const QJsonObject avail = mediaRef.value(QStringLiteral("available_range")).toObject();

            int duration = rationalToFrames(range.value(QStringLiteral("duration")), fps);
            if (duration < 0) {
                duration = rationalToFrames(avail.value(QStringLiteral("duration")), fps);
            }
            if (duration < 1) {
                addSkipped(plan, clip.name, QStringLiteral("clip has no usable source_range/available_range duration"));
                continue;
            }
            clip.durationFrames = duration;
            const int in = rationalToFrames(range.value(QStringLiteral("start_time")), fps);
            clip.inFrame = in > 0 ? in : 0;

            if (schemaIs(mediaRef, QStringLiteral("ExternalReference"))) {
                QString reason;
                clip.mediaPath = resolveMediaPath(mediaRef.value(QStringLiteral("target_url")).toString(), otioDir, reason);
                if (clip.mediaPath.isEmpty()) {
                    clip.missingReason = reason;
                }
            } else if (schemaIs(mediaRef, QStringLiteral("MissingReference")) || mediaRef.isEmpty()) {
                clip.missingReason = QStringLiteral("OTIO MissingReference (no media attached in the source timeline)");
            } else {
                addSkipped(plan, clip.name,
                           QStringLiteral("media reference %1 is not imported (generators/color clips: recreate with title_edit/bin tools)").arg(schemaOf(mediaRef)));
                cursor += duration;
                continue;
            }
            if (!clip.missingReason.isEmpty()) {
                QJsonObject entry;
                entry.insert(QStringLiteral("clip"), clip.name);
                entry.insert(QStringLiteral("track"), track.name);
                entry.insert(QStringLiteral("start_frame"), clip.startFrame);
                entry.insert(QStringLiteral("duration_frames"), clip.durationFrames);
                entry.insert(QStringLiteral("reason"), clip.missingReason);
                plan.missing.append(entry);
            }
            track.clips.push_back(clip);
            ++plan.clipCount;
            cursor += duration;
        }
        track.durationFrames = cursor;
        plan.durationFrames = std::max(plan.durationFrames, cursor);
        plan.tracks.push_back(std::move(track));
    }
    if (plan.tracks.empty()) {
        error = QStringLiteral("No importable Video/Audio tracks in this OTIO file. See skipped[] in a dry_run for what was refused.");
        return false;
    }
    return true;
}

QJsonObject planJson(const OtioPlan &plan, const QString &path)
{
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("import_otio"));
    out.insert(QStringLiteral("path"), path);
    out.insert(QStringLiteral("timeline_name"), plan.timelineName);
    out.insert(QStringLiteral("duration_frames"), plan.durationFrames);
    out.insert(QStringLiteral("clip_count"), plan.clipCount);
    QJsonArray tracks;
    for (const OtioTrack &track : plan.tracks) {
        QJsonObject t;
        t.insert(QStringLiteral("name"), track.name);
        t.insert(QStringLiteral("kind"), track.audio ? QStringLiteral("audio") : QStringLiteral("video"));
        t.insert(QStringLiteral("duration_frames"), track.durationFrames);
        t.insert(QStringLiteral("clip_count"), int(track.clips.size()));
        t.insert(QStringLiteral("transition_count"), int(track.transitions.size()));
        QJsonArray clips;
        for (const OtioClip &clip : track.clips) {
            QJsonObject c;
            c.insert(QStringLiteral("name"), clip.name);
            c.insert(QStringLiteral("start_frame"), clip.startFrame);
            c.insert(QStringLiteral("in_frame"), clip.inFrame);
            c.insert(QStringLiteral("duration_frames"), clip.durationFrames);
            c.insert(QStringLiteral("media"), clip.mediaPath.isEmpty() ? QStringLiteral("missing") : clip.mediaPath);
            clips.append(c);
        }
        t.insert(QStringLiteral("clips"), clips);
        tracks.append(t);
    }
    out.insert(QStringLiteral("tracks"), tracks);
    out.insert(QStringLiteral("missing"), plan.missing);
    out.insert(QStringLiteral("skipped"), plan.skipped);
    return out;
}

// ------------------------------------------------------------- applying

/** Existing timeline track ids in row order, split by kind. */
void existingTracks(const TimelineItemModel &model, std::vector<int> &video, std::vector<int> &audio)
{
    const int rows = model.rowCount();
    for (int row = 0; row < rows; ++row) {
        const int id = model.data(model.index(row, 0), TimelineModel::ItemIdRole).toInt();
        if (!model.isTrack(id) || model.isSubtitleTrack(id)) {
            continue;
        }
        (model.isAudioTrack(id) ? audio : video).push_back(id);
    }
}

QString clipIdJson(int sessionId)
{
    const QString persistent = persistentIdFor(QStringLiteral("clip"), sessionId);
    if (!persistent.isEmpty()) {
        return persistent.startsWith(QLatin1String("clip:")) ? persistent : QString(QLatin1String("clip:") + persistent);
    }
    return QString(QLatin1String("clip:") + QString::number(sessionId));
}

ToolResult applyPlan(const ResolvedTimeline &tl, const OtioPlan &plan, const QString &path)
{
    TimelineItemModel &model = *tl.model;
    auto binModel = pCore->projectItemModel();
    if (!binModel) {
        return ToolResult::error(QStringLiteral("Project bin is not available. Reopen the project and retry."));
    }

    // 1. Import unique media into the bin (reuse clips already there).
    QMap<QString, QString> binIdByPath;
    QStringList newBinIds;
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    QJsonArray importFailures;
    for (const OtioTrack &track : plan.tracks) {
        for (const OtioClip &clip : track.clips) {
            if (clip.mediaPath.isEmpty() || binIdByPath.contains(clip.mediaPath)) {
                continue;
            }
            const QStringList existing = binModel->getClipByUrl(QFileInfo(clip.mediaPath));
            if (!existing.isEmpty()) {
                binIdByPath.insert(clip.mediaPath, existing.first());
                continue;
            }
            const QString binId = ClipCreator::createClipFromFile(clip.mediaPath, QStringLiteral("-1"), binModel, undo, redo);
            if (binId.isEmpty() || binId == QLatin1String("-1")) {
                QJsonObject entry;
                entry.insert(QStringLiteral("path"), clip.mediaPath);
                entry.insert(QStringLiteral("reason"), QStringLiteral("clip creation failed (unsupported or unreadable media?) — probe it with media_probe"));
                importFailures.append(entry);
            } else {
                binIdByPath.insert(clip.mediaPath, binId);
                newBinIds.append(binId);
            }
        }
    }
    if (!newBinIds.isEmpty()) {
        pCore->pushUndo(undo, redo, QStringLiteral("Import OTIO media"));
    }
    // Wait for probe jobs to settle before inserting (same bounded pump
    // as bin_import; reentrancy is refused by runMutation's busy gate).
    QElapsedTimer timer;
    timer.start();
    auto allSettled = [&]() {
        for (const QString &binId : newBinIds) {
            auto clip = binModel->getClipByBinID(binId);
            if (clip && clip->clipStatus() == FileStatus::StatusWaiting) {
                return false;
            }
        }
        return true;
    };
    while (!allSettled() && timer.elapsed() < 30000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QThread::msleep(10);
    }

    // 2. Map OTIO tracks onto sequence tracks, creating what's missing.
    std::vector<int> videoTracks;
    std::vector<int> audioTracks;
    existingTracks(model, videoTracks, audioTracks);
    size_t videoUsed = 0;
    size_t audioUsed = 0;
    std::vector<int> targetTrack(plan.tracks.size(), -1);
    QJsonArray createdTracks;
    for (size_t i = 0; i < plan.tracks.size(); ++i) {
        const OtioTrack &track = plan.tracks.at(i);
        std::vector<int> &pool = track.audio ? audioTracks : videoTracks;
        size_t &used = track.audio ? audioUsed : videoUsed;
        if (used < pool.size()) {
            targetTrack[i] = pool.at(used++);
            continue;
        }
        int newId = -1;
        if (!model.requestTrackInsertion(-1, newId, track.name, track.audio) || newId < 0) {
            QJsonObject out = planJson(plan, path);
            out.insert(QStringLiteral("import_failures"), importFailures);
            return ToolResult::error(
                QStringLiteral("Could not create a %1 track for OTIO track '%2'. The whole import was rolled back.").arg(track.audio ? QStringLiteral("audio") : QStringLiteral("video"), track.name),
                out);
        }
        targetTrack[i] = newId;
        pool.push_back(newId);
        ++used;
        QJsonObject entry;
        entry.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(newId)));
        entry.insert(QStringLiteral("name"), track.name);
        entry.insert(QStringLiteral("kind"), track.audio ? QStringLiteral("audio") : QStringLiteral("video"));
        createdTracks.append(entry);
    }

    // 3. Lay clips down (append after existing content to never
    //    overwrite what is already on the sequence).
    const int baseFrame = model.duration();
    QJsonArray placed;
    QJsonArray skipped = plan.skipped;
    std::vector<std::vector<int>> placedIds(plan.tracks.size());
    const TimelineMode::EditMode previousMode = model.editMode();
    model.setEditMode(TimelineMode::NormalEdit);
    for (size_t t = 0; t < plan.tracks.size(); ++t) {
        const OtioTrack &track = plan.tracks.at(t);
        placedIds[t].assign(track.clips.size(), -1);
        for (size_t c = 0; c < track.clips.size(); ++c) {
            const OtioClip &clip = track.clips.at(c);
            if (clip.mediaPath.isEmpty() || !binIdByPath.contains(clip.mediaPath)) {
                continue; // already in missing[] / import_failures
            }
            const int at = baseFrame + clip.startFrame;
            int newId = -1;
            if (!model.requestClipInsertion(binIdByPath.value(clip.mediaPath), targetTrack[t], at, newId, true, false, false) || newId < 0) {
                QJsonObject entry;
                entry.insert(QStringLiteral("what"), clip.name);
                entry.insert(QStringLiteral("reason"),
                             QStringLiteral("insertion refused at frame %1 (occupied span or no stream for this track kind)").arg(at));
                skipped.append(entry);
                continue;
            }
            if (clip.inFrame > 0 && model.requestClipSlip(newId, clip.inFrame, true, false) == 0) {
                QJsonObject entry;
                entry.insert(QStringLiteral("what"), clip.name);
                entry.insert(QStringLiteral("reason"), QStringLiteral("source in_frame %1 is outside the media; clip left at in=0").arg(clip.inFrame));
                skipped.append(entry);
            }
            if (model.requestItemResize(newId, clip.durationFrames, true, true, -1, false) < 0) {
                QJsonObject entry;
                entry.insert(QStringLiteral("what"), clip.name);
                entry.insert(QStringLiteral("reason"),
                             QStringLiteral("duration %1 frames exceeds available source; clip kept at inserted length").arg(clip.durationFrames));
                skipped.append(entry);
            }
            placedIds[t][c] = newId;
            QJsonObject entry;
            entry.insert(QStringLiteral("clip_id"), clipIdJson(newId));
            entry.insert(QStringLiteral("name"), clip.name);
            entry.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(targetTrack[t])));
            entry.insert(QStringLiteral("start_frame"), model.getClipPosition(newId));
            entry.insert(QStringLiteral("duration_frames"), model.getClipPlaytime(newId));
            placed.append(entry);
        }
    }

    // 4. Simple transitions -> same-track mixes between touching clips.
    QJsonArray mixes;
    for (size_t t = 0; t < plan.tracks.size(); ++t) {
        const OtioTrack &track = plan.tracks.at(t);
        for (const OtioTransition &tr : track.transitions) {
            const int leftIdx = tr.afterClipIndex;
            const int rightIdx = leftIdx + 1;
            auto skipTransition = [&](const QString &reason) {
                QJsonObject entry;
                entry.insert(QStringLiteral("what"), QStringLiteral("transition on track '%1' after clip %2").arg(track.name).arg(leftIdx));
                entry.insert(QStringLiteral("reason"), reason);
                skipped.append(entry);
            };
            if (rightIdx >= int(track.clips.size()) || placedIds[t][size_t(leftIdx)] < 0 || placedIds[t][size_t(rightIdx)] < 0) {
                skipTransition(QStringLiteral("neighbour clip missing/not placed, so no mix was created"));
                continue;
            }
            const int leftId = placedIds[t][size_t(leftIdx)];
            const int rightId = placedIds[t][size_t(rightIdx)];
            if (model.getClipPosition(leftId) + model.getClipPlaytime(leftId) != model.getClipPosition(rightId)) {
                skipTransition(QStringLiteral("clips do not touch at the cut (gap/overlap), a mix needs touching clips"));
                continue;
            }
            const QString mixType = track.audio ? QStringLiteral("mix") : QStringLiteral("luma");
            if (!TransitionsRepository::get()->exists(mixType) || !model.mixClip(leftId, mixType, 1)) {
                skipTransition(QStringLiteral("mix refused (not enough handle footage on one side of the cut)"));
                continue;
            }
            const int partner = model.getClipEndMixPartner(leftId);
            if (partner >= 0 && tr.durationFrames > 0) {
                model.requestResizeMix(partner, tr.durationFrames, MixAlignment::AlignCenter);
            }
            QJsonObject entry;
            entry.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(targetTrack[t])));
            entry.insert(QStringLiteral("cut_frame"), model.getClipPosition(rightId));
            entry.insert(QStringLiteral("duration_frames"), tr.durationFrames);
            entry.insert(QStringLiteral("type"), mixType);
            mixes.append(entry);
        }
    }
    model.setEditMode(previousMode);

    QJsonObject out = planJson(plan, path);
    out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + tl.uuid.toString(QUuid::WithoutBraces)));
    out.insert(QStringLiteral("base_frame"), baseFrame);
    out.insert(QStringLiteral("placed"), placed);
    out.insert(QStringLiteral("placed_count"), int(placed.size()));
    out.insert(QStringLiteral("created_tracks"), createdTracks);
    out.insert(QStringLiteral("mixes"), mixes);
    out.insert(QStringLiteral("import_failures"), importFailures);
    out.insert(QStringLiteral("skipped"), skipped);
    if (placed.isEmpty()) {
        return ToolResult::error(
            QStringLiteral("No OTIO clip could be placed (see missing/import_failures/skipped). Fix the media paths or allowed roots and retry; nothing was changed."),
            out);
    }
    return ToolResult::ok(out);
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

} // namespace

ToolResult interchangeImport(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action != QLatin1String("import_otio")) {
        return ToolResult::error(QStringLiteral("Unknown interchange action '%1'. This handler implements import_otio (export_otio is registered by the export side).").arg(action));
    }
    return runMutation(QStringLiteral("interchange"), args, [args](bool dryRun) -> ToolResult {
        const ResolvedTimeline tl = resolveTimeline(args);
        if (!tl.model) {
            return ToolResult::error(tl.error);
        }
        const QString rawPath = args.value(QStringLiteral("path")).toString().trimmed();
        if (rawPath.isEmpty()) {
            return ToolResult::error(QStringLiteral("import_otio needs \"path\": the .otio file to import, inside the read allowed roots."));
        }
        const QFileInfo info(rawPath);
        if (!info.exists() || !info.isFile()) {
            return ToolResult::error(QStringLiteral("OTIO file does not exist: %1. Check the path and retry.").arg(info.absoluteFilePath()));
        }
        const QString canonical = info.canonicalFilePath();
        if (canonical.isEmpty() || !pathAllowed(canonical, false)) {
            return ToolResult::error(
                QStringLiteral("OTIO file is outside the read allowed roots: %1. Move it under an allowed root or extend MCPLIVE_MCP_ROOTS.").arg(info.absoluteFilePath()));
        }
        if (info.size() > kMaxOtioBytes) {
            return ToolResult::error(QStringLiteral("OTIO file is %1 bytes; the import cap is %2 bytes. Split the timeline and import in parts.")
                                         .arg(info.size())
                                         .arg(kMaxOtioBytes));
        }
        QFile file(canonical);
        if (!file.open(QIODevice::ReadOnly)) {
            return ToolResult::error(QStringLiteral("Could not read OTIO file %1 (permissions?).").arg(canonical));
        }
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseError);
        if (doc.isNull() || !doc.isObject()) {
            return ToolResult::error(QStringLiteral("OTIO file is not valid JSON (%1 at offset %2). Re-export it as .otio (JSON) and retry.")
                                         .arg(parseError.errorString())
                                         .arg(parseError.offset));
        }
        OtioPlan plan;
        QString error;
        if (!parseOtio(doc.object(), QFileInfo(canonical).absoluteDir(), projectFps(), plan, error)) {
            QJsonObject structured;
            structured.insert(QStringLiteral("missing"), plan.missing);
            structured.insert(QStringLiteral("skipped"), plan.skipped);
            return ToolResult::error(error, structured);
        }
        if (dryRun) {
            QJsonObject out = planJson(plan, canonical);
            out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + tl.uuid.toString(QUuid::WithoutBraces)));
            out.insert(QStringLiteral("base_frame"), tl.model->duration());
            out.insert(QStringLiteral("would_import"), true);
            out.insert(QStringLiteral("hint"),
                       QStringLiteral("Clips are appended after existing sequence content; missing media is reported, not fatal. "
                                      "Re-call without dry_run to apply as one undo step."));
            return ToolResult::ok(out);
        }
        return applyPlan(tl, plan, canonical);
    });
}

void registerInterchangeImportTools(ToolRegistry &registry)
{
    QJsonObject props;
    QJsonObject action = prop(QStringLiteral("string"), QStringLiteral("Interchange operation."));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("import_otio")});
    props.insert(QStringLiteral("action"), action);
    props.insert(QStringLiteral("path"),
                 prop(QStringLiteral("string"),
                      QStringLiteral("import_otio: .otio file path inside the read allowed roots. Relative media URLs resolve against the .otio folder; "
                                     "remote URLs are refused. Missing media is reported in missing[], not fatal.")));
    props.insert(QStringLiteral("sequence_id"),
                 prop(QStringLiteral("string"), QStringLiteral("Sequence to import into (sequence:<uuid>); omit for the active sequence. Clips append after existing content.")));

    ToolDef def;
    def.name = QStringLiteral("interchange");
    def.title = QStringLiteral("Interchange (OTIO)");
    def.description = QStringLiteral("Import an OpenTimelineIO (.otio) timeline: media into the bin, clips laid on tracks (created when needed), "
                                     "simple transitions become same-track mixes, one undo step. The file is untrusted input — validated and capped, "
                                     "media paths checked against the read allowed roots, missing media reported in missing[], unsupported items in "
                                     "skipped[] with reasons. dry_run returns the full plan (tracks/clips/duration/missing/skipped) without applying.");
    def.inputSchema = mutationArgsSchema(props, {QStringLiteral("action"), QStringLiteral("path")});
    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false);
    annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations = annotations;
    def.handler = [](const QJsonObject &args) { return interchangeImport(args); };
    registry.addTool(def);
}

} // namespace Mcp
