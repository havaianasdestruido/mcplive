/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "writetools_audio.h"

#include "assets/model/assetparametermodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "mcp/ids.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "timeline2/model/timelineitemmodel.hpp"
#include "undohelper.hpp"

#include <QFileInfo>
#include <QModelIndex>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <cmath>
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

ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore->currentDoc();
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (project tool, action=open), then retry.");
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
            out.error = QStringLiteral("sequence_id '%1' is not valid. Use sequence:<uuid> as returned by the sequences tool.").arg(sequenceId);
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
        out.error = QStringLiteral("Sequence %1 is not loaded. List sequences with the sequences tool and pass a loaded sequence_id, or omit it.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces));
    }
    return out;
}

bool resolveClip(const TimelineItemModel &model, const QJsonObject &args, int &clipId, ToolResult &error)
{
    const QString text = args.value(QStringLiteral("clip_id")).toString().trimmed();
    if (text.isEmpty()) {
        error = ToolResult::error(QStringLiteral("clip_id is required for this action. Call timeline_get and pass a clip id (clip:<uuid>)."));
        return false;
    }
    const auto resolved = resolveId(text);
    if (!resolved.has_value() || resolved->kind != QLatin1String("clip") || resolved->sessionId < 0 || !model.isClip(resolved->sessionId)) {
        error = ToolResult::error(
            QStringLiteral("stale_id: clip_id '%1' does not name a clip in this sequence. Re-list with timeline_get and retry.").arg(text));
        return false;
    }
    clipId = resolved->sessionId;
    return true;
}

bool resolveTrack(const TimelineItemModel &model, const QJsonObject &args, const QString &key, int &trackId, ToolResult &error)
{
    const QString text = args.value(key).toString().trimmed();
    if (text.isEmpty()) {
        error = ToolResult::error(QStringLiteral("%1 is required for this action. Call timeline_get and pass a track id (track:<uuid>).").arg(key));
        return false;
    }
    const auto resolved = resolveId(text);
    if (!resolved.has_value() || resolved->kind != QLatin1String("track") || resolved->sessionId < 0 || !model.isTrack(resolved->sessionId)) {
        error = ToolResult::error(QStringLiteral("%1 '%2' does not name a track in this sequence. Re-list with timeline_get and retry.").arg(key, text));
        return false;
    }
    trackId = resolved->sessionId;
    return true;
}

/** Effect stack for the clip_id or track_id target (exactly one). */
std::shared_ptr<EffectStackModel> targetStack(TimelineItemModel &model, const QJsonObject &args, QString &targetDesc, ToolResult &error)
{
    const bool hasClip = !args.value(QStringLiteral("clip_id")).toString().trimmed().isEmpty();
    const bool hasTrack = !args.value(QStringLiteral("track_id")).toString().trimmed().isEmpty();
    if (hasClip == hasTrack) {
        error = ToolResult::error(QStringLiteral("Pass exactly one of clip_id or track_id to say what to adjust (ids from timeline_get)."));
        return nullptr;
    }
    if (hasClip) {
        int clipId = -1;
        if (!resolveClip(model, args, clipId, error)) {
            return nullptr;
        }
        targetDesc = QString(QLatin1String("clip:") + QString::number(clipId));
        return model.getClipEffectStackModel(clipId);
    }
    int trackId = -1;
    if (!resolveTrack(model, args, QStringLiteral("track_id"), trackId, error)) {
        return nullptr;
    }
    if (!model.isAudioTrack(trackId)) {
        error = ToolResult::error(QStringLiteral("track_id names a video track; audio adjustments need an audio track (see kind in timeline_get)."));
        return nullptr;
    }
    targetDesc = QString(QLatin1String("track:") + QString::number(trackId));
    return model.getTrackEffectStackModel(trackId);
}

/** Find or (when @p create) append an effect; appendEffect pushes its own
 *  undo command, which joins the runMutation macro. */
