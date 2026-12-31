/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "perception_qc.h"

#include "assets/model/assetparametermodel.hpp"
#include "bin/model/subtitlemodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "mcp/ids.h"
#include "mcp/tools/toolregistry.h"
#include "timeline2/model/timelineitemmodel.hpp"
#include "utils/gentime.h"
#include "xml/xml.hpp"

#include <QDomDocument>
#include <QDomElement>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QModelIndex>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers

QString displayId(const char *kind, int sessionId)
{
    // Memoized per document revision: existingPersistentId walks every
    // timeline and fetches the clip producer, and one QC issue used to
    // pay that 3-6 times (message args + clip_id + track_id) for the
    // same ids. Any edit/undo/document switch bumps the revision
    // (ids.h), which drops the memo, so ids can never go stale.
    // GUI thread only, like every handler here.
    static std::unordered_map<qint64, QString> memo;
    static quint64 memoRevision = 0;
    const quint64 revision = currentRevision();
    if (revision != memoRevision) {
        memo.clear();
        memoRevision = revision;
    }
    const qint64 key = (qint64(sessionId) << 8) | qint64(kind[0]) << 4 | qint64(kind[1]); // kind is clip/track/composition
    const auto hit = memo.find(key);
    if (hit != memo.end()) {
        return hit->second;
    }
    const QString uuid = existingPersistentId(QLatin1String(kind), sessionId);
    QString id = uuid.isEmpty() ? QString(QLatin1String(kind) + QLatin1Char(':') + QString::number(sessionId))
                                : QString(QLatin1String(kind) + QLatin1Char(':') + uuid);
    memo.emplace(key, id);
    return id;
}

QString normalizeUuidString(QString value)
{
    value = value.trimmed();
    if (value.startsWith(QLatin1Char('{')) && value.endsWith(QLatin1Char('}'))) {
        value = value.mid(1, value.size() - 2);
    }
    return value.toLower();
}

QString binClipWireId(const std::shared_ptr<ProjectClip> &clip)
{
    const QString controlUuid = normalizeUuidString(clip->getControlUuid());
    return QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
}

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QUuid uuid;
    QString error;
};

ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore ? pCore->currentDoc() : nullptr;
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open, so qc_report cannot run. Open a project first (project tool action \"open\"/\"new\"), then retry.");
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
            out.error = QStringLiteral("sequence_id '%1' is not valid. Use sequence:<uuid> as returned by the sequences tool, or omit it for the active sequence.").arg(sequenceId);
            return out;
        }
    } else {
        out.uuid = out.doc->activeUuid;
        if (out.uuid.isNull() && !out.doc->getTimelinesUuids().isEmpty()) {
            out.uuid = out.doc->getTimelinesUuids().first();
        }
    }
    if (out.uuid.isNull()) {
        out.error = QStringLiteral("The open project has no sequence yet. Create one with the sequences tool, then retry.");
        return out;
    }
    out.model = out.doc->getTimeline(out.uuid, true);
    if (!out.model) {
        out.error = QStringLiteral("Sequence %1 is not loaded. List sequences with the sequences tool and pass a current sequence_id, or omit it.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces));
    }
    return out;
}

struct ClipRef {
    int id = -1;
    int trackId = -1;
    QString trackKind; // video | audio | subtitle
    int start = 0;
    int end = 0; // exclusive-ish: model getClipEnd, same convention as timeline_get
    int duration = 0;
    QString binId; // bare bin session id, may be empty
};

