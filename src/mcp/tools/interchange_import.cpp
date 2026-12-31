/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "interchange_import.h"

#include "bin/clipcreator.hpp"
#include "bin/model/markerlistmodel.hpp"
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
#include "timeline2/model/clipmodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "utils/gentime.h"
#include "transitions/transitionsrepository.hpp"
#include "undohelper.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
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
constexpr double kMaxTimelineSeconds = 7.0 * 24.0 * 3600.0; // whole-track cursor cap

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
        const double fps = double(profile->frame_rate_num()) / profile->frame_rate_den();
        // A corrupt/hostile profile (e.g. 100000/1) would overflow
        // every frame conversion below; fall back to a sane rate.
        if (fps >= 1.0 && fps <= 240.0) {
            return fps;
        }
    }
    return 25.0;
}

// ------------------------------------------------------------ OTIO parsing

struct OtioMarker {
    QString comment;
    int frame = 0; // guide: timeline frame; clip: offset from trimmed start
    int type = -1;
};

struct OtioClip {
    QString name;
    QString mediaPath; // canonical absolute, empty when missing/skipped
    QString missingReason;
    int startFrame = 0;    // timeline position
    int inFrame = 0;       // source in (project fps)
    int durationFrames = 0;
    std::vector<OtioMarker> markers;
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
    std::vector<OtioMarker> markers; // timeline guides
    int durationFrames = 0;
    int clipCount = 0;
};

QString schemaOf(const QJsonObject &obj)
{
    return obj.value(QStringLiteral("OTIO_SCHEMA")).toString();
}

// Takes the already-extracted schema string: the previous form
// re-extracted OTIO_SCHEMA and allocated prefix+'.' on every check
// (several per clip). Extract once, compare without allocating.
bool schemaIs(const QString &schema, const char *prefix)
{
    const QLatin1String wanted(prefix);
    return schema == wanted
        || (schema.startsWith(wanted) && schema.size() > wanted.size() && schema.at(wanted.size()) == QLatin1Char('.'));
}

bool schemaIs(const QJsonObject &obj, const char *prefix)
{
    return schemaIs(schemaOf(obj), prefix);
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
    if (!std::isfinite(rate) || !std::isfinite(v) || !std::isfinite(fps) || fps < 1.0 || fps > 240.0 || rate <= 0 || rate > 1000 || v < 0 || v / rate > kMaxSeconds) {
        return -1;
    }
    return int(std::llround(v * fps / rate));
}

/** RationalTime -> seconds. Returns -1 on invalid input. Positions are
 *  accumulated in seconds and rounded once, so converting many short
 *  clips between frame rates does not accumulate rounding drift. */
double rationalToSeconds(const QJsonValue &value)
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
    return v / rate;
}

