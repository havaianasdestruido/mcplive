/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "interchange_export.h"
#include "interchange_import.h"

#include "bin/model/markerlistmodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "config-kdenlive.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "mcp/ids.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "otio/otioutil.h"
#include "timeline2/model/clipmodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "timeline2/model/trackmodel.hpp"
#include "utils/gentime.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QModelIndex>
#include <QString>
#include <QUuid>

#include <opentimelineio/clip.h>
#include <opentimelineio/externalReference.h>
#include <opentimelineio/gap.h>
#include <opentimelineio/generatorReference.h>
#include <opentimelineio/marker.h>
#include <opentimelineio/stack.h>
#include <opentimelineio/timeline.h>
#include <opentimelineio/track.h>
#include <opentimelineio/transition.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers

QString displayId(const char *kind, int sessionId)
{
    const QString uuid = existingPersistentId(QLatin1String(kind), sessionId);
    return uuid.isEmpty() ? QString(QLatin1String(kind) + QLatin1Char(':') + QString::number(sessionId))
                          : QString(QLatin1String(kind) + QLatin1Char(':') + uuid);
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

bool hasConfirmToken(const QJsonObject &args)
{
    return !args.value(QStringLiteral("confirm_token")).toString().isEmpty() || elicitationConfirmedForCurrentCall();
}

// Same destructive gate shape as writetools_project: first call (no
// token) returns an error carrying a fresh confirm_token; the caller
// repeats the exact call with the token to proceed.
ToolResult confirmRequired(const QJsonObject &args, const QString &summaryText, QJsonObject summary)
{
    summary.insert(QStringLiteral("requires_confirmation"), true);
    summary.insert(QStringLiteral("confirm_token"), issueBoundConfirmToken(QStringLiteral("interchange"), args, summary));
    summary.insert(QStringLiteral("summary"), summaryText);
    return ToolResult::error(summaryText + QStringLiteral(" Repeat the same call with the returned confirm_token to proceed."), summary);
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
        out.error = QStringLiteral("No project is open, so there is no sequence to export. Open a project first (project tool action \"open\"/\"new\"), then retry.");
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

// metadata.kdenlive.mcp = {<key>: "<kind>:<uuid-or-session-id>"}
void setMcpIdMetadata(OTIO_NS::SerializableObject::Retainer<OTIO_NS::Item> item, const QString &key, const QString &wireId)
{
    OTIO_NS::AnyDictionary mcp;
    mcp[key.toStdString()] = wireId.toStdString();
    OTIO_NS::AnyDictionary kdenlive;
    kdenlive["mcp"] = mcp;
    item->metadata()["kdenlive"] = kdenlive;
}

void exportMarker(const CommentedTime &marker, const OTIO_NS::TimeRange &range, OTIO_NS::SerializableObject::Retainer<OTIO_NS::Item> item)
{
    OTIO_NS::SerializableObject::Retainer<OTIO_NS::Marker> otioMarker(new OTIO_NS::Marker);
    otioMarker->set_comment(marker.comment().toStdString());
    otioMarker->set_marked_range(range);
    otioMarker->set_color(toOtioMarkerColor(marker.markerType()));
    OTIO_NS::AnyDictionary kdenlive;
    kdenlive["type"] = static_cast<int64_t>(marker.markerType());
    otioMarker->metadata()["kdenlive"] = kdenlive;
    item->markers().push_back(otioMarker);
}

struct ClipData {
    int id = 0;
    int pos = 0;
    int in = 0;
    int out = 0;
    // Captured during the ordering pass so the emit pass does not
    // repeat getMixInfo (a reverse QMap key scan per call) and
    // getClipPtr for every clip.
    MixInfo startMix;
    std::shared_ptr<ClipModel> clipModel;
};

// Bin-clip facts reused by every timeline slice of the same source.
struct BinInfo {
    bool found = false;
    QString wireId;
    QString url;
    QString name;
    QString colorResource;
    double mediaFps = 0;
    int64_t frameDuration = 0;
    bool hasUrl = false;
    bool isColor = false;
};

} // namespace

ToolResult handleInterchangeExport(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action != QLatin1String("export_otio")) {
        return ToolResult::error(QStringLiteral("interchange action '%1' is not handled by the export side. Valid here: \"export_otio\" "
                                                "(import is action \"import_otio\").")
                                     .arg(action.isEmpty() ? QStringLiteral("(missing)") : action));
    }

    QString path = args.value(QStringLiteral("path")).toString().trimmed();
    if (path.isEmpty()) {
        return ToolResult::error(QStringLiteral("export_otio needs a \"path\": the destination .otio file, e.g. \"/home/you/project.otio\" "
                                                "under an allowed root (MCPLIVE_MCP_ROOTS)."));
    }
    if (!path.endsWith(QLatin1String(".otio"), Qt::CaseInsensitive)) {
        return ToolResult::error(QStringLiteral("Path '%1' does not end in .otio. Pass a destination ending in .otio so other tools "
                                                "recognize it as OpenTimelineIO, e.g. \"%1.otio\".")
                                     .arg(path));
    }
    path = QFileInfo(path).absoluteFilePath();
    if (!pathAllowed(path, true)) {
        QJsonObject structured;
        structured.insert(QStringLiteral("code"), QStringLiteral("outside_allowed_roots"));
        structured.insert(QStringLiteral("path"), path);
        return ToolResult::error(QStringLiteral("Path is outside the allowed roots for writing: %1. Use a path under an allowed root "
                                                "(MCPLIVE_MCP_ROOTS) and retry.")
                                     .arg(path),
                                 structured);
    }
    const QFileInfo info(path);
    if (info.isSymLink()) {
        // sec-a3: confirmation names the link, the write truncates its
        // target. Refuse, like render does.
        return ToolResult::error(QStringLiteral("Refusing to export over the symbolic link %1 (target %2). Pass the real target path or remove the link.")
                                     .arg(path, info.symLinkTarget()));
    }
    if (!info.absoluteDir().exists()) {
        return ToolResult::error(QStringLiteral("Destination folder does not exist: %1. Create it first or pick another path.")
                                     .arg(info.absoluteDir().absolutePath()));
    }
    const bool overwrite = args.value(QStringLiteral("overwrite")).toBool(false);
    if (info.exists() && !overwrite) {
        QJsonObject structured;
        structured.insert(QStringLiteral("code"), QStringLiteral("file_exists"));
        structured.insert(QStringLiteral("path"), path);
        structured.insert(QStringLiteral("existing_size_bytes"), double(info.size()));
        structured.insert(QStringLiteral("existing_modified"), info.lastModified().toString(Qt::ISODate));
        return ToolResult::error(QStringLiteral("File already exists: %1 (overwrite defaults to false). Pick another path, or repeat "
                                                "with overwrite:true -- that asks for confirmation before replacing it.")
                                     .arg(path),
                                 structured);
    }
    if (info.exists() && overwrite && !hasConfirmToken(args)) {
        QJsonObject summary;
        summary.insert(QStringLiteral("action"), QStringLiteral("export_otio"));
        summary.insert(QStringLiteral("path"), path);
        summary.insert(QStringLiteral("existing_size_bytes"), double(info.size()));
        summary.insert(QStringLiteral("existing_modified"), info.lastModified().toString(Qt::ISODate));
        return confirmRequired(args, QStringLiteral("Exporting would overwrite the existing file %1.").arg(path), summary);
    }

    const ResolvedTimeline resolved = resolveTimeline(args);
    if (!resolved.error.isEmpty()) {
        return ToolResult::error(resolved.error);
    }
    const std::shared_ptr<TimelineItemModel> &timeline = resolved.model;
    const QString sequenceWireId = QString(QLatin1String("sequence:") + resolved.uuid.toString(QUuid::WithoutBraces));
    const QString sequenceName = timeline->property("visibleSequenceName").toString();

    const std::pair<int, int> fpsInfo = pCore->getProjectFpsInfo();
    const double fps = fpsInfo.second > 0 ? fpsInfo.first / static_cast<double>(fpsInfo.second) : 25.0;

    // Create the OTIO timeline (mirrors upstream OtioExport).
    OTIO_NS::SerializableObject::Retainer<OTIO_NS::Timeline> otioTimeline(new OTIO_NS::Timeline);
    {
        OTIO_NS::AnyDictionary mcp;
        mcp["sequence_id"] = sequenceWireId.toStdString();
        if (!sequenceName.isEmpty()) {
            mcp["sequence_name"] = sequenceName.toStdString();
        }
        mcp["exported_by"] = std::string("mcplive interchange export_otio");
        OTIO_NS::AnyDictionary kdenlive;
        kdenlive["version"] = std::string(KDENLIVE_VERSION);
        kdenlive["mcp"] = mcp;
        otioTimeline->metadata()["kdenlive"] = kdenlive;
    }

    // Guides as markers on the timeline stack.
    for (const CommentedTime &marker : timeline->getGuideModel()->getAllMarkers()) {
        const int position = marker.time().frames(fps);
        exportMarker(marker, OTIO_NS::TimeRange(OTIO_NS::RationalTime(position, fps), OTIO_NS::RationalTime(1, fps)), otioTimeline->tracks());
    }

    // Track order: V1..Vn, A1..An (upstream convention).
    QList<int> orderedTrackIds;
    QList<int> audioTrackIds;
    const int tracksCount = timeline->getTracksCount();
    orderedTrackIds.reserve(tracksCount);
    audioTrackIds.reserve(tracksCount);
    for (int index = 0; index < tracksCount; ++index) {
        const int trackId = timeline->getTrackIndexFromPosition(index);
        if (timeline->isAudioTrack(trackId)) {
            audioTrackIds.append(trackId);
        } else {
            orderedTrackIds.append(trackId);
        }
    }
    std::reverse(audioTrackIds.begin(), audioTrackIds.end()); // was prepend() per track: O(tracks^2)
    orderedTrackIds << audioTrackIds;

    // Track id -> item-model row, built once. Enumerating a track's
    // children through the model is O(items); TrackModel::
    // getClipByRow(i) advances an iterator i steps, so the obvious
    // per-track loop over it is O(clips^2) per track.
    QHash<int, int> trackRow;
    trackRow.reserve(timeline->rowCount());
    for (int row = 0; row < timeline->rowCount(); ++row) {
        const int id = timeline->data(timeline->index(row, 0), TimelineModel::ItemIdRole).toInt();
        if (timeline->isTrack(id)) {
            trackRow.insert(id, row);
        }
    }
    QHash<QString, BinInfo> binInfoCache;

    int clipCount = 0;
    for (int trackId : orderedTrackIds) {
        std::shared_ptr<TrackModel> track = timeline->getTrackById(trackId);
        if (!track) {
            continue;
        }
        std::string trackKind = OTIO_NS::Track::Kind::video;
        if (timeline->isAudioTrack(trackId)) {
            trackKind = OTIO_NS::Track::Kind::audio;
        } else if (timeline->isSubtitleTrack(trackId)) {
            trackKind = "Subtitle";
        }
        const QString trackName = track->getProperty(QStringLiteral("kdenlive:track_name")).toString();
        OTIO_NS::SerializableObject::Retainer<OTIO_NS::Track> otioTrack(new OTIO_NS::Track(
            trackName.toStdString(), OTIO_NS::TimeRange(OTIO_NS::RationalTime(0.0, fps), OTIO_NS::RationalTime(track->trackDuration(), fps)), trackKind));
        setMcpIdMetadata(OTIO_NS::dynamic_retainer_cast<OTIO_NS::Item>(otioTrack), QStringLiteral("track_id"), displayId("track", trackId));
        otioTimeline->tracks()->append_child(otioTrack);

        // Order clips by position; mixes adjust in/out to remove overlaps.
        std::vector<ClipData> orderedClips;
        const int row = trackRow.value(trackId, -1);
        if (row < 0) {
            continue;
        }
        const QModelIndex trackIndex = timeline->index(row, 0);
        const int items = timeline->rowCount(trackIndex);
        orderedClips.reserve(size_t(items));
        for (int i = 0; i < items; ++i) {
            const int clipId = timeline->data(timeline->index(i, 0, trackIndex), TimelineModel::ItemIdRole).toInt();
            if (!timeline->isClip(clipId) || timeline->getClipTrackId(clipId) != trackId) {
                continue;
            }
            int clipPos = timeline->getClipPosition(clipId);
            std::pair<int, int> clipInOut = timeline->getClipInOut(clipId);
            const auto mixInfo = track->getMixInfo(clipId);
            std::shared_ptr<ClipModel> clipModel = timeline->getClipPtr(clipId);
            if (mixInfo.first.firstClipId != -1 && mixInfo.first.secondClipId != -1 && clipModel) {
                const int offset = clipModel->getMixDuration() - clipModel->getMixCutPosition();
                clipPos += offset;
                clipInOut.first += offset;
            }
            if (mixInfo.second.firstClipId != -1 && mixInfo.second.secondClipId != -1) {
                if (auto partner = timeline->getClipPtr(mixInfo.second.secondClipId)) {
                    clipInOut.second -= partner->getMixCutPosition();
                }
            }
            orderedClips.push_back({clipId, clipPos, clipInOut.first, clipInOut.second, mixInfo.first, clipModel});
        }
        std::sort(orderedClips.begin(), orderedClips.end(), [](const ClipData &a, const ClipData &b) { return a.pos < b.pos; });

        // Blank before each clip from the sorted positions (cursor), not
        // TrackModel::getBlankSizeNearClip: that resolves the clip in the
        // MLT playlists with linear scans (is_blank_at/get_clip_index_at/
        // clip_start), so calling it per clip made export O(clips^2) per
        // track. Positions here are already mix-adjusted, so a mix partner
        // yields blank 0 exactly as the playlist query did.
        int cursor = 0;
        for (const ClipData &clip : orderedClips) {
            const int blankSize = clip.pos > cursor ? clip.pos - cursor : 0;
            cursor = std::max(cursor, clip.pos + (clip.out - clip.in + 1));
            if (blankSize > 0) {
                OTIO_NS::SerializableObject::Retainer<OTIO_NS::Gap> otioGap(
                    new OTIO_NS::Gap(OTIO_NS::TimeRange(OTIO_NS::RationalTime(0.0, fps), OTIO_NS::RationalTime(blankSize, fps))));
                otioTrack->append_child(otioGap);
            }

            if (clip.startMix.firstClipId != -1 && clip.startMix.secondClipId != -1 && clip.clipModel) {
                OTIO_NS::SerializableObject::Retainer<OTIO_NS::Transition> otioTransition(new OTIO_NS::Transition(
                    "Transition", OTIO_NS::Transition::Type::SMPTE_Dissolve,
                    OTIO_NS::RationalTime(clip.clipModel->getMixDuration() - clip.clipModel->getMixCutPosition(), fps),
                    OTIO_NS::RationalTime(clip.startMix.mixOffset, fps)));
                otioTrack->append_child(otioTransition);
            }

            // Media reference.
            OTIO_NS::SerializableObject::Retainer<OTIO_NS::MediaReference> otioMediaReference;
            QString binWireId;
            const QString clipBinId = timeline->getClipBinId(clip.id);
            auto binIt = binInfoCache.find(clipBinId);
            if (binIt == binInfoCache.end()) {
                BinInfo info;
                if (std::shared_ptr<ProjectClip> projectClip = pCore->projectItemModel()->getClipByBinID(clipBinId)) {
                    info.found = true;
                    info.wireId = binClipWireId(projectClip);
                    info.mediaFps = projectClip->getOriginalFps() > 0 ? projectClip->getOriginalFps() : fps;
                    // frameDuration() here is on a loaded bin clip (same
                    // call upstream OtioExport makes), not a fresh title.
                    info.frameDuration = int64_t(projectClip->frameDuration());
                    info.hasUrl = projectClip->hasUrl();
                    info.url = projectClip->url();
                    info.isColor = ClipType::ProducerType::Color == projectClip->clipType();
                    info.name = projectClip->name();
                    if (info.isColor) {
                        info.colorResource = QFileInfo(projectClip->getProducerProperty(QStringLiteral("resource"))).fileName();
                    }
                }
                binIt = binInfoCache.insert(clipBinId, info);
            }
            const BinInfo &binInfo = binIt.value();
            if (binInfo.found) {
                binWireId = binInfo.wireId;
                const OTIO_NS::TimeRange availableRange(OTIO_NS::RationalTime(0, binInfo.mediaFps),
                                                        OTIO_NS::RationalTime(binInfo.frameDuration, binInfo.mediaFps));
                if (binInfo.hasUrl) {
                    otioMediaReference = new OTIO_NS::ExternalReference(binInfo.url.toStdString(), availableRange);
                } else if (binInfo.isColor) {
                    OTIO_NS::AnyDictionary parameters;
                    parameters["color"] = binInfo.colorResource.toStdString();
                    OTIO_NS::AnyDictionary otioParameters;
                    otioParameters["kdenlive"] = parameters;
                    otioMediaReference = new OTIO_NS::GeneratorReference(binInfo.name.toStdString(), "kdenlive:SolidColor", availableRange, otioParameters);
                }
            }

            OTIO_NS::SerializableObject::Retainer<OTIO_NS::Clip> otioClip(
                new OTIO_NS::Clip(timeline->getClipName(clip.id).toStdString(), otioMediaReference.value,
                                  OTIO_NS::TimeRange(OTIO_NS::RationalTime(qMax(0, clip.in), fps),
                                                     // Corrupt in/out must not produce a negative duration.
                                                     OTIO_NS::RationalTime(qMax(1, clip.out - clip.in + 1), fps))));
            {
                OTIO_NS::AnyDictionary mcp;
                mcp["clip_id"] = displayId("clip", clip.id).toStdString();
                if (!binWireId.isEmpty()) {
                    mcp["bin_id"] = binWireId.toStdString();
                }
                OTIO_NS::AnyDictionary kdenlive;
                kdenlive["mcp"] = mcp;
                otioClip->metadata()["kdenlive"] = kdenlive;
            }
            otioTrack->append_child(otioClip);
            ++clipCount;

            if (clip.clipModel) {
                if (std::shared_ptr<MarkerListModel> markerModel = clip.clipModel->getMarkerModel()) {
                    for (const CommentedTime &marker : markerModel->getAllMarkers()) {
                        const int position = marker.time().frames(fps) - clip.in;
                        exportMarker(marker, OTIO_NS::TimeRange(OTIO_NS::RationalTime(position, fps), OTIO_NS::RationalTime(1, fps)),
                                     OTIO_NS::dynamic_retainer_cast<OTIO_NS::Item>(otioClip));
                    }
                }
            }
        }
    }

    // Serialize to a temp sibling, then commit atomically: writing
    // dest directly followed symlinks and truncated a file created
    // after the exists() check.
    const QString tempPath = info.absoluteDir().filePath(
        QStringLiteral(".mcplive-otio-%1.otio").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    OTIO_NS::ErrorStatus otioError;
    const bool written = otioTimeline->to_json_file(tempPath.toStdString(), &otioError);
    if (!written || OTIO_NS::is_error(otioError)) {
        QFile::remove(tempPath);
        const QString details = QString::fromStdString(otioError.details);
        return ToolResult::error(QStringLiteral("OTIO export failed writing %1%2. Check the folder is writable and has space, then retry.")
                                     .arg(path, details.isEmpty() ? QString() : QString(QLatin1String(": ") + details)));
    }
    const QFileInfo writtenInfo(tempPath);
    if (!writtenInfo.exists() || writtenInfo.size() == 0) {
        QFile::remove(tempPath);
        return ToolResult::error(QStringLiteral("OTIO export reported success but %1 is missing/empty. Check the destination folder and retry.").arg(path));
    }
    QString commitError;
    if (!commitTempFile(tempPath, path, overwrite, commitError)) {
        return ToolResult::error(commitError);
    }

    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("export_otio"));
    result.insert(QStringLiteral("path"), path);
    result.insert(QStringLiteral("sequence_id"), sequenceWireId);
    if (!sequenceName.isEmpty()) {
        result.insert(QStringLiteral("sequence_name"), sequenceName);
    }
    result.insert(QStringLiteral("track_count"), int(orderedTrackIds.size()));
    result.insert(QStringLiteral("clip_count"), clipCount);
    result.insert(QStringLiteral("duration_frames"), timeline->duration());
    QJsonObject fpsJson;
    fpsJson.insert(QStringLiteral("num"), fpsInfo.first);
    fpsJson.insert(QStringLiteral("den"), fpsInfo.second);
    result.insert(QStringLiteral("fps"), fpsJson);
    result.insert(QStringLiteral("file_size_bytes"), double(writtenInfo.size()));
    result.insert(QStringLiteral("overwrites_existing"), info.exists());
    return ToolResult::ok(result);
}