std::vector<ClipRef> allClips(const TimelineItemModel &model)
{
    std::vector<ClipRef> clips;
    const int trackRows = model.rowCount();
    if (trackRows > 0) {
        clips.reserve(size_t(trackRows) * 16);
    }
    for (int row = 0; row < trackRows; ++row) {
        const QModelIndex trackIndex = model.index(row, 0);
        const int trackId = model.data(trackIndex, TimelineModel::ItemIdRole).toInt();
        QString kind = QStringLiteral("video");
        if (model.isSubtitleTrack(trackId)) {
            kind = QStringLiteral("subtitle");
        } else if (model.isAudioTrack(trackId)) {
            kind = QStringLiteral("audio");
        }
        const int rows = model.rowCount(trackIndex);
        for (int r = 0; r < rows; ++r) {
            const QModelIndex index = model.index(r, 0, trackIndex);
            const int id = model.data(index, TimelineModel::ItemIdRole).toInt();
            if (!model.isClip(id)) {
                continue;
            }
            ClipRef clip;
            clip.id = id;
            clip.trackId = trackId;
            clip.trackKind = kind;
            clip.start = model.getClipPosition(id);
            clip.end = model.getClipEnd(id);
            clip.duration = model.getClipPlaytime(id);
            clip.binId = model.getClipBinId(id);
            clips.push_back(clip);
        }
    }
    std::sort(clips.begin(), clips.end(), [](const ClipRef &a, const ClipRef &b) {
        if (a.trackId != b.trackId) {
            return a.trackId < b.trackId;
        }
        return a.start < b.start;
    });
    return clips;
}

struct Issues {
    QJsonArray list;
    std::map<QString, int> byKind;
    int total = 0;
    // A pathological timeline (100k overlapping subtitle cues, every
    // bin clip missing) must not produce an unbounded reply; counts
    // and summary stay exact, only the detailed list is capped.
    static constexpr int kMaxListed = 1000;

    void add(const QString &kind, const QString &severity, int frame, int endFrame, const QString &message, const QString &clipId = QString(),
             const QString &trackId = QString())
    {
        QJsonObject issue;
        issue.insert(QStringLiteral("kind"), kind);
        issue.insert(QStringLiteral("severity"), severity);
        issue.insert(QStringLiteral("frame"), frame);
        if (endFrame > frame) {
            issue.insert(QStringLiteral("end_frame"), endFrame);
        }
        if (!clipId.isEmpty()) {
            issue.insert(QStringLiteral("clip_id"), clipId);
        }
        if (!trackId.isEmpty()) {
            issue.insert(QStringLiteral("track_id"), trackId);
        }
        issue.insert(QStringLiteral("message"), message);
        ++total;
        if (list.size() < kMaxListed) {
            list.append(issue);
        }
        byKind[kind]++;
    }
};

const QStringList &allChecks()
{
    static const QStringList checks = {QStringLiteral("gaps"),        QStringLiteral("overlaps"),   QStringLiteral("flash_frames"),
                                       QStringLiteral("missing_media"), QStringLiteral("subtitles"), QStringLiteral("title_safe_area"),
                                       QStringLiteral("duration"),    QStringLiteral("audio")};
    return checks;
}

// ---------------------------------------------------------------- checks

void checkGapsOverlaps(const TimelineItemModel &model, const std::vector<ClipRef> &clips, bool gaps, bool overlaps, Issues &issues)
{
    // Per track, clips are sorted by start. Gaps only matter on video
    // tracks (black frames); overlaps should not exist in a sane model
    // but a corrupt/merged project can carry them.
    const ClipRef *prev = nullptr;
    for (const ClipRef &clip : clips) {
        if (prev != nullptr && prev->trackId == clip.trackId) {
            if (clip.start < prev->end && overlaps) {
                issues.add(QStringLiteral("overlap"), QStringLiteral("error"), clip.start, prev->end,
                           QStringLiteral("Clips %1 and %2 overlap by %3 frame(s) on track %4. Trim or move one of them (clip_trim/clip_move) so they only touch at the cut.")
                               .arg(displayId("clip", prev->id), displayId("clip", clip.id), QString::number(prev->end - clip.start),
                                    displayId("track", clip.trackId)),
                           displayId("clip", clip.id), displayId("track", clip.trackId));
            } else if (clip.start > prev->end && gaps && clip.trackKind == QLatin1String("video")) {
                issues.add(QStringLiteral("gap"), QStringLiteral("warning"), prev->end, clip.start,
                           QStringLiteral("Gap of %1 frame(s) on video track %2 between frames %3 and %4: renders as black. Close it by moving the later clip left (clip_move), extending a neighbour (clip_trim), or accept it if the black beat is intentional.")
                               .arg(QString::number(clip.start - prev->end), displayId("track", clip.trackId), QString::number(prev->end),
                                    QString::number(clip.start)),
                           QString(), displayId("track", clip.trackId));
            }
        }
        if (prev == nullptr || prev->trackId != clip.trackId || clip.end > prev->end) {
            prev = &clip;
        }
    }
    Q_UNUSED(model);
}