std::shared_ptr<AssetParameterModel> effectById(const std::shared_ptr<EffectStackModel> &stack, const QString &effectId, bool create)
{
    if (!stack) {
        return nullptr;
    }
    auto effect = stack->getAssetModelById(effectId);
    if (!effect && create) {
        stack->plugBuiltinEffects();
        effect = stack->getAssetModelById(effectId);
        if (!effect && stack->appendEffect(effectId)) {
            effect = stack->getAssetModelById(effectId);
        }
    }
    return effect;
}

QString paramValue(const std::shared_ptr<AssetParameterModel> &effect, const QString &name)
{
    if (!effect) {
        return QString();
    }
    for (const auto &pair : effect->getAllParameters()) {
        if (pair.first == name) {
            return pair.second.toString();
        }
    }
    return QString();
}

/** Set one effect parameter as an undoable step (old value restored). */
void setParamUndoable(const std::shared_ptr<AssetParameterModel> &effect, const QString &name, const QString &value, const QString &label)
{
    const QString before = paramValue(effect, name);
    const QString beforeDisable = paramValue(effect, QStringLiteral("disable"));
    auto apply = [effect, name](const QString &v, const QString &disable) {
        effect->setParameter(name, v);
        if (!disable.isEmpty()) {
            effect->setParameter(QStringLiteral("disable"), disable);
        }
        return true;
    };
    apply(value, QStringLiteral("0")); // adjusting audio implies enabling it
    pCore->undoStack()->push(new FunctionalUndoCommand(
        [apply, before, beforeDisable]() { return apply(before, beforeDisable); },
        [apply, value]() { return apply(value, QStringLiteral("0")); }, label));
}

bool numberArg(const QJsonObject &args, const QString &key, double min, double max, double &value, ToolResult &error)
{
    if (!args.contains(key)) {
        error = ToolResult::error(QStringLiteral("%1 is required (number %2..%3).").arg(key).arg(min).arg(max));
        return false;
    }
    value = args.value(key).toDouble();
    if (value < min || value > max) {
        error = ToolResult::error(QStringLiteral("%1 %2 is out of range: must be %3..%4. Retry inside that range.").arg(key).arg(value).arg(min).arg(max));
        return false;
    }
    return true;
}

QJsonObject baseResult(const ResolvedTimeline &timeline, const QString &action)
{
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + timeline.uuid.toString(QUuid::WithoutBraces)));
    return out;
}

QJsonObject audioState(TimelineItemModel &model, const QJsonObject &args, ToolResult &error)
{
    QString target;
    auto stack = targetStack(model, args, target, error);
    if (!stack) {
        return {};
    }
    QJsonObject state;
    state.insert(QStringLiteral("target"), target);
    auto volume = effectById(stack, QStringLiteral("volume"), false);
    const QString level = paramValue(volume, QStringLiteral("level"));
    state.insert(QStringLiteral("volume_db"), level.isEmpty() || level.contains(QLatin1Char('=')) ? QJsonValue::Null : QJsonValue(level.toDouble()));
    state.insert(QStringLiteral("volume_keyframed"), level.contains(QLatin1Char('=')));
    auto pan = effectById(stack, QStringLiteral("audiopan"), false);
    const QString start = paramValue(pan, QStringLiteral("start"));
    state.insert(QStringLiteral("pan"), start.isEmpty() || start.contains(QLatin1Char('=')) ? QJsonValue::Null : QJsonValue(start.toDouble() * 2.0 - 1.0));
    state.insert(QStringLiteral("fade_in_frames"), stack->getFadePosition(true));
    state.insert(QStringLiteral("fade_out_frames"), stack->getFadePosition(false));
    return state;
}

// --------------------------------------------------------------- loudness

/** Integrated loudness (LUFS) of a media file via ffmpeg loudnorm
 *  analysis. Returns false + teaching error when ffmpeg/file fails. */
