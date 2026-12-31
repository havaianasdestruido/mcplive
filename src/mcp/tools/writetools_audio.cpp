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

#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QModelIndex>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <climits>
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
    if (!pCore) {
        out.error = QStringLiteral("No editor core is running. Open a project first, then retry.");
        return out;
    }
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
    // One getAllParameters() allocation/scan for both values (was two).
    QString before;
    QString beforeDisable;
    for (const auto &pair : effect->getAllParameters()) {
        if (pair.first == name) {
            before = pair.second.toString();
        } else if (pair.first == QStringLiteral("disable")) {
            beforeDisable = pair.second.toString();
        }
    }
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
    if (!args.value(key).isDouble()) {
        error = ToolResult::error(QStringLiteral("%1 must be a number %2..%3.").arg(key).arg(min).arg(max));
        return false;
    }
    value = args.value(key).toDouble();
    if (!std::isfinite(value) || value < min || value > max) {
        error = ToolResult::error(QStringLiteral("%1 %2 is out of range: must be %3..%4. Retry inside that range.").arg(key).arg(value).arg(min).arg(max));
        return false;
    }
    return true;
}

/** Strict integer frame arg: rejects strings (toInt() maps them to the
 *  fallback, so fade_in_frames:"abc" used to remove the fade),
 *  fractional numbers (2.9 truncated to 2) and out-of-range values. */
bool intArg(const QJsonObject &args, const QString &key, int fallback, int min, int max, int &value, ToolResult &error)
{
    value = fallback;
    if (!args.contains(key)) {
        return true;
    }
    const QJsonValue raw = args.value(key);
    if (!raw.isDouble() || !std::isfinite(raw.toDouble()) || std::floor(raw.toDouble()) != raw.toDouble()) {
        error = ToolResult::error(QStringLiteral("%1 must be an integer %2..%3. Retry with a whole number of frames.").arg(key).arg(min).arg(max));
        return false;
    }
    if (raw.toDouble() < min || raw.toDouble() > max) {
        error = ToolResult::error(
            QStringLiteral("%1 %2 is out of range: must be %3..%4. Retry inside that range.").arg(key).arg(raw.toDouble()).arg(min).arg(max));
        return false;
    }
    value = int(raw.toDouble());
    return true;
}

/** Strict boolean arg: toBool() maps "yes"/1/null to false, so
 *  muted:"yes" used to unmute instead of erroring. */
bool boolArg(const QJsonObject &args, const QString &key, bool &value, ToolResult &error)
{
    const QJsonValue raw = args.value(key);
    if (!raw.isBool()) {
        error = ToolResult::error(QStringLiteral("%1 must be true or false (JSON boolean).").arg(key));
        return false;
    }
    value = raw.toBool();
    return true;
}

QJsonObject baseResult(const ResolvedTimeline &timeline, const QString &action)
{
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + timeline.uuid.toString(QUuid::WithoutBraces)));
    return out;
}

QJsonObject audioState(const std::shared_ptr<EffectStackModel> &stack, const QString &target)
{
    QJsonObject state;
    if (!stack) {
        state.insert(QStringLiteral("target"), target);
        state.insert(QStringLiteral("error"), QStringLiteral("target has no effect stack"));
        return state;
    }
    state.insert(QStringLiteral("target"), target);
    // Stored parameters come from the project file and may be
    // corrupt (level=nan, start=5): report null instead of a
    // non-finite JSON number or a pan outside -1..1.
    auto scalarParam = [](const QString &text, double &out) {
        if (text.isEmpty() || text.contains(QLatin1Char('='))) {
            return false;
        }
        bool ok = false;
        out = text.toDouble(&ok);
        return ok && std::isfinite(out);
    };
    auto volume = effectById(stack, QStringLiteral("volume"), false);
    const QString level = paramValue(volume, QStringLiteral("level"));
    double levelDb = 0;
    state.insert(QStringLiteral("volume_db"), scalarParam(level, levelDb) ? QJsonValue(levelDb) : QJsonValue::Null);
    state.insert(QStringLiteral("volume_keyframed"), level.contains(QLatin1Char('=')));
    auto pan = effectById(stack, QStringLiteral("audiopan"), false);
    const QString start = paramValue(pan, QStringLiteral("start"));
    double panStart = 0;
    const bool panOk = scalarParam(start, panStart) && panStart >= 0.0 && panStart <= 1.0;
    state.insert(QStringLiteral("pan"), panOk ? QJsonValue(panStart * 2.0 - 1.0) : QJsonValue::Null);
    state.insert(QStringLiteral("pan_keyframed"), start.contains(QLatin1Char('=')));
    state.insert(QStringLiteral("fade_in_frames"), stack->getFadePosition(true));
    state.insert(QStringLiteral("fade_out_frames"), stack->getFadePosition(false));
    return state;
}