void checkFlashFrames(const TimelineItemModel &model, const std::vector<ClipRef> &clips, Issues &issues)
{
    for (const ClipRef &clip : clips) {
        if (clip.duration >= 1 && clip.duration <= 2) {
            issues.add(QStringLiteral("flash_frame"), QStringLiteral("warning"), clip.start, clip.end,
                       QStringLiteral("Clip %1 (%2) is only %3 frame(s) long: a flash frame viewers see as a glitch. Extend it with clip_trim, merge it into a neighbour, or remove it with clip_remove if it is a leftover sliver from a split.")
                           .arg(displayId("clip", clip.id), model.getClipName(clip.id), QString::number(clip.duration)),
                       displayId("clip", clip.id), displayId("track", clip.trackId));
        }
    }
}

void checkMissingMedia(const std::vector<ClipRef> &clips, Issues &issues)
{
    auto binModel = pCore ? pCore->projectItemModel() : nullptr;
    if (!binModel) {
        return;
    }
    std::set<QString> usedBinIds;
    for (const ClipRef &clip : clips) {
        if (!clip.binId.isEmpty()) {
            usedBinIds.insert(clip.binId);
        }
    }
    for (const QString &binId : binModel->getAllClipIds()) {
        auto clip = binModel->getClipByBinID(binId);
        if (!clip) {
            continue;
        }
        const auto status = clip->clipStatus();
        const bool missing = status == FileStatus::StatusMissing;
        const bool proxyOnly = status == FileStatus::StatusProxyOnly;
        if (!missing && !proxyOnly) {
            continue;
        }
        const bool inTimeline = usedBinIds.count(binId) > 0;
        const QString wireId = binClipWireId(clip);
        issues.add(QStringLiteral("missing_media"), inTimeline ? QStringLiteral("error") : QStringLiteral("warning"), 0, 0,
                   QStringLiteral("Bin clip %1 (%2) is %3%4. Relink it with media_relink (bin_id + path/search_folder, or all_missing=true) before exporting%5.")
                       .arg(wireId, clip->name(), missing ? QStringLiteral("missing/offline") : QStringLiteral("proxy-only (original offline)"),
                            inTimeline ? QStringLiteral(" and is used in this timeline") : QStringLiteral(" (not used in this timeline)"),
                            inTimeline ? QStringLiteral(", or the render will show placeholder frames") : QString()),
                   wireId);
    }
}

void checkSubtitles(TimelineItemModel &model, int durationFrames, Issues &issues)
{
    auto subs = model.getSubtitleModel();
    if (!subs) {
        return;
    }
    const double fps = pCore->getCurrentFps() > 0 ? pCore->getCurrentFps() : 25.0;
    struct Cue {
        int id;
        int layer;
        int start;
        int end;
    };
    std::vector<Cue> cues;
    for (int id : subs->getAllSubIds()) {
        cues.push_back({id, subs->getLayerForId(id), subs->getStartPosForId(id).frames(fps), subs->getSubtitleEnd(id)});
    }
    std::sort(cues.begin(), cues.end(), [](const Cue &a, const Cue &b) {
        if (a.layer != b.layer) {
            return a.layer < b.layer;
        }
        return a.start < b.start;
    });
    const Cue *prev = nullptr;
    for (const Cue &cue : cues) {
        // Built lazily: most cues are fine and need no id string.
        const bool overlapsPrev = prev != nullptr && prev->layer == cue.layer && cue.start < prev->end;
        if (cue.end > cue.start && !overlapsPrev && (durationFrames <= 0 || cue.end <= durationFrames)) {
            if (prev == nullptr || prev->layer != cue.layer || cue.end > prev->end) {
                prev = &cue;
            }
            continue;
        }
        const QString cueId = QString(QLatin1String("subtitle:") + QString::number(cue.id));
        if (cue.end <= cue.start) {
            issues.add(QStringLiteral("subtitle_invalid_range"), QStringLiteral("error"), cue.start, cue.end,
                       QStringLiteral("Subtitle %1 ends at frame %2, at or before its start %3. Fix it with subtitles action update (end_frame > start_frame, typically 25-75 frames).")
                           .arg(cueId, QString::number(cue.end), QString::number(cue.start)),
                       cueId);
        }
        if (durationFrames > 0 && cue.start >= durationFrames) {
            issues.add(QStringLiteral("subtitle_out_of_range"), QStringLiteral("warning"), cue.start, cue.end,
                       QStringLiteral("Subtitle %1 starts at frame %2, past the sequence duration %3: it never shows. Move it earlier (subtitles action update) or remove it.")
                           .arg(cueId, QString::number(cue.start), QString::number(durationFrames)),
                       cueId);
        } else if (durationFrames > 0 && cue.end > durationFrames) {
            issues.add(QStringLiteral("subtitle_out_of_range"), QStringLiteral("warning"), cue.start, cue.end,
                       QStringLiteral("Subtitle %1 ends at frame %2, past the sequence duration %3: its tail is cut. Shorten it (subtitles action update) or extend the sequence.")
                           .arg(cueId, QString::number(cue.end), QString::number(durationFrames)),
                       cueId);
        }
        if (prev != nullptr && prev->layer == cue.layer && cue.start < prev->end) {
            issues.add(QStringLiteral("subtitle_overlap"), QStringLiteral("warning"), cue.start, prev->end,
                       QStringLiteral("Subtitles %1 and %2 overlap on layer %3 (frames %4-%5). Move one cue or put it on another layer with subtitles action update.")
                           .arg(QString(QLatin1String("subtitle:") + QString::number(prev->id)), cueId, QString::number(cue.layer),
                                QString::number(cue.start), QString::number(prev->end)),
                       cueId);
        }
        if (prev == nullptr || prev->layer != cue.layer || cue.end > prev->end) {
            prev = &cue;
        }
    }
}