bool measureLoudness(const QString &path, double &lufs, double &truePeak, ToolResult &error)
{
    QProcess ffmpeg;
    ffmpeg.start(QStringLiteral("ffmpeg"),
                 {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-i"), path, QStringLiteral("-vn"),
                  QStringLiteral("-af"), QStringLiteral("loudnorm=print_format=json"), QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")});
    if (!ffmpeg.waitForStarted(5000)) {
        error = ToolResult::error(QStringLiteral("ffmpeg was not found on PATH; loudness measurement needs ffmpeg (loudnorm). Install ffmpeg or set volume_db manually with set_volume."));
        return false;
    }
    if (!ffmpeg.waitForFinished(120000)) {
        ffmpeg.kill();
        error = ToolResult::error(QStringLiteral("ffmpeg loudness analysis timed out after 120s for %1. Try a shorter clip.").arg(path));
        return false;
    }
    const QString output = QString::fromUtf8(ffmpeg.readAllStandardError());
    const int jsonStart = output.lastIndexOf(QLatin1Char('{'));
    const int jsonEnd = output.lastIndexOf(QLatin1Char('}'));
    if (jsonStart < 0 || jsonEnd <= jsonStart) {
        error = ToolResult::error(QStringLiteral("Could not measure loudness of %1 (no audio stream, or ffmpeg failed). Check the clip has audio with media_probe.").arg(path));
        return false;
    }
    const QJsonObject measured = QJsonDocument::fromJson(output.mid(jsonStart, jsonEnd - jsonStart + 1).toUtf8()).object();
    bool ok = false;
    lufs = measured.value(QStringLiteral("input_i")).toString().toDouble(&ok);
    truePeak = measured.value(QStringLiteral("input_tp")).toString().toDouble();
    if (!ok || !std::isfinite(lufs)) {
        error = ToolResult::error(QStringLiteral("Loudness of %1 is not measurable (silence?). Set volume_db manually with set_volume.").arg(path));
        return false;
    }
    return true;
}

QString clipSourcePath(TimelineItemModel &model, int clipId)
{
    const QString binId = model.getClipBinId(clipId);
    if (binId.isEmpty() || !pCore->projectItemModel()) {
        return QString();
    }
    auto clip = pCore->projectItemModel()->getClipByBinID(binId);
    return clip ? clip->url() : QString();
}

// ------------------------------------------------------------------- tool

ToolResult audioEdit(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();

    if (action == QLatin1String("get") || action == QLatin1String("loudness_measure")) {
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        QJsonObject out = baseResult(timeline, action);
        if (action == QLatin1String("get")) {
            ToolResult error;
            const QJsonObject state = audioState(*timeline.model, args, error);
            if (state.isEmpty()) {
                return error;
            }
            out.insert(QStringLiteral("audio"), state);
            return ToolResult::ok(out);
        }
        int clipId = -1;
        ToolResult error;
        if (!resolveClip(*timeline.model, args, clipId, error)) {
            return error;
        }
        const QString path = clipSourcePath(*timeline.model, clipId);
        if (path.isEmpty() || !QFileInfo::exists(path)) {
            return ToolResult::error(QStringLiteral("Clip source file not found on disk (%1); relink media first, then measure.").arg(path));
        }
        double lufs = 0;
        double truePeak = 0;
        if (!measureLoudness(path, lufs, truePeak, error)) {
            return error;
        }
        out.insert(QStringLiteral("clip_id"), QString(QLatin1String("clip:") + QString::number(clipId)));
        out.insert(QStringLiteral("integrated_lufs"), lufs);
        out.insert(QStringLiteral("true_peak_dbtp"), truePeak);
        out.insert(QStringLiteral("note"), QStringLiteral("Measured on the whole source file with ffmpeg loudnorm; clip in/out trimming is not applied."));
        return ToolResult::ok(out);
    }

    return runMutation(QStringLiteral("audio_edit"), args, [&args, &action](bool dryRun) -> ToolResult {
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        TimelineItemModel &model = *timeline.model;
        QJsonObject out = baseResult(timeline, action);
        ToolResult error;

        if (action == QLatin1String("set_volume") || action == QLatin1String("set_pan")) {
            const bool volume = action == QLatin1String("set_volume");
            double value = 0;
            if (!numberArg(args, volume ? QStringLiteral("db") : QStringLiteral("pan"), volume ? -100.0 : -1.0, volume ? 50.0 : 1.0, value, error)) {
                return error;
            }
            QString target;
            auto stack = targetStack(model, args, target, error);
            if (!stack) {
                return error;
            }
            out.insert(QStringLiteral("target"), target);
            out.insert(volume ? QStringLiteral("volume_db") : QStringLiteral("pan"), value);
            if (dryRun) {
                out.insert(QStringLiteral("audio_before"), audioState(model, args, error));
                return ToolResult::ok(out);
            }
            auto effect = effectById(stack, volume ? QStringLiteral("volume") : QStringLiteral("audiopan"), true);
            if (!effect) {
                return ToolResult::error(QStringLiteral("Could not create the %1 effect on %2 (video-only clip?). Pick a clip/track with audio.")
                                             .arg(volume ? QStringLiteral("volume") : QStringLiteral("pan"), target));
            }
            if (volume) {
                setParamUndoable(effect, QStringLiteral("level"), QString::number(value, 'f', 2), QStringLiteral("Set Volume"));
            } else {
                // audiopan "start" is 0..1 (0=left, 0.5=center, 1=right)
                setParamUndoable(effect, QStringLiteral("start"), QString::number((value + 1.0) / 2.0, 'f', 4), QStringLiteral("Set Pan"));
            }
            out.insert(QStringLiteral("audio"), audioState(model, args, error));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("set_fade")) {
            int clipId = -1;
            if (!resolveClip(model, args, clipId, error)) {
                return error;
            }
            const bool hasIn = args.contains(QStringLiteral("fade_in_frames"));
            const bool hasOut = args.contains(QStringLiteral("fade_out_frames"));
            if (!hasIn && !hasOut) {
                return ToolResult::error(QStringLiteral("Pass fade_in_frames and/or fade_out_frames (integer >= 0; 0 removes that fade)."));
            }
            const int fadeIn = args.value(QStringLiteral("fade_in_frames")).toInt(0);
            const int fadeOut = args.value(QStringLiteral("fade_out_frames")).toInt(0);
            const std::pair<int, int> inOut = model.getClipInOut(clipId);
            const int duration = inOut.second - inOut.first + 1;
            if (fadeIn < 0 || fadeOut < 0 || fadeIn > duration || fadeOut > duration) {
                return ToolResult::error(
                    QStringLiteral("Fade lengths must be 0..%1 frames (this clip's duration); got in=%2 out=%3.").arg(duration).arg(fadeIn).arg(fadeOut));
            }
            out.insert(QStringLiteral("clip_id"), QString(QLatin1String("clip:") + QString::number(clipId)));
            out.insert(QStringLiteral("fade_in_frames"), fadeIn);
            out.insert(QStringLiteral("fade_out_frames"), fadeOut);
            if (dryRun) {
                return ToolResult::ok(out);
            }
            auto stack = model.getClipEffectStackModel(clipId);
            if (!stack) {
                return ToolResult::error(QStringLiteral("Clip has no effect stack; pick a clip with audio."));
            }
            if (hasIn) {
                if (fadeIn == 0) {
                    stack->removeFade(true);
                } else if (!stack->adjustFadeLength(fadeIn, true, true, false, true)) {
                    return ToolResult::error(QStringLiteral("The timeline refused a %1-frame audio fade in. Check the clip has audio and retry.").arg(fadeIn));
                }
            }
            if (hasOut) {
                if (fadeOut == 0) {
                    stack->removeFade(false);
                } else if (!stack->adjustFadeLength(fadeOut, false, true, false, true)) {
                    return ToolResult::error(QStringLiteral("The timeline refused a %1-frame audio fade out. Check the clip has audio and retry.").arg(fadeOut));
                }
            }
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("set_mute") || action == QLatin1String("set_solo")) {
            int trackId = -1;
            if (!resolveTrack(model, args, QStringLiteral("track_id"), trackId, error)) {
                return error;
            }
            if (!model.isAudioTrack(trackId)) {
                return ToolResult::error(QStringLiteral("track_id names a video track; mute/solo need an audio track."));
            }
            const QString field = action == QLatin1String("set_mute") ? QStringLiteral("muted") : QStringLiteral("solo");
            if (!args.contains(field)) {
                return ToolResult::error(QStringLiteral("%1 (true/false) is required for action %2.").arg(field, action));
            }
            const bool value = args.value(field).toBool();
            // Solo is emulated (MLT has no solo): mute every other audio
            // track; solo=false unmutes all audio tracks. Documented in
            // the tool description; one undo restores all tracks.
            QList<int> affected;
            if (action == QLatin1String("set_mute")) {
                affected.append(trackId);
            } else {
                for (int id : model.getTracksIds(true)) {
                    if (value ? id != trackId : true) {
                        affected.append(id);
                    }
                }
            }
            QJsonArray affectedJson;
            for (int id : affected) {
                affectedJson.append(QString(QLatin1String("track:") + QString::number(id)));
            }
            out.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(trackId)));
            out.insert(field, value);
            out.insert(QStringLiteral("affected_tracks"), affectedJson);
            if (dryRun) {
                return ToolResult::ok(out);
            }
            for (int id : affected) {
                const bool mute = action == QLatin1String("set_mute") ? value : value;
                const int before = model.getTrackProperty(id, QStringLiteral("hide")).toInt();
                const int after = mute ? (before | 2) : (before & ~2);
                if (after == before) {
                    continue;
                }
                model.setTrackProperty(id, QStringLiteral("hide"), QString::number(after));
                Fun undo = [&model, id, before]() {
                    model.setTrackProperty(id, QStringLiteral("hide"), QString::number(before));
                    return true;
                };
                Fun redo = [&model, id, after]() {
                    model.setTrackProperty(id, QStringLiteral("hide"), QString::number(after));
                    return true;
                };
                pCore->undoStack()->push(new FunctionalUndoCommand(undo, redo, QStringLiteral("Mute Track")));
            }
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("loudness_adjust")) {
            int clipId = -1;
            if (!resolveClip(model, args, clipId, error)) {
                return error;
            }
            double target = -23.0;
            if (args.contains(QStringLiteral("target_lufs")) && !numberArg(args, QStringLiteral("target_lufs"), -50.0, -10.0, target, error)) {
                return error;
            }
            const QString path = clipSourcePath(model, clipId);
            if (path.isEmpty() || !QFileInfo::exists(path)) {
                return ToolResult::error(QStringLiteral("Clip source file not found on disk (%1); relink media first, then adjust.").arg(path));
            }
            double lufs = 0;
            double truePeak = 0;
            if (!measureLoudness(path, lufs, truePeak, error)) {
                return error;
            }
            const double gain = qBound(-100.0, target - lufs, 50.0);
            out.insert(QStringLiteral("clip_id"), QString(QLatin1String("clip:") + QString::number(clipId)));
            out.insert(QStringLiteral("integrated_lufs"), lufs);
            out.insert(QStringLiteral("true_peak_dbtp"), truePeak);
            out.insert(QStringLiteral("target_lufs"), target);
            out.insert(QStringLiteral("would_apply_db"), gain);
            out.insert(QStringLiteral("note"),
                       QStringLiteral("Gain is applied as clip volume (replacing current level); measured on the whole source file. Watch true_peak_dbtp + gain for clipping."));
            if (dryRun) {
                return ToolResult::ok(out);
            }
            auto stack = model.getClipEffectStackModel(clipId);
            auto effect = effectById(stack, QStringLiteral("volume"), true);
            if (!effect) {
                return ToolResult::error(QStringLiteral("Could not create the volume effect on this clip (video-only?). Pick a clip with audio."));
            }
            setParamUndoable(effect, QStringLiteral("level"), QString::number(gain, 'f', 2), QStringLiteral("Loudness Adjust"));
            out.insert(QStringLiteral("applied_db"), gain);
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("ducking")) {
            int musicTrack = -1;
            int voiceTrack = -1;
            if (!resolveTrack(model, args, QStringLiteral("track_id"), musicTrack, error) ||
                !resolveTrack(model, args, QStringLiteral("voice_track_id"), voiceTrack, error)) {
                return error;
            }
            if (musicTrack == voiceTrack) {
                return ToolResult::error(QStringLiteral("track_id (music) and voice_track_id must be different tracks."));
            }
            double amount = -12.0;
            if (args.contains(QStringLiteral("amount_db")) && !numberArg(args, QStringLiteral("amount_db"), -30.0, 0.0, amount, error)) {
                return error;
            }
            const int attack = qBound(0, args.value(QStringLiteral("attack_frames")).toInt(6), 250);
            const int release = qBound(0, args.value(QStringLiteral("release_frames")).toInt(12), 250);
            // Voice spans from clips on the voice track.
            QVector<std::pair<int, int>> spans;
            const QModelIndex trackIndex = model.makeTrackIndexFromID(voiceTrack);
            for (int row = 0; row < model.rowCount(trackIndex); ++row) {
                const int clipId = model.data(model.index(row, 0, trackIndex), TimelineModel::ItemIdRole).toInt();
                if (!model.isClip(clipId)) {
                    continue;
                }
                const int pos = model.getClipPosition(clipId);
                const std::pair<int, int> inOut = model.getClipInOut(clipId);
                spans.append({pos, pos + (inOut.second - inOut.first)});
            }
            if (spans.isEmpty()) {
                return ToolResult::error(QStringLiteral("Voice track has no clips, so there is nothing to duck under. Pick the track with dialogue clips."));
            }
            std::sort(spans.begin(), spans.end());
            // Static keyframe envelope on the music track volume: 0 dB
            // outside voice spans, amount_db inside, linear attack/release.
            QStringList keyframes;
            auto addKey = [&keyframes](int frame, double db) {
                keyframes.append(QStringLiteral("%1=%2").arg(qMax(0, frame)).arg(db, 0, 'f', 2));
            };
            addKey(0, 0.0);
            for (const auto &span : spans) {
                addKey(span.first - attack, 0.0);
                addKey(span.first, amount);
                addKey(span.second, amount);
                addKey(span.second + release, 0.0);
            }
            out.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(musicTrack)));
            out.insert(QStringLiteral("voice_track_id"), QString(QLatin1String("track:") + QString::number(voiceTrack)));
            out.insert(QStringLiteral("amount_db"), amount);
            out.insert(QStringLiteral("voice_spans"), int(spans.size()));
            out.insert(QStringLiteral("keyframes"), int(keyframes.size()));
            out.insert(QStringLiteral("note"),
                       QStringLiteral("Simplified static ducking: volume keyframes dip during voice-clip spans; it replaces the music track volume envelope and does not react to actual voice level."));
            if (dryRun) {
                return ToolResult::ok(out);
            }
            auto stack = model.getTrackEffectStackModel(musicTrack);
            auto effect = effectById(stack, QStringLiteral("volume"), true);
            if (!effect) {
                return ToolResult::error(QStringLiteral("Could not create the volume effect on the music track."));
            }
            setParamUndoable(effect, QStringLiteral("level"), keyframes.join(QLatin1Char(';')), QStringLiteral("Ducking"));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("extract_audio")) {
            int clipId = -1;
            if (!resolveClip(model, args, clipId, error)) {
                return error;
            }
            const QString path = args.value(QStringLiteral("path")).toString().trimmed();
            if (path.isEmpty()) {
                return ToolResult::error(QStringLiteral("path is required for extract_audio (e.g. /home/user/clip.wav; wav/mp3/flac by extension)."));
            }
            const QString suffix = QFileInfo(path).suffix().toLower();
            if (suffix != QLatin1String("wav") && suffix != QLatin1String("mp3") && suffix != QLatin1String("flac")) {
                return ToolResult::error(QStringLiteral("path must end in .wav, .mp3 or .flac, got '%1'.").arg(path));
            }
            if (!pathAllowed(path, true)) {
                return ToolResult::error(QStringLiteral("Path is outside the allowed roots for writing: %1. Use a path under an allowed root (MCPLIVE_MCP_ROOTS).").arg(path));
            }
            const QString source = clipSourcePath(model, clipId);
            if (source.isEmpty() || !QFileInfo::exists(source)) {
                return ToolResult::error(QStringLiteral("Clip source file not found on disk (%1); relink media first.").arg(source));
            }
            const double fps = pCore->getCurrentFps();
            const std::pair<int, int> inOut = model.getClipInOut(clipId);
            const double startSec = fps > 0 ? inOut.first / fps : 0;
            const double durationSec = fps > 0 ? (inOut.second - inOut.first + 1) / fps : 0;
            out.insert(QStringLiteral("clip_id"), QString(QLatin1String("clip:") + QString::number(clipId)));
            out.insert(QStringLiteral("path"), path);
            out.insert(QStringLiteral("undoable"), false);
            if (QFileInfo::exists(path) && args.value(QStringLiteral("confirm_token")).toString().isEmpty() && !dryRun) {
                out.insert(QStringLiteral("requires_confirmation"), true);
                out.insert(QStringLiteral("confirm_token"), issueConfirmToken(QStringLiteral("audio_edit"), out));
                out.insert(QStringLiteral("hint"), QStringLiteral("File exists. Re-call with the same arguments plus confirm_token to overwrite."));
                return ToolResult::ok(out);
            }
            if (dryRun) {
                out.insert(QStringLiteral("would_extract"), true);
                out.insert(QStringLiteral("start_seconds"), startSec);
                out.insert(QStringLiteral("duration_seconds"), durationSec);
                return ToolResult::ok(out);
            }
            QProcess ffmpeg;
            ffmpeg.start(QStringLiteral("ffmpeg"),
                         {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"), QStringLiteral("-ss"), QString::number(startSec, 'f', 3),
                          QStringLiteral("-i"), source, QStringLiteral("-t"), QString::number(durationSec, 'f', 3), QStringLiteral("-vn"), path});
            if (!ffmpeg.waitForStarted(5000)) {
                return ToolResult::error(QStringLiteral("ffmpeg was not found on PATH; extract_audio needs ffmpeg."));
            }
            if (!ffmpeg.waitForFinished(120000) || ffmpeg.exitCode() != 0 || !QFileInfo::exists(path)) {
                return ToolResult::error(QStringLiteral("ffmpeg failed to extract audio to %1. Check the clip has an audio stream (media_probe) and the folder is writable.").arg(path));
            }
            out.insert(QStringLiteral("extracted"), true);
            out.insert(QStringLiteral("size_bytes"), double(QFileInfo(path).size()));
            return ToolResult::ok(out);
        }

        return ToolResult::error(QStringLiteral("Unknown action '%1'. Use one of: get, set_volume, set_pan, set_fade, set_mute, set_solo, loudness_measure, "
                                                "loudness_adjust, ducking, extract_audio.")
                                     .arg(action));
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

QJsonObject ranged(const QString &description, double min, double max)
{
    QJsonObject p = prop(QStringLiteral("number"), description);
    p.insert(QStringLiteral("minimum"), min);
    p.insert(QStringLiteral("maximum"), max);
    return p;
}

} // namespace

void registerAudioWriteTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("get: read volume/pan/fades. set_volume: db on clip_id or track_id. set_pan: pan -1..1. set_fade: clip fades in frames. "
                                             "set_mute/set_solo: track_id. loudness_measure: integrated LUFS of clip source (ffmpeg). loudness_adjust: gain clip to "
                                             "target_lufs (dry_run shows LUFS + would_apply_db). ducking: dip track_id volume under voice_track_id clips. "
                                             "extract_audio: write clip audio to path (wav/mp3/flac, not undoable)."));
    action.insert(QStringLiteral("enum"),
                  QJsonArray{QStringLiteral("get"), QStringLiteral("set_volume"), QStringLiteral("set_pan"), QStringLiteral("set_fade"), QStringLiteral("set_mute"),
                             QStringLiteral("set_solo"), QStringLiteral("loudness_measure"), QStringLiteral("loudness_adjust"), QStringLiteral("ducking"),
                             QStringLiteral("extract_audio")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
    properties.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("clip:<uuid> from timeline_get.")));
    properties.insert(QStringLiteral("track_id"), prop(QStringLiteral("string"), QStringLiteral("track:<uuid> (audio track; music track for ducking).")));
    properties.insert(QStringLiteral("voice_track_id"), prop(QStringLiteral("string"), QStringLiteral("Dialogue track for ducking.")));
    properties.insert(QStringLiteral("db"), ranged(QStringLiteral("Volume in dB for set_volume (0 = unity, negative = quieter)."), -100, 50));
    properties.insert(QStringLiteral("pan"), ranged(QStringLiteral("Pan for set_pan: -1 left, 0 center, 1 right."), -1, 1));
    QJsonObject fadeIn = prop(QStringLiteral("integer"), QStringLiteral("Audio fade-in length in frames for set_fade (0 removes)."));
    fadeIn.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("fade_in_frames"), fadeIn);
    QJsonObject fadeOut = prop(QStringLiteral("integer"), QStringLiteral("Audio fade-out length in frames for set_fade (0 removes)."));
    fadeOut.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("fade_out_frames"), fadeOut);
    properties.insert(QStringLiteral("muted"), prop(QStringLiteral("boolean"), QStringLiteral("For set_mute.")));
    properties.insert(QStringLiteral("solo"), prop(QStringLiteral("boolean"), QStringLiteral("For set_solo (emulated: mutes other audio tracks; false unmutes all).")));
    properties.insert(QStringLiteral("target_lufs"), ranged(QStringLiteral("Target integrated loudness for loudness_adjust (default -23, broadcast; -14 streaming)."), -50, -10));
    properties.insert(QStringLiteral("amount_db"), ranged(QStringLiteral("Ducking dip in dB (default -12)."), -30, 0));
    QJsonObject attack = prop(QStringLiteral("integer"), QStringLiteral("Ducking attack in frames (default 6)."));
    attack.insert(QStringLiteral("minimum"), 0);
    attack.insert(QStringLiteral("maximum"), 250);
    properties.insert(QStringLiteral("attack_frames"), attack);
    QJsonObject release = prop(QStringLiteral("integer"), QStringLiteral("Ducking release in frames (default 12)."));
    release.insert(QStringLiteral("minimum"), 0);
    release.insert(QStringLiteral("maximum"), 250);
    properties.insert(QStringLiteral("release_frames"), release);
    properties.insert(QStringLiteral("path"), prop(QStringLiteral("string"), QStringLiteral("Output file for extract_audio (.wav/.mp3/.flac, allowed roots).")));

    ToolDef def;
    def.name = QStringLiteral("audio_edit");
    def.title = QStringLiteral("Edit audio");
    def.description = QStringLiteral("Volume (dB) and pan per clip/track, audio fades, track mute/solo, loudness measure/adjust (LUFS via ffmpeg), simplified "
                                     "static ducking under a voice track, and audio extraction to file. One undo step per call (except extract_audio file write); "
                                     "dry_run previews, loudness dry_run shows measured LUFS and the gain that would apply.");
    def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.handler = [](const QJsonObject &args) { return audioEdit(args); };
    registry.addTool(def);
}

} // namespace Mcp