namespace {

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

} // namespace

void registerInterchangeExportTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action;
    action.insert(QStringLiteral("type"), QStringLiteral("string"));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("export_otio"), QStringLiteral("import_otio")});
    action.insert(QStringLiteral("description"), QStringLiteral("export_otio: write one sequence as OpenTimelineIO (.otio)."));
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("path"),
                      stringProp(QStringLiteral("Destination .otio file under an allowed write root (MCPLIVE_MCP_ROOTS). Must end in .otio; "
                                                "parent folder must exist.")));
    properties.insert(QStringLiteral("sequence_id"),
                      stringProp(QStringLiteral("sequence:<uuid> to export; omit for the active sequence (see the sequences tool).")));
    QJsonObject overwrite;
    overwrite.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    overwrite.insert(QStringLiteral("description"),
                     QStringLiteral("Replace an existing file at path (default false). True still asks for confirmation "
                                    "(confirm_token) before replacing."));
    properties.insert(QStringLiteral("overwrite"), overwrite);
    QJsonObject dryRun;
    dryRun.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    dryRun.insert(QStringLiteral("description"), QStringLiteral("import_otio: plan only, mutate nothing."));
    properties.insert(QStringLiteral("dry_run"), dryRun);
    QJsonObject expectedRevision;
    expectedRevision.insert(QStringLiteral("type"), QStringLiteral("integer"));
    properties.insert(QStringLiteral("expected_revision"), expectedRevision);
    properties.insert(QStringLiteral("confirm_token"),
                      stringProp(QStringLiteral("Single-use token from a confirmation_required response; repeat the exact same call with it.")));

    QJsonObject inputSchema;
    inputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    inputSchema.insert(QStringLiteral("properties"), properties);
    inputSchema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action"), QStringLiteral("path")});
    inputSchema.insert(QStringLiteral("additionalProperties"), false);

    QJsonObject outputSchema;
    outputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    outputSchema.insert(QStringLiteral("additionalProperties"), true);

    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false); // writes a file; project itself is not mutated
    annotations.insert(QStringLiteral("destructiveHint"), true); // overwrite path
    annotations.insert(QStringLiteral("idempotentHint"), false);
    annotations.insert(QStringLiteral("openWorldHint"), false);

    ToolDef def;
    def.name = QStringLiteral("interchange");
    def.title = QStringLiteral("Interchange (OTIO export)");
    def.description = QStringLiteral("Export a sequence to OpenTimelineIO (.otio) for other editors: tracks (video then audio), clips with "
                                     "ExternalReference target_url and source ranges, gaps, mixes as SMPTE dissolve transitions, guides/clip "
                                     "markers as OTIO markers, RationalTime at the project fps, and metadata.kdenlive.mcp with the MCP "
                                     "sequence/track/clip/bin ids for round-tripping. Does not mutate the project. overwrite defaults to "
                                     "false; replacing a file needs confirmation. Returns {path, sequence_id, track_count, clip_count, "
                                     "duration_frames}.");
    def.inputSchema = inputSchema;
    def.outputSchema = outputSchema;
    def.annotations = annotations;
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("interchange"), args, error)) { auditLog(QStringLiteral("interchange"), args, false); return error; }
        ToolResult result = args.value(QStringLiteral("action")).toString() == QLatin1String("import_otio") ? interchangeImport(args) : handleInterchangeExport(args);
        auditLog(QStringLiteral("interchange"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