void checkTitleSafeArea(KdenliveDoc *doc, const std::vector<ClipRef> &clips, Issues &issues)
{
    auto binModel = pCore ? pCore->projectItemModel() : nullptr;
    if (!binModel || doc == nullptr) {
        return;
    }
    const int width = doc->width();
    const int height = doc->height();
    if (width <= 0 || height <= 0) {
        return;
    }
    const double marginX = width * 0.05;
    const double marginY = height * 0.05;
    std::set<QString> checked;
    for (const ClipRef &clip : clips) {
        if (clip.binId.isEmpty() || checked.count(clip.binId) > 0) {
            continue;
        }
        checked.insert(clip.binId);
        auto binClip = binModel->getClipByBinID(clip.binId);
        if (!binClip || (binClip->clipType() != ClipType::Text && binClip->clipType() != ClipType::TextTemplate)) {
            continue;
        }
        // xmldata may read empty until the producer settles (Phase 4
        // lesson): empty means "cannot check yet", never an issue.
        const QString xmldata = binClip->getProducerProperty(QStringLiteral("xmldata"));
        QDomDocument xml;
        if (xmldata.isEmpty() || Xml::xmlExceedsNestingDepth(xmldata) || !xml.setContent(xmldata)) {
            continue;
        }
        const QDomNodeList items = xml.documentElement().elementsByTagName(QStringLiteral("item"));
        for (int i = 0; i < items.count() && i < 10000; ++i) {
            const QDomElement item = items.at(i).toElement();
            if (item.attribute(QStringLiteral("type")) != QLatin1String("QGraphicsTextItem")) {
                continue;
            }
            const QDomElement position = item.firstChildElement(QStringLiteral("position"));
            bool okX = false;
            bool okY = false;
            const double x = position.attribute(QStringLiteral("x")).toDouble(&okX);
            const double y = position.attribute(QStringLiteral("y")).toDouble(&okY);
            if (!okX || !okY) {
                continue;
            }
            if (x < marginX || y < marginY || x > width - marginX || y > height - marginY) {
                issues.add(QStringLiteral("title_outside_safe_area"), QStringLiteral("warning"), clip.start, clip.end,
                           QStringLiteral("Title %1 (%2) text starts at (%3, %4) in a %5x%6 frame, inside the 5% safe-area margin (%7, %8): TVs and some players may crop it. Move it inward with title_edit action update (position_x/position_y as 0..1 fractions, keep 0.05..0.95).")
                               .arg(binClipWireId(binClip), binClip->name(), QString::number(x, 'f', 0), QString::number(y, 'f', 0),
                                    QString::number(width), QString::number(height), QString::number(marginX, 'f', 0), QString::number(marginY, 'f', 0)),
                           displayId("clip", clip.id), displayId("track", clip.trackId));
                break; // one issue per title clip is enough
            }
        }
    }
}

