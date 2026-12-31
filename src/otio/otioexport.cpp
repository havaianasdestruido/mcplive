/*
    this file is part of Kdenlive, the Libre Video Editor by KDE
    SPDX-FileCopyrightText: 2024 Darby Johnston <darbyjohnston@yahoo.com>

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "otioexport.h"

#include "bin/model/markerlistmodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "config-kdenlive.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "mainwindow.h"
#include "otioutil.h"
#include "project/projectmanager.h"
#include "timeline2/model/clipmodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "utils/uiutils.h"

#include <KLocalizedString>
#include <KMessageBox>

#include <QApplication>

#include <algorithm>
#include <QFileDialog>

#include <opentimelineio/externalReference.h>
#include <opentimelineio/gap.h>
#include <opentimelineio/generatorReference.h>
#include <opentimelineio/marker.h>
#include <opentimelineio/stack.h>
#include <opentimelineio/transition.h>

OtioExport::OtioExport(QObject *parent)
    : QObject(parent)
{
    // Create exporting dialog, unless the tests are running.
    if (auto window = pCore->window()) {
        m_exportingDialog = new QProgressDialog(window);
        m_exportingDialog->setWindowFlags((m_exportingDialog->windowFlags() | Qt::CustomizeWindowHint) & ~Qt::WindowCloseButtonHint &
                                          ~Qt::WindowSystemMenuHint);
        m_exportingDialog->setMinimumDuration(0);
        m_exportingDialog->setMaximum(0);
        m_exportingDialog->setWindowTitle(i18nc("@title:window", "Exporting OpenTimelineIO"));
        m_exportingDialog->setCancelButton(nullptr);
        m_exportingDialog->setModal(true);
        m_exportingDialog->close();
    }
}

void OtioExport::exportFile(const QString &fileName)
{
    exportTimeline(pCore->currentDoc()->getTimeline(pCore->currentTimelineId()), fileName);
}

void OtioExport::slotExport()
{
    QString fileName = UiUtils::getSaveFileName(pCore->window(), i18n("OpenTimelineIO Export"), pCore->currentDoc()->projectDataFolder(),
                                                QStringLiteral("%1 (*.otio)").arg(i18n("OpenTimelineIO Project")), QStringLiteral(".otio"));
    if (fileName.isNull()) {
        return;
    }
    // Ensure the file gets a .otio extension
    if (!fileName.endsWith(QStringLiteral(".otio"), Qt::CaseInsensitive)) {
        fileName += ".otio";
    }
    exportFile(fileName);
}

void OtioExport::exportTimeline(const std::shared_ptr<TimelineItemModel> &timeline, const QString &fileName)
{
    // Show the exporting dialog.
    m_exportingProgress = 0;
    if (m_exportingDialog) {
        m_exportingDialog->reset();
        m_exportingDialog->show();
        m_exportingDialog->setMaximum(timeline->getClipsCount());
    }

    // Create the OTIO timeline.
    OTIO_NS::SerializableObject::Retainer<OTIO_NS::Timeline> otioTimeline(new OTIO_NS::Timeline);
    OTIO_NS::AnyDictionary otioMetadata;
    otioMetadata["version"] = std::string(KDENLIVE_VERSION);
    otioTimeline->metadata()["kdenlive"] = otioMetadata;

    // Export guides as OTIO markers.
    const double fps = projectFps();
    m_fps = fps;
    m_binClipCache.clear();
    for (const CommentedTime &marker : timeline->getGuideModel()->getAllMarkers()) {
        const int position = marker.time().frames(fps);
        exportMarker(marker, OTIO_NS::TimeRange(OTIO_NS::RationalTime(position, fps), OTIO_NS::RationalTime(1, fps)), otioTimeline->tracks());
    }

    QList<int> orderedTrackIds = getOtioExportTrackOrder(timeline);
    for (int trackId : orderedTrackIds) {
        std::shared_ptr<TrackModel> track = timeline->getTrackById(trackId);
        exportTrack(timeline, trackId, track, otioTimeline);
    }

    // Write the OTIO timeline to disk.
    OTIO_NS::ErrorStatus otioError;
    bool r = otioTimeline->to_json_file(fileName.toStdString(), &otioError);
    if (m_exportingDialog) {
        m_exportingDialog->setValue(timeline->getClipsCount());
        m_exportingDialog->close();
    }
    if (!r || OTIO_NS::is_error(otioError)) {
        if (pCore->window()) {
            KMessageBox::error(qApp->activeWindow(), QString::fromStdString(otioError.details), i18n("Error exporting OpenTimelineIO file"));
        } else {
            qWarning() << "Error exporting OpenTimelineIO file:" << QString::fromStdString(otioError.details);
        }
        return;
    }
}

void OtioExport::exportTrack(const std::shared_ptr<TimelineItemModel> &timeline, int trackId, const std::shared_ptr<TrackModel> &track,
                             OTIO_NS::SerializableObject::Retainer<OTIO_NS::Timeline> &otioTimeline)
{
    // Create the OTIO track.
    const double fps = m_fps;
    std::string trackKind = OTIO_NS::Track::Kind::video;
    if (timeline->isAudioTrack(trackId)) {
        trackKind = OTIO_NS::Track::Kind::audio;
    } else if (timeline->isSubtitleTrack(trackId)) {
        trackKind = "Subtitle";
    }
    const QString trackName = track->getProperty(QStringLiteral("kdenlive:track_name")).toString();
    OTIO_NS::SerializableObject::Retainer<OTIO_NS::Track> otioTrack(new OTIO_NS::Track(
        trackName.toStdString(), OTIO_NS::TimeRange(OTIO_NS::RationalTime(0.0, fps), OTIO_NS::RationalTime(track->trackDuration(), fps)), trackKind));
    otioTimeline->tracks()->append_child(otioTrack);

    // Order clips by their position. If there are any mixes, we adjust the
    // clip in and out points to remove overlaps.
    std::vector<ClipData> orderedClips;
    orderedClips.reserve(size_t(track->getClipsCount()));
    for (int i = 0; i < track->getClipsCount(); ++i) {
        const int clipId = track->getClipByRow(i);
        int clipPos = timeline->getClipPosition(clipId);
        std::pair<int, int> clipInOut = timeline->getClipInOut(clipId);
        const auto mixInfo = track->getMixInfo(clipId);
        ClipData data;
        data.id = clipId;
        if (auto clipModel = timeline->getClipPtr(clipId)) {
            data.markerModel = clipModel->getMarkerModel();
            if (mixInfo.first.firstClipId != -1 && mixInfo.first.secondClipId != -1) {
                const int offset = clipModel->getMixDuration() - clipModel->getMixCutPosition();
                clipPos += offset;
                clipInOut.first += offset;
                data.hasStartMix = true;
                data.transitionIn = offset;
                data.transitionOut = mixInfo.first.mixOffset;
            }
        }
        if (mixInfo.second.firstClipId != -1 && mixInfo.second.secondClipId != -1) {
            auto clipModel = timeline->getClipPtr(mixInfo.second.secondClipId);
            clipInOut.second -= clipModel->getMixCutPosition();
        }
        data.pos = clipPos;
        data.in = clipInOut.first;
        data.out = clipInOut.second;
        orderedClips.push_back(std::move(data));
    }
    std::sort(orderedClips.begin(), orderedClips.end(), [](const ClipData &a, const ClipData &b) { return a.pos < b.pos; });

    // Export clips, gaps, and transitions. Blank size comes from a cursor
    // over the sorted, mix-adjusted positions: getBlankSizeNearClip does
    // linear MLT playlist scans per call, making export O(clips^2) per
    // track on large projects.
    int cursor = 0;
    for (const auto &clip : orderedClips) {

        // OTIO explicitly represents gaps.
        const int blankSize = clip.pos > cursor ? clip.pos - cursor : 0;
        cursor = std::max(cursor, clip.pos + (clip.out - clip.in + 1));
        if (blankSize > 0) {
            OTIO_NS::SerializableObject::Retainer<OTIO_NS::Gap> otioGap(
                new OTIO_NS::Gap(OTIO_NS::TimeRange(OTIO_NS::RationalTime(0.0, fps), OTIO_NS::RationalTime(blankSize, fps))));
            otioTrack->append_child(otioGap);
        }

        // Convert mixes to OTIO transitions.
        if (clip.hasStartMix) {
            OTIO_NS::SerializableObject::Retainer<OTIO_NS::Transition> otioTransition(new OTIO_NS::Transition(
                "Transition", OTIO_NS::Transition::Type::SMPTE_Dissolve, OTIO_NS::RationalTime(clip.transitionIn, fps),
                OTIO_NS::RationalTime(clip.transitionOut, fps)));
            otioTrack->append_child(otioTransition);
        }

        exportClip(timeline, clip, otioTrack);
    }
}

void OtioExport::exportClip(const std::shared_ptr<TimelineItemModel> &timeline, const ClipData &clip,
                            OTIO_NS::SerializableObject::Retainer<OTIO_NS::Track> &otioTrack)
{
    // Create the OTIO media reference.
    OTIO_NS::SerializableObject::Retainer<OTIO_NS::MediaReference> otioMediaReference;
    const QString clipBinId = timeline->getClipBinId(clip.id);
    auto binIt = m_binClipCache.find(clipBinId);
    if (binIt == m_binClipCache.end()) {
        binIt = m_binClipCache.insert(clipBinId, pCore->projectItemModel()->getClipByBinID(clipBinId));
    }
    if (std::shared_ptr<ProjectClip> projectClip = binIt.value()) {
        const double mediaFps = projectClip->getOriginalFps() > 0 ? projectClip->getOriginalFps() : m_fps;
        const OTIO_NS::TimeRange otioAvailableRange(OTIO_NS::RationalTime(0, mediaFps), OTIO_NS::RationalTime(projectClip->frameDuration(), mediaFps));

        if (projectClip->hasUrl()) {

            // Create an OTIO external reference.
            otioMediaReference = new OTIO_NS::ExternalReference(projectClip->url().toStdString(), otioAvailableRange);
        } else if (ClipType::ProducerType::Color == projectClip->clipType()) {

            // Create an OTIO generator reference.
            //
            // Note that the OTIO generator "kind" and "parameters" are not
            // standardized, so we use the "kdenlive" namespace/prefix to
            // indicate these values are specific to kdenlive.
            OTIO_NS::AnyDictionary otioParameters;
            OTIO_NS::AnyDictionary parameters;
            parameters["color"] = QFileInfo(projectClip->getProducerProperty("resource")).fileName().toStdString();
            otioParameters["kdenlive"] = parameters;
            otioMediaReference = new OTIO_NS::GeneratorReference(projectClip->name().toStdString(), "kdenlive:SolidColor", otioAvailableRange, otioParameters);
        }
    }

    // Create the OTIO clip.
    const double fps = m_fps;
    OTIO_NS::SerializableObject::Retainer<OTIO_NS::Clip> otioClip(
        new OTIO_NS::Clip(timeline->getClipName(clip.id).toStdString(), otioMediaReference.value,
                          OTIO_NS::TimeRange(OTIO_NS::RationalTime(clip.in, fps), OTIO_NS::RationalTime(std::max(1, clip.out - clip.in + 1), fps))));
    otioTrack->append_child(otioClip);

    // Create the OTIO markers (markerModel captured in exportTrack).
    if (clip.markerModel) {
        for (const CommentedTime &marker : clip.markerModel->getAllMarkers()) {
            const int position = marker.time().frames(fps) - clip.in;
            exportMarker(marker, OTIO_NS::TimeRange(OTIO_NS::RationalTime(position, fps), OTIO_NS::RationalTime(1, fps)),
                         OTIO_NS::dynamic_retainer_cast<OTIO_NS::Item>(otioClip));
        }
    }

    // Update the progress.
    ++m_exportingProgress;
    if (m_exportingDialog) {
        m_exportingDialog->setValue(m_exportingProgress);
    }
}

void OtioExport::exportMarker(const CommentedTime &marker, const OTIO_NS::TimeRange &otioRange,
                              const OTIO_NS::SerializableObject::Retainer<OTIO_NS::Item> &otioItem)
{
    OTIO_NS::SerializableObject::Retainer<OTIO_NS::Marker> otioMarker(new OTIO_NS::Marker);
    otioMarker->set_comment(marker.comment().toStdString());
    otioMarker->set_marked_range(otioRange);
    otioMarker->set_color(toOtioMarkerColor(marker.markerType()));

    OTIO_NS::AnyDictionary otioMetadata;
    otioMetadata["type"] = static_cast<int64_t>(marker.markerType());
    otioMarker->metadata()["kdenlive"] = otioMetadata;

    otioItem->markers().push_back(otioMarker);
}

double OtioExport::projectFps() const
{
    const std::pair<int, int> fps = pCore->getProjectFpsInfo();
    return fps.second > 0 ? (fps.first / static_cast<double>(fps.second)) : 24.0;
}

QList<int> OtioExport::getOtioExportTrackOrder(const std::shared_ptr<TimelineItemModel> &timeline)
{
    QList<int> orderedTrackIds;
    QList<int> audioTrackIds;
    const int tracksCount = timeline->getTracksCount();
    for (int index = 0; index < tracksCount; index++) {
        const int trackId = timeline->getTrackIndexFromPosition(index);
        if (timeline->isAudioTrack(trackId)) {
            audioTrackIds.append(trackId);
        } else {
            orderedTrackIds.append(trackId);
        }
    }
    std::reverse(audioTrackIds.begin(), audioTrackIds.end());
    orderedTrackIds << audioTrackIds;
    return orderedTrackIds;
}