std::vector<OtioMarker> parseMarkers(const QJsonObject &obj, double fps)
{
    std::vector<OtioMarker> out;
    for (const QJsonValue &value : obj.value(QStringLiteral("markers")).toArray()) {
        const QJsonObject marker = value.toObject();
        if (!schemaIs(marker, "Marker")) {
            continue;
        }
        const int frame = rationalToFrames(marker.value(QStringLiteral("marked_range")).toObject().value(QStringLiteral("start_time")), fps);
        if (frame < 0) {
            continue;
        }
        OtioMarker m;
        m.comment = marker.value(QStringLiteral("comment")).toString().left(kMaxNameChars);
        m.frame = frame;
        const QJsonObject kdenlive = marker.value(QStringLiteral("metadata")).toObject().value(QStringLiteral("kdenlive")).toObject();
        if (kdenlive.contains(QStringLiteral("type"))) {
            m.type = kdenlive.value(QStringLiteral("type")).toInt(-1);
        }
        out.push_back(m);
        if (out.size() >= 10000) {
            break;
        }
    }
    return out;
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
    const bool wasFileUrl = path.startsWith(QLatin1String("file:"), Qt::CaseInsensitive);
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
    } else if (path.startsWith(QLatin1String("\\\\"))) {
        reason = QStringLiteral("UNC/network path refused (only local files inside the allowed roots are imported)");
        return QString();
    } else if (path.size() > 2 && path.at(1) == QLatin1Char(':') && path.at(0).isLetter() &&
               (path.at(2) == QLatin1Char('/') || path.at(2) == QLatin1Char('\\'))) {
        // Windows drive path: falls through to the canonical +
        // allowed-roots checks below.
    } else if (path.contains(QLatin1String("://"))) {
        // Never fetch remote media from an untrusted timeline (§8).
        reason = QStringLiteral("remote URL refused (only local files inside the allowed roots are imported)");
        return QString();
    } else if (path.contains(QLatin1Char(':')) && !path.startsWith(QLatin1Char('/')) &&
               path.indexOf(QLatin1Char(':')) < path.indexOf(QLatin1Char('/'))) {
        // Scheme-like target without "//" ("https:...", "concat:...",
        // "pipe:..."): never hand it to the media prober as a path.
        reason = QStringLiteral("non-file URL scheme refused (only local files inside the allowed roots are imported)");
        return QString();
    }
    if (!wasFileUrl) {
        // target_url is a URL: "media/my%20clip.mp4" names "my clip.mp4".
        // (file: URLs were already decoded by QUrl::toLocalFile above;
        // decoding twice would corrupt a literal "%20" in a file name.
        // The canonical + allowed-roots checks below still apply.)
        path = QUrl::fromPercentEncoding(path.toUtf8());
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
    if (!schemaIs(root, "Timeline")) {
        error = QStringLiteral("Not an OTIO timeline: root OTIO_SCHEMA is '%1', expected Timeline.*. Export a .otio timeline (not a clip/stack fragment) and retry.")
                    .arg(schemaOf(root));
        return false;
    }
    plan.timelineName = cappedName(root);
    const QJsonObject stack = root.value(QStringLiteral("tracks")).toObject();
    if (!schemaIs(stack, "Stack")) {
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

    plan.markers = parseMarkers(stack, fps);
    plan.tracks.reserve(size_t(trackArray.size()));
    // Same target_url repeated across slices: resolveMediaPath does
    // canonicalFilePath (realpath) + stats + allowed-roots checks,
    // so memoize per distinct URL.
    QHash<QString, QPair<QString, QString>> mediaCache; // url -> {path, reason}
    for (const QJsonValue &trackValue : trackArray) {
        const QJsonObject trackObj = trackValue.toObject();
        if (!schemaIs(trackObj, "Track")) {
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
        track.clips.reserve(size_t(children.size()));
        if (children.size() > kMaxItemsPerTrack) {
            error = QStringLiteral("Track '%1' has %2 items; the import cap is %3 per track.").arg(track.name).arg(children.size()).arg(kMaxItemsPerTrack);
            return false;
        }
        // Positions accumulate in seconds and round once (no per-clip
        // frame-rate drift); the whole track is capped so 2000 day-long
        // clips/gaps cannot overflow the frame cursor on a crafted file.
        double cursorSeconds = 0;
        auto cursorFrame = [&]() { return int(std::llround(cursorSeconds * fps)); };
        const auto advanceCursor = [&](double seconds) {
            if (!(seconds >= 0) || cursorSeconds + seconds > kMaxTimelineSeconds) {
                return false;
            }
            cursorSeconds += seconds;
            return true;
        };
        for (const QJsonValue &childValue : children) {
            const QJsonObject child = childValue.toObject();
            const QString childSchema = schemaOf(child);
            if (schemaIs(childSchema, "Gap")) {
                const QJsonObject range = child.value(QStringLiteral("source_range")).toObject();
                const double dur = rationalToSeconds(range.value(QStringLiteral("duration")));
                if (dur < 0) {
                    addSkipped(plan, cappedName(child), QStringLiteral("gap with invalid source_range duration"));
                    continue;
                }
                if (!advanceCursor(dur)) {
                    error = QStringLiteral("OTIO track '%1' exceeds the %2-day import duration cap. Split the timeline and import in parts.")
                                .arg(track.name)
                                .arg(int(kMaxTimelineSeconds / 86400.0));
                    return false;
                }
                continue;
            }
            if (schemaIs(childSchema, "Transition")) {
                const int inOff = rationalToFrames(child.value(QStringLiteral("in_offset")), fps);
                const int outOff = rationalToFrames(child.value(QStringLiteral("out_offset")), fps);
                if (track.clips.empty() || inOff < 0 || outOff < 0 || inOff + outOff < 1 || inOff > track.clips.back().durationFrames) {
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
            if (!schemaIs(childSchema, "Clip")) {
                addSkipped(plan, cappedName(child).isEmpty() ? schemaOf(child) : cappedName(child),
                           QStringLiteral("unsupported OTIO item %1 (only Clip/Gap/Transition are imported)").arg(childSchema));
                // Keep later clips at their timeline positions.
                const double skippedDur =
                    rationalToSeconds(child.value(QStringLiteral("source_range")).toObject().value(QStringLiteral("duration")));
                if (skippedDur > 0 && !advanceCursor(skippedDur)) {
                    error = QStringLiteral("OTIO track '%1' exceeds the %2-day import duration cap. Split the timeline and import in parts.")
                                .arg(track.name)
                                .arg(int(kMaxTimelineSeconds / 86400.0));
                    return false;
                }
                continue;
            }
            if (plan.clipCount >= kMaxTotalClips) {
                error = QStringLiteral("OTIO timeline exceeds the %1-clip import cap. Split it and import in parts.").arg(kMaxTotalClips);
                return false;
            }
            OtioClip clip;
            clip.name = cappedName(child);
            clip.startFrame = cursorFrame();
            clip.markers = parseMarkers(child, fps);

            const QJsonObject range = child.value(QStringLiteral("source_range")).toObject();
            // OTIO >= 0.14 (and our own export_otio) writes
            // media_references{<key>: ref} + active_media_reference_key;
            // older/hand-written files use the singular media_reference.
            QJsonObject mediaRef = child.value(QStringLiteral("media_reference")).toObject();
            if (mediaRef.isEmpty()) {
                const QJsonObject refs = child.value(QStringLiteral("media_references")).toObject();
                const QString activeKey = child.value(QStringLiteral("active_media_reference_key")).toString();
                mediaRef = refs.value(activeKey).toObject();
                if (mediaRef.isEmpty()) {
                    mediaRef = refs.value(QStringLiteral("DEFAULT_MEDIA")).toObject();
                }
                if (mediaRef.isEmpty() && !refs.isEmpty()) {
                    mediaRef = refs.begin().value().toObject();
                }
            }
            const QJsonObject avail = mediaRef.value(QStringLiteral("available_range")).toObject();

            double durationSeconds = rationalToSeconds(range.value(QStringLiteral("duration")));
            if (durationSeconds < 0) {
                durationSeconds = rationalToSeconds(avail.value(QStringLiteral("duration")));
            }
            if (durationSeconds <= 0) {
                addSkipped(plan, clip.name, QStringLiteral("clip has no usable source_range/available_range duration"));
                continue;
            }
            // Round the absolute end once: no per-clip drift, and a
            // sub-frame clip still occupies the frame it lands in.
            clip.durationFrames = std::max(1, int(std::llround((cursorSeconds + durationSeconds) * fps)) - clip.startFrame);
            const int in = rationalToFrames(range.value(QStringLiteral("start_time")), fps);
            clip.inFrame = in > 0 ? in : 0;

            const QString mediaSchema = schemaOf(mediaRef);
            if (schemaIs(mediaSchema, "ExternalReference")) {
                const QString targetUrl = mediaRef.value(QStringLiteral("target_url")).toString();
                auto cached = mediaCache.constFind(targetUrl);
                if (cached == mediaCache.constEnd()) {
                    QString reason;
                    const QString resolved = resolveMediaPath(targetUrl, otioDir, reason);
                    cached = mediaCache.insert(targetUrl, {resolved, reason});
                }
                clip.mediaPath = cached.value().first;
                if (clip.mediaPath.isEmpty()) {
                    clip.missingReason = cached.value().second;
                }
            } else if (schemaIs(mediaSchema, "MissingReference") || mediaRef.isEmpty()) {
                clip.missingReason = QStringLiteral("OTIO MissingReference (no media attached in the source timeline)");
            } else {
                addSkipped(plan, clip.name,
                           QStringLiteral("media reference %1 is not imported (generators/color clips: recreate with title_edit/bin tools)").arg(mediaSchema));
                if (!advanceCursor(durationSeconds)) {
                    error = QStringLiteral("OTIO track '%1' exceeds the %2-day import duration cap. Split the timeline and import in parts.")
                                .arg(track.name)
                                .arg(int(kMaxTimelineSeconds / 86400.0));
                    return false;
                }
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
            if (!advanceCursor(durationSeconds)) {
                error = QStringLiteral("OTIO track '%1' exceeds the %2-day import duration cap. Split the timeline and import in parts.")
                            .arg(track.name)
                            .arg(int(kMaxTimelineSeconds / 86400.0));
                return false;
            }
        }
        track.durationFrames = cursorFrame();
        // Export writes the full track duration (incl. trailing gap) in
        // the track source_range even when children end earlier.
        const int declared = rationalToFrames(trackObj.value(QStringLiteral("source_range")).toObject().value(QStringLiteral("duration")), fps);
        track.durationFrames = std::max(track.durationFrames, declared);
        plan.durationFrames = std::max(plan.durationFrames, track.durationFrames);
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
    QJsonArray markers;
    for (const OtioMarker &marker : plan.markers) {
        QJsonObject m;
        m.insert(QStringLiteral("comment"), marker.comment);
        m.insert(QStringLiteral("frame"), marker.frame);
        markers.append(m);
    }
    out.insert(QStringLiteral("markers"), markers);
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
    QHash<QString, QString> binIdByPath;
    // Existing bin clips by absolute path, built lazily once:
    // getClipByUrl() rescans every bin item (constructing a
    // QFileInfo per item) for each unique media path: O(unique x bin).
    QHash<QString, QString> existingByPath;
    bool existingBuilt = false;
    QStringList newBinIds;
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    QJsonArray importFailures;
    for (const OtioTrack &track : plan.tracks) {
        for (const OtioClip &clip : track.clips) {
            if (clip.mediaPath.isEmpty() || binIdByPath.contains(clip.mediaPath)) {
                continue;
            }
            if (!existingBuilt) {
                existingBuilt = true;
                for (const QString &id : binModel->getAllClipIds()) {
                    if (auto existingClip = binModel->getClipByBinID(id)) {
                        const QString url = existingClip->url();
                        if (!url.isEmpty()) {
                            existingByPath.insert(QFileInfo(url).absoluteFilePath(), id);
                        }
                    }
                }
            }
            // clip.mediaPath is canonical; also try it verbatim so a
            // bin clip stored under the canonical spelling matches.
            const QString existingId = existingByPath.value(clip.mediaPath);
            if (!existingId.isEmpty()) {
                binIdByPath.insert(clip.mediaPath, existingId);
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
    QStringList pending = newBinIds;
    while (!pending.isEmpty() && timer.elapsed() < 30000) {
        // Drop settled ids so each pass only re-checks what is left,
        // instead of rescanning every new clip every 60 ms.
        pending.removeIf([&](const QString &binId) {
            auto clip = binModel->getClipByBinID(binId);
            return !clip || clip->clipStatus() != FileStatus::StatusWaiting;
        });
        if (pending.isEmpty()) {
            break;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QThread::msleep(10);
    }
    if (!pCore || pCore->currentDoc() != tl.doc) {
        // processEvents above lets the GUI switch/close projects
        // while probes settle; laying clips into a different (or
        // closed) document than the one resolved is never right.
        return ToolResult::error(
            QStringLiteral("The open project changed while OTIO media was probing, so the import was aborted before touching the timeline. "
                           "Media already added to the bin was left there. Reopen the intended project and retry import_otio."));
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
            const auto binIt = binIdByPath.constFind(clip.mediaPath);
            if (clip.mediaPath.isEmpty() || binIt == binIdByPath.constEnd()) {
                continue; // already in missing[] / import_failures
            }
            const int at = baseFrame + clip.startFrame;
            int newId = -1;
            if (!model.requestClipInsertion(binIt.value(), targetTrack[t], at, newId, true, false, false) || newId < 0) {
                QJsonObject entry;
                entry.insert(QStringLiteral("what"), clip.name);
                entry.insert(QStringLiteral("reason"),
                             QStringLiteral("insertion refused at frame %1 (occupied span or no stream for this track kind)").arg(at));
                skipped.append(entry);
                continue;
            }
            // Resize first, then slip: requestClipSlip(offset) moves the
            // in point to in-offset and clamps against the media length,
            // so a full-length clip cannot slip at all, and the offset
            // must be negative to move the in point forward (same order
            // and sign as upstream OtioImport).
            if (model.requestItemResize(newId, clip.durationFrames, true, true, -1, false) < 0) {
                QJsonObject entry;
                entry.insert(QStringLiteral("what"), clip.name);
                entry.insert(QStringLiteral("reason"),
                             QStringLiteral("duration %1 frames exceeds available source; clip kept at inserted length").arg(clip.durationFrames));
                skipped.append(entry);
            }
            if (clip.inFrame > 0) {
                model.requestClipSlip(newId, -clip.inFrame, true, false);
                if (model.getClipInOut(newId).first != clip.inFrame) {
                    QJsonObject entry;
                    entry.insert(QStringLiteral("what"), clip.name);
                    entry.insert(QStringLiteral("reason"),
                                 QStringLiteral("source in_frame %1 is outside the media; clip in point is %2").arg(clip.inFrame).arg(model.getClipInOut(newId).first));
                    skipped.append(entry);
                }
            }
            if (!clip.markers.empty()) {
                // TimelineModel::getClipPtr / ClipModel::getMarkerModel are
                // protected (friend is the export handler only). The marker
                // model lives on the bin clip -- ClipModel::getMarkerModel
                // itself delegates to getClipByBinID(m_binClipId) -- so go
                // through the public bin API with the id we inserted from.
                if (auto binClip = binModel->getClipByBinID(binIt.value())) {
                    if (auto markerModel = binClip->getMarkerModel()) {
                        for (const OtioMarker &marker : clip.markers) {
                            markerModel->addMarker(GenTime(clip.inFrame + marker.frame, projectFps()), marker.comment, marker.type);
                        }
                    }
                }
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
            if (tr.durationFrames > std::min(model.getClipPlaytime(leftId), model.getClipPlaytime(rightId))) {
                skipTransition(QStringLiteral("transition duration exceeds a neighbouring clip, so no mix was created"));
                continue;
            }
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

    // 5. Timeline markers -> guides (offset by the append base).
    int guidesAdded = 0;
    if (!plan.markers.empty()) {
        if (auto guideModel = model.getGuideModel()) {
            for (const OtioMarker &marker : plan.markers) {
                if (guideModel->addMarker(GenTime(baseFrame + marker.frame, projectFps()), marker.comment, marker.type)) {
                    ++guidesAdded;
                }
            }
        }
    }

    QJsonObject out = planJson(plan, path);
    out.insert(QStringLiteral("guides_added"), guidesAdded);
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
        // Read with the cap, not readAll(): the size check above is
        // a stat, and the file can grow (or be swapped) before open.
        const QByteArray otioBytes = file.read(kMaxOtioBytes + 1);
        if (otioBytes.size() > kMaxOtioBytes) {
            return ToolResult::error(QStringLiteral("OTIO file exceeds the %1-byte import cap. Split the timeline and import in parts.").arg(kMaxOtioBytes));
        }
        // Depth pre-scan: deeply nested JSON can exhaust the parser
        // stack long before the byte cap matters. Strings/escapes
        // are honoured so brackets in names don't count.
        {
            int depth = 0;
            bool inString = false;
            bool escaped = false;
            for (const char c : otioBytes) {
                if (inString) {
                    if (escaped) {
                        escaped = false;
                    } else if (c == '\\') {
                        escaped = true;
                    } else if (c == '"') {
                        inString = false;
                    }
                    continue;
                }
                if (c == '"') {
                    inString = true;
                } else if (c == '{' || c == '[') {
                    if (++depth > 128) {
                        return ToolResult::error(QStringLiteral("OTIO file is nested too deeply to be a timeline. Re-export it as .otio and retry."));
                    }
                } else if (c == '}' || c == ']') {
                    --depth;
                }
            }
        }
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(otioBytes, &parseError);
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