void checkAudio(const TimelineItemModel &model, const std::vector<ClipRef> &clips, Issues &issues)
{
    auto binModel = pCore ? pCore->projectItemModel() : nullptr;
    // Many timeline clips share one bin clip: resolve its type once
    // instead of a locked hash lookup + shared_ptr churn per clip.
    std::unordered_map<QString, ClipType::ProducerType> binTypes;
    for (const ClipRef &clip : clips) {
        if (clip.trackKind != QLatin1String("audio")) {
            continue;
        }
        // Silent clip on an audio track: bin type says it carries no
        // audio. Type is cached metadata, safe headless (no producer
        // queries, no frameDuration).
        if (binModel && !clip.binId.isEmpty()) {
            auto cachedType = binTypes.find(clip.binId);
            if (cachedType == binTypes.end()) {
                auto binClip = binModel->getClipByBinID(clip.binId);
                cachedType = binTypes.emplace(clip.binId, binClip ? binClip->clipType() : ClipType::Unknown).first;
            }
            {
                const auto type = cachedType->second;
                if (type == ClipType::Video || type == ClipType::Image || type == ClipType::Color || type == ClipType::Text) {
                    issues.add(QStringLiteral("audio_missing"), QStringLiteral("warning"), clip.start, clip.end,
                               QStringLiteral("Clip %1 (%2) sits on audio track %3 but its source has no audio stream. Replace it with an audio/AV clip, or remove it if the silence is not intentional.")
                                   .arg(displayId("clip", clip.id), model.getClipName(clip.id), displayId("track", clip.trackId)),
                               displayId("clip", clip.id), displayId("track", clip.trackId));
                }
            }
        }
        // Extreme static volume from the existing volume effect, read
        // only (never create the effect just to check).
        auto stack = model.getClipEffectStackModel(clip.id);
        if (!stack) {
            continue;
        }
        auto volume = stack->getAssetModelById(QStringLiteral("volume"));
        if (!volume) {
            continue;
        }
        // Direct lookup instead of getAllParameters(), which built a
        // QVector of every parameter (QVariant copies) per audio clip
        // just to find "level".
        const QString level = volume->getParamFromName(QStringLiteral("level")).toString();
        if (!level.isEmpty() && !level.contains(QLatin1Char('='))) { // '=' = keyframed envelope, not a static extreme
            bool ok = false;
            const double db = level.toDouble(&ok);
            // NaN comparisons are all false, so a corrupt level=nan
            // used to pass QC silently; inf/-inf parse as numbers too.
            if (ok && (!std::isfinite(db) || db > 12.0 || db < -60.0)) {
                issues.add(QStringLiteral("audio_volume_extreme"), QStringLiteral("warning"), clip.start, clip.end,
                           QStringLiteral("Clip %1 volume is %2 dB, outside the sane -60..+12 dB band (or not a finite number): likely clipping or inaudible. Bring it back with audio_edit action set_volume (typical dialogue/music: -18..0 dB), or measure first with loudness_measure.")
                               .arg(displayId("clip", clip.id), QString::number(db, 'f', 1)),
                           displayId("clip", clip.id), displayId("track", clip.trackId));
            }
        }
    }
}

// ---------------------------------------------------------------- handler