QJsonObject audioState(TimelineItemModel &model, const QJsonObject &args, ToolResult &error)
{
    QString target;
    auto stack = targetStack(model, args, target, error);
    if (!stack) {
        return {};
    }
    return audioState(stack, target);
}

// --------------------------------------------------------------- loudness

/** Integrated loudness (LUFS) of a media file via ffmpeg ebur128
 *  analysis. Returns false + teaching error when ffmpeg/file fails.
 *
 *  ebur128=peak=true, not loudnorm (a12): both are BS.1770 gated
 *  integrated loudness + true peak and agree to printed precision
 *  (measured -24.3/-14.2 vs loudnorm -24.31/-14.17 LUFS/dBTP), but
 *  loudnorm also renders normalized audio (192 kHz resampling) only
 *  to throw it at -f null: ~2.7x slower on 120 s stereo FLAC,
 *  ebur128 close to the decode floor. framelog=quiet keeps stderr
 *  to the Summary block. Digital silence reports I=-70.0 (floor)
 *  with Peak=-inf where loudnorm reported input_i=-inf; the -inf
 *  peak keeps the old "not measurable (silence?)" error. */
bool measureLoudness(const QString &path, int ffmpegAudioIndex, double &lufs, double &truePeak, ToolResult &error)
{
    // Whole-file analysis is the expensive part of this tool (full
    // decode of the source), and
    // the normal flow measures the same unchanged file repeatedly
    // (measure, adjust dry_run, adjust). Cache by path+size+mtime;
    // a replaced/relinked file misses and is re-measured. Main-thread
    // dispatch only, so no locking. Bounded: cleared when full.
    struct Loudness {
        double lufs;
        double truePeak;
    };
    static QHash<QString, Loudness> cache;
    const QFileInfo info(path);
    // Canonicalize so symlinked/relative aliases of one file share a
    // cache entry instead of re-decoding per spelling.
    const QString canonical = info.canonicalFilePath();
    const QString cacheKey = (canonical.isEmpty() ? path : canonical) + QLatin1Char('|') + QString::number(ffmpegAudioIndex) + QLatin1Char('|') +
                             QString::number(info.size()) +
                             QLatin1Char('|') + QString::number(info.lastModified().toMSecsSinceEpoch());
    if (const auto it = cache.constFind(cacheKey); it != cache.constEnd()) {
        lufs = it->lufs;
        truePeak = it->truePeak;
        return true;
    }
    // Measure the audio stream the timeline clip actually plays. Without
    // -map, ffmpeg picks its own "best" stream: on a multi-stream file
    // (e.g. quiet commentary + loud main, or 5.1 + stereo) loudness_adjust
    // then applied the gain computed for one stream to another, which can
    // mean tens of dB of unintended boost into hard clipping.
    QStringList ffmpegArgs{QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-nostdin"), QStringLiteral("-i"), path};
    if (ffmpegAudioIndex >= 0) {
        ffmpegArgs += {QStringLiteral("-map"), QStringLiteral("0:a:%1").arg(ffmpegAudioIndex)};
    }
    ffmpegArgs += {QStringLiteral("-vn"), QStringLiteral("-dn"), QStringLiteral("-sn"), QStringLiteral("-af"),
                   QStringLiteral("ebur128=peak=true:framelog=quiet"), QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")};
    QProcess ffmpeg;
    ffmpeg.start(QStringLiteral("ffmpeg"), ffmpegArgs);
    if (!ffmpeg.waitForStarted(5000)) {
        error = ToolResult::error(QStringLiteral("ffmpeg was not found on PATH; loudness measurement needs ffmpeg (ebur128). Install ffmpeg or set volume_db manually with set_volume."));
        return false;
    }
    // Drain stderr while waiting: waitForFinished without reading
    // deadlocks once ffmpeg fills the pipe buffer (~64 KiB of warnings
    // on a corrupt file), then only the 120s timeout saves us. Keep a
    // bounded tail; the ebur128 Summary is at the end.
    QByteArray stderrTail;
    // NOTE: still synchronous on the main (dispatch/GUI) thread for up
    // to 120 s. The cache removes repeat decodes; a first measure of a
    // long source should move to the async job pattern used by
    // render/transcribe tools instead of waitForFinished here.
    {
        QElapsedTimer deadline;
        deadline.start();
        while (!ffmpeg.waitForFinished(100)) {
            stderrTail.append(ffmpeg.readAllStandardError());
            if (stderrTail.size() > 262144) {
                stderrTail.remove(0, stderrTail.size() - 262144);
            }
            if (deadline.elapsed() > 120000) {
                ffmpeg.kill();
                ffmpeg.waitForFinished(5000);
                error = ToolResult::error(QStringLiteral("ffmpeg loudness analysis timed out after 120s for %1. Try a shorter clip.").arg(path));
                return false;
            }
        }
        stderrTail.append(ffmpeg.readAllStandardError());
    }
    if (ffmpeg.exitStatus() != QProcess::NormalExit || ffmpeg.exitCode() != 0) {
        error = ToolResult::error(QStringLiteral("Could not measure loudness of %1 (no audio stream, or ffmpeg failed). Check the clip has audio with media_probe.").arg(path));
        return false;
    }
    const QString output = QString::fromUtf8(stderrTail);
    // Parse only the trailing Summary block: framelog is quiet, but
    // older ffmpeg builds may still log per-frame I:/Peak: values.
    const qsizetype summaryAt = output.lastIndexOf(QStringLiteral("Summary:"));
    if (summaryAt < 0) {
        error = ToolResult::error(QStringLiteral("Could not measure loudness of %1 (no audio stream, or ffmpeg failed). Check the clip has audio with media_probe.").arg(path));
        return false;
    }
    const QStringView summary = QStringView(output).mid(summaryAt);
    auto summaryValue = [&summary](QLatin1String marker, bool &ok) {
        const qsizetype at = summary.indexOf(marker);
        if (at < 0) {
            ok = false;
            return 0.0;
        }
        const QStringView rest = summary.mid(at + marker.size()).trimmed();
        return rest.split(QLatin1Char(' ')).first().toDouble(&ok);
    };
    bool ok = false;
    bool okTp = false;
    lufs = summaryValue(QLatin1String("I:"), ok);
    truePeak = summaryValue(QLatin1String("Peak:"), okTp);
    // Silence: ebur128 floors I at -70.0 and reports Peak=-inf;
    // !isfinite(truePeak) below keeps the old error instead of
    // applying a capped +50 dB gain to a silent clip.
    if (!ok || !okTp || !std::isfinite(lufs) || !std::isfinite(truePeak)) {
        error = ToolResult::error(QStringLiteral("Loudness of %1 is not measurable (silence?). Set volume_db manually with set_volume.").arg(path));
        return false;
    }
    if (cache.size() >= 128) {
        cache.clear();
    }
    cache.insert(cacheKey, {lufs, truePeak});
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

/** Index among the file's audio streams (for ffmpeg -map 0:a:N) of the
 *  stream this timeline clip plays, or -1 when unknown (ffmpeg then
 *  picks its default stream, the previous behaviour). */
int clipFfmpegAudioIndex(TimelineItemModel &model, int clipId)
{
    const QString binId = model.getClipBinId(clipId);
    if (binId.isEmpty() || !pCore->projectItemModel()) {
        return -1;
    }
    auto clip = pCore->projectItemModel()->getClipByBinID(binId);
    if (!clip) {
        return -1;
    }
    const QModelIndex index = model.makeClipIndexFromID(clipId);
    if (!index.isValid()) {
        return -1;
    }
    const int mltStream = model.data(index, TimelineModel::AudioStreamRole).toInt();
    return clip->getAudioStreamFfmpegIndex(mltStream);
}

// ------------------------------------------------------------------- tool

ToolResult audioEdit(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();

    if (action == QLatin1String("get") || action == QLatin1String("loudness_measure")) {
        // Read actions bypass runMutation, but a caller that passed
        // expected_revision still expects the optimistic-concurrency
        // gate; silently ignoring it returned state from a different
        // revision than the caller asked to read.
        if (args.contains(QStringLiteral("expected_revision"))) {
            const QJsonValue expected = args.value(QStringLiteral("expected_revision"));
            const quint64 current = currentRevision();
            if (!expected.isDouble() || expected.toDouble() < 0 || quint64(expected.toDouble()) != current) {
                QJsonObject detail;
                detail.insert(QStringLiteral("code"), QStringLiteral("revision_conflict"));
                detail.insert(QStringLiteral("expected_revision"), expected);
                detail.insert(QStringLiteral("current_revision"), static_cast<double>(current));
                detail.insert(QStringLiteral("retryable"), true);
                return ToolResult::error(QStringLiteral("revision_conflict: expected revision %1, current revision is %2. Re-read state, then retry.")
                                             .arg(expected.isDouble() ? QString::number(quint64(expected.toDouble())) : QStringLiteral("?"))
                                             .arg(current),
                                         detail);
            }
        }
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        QJsonObject out = baseResult(timeline, action);
        out.insert(QStringLiteral("revision"), static_cast<double>(currentRevision()));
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
        if (!measureLoudness(path, clipFfmpegAudioIndex(*timeline.model, clipId), lufs, truePeak, error)) {
            return error;
        }
        out.insert(QStringLiteral("clip_id"), QString(QLatin1String("clip:") + QString::number(clipId)));
        out.insert(QStringLiteral("integrated_lufs"), lufs);
        out.insert(QStringLiteral("true_peak_dbtp"), std::isfinite(truePeak) ? QJsonValue(truePeak) : QJsonValue::Null);
        out.insert(QStringLiteral("note"), QStringLiteral("Measured on the whole source file with ffmpeg ebur128 (BS.1770); clip in/out trimming is not applied."));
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
                out.insert(QStringLiteral("audio_before"), audioState(stack, target));
                return ToolResult::ok(out);
            }
            auto effect = effectById(stack, volume ? QStringLiteral("volume") : QStringLiteral("audiopan"), true);
            if (!effect) {
                return ToolResult::error(QStringLiteral("Could not create the %1 effect on %2 (video-only clip?). Pick a clip/track with audio.")
                                             .arg(volume ? QStringLiteral("volume") : QStringLiteral("pan"), target));
            }
            // A scalar set replaces any keyframe envelope; say so
            // instead of silently destroying the automation.
            out.insert(QStringLiteral("replaced_keyframes"),
                       paramValue(effect, volume ? QStringLiteral("level") : QStringLiteral("start")).contains(QLatin1Char('=')));
            if (volume) {
                setParamUndoable(effect, QStringLiteral("level"), QString::number(value, 'f', 2), QStringLiteral("Set Volume"));
            } else {
                // audiopan "start" is 0..1 (0=left, 0.5=center, 1=right)
                setParamUndoable(effect, QStringLiteral("start"), QString::number((value + 1.0) / 2.0, 'f', 4), QStringLiteral("Set Pan"));
            }
            out.insert(QStringLiteral("audio"), audioState(stack, target));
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
            int fadeIn = 0;
            int fadeOut = 0;
            if (!intArg(args, QStringLiteral("fade_in_frames"), 0, 0, INT_MAX, fadeIn, error) ||
                !intArg(args, QStringLiteral("fade_out_frames"), 0, 0, INT_MAX, fadeOut, error)) {
                return error;
            }
            const std::pair<int, int> inOut = model.getClipInOut(clipId);
            const int duration = inOut.second - inOut.first + 1;
            if (fadeIn < 0 || fadeOut < 0 || fadeIn > duration || fadeOut > duration || fadeIn + fadeOut > duration) {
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
            // adjustFadeLength() pushes no undo of its own (the GUI
            // wraps it in ClipModel::adjustEffectLength), and it
            // returns true even when no fade effect exists. Without
            // this wrapper, resizing an existing fade was neither
            // undoable nor rolled back on a later error, and a
            // refused fade still reported success.
            auto applyFade = [&stack](bool fromStart, int frames) {
                const int oldFrames = stack->getFadePosition(fromStart);
                if (frames == 0) {
                    if (oldFrames > 0) {
                        stack->removeFade(fromStart); // removeEffect pushes its own undo
                    }
                    return stack->getFadePosition(fromStart) == 0;
                }
                if (!stack->adjustFadeLength(frames, fromStart, true, false, true) || stack->getFadePosition(fromStart) != frames) {
                    return false;
                }
                pCore->undoStack()->push(new FunctionalUndoCommand(
                    [stack, fromStart, oldFrames]() {
                        // oldFrames == 0: the appendEffect undo below
                        // in the macro removes the fade; nothing here.
                        if (oldFrames > 0) {
                            stack->adjustFadeLength(oldFrames, fromStart, true, false, true);
                        }
                        return true;
                    },
                    [stack, fromStart, frames]() { return stack->adjustFadeLength(frames, fromStart, true, false, true); },
                    fromStart ? QStringLiteral("Audio Fade In") : QStringLiteral("Audio Fade Out")));
                return true;
            };
            if (hasIn && !applyFade(true, fadeIn)) {
                return ToolResult::error(QStringLiteral("The timeline refused a %1-frame audio fade in. Check the clip has audio and retry.").arg(fadeIn));
            }
            if (hasOut && !applyFade(false, fadeOut)) {
                return ToolResult::error(QStringLiteral("The timeline refused a %1-frame audio fade out. Check the clip has audio and retry.").arg(fadeOut));
            }
            out.insert(QStringLiteral("audio"), audioState(stack, QString(QLatin1String("clip:") + QString::number(clipId))));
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
            bool value = false;
            if (!boolArg(args, field, value, error)) {
                return error;
            }
            // Solo is emulated (MLT has no solo): mute every other audio
            // track; solo=false unmutes all audio tracks. Documented in
            // the tool description; one undo restores all tracks.
            // (track, muted) plan. Solo must also unmute the soloed
            // track itself: previously a muted track stayed muted
            // under its own solo, so solo produced silence.
            QList<std::pair<int, bool>> plan;
            if (action == QLatin1String("set_mute")) {
                plan.append({trackId, value});
            } else {
                for (int id : model.getTracksIds(true)) {
                    plan.append({id, value && id != trackId});
                }
            }
            QList<int> affected;
            for (const auto &entry : plan) {
                affected.append(entry.first);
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
            for (const auto &entry : plan) {
                const int id = entry.first;
                const bool mute = entry.second;
                const int before = model.getTrackProperty(id, QStringLiteral("hide")).toInt();
                const int after = mute ? (before | 2) : (before & ~2);
                if (after == before) {
                    continue;
                }
                model.setTrackProperty(id, QStringLiteral("hide"), QString::number(after));
                // Capture the shared_ptr, not &model: the undo stack
                // can outlive this handler's timeline reference
                // (sequence close/delete), dangling the reference.
                Fun undo = [modelPtr = timeline.model, id, before]() {
                    modelPtr->setTrackProperty(id, QStringLiteral("hide"), QString::number(before));
                    return true;
                };
                Fun redo = [modelPtr = timeline.model, id, after]() {
                    modelPtr->setTrackProperty(id, QStringLiteral("hide"), QString::number(after));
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
            if (!measureLoudness(path, clipFfmpegAudioIndex(model, clipId), lufs, truePeak, error)) {
                return error;
            }
            // Cap the gain at a -1 dBTP true-peak ceiling (loudnorm's
            // linear mode): a quiet but peaky clip (low LUFS, peak near
            // 0 dBTP) otherwise got the full target-lufs boost and its
            // peaks landed many dB into clipping on render/export.
            constexpr double kTruePeakCeilingDbtp = -1.0;
            const double wantedGain = qBound(-100.0, target - lufs, 50.0);
            const double gain = std::isfinite(truePeak) ? qMin(wantedGain, kTruePeakCeilingDbtp - truePeak) : wantedGain;
            out.insert(QStringLiteral("clip_id"), QString(QLatin1String("clip:") + QString::number(clipId)));
            out.insert(QStringLiteral("integrated_lufs"), lufs);
            out.insert(QStringLiteral("true_peak_dbtp"), std::isfinite(truePeak) ? QJsonValue(truePeak) : QJsonValue::Null);
            out.insert(QStringLiteral("target_lufs"), target);
            out.insert(QStringLiteral("would_apply_db"), gain);
            out.insert(QStringLiteral("gain_capped_by_true_peak"), gain < wantedGain);
            out.insert(QStringLiteral("predicted_lufs"), lufs + gain);
            out.insert(QStringLiteral("predicted_true_peak_dbtp"), std::isfinite(truePeak) ? QJsonValue(truePeak + gain) : QJsonValue::Null);
            out.insert(QStringLiteral("note"),
                       QStringLiteral("Gain is applied as clip volume (replacing current level); measured on the whole source file and capped so the "
                                      "predicted true peak stays at or below -1 dBTP, so predicted_lufs may miss target_lufs on peaky clips."));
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
            if (!model.isAudioTrack(musicTrack) || !model.isAudioTrack(voiceTrack)) {
                return ToolResult::error(QStringLiteral("track_id and voice_track_id must both be audio tracks (see kind in timeline_get)."));
            }
            double amount = -12.0;
            if (args.contains(QStringLiteral("amount_db")) && !numberArg(args, QStringLiteral("amount_db"), -30.0, 0.0, amount, error)) {
                return error;
            }
            int attack = 6;
            int release = 12;
            if (!intArg(args, QStringLiteral("attack_frames"), 6, 0, 250, attack, error) ||
                !intArg(args, QStringLiteral("release_frames"), 12, 0, 250, release, error)) {
                return error;
            }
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
            QVector<std::pair<int, int>> merged;
            merged.reserve(spans.size());
            for (const auto &span : spans) {
                if (!merged.isEmpty() && span.first - attack <= merged.last().second + release) {
                    merged.last().second = qMax(merged.last().second, span.second);
                } else {
                    merged.append(span);
                }
            }
            spans = merged;
            // Static keyframe envelope on the music track volume: 0 dB
            // outside voice spans, amount_db inside, linear attack/release.
            QStringList keyframes;
            keyframes.reserve(1 + 4 * spans.size());
            // Only two distinct dB values exist: format them once (a16)
            // instead of two QString::arg allocations per keyframe.
            const QString amountText = QString::number(amount, 'f', 2);
            const QString zeroText = QStringLiteral("0.00");
            int lastKeyFrame = -1;
            auto addKey = [&keyframes, &lastKeyFrame](int frame, const QString &dbText) {
                frame = qMax(0, frame);
                if (frame == lastKeyFrame && !keyframes.isEmpty()) {
                    keyframes.last() = QString::number(frame) + QLatin1Char('=') + dbText;
                    return;
                }
                if (frame < lastKeyFrame) {
                    return; // keep the envelope monotonic
                }
                lastKeyFrame = frame;
                keyframes.append(QString::number(frame) + QLatin1Char('=') + dbText);
            };
            addKey(0, zeroText);
            for (const auto &span : spans) {
                addKey(span.first - attack, zeroText);
                addKey(span.first, amountText);
                addKey(span.second, amountText);
                addKey(span.second + release, zeroText);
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
            if (QFileInfo(path).isSymLink()) {
                // ffmpeg -y would follow the link and truncate its
                // target; a dangling link even creates the target
                // outside the roots the gate just checked (the link
                // itself canonicalizes inside, its missing target
                // cannot). Refuse like render does: name the real
                // target explicitly or remove the link.
                return ToolResult::error(QStringLiteral("Output path '%1' is a symbolic link to '%2'; extracting would overwrite the target. Pass the real target path (inside the allowed roots) or remove the link.")
                                             .arg(path, QFileInfo(path).symLinkTarget()));
            }
            const QString source = clipSourcePath(model, clipId);
            if (source.isEmpty() || !QFileInfo::exists(source)) {
                return ToolResult::error(QStringLiteral("Clip source file not found on disk (%1); relink media first.").arg(source));
            }
            if (!QFileInfo(path).absoluteDir().exists()) {
                return ToolResult::error(QStringLiteral("Output directory does not exist for %1. Create it or pick another path.").arg(path));
            }
            const double fps = pCore->getCurrentFps();
            const std::pair<int, int> inOut = model.getClipInOut(clipId);
            const double startSec = fps > 0 ? inOut.first / fps : 0;
            const double durationSec = fps > 0 ? (inOut.second - inOut.first + 1) / fps : 0;
            out.insert(QStringLiteral("clip_id"), QString(QLatin1String("clip:") + QString::number(clipId)));
            out.insert(QStringLiteral("path"), path);
            out.insert(QStringLiteral("undoable"), false);
            // Overwrite confirmation is owned by the permission gate
            // (extract_audio is classified destructive, so the gate
            // already required a bound confirm_token or elicitation
            // before this handler ran; dry runs skip it). The old
            // handler-local token issuance here was unreachable via
            // the gate -- and would have blocked an
            // elicitation-confirmed call that carries no token.
            out.insert(QStringLiteral("overwrites_existing"), QFileInfo::exists(path));
            if (dryRun) {
                out.insert(QStringLiteral("would_extract"), true);
                out.insert(QStringLiteral("start_seconds"), startSec);
                out.insert(QStringLiteral("duration_seconds"), durationSec);
                return ToolResult::ok(out);
            }
            // Write to a sibling temp file and only move it over the
            // destination after validating it: ffmpeg happily exits 0
            // with an empty (header-only) file when the clip range lies
            // past the end of a truncated/corrupt source, and writing
            // straight to `path` destroyed the previous good file while
            // reporting extracted:true. Extract the stream the clip
            // actually plays (-map), not ffmpeg's default pick.
            const QFileInfo destInfo(path);
            const QString tempPath = destInfo.absolutePath() + QLatin1Char('/') + destInfo.completeBaseName() + QStringLiteral(".mcplive-partial.") + suffix;
            QStringList ffmpegArgs{QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-nostdin"), QStringLiteral("-y"),
                                   QStringLiteral("-ss"), QString::number(startSec, 'f', 3), QStringLiteral("-i"), source};
            const int ffmpegAudioIndex = clipFfmpegAudioIndex(model, clipId);
            if (ffmpegAudioIndex >= 0) {
                ffmpegArgs += {QStringLiteral("-map"), QStringLiteral("0:a:%1").arg(ffmpegAudioIndex)};
            }
            // -ss before -i is already the fast (input) seek: ffmpeg
            // seeks in the container and discards to the exact sample,
            // so cost scales with the clip, not the source length.
            ffmpegArgs += {QStringLiteral("-t"), QString::number(durationSec, 'f', 3), QStringLiteral("-vn"), QStringLiteral("-dn"),
                           QStringLiteral("-sn"), tempPath};
            QProcess ffmpeg;
            ffmpeg.start(QStringLiteral("ffmpeg"), ffmpegArgs);
            if (!ffmpeg.waitForStarted(5000)) {
                return ToolResult::error(QStringLiteral("ffmpeg was not found on PATH; extract_audio needs ffmpeg."));
            }
            {
                // Drain stderr while waiting: unread, it fills the pipe
                // buffer and deadlocks ffmpeg until the timeout.
                QElapsedTimer deadline;
                deadline.start();
                while (!ffmpeg.waitForFinished(100)) {
                    ffmpeg.readAllStandardError();
                    if (deadline.elapsed() > 120000) {
                        ffmpeg.kill();
                        ffmpeg.waitForFinished(5000);
                        QFile::remove(tempPath);
                        return ToolResult::error(
                            QStringLiteral("ffmpeg extract_audio timed out after 120s for %1. Extract a shorter clip.").arg(path));
                    }
                }
            }
            // Validate the result has actual audio: probe its duration
            // when ffprobe is available, else fall back to a size check
            // (an empty wav/mp3/flac header is well under 1 KiB).
            double extractedSec = -1;
            QProcess ffprobe;
            ffprobe.start(QStringLiteral("ffprobe"),
                          {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-show_entries"), QStringLiteral("format=duration"),
                           QStringLiteral("-of"), QStringLiteral("csv=p=0"), tempPath});
            if (ffprobe.waitForStarted(5000) && ffprobe.waitForFinished(30000) && ffprobe.exitCode() == 0) {
                bool ok = false;
                const double probed = QString::fromUtf8(ffprobe.readAllStandardOutput()).trimmed().toDouble(&ok);
                if (ok && std::isfinite(probed)) {
                    extractedSec = probed;
                }
            }
            const bool hasAudio = extractedSec >= 0 ? extractedSec > 0.02 : QFileInfo(tempPath).size() > 1024;
            if (ffmpeg.exitStatus() != QProcess::NormalExit || ffmpeg.exitCode() != 0 || !hasAudio) {
                QFile::remove(tempPath);
                return ToolResult::error(
                    QStringLiteral("ffmpeg extracted no audio to %1 (clip range past the end of the source, corrupt file, or no audio stream). "
                                   "Check the clip with media_probe; the previous file at the destination was left untouched.")
                        .arg(path));
            }
            QFile::remove(path);
            if (!QFile::rename(tempPath, path)) {
                QFile::remove(tempPath);
                return ToolResult::error(QStringLiteral("Extracted audio but could not move it to %1. Check the folder is writable.").arg(path));
            }
            out.insert(QStringLiteral("extracted"), true);
            out.insert(QStringLiteral("size_bytes"), double(QFileInfo(path).size()));
            if (extractedSec >= 0) {
                out.insert(QStringLiteral("extracted_duration_seconds"), extractedSec);
                if (durationSec > 1.0 && extractedSec < durationSec * 0.5) {
                    out.insert(QStringLiteral("partial"), true);
                    out.insert(QStringLiteral("warning"),
                               QStringLiteral("Extracted %1s of the requested %2s; the source file is probably truncated or shorter than the clip range.")
                                   .arg(extractedSec, 0, 'f', 2)
                                   .arg(durationSec, 0, 'f', 2));
                }
            }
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
                              QStringLiteral("get: read volume/pan/fades of clip_id or track_id (read-only). set_volume/set_pan: db/pan on clip_id or track_id, replacing any "
                                             "keyframed envelope. set_fade: clip fades in frames. set_mute/set_solo: audio track_id plus muted/solo. loudness_measure: "
                                             "integrated LUFS + true peak of the whole clip source file (ffmpeg, read-only). loudness_adjust: gain clip to target_lufs "
                                             "(dry_run shows LUFS + would_apply_db). ducking: dip music track_id volume under voice_track_id clips (both audio tracks). "
                                             "extract_audio: write clip audio to path (wav/mp3/flac, not undoable; overwriting needs confirm_token)."));
    action.insert(QStringLiteral("enum"),
                  QJsonArray{QStringLiteral("get"), QStringLiteral("set_volume"), QStringLiteral("set_pan"), QStringLiteral("set_fade"), QStringLiteral("set_mute"),
                             QStringLiteral("set_solo"), QStringLiteral("loudness_measure"), QStringLiteral("loudness_adjust"), QStringLiteral("ducking"),
                             QStringLiteral("extract_audio")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
    properties.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("clip:<uuid> from timeline_get: get/set_volume/set_pan target, or the clip for set_fade/loudness_measure/loudness_adjust/extract_audio.")));
    properties.insert(QStringLiteral("track_id"), prop(QStringLiteral("string"), QStringLiteral("track:<uuid>, an audio track: get/set_volume/set_pan target, set_mute/set_solo track, or the music track for ducking.")));
    properties.insert(QStringLiteral("voice_track_id"), prop(QStringLiteral("string"), QStringLiteral("Dialogue audio track for ducking (must differ from track_id; its clips define the dip spans).")));
    properties.insert(QStringLiteral("db"), ranged(QStringLiteral("Volume in dB for set_volume, -100..50 (0 = unity, negative = quieter). Replaces any keyframed volume envelope on the target; the result reports replaced_keyframes."), -100, 50));
    properties.insert(QStringLiteral("pan"), ranged(QStringLiteral("Pan for set_pan, -1 left, 0 center, 1 right, on clip_id or track_id. Replaces any keyframed pan envelope; the result reports replaced_keyframes."), -1, 1));
    QJsonObject fadeIn = prop(QStringLiteral("integer"), QStringLiteral("Audio fade-in length in frames for set_fade, 0..clip duration (0 removes; omit to leave unchanged; longer than the clip is an error)."));
    fadeIn.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("fade_in_frames"), fadeIn);
    QJsonObject fadeOut = prop(QStringLiteral("integer"), QStringLiteral("Audio fade-out length in frames for set_fade, 0..clip duration (0 removes; omit to leave unchanged; longer than the clip is an error)."));
    fadeOut.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("fade_out_frames"), fadeOut);
    properties.insert(QStringLiteral("muted"), prop(QStringLiteral("boolean"), QStringLiteral("Required for set_mute: true mutes the audio track, false unmutes it.")));
    properties.insert(QStringLiteral("solo"), prop(QStringLiteral("boolean"), QStringLiteral("Required for set_solo. true solos the track (unmutes it and mutes every other audio track); false unmutes all audio tracks.")));
    properties.insert(QStringLiteral("target_lufs"), ranged(QStringLiteral("Target integrated loudness for loudness_adjust, -50..-10 (default -23 broadcast, -14 streaming). Measured on the whole clip source file; the gain replaces the clip volume and can clip, so check true_peak_dbtp + would_apply_db in the result (dry_run first)."), -50, -10));
    properties.insert(QStringLiteral("amount_db"), ranged(QStringLiteral("Ducking dip in dB, -30..0 (default -12). Replaces the music track volume envelope with static keyframes (0 dB outside voice spans, amount_db inside)."), -30, 0));
    QJsonObject attack = prop(QStringLiteral("integer"), QStringLiteral("Ducking attack in frames, 0..250 (default 6; out of range is an error, not clamped)."));
    attack.insert(QStringLiteral("minimum"), 0);
    attack.insert(QStringLiteral("maximum"), 250);
    properties.insert(QStringLiteral("attack_frames"), attack);
    QJsonObject release = prop(QStringLiteral("integer"), QStringLiteral("Ducking release in frames, 0..250 (default 12; out of range is an error, not clamped)."));
    release.insert(QStringLiteral("minimum"), 0);
    release.insert(QStringLiteral("maximum"), 250);
    properties.insert(QStringLiteral("release_frames"), release);
    properties.insert(QStringLiteral("path"), prop(QStringLiteral("string"), QStringLiteral("Output file for extract_audio (.wav/.mp3/.flac by extension, inside allowed roots). extract_audio is destructive: the permission gate requires confirm_token/elicitation (dry_run previews without one and reports overwrites_existing).")));

    ToolDef def;
    def.name = QStringLiteral("audio_edit");
    def.title = QStringLiteral("Edit audio");
    def.description = QStringLiteral("Volume (dB) and pan per clip/track, audio fades, track mute/solo, loudness measure/adjust (LUFS via ffmpeg), simplified "
                                     "static ducking under a voice track, and audio extraction to file. get and loudness_measure are read-only and honor "
                                     "expected_revision. One undo step per mutation (except extract_audio file write, whose overwrite needs confirm_token); "
                                     "dry_run previews without applying or consuming a confirm_token, loudness dry_run shows measured LUFS and the gain that would apply.");
    def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), true); // extract_audio overwrites files (confirm_token)
    def.handler = [](const QJsonObject &args) { return audioEdit(args); };
    registry.addTool(def);
}

} // namespace Mcp