ToolResult qcReport(const QJsonObject &args)
{
    std::set<QString> wanted;
    const QJsonArray checksArg = args.value(QStringLiteral("checks")).toArray();
    if (args.contains(QStringLiteral("checks")) && checksArg.isEmpty()) {
        // [] used to mean "run everything", the opposite of what an
        // empty selection says; omit checks for all.
        return ToolResult::error(QStringLiteral("checks is empty: omit it to run all checks, or list a subset of: %1.").arg(allChecks().join(QStringLiteral(", "))));
    }
    if (checksArg.isEmpty()) {
        for (const QString &check : allChecks()) {
            wanted.insert(check);
        }
    } else {
        for (const QJsonValue &value : checksArg) {
            const QString check = value.toString().trimmed();
            if (!allChecks().contains(check)) {
                return ToolResult::error(QStringLiteral("Unknown check '%1'. Valid checks: %2. Omit checks to run all of them.")
                                             .arg(check, allChecks().join(QStringLiteral(", "))));
            }
            wanted.insert(check);
        }
    }
    const bool hasTarget = args.contains(QStringLiteral("target_frames"));
    const int targetFrames = args.value(QStringLiteral("target_frames")).toInt(0);
    if (hasTarget && (targetFrames < 1 || targetFrames > 100000000)) {
        return ToolResult::error(QStringLiteral("target_frames must be 1..100000000 (got %1). Pass the intended sequence length in frames, e.g. 750 for 30 s at 25 fps, or omit it.")
                                     .arg(targetFrames));
    }

    const ResolvedTimeline resolved = resolveTimeline(args);
    if (!resolved.model) {
        return ToolResult::error(resolved.error);
    }
    TimelineItemModel &model = *resolved.model;
    const std::vector<ClipRef> clips = allClips(model);
    const int durationFrames = model.duration();

    Issues issues;
    if (wanted.count(QStringLiteral("gaps")) > 0 || wanted.count(QStringLiteral("overlaps")) > 0) {
        checkGapsOverlaps(model, clips, wanted.count(QStringLiteral("gaps")) > 0, wanted.count(QStringLiteral("overlaps")) > 0, issues);
    }
    if (wanted.count(QStringLiteral("flash_frames")) > 0) {
        checkFlashFrames(model, clips, issues);
    }
    if (wanted.count(QStringLiteral("missing_media")) > 0) {
        checkMissingMedia(clips, issues);
    }
    if (wanted.count(QStringLiteral("subtitles")) > 0) {
        checkSubtitles(model, durationFrames, issues);
    }
    if (wanted.count(QStringLiteral("title_safe_area")) > 0) {
        checkTitleSafeArea(resolved.doc, clips, issues);
    }
    if (wanted.count(QStringLiteral("duration")) > 0 && hasTarget && durationFrames != targetFrames) {
        issues.add(QStringLiteral("duration_mismatch"), QStringLiteral("warning"), 0, durationFrames,
                   QStringLiteral("Sequence duration is %1 frame(s), target is %2 (%3 by %4). Trim/extend clips to hit the target, or update target_frames if the new length is intended.")
                       .arg(QString::number(durationFrames), QString::number(targetFrames),
                            durationFrames > targetFrames ? QStringLiteral("over") : QStringLiteral("under"),
                            QString::number(std::abs(durationFrames - targetFrames))));
    }
    if (wanted.count(QStringLiteral("audio")) > 0) {
        checkAudio(model, clips, issues);
    }

    QJsonObject summary;
    for (const auto &pair : issues.byKind) {
        summary.insert(pair.first, pair.second);
    }
    QJsonArray checksRun;
    for (const QString &check : allChecks()) {
        if (wanted.count(check) > 0) {
            checksRun.append(check);
        }
    }

    // Bounded page: a pathological timeline (100k gaps/subtitle cues)
    // must not return an unbounded issues array. issue_count/summary
    // stay exact; page with offset/limit.
    const int limit = qBound(1, args.value(QStringLiteral("limit")).toInt(200), 1000);
    const int offset = qMax(0, args.value(QStringLiteral("offset")).toInt(0));
    QJsonArray page;
    for (int i = offset; i < issues.list.size() && page.size() < limit; ++i) {
        page.append(issues.list.at(i));
    }
    QJsonObject out;
    // issues.list is capped (kMaxListed); total/byKind stay exact, so
    // ok/issue_count must come from total, not the capped list.
    out.insert(QStringLiteral("ok"), issues.total == 0);
    out.insert(QStringLiteral("issue_count"), issues.total);
    out.insert(QStringLiteral("issues"), page);
    out.insert(QStringLiteral("offset"), offset);
    if (issues.total > issues.list.size()) {
        out.insert(QStringLiteral("issues_truncated"), true);
        out.insert(QStringLiteral("issues_listed"), issues.list.size());
    }
    if (offset + page.size() < issues.list.size()) {
        out.insert(QStringLiteral("truncated"), true);
        out.insert(QStringLiteral("next_offset"), offset + page.size());
    }
    out.insert(QStringLiteral("summary"), summary);
    out.insert(QStringLiteral("checks_run"), checksRun);
    out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + resolved.uuid.toString(QUuid::WithoutBraces)));
    out.insert(QStringLiteral("duration_frames"), durationFrames);
    if (hasTarget) {
        out.insert(QStringLiteral("target_frames"), targetFrames);
    }
    out.insert(QStringLiteral("clip_count"), static_cast<int>(clips.size()));
    return ToolResult::ok(out);
}

// ---------------------------------------------------------------- schema

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

} // namespace

void registerQcTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("sequence_id"),
                      stringProp(QStringLiteral("sequence:<uuid> to check; omit for the active sequence (see the sequences tool).")));
    QJsonObject target;
    target.insert(QStringLiteral("type"), QStringLiteral("integer"));
    target.insert(QStringLiteral("minimum"), 1);
    target.insert(QStringLiteral("maximum"), 100000000);
    target.insert(QStringLiteral("description"),
                  QStringLiteral("Intended sequence length in frames (e.g. 750 = 30 s at 25 fps). When given, a duration_mismatch issue is reported if the sequence differs."));
    properties.insert(QStringLiteral("target_frames"), target);
    QJsonObject limitProp;
    limitProp.insert(QStringLiteral("type"), QStringLiteral("integer"));
    limitProp.insert(QStringLiteral("minimum"), 1);
    limitProp.insert(QStringLiteral("maximum"), 1000);
    limitProp.insert(QStringLiteral("description"), QStringLiteral("Max issues returned (default 200); issue_count/summary stay exact, page with offset."));
    properties.insert(QStringLiteral("limit"), limitProp);
    QJsonObject offsetProp;
    offsetProp.insert(QStringLiteral("type"), QStringLiteral("integer"));
    offsetProp.insert(QStringLiteral("minimum"), 0);
    offsetProp.insert(QStringLiteral("description"), QStringLiteral("Issues page offset (default 0); see next_offset."));
    properties.insert(QStringLiteral("offset"), offsetProp);
    QJsonObject checks;
    checks.insert(QStringLiteral("type"), QStringLiteral("array"));
    QJsonObject items;
    items.insert(QStringLiteral("type"), QStringLiteral("string"));
    QJsonArray enumValues;
    for (const QString &check : allChecks()) {
        enumValues.append(check);
    }
    items.insert(QStringLiteral("enum"), enumValues);
    checks.insert(QStringLiteral("items"), items);
    checks.insert(QStringLiteral("description"),
                  QStringLiteral("Subset of checks to run: gaps, overlaps, flash_frames, missing_media, subtitles, title_safe_area, duration, audio. Omit to run all."));
    properties.insert(QStringLiteral("checks"), checks);

    QJsonObject inputSchema;
    inputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    inputSchema.insert(QStringLiteral("properties"), properties);
    inputSchema.insert(QStringLiteral("additionalProperties"), false);

    QJsonObject outputSchema;
    outputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    outputSchema.insert(QStringLiteral("additionalProperties"), true);

    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), true);
    annotations.insert(QStringLiteral("destructiveHint"), false);
    annotations.insert(QStringLiteral("idempotentHint"), true);
    annotations.insert(QStringLiteral("openWorldHint"), false);

    ToolDef def;
    def.name = QStringLiteral("qc_report");
    def.title = QStringLiteral("QC report");
    def.description = QStringLiteral("Read-only pre-export QC over one sequence: timeline gaps (black frames) and overlaps, flash frames (1-2 frame clips), "
                                     "missing/offline media, overlapping or out-of-range subtitles, titles outside the 5% safe area, duration vs "
                                     "target_frames, and audio sanity (silent clip on an audio track, extreme volume). Returns {ok, issue_count, "
                                     "issues[{kind, severity, frame, end_frame?, clip_id?, track_id?, message}], summary}; every message teaches the fix. "
                                     "Run it before rendering/exporting.");
    def.inputSchema = inputSchema;
    def.outputSchema = outputSchema;
    def.annotations = annotations;
    def.handler = [](const QJsonObject &args) { return qcReport(args); };
    registry.addTool(def);
}

} // namespace Mcp
