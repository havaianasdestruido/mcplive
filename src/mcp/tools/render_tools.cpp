/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "render_tools.h"

#include "audiomixer/mixermanager.hpp"
#include "bin/model/markerlistmodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "kdenlivesettings.h"
#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "profiles/profilemodel.hpp"
#include "render/renderrequest.h"
#include "renderpresets/renderpresetmodel.hpp"
#include "renderpresets/renderpresetrepository.hpp"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMap>
#include <QSet>
#include <QMetaObject>
#include <QThread>
#include <QTemporaryFile>
#include <QTimer>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStorageInfo>
#include <algorithm>
#include <QtMath>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <cmath>
#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers

ToolResult codedError(const QString &code, const QString &message, QJsonObject structured = {})
{
    structured.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, structured);
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

// ---------------------------------------------------------------- job registry
// Local registry keeps the render-specific state (process, socket,
// validation); every job is ALSO mirrored into the generic JobRegistry
// (Phase 7) under the SAME job_id: the registry mints the id, progress/
// state/result sync on every transition, and `jobs cancel` reaches the
// real process through the registry cancel callback. Local states
// queued|running|validating|completed|failed|cancelled map to generic
// queued|running|running|done|failed|cancelled.

struct RenderJobState {
    QString id;
    QString state = QStringLiteral("queued"); // queued|running|validating|completed|failed|cancelled
    int progress = 0;                          // 0..100
    int frame = 0;
    int totalFrames = 0;
    QString outputPath;
    QString playlistPath; // immutable snapshot .mlt from RenderRequest
    QString preset;
    QString subtitlesMode = QStringLiteral("burn"); // burn|embed|none (Phase 13 a10)
    bool proxyRender = false; // Phase 13 a11: render with proxy clips (GUI checkbox)
    int clipsWithProxy = 0;
    QString error;
    QJsonArray warnings; // Phase 13 a05: codec/container warnings
    QJsonObject validation; // ffprobe result once finished
    QDateTime startedAt;
    QString startedAtIso; // cached startedAt ISO string; jobJson() runs per poll
    QDateTime finishedAt;
    bool cancelRequested = false;
    bool twoPass = false;          // Phase 13 a03: chained pass1+pass2
    bool overwrite = false;        // confirmed at start; re-checked at launch/write
    int currentPass = 1;           // 1-based; totalPasses = twoPass ? 2 : 1
    QStringList pendingPlaylists;  // pass2 snapshot waiting for pass1
    QString subtitlePath;
    int priority = 0;        // Phase 13 a04: -100..100, higher runs first
    qint64 seq = 0;          // FIFO tiebreak within a priority
    QDateTime queuedAt;
    bool audioEnabled = true;   // Phase 13 a06: expected stream presence
    bool videoEnabled = true;
    QJsonObject audioSummary;   // Phase 13 a06
    QString chaptersPath;    // Phase 13 a07: sidecar written after validation
    QString chaptersFormat;  // youtube|ffmpeg|json
    QString chaptersContent;
    int chaptersCount = 0;
    QJsonObject metadata; // Phase 13 a08: expected meta.attr.* (friendly keys)
    QJsonObject hardware;  // Phase 13 a09
    QString hwDecode;      // MLT_AVFORMAT_HWACCEL override; "none" clears
    bool hwDecodeSet = false;
    int lastMirroredProgress = -1; // throttle JobRegistry notifications
    QProcess *process = nullptr;   // kdenlive_render child, GUI thread
    QProcess *validateProcess = nullptr; // ffprobe child while validating
    bool finishMirrored = false;   // mirrorFinish() already ran (idempotence)
    QLocalSocket *socket = nullptr; // progress socket, when we own the server
};

QMap<QString, std::shared_ptr<RenderJobState>> &jobs()
{
    static QMap<QString, std::shared_ptr<RenderJobState>> registry;
    return registry;
}

void pumpQueue(); // defined with the launcher, before renderStart
void mirrorFinish(const std::shared_ptr<RenderJobState> &job);

/** Concurrent renders allowed (GUI queue runs jobs waiting->running
 *  instead of launching everything at once). Env override for farms. */
int maxConcurrentRenders()
{
    bool ok = false;
    const int value = qEnvironmentVariableIntValue("MCPLIVE_MCP_RENDER_MAX_CONCURRENT", &ok);
    return ok ? qBound(1, value, 8) : 1;
}

int queuePosition(const RenderJobState &job)
{
    if (job.state != QLatin1String("queued")) {
        return 0;
    }
    int ahead = 0;
    for (const auto &candidate : jobs()) {
        if (candidate->state == QLatin1String("queued") && candidate->id != job.id
            && (candidate->priority > job.priority
                || (candidate->priority == job.priority && candidate->seq < job.seq))) {
            ++ahead;
        }
    }
    return ahead + 1;
}

// Progress messages identify the job only by output url; index by
// outputPath so handleProgressJson is O(1) instead of scanning every
// job of the session (twice in the worst case) per socket message.
// A new job rendering to the same output replaces the entry.
QHash<QString, std::weak_ptr<RenderJobState>> &jobsByOutput()
{
    static QHash<QString, std::weak_ptr<RenderJobState>> index;
    return index;
}

// Bound session retention like every ai_* job registry (kMaxJobsKept=32
// there): this registry was insert-only, so a long agent session kept
// every RenderJobState (chaptersContent, validation/audio/metadata JSON,
// paths) plus a jobsByOutput entry per distinct output path forever.
// Terminal jobs past the cap are dropped oldest-first (seq order);
// queued/running/validating jobs are never evicted. A pruned job_id
// resolves through the existing stale_id error in findJob(), and the
// generic JobRegistry mirror has its own cap.
constexpr int kMaxRenderJobsKept = 32;

void pruneRenderJobs()
{
    while (jobs().size() > kMaxRenderJobsKept) {
        QString oldestId;
        qint64 oldestSeq = -1;
        for (auto it = jobs().constBegin(); it != jobs().constEnd(); ++it) {
            const RenderJobState &job = *it.value();
            if (job.state == QLatin1String("completed") || job.state == QLatin1String("failed")
                || job.state == QLatin1String("cancelled")) {
                if (oldestSeq < 0 || job.seq < oldestSeq) {
                    oldestSeq = job.seq;
                    oldestId = it.key();
                }
            }
        }
        if (oldestId.isEmpty()) {
            break; // everything retained is still active
        }
        jobs().remove(oldestId);
    }
    // Weak entries for pruned (or superseded) jobs would otherwise grow
    // the output index by one entry per distinct output path.
    for (auto it = jobsByOutput().begin(); it != jobsByOutput().end();) {
        if (it.value().expired()) {
            it = jobsByOutput().erase(it);
        } else {
            ++it;
        }
    }
}

QJsonObject jobJson(const RenderJobState &job)
{
    QJsonObject out;
    out.insert(QStringLiteral("job_id"), job.id);
    out.insert(QStringLiteral("kind"), QStringLiteral("render"));
    out.insert(QStringLiteral("state"), job.state);
    out.insert(QStringLiteral("progress"), job.progress);
    out.insert(QStringLiteral("frame"), job.frame);
    out.insert(QStringLiteral("total_frames"), job.totalFrames);
    out.insert(QStringLiteral("output_path"), job.outputPath);
    out.insert(QStringLiteral("snapshot_playlist"), job.playlistPath);
    if (!job.preset.isEmpty()) {
        out.insert(QStringLiteral("preset"), job.preset);
    }
    out.insert(QStringLiteral("two_pass"), job.twoPass);
    out.insert(QStringLiteral("current_pass"), job.currentPass);
    out.insert(QStringLiteral("total_passes"), job.twoPass ? 2 : 1);
    out.insert(QStringLiteral("subtitles"), job.subtitlesMode);
    out.insert(QStringLiteral("proxy_render"), job.proxyRender);
    out.insert(QStringLiteral("clips_with_proxy"), job.clipsWithProxy);
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    if (!job.audioSummary.isEmpty()) {
        out.insert(QStringLiteral("audio"), job.audioSummary);
    }
    if (!job.warnings.isEmpty()) {
        out.insert(QStringLiteral("warnings"), job.warnings);
    }
    if (!job.chaptersFormat.isEmpty()) {
        QJsonObject chapters;
        chapters.insert(QStringLiteral("format"), job.chaptersFormat);
        chapters.insert(QStringLiteral("path"), job.chaptersPath);
        chapters.insert(QStringLiteral("count"), job.chaptersCount);
        out.insert(QStringLiteral("chapters"), chapters);
    }
    if (!job.metadata.isEmpty()) {
        out.insert(QStringLiteral("metadata"), job.metadata);
    }
    if (!job.hardware.isEmpty()) {
        out.insert(QStringLiteral("hardware"), job.hardware);
    }
    if (!job.validation.isEmpty()) {
        out.insert(QStringLiteral("validation"), job.validation);
    }
    out.insert(QStringLiteral("priority"), job.priority);
    out.insert(QStringLiteral("queue_position"), queuePosition(job));
    if (job.queuedAt.isValid()) {
        out.insert(QStringLiteral("queued_at"), job.queuedAt.toString(Qt::ISODate));
    }
    if (job.startedAt.isValid()) {
        out.insert(QStringLiteral("started_at"),
                   job.startedAtIso.isEmpty() ? job.startedAt.toString(Qt::ISODate) : job.startedAtIso);
    }
    if (job.finishedAt.isValid()) {
        out.insert(QStringLiteral("finished_at"), job.finishedAt.toString(Qt::ISODate));
    }
    return out;
}

std::shared_ptr<RenderJobState> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString id = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (id.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (returned by render action \"start\"; "
                                          "render action \"list\" shows current jobs)."));
        return nullptr;
    }
    auto job = jobs().value(id);
    if (!job) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No render job '%1' in this session. Jobs do not survive a server "
                                          "restart; call render action \"list\" for current job_ids.")
                               .arg(id));
        return nullptr;
    }
    return job;
}

// ------------------------------------------------------- JobRegistry mirror
// All mirror calls happen on the GUI thread (tool handlers, QProcess /
// QLocalSocket signals); JobRegistry itself is thread-safe, so this is
// safe regardless. The cancel callback may fire on another thread (jobs
// tool is GUI today, Tasks may not be), so it marshals back before
// touching QProcess/QLocalSocket.

void requestCancel(const std::shared_ptr<RenderJobState> &job)
{
    if (job->state == QLatin1String("completed") || job->state == QLatin1String("failed")
        || job->state == QLatin1String("cancelled")) {
        return;
    }
    job->cancelRequested = true;
    job->pendingPlaylists.clear(); // never chain into pass 2 after cancel
    if (job->socket && job->socket->state() == QLocalSocket::ConnectedState) {
        job->socket->write("abort");
        job->socket->flush();
    }
    if (job->process) {
        job->process->kill(); // finished handler settles state=cancelled
    } else if (job->state == QLatin1String("validating")) {
        // ffprobe still running: kill it, but it owns the slot until
        // its finished handler settles state=cancelled
        // (cancelRequested) and pumps. Freeing the slot here would
        // exceed maxConcurrentRenders(); not killing it left cancel
        // waiting out the 60 s probe timer (a20).
        if (job->validateProcess) {
            job->validateProcess->kill();
        }
    } else {
        // Queued job: never launched, just leaves the queue. Mirror to
        // the generic registry too, or jobs-tool pollers see it queued
        // forever.
        job->state = QStringLiteral("cancelled");
        job->finishedAt = QDateTime::currentDateTimeUtc();
        mirrorFinish(job);
    }
}

void mirrorProgress(const std::shared_ptr<RenderJobState> &job, const QString &message = {})
{
    if (job->progress == job->lastMirroredProgress && message.isEmpty()) {
        return;
    }
    job->lastMirroredProgress = job->progress;
    JobRegistry::instance().updateProgress(job->id, job->progress / 100.0,
                                           message.isEmpty()
                                               ? QStringLiteral("rendering frame %1/%2").arg(job->frame).arg(job->totalFrames)
                                               : message);
}

/** Sync a terminal local state into the generic registry (idempotent:
 *  registry terminal states are final, so a cancel that already landed
 *  there wins over a late completion/failure here). */
void mirrorFinish(const std::shared_ptr<RenderJobState> &job)
{
    if (job->finishMirrored) {
        return; // errorOccurred+finished / cancel+probe races must not pump twice
    }
    job->finishMirrored = true;
    auto &registry = JobRegistry::instance();
    if (job->state == QLatin1String("completed")) {
        registry.complete(job->id, jobJson(*job), QStringLiteral("render complete and validated"));
    } else if (job->state == QLatin1String("failed")) {
        registry.fail(job->id, job->error, jobJson(*job));
    } else if (job->state == QLatin1String("cancelled")) {
        QString ignored;
        registry.cancel(job->id, ignored); // no-op if jobs-cancel got here first
    }
    pruneRenderJobs();
    pumpQueue(); // a slot freed: start the next queued job by priority
}

// ------------------------------------------------------- progress socket
// kdenlive_render reports to org.kde.kdenlive-<pid> (the --pid arg),
// same JSON protocol as RenderServer. Headless there is no GUI
// RenderServer, so we listen ourselves; in the GUI the socket is
// already owned and listen() fails — then progress stays 0 until the
// process exits and validation runs (documented in status output).

bool &progressServerOwned()
{
    static bool owned = false;
    return owned;
}

void handleProgressJson(const QJsonObject &json, QLocalSocket *socket)
{
    const QString url = json.value(QStringLiteral("url")).toString();
    std::shared_ptr<RenderJobState> job;
    if (auto it = jobsByOutput().constFind(url);
        it != jobsByOutput().constEnd()) {
        job = it->lock();
    }
    if (!job && (url == QLatin1String("/dev/null") || url == QLatin1String("NUL"))) {
        // Two-pass pass 1 renders to /dev/null (RenderRequest), same
        // special case the GUI RenderWidget handles for progress.
        for (const auto &candidate : jobs()) {
            if (candidate->twoPass && candidate->currentPass == 1
                && candidate->state == QLatin1String("running")) {
                job = candidate;
                break;
            }
        }
    }
    if (json.contains(QStringLiteral("setRenderingProgress"))) {
        const QJsonObject obj = json.value(QStringLiteral("setRenderingProgress")).toObject();
        if (!job) {
            if (auto it = jobsByOutput().constFind(obj.value(QStringLiteral("url")).toString());
                it != jobsByOutput().constEnd()) {
                job = it->lock();
            }
        }
        if (job && job->state == QLatin1String("running")) {
            // Progress socket is same-user local IPC, not authenticated:
            // clamp everything it claims, never resurrect a terminal or
            // queued (not yet launched, a04) job, never replace its socket.
            if (!job->socket) {
                job->socket = socket;
            }
            const int passProgress = qBound(0, obj.value(QStringLiteral("progress")).toInt(), 100);
            job->progress = job->twoPass ? (job->currentPass == 1 ? passProgress / 2 : 50 + passProgress / 2)
                                         : passProgress;
            job->frame = qBound(0, obj.value(QStringLiteral("frame")).toInt(), 100000000);
            job->totalFrames = qBound(0, obj.value(QStringLiteral("totalFrames")).toInt(), 100000000);
            mirrorProgress(job);
        }
    }
    if (json.contains(QStringLiteral("setRenderingFinished")) && job) {
        const QJsonObject obj = json.value(QStringLiteral("setRenderingFinished")).toObject();
        const int status = obj.value(QStringLiteral("status")).toInt();
        if (status != 0 && job->error.isEmpty()) {
            job->error = obj.value(QStringLiteral("error")).toString().left(500);
        }
        // Final state is decided by process exit + validation, not here.
    }
}

void ensureProgressServer()
{
    static QLocalServer *server = nullptr;
    if (server) {
        return;
    }
    server = new QLocalServer();
    server->setSocketOptions(QLocalServer::UserAccessOption);
    const QString name = QStringLiteral("org.kde.kdenlive-%1").arg(QCoreApplication::applicationPid());
    if (!server->listen(name)) {
        // GUI RenderServer owns it (or stale socket): progress via exit only.
        progressServerOwned() = false;
        return;
    }
    progressServerOwned() = true;
    QObject::connect(server, &QLocalServer::newConnection, server, [server]() {
        QLocalSocket *socket = server->nextPendingConnection();
        if (!socket) {
            return;
        }
        auto *buffer = new QByteArray();
        QObject::connect(socket, &QLocalSocket::readyRead, socket, [socket, buffer]() {
            buffer->append(socket->readAll());
            if (buffer->size() > 65536) {
                // No complete message in 64 KiB: a stuck/hostile local
                // peer must not grow this buffer without bound.
                buffer->clear();
                socket->disconnectFromServer();
                return;
            }
            // Messages are indented JSON objects ending with "\n}\n"
            // (same framing as RenderServer::takeMessages).
            // Consume by offset and drop the consumed prefix once, so
            // coalesced messages do not memmove the remainder each time.
            const QByteArray end("\n}\n");
            int offset = 0;
            int ix = buffer->indexOf(end, offset);
            while (ix >= 0) {
                const QByteArray message = buffer->mid(offset, ix + end.size() - offset);
                offset = ix + end.size();
                const QJsonObject json = QJsonDocument::fromJson(message).object();
                if (!json.isEmpty()) {
                    handleProgressJson(json, socket);
                }
                ix = buffer->indexOf(end, offset);
            }
            if (offset > 0) {
                buffer->remove(0, offset);
            }
        });
        QObject::connect(socket, &QLocalSocket::disconnected, socket, [socket, buffer]() {
            delete buffer;
            socket->deleteLater();
        });
    });
}

// ------------------------------------------------------- post-render validation
// Basic ffprobe check (a7-validate owns the hardened catalog/version;
// this keeps status honest until then): file exists, has streams,
// duration and video resolution when present.

void validateOutput(const std::shared_ptr<RenderJobState> &job)
{
    job->state = QStringLiteral("validating");
    mirrorProgress(job, QStringLiteral("validating rendered file (ffprobe)"));
    auto *probe = new QProcess();
    job->validateProcess = probe;
    // Drain both pipes as data arrives (capped): reading only in the
    // finished handler deadlocks when ffprobe emits >pipe-buffer of
    // stream/tag JSON, and the 60 s timer then fails a good render.
    auto probeOut = std::make_shared<QByteArray>();
    auto probeErr = std::make_shared<QByteArray>();
    QObject::connect(probe, &QProcess::readyReadStandardOutput, probe, [probe, probeOut]() {
        if (probeOut->size() < 1048576) {
            probeOut->append(probe->readAllStandardOutput().left(1048576 - probeOut->size()));
        } else {
            probe->readAllStandardOutput();
        }
    });
    QObject::connect(probe, &QProcess::readyReadStandardError, probe, [probe, probeErr]() {
        if (probeErr->size() < 8192) {
            probeErr->append(probe->readAllStandardError().left(8192 - probeErr->size()));
        } else {
            probe->readAllStandardError();
        }
    });
    QObject::connect(probe, &QProcess::finished, probe,
                     [job, probe, probeOut, probeErr](int exitCode, QProcess::ExitStatus exitStatus) {
                         if (job->validateProcess == probe) {
                             job->validateProcess = nullptr;
                         }
                         probeOut->append(probe->readAllStandardOutput());
                         probeErr->append(probe->readAllStandardError());
                         QJsonObject validation;
                         const QFileInfo info(job->outputPath);
                         validation.insert(QStringLiteral("file_exists"), info.exists());
                         validation.insert(QStringLiteral("file_size"), double(info.size()));
                         bool ok = info.exists() && info.size() > 0;
                         if (exitStatus == QProcess::NormalExit && exitCode == 0) {
                             const QJsonObject root = QJsonDocument::fromJson(*probeOut).object();
                             const QJsonArray streams = root.value(QStringLiteral("streams")).toArray();
                             validation.insert(QStringLiteral("stream_count"), streams.size());
                             ok = ok && !streams.isEmpty();
                             bool hasVideo = false;
                             bool hasAudio = false;
                             for (const QJsonValue &value : streams) {
                                 const QJsonObject stream = value.toObject();
                                 const QString type = stream.value(QStringLiteral("codec_type")).toString();
                                 if (type == QLatin1String("video") && !hasVideo) {
                                     hasVideo = true;
                                     validation.insert(QStringLiteral("width"), stream.value(QStringLiteral("width")).toInt());
                                     validation.insert(QStringLiteral("height"), stream.value(QStringLiteral("height")).toInt());
                                     validation.insert(QStringLiteral("video_codec"),
                                                       stream.value(QStringLiteral("codec_name")).toString());
                                 } else if (type == QLatin1String("audio") && !hasAudio) {
                                     hasAudio = true;
                                     validation.insert(QStringLiteral("audio_codec"),
                                                       stream.value(QStringLiteral("codec_name")).toString());
                                     validation.insert(QStringLiteral("audio_sample_rate"),
                                                       stream.value(QStringLiteral("sample_rate")).toString().toInt());
                                     validation.insert(QStringLiteral("audio_channels"),
                                                       stream.value(QStringLiteral("channels")).toInt());
                                     if (stream.contains(QStringLiteral("channel_layout"))) {
                                         validation.insert(QStringLiteral("audio_channel_layout"),
                                                           stream.value(QStringLiteral("channel_layout")).toString());
                                     }
                                 }
                             }
                             validation.insert(QStringLiteral("has_video"), hasVideo);
                             validation.insert(QStringLiteral("has_audio"), hasAudio);
                             // Disabled-but-present is deterministic (an=1/vn=1
                             // ignored) and fails; enabled-but-absent only warns,
                             // a timeline may legitimately have no audio track.
                             if ((!job->audioEnabled && hasAudio) || (!job->videoEnabled && hasVideo)) {
                                 ok = false;
                                 validation.insert(QStringLiteral("stream_mismatch"),
                                                   QStringLiteral("export disabled a stream that is present in the output"));
                             }
                             if (job->audioEnabled && !hasAudio) {
                                 validation.insert(QStringLiteral("audio_warning"),
                                                   QStringLiteral("no audio stream in output (silent timeline, muted master, or audio-only preset?)"));
                             }
                             // Requested audio shape vs probed reality: an
                             // encoder that resampled/downmixed/substituted
                             // used to complete "ok" with different audio
                             // than export{} asked for. Report, don't fail:
                             // inherited preset shapes may legitimately be
                             // adapted by MLT, but never silently.
                             if (job->audioEnabled && hasAudio && !job->audioSummary.isEmpty()) {
                                 QJsonArray mismatches;
                                 const QString wantCodec = job->audioSummary.value(QStringLiteral("codec")).toString().toLower();
                                 static const QMap<QString, QString> encoderToCodec = {
                                     {QStringLiteral("libopus"), QStringLiteral("opus")},
                                     {QStringLiteral("libmp3lame"), QStringLiteral("mp3")},
                                     {QStringLiteral("libvorbis"), QStringLiteral("vorbis")},
                                     {QStringLiteral("vorbis"), QStringLiteral("vorbis")},
                                     {QStringLiteral("libfaac"), QStringLiteral("aac")},
                                 };
                                 const QString gotCodec = validation.value(QStringLiteral("audio_codec")).toString();
                                 if (!wantCodec.isEmpty() && wantCodec != QLatin1String("copy")
                                     && encoderToCodec.value(wantCodec, wantCodec) != gotCodec) {
                                     mismatches.append(QStringLiteral("codec: requested %1, output %2").arg(wantCodec, gotCodec));
                                 }
                                 if (job->audioSummary.contains(QStringLiteral("sample_rate"))
                                     && job->audioSummary.value(QStringLiteral("sample_rate")).toInt()
                                            != validation.value(QStringLiteral("audio_sample_rate")).toInt()) {
                                     mismatches.append(QStringLiteral("sample_rate: requested %1 Hz, output %2 Hz")
                                                           .arg(job->audioSummary.value(QStringLiteral("sample_rate")).toInt())
                                                           .arg(validation.value(QStringLiteral("audio_sample_rate")).toInt()));
                                 }
                                 if (job->audioSummary.contains(QStringLiteral("channels"))
                                     && job->audioSummary.value(QStringLiteral("channels")).toInt() > 0
                                     && job->audioSummary.value(QStringLiteral("channels")).toInt()
                                            != validation.value(QStringLiteral("audio_channels")).toInt()) {
                                     mismatches.append(QStringLiteral("channels: requested %1, output %2")
                                                           .arg(job->audioSummary.value(QStringLiteral("channels")).toInt())
                                                           .arg(validation.value(QStringLiteral("audio_channels")).toInt()));
                                 }
                                 if (!mismatches.isEmpty()) {
                                     validation.insert(QStringLiteral("audio_mismatch"), mismatches);
                                     validation.insert(QStringLiteral("audio_warning"),
                                                       QStringLiteral("output audio shape differs from the requested export shape (see audio_mismatch); the encoder resampled/downmixed or MLT adapted the preset"));
                                 }
                             }
                             const double duration = root.value(QStringLiteral("format"))
                                                         .toObject()
                                                         .value(QStringLiteral("duration"))
                                                         .toString()
                                                         .toDouble();
                             validation.insert(QStringLiteral("duration_seconds"), duration);
                             const QJsonObject tags = root.value(QStringLiteral("format")).toObject()
                                                          .value(QStringLiteral("tags")).toObject();
                             if (!tags.isEmpty()) {
                                 validation.insert(QStringLiteral("metadata_tags"), tags);
                             }
                             if (!job->metadata.isEmpty()) {
                                 // Containers rename/drop tags (mp4 vs mkv vs mp3);
                                 // report per-key, never fail the render on tags.
                                 QJsonObject match;
                                 for (auto it = job->metadata.constBegin(); it != job->metadata.constEnd(); ++it) {
                                     const QString expected = it.value().toString();
                                     QString found;
                                     for (auto tag = tags.constBegin(); tag != tags.constEnd(); ++tag) {
                                         if (tag.key().compare(it.key(), Qt::CaseInsensitive) == 0
                                             || (it.key() == QLatin1String("author")
                                                 && tag.key().compare(QLatin1String("artist"), Qt::CaseInsensitive) == 0)) {
                                             found = tag.value().toString();
                                             break;
                                         }
                                     }
                                     match.insert(it.key(), found == expected);
                                 }
                                 validation.insert(QStringLiteral("metadata_match"), match);
                             }
                             ok = ok && duration > 0;
                         } else {
                             validation.insert(QStringLiteral("ffprobe_error"),
                                               QString::fromUtf8(*probeErr).left(500));
                             ok = false;
                         }
                         if (ok && !job->cancelRequested && !job->chaptersPath.isEmpty()) {
                             // The plan was validated at start, possibly
                             // long ago (queue + render): re-check roots
                             // and symlink, then commit atomically so a
                             // file/link planted meanwhile is not
                             // truncated (overwrite=false) or followed.
                             QString chaptersError;
                             bool chaptersOk = pathAllowed(job->chaptersPath, true);
                             if (!chaptersOk) {
                                 chaptersError = QStringLiteral("chapters path left the allowed roots");
                             } else {
                                 const QFileInfo chaptersInfo(job->chaptersPath);
                                 QTemporaryFile chaptersFile(
                                     chaptersInfo.absoluteDir().filePath(QStringLiteral(".mcplive-chapters-XXXXXX")));
                                 chaptersFile.setAutoRemove(false);
                                 if (!chaptersFile.open()) {
                                     chaptersError = chaptersFile.errorString();
                                 } else {
                                     chaptersFile.write(job->chaptersContent.toUtf8());
                                     chaptersFile.close();
                                     chaptersOk = commitTempFile(chaptersFile.fileName(), job->chaptersPath,
                                                                 job->overwrite, chaptersError);
                                 }
                             }
                             validation.insert(QStringLiteral("chapters_written"), chaptersOk);
                             if (chaptersOk) {
                                 validation.insert(QStringLiteral("chapters_path"), job->chaptersPath);
                             } else {
                                 // Render itself is fine; surface, don't fail it.
                                 validation.insert(QStringLiteral("chapters_error"), chaptersError);
                             }
                         }
                         validation.insert(QStringLiteral("ok"), ok);
                         job->validation = validation;
                         job->finishedAt = QDateTime::currentDateTimeUtc();
                         if (job->cancelRequested) {
                             job->state = QStringLiteral("cancelled");
                         } else if (ok) {
                             job->state = QStringLiteral("completed");
                             job->progress = 100;
                         } else {
                             job->state = QStringLiteral("failed");
                             if (job->error.isEmpty()) {
                                 job->error = QStringLiteral("Render finished but post-render validation failed "
                                                             "(see validation); the output file is not trustworthy.");
                             }
                         }
                         mirrorFinish(job);
                        probe->deleteLater();
                     });
    QTimer::singleShot(60000, probe, [probe]() {
        if (probe->state() != QProcess::NotRunning) {
            probe->kill(); // finished handler reports validation failure
        }
    });
    probe->start(QStringLiteral("ffprobe"),
                 {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-show_streams"),
                  QStringLiteral("-show_format"), QStringLiteral("-of"), QStringLiteral("json"), job->outputPath});
    if (!probe->waitForStarted(5000)) {
        QJsonObject validation;
        validation.insert(QStringLiteral("ok"), false);
        validation.insert(QStringLiteral("ffprobe_error"),
                          QStringLiteral("ffprobe not found on PATH; install ffmpeg to validate renders."));
        job->validation = validation;
        job->finishedAt = QDateTime::currentDateTimeUtc();
        job->state = job->cancelRequested ? QStringLiteral("cancelled") : QStringLiteral("failed");
        job->validateProcess = nullptr;
        mirrorFinish(job);
        probe->deleteLater();
    }
}

// ------------------------------------------------------- preset / params safety
// Presets are untrusted input (PLAN §8): a param like target= would
// redirect the output file. Whitelist keys and value shapes for both
// preset params (checked before use) and caller-supplied params.

bool isMetadataKey(const QString &key)
{
    // Project metadata keys as the GUI inserts them (export_meta):
    // meta.attr.<name>.markup, name is a plain token.
    static const QRegularExpression metaKey(QStringLiteral("^meta\\.attr\\.[A-Za-z0-9_.-]+\\.markup$"));
    return metaKey.match(key).hasMatch();
}

/** Executable/config suffixes a render/chapters sidecar must never plant
 *  in a broadly-allowed home root (Phase 13 a14; chapters a07 shares it). */
bool isDeniedOutputSuffix(const QString &suffix)
{
    static const QStringList denied = {
        QStringLiteral("sh"), QStringLiteral("bash"), QStringLiteral("zsh"), QStringLiteral("desktop"),
        QStringLiteral("service"), QStringLiteral("exe"), QStringLiteral("dll"), QStringLiteral("so"),
        QStringLiteral("dylib"), QStringLiteral("py"), QStringLiteral("js"), QStringLiteral("html"),
        QStringLiteral("kdenlive"), QStringLiteral("mlt"), QStringLiteral("conf"), QStringLiteral("ini"),
        QStringLiteral("bat"), QStringLiteral("cmd"), QStringLiteral("ps1"), QStringLiteral("appimage"),
    };
    return denied.contains(suffix.toLower());
}

bool paramKeyAllowed(const QString &key)
{
    if (isMetadataKey(key)) {
        return true;
    }
    static const QSet<QString> allowed = {
        QStringLiteral("f"),       QStringLiteral("vcodec"),  QStringLiteral("acodec"), QStringLiteral("crf"),
        QStringLiteral("vb"),      QStringLiteral("ab"),      QStringLiteral("aq"),     QStringLiteral("qscale"),
        QStringLiteral("g"),       QStringLiteral("preset"),  QStringLiteral("movflags"), QStringLiteral("pix_fmt"),
        QStringLiteral("width"),   QStringLiteral("height"),  QStringLiteral("r"),      QStringLiteral("ar"),
        QStringLiteral("ac"),      QStringLiteral("threads"), QStringLiteral("qcomp"),  QStringLiteral("bf"),
        QStringLiteral("subq"),    QStringLiteral("cmp"),     QStringLiteral("trellis"), QStringLiteral("properties"),
        QStringLiteral("real_time"), QStringLiteral("quality"), QStringLiteral("x265-params"),
        QStringLiteral("an"),      QStringLiteral("vn"),      QStringLiteral("audio_off"), QStringLiteral("video_off"),
        QStringLiteral("channels"), QStringLiteral("compression_level"),
        QStringLiteral("rc"),      QStringLiteral("vqp"),     QStringLiteral("vq"),     QStringLiteral("video_global_quality"),
        QStringLiteral("vbr"),     QStringLiteral("vtag"),    QStringLiteral("load_plugin"), QStringLiteral("glsl."),
        QStringLiteral("vpre"),    QStringLiteral("real_time"), QStringLiteral("row-mt"), QStringLiteral("quality"), QStringLiteral("x265-params"),
        // libvpx threading (pure parallelism, no quality change); without
        // these the upstream VP9 presets were rejected by the whitelist.
        QStringLiteral("tile-columns"), QStringLiteral("frame-parallel"), QStringLiteral("compression_level"),
        // Shipped profiles.xml presets (a04): without these every
        // "Video with Alpha" preset, PNG-with-alpha, SVT-AV1 and
        // MPEG-2/VOB were refused by the whitelist.
        QStringLiteral("mlt_image_format"), QStringLiteral("auto-alt-ref"), QStringLiteral("subcmp"),
        QStringLiteral("progressive"), QStringLiteral("bg"), QStringLiteral("vprofile"),
        QStringLiteral("mlt_profile"), QStringLiteral("svtav1-params"),
        // Color tagging (MLT avformat consumer -> FFmpeg AVCodecContext):
        // without these an agent cannot export full-range or HDR-tagged
        // (BT.2020/PQ/HLG) video at all; values are enum-validated below.
        QStringLiteral("color_range"), QStringLiteral("color_primaries"),
        QStringLiteral("color_trc"),   QStringLiteral("colorspace"),
    };
    return allowed.contains(key);
}

bool paramValueSafe(const QString &value)
{
    // No paths, no shell/MLT separators, no placeholders left unresolved.
    static const QRegularExpression safe(QStringLiteral("^[A-Za-z0-9_+.:=-]+$"));
    return !value.isEmpty() && value.size() <= 128 && safe.match(value).hasMatch() && !value.contains(QLatin1Char('%'));
}

// Bitrate token -> bits/s, or -1. Plain integer with optional k/M
// suffix only: "0", "-5k", "1e9" and 30-digit values are refused so a
// caller/preset cannot ask the encoder for an absurd allocation.
qint64 parseBitrate(const QString &value)
{
    static const QRegularExpression re(QStringLiteral("^([1-9][0-9]{0,9})([kKmM])?$"));
    const auto match = re.match(value);
    if (!match.hasMatch()) {
        return -1;
    }
    qint64 bits = match.captured(1).toLongLong();
    const QString suffix = match.captured(2).toLower();
    if (suffix == QLatin1String("k")) {
        bits *= 1000;
    } else if (suffix == QLatin1String("m")) {
        bits *= 1000000;
    }
    return bits;
}

ToolResult validateParams(const RenderPresetParams &params, const QString &origin)
{
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        if (!paramKeyAllowed(it.key())) {
            return codedError(QStringLiteral("unsafe_preset_param"),
                              QStringLiteral("Refusing %1: parameter '%2' is not on the render whitelist "
                                             "(target=/output redirection and arbitrary MLT consumer options are "
                                             "never accepted from presets or callers). Remove it or pick another preset "
                                             "(render action \"presets\").")
                                  .arg(origin, it.key()));
        }
        if (isMetadataKey(it.key())) {
            // Metadata is free text (titles have spaces); params become XML
            // attributes on the MLT consumer, so only control chars and
            // absurd lengths are unsafe. Newlines would also break the
            // advanced-params text round-trip in the GUI.
            const QString &value = it.value();
            // Presets round-trip through a space-separated key=value string
            // (insertFromString splits on whitespace + token with '='):
            // title "x target=/tmp/evil" would smuggle a second param.
            static const QRegularExpression smuggledToken(QStringLiteral("\\s+\\S*="));
            bool badValue = value.isEmpty() || value.size() > 512 || smuggledToken.match(value).hasMatch();
            for (const QChar ch : value) {
                if (ch.unicode() < 0x20 || ch.unicode() == 0x7f) {
                    badValue = true;
                    break;
                }
            }
            if (badValue) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: metadata '%2' must be 1..512 chars without control characters/newlines or a smuggled ' key=value' token.")
                                      .arg(origin, it.key()));
            }
            continue;
        }
        if (it.key() == QLatin1String("properties")) {
            // MLT preset names are relative paths ("dv_pal_wide/DVD",
            // "lossless/Ut Video"); allow slash/space but never traversal
            // or an absolute path.
            static const QRegularExpression presetName(QStringLiteral("^[A-Za-z0-9_+.:/ -]+$"));
            if (it.value().isEmpty() || it.value().size() > 128 || !presetName.match(it.value()).hasMatch() ||
                it.value().contains(QStringLiteral("..")) || it.value().startsWith(QLatin1Char('/'))) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: properties='%2' must be a plain MLT preset name, not a path.")
                                      .arg(origin, it.value()));
            }
        } else if (!paramValueSafe(it.value())) {
            return codedError(QStringLiteral("unsafe_preset_param"),
                              QStringLiteral("Refusing %1: value of '%2' ('%3') is not a plain encoder token. "
                                             "Paths, separators and %placeholders are rejected.")
                                  .arg(origin, it.key(), it.value()));
        }
        // Semantic checks: token-shaped values can crash melt (SIGSEGV in
        // the avformat consumer: preset=banana, pix_fmt=banana) or silently
        // produce audio-only files. Reject them before starting a job.
        if (it.key() == QLatin1String("preset")) {
            static const QStringList presets = {QStringLiteral("ultrafast"), QStringLiteral("superfast"), QStringLiteral("veryfast"),
                                                QStringLiteral("faster"),    QStringLiteral("fast"),      QStringLiteral("medium"),
                                                QStringLiteral("slow"),      QStringLiteral("slower"),    QStringLiteral("veryslow"),
                                                QStringLiteral("placebo"),   QStringLiteral("default")};
            bool numeric = false;
            const int svt = it.value().toInt(&numeric); // libsvtav1 speed presets are numeric
            if (!presets.contains(it.value()) && !(numeric && svt >= 0 && svt <= 13)) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: preset '%2' is not a known encoder preset.").arg(origin, it.value()));
            }
        }
        if (it.key() == QLatin1String("pix_fmt")) {
            static const QRegularExpression pixFmt(QStringLiteral("^(yuv|yuva|rgb|rgba|argb|bgra|bgr|gray|nv|p0|p1|gbr)[a-z0-9]*$"));
            if (!pixFmt.match(it.value()).hasMatch()) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: pix_fmt '%2' is not a known pixel format.").arg(origin, it.value()));
            }
        }
        // Raw params must not bypass the export{} ranges: a preset or
        // caller asking for width=999999 / threads=9999 is a resource
        // exhaustion request, not an encoder choice.
        static const QMap<QString, QPair<double, double>> numericRanges = {
            {QStringLiteral("width"), {16, 7680}},   {QStringLiteral("height"), {16, 4320}},
            {QStringLiteral("crf"), {0, 51}},        {QStringLiteral("g"), {0, 1000}},
            {QStringLiteral("ar"), {8000, 192000}},  {QStringLiteral("ac"), {1, 8}},
            {QStringLiteral("threads"), {0, 64}},    {QStringLiteral("bf"), {0, 16}},
            {QStringLiteral("subq"), {0, 11}},       {QStringLiteral("trellis"), {0, 2}},
            {QStringLiteral("qscale"), {0, 51}},     {QStringLiteral("aq"), {-1, 10}},
            {QStringLiteral("qcomp"), {0, 1}},       {QStringLiteral("r"), {1, 240}},
            {QStringLiteral("quality"), {0, 100}},   {QStringLiteral("channels"), {1, 8}},
            {QStringLiteral("compression_level"), {0, 12}},
            {QStringLiteral("vqp"), {0, 51}},        {QStringLiteral("vq"), {0, 51}},
            {QStringLiteral("video_global_quality"), {0, 51}},
            {QStringLiteral("auto-alt-ref"), {0, 1}}, {QStringLiteral("subcmp"), {0, 200}},
            {QStringLiteral("progressive"), {0, 1}}, {QStringLiteral("bg"), {0, 1}},
            {QStringLiteral("vprofile"), {0, 5}},
        };
        if (numericRanges.contains(it.key())) {
            bool ok = false;
            double value = it.value().toDouble(&ok);
            if (!ok && it.key() == QLatin1String("r") && it.value().contains(QLatin1Char('/'))) {
                const QStringList parts = it.value().split(QLatin1Char('/'));
                if (parts.size() == 2 && parts[1].toDouble() != 0) {
                    value = parts[0].toDouble() / parts[1].toDouble();
                    ok = value > 0;
                }
            }
            const auto range = numericRanges.value(it.key());
            if (!ok || value < range.first || value > range.second) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: '%2=%3' is outside %4..%5. Use the typed export{} "
                                                 "fields (same ranges) or pick another preset.")
                                      .arg(origin, it.key(), it.value())
                                      .arg(range.first)
                                      .arg(range.second));
            }
        }
        // Audio shape keys are integers in every encoder: ar=48000.5 /
        // ac=2.5 / channels=2.5 / aq=2.5 passed the double range check
        // above and only failed (or silently truncated) inside MLT.
        static const QSet<QString> integerKeys = {QStringLiteral("ar"), QStringLiteral("ac"),
                                                  QStringLiteral("channels"), QStringLiteral("aq"),
                                                  QStringLiteral("compression_level")};
        if (integerKeys.contains(it.key())) {
            bool intOk = false;
            it.value().toInt(&intOk);
            if (!intOk) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: '%2=%3' must be a whole number (sample rate Hz, "
                                                 "channel count, or quality step). Use the typed export{} fields "
                                                 "(sample_rate/channels/audio_quality).")
                                      .arg(origin, it.key(), it.value()));
            }
        }
        // Stream switches are 0/1 in MLT; an=banana read as "audio on"
        // everywhere the code tests an=="1", silently keeping audio the
        // caller meant to drop.
        static const QSet<QString> switchKeys = {QStringLiteral("an"), QStringLiteral("vn"),
                                                 QStringLiteral("audio_off"), QStringLiteral("video_off")};
        if (switchKeys.contains(it.key()) && it.value() != QLatin1String("0") && it.value() != QLatin1String("1")) {
            return codedError(QStringLiteral("unsafe_preset_param"),
                              QStringLiteral("Refusing %1: '%2=%3' must be 0 or 1 (or use export.audio_enabled / "
                                             "export.video_enabled).")
                                  .arg(origin, it.key(), it.value()));
        }
        if ((it.key() == QLatin1String("vb") && it.value() != QLatin1String("0")) || it.key() == QLatin1String("ab")) {
            const qint64 bits = parseBitrate(it.value());
            const qint64 cap = it.key() == QLatin1String("vb") ? 1000000000LL : 20000000LL;
            if (bits <= 0 || bits > cap) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: '%2=%3' is not a sane bitrate (plain integer, "
                                                 "optional k/M suffix, at most %4 bit/s; e.g. vb=12M, ab=192k).")
                                      .arg(origin, it.key(), it.value())
                                      .arg(cap));
            }
        }
        if (it.key() == QLatin1String("f")) {
            // Muxer allowlist: tee/segment/hls/dash-style muxers write
            // extra files or streams beyond output_path.
            static const QStringList formats = {
                QStringLiteral("mp4"), QStringLiteral("matroska"), QStringLiteral("webm"), QStringLiteral("mov"),
                QStringLiteral("mp3"), QStringLiteral("wav"), QStringLiteral("avi"), QStringLiteral("mpeg"),
                QStringLiteral("asf"), QStringLiteral("dvd"), QStringLiteral("image2"), QStringLiteral("gif"),
                QStringLiteral("flac"), QStringLiteral("ogg"), QStringLiteral("opus"), QStringLiteral("m4a"),
                QStringLiteral("aac"), QStringLiteral("mp2"), QStringLiteral("ac3"), QStringLiteral("eac3"),
                QStringLiteral("mxf"), QStringLiteral("nut"), QStringLiteral("s16le"), QStringLiteral("f32le"),
            };
            if (!formats.contains(it.value())) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: container 'f=%2' is not on the muxer allowlist "
                                                 "(%3). Muxers that write extra files/streams are never accepted.")
                                      .arg(origin, it.value(), formats.join(QStringLiteral(", "))));
            }
        }
        if (it.key() == QLatin1String("x265-params")) {
            // x265 options include file-writing ones (csv=, recon=):
            // only numeric rate-control subkeys generated by the preset
            // model / GUI may pass.
            static const QStringList subKeys = {
                QStringLiteral("crf"), QStringLiteral("bitrate"), QStringLiteral("vbv-maxrate"),
                QStringLiteral("vbv-bufsize"), QStringLiteral("bframes"), QStringLiteral("keyint"),
                QStringLiteral("interlace"), QStringLiteral("scenecut"), QStringLiteral("open-gop"),
                QStringLiteral("qp"), QStringLiteral("min-keyint"), QStringLiteral("ref"), QStringLiteral("rd"),
            };
            for (const QString &part : it.value().split(QLatin1Char(':'))) {
                const QString subKey = part.section(QLatin1Char('='), 0, 0);
                const QString subValue = part.section(QLatin1Char('='), 1);
                bool numeric = false;
                subValue.toDouble(&numeric);
                const double subNum = subValue.toDouble();
                if (!subKeys.contains(subKey) || !(numeric || subValue == QLatin1String("tff") || subValue == QLatin1String("bff"))
                    || (numeric && (subNum < 0 || subNum > 1000000))) {
                    return codedError(QStringLiteral("unsafe_preset_param"),
                                      QStringLiteral("Refusing %1: x265-params sub-option '%2' is not allowed "
                                                     "(file-writing x265 options such as csv=/recon= are refused; "
                                                     "allowed: %3).")
                                          .arg(origin, part, subKeys.join(QStringLiteral(", "))));
                }
            }
        }
        if (it.key() == QLatin1String("mlt_image_format")) {
            static const QStringList formats = {QStringLiteral("rgba"), QStringLiteral("argb"), QStringLiteral("bgra"),
                                                QStringLiteral("abgr"), QStringLiteral("yuv422"), QStringLiteral("yuv420p")};
            if (!formats.contains(it.value())) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: mlt_image_format='%2' is not a plain MLT image format (%3).")
                                      .arg(origin, it.value(), formats.join(QStringLiteral(", "))));
            }
        }
        if (it.key() == QLatin1String("svtav1-params")) {
            static const QStringList subKeys = {
                QStringLiteral("scd"), QStringLiteral("enable-dg"), QStringLiteral("pred-struct"), QStringLiteral("lp"),
                QStringLiteral("tile-columns"), QStringLiteral("tile-rows"), QStringLiteral("fast-decode"),
                QStringLiteral("tune"), QStringLiteral("film-grain"), QStringLiteral("film-grain-denoise"),
                QStringLiteral("enable-overlays"), QStringLiteral("enable-variance-boost"),
                QStringLiteral("variance-boost-strength"), QStringLiteral("variance-octile"),
                QStringLiteral("enable-qm"), QStringLiteral("qm-min"), QStringLiteral("qm-max")};
            for (const QString &part : it.value().split(QLatin1Char(':'))) {
                bool numeric = false;
                part.section(QLatin1Char('='), 1).toDouble(&numeric);
                if (!subKeys.contains(part.section(QLatin1Char('='), 0, 0)) || !numeric) {
                    return codedError(QStringLiteral("unsafe_preset_param"),
                                      QStringLiteral("Refusing %1: svtav1-params sub-option '%2' is not allowed (numeric subkeys only).")
                                          .arg(origin, part));
                }
            }
        }
        {
            // Color tags are enums, not free tokens: a typo must fail here
            // with the valid list instead of silently exporting untagged
            // (players then guess 601/709 and HDR/full-range is lost).
            static const QMap<QString, QStringList> colorEnums = {
                {QStringLiteral("color_range"),
                 {QStringLiteral("tv"), QStringLiteral("pc")}},
                {QStringLiteral("color_primaries"),
                 {QStringLiteral("bt709"), QStringLiteral("bt470m"), QStringLiteral("bt470bg"), QStringLiteral("smpte170m"),
                  QStringLiteral("smpte240m"), QStringLiteral("film"), QStringLiteral("bt2020"), QStringLiteral("smpte428"),
                  QStringLiteral("smpte431"), QStringLiteral("smpte432"), QStringLiteral("jedec-p22"), QStringLiteral("ebu3213")}},
                {QStringLiteral("color_trc"),
                 {QStringLiteral("bt709"), QStringLiteral("gamma22"), QStringLiteral("gamma28"), QStringLiteral("smpte170m"),
                  QStringLiteral("smpte240m"), QStringLiteral("linear"), QStringLiteral("log100"), QStringLiteral("log316"),
                  QStringLiteral("iec61966-2-4"), QStringLiteral("bt1361e"), QStringLiteral("iec61966-2-1"),
                  QStringLiteral("bt2020-10"), QStringLiteral("bt2020-12"), QStringLiteral("smpte2084"),
                  QStringLiteral("smpte428"), QStringLiteral("arib-std-b67")}},
                {QStringLiteral("colorspace"),
                 {QStringLiteral("rgb"), QStringLiteral("bt709"), QStringLiteral("fcc"), QStringLiteral("bt470bg"),
                  QStringLiteral("smpte170m"), QStringLiteral("smpte240m"), QStringLiteral("ycgco"), QStringLiteral("bt2020nc"),
                  QStringLiteral("bt2020c"), QStringLiteral("smpte2085"), QStringLiteral("chroma-derived-nc"),
                  QStringLiteral("chroma-derived-c"), QStringLiteral("ictcp")}},
            };
            const auto enumIt = colorEnums.constFind(it.key());
            if (enumIt != colorEnums.constEnd() && !enumIt->contains(it.value())) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: '%2=%3' is not a valid color tag (valid: %4). "
                                                 "For HDR10 use color_primaries=bt2020 color_trc=smpte2084 colorspace=bt2020nc "
                                                 "color_range=tv with a 10-bit pix_fmt; for HLG use color_trc=arib-std-b67.")
                                      .arg(origin, it.key(), it.value(), enumIt->join(QStringLiteral(", "))));
            }
        }
    }
    // Odd dimensions with chroma-subsampled pix_fmt crash/fail inside
    // the encoder; rgb/alpha formats legitimately allow them.
    const QString pixFmt = params.value(QStringLiteral("pix_fmt"));
    if (pixFmt.startsWith(QLatin1String("yuv4")) || pixFmt.startsWith(QLatin1String("yuva4")) || pixFmt.startsWith(QLatin1String("nv"))) {
        for (const QString &dim : {QStringLiteral("width"), QStringLiteral("height")}) {
            bool ok = false;
            const int v = params.value(dim).toInt(&ok);
            if (ok && (v % 2) != 0) {
                return codedError(QStringLiteral("unsafe_preset_param"),
                                  QStringLiteral("Refusing %1: %2=%3 must be even with pix_fmt=%4.").arg(origin, dim).arg(v).arg(pixFmt));
            }
        }
    }
    return ToolResult::ok({});
}


bool isAudioOnlyFormat(const QString &format); // defined with codec validation below

// Phase 13: typed export options (GUI parity). Maps friendly fields to
// whitelisted encoder params with range validation that teaches.
ToolResult applyExportOptions(const QJsonObject &exp, RenderPresetParams &params, QString &label,
                              bool *twoPass = nullptr, QString *subtitlesMode = nullptr,
                              bool *subtitlesExplicit = nullptr, QSet<QString> *touchedKeys = nullptr)
{
    // Keys the caller explicitly set via export{}, even when the value
    // equals the preset/format default: diffing params before/after
    // missed those, so validateCodecCompat downgraded an explicitly
    // requested bad combo (aac restated + f=webm) to a warning.
    auto touch = [touchedKeys](const QString &key) {
        if (touchedKeys) touchedKeys->insert(key);
    };
    auto bad = [](const QString &msg) { return codedError(QStringLiteral("invalid_argument"), msg); };
    if (exp.contains(QStringLiteral("platform")) && !exp.value(QStringLiteral("platform")).isString()) {
        return bad(QStringLiteral("export.platform must be a string (youtube, youtube-4k, reels, tiktok, shorts, square)."));
    }
    const QString platform = exp.value(QStringLiteral("platform")).toString().trimmed().toLower();
    if (!platform.isEmpty()) {
        struct Plat { const char *w; const char *h; const char *crf; const char *ab; };
        const QMap<QString, Plat> plats = {
            {QStringLiteral("youtube"), {"1920", "1080", "18", "192k"}},
            {QStringLiteral("youtube-4k"), {"3840", "2160", "18", "192k"}},
            {QStringLiteral("reels"), {"1080", "1920", "20", "160k"}},
            {QStringLiteral("tiktok"), {"1080", "1920", "20", "160k"}},
            {QStringLiteral("shorts"), {"1080", "1920", "20", "160k"}},
            {QStringLiteral("square"), {"1080", "1080", "20", "160k"}},
        };
        if (!plats.contains(platform)) {
            return bad(QStringLiteral("Unknown export.platform '%1'. Valid: youtube, youtube-4k, reels, tiktok, shorts, square.").arg(platform));
        }
        const Plat &pl = plats[platform];
        params.insert(QStringLiteral("width"), QString::fromLatin1(pl.w));
        params.insert(QStringLiteral("height"), QString::fromLatin1(pl.h));
        params.insert(QStringLiteral("crf"), QString::fromLatin1(pl.crf));
        params.insert(QStringLiteral("ab"), QString::fromLatin1(pl.ab));
        touch(QStringLiteral("width"));
        touch(QStringLiteral("height"));
        touch(QStringLiteral("crf"));
        touch(QStringLiteral("ab"));
        label += QStringLiteral("+") + platform;
    }
    auto intField = [&](const char *name, const char *key, int lo, int hi, const QString &hint) -> ToolResult {
        if (!exp.contains(QLatin1String(name))) return ToolResult::ok({});
        const QJsonValue raw = exp.value(QLatin1String(name));
        // No silent coercion: "1920", 1920.9 and true are not integers.
        if (!raw.isDouble() || raw.toDouble() != qFloor(raw.toDouble())) {
            return bad(QStringLiteral("export.%1 must be an integer %2..%3 (%4).").arg(QLatin1String(name)).arg(lo).arg(hi).arg(hint));
        }
        const int v = raw.toInt(-1);
        if (v < lo || v > hi) return bad(QStringLiteral("export.%1 must be %2..%3 (%4); got %5.").arg(QLatin1String(name)).arg(lo).arg(hi).arg(hint).arg(v));
        params.insert(QLatin1String(key), QString::number(v));
        touch(QLatin1String(key));
        return ToolResult::ok({});
    };
    ToolResult r;
    if ((r = intField("width", "width", 16, 7680, QStringLiteral("output width px, even recommended"))).isError) return r;
    if ((r = intField("height", "height", 16, 4320, QStringLiteral("output height px"))).isError) return r;
    if ((r = intField("crf", "crf", 0, 51, QStringLiteral("0 lossless .. 51 worst, 18-23 typical"))).isError) return r;
    if ((r = intField("sample_rate", "ar", 8000, 192000, QStringLiteral("audio Hz, 48000 typical"))).isError) return r;
    if ((r = intField("channels", "ac", 1, 8, QStringLiteral("audio channels, 2 stereo"))).isError) return r;
    if (exp.contains(QStringLiteral("channels"))) {
        // MLT mixes to the profile "channels" and encodes with ffmpeg
        // "ac"; setting only ac left a stale preset/project channels=
        // fighting the requested count (GUI sets channels=, see
        // RenderWidget::refreshParams). Keep both in sync.
        params.insert(QStringLiteral("channels"), params.value(QStringLiteral("ac")));
        touch(QStringLiteral("channels"));
    }
    if ((r = intField("gop", "g", 1, 1000, QStringLiteral("keyframe interval frames"))).isError) return r;
    if (exp.contains(QStringLiteral("fps"))) {
        if (!exp.value(QStringLiteral("fps")).isDouble()) {
            return bad(QStringLiteral("export.fps must be a number 1..240 (e.g. 25, 29.97, 60)."));
        }
        const double fps = exp.value(QStringLiteral("fps")).toDouble(0);
        if (fps < 1 || fps > 240) return bad(QStringLiteral("export.fps must be 1..240 (e.g. 25, 29.97, 60); got %1.").arg(fps));
        params.insert(QStringLiteral("r"), QString::number(fps, 'g', 6));
        touch(QStringLiteral("r"));
    }
    auto strField = [&](const char *name, const char *key, const QStringList &valid) -> ToolResult {
        if (!exp.contains(QLatin1String(name))) return ToolResult::ok({});
        if (!exp.value(QLatin1String(name)).isString()) {
            return bad(QStringLiteral("export.%1 must be a string.").arg(QLatin1String(name)));
        }
        const QString v = exp.value(QLatin1String(name)).toString().trimmed();
        if (!valid.isEmpty() && !valid.contains(v)) {
            return bad(QStringLiteral("export.%1 '%2' is not supported. Valid: %3.").arg(QLatin1String(name), v, valid.join(QStringLiteral(", "))));
        }
        if (!paramValueSafe(v)) return bad(QStringLiteral("export.%1 must be a plain encoder token.").arg(QLatin1String(name)));
        params.insert(QLatin1String(key), v);
        // Without touch(), explicitKeys never saw vcodec/acodec/vb/ab/
        // pix_fmt/preset, so validateCodecCompat downgraded explicit
        // bad combos (aac in webm) to warnings.
        touch(QLatin1String(key));
        return ToolResult::ok({});
    };
    if ((r = strField("video_codec", "vcodec", {QStringLiteral("libx264"), QStringLiteral("libx265"), QStringLiteral("libvpx-vp9"), QStringLiteral("libaom-av1"), QStringLiteral("mpeg4"), QStringLiteral("prores_ks"), QStringLiteral("libvpx"), QStringLiteral("qtrle"), QStringLiteral("ffv1"), QStringLiteral("copy"), QStringLiteral("h264_nvenc"), QStringLiteral("hevc_nvenc"), QStringLiteral("av1_nvenc"), QStringLiteral("h264_vaapi"), QStringLiteral("hevc_vaapi"), QStringLiteral("vp9_vaapi"), QStringLiteral("h264_qsv"), QStringLiteral("hevc_qsv"), QStringLiteral("vp9_qsv"), QStringLiteral("av1_qsv"), QStringLiteral("h264_amf"), QStringLiteral("hevc_amf"), QStringLiteral("av1_amf"), QStringLiteral("h264_videotoolbox"), QStringLiteral("hevc_videotoolbox")})).isError) return r;
    if ((r = strField("audio_codec", "acodec", {QStringLiteral("aac"), QStringLiteral("libopus"), QStringLiteral("libmp3lame"), QStringLiteral("pcm_s16le"), QStringLiteral("pcm_s24le"), QStringLiteral("pcm_f32le"), QStringLiteral("flac"), QStringLiteral("ac3"), QStringLiteral("libvorbis"), QStringLiteral("alac"), QStringLiteral("copy"), QStringLiteral("none")})).isError) return r;
    if ((r = strField("encoder_preset", "preset", {QStringLiteral("ultrafast"), QStringLiteral("superfast"), QStringLiteral("veryfast"), QStringLiteral("faster"), QStringLiteral("fast"), QStringLiteral("medium"), QStringLiteral("slow"), QStringLiteral("slower"), QStringLiteral("veryslow")})).isError) return r;
    if ((r = strField("video_bitrate", "vb", {})).isError) return r;
    if ((r = strField("audio_bitrate", "ab", {})).isError) return r;
    if (exp.contains(QStringLiteral("video_bitrate"))
        && (params.value(QStringLiteral("vb")) != QLatin1String("0") && parseBitrate(params.value(QStringLiteral("vb"))) <= 0 || parseBitrate(params.value(QStringLiteral("vb"))) > 1000000000LL)) {
        return bad(QStringLiteral("export.video_bitrate must be a plain bitrate like 8000k or 12M (at most 1000M)."));
    }
    if (exp.contains(QStringLiteral("audio_bitrate"))
        && (parseBitrate(params.value(QStringLiteral("ab"))) <= 0 || parseBitrate(params.value(QStringLiteral("ab"))) > 20000000LL)) {
        return bad(QStringLiteral("export.audio_bitrate must be a plain bitrate like 192k (at most 20M)."));
    }
    if ((r = strField("pix_fmt", "pix_fmt", {QStringLiteral("yuv420p"), QStringLiteral("yuv422p"), QStringLiteral("yuv444p"), QStringLiteral("nv12"), QStringLiteral("p010le"), QStringLiteral("yuva420p"), QStringLiteral("yuv422p10le"), QStringLiteral("yuv444p10le"), QStringLiteral("yuva444p10le"), QStringLiteral("argb"), QStringLiteral("bgra"), QStringLiteral("rgba")})).isError) return r;
    // Phase 13 a06: audio/video enable, audio-only, quality, layout.
    // GUI parity: audio_box/video_box -> an/audio_off, vn/video_off
    // (renderwidget refreshParams); "none" is not an MLT codec.
    auto boolField = [&](const char *name, bool fallback, bool &value, bool &present) -> ToolResult {
        present = exp.contains(QLatin1String(name));
        value = fallback;
        if (!present) return ToolResult::ok({});
        if (!exp.value(QLatin1String(name)).isBool()) {
            return bad(QStringLiteral("export.%1 must be true or false.").arg(QLatin1String(name)));
        }
        value = exp.value(QLatin1String(name)).toBool();
        return ToolResult::ok({});
    };
    bool audioEnabled = true, videoEnabled = true, audioOnly = false;
    bool hasAudioEnabled = false, hasVideoEnabled = false, hasAudioOnly = false;
    if ((r = boolField("audio_enabled", true, audioEnabled, hasAudioEnabled)).isError) return r;
    if ((r = boolField("video_enabled", true, videoEnabled, hasVideoEnabled)).isError) return r;
    if ((r = boolField("audio_only", false, audioOnly, hasAudioOnly)).isError) return r;
    if (exp.value(QStringLiteral("audio_codec")).toString() == QLatin1String("none")) {
        if (hasAudioEnabled && audioEnabled) {
            return bad(QStringLiteral("export.audio_codec=\"none\" conflicts with audio_enabled=true; drop one."));
        }
        audioEnabled = false;
    }
    if (exp.value(QStringLiteral("video_codec")).toString() == QLatin1String("none")) {
        if (hasVideoEnabled && videoEnabled) {
            return bad(QStringLiteral("export.video_codec=\"none\" conflicts with video_enabled=true; drop one (or use audio_only=true)."));
        }
        videoEnabled = false;
    }
    if (audioOnly) {
        if (hasVideoEnabled && videoEnabled) {
            return bad(QStringLiteral("export.audio_only=true conflicts with video_enabled=true; audio_only is shorthand for video_enabled=false."));
        }
        if (hasAudioEnabled && !audioEnabled) {
            return bad(QStringLiteral("export.audio_only=true conflicts with audio_enabled=false; that would render neither audio nor video."));
        }
        if (exp.value(QStringLiteral("audio_codec")).toString() == QLatin1String("none")) {
            // audio_only re-enabled audio below, silently resurrecting
            // the stream audio_codec=none just disabled (golden 74).
            return bad(QStringLiteral("export.audio_only=true conflicts with audio_codec=\"none\"; that would render neither audio nor video. Drop one."));
        }
        videoEnabled = false;
        audioEnabled = true;
    }
    // Integration a05xa06: an export{} that never mentions streams must not
    // re-enable audio/video a preset disabled (an/vn inherited); only an
    // explicit audio_enabled/video_enabled/audio_only/codec=none touches it.
    // But naming an audio codec/bitrate/shape IS mentioning the stream:
    // preset an=1 + export.audio_codec=aac used to silently drop the
    // codec and render silent. Explicit audio fields imply enabled
    // (unless audio_enabled=false was also passed, which conflicts below).
    const bool mentionsAudio = exp.contains(QStringLiteral("audio_codec"))
        || exp.contains(QStringLiteral("audio_bitrate")) || exp.contains(QStringLiteral("audio_quality"))
        || exp.contains(QStringLiteral("sample_rate")) || exp.contains(QStringLiteral("channels"))
        || exp.contains(QStringLiteral("channel_layout"));
    const bool mentionsVideo = exp.contains(QStringLiteral("video_codec")) || exp.contains(QStringLiteral("platform"))
        || exp.contains(QStringLiteral("width")) || exp.contains(QStringLiteral("height"))
        || exp.contains(QStringLiteral("crf")) || exp.contains(QStringLiteral("video_bitrate"));
    if (hasAudioEnabled && !audioEnabled && exp.contains(QStringLiteral("audio_codec"))
        && exp.value(QStringLiteral("audio_codec")).toString() != QLatin1String("none")) {
        return bad(QStringLiteral("export.audio_codec='%1' conflicts with audio_enabled=false; drop one.")
                       .arg(exp.value(QStringLiteral("audio_codec")).toString()));
    }
    if (hasVideoEnabled && !videoEnabled && exp.contains(QStringLiteral("video_codec"))
        && exp.value(QStringLiteral("video_codec")).toString() != QLatin1String("none")) {
        return bad(QStringLiteral("export.video_codec='%1' conflicts with video_enabled=false; drop one.")
                       .arg(exp.value(QStringLiteral("video_codec")).toString()));
    }
    if (!hasAudioEnabled && !audioOnly
        && exp.value(QStringLiteral("audio_codec")).toString() != QLatin1String("none")) {
        audioEnabled = mentionsAudio
            || (params.value(QStringLiteral("an")) != QLatin1String("1")
                && params.value(QStringLiteral("acodec")) != QLatin1String("none"));
    }
    if (!hasVideoEnabled && !audioOnly
        && exp.value(QStringLiteral("video_codec")).toString() != QLatin1String("none")) {
        videoEnabled = mentionsVideo
            || (params.value(QStringLiteral("vn")) != QLatin1String("1")
                && params.value(QStringLiteral("vcodec")) != QLatin1String("none"));
    }
    if (isAudioOnlyFormat(params.value(QStringLiteral("f"))) && !hasVideoEnabled) {
        // f=mp3/wav/flac/... cannot carry video even when the preset
        // forgot vn=1; without this, dry_run/summary claimed
        // video_enabled=true for an mp3 render.
        videoEnabled = false;
    }
    if (!audioEnabled && !videoEnabled) {
        return bad(QStringLiteral("Rendering without audio and video does not work (same rule as the GUI export dialog): enable at least one of export.audio_enabled / export.video_enabled."));
    }
    if (exp.contains(QStringLiteral("sample_rate"))) {
        static const QList<int> rates = {8000, 11025, 16000, 22050, 32000, 44100, 48000, 88200, 96000, 176400, 192000};
        if (!rates.contains(exp.value(QStringLiteral("sample_rate")).toInt())) {
            return bad(QStringLiteral("export.sample_rate %1 is not a standard rate. Valid: 8000, 11025, 16000, 22050, 32000, 44100, 48000 (typical), 88200, 96000, 176400, 192000.")
                           .arg(exp.value(QStringLiteral("sample_rate")).toInt()));
        }
    }
    if (exp.contains(QStringLiteral("audio_quality"))) {
        if (exp.contains(QStringLiteral("audio_bitrate"))) {
            return bad(QStringLiteral("Pass either export.audio_quality (VBR, aq) or export.audio_bitrate (CBR/ABR, ab), not both; they fight over rate control."));
        }
        if (!exp.value(QStringLiteral("audio_quality")).isDouble()
            || exp.value(QStringLiteral("audio_quality")).toDouble() != qFloor(exp.value(QStringLiteral("audio_quality")).toDouble())) {
            return bad(QStringLiteral("export.audio_quality must be an integer -1..10."));
        }
        const int aq = exp.value(QStringLiteral("audio_quality")).toInt(-99);
        if (aq < -1 || aq > 10) {
            return bad(QStringLiteral("export.audio_quality must be -1..10 (vorbis -1..10 higher=better, mp3 0..9 lower=better); got %1. For aac/opus prefer audio_bitrate.").arg(aq));
        }
        params.insert(QStringLiteral("aq"), QString::number(aq));
        touch(QStringLiteral("aq"));
        params.remove(QStringLiteral("ab"));
    }
    if (exp.contains(QStringLiteral("channel_layout"))) {
        if (!exp.value(QStringLiteral("channel_layout")).isString()) {
            return bad(QStringLiteral("export.channel_layout must be a string: mono, stereo, 2.1, 5.1, 7.1 (or use channels=1..8)."));
        }
        const QString layout = exp.value(QStringLiteral("channel_layout")).toString().trimmed().toLower();
        const QMap<QString, int> layouts = {{QStringLiteral("mono"), 1}, {QStringLiteral("stereo"), 2}, {QStringLiteral("2.1"), 3},
                                            {QStringLiteral("5.1"), 6}, {QStringLiteral("7.1"), 8}};
        if (!layouts.contains(layout)) {
            return bad(QStringLiteral("Unknown export.channel_layout '%1'. Valid: mono, stereo, 2.1, 5.1, 7.1 (or use channels=1..8).").arg(layout));
        }
        if (exp.contains(QStringLiteral("channels")) && exp.value(QStringLiteral("channels")).toInt() != layouts.value(layout)) {
            return bad(QStringLiteral("export.channel_layout '%1' means %2 channels but export.channels=%3; make them agree or drop one.")
                           .arg(layout).arg(layouts.value(layout)).arg(exp.value(QStringLiteral("channels")).toInt()));
        }
        params.insert(QStringLiteral("ac"), QString::number(layouts.value(layout)));
        params.insert(QStringLiteral("channels"), QString::number(layouts.value(layout)));
        touch(QStringLiteral("ac"));
        touch(QStringLiteral("channels"));
    }
    if (!audioEnabled) {
        for (const char *conflict : {"audio_bitrate", "audio_quality", "sample_rate", "channels", "channel_layout"}) {
            if (exp.contains(QLatin1String(conflict))) {
                return bad(QStringLiteral("export.%1 is meaningless with audio disabled (audio_enabled=false / audio_codec=\"none\"); remove it.").arg(QLatin1String(conflict)));
            }
        }
        for (const char *key : {"acodec", "ab", "aq", "ar", "ac", "channels", "compression_level"}) {
            params.remove(QLatin1String(key));
        }
        params.insert(QStringLiteral("an"), QStringLiteral("1"));
        params.insert(QStringLiteral("audio_off"), QStringLiteral("1"));
    } else {
        params.remove(QStringLiteral("an"));
        params.remove(QStringLiteral("audio_off"));
        if (params.value(QStringLiteral("acodec")) == QLatin1String("none")) {
            params.remove(QStringLiteral("acodec"));
        }
    }
    if (!videoEnabled) {
        for (const char *conflict : {"platform", "width", "height", "fps", "crf", "video_bitrate", "encoder_preset", "gop", "pix_fmt", "alpha"}) {
            if (exp.contains(QLatin1String(conflict))) {
                return bad(QStringLiteral("export.%1 is meaningless with video disabled (video_enabled=false / audio_only=true); remove it.").arg(QLatin1String(conflict)));
            }
        }
        for (const char *key : {"vcodec", "crf", "vb", "width", "height", "r", "pix_fmt", "preset", "g"}) {
            params.remove(QLatin1String(key));
        }
        params.insert(QStringLiteral("vn"), QStringLiteral("1"));
        params.insert(QStringLiteral("video_off"), QStringLiteral("1"));
    } else {
        params.remove(QStringLiteral("vn"));
        params.remove(QStringLiteral("video_off"));
        if (params.value(QStringLiteral("vcodec")) == QLatin1String("none")) {
            params.remove(QStringLiteral("vcodec"));
        }
    }
    // a04: typed alpha (GUI "Video with Alpha" group parity).
    if (exp.contains(QStringLiteral("alpha"))) {
        if (!exp.value(QStringLiteral("alpha")).isBool()) {
            return bad(QStringLiteral("export.alpha must be true or false (true keeps transparency: WebM VP8/VP9, ProRes 4444, qtrle or ffv1)."));
        }
        const QString pixFmt = params.value(QStringLiteral("pix_fmt"));
        const bool alphaPix = pixFmt.startsWith(QLatin1String("yuva")) || pixFmt == QLatin1String("argb")
            || pixFmt == QLatin1String("bgra") || pixFmt == QLatin1String("rgba");
        if (!exp.value(QStringLiteral("alpha")).toBool()) {
            if (alphaPix && exp.contains(QStringLiteral("pix_fmt"))) {
                return bad(QStringLiteral("export.alpha=false conflicts with alpha pix_fmt '%1'; drop one.").arg(pixFmt));
            }
        } else {
            if (exp.contains(QStringLiteral("pix_fmt")) && !alphaPix) {
                return bad(QStringLiteral("export.alpha=true needs an alpha pix_fmt (yuva420p WebM, yuva444p10le ProRes 4444, argb/bgra), not '%1' - that silently drops transparency. Drop pix_fmt to let alpha pick it.").arg(pixFmt));
            }
            const QString vcodec = params.value(QStringLiteral("vcodec"));
            if (!exp.contains(QStringLiteral("pix_fmt"))) {
                if (vcodec == QLatin1String("prores_ks")) {
                    params.insert(QStringLiteral("pix_fmt"), QStringLiteral("yuva444p10le"));
                    params.insert(QStringLiteral("vprofile"), QStringLiteral("4"));
                } else if (vcodec == QLatin1String("libvpx-vp9") || vcodec == QLatin1String("libvpx")) {
                    params.insert(QStringLiteral("pix_fmt"), QStringLiteral("yuva420p"));
                    if (vcodec == QLatin1String("libvpx")) params.insert(QStringLiteral("auto-alt-ref"), QStringLiteral("0"));
                } else if (vcodec == QLatin1String("qtrle")) {
                    params.insert(QStringLiteral("pix_fmt"), QStringLiteral("argb"));
                } else if (vcodec == QLatin1String("ffv1")) {
                    params.insert(QStringLiteral("pix_fmt"), QStringLiteral("bgra"));
                } else {
                    return bad(QStringLiteral("export.alpha=true cannot keep transparency with video_codec '%1'. Use libvpx-vp9/libvpx (WebM), prores_ks (ProRes 4444 .mov), qtrle or ffv1, or drop alpha.")
                                   .arg(vcodec.isEmpty() ? QStringLiteral("(preset default)") : vcodec));
                }
            }
            params.insert(QStringLiteral("mlt_image_format"), QStringLiteral("rgba"));
        }
    }
    if (exp.contains(QStringLiteral("two_pass"))) {
        if (!exp.value(QStringLiteral("two_pass")).isBool()) {
            return bad(QStringLiteral("export.two_pass must be true or false (two-pass encoding for exact "
                                      "bitrate/file-size control; needs video_bitrate, no crf)."));
        }
        if (!twoPass) {
            return bad(QStringLiteral("export.two_pass is a render-time choice and cannot be stored in a preset; pass it in render start instead."));
        }
        *twoPass = exp.value(QStringLiteral("two_pass")).toBool();
    }
    // Phase 13 a08: metadata. GUI parity: export_meta checkbox inserts
    // doc->metadata() (meta.attr.*.markup) into the consumer params;
    // explicit export.metadata fields override per key.
    if (exp.contains(QStringLiteral("include_project_metadata")) || exp.contains(QStringLiteral("metadata"))
        || exp.contains(QStringLiteral("strip_metadata")) || exp.contains(QStringLiteral("include_timecode"))) {
        auto metaBool = [&](const char *name, bool &value) -> ToolResult {
            value = false;
            if (!exp.contains(QLatin1String(name))) return ToolResult::ok({});
            if (!exp.value(QLatin1String(name)).isBool()) {
                return bad(QStringLiteral("export.%1 must be true or false.").arg(QLatin1String(name)));
            }
            value = exp.value(QLatin1String(name)).toBool();
            return ToolResult::ok({});
        };
        bool includeProject = false, strip = false, includeTimecode = false;
        if ((r = metaBool("include_project_metadata", includeProject)).isError) return r;
        if ((r = metaBool("strip_metadata", strip)).isError) return r;
        if ((r = metaBool("include_timecode", includeTimecode)).isError) return r;
        if (strip && (includeProject || exp.contains(QStringLiteral("metadata")))) {
            return bad(QStringLiteral("export.strip_metadata=true conflicts with include_project_metadata/metadata; stripping means no meta.attr.* tags at all."));
        }
        if (strip) {
            const QStringList keys = params.keys();
            for (const QString &key : keys) {
                if (isMetadataKey(key)) params.remove(key);
            }
        }
        if (includeProject && pCore && pCore->currentDoc()) {
            const QMap<QString, QString> docMeta = pCore->currentDoc()->metadata();
            for (auto it = docMeta.constBegin(); it != docMeta.constEnd(); ++it) {
                if (isMetadataKey(it.key()) && !it.value().trimmed().isEmpty()) {
                    params.insert(it.key(), it.value());
                }
            }
        }
        if (exp.contains(QStringLiteral("metadata"))) {
            if (!exp.value(QStringLiteral("metadata")).isObject()) {
                return bad(QStringLiteral("export.metadata must be an object like {\"title\":\"...\",\"author\":\"...\"}; valid fields: title, author, artist, copyright, year, date, comment, description, genre, album, language, custom{}."));
            }
            const QJsonObject meta = exp.value(QStringLiteral("metadata")).toObject();
            static const QStringList fields = {QStringLiteral("title"), QStringLiteral("author"), QStringLiteral("artist"),
                                               QStringLiteral("copyright"), QStringLiteral("year"), QStringLiteral("date"),
                                               QStringLiteral("comment"), QStringLiteral("description"), QStringLiteral("genre"),
                                               QStringLiteral("album"), QStringLiteral("language"), QStringLiteral("custom")};
            for (auto it = meta.constBegin(); it != meta.constEnd(); ++it) {
                if (!fields.contains(it.key())) {
                    return bad(QStringLiteral("Unknown export.metadata field '%1'. Valid: %2. Arbitrary tags go in metadata.custom{}.")
                                   .arg(it.key(), fields.join(QStringLiteral(", "))));
                }
                if (it.key() == QLatin1String("custom")) continue;
                QString value;
                if (it.value().isString()) {
                    value = it.value().toString().trimmed();
                } else if (it.value().isDouble() && (it.key() == QLatin1String("year"))) {
                    const int year = it.value().toInt();
                    if (year < 1000 || year > 9999) {
                        return bad(QStringLiteral("export.metadata.year must be a 4-digit year; got %1.").arg(year));
                    }
                    value = QString::number(year);
                } else {
                    return bad(QStringLiteral("export.metadata.%1 must be a string%2.").arg(it.key(), it.key() == QLatin1String("year") ? QStringLiteral(" or 4-digit number") : QString()));
                }
                if (value.isEmpty()) {
                    return bad(QStringLiteral("export.metadata.%1 is empty; omit the field instead of blanking it (strip_metadata=true removes all tags).").arg(it.key()));
                }
                if (it.key() == QLatin1String("year")
                    && !QRegularExpression(QStringLiteral("^\\d{4}$")).match(value).hasMatch()) {
                    return bad(QStringLiteral("export.metadata.year '%1' is not a 4-digit year (use date for full dates).").arg(value));
                }
                params.insert(QStringLiteral("meta.attr.%1.markup").arg(it.key()), value);
            }
            if (meta.contains(QStringLiteral("custom"))) {
                if (!meta.value(QStringLiteral("custom")).isObject()) {
                    return bad(QStringLiteral("export.metadata.custom must be an object of tag name -> string value."));
                }
                const QJsonObject custom = meta.value(QStringLiteral("custom")).toObject();
                static const QRegularExpression tagName(QStringLiteral("^[A-Za-z][A-Za-z0-9_.-]{0,63}$"));
                for (auto it = custom.constBegin(); it != custom.constEnd(); ++it) {
                    if (!tagName.match(it.key()).hasMatch() || it.key().contains(QLatin1String(".."))) {
                        return bad(QStringLiteral("export.metadata.custom key '%1' is not a plain tag name ([A-Za-z][A-Za-z0-9_.-]*, max 64).").arg(it.key()));
                    }
                    if (!it.value().isString() || it.value().toString().trimmed().isEmpty()) {
                        return bad(QStringLiteral("export.metadata.custom.%1 must be a non-empty string.").arg(it.key()));
                    }
                    params.insert(QStringLiteral("meta.attr.%1.markup").arg(it.key()), it.value().toString().trimmed());
                }
            }
        }
        if (includeTimecode && pCore) {
            const int offset = pCore->currentTimelineOffset();
            if (offset > 0) {
                params.insert(QStringLiteral("meta.attr.TIMECODE.markup"),
                              pCore->timecode().getDisplayTimecodeFromFrames(offset, false));
            }
        }
    }
    // Phase 13 a09: hardware encoding. GUI parity: hw presets in
    // profiles.xml (NVENC/VAAPI/AMF/QSV/VideoToolBox) + wizard detection
    // (KdenliveSettings::supportedHWCodecs). crf is a software-encoder
    // concept; translate it to each hw encoder's quality knob exactly as
    // the GUI presets do (nvenc rc=constqp vqp/vq, vaapi/amf vq +
    // video_global_quality, qsv qscale), never pass crf through.
    if (exp.contains(QStringLiteral("hwaccel"))) {
        const QString requested = exp.value(QStringLiteral("hwaccel")).toString().trimmed().toLower();
        static const QStringList backends = {QStringLiteral("none"), QStringLiteral("auto"), QStringLiteral("nvenc"),
                                             QStringLiteral("vaapi"), QStringLiteral("qsv"), QStringLiteral("amf"),
                                             QStringLiteral("videotoolbox")};
        if (!backends.contains(requested)) {
            return bad(QStringLiteral("Unknown export.hwaccel '%1'. Valid: none, auto, nvenc (NVIDIA), vaapi (Linux Intel/AMD), qsv (Intel QuickSync), amf (AMD), videotoolbox (macOS).").arg(requested));
        }
        if (requested != QLatin1String("none")) {
            // Codec family from the effective vcodec (preset/format/export).
            const QString current = params.value(QStringLiteral("vcodec"));
            QString family;
            if (current.contains(QLatin1String("265")) || current.contains(QLatin1String("hevc"))) {
                family = QStringLiteral("hevc");
            } else if (current.contains(QLatin1String("av1")) || current.contains(QLatin1String("aom"))) {
                family = QStringLiteral("av1");
            } else if (current.contains(QLatin1String("vpx")) || current.contains(QLatin1String("vp9"))) {
                family = QStringLiteral("vp9");
            } else if (current.contains(QLatin1String("264")) || current.isEmpty()) {
                family = QStringLiteral("h264");
            } else {
                return bad(QStringLiteral("export.hwaccel=%1 cannot accelerate video_codec '%2' (no hw encoder for that family). Use libx264/libx265/libaom-av1/libvpx-vp9 as the base codec, or drop hwaccel.")
                               .arg(requested, current));
            }
            const QMap<QString, QStringList> supportedFamilies = {
                {QStringLiteral("nvenc"), {QStringLiteral("h264"), QStringLiteral("hevc"), QStringLiteral("av1")}},
                {QStringLiteral("vaapi"), {QStringLiteral("h264"), QStringLiteral("hevc"), QStringLiteral("vp9")}},
                {QStringLiteral("qsv"), {QStringLiteral("h264"), QStringLiteral("hevc"), QStringLiteral("vp9"), QStringLiteral("av1")}},
                {QStringLiteral("amf"), {QStringLiteral("h264"), QStringLiteral("hevc"), QStringLiteral("av1")}},
                {QStringLiteral("videotoolbox"), {QStringLiteral("h264"), QStringLiteral("hevc")}},
            };
            const QStringList detected = KdenliveSettings::supportedHWCodecs();
            QString backend = requested;
            if (backend == QLatin1String("auto")) {
                backend.clear();
                const QStringList backendOrder = {QStringLiteral("nvenc"), QStringLiteral("vaapi"), QStringLiteral("qsv"),
                                                  QStringLiteral("amf"), QStringLiteral("videotoolbox")};
                for (const QString &candidate : backendOrder) {
                    if (supportedFamilies.value(candidate).contains(family)
                        && detected.contains(family + QLatin1Char('_') + candidate)) {
                        backend = candidate;
                        break;
                    }
                }
                if (backend.isEmpty()) {
                    return bad(QStringLiteral("export.hwaccel=auto found no detected hw encoder for %1 (detected: %2). Run the GUI setup wizard detection, name a backend explicitly (nvenc/vaapi/qsv/amf/videotoolbox), or drop hwaccel for software encoding.")
                                   .arg(family, detected.isEmpty() ? QStringLiteral("none") : detected.join(QStringLiteral(", "))));
                }
            }
            if (!supportedFamilies.value(backend).contains(family)) {
                return bad(QStringLiteral("export.hwaccel=%1 has no %2 encoder (supported families: %3). Change video_codec family or backend.")
                               .arg(backend, family, supportedFamilies.value(backend).join(QStringLiteral(", "))));
            }
            if (exp.contains(QStringLiteral("video_codec"))) {
                const QString explicitCodec = exp.value(QStringLiteral("video_codec")).toString();
                if (!explicitCodec.endsWith(QLatin1Char('_') + backend)
                    && !explicitCodec.startsWith(QLatin1String("lib"))) {
                    return bad(QStringLiteral("export.video_codec '%1' conflicts with hwaccel=%2; pass the software base (libx264/libx265/...) or the matching hw encoder (%3_%2), or drop one.")
                                   .arg(explicitCodec, backend, family));
                }
            }
            const QString encoder = family + QLatin1Char('_') + backend;
            params.insert(QStringLiteral("vcodec"), encoder);
            const bool hasCrf = params.contains(QStringLiteral("crf"));
            const QString crf = params.value(QStringLiteral("crf"));
            const bool hasBitrate = params.contains(QStringLiteral("vb"));
            if (backend == QLatin1String("nvenc")) {
                if (hasCrf && !hasBitrate) {
                    params.insert(QStringLiteral("rc"), QStringLiteral("constqp"));
                    params.insert(QStringLiteral("vqp"), crf);
                    params.insert(QStringLiteral("vq"), crf);
                } else if (!hasBitrate) {
                    return bad(QStringLiteral("hwaccel=nvenc needs rate control: pass export.crf (constqp quality, 18-23 typical) or export.video_bitrate (e.g. \"12M\")."));
                }
                params.remove(QStringLiteral("crf"));
            } else if (backend == QLatin1String("vaapi") || backend == QLatin1String("amf")) {
                if (hasCrf && !hasBitrate) {
                    params.insert(QStringLiteral("vq"), crf);
                    params.insert(QStringLiteral("video_global_quality"), crf);
                } else if (!hasBitrate) {
                    return bad(QStringLiteral("hwaccel=%1 needs rate control: pass export.crf (quality 18-23 typical) or export.video_bitrate (e.g. \"12M\").").arg(backend));
                }
                params.remove(QStringLiteral("crf"));
                if (!params.contains(QStringLiteral("pix_fmt"))) {
                    params.insert(QStringLiteral("pix_fmt"), QStringLiteral("nv12"));
                }
            } else if (backend == QLatin1String("qsv")) {
                if (hasCrf && !hasBitrate) {
                    params.insert(QStringLiteral("qscale"), crf);
                } else if (!hasBitrate) {
                    return bad(QStringLiteral("hwaccel=qsv needs rate control: pass export.crf (quality) or export.video_bitrate (e.g. \"12M\")."));
                }
                params.remove(QStringLiteral("crf"));
                if (family == QLatin1String("hevc")) {
                    // GUI QSV H265 preset: hevc_hw plugin + hvc1 tag.
                    params.insert(QStringLiteral("load_plugin"), QStringLiteral("hevc_hw"));
                    if (!params.contains(QStringLiteral("vtag"))) {
                        params.insert(QStringLiteral("vtag"), QStringLiteral("hvc1"));
                    }
                }
            } else if (backend == QLatin1String("videotoolbox")) {
                if (!hasBitrate) {
                    return bad(QStringLiteral("hwaccel=videotoolbox is bitrate-driven in the GUI presets: pass export.video_bitrate (e.g. \"12M\"); crf does not translate."));
                }
                params.remove(QStringLiteral("crf"));
                if (!params.contains(QStringLiteral("pix_fmt"))) {
                    params.insert(QStringLiteral("pix_fmt"), QStringLiteral("yuv420p"));
                }
            }
            label += QStringLiteral("+hw:") + encoder;
        }
    }
    if (exp.contains(QStringLiteral("gpu_effects"))) {
        if (!exp.value(QStringLiteral("gpu_effects")).isBool()) {
            return bad(QStringLiteral("export.gpu_effects must be true or false (Movit GPU effects, glsl.=1 as in the GUI when gpu_accel is on)."));
        }
        if (exp.value(QStringLiteral("gpu_effects")).toBool()) {
            params.insert(QStringLiteral("glsl."), QStringLiteral("1"));
        } else {
            params.remove(QStringLiteral("glsl."));
        }
    }
    if (exp.contains(QStringLiteral("subtitles"))) {
        if (!subtitlesMode || !subtitlesExplicit) {
            // preset_save path: subtitle mode is render-time, not a preset param.
            return bad(QStringLiteral("export.subtitles is a render-time choice and cannot be stored in a preset; pass it in render start export{} instead."));
        }
        *subtitlesExplicit = true;
        *subtitlesMode = exp.value(QStringLiteral("subtitles")).toString().trimmed().toLower();
        if (*subtitlesMode != QLatin1String("burn") && *subtitlesMode != QLatin1String("embed")
            && *subtitlesMode != QLatin1String("none")) {
            return bad(QStringLiteral("export.subtitles '%1' is not supported. Valid: burn (default, subtitles are "
                                      "rendered into the picture, like the GUI without the embed checkbox), embed "
                                      "(soft subtitle track, matroska/mkv only, like the GUI embed checkbox), none "
                                      "(render without subtitles).")
                           .arg(*subtitlesMode));
        }
    }
    // Unknown keys teach instead of silently ignoring.
    static const QStringList known = {QStringLiteral("platform"), QStringLiteral("width"), QStringLiteral("height"), QStringLiteral("fps"),
                                      QStringLiteral("crf"), QStringLiteral("sample_rate"), QStringLiteral("channels"), QStringLiteral("gop"),
                                      QStringLiteral("video_codec"), QStringLiteral("audio_codec"), QStringLiteral("encoder_preset"),
                                      QStringLiteral("video_bitrate"), QStringLiteral("audio_bitrate"), QStringLiteral("pix_fmt"), QStringLiteral("two_pass"),
                                      QStringLiteral("audio_enabled"), QStringLiteral("video_enabled"), QStringLiteral("audio_only"),
                                      QStringLiteral("audio_quality"), QStringLiteral("channel_layout"), QStringLiteral("metadata"),
                                      QStringLiteral("include_project_metadata"), QStringLiteral("strip_metadata"),
                                      QStringLiteral("include_timecode"),
                                      QStringLiteral("hwaccel"), QStringLiteral("hw_decode"), QStringLiteral("gpu_effects"),
                                      QStringLiteral("subtitles"),
                                      QStringLiteral("proxy_render"), QStringLiteral("alpha")};
    for (auto it = exp.constBegin(); it != exp.constEnd(); ++it) {
        if (!known.contains(it.key())) {
            return bad(QStringLiteral("Unknown export option '%1'. Valid: %2. Raw encoder tokens go in \"params\" (whitelisted).")
                           .arg(it.key(), known.join(QStringLiteral(", "))));
        }
    }
    return ToolResult::ok({});
}


// Containers that cannot carry video (validateParams muxer allowlist).
// Only mp3/wav were treated as audio-only, so f=flac/ogg/opus/m4a/aac/
// ac3 with audio disabled, or with subtitles=burn, passed validation
// and failed (or silently dropped the subtitles) inside the render.
bool isAudioOnlyFormat(const QString &format)
{
    static const QSet<QString> formats = {QStringLiteral("mp3"), QStringLiteral("wav"), QStringLiteral("flac"),
                                          QStringLiteral("ogg"), QStringLiteral("opus"), QStringLiteral("m4a"),
                                          QStringLiteral("aac"), QStringLiteral("ac3"), QStringLiteral("eac3"),
                                          QStringLiteral("mp2"), QStringLiteral("s16le"), QStringLiteral("f32le")};
    return formats.contains(format.toLower());
}

// ------------------------------------------- codec validation (Phase 13 a05)
// GUI parity: RenderPresetModel::checkPreset() refuses presets whose
// f/vcodec/acodec are not installed, and the dialog constrains codec
// choices per container. export{}/params{} bypassed all of that: a typo
// codec or aac-in-webm only failed inside kdenlive_render. Rules below
// error (teaching the correction) for combinations the caller explicitly
// asked for, and warn for the same thing inherited from a preset/format
// default, so existing presets keep rendering. Warnings ride dry_run,
// start and status/list (job.warnings).

ToolResult validateCodecCompat(RenderPresetParams &params, const QString &outputPath,
                               const QSet<QString> &explicitKeys, QJsonArray &warnings)
{
    auto bad = [](const QString &msg) { return codedError(QStringLiteral("invalid_argument"), msg); };
    auto complain = [&](bool explicitCombo, const QString &msg) -> ToolResult {
        if (explicitCombo) {
            return bad(msg);
        }
        warnings.append(msg);
        return ToolResult::ok({});
    };
    // audio_codec=none (a01) is not an MLT codec: GUI uses an=1.
    if (params.value(QStringLiteral("acodec")) == QLatin1String("none")) {
        params.remove(QStringLiteral("acodec"));
        params.remove(QStringLiteral("ab"));
        params.remove(QStringLiteral("ar"));
        params.remove(QStringLiteral("ac"));
        params.insert(QStringLiteral("an"), QStringLiteral("1"));
    }
    if (params.value(QStringLiteral("vcodec")) == QLatin1String("none")) {
        params.remove(QStringLiteral("vcodec"));
        params.remove(QStringLiteral("crf"));
        params.remove(QStringLiteral("vb"));
        params.insert(QStringLiteral("vn"), QStringLiteral("1"));
    }
    const QString format = params.value(QStringLiteral("f")).toLower();
    const QString vcodecRaw = params.value(QStringLiteral("vcodec")).toLower();
    // Phase 13 a09: hw encoders validate as their software family in the
    // container matrix (h264_nvenc ~ libx264, hevc_vaapi ~ libx265, ...).
    QString vcodec = vcodecRaw;
    for (const QString &suffix : {QStringLiteral("_nvenc"), QStringLiteral("_vaapi"), QStringLiteral("_qsv"),
                                  QStringLiteral("_amf"), QStringLiteral("_videotoolbox")}) {
        if (vcodecRaw.endsWith(suffix)) {
            const QString family = vcodecRaw.left(vcodecRaw.size() - suffix.size());
            vcodec = family == QLatin1String("h264") ? QStringLiteral("libx264")
                     : family == QLatin1String("hevc") ? QStringLiteral("libx265")
                     : family == QLatin1String("av1") ? QStringLiteral("libaom-av1")
                     : family == QLatin1String("vp9") ? QStringLiteral("libvpx-vp9")
                                                       : vcodecRaw;
            break;
        }
    }
    const QString acodec = params.value(QStringLiteral("acodec")).toLower();
    const bool audioOnly = isAudioOnlyFormat(format)
        || params.value(QStringLiteral("vn")) == QLatin1String("1");
    const bool noAudio = params.value(QStringLiteral("an")) == QLatin1String("1");

    // Installed codec/format check, same lists checkPreset() uses.
    // Aliases mirror checkPreset's vorbis/faac rewriting.
    auto installed = [](const QStringList &list, const QString &name) {
        if (list.isEmpty() || name.isEmpty() || name == QLatin1String("copy")) {
            return true; // cannot judge / always available
        }
        if (list.contains(name)) {
            return true;
        }
        if (name == QLatin1String("aac") && list.contains(QStringLiteral("libfaac"))) return true;
        if (name == QLatin1String("vorbis") && list.contains(QStringLiteral("libvorbis"))) return true;
        return false;
    };
    if (!installed(RenderPresetRepository::supportedFormats(), format)) {
        return bad(QStringLiteral("Container format f='%1' is not supported by this MLT/ffmpeg install. "
                                  "Use format=mp4|mkv|webm|mov|mp3|wav or a preset from render action "
                                  "\"presets\".")
                       .arg(format));
    }
    if (!installed(RenderPresetRepository::vcodecs(), vcodecRaw)) {
        return bad(QStringLiteral("Video codec '%1' is not installed (typo?). Supported here include "
                                  "libx264, libx265, libvpx-vp9, libaom-av1, mpeg4, prores_ks, copy — or pick "
                                  "a preset with render action \"presets\".")
                       .arg(vcodecRaw));
    }
    if (!installed(RenderPresetRepository::acodecs(), acodec)) {
        return bad(QStringLiteral("Audio codec '%1' is not installed (typo?). Supported here include aac, "
                                  "libopus, libmp3lame, pcm_s16le, flac, copy, none.")
                       .arg(acodec));
    }

    // Container/codec matrix (explicit combos error, inherited warn).
    struct Matrix { QStringList v; QStringList a; };
    const QMap<QString, Matrix> matrix = {
        {QStringLiteral("mp4"), {{QStringLiteral("libx264"), QStringLiteral("libx265"), QStringLiteral("mpeg4"),
                                  QStringLiteral("libaom-av1"), QStringLiteral("copy")},
                                 {QStringLiteral("aac"), QStringLiteral("libmp3lame"), QStringLiteral("libopus"),
                                  QStringLiteral("flac"), QStringLiteral("copy")}}},
        {QStringLiteral("mov"), {{QStringLiteral("libx264"), QStringLiteral("libx265"), QStringLiteral("mpeg4"),
                                  QStringLiteral("prores_ks"), QStringLiteral("qtrle"), QStringLiteral("ffv1"),
                                  QStringLiteral("copy")},
                                 {QStringLiteral("aac"), QStringLiteral("pcm_s16le"), QStringLiteral("pcm_s24le"),
                                  QStringLiteral("alac"), QStringLiteral("libmp3lame"), QStringLiteral("copy")}}},
        {QStringLiteral("webm"), {{QStringLiteral("libvpx"), QStringLiteral("libvpx-vp9"), QStringLiteral("libaom-av1"),
                                   QStringLiteral("libsvtav1"), QStringLiteral("copy")},
                                  {QStringLiteral("libopus"), QStringLiteral("libvorbis"), QStringLiteral("vorbis"),
                                   QStringLiteral("copy")}}},
        {QStringLiteral("mp3"), {{}, {QStringLiteral("libmp3lame"), QStringLiteral("copy")}}},
        {QStringLiteral("wav"), {{}, {QStringLiteral("pcm_s16le"), QStringLiteral("flac"), QStringLiteral("copy")}}},
        // matroska/mkv accepts everything above: no entry = no restriction.
    };
    if (matrix.contains(format)) {
        const Matrix m = matrix.value(format);
        if (!vcodec.isEmpty() && !m.v.isEmpty() && !m.v.contains(vcodec)) {
            if (ToolResult r = complain(explicitKeys.contains(QStringLiteral("vcodec")),
                                        QStringLiteral("Video codec '%1' does not belong in a %2 container (valid: "
                                                       "%3). Change export.video_codec or the format/output "
                                                       "extension (mkv accepts almost anything).")
                                            .arg(vcodec, format, m.v.join(QStringLiteral(", "))));
                r.isError) return r;
        }
        if (!acodec.isEmpty() && !m.a.contains(acodec)) {
            if (ToolResult r = complain(explicitKeys.contains(QStringLiteral("acodec")),
                                        QStringLiteral("Audio codec '%1' does not belong in a %2 container (valid: "
                                                       "%3). Change export.audio_codec or the format/output "
                                                       "extension.")
                                            .arg(acodec, format, m.a.join(QStringLiteral(", "))));
                r.isError) return r;
        }
        if (audioOnly && explicitKeys.contains(QStringLiteral("vcodec")) && !vcodec.isEmpty()) {
            return bad(QStringLiteral("Format '%1' is audio-only, so video_codec '%2' makes no sense. Drop "
                                      "video_codec, or use format=mp4/mkv/webm/mov for video.")
                           .arg(format, vcodec));
        }
    }

    // Output extension vs container: GUI renames the file to the preset
    // extension; MCP must not silently write webm bytes into .mp4.
    // Every muxer on the validateParams allowlist needs an entry:
    // formats missing here (avi, gif, flac, image2, ...) used to
    // accept ANY extension, and an empty extension was always
    // accepted, so output_path=~/.bashrc / authorized_keys passed
    // with f=avi or no suffix at all.
    const QMap<QString, QStringList> extensions = {
        {QStringLiteral("mp4"), {QStringLiteral("mp4"), QStringLiteral("m4v")}},
        {QStringLiteral("matroska"), {QStringLiteral("mkv"), QStringLiteral("mka")}},
        {QStringLiteral("webm"), {QStringLiteral("webm")}},
        {QStringLiteral("mov"), {QStringLiteral("mov")}},
        {QStringLiteral("mp3"), {QStringLiteral("mp3")}},
        {QStringLiteral("wav"), {QStringLiteral("wav")}},
        {QStringLiteral("avi"), {QStringLiteral("avi")}},
        {QStringLiteral("mpeg"), {QStringLiteral("mpg"), QStringLiteral("mpeg"), QStringLiteral("m2v")}},
        {QStringLiteral("asf"), {QStringLiteral("asf"), QStringLiteral("wmv"), QStringLiteral("wma")}},
        {QStringLiteral("dvd"), {QStringLiteral("mpg"), QStringLiteral("mpeg"), QStringLiteral("vob")}},
        {QStringLiteral("image2"), {QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("bmp"), QStringLiteral("tiff")}},
        {QStringLiteral("gif"), {QStringLiteral("gif")}},
        {QStringLiteral("flac"), {QStringLiteral("flac")}},
        {QStringLiteral("ogg"), {QStringLiteral("ogg"), QStringLiteral("oga"), QStringLiteral("ogv")}},
        {QStringLiteral("opus"), {QStringLiteral("opus")}},
        {QStringLiteral("m4a"), {QStringLiteral("m4a")}},
        {QStringLiteral("aac"), {QStringLiteral("aac")}},
        {QStringLiteral("mp2"), {QStringLiteral("mp2")}},
        {QStringLiteral("ac3"), {QStringLiteral("ac3")}},
        {QStringLiteral("eac3"), {QStringLiteral("eac3")}},
        {QStringLiteral("mxf"), {QStringLiteral("mxf")}},
        {QStringLiteral("nut"), {QStringLiteral("nut")}},
        {QStringLiteral("s16le"), {QStringLiteral("pcm"), QStringLiteral("raw")}},
        {QStringLiteral("f32le"), {QStringLiteral("pcm"), QStringLiteral("raw")}},
    };
    const QString ext = QFileInfo(outputPath).suffix().toLower();
    // Shipped "FFmpeg FFV1" preset is f=mov with extension mkv;
    // honour the preset instead of refusing its own extension.
    if (format == QLatin1String("mov") && ext == QLatin1String("mkv") && vcodec == QLatin1String("ffv1")) {
        warnings.append(QStringLiteral("FFV1 preset writes a mov container into a .mkv name (upstream preset mismatch); ffprobe will report mov."));
    } else if (!extensions.contains(format) || ext.isEmpty() || !extensions.value(format).contains(ext)) {
        return bad(QStringLiteral("Output extension '.%1' does not match container f='%2' (expected .%3). "
                                  "Rename output_path to .%3, or change format/preset to match '.%1'.")
                       .arg(ext, format, extensions.value(format, {QStringLiteral("mp4")}).first()));
    }

    // Bitrate / numeric token shapes.
    static const QRegularExpression bitrate(QStringLiteral("^[0-9]+(\\.[0-9]+)?[kKmMgG]?$"));
    for (const QString &key : {QStringLiteral("vb"), QStringLiteral("ab")}) {
        const QString value = params.value(key);
        // QString::toDouble() on "12M" is 0 (whole-string parse), so the
        // old zero check rejected every M/G-suffixed bitrate while
        // exempting k. Parse the numeric prefix instead.
        QString numeric = value;
        if (!numeric.isEmpty() && numeric.back().isLetter()) {
            numeric.chop(1);
        }
        bool numericOk = false;
        const double amount = numeric.toDouble(&numericOk);
        if (!value.isEmpty() && (!bitrate.match(value).hasMatch() || !numericOk || amount <= 0)) {
            // vb=0 is the VP9 constrained-quality idiom: allow exactly "0".
            if (!(key == QLatin1String("vb") && value == QLatin1String("0"))) {
                return bad(QStringLiteral("Bitrate %1='%2' is not valid. Use a number with optional suffix, "
                                          "e.g. vb=12M, vb=8000k, ab=192k.")
                               .arg(key, value));
            }
        }
    }
    auto intRange = [&](const QString &key, int lo, int hi, const QString &hint) -> ToolResult {
        if (!params.contains(key)) return ToolResult::ok({});
        bool ok = false;
        const int value = params.value(key).toInt(&ok);
        if (!ok || value < lo || value > hi) {
            return bad(QStringLiteral("%1='%2' must be an integer %3..%4 (%5).")
                           .arg(key, params.value(key)).arg(lo).arg(hi).arg(hint));
        }
        return ToolResult::ok({});
    };
    if (ToolResult r = intRange(QStringLiteral("crf"), 0, 51, QStringLiteral("quality, 18-23 typical")); r.isError) return r;
    if (ToolResult r = intRange(QStringLiteral("ar"), 8000, 192000, QStringLiteral("sample rate Hz")); r.isError) return r;
    if (ToolResult r = intRange(QStringLiteral("ac"), 1, 8, QStringLiteral("audio channels")); r.isError) return r;
    if (ToolResult r = intRange(QStringLiteral("g"), 1, 1000, QStringLiteral("keyframe interval")); r.isError) return r;
    if (params.contains(QStringLiteral("ac")) && params.contains(QStringLiteral("channels"))
        && params.value(QStringLiteral("ac")) != params.value(QStringLiteral("channels"))) {
        // MLT profile channels vs ffmpeg ac disagreeing: which count the
        // file gets depends on the consumer, not on the caller.
        if (ToolResult r = complain(explicitKeys.contains(QStringLiteral("ac"))
                                        || explicitKeys.contains(QStringLiteral("channels")),
                                    QStringLiteral("Audio channel count is ambiguous: channels=%1 (MLT profile) but "
                                                   "ac=%2 (encoder). Make them agree, or pass only export.channels / "
                                                   "export.channel_layout.")
                                        .arg(params.value(QStringLiteral("channels")), params.value(QStringLiteral("ac"))));
            r.isError) return r;
    }
    if (params.contains(QStringLiteral("r"))) {
        const QString fps = params.value(QStringLiteral("r"));
        double value = fps.toDouble();
        if (fps.contains(QLatin1Char('/'))) {
            const QStringList parts = fps.split(QLatin1Char('/'));
            value = parts.size() == 2 && parts[1].toDouble() != 0 ? parts[0].toDouble() / parts[1].toDouble() : 0;
        }
        if (value < 1 || value > 240) {
            return bad(QStringLiteral("fps r='%1' must be 1..240 (e.g. 25, 29.97, 30000/1001).").arg(fps));
        }
    }

    if (noAudio && explicitKeys.contains(QStringLiteral("acodec")) && !acodec.isEmpty()) {
        return bad(QStringLiteral("Audio is disabled (an=1) but audio_codec '%1' was also requested; the codec "
                                  "would be silently ignored. Drop one (export.audio_enabled / "
                                  "export.audio_codec).")
                       .arg(acodec));
    }
    if (params.value(QStringLiteral("vn")) == QLatin1String("1") && explicitKeys.contains(QStringLiteral("vcodec"))
        && !vcodecRaw.isEmpty()) {
        return bad(QStringLiteral("Video is disabled (vn=1) but video_codec '%1' was also requested; the codec "
                                  "would be silently ignored. Drop one (export.video_enabled / "
                                  "export.video_codec).")
                       .arg(vcodecRaw));
    }

    // Rate-control coherence.
    const bool crfCodec = vcodec == QLatin1String("libx264") || vcodec == QLatin1String("libx265")
        || vcodec == QLatin1String("libvpx-vp9") || vcodec == QLatin1String("libaom-av1");
    if (params.contains(QStringLiteral("crf")) && !vcodec.isEmpty() && !crfCodec) {
        if (ToolResult r = complain(explicitKeys.contains(QStringLiteral("crf"))
                                        || explicitKeys.contains(QStringLiteral("vcodec")),
                                    QStringLiteral("crf only applies to libx264/libx265/libvpx-vp9/libaom-av1, not "
                                                   "'%1' (it would be ignored). Drop crf or set video_bitrate.")
                                        .arg(vcodec));
            r.isError) return r;
    }
    if (params.contains(QStringLiteral("crf")) && params.contains(QStringLiteral("vb"))
        && params.value(QStringLiteral("vb")) != QLatin1String("0")
        && explicitKeys.contains(QStringLiteral("crf")) && explicitKeys.contains(QStringLiteral("vb"))) {
        warnings.append(QStringLiteral("Both crf and video_bitrate set: encoders treat this as constrained "
                                       "quality (bitrate caps quality). For pure quality drop video_bitrate; "
                                       "for exact file size drop crf (see two_pass)."));
    }
    if (vcodec == QLatin1String("copy")) {
        for (const QString &key : {QStringLiteral("crf"), QStringLiteral("vb"), QStringLiteral("width"),
                                   QStringLiteral("height"), QStringLiteral("r"), QStringLiteral("pix_fmt")}) {
            if (explicitKeys.contains(key)) {
                return bad(QStringLiteral("video_codec=copy passes the stream through untouched, so '%1' cannot "
                                          "apply. Drop it, or pick a real encoder (libx264) to re-encode.")
                               .arg(key));
            }
        }
    }
    if (acodec == QLatin1String("copy")) {
        for (const QString &key : {QStringLiteral("ab"), QStringLiteral("ar"), QStringLiteral("ac")}) {
            if (explicitKeys.contains(key)) {
                return bad(QStringLiteral("audio_codec=copy passes audio through untouched, so '%1' cannot "
                                          "apply. Drop it, or pick a real encoder (aac/libopus).")
                               .arg(key));
            }
        }
    }
    if (noAudio && (explicitKeys.contains(QStringLiteral("ab")) || explicitKeys.contains(QStringLiteral("ar")))) {
        warnings.append(QStringLiteral("audio_codec=none: audio bitrate/sample-rate settings are ignored."));
    }

    // Audio encoder capabilities (ffmpeg oracle, a11): combos the
    // export{} ranges accept but the encoder refuses or silently
    // clamps - mp3 with 5.1 channels, opus at 44100 Hz, aac at
    // 192000 Hz, ac3 at 8000/96000 Hz or 7.1, vorbis at 96000 Hz/7.1,
    // opus with aq=, mp3 ab=1M clamped to 320k, ac3 ab=8k clamped to
    // 32k, aac ab=1 spinning the encoder. Explicit combos teach;
    // inherited preset combos warn, same contract as the matrix above.
    if (!noAudio && !acodec.isEmpty() && acodec != QLatin1String("copy")) {
        const bool shapeExplicit = explicitKeys.contains(QStringLiteral("acodec"))
            || explicitKeys.contains(QStringLiteral("ar")) || explicitKeys.contains(QStringLiteral("ac"))
            || explicitKeys.contains(QStringLiteral("channels")) || explicitKeys.contains(QStringLiteral("ab"))
            || explicitKeys.contains(QStringLiteral("aq"));
        const int effChannels = params.contains(QStringLiteral("ac"))
            ? params.value(QStringLiteral("ac")).toInt()
            : params.value(QStringLiteral("channels")).toInt();
        const int effRate = params.value(QStringLiteral("ar")).toInt();
        const qint64 effBitrate = params.contains(QStringLiteral("ab")) ? parseBitrate(params.value(QStringLiteral("ab"))) : 0;
        const bool lossless = acodec == QLatin1String("flac") || acodec == QLatin1String("alac")
            || acodec.startsWith(QLatin1String("pcm_"));
        struct AudioCaps {
            int maxChannels = 8;
            QList<int> rates; // empty = any standard rate
            int maxRate = 192000;
            qint64 minBitrate = 8000;
            qint64 maxBitrate = 20000000;
            bool qualityOk = false;
            int qualityLo = -1;
            int qualityHi = 10;
        };
        QMap<QString, AudioCaps> caps;
        caps[QStringLiteral("libmp3lame")] = {2, {}, 48000, 8000, 320000, true, 0, 9};
        caps[QStringLiteral("aac")] = {8, {}, 96000, 8000, 0, true, -1, 10}; // maxBitrate per channel below
        caps[QStringLiteral("libopus")] = {8, {8000, 12000, 16000, 24000, 48000}, 48000, 8000, 512000, false, -1, 10};
        caps[QStringLiteral("ac3")] = {6, {32000, 44100, 48000}, 48000, 32000, 640000, false, -1, 10};
        caps[QStringLiteral("libvorbis")] = {6, {}, 48000, 0, 0, true, -1, 10}; // bitrate per channel below
        caps[QStringLiteral("vorbis")] = caps[QStringLiteral("libvorbis")];
        if (caps.contains(acodec)) {
            const AudioCaps cap = caps.value(acodec);
            if (effChannels > cap.maxChannels) {
                if (ToolResult r = complain(shapeExplicit,
                                            QStringLiteral("Audio codec '%1' supports at most %2 channel(s), but %3 were "
                                                           "requested; the encoder refuses this layout. Use channels<=%2, "
                                                           "or a codec that carries %3 (aac/libopus/flac/alac).")
                                                .arg(acodec).arg(cap.maxChannels).arg(effChannels));
                    r.isError) return r;
            }
            if (effRate > 0 && (!cap.rates.isEmpty() ? !cap.rates.contains(effRate) : effRate > cap.maxRate)) {
                QStringList valid;
                for (const int rate : cap.rates) valid.append(QString::number(rate));
                if (ToolResult r = complain(shapeExplicit,
                                            QStringLiteral("Audio codec '%1' does not support sample_rate %2 Hz (%3); the "
                                                           "encoder refuses it. Pick a supported rate or another codec.")
                                                .arg(acodec).arg(effRate)
                                                .arg(cap.rates.isEmpty()
                                                         ? QStringLiteral("at most %1 Hz").arg(cap.maxRate)
                                                         : QStringLiteral("valid: %1").arg(valid.join(QStringLiteral(", ")))));
                    r.isError) return r;
            }
            if (effBitrate > 0) {
                qint64 minBitrate = cap.minBitrate;
                qint64 maxBitrate = cap.maxBitrate;
                if (acodec == QLatin1String("aac")) {
                    maxBitrate = 288000LL * qMax(1, effChannels);
                }
                if (acodec == QLatin1String("libvorbis") || acodec == QLatin1String("vorbis")) {
                    minBitrate = 24000LL * qMax(1, effChannels);
                    maxBitrate = 500000LL * qMax(1, effChannels);
                }
                if (effBitrate < minBitrate || effBitrate > maxBitrate) {
                    if (ToolResult r = complain(shapeExplicit,
                                                QStringLiteral("audio_bitrate %1 is outside what '%2' encodes (%3..%4 bit/s "
                                                               "for %5 channel(s)); the encoder clamps or refuses it. Set "
                                                               "export.audio_bitrate inside that range (e.g. 192k).")
                                                    .arg(params.value(QStringLiteral("ab")), acodec)
                                                    .arg(minBitrate).arg(maxBitrate).arg(qMax(1, effChannels)));
                        r.isError) return r;
                }
            }
            if (params.contains(QStringLiteral("aq"))) {
                const int aq = params.value(QStringLiteral("aq")).toInt();
                if (!cap.qualityOk) {
                    // libopus/ac3 refuse quality-based encoding outright.
                    if (ToolResult r = complain(shapeExplicit,
                                                QStringLiteral("export.audio_quality (aq=%1) does not work with '%2': the "
                                                               "encoder refuses quality-based encoding. Use "
                                                               "export.audio_bitrate instead.")
                                                    .arg(aq).arg(acodec));
                        r.isError) return r;
                    params.remove(QStringLiteral("aq")); // inherited: strip so the render can proceed
                } else if (aq < cap.qualityLo || aq > cap.qualityHi) {
                    if (ToolResult r = complain(shapeExplicit,
                                                QStringLiteral("export.audio_quality %1 is outside '%2' range %3..%4; the "
                                                               "encoder clamps it silently. Pick a value in range.")
                                                    .arg(aq).arg(acodec).arg(cap.qualityLo).arg(cap.qualityHi));
                        r.isError) return r;
                }
            }
        }
        if (params.contains(QStringLiteral("ab")) && params.contains(QStringLiteral("aq"))
            && explicitKeys.contains(QStringLiteral("ab")) && explicitKeys.contains(QStringLiteral("aq"))) {
            return bad(QStringLiteral("Pass either audio_quality (VBR, aq) or audio_bitrate (ab), not both; they "
                                      "fight over rate control. Drop one from export{}/params{}."));
        }
        if (lossless && (params.contains(QStringLiteral("ab")) || params.contains(QStringLiteral("aq")))) {
            // Lossless encoders ignore rate control; strip it so dry_run
            // params and the audio summary stop promising a bitrate the
            // file will not have. Warn when the caller asked for it.
            if (explicitKeys.contains(QStringLiteral("ab")) || explicitKeys.contains(QStringLiteral("aq"))
                || explicitKeys.contains(QStringLiteral("acodec"))) {
                warnings.append(QStringLiteral("'%1' is lossless, so audio bitrate/quality settings are ignored and "
                                               "were dropped; file size follows the audio content (flac "
                                               "compression_level is the size knob).")
                                    .arg(acodec));
            }
            params.remove(QStringLiteral("ab"));
            params.remove(QStringLiteral("aq"));
        }
    }
    if (!noAudio && acodec == QLatin1String("copy")
        && (params.contains(QStringLiteral("ab")) || params.contains(QStringLiteral("aq")))) {
        if (explicitKeys.contains(QStringLiteral("ab")) || explicitKeys.contains(QStringLiteral("aq"))) {
            warnings.append(QStringLiteral("audio_codec=copy passes audio through untouched, so the requested "
                                           "audio bitrate/quality was dropped; pick a real encoder (aac/libopus) "
                                           "to re-encode at a bitrate."));
        }
        params.remove(QStringLiteral("ab"));
        params.remove(QStringLiteral("aq"));
    }


    // Even dimensions for 4:2:0 chroma (x264/x265/vp9/aom default).
    const QString pixFmt = params.value(QStringLiteral("pix_fmt"), QStringLiteral("yuv420p"));
    if ((pixFmt == QLatin1String("yuv420p") || pixFmt == QLatin1String("yuva420p") || pixFmt == QLatin1String("nv12"))
        && (crfCodec || vcodec == QLatin1String("libvpx"))) {
        for (const QString &key : {QStringLiteral("width"), QStringLiteral("height")}) {
            bool ok = false;
            const int value = params.value(key).toInt(&ok);
            if (ok && value % 2 != 0) {
                if (ToolResult r = complain(explicitKeys.contains(key),
                                            QStringLiteral("%1=%2 is odd: %3 with %4 needs even dimensions. Use %5 "
                                                           "or %6.")
                                                .arg(key).arg(value).arg(vcodec, pixFmt).arg(value - 1).arg(value + 1));
                    r.isError) return r;
            }
        }
    }
    if (vcodec == QLatin1String("prores_ks") && explicitKeys.contains(QStringLiteral("pix_fmt"))
        && pixFmt != QLatin1String("yuv422p") && pixFmt != QLatin1String("yuv422p10le")
        && pixFmt != QLatin1String("yuv444p10le") && pixFmt != QLatin1String("yuva444p10le")) {
        return bad(QStringLiteral("prores_ks needs pix_fmt yuv422p (or yuv422p10le/yuv444p10le, yuva444p10le for 4444 alpha), not '%1'.")
                       .arg(pixFmt));
    }
    const bool alphaPix = pixFmt.startsWith(QLatin1String("yuva")) || pixFmt == QLatin1String("argb")
        || pixFmt == QLatin1String("bgra") || pixFmt == QLatin1String("rgba");
    if (alphaPix && explicitKeys.contains(QStringLiteral("pix_fmt"))
        && !(vcodec == QLatin1String("libvpx") || vcodec == QLatin1String("libvpx-vp9")
             || vcodec == QLatin1String("prores_ks") || vcodec == QLatin1String("qtrle")
             || vcodec == QLatin1String("ffv1") || vcodec == QLatin1String("png"))) {
        return bad(QStringLiteral("pix_fmt '%1' carries alpha but video_codec '%2' cannot; transparency would be silently dropped. Use libvpx-vp9 (WebM), prores_ks (4444 .mov), qtrle/ffv1, or a non-alpha pix_fmt.").arg(pixFmt, vcodec));
    }
    return ToolResult::ok({});
}


// ------------------------------------------------- Phase 13 a07: range + chapters
// GUI parity: render_zone / render_guide bounds (renderwidget) and the
// ExportGuidesDialog chapter formats (YouTube text, ffmpeg FFMETADATA1,
// JSON). Chapters are a sidecar written only after ffprobe validation
// passes; MLT/avformat has no chapter-list consumer param to embed with.

std::shared_ptr<MarkerListModel> activeGuideModel()
{
    if (!pCore || !pCore->currentDoc()) {
        return nullptr;
    }
    QUuid uuid = pCore->currentDoc()->activeUuid;
    if (uuid.isNull()) {
        const QList<QUuid> all = pCore->currentDoc()->getTimelinesUuids();
        if (!all.isEmpty()) {
            uuid = all.first();
        }
    }
    if (uuid.isNull()) {
        return nullptr;
    }
    auto timeline = pCore->currentDoc()->getTimeline(uuid, true);
    return timeline ? timeline->getGuideModel() : nullptr;
}

QString guideNamesHint(const QList<CommentedTime> &guides, double fps)
{
    QStringList names;
    for (const CommentedTime &guide : guides) {
        names.append(QStringLiteral("'%1' (guide:%2)").arg(guide.comment()).arg(guide.time().frames(fps)));
        if (names.size() >= 12) {
            names.append(QStringLiteral("..."));
            break;
        }
    }
    return names.isEmpty() ? QStringLiteral("(no guides yet; add with the guides tool)") : names.join(QStringLiteral(", "));
}

/** Resolve from_guide/to_guide/guide_range values: exact comment
 *  (case-insensitive fallback) or guide:<frame> as in the guides tool. */
ToolResult findGuide(const QString &needle, const QList<CommentedTime> &guides, double fps, CommentedTime &found)
{
    if (needle.startsWith(QLatin1String("guide:"))) {
        bool ok = false;
        const int frame = needle.mid(6).toInt(&ok);
        if (ok) {
            for (const CommentedTime &guide : guides) {
                if (guide.time().frames(fps) == frame) {
                    found = guide;
                    return ToolResult::ok({});
                }
            }
        }
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("No guide at '%1'. Available guides: %2.").arg(needle, guideNamesHint(guides, fps)));
    }
    QList<CommentedTime> matches;
    for (const CommentedTime &guide : guides) {
        if (guide.comment() == needle) {
            matches.append(guide);
        }
    }
    if (matches.isEmpty()) {
        for (const CommentedTime &guide : guides) {
            if (guide.comment().compare(needle, Qt::CaseInsensitive) == 0) {
                matches.append(guide);
            }
        }
    }
    if (matches.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("No guide named '%1'. Available guides: %2.").arg(needle, guideNamesHint(guides, fps)));
    }
    if (matches.size() > 1) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Guide name '%1' is ambiguous (%2 guides share it); use guide:<frame> instead. Available: %3.")
                              .arg(needle).arg(matches.size()).arg(guideNamesHint(matches, fps)));
    }
    found = matches.first();
    return ToolResult::ok({});
}

/** "SS", "MM:SS", "HH:MM:SS" or "HH:MM:SS:FF" at project fps. */
ToolResult parseTimecode(const QString &text, double fps, const QString &field, int &frame)
{
    const QStringList parts = text.trimmed().split(QLatin1Char(':'));
    auto teach = [&]() {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("%1 '%2' is not a timecode. Use SS, MM:SS, HH:MM:SS or HH:MM:SS:FF at the project fps (%3), e.g. \"01:30\" or \"00:01:30:12\"; or use %4_seconds / %4_frame.")
                              .arg(field, text).arg(fps, 0, 'g', 6).arg(field.startsWith(QLatin1String("from")) ? QStringLiteral("from") : QStringLiteral("to")));
    };
    if (parts.isEmpty() || parts.size() > 4) {
        return teach();
    }
    QList<int> values;
    for (const QString &part : parts) {
        bool ok = false;
        const int value = part.toInt(&ok);
        if (!ok || value < 0) {
            return teach();
        }
        values.append(value);
    }
    int hours = 0, minutes = 0, seconds = 0, frames = 0;
    if (values.size() == 1) {
        seconds = values.at(0);
    } else if (values.size() == 2) {
        minutes = values.at(0); seconds = values.at(1);
    } else if (values.size() == 3) {
        hours = values.at(0); minutes = values.at(1); seconds = values.at(2);
    } else {
        hours = values.at(0); minutes = values.at(1); seconds = values.at(2); frames = values.at(3);
    }
    if (seconds >= 60 || minutes >= 60 || frames >= qMax(1, int(std::round(fps))) || hours > 100000) {
        return teach();
    }
    const double totalFrames = std::round((double(hours) * 3600 + double(minutes) * 60 + seconds) * fps) + frames;
    if (!std::isfinite(totalFrames) || totalFrames < 0 || totalFrames > 2147483647.0) {
        return teach();
    }
    frame = int(totalFrames);
    return ToolResult::ok({});
}

QString chapterTimestamp(double seconds)
{
    const int total = qMax(0, int(std::floor(seconds)));
    const int h = total / 3600, m = (total % 3600) / 60, sec = total % 60;
    return h > 0 ? QStringLiteral("%1:%2:%3").arg(h).arg(m, 2, 10, QLatin1Char('0')).arg(sec, 2, 10, QLatin1Char('0'))
                 : QStringLiteral("%1:%2").arg(m).arg(sec, 2, 10, QLatin1Char('0'));
}

struct ChaptersPlan {
    QString format;
    QString path;
    QString content;
    int count = 0;
    QJsonArray warnings;
};

ToolResult buildChapters(const QJsonObject &args, const QFileInfo &outputInfo, int from, int to, double fps, ChaptersPlan &plan)
{
    plan.format = args.value(QStringLiteral("chapters_format")).toString().trimmed().toLower();
    if (plan.format.isEmpty() || plan.format == QLatin1String("none")) {
        if (args.contains(QStringLiteral("chapters_path")) || args.contains(QStringLiteral("chapters_category"))) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("chapters_path/chapters_category need chapters_format (youtube, ffmpeg or json); without it no chapters are written."));
        }
        plan.format.clear();
        return ToolResult::ok({});
    }
    if (plan.format != QLatin1String("youtube") && plan.format != QLatin1String("ffmpeg") && plan.format != QLatin1String("json")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown chapters_format '%1'. Valid: youtube (M:SS title lines), ffmpeg (FFMETADATA1 sidecar), json, none.").arg(plan.format));
    }
    const int category = args.contains(QStringLiteral("chapters_category")) ? args.value(QStringLiteral("chapters_category")).toInt(-2) : -1;
    if (category < -1) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("chapters_category must be -1 (all categories) or a guide type >= 0 as listed by the guides tool; got %1.").arg(category));
    }
    auto model = activeGuideModel();
    if (!model) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("chapters_format=%1 needs timeline guides, but the active sequence has no guide model. Add guides (guides tool) or drop chapters_format.").arg(plan.format));
    }
    struct Chapter { int start; int end; QString title; int type; };
    QList<Chapter> chapters;
    for (const CommentedTime &guide : model->getAllMarkers(category)) {
        const int frame = guide.time().frames(fps);
        if (frame < from || frame > to) {
            continue;
        }
        Chapter chapter;
        chapter.start = frame - from; // rebased: output starts at 0
        chapter.end = to - from + 1;
        chapter.title = guide.comment().trimmed();
        if (chapter.title.isEmpty()) {
            chapter.title = QStringLiteral("Chapter %1").arg(chapters.size() + 1);
        }
        chapter.type = guide.markerType();
        chapters.append(chapter);
    }
    if (chapters.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("No guides inside the render range %1..%2%3, so there are no chapters to write. Add guides in range (guides tool), widen the range, or drop chapters_format.")
                              .arg(from).arg(to)
                              .arg(category >= 0 ? QStringLiteral(" for category %1").arg(category) : QString()));
    }
    for (Chapter &chapter : chapters) {
        chapter.title = chapter.title.simplified(); // newline would forge chapter lines
    }
    QList<Chapter> deduped; // drop duplicate starts (zero-length chapters)
    for (const Chapter &chapter : chapters) {
        if (deduped.isEmpty() || deduped.last().start != chapter.start) deduped.append(chapter);
    }
    chapters = deduped;
    for (int i = 0; i + 1 < chapters.size(); ++i) {
        chapters[i].end = chapters.at(i + 1).start;
    }
    plan.count = chapters.size();
    if (plan.format == QLatin1String("youtube")) {
        QStringList lines;
        for (const Chapter &chapter : chapters) {
            // One chapter per line: an embedded newline in a guide comment
            // would inject fake timestamp lines into the YouTube list.
            QString title = chapter.title;
            title.replace(QLatin1Char('\r'), QLatin1Char(' ')).replace(QLatin1Char('\n'), QLatin1Char(' '));
            lines.append(QStringLiteral("%1 %2").arg(chapterTimestamp(chapter.start / fps), title));
        }
        plan.content = lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
        // Same checks as ExportGuidesDialog's YouTube hint, as warnings.
        if (chapters.first().start != 0) {
            plan.warnings.append(QStringLiteral("YouTube chapters must start at 0:00; first guide is at %1 in the output. Add a guide at the range start.").arg(chapterTimestamp(chapters.first().start / fps)));
        }
        if (chapters.size() < 3) {
            plan.warnings.append(QStringLiteral("YouTube needs at least 3 chapters; only %1 guide(s) in range.").arg(chapters.size()));
        }
        for (const Chapter &chapter : chapters) {
            if ((chapter.end - chapter.start) / fps < 10) {
                plan.warnings.append(QStringLiteral("Chapter '%1' is shorter than YouTube's 10s minimum.").arg(chapter.title));
                break;
            }
        }
    } else if (plan.format == QLatin1String("ffmpeg")) {
        int num = 0, den = 1;
        if (pCore->getCurrentProfile()) {
            num = pCore->getCurrentProfile()->frame_rate_num();
            den = pCore->getCurrentProfile()->frame_rate_den();
        }
        if (num <= 0 || den <= 0) {
            num = int(std::round(fps * 1000));
            den = 1000;
        }
        QString out = QStringLiteral(";FFMETADATA1\n\n");
        for (const Chapter &chapter : chapters) {
            QString title = chapter.title;
            // A bare CR truncates the value in ffmpeg's ffmetadata parser;
            // normalise CRLF/CR to LF so it is escaped as a continuation.
            title.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
            title.replace(QLatin1Char('\r'), QLatin1Char('\n'));
            title.replace(QLatin1Char('\\'), QStringLiteral("\\\\"))
                .replace(QLatin1Char('='), QStringLiteral("\\="))
                .replace(QLatin1Char(';'), QStringLiteral("\\;"))
                .replace(QLatin1Char('#'), QStringLiteral("\\#"))
                .replace(QLatin1Char('\n'), QStringLiteral("\\\n"));
            out += QStringLiteral("[CHAPTER]\nTIMEBASE=%1/%2\nSTART=%3\nEND=%4\ntitle=%5\n\n")
                       .arg(den).arg(num).arg(chapter.start).arg(chapter.end).arg(title);
        }
        plan.content = out;
    } else {
        QJsonArray array;
        for (const Chapter &chapter : chapters) {
            QJsonObject entry;
            entry.insert(QStringLiteral("title"), chapter.title);
            entry.insert(QStringLiteral("type"), chapter.type);
            entry.insert(QStringLiteral("start_frame"), chapter.start);
            entry.insert(QStringLiteral("end_frame"), chapter.end);
            entry.insert(QStringLiteral("start_seconds"), chapter.start / fps);
            entry.insert(QStringLiteral("timestamp"), chapterTimestamp(chapter.start / fps));
            array.append(entry);
        }
        QJsonObject root;
        root.insert(QStringLiteral("chapters"), array);
        root.insert(QStringLiteral("range_from_frame"), from);
        root.insert(QStringLiteral("range_to_frame"), to);
        root.insert(QStringLiteral("fps"), fps);
        plan.content = QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
    }
    plan.path = args.value(QStringLiteral("chapters_path")).toString().trimmed();
    if (plan.path.isEmpty()) {
        const QString suffix = plan.format == QLatin1String("youtube") ? QStringLiteral(".chapters.txt")
                               : plan.format == QLatin1String("ffmpeg") ? QStringLiteral(".ffmetadata")
                                                                        : QStringLiteral(".chapters.json");
        plan.path = outputInfo.absoluteDir().filePath(outputInfo.completeBaseName() + suffix);
    }
    if (QFileInfo(plan.path).absoluteFilePath() == outputInfo.absoluteFilePath()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("chapters_path must differ from output_path: the sidecar is written after validation and would overwrite the rendered file."));
    }
    if (!pathAllowed(plan.path, true)) {
        return codedError(QStringLiteral("outside_allowed_roots"),
                          QStringLiteral("Chapters path '%1' is outside the allowed roots for writing. Use a path under an allowed root and retry.").arg(plan.path));
    }
    const QFileInfo chaptersInfo(plan.path);
    // Allowlist, not denylist: .bashrc, authorized_keys, .rb, .timer
    // and extensionless config files are not in isDeniedOutputSuffix.
    const QString chaptersSuffix = chaptersInfo.suffix().toLower();
    const bool chaptersSuffixOk = (plan.format == QLatin1String("youtube") && chaptersSuffix == QLatin1String("txt"))
        || (plan.format == QLatin1String("ffmpeg") && chaptersSuffix == QLatin1String("ffmetadata"))
        || (plan.format == QLatin1String("json") && chaptersSuffix == QLatin1String("json"));
    if (chaptersInfo.absoluteFilePath() == outputInfo.absoluteFilePath()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Chapters path '%1' is the render output itself; the sidecar would replace the rendered file. Pick a different \"chapters_path\".").arg(plan.path));
    }
    if (chaptersInfo.isSymLink() || !chaptersSuffixOk
        || (chaptersInfo.exists() && !chaptersInfo.isFile())) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Chapters path '%1' is a symbolic link or a non-media extension; pick a plain .txt/.ffmetadata/.json path inside the allowed roots.").arg(plan.path));
    }
    if (!chaptersInfo.absoluteDir().exists()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Chapters directory '%1' does not exist. Create it or pick another \"chapters_path\".").arg(chaptersInfo.absolutePath()));
    }
    if (chaptersInfo.exists() && !args.value(QStringLiteral("overwrite")).toBool(false)) {
        return codedError(QStringLiteral("output_exists"),
                          QStringLiteral("Chapters file '%1' already exists and overwrite=false. Pick another \"chapters_path\" or repeat with overwrite=true (destructive, needs confirmation).").arg(plan.path));
    }
    plan.path = chaptersInfo.absoluteFilePath();
    return ToolResult::ok({});
}

// ---------------------------------------------------------------- actions

ToolResult renderPresets(const QJsonObject &args)
{
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    auto &repo = RenderPresetRepository::get();
    if (!repo) {
        return codedError(QStringLiteral("unavailable"), QStringLiteral("Render preset repository is not available."));
    }
    QJsonArray presets;
    const QVector<QString> names = repo->getAllPresets();
    for (const QString &name : names) {
        if (!query.isEmpty() && !name.contains(query, Qt::CaseInsensitive)) {
            continue;
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("name"), name);
        const std::unique_ptr<RenderPresetModel> &model = repo->getPreset(name);
        if (model) {
            entry.insert(QStringLiteral("extension"), model->extension());
            entry.insert(QStringLiteral("group"), model->groupId());
            // checkPreset() reports unsupported codec/format via error();
            // isValid() alone stays true for e.g. VideoToolBox on Linux,
            // which then renders an audio-only file with no error.
            entry.insert(QStringLiteral("valid"), model->isValid() && model->error().isEmpty());
            if (!model->error().isEmpty()) {
                entry.insert(QStringLiteral("error"), model->error());
            }
            entry.insert(QStringLiteral("note"), model->note());
            entry.insert(QStringLiteral("editable"), model->editable());
            const QString installType = model->installType() == RenderPresetModel::Custom
                ? QStringLiteral("custom")
                : (model->installType() == RenderPresetModel::Download ? QStringLiteral("download")
                                                                        : QStringLiteral("builtin"));
            entry.insert(QStringLiteral("install_type"), installType);
            entry.insert(QStringLiteral("custom"), installType == QLatin1String("custom"));
        }
        presets.append(entry);
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("presets"));
    out.insert(QStringLiteral("count"), presets.size());
    out.insert(QStringLiteral("presets"), presets);
    if (presets.isEmpty()) {
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("No preset matches; call render action \"presets\" without \"query\" to list all."));
    }
    return ToolResult::ok(out);
}

// ------------------------------------------------- user presets (Phase 13 a02)
// GUI parity: RenderPresetDialog save/edit/delete. savePreset() pops a
// QInputDialog when the name already exists in customprofiles.xml and
// editMode=false, which would block a headless MCP server, so existence
// is checked here first and replace=true routes through editMode=true
// (no dialog). Only installType==Custom presets may be replaced/deleted:
// builtin presets are not editable in the GUI and downloaded ones are
// managed by KNewStuff (deletePreset() only edits customprofiles.xml and
// would report success without removing a downloaded preset).

QJsonObject presetJson(const RenderPresetModel &model)
{
    QJsonObject entry;
    entry.insert(QStringLiteral("name"), model.name());
    entry.insert(QStringLiteral("extension"), model.extension());
    entry.insert(QStringLiteral("group"), model.groupId());
    entry.insert(QStringLiteral("valid"), model.isValid() && model.error().isEmpty());
    if (!model.error().isEmpty()) {
        entry.insert(QStringLiteral("error"), model.error());
    }
    entry.insert(QStringLiteral("note"), model.note());
    entry.insert(QStringLiteral("editable"), model.editable());
    const QString installType = model.installType() == RenderPresetModel::Custom
        ? QStringLiteral("custom")
        : (model.installType() == RenderPresetModel::Download ? QStringLiteral("download") : QStringLiteral("builtin"));
    entry.insert(QStringLiteral("install_type"), installType);
    entry.insert(QStringLiteral("custom"), installType == QLatin1String("custom"));
    QJsonObject params;
    const RenderPresetParams presetParams = model.params();
    for (auto it = presetParams.constBegin(); it != presetParams.constEnd(); ++it) {
        params.insert(it.key(), it.value());
    }
    entry.insert(QStringLiteral("params"), params);
    return entry;
}

ToolResult renderPresetGet(const QJsonObject &args)
{
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("preset_get needs \"name\" (exact preset name). List names with render "
                                         "action \"presets\" (optional \"query\" filter)."));
    }
    auto &repo = RenderPresetRepository::get();
    if (!repo || !repo->presetExists(name)) {
        return codedError(QStringLiteral("unknown_preset"),
                          QStringLiteral("No render preset named '%1'. List exact names with render action "
                                         "\"presets\" and retry.")
                              .arg(name));
    }
    QJsonObject out = presetJson(*repo->getPreset(name));
    out.insert(QStringLiteral("action"), QStringLiteral("preset_get"));
    return ToolResult::ok(out);
}

ToolResult renderPresetSave(const QJsonObject &args)
{
    // RenderPresetModel::checkPreset() dereferences the current project
    // profile, exactly like the GUI dialog (only reachable with a project).
    if (!pCore || !pCore->currentDoc()) {
        return codedError(QStringLiteral("no_project"),
                          QStringLiteral("Open or create a project first (project tool): preset validation "
                                         "checks codecs against the project profile, like the GUI dialog."));
    }
    if ((args.contains(QStringLiteral("name")) && !args.value(QStringLiteral("name")).isString())
        || (args.contains(QStringLiteral("params")) && !args.value(QStringLiteral("params")).isObject())
        || (args.contains(QStringLiteral("export")) && !args.value(QStringLiteral("export")).isObject())
        || (args.contains(QStringLiteral("replace")) && !args.value(QStringLiteral("replace")).isBool())
        || (args.contains(QStringLiteral("dry_run")) && !args.value(QStringLiteral("dry_run")).isBool())) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("preset_save: \"name\" must be a string, \"params\"/\"export\" objects "
                                         "and \"replace\"/\"dry_run\" booleans; wrong-typed values are refused "
                                         "instead of silently ignored."));
    }
    const QString name = args.value(QStringLiteral("name")).toString().simplified();
    if (name.isEmpty() || name.size() > 120) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("preset_save needs \"name\" (1..120 chars), e.g. \"Meu Reels 1080x1920\"."));
    }
    auto &repo = RenderPresetRepository::get();
    if (!repo) {
        return codedError(QStringLiteral("unavailable"), QStringLiteral("Render preset repository is not available."));
    }
    const bool replace = args.value(QStringLiteral("replace")).toBool(false);
    const bool exists = repo->presetExists(name);
    if (exists && !replace) {
        return codedError(QStringLiteral("preset_exists"),
                          QStringLiteral("Preset '%1' already exists. Pick another \"name\", or repeat with "
                                         "replace=true to overwrite it (only custom presets can be overwritten; "
                                         "that needs confirmation). Inspect it first with action \"preset_get\".")
                              .arg(name));
    }
    if (exists && replace && repo->getPreset(name)->installType() != RenderPresetModel::Custom) {
        return codedError(QStringLiteral("preset_not_custom"),
                          QStringLiteral("Preset '%1' is %2, not a custom preset, so it cannot be overwritten "
                                         "(same rule as the GUI edit button). Save under a new \"name\" instead.")
                              .arg(name, repo->getPreset(name)->editable() ? QStringLiteral("downloaded")
                                                                            : QStringLiteral("built-in")));
    }
    // A name present in customprofiles.xml but not loaded (invalid preset
    // skipped at parse) would still trigger savePreset()'s modal dialog.
    if (!exists) {
        const QString customFile = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
            + QStringLiteral("/export/customprofiles.xml");
        QFile file(customFile);
        if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            const QString xml = QString::fromUtf8(file.readAll());
            if (xml.contains(QStringLiteral("name=\"%1\"").arg(name.toHtmlEscaped()))) {
                return codedError(QStringLiteral("preset_exists"),
                                  QStringLiteral("A preset named '%1' already exists in customprofiles.xml but "
                                                 "failed to load (invalid). Rename it in the GUI or pick another "
                                                 "\"name\"; MCP will not overwrite it blindly.")
                                      .arg(name));
            }
        }
    }
    // Params: from_preset base, then params{}, then export{} (same
    // precedence as render start). At least one source is required.
    RenderPresetParams params;
    QString extension = args.value(QStringLiteral("extension")).toString().trimmed().toLower();
    const QString fromPreset = args.value(QStringLiteral("from_preset")).toString().trimmed();
    if (!fromPreset.isEmpty()) {
        if (!repo->presetExists(fromPreset)) {
            return codedError(QStringLiteral("unknown_preset"),
                              QStringLiteral("No render preset named '%1' for \"from_preset\". List exact names "
                                             "with render action \"presets\".")
                                  .arg(fromPreset));
        }
        const auto &base = repo->getPreset(fromPreset);
        params = base->params();
        // Same placeholder resolution as render start: built-in presets
        // carry %quality/%audiobitrate/%audioquality tokens, which
        // validateParams refuses - cloning one and tweaking a single
        // field used to fail on placeholders the caller never wrote.
        params.refreshX265Params();
        const QStringList presetDefaults = base->defaultValues();
        if (presetDefaults.size() >= 5) {
            params.replacePlaceholder(QLatin1String("%quality"), presetDefaults.at(4));
            params.replacePlaceholder(QLatin1String("%audioquality"), presetDefaults.at(2));
            params.replacePlaceholder(QLatin1String("%audiobitrate+'k'"), QStringLiteral("%1k").arg(presetDefaults.at(1)));
            params.replacePlaceholder(QLatin1String("%audiobitrate"), presetDefaults.at(1));
            params.replacePlaceholder(QLatin1String("%bitrate+'k'"), QStringLiteral("%1k").arg(presetDefaults.at(3)));
            params.replacePlaceholder(QLatin1String("%bitrate"), presetDefaults.at(3));
            params.replacePlaceholder(QLatin1String("%cvbr"), QString::number(presetDefaults.at(1).toInt() * 1000));
            if (pCore && pCore->getCurrentProfile() && pCore->getCurrentProfile()->frame_rate_den() > 0 &&
                pCore->getCurrentProfile()->display_aspect_den() > 0) {
                const double fps = double(pCore->getCurrentProfile()->frame_rate_num()) / pCore->getCurrentProfile()->frame_rate_den();
                QString dvstd = fps > 27.0 ? QStringLiteral("ntsc") : QStringLiteral("pal");
                if (double(pCore->getCurrentProfile()->display_aspect_num()) / pCore->getCurrentProfile()->display_aspect_den() > 1.5) {
                    dvstd += QLatin1String("_wide");
                }
                params.replacePlaceholder(QLatin1String("%dv_standard"), dvstd);
                params.replacePlaceholder(QLatin1String("%dar"),
                                          QStringLiteral("@%1/%2")
                                              .arg(pCore->getCurrentProfile()->display_aspect_num())
                                              .arg(pCore->getCurrentProfile()->display_aspect_den()));
            }
            if (!presetDefaults.first().isEmpty() && presetDefaults.first().contains(QLatin1Char('='))) {
                params.insertFromString(presetDefaults.first(), false);
            }
        }
        if (extension.isEmpty()) {
            extension = base->extension();
        }
    }
    QSet<QString> explicitKeys;
    const QJsonObject overrides = args.value(QStringLiteral("params")).toObject();
    for (auto it = overrides.constBegin(); it != overrides.constEnd(); ++it) {
        if (!it.value().isString() && !it.value().isDouble()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"params.%1\" must be a string or number encoder token.").arg(it.key()));
        }
        params.insert(it.key(), it.value().isString() ? it.value().toString() : QString::number(it.value().toDouble()));
        explicitKeys.insert(it.key());
    }
    QString label = name;
    if (args.contains(QStringLiteral("export"))) {
        const QJsonObject expObj = args.value(QStringLiteral("export")).toObject();
        for (const QString &renderTimeKey : {QStringLiteral("proxy_render"), QStringLiteral("hw_decode")}) {
            if (expObj.contains(renderTimeKey)) {
                return codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("export.%1 is a render-time choice and cannot be stored in a preset; pass it in render start instead.")
                                      .arg(renderTimeKey));
            }
        }
        if (ToolResult check = applyExportOptions(args.value(QStringLiteral("export")).toObject(), params, label,
                                                  nullptr, nullptr, nullptr, &explicitKeys);
            check.isError) {
            return check;
        }
    }
    if (params.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("preset_save needs encoder params: pass \"from_preset\" (clone + tweak), "
                                         "\"params\" {f,vcodec,crf,acodec,ab,...} and/or \"export\" "
                                         "{platform,video_codec,crf,...}. Example: export={platform:\"reels\"}."));
    }
    // export{platform:"reels"} alone sets size/crf/ab but no container
    // or codecs (render start gets those from its format defaults), so
    // extension derivation saw f="" and refused the save (golden 70).
    // Mirror the format:mp4 defaults for whatever is still missing.
    if (params.value(QStringLiteral("f")).isEmpty()) {
        params.insert(QStringLiteral("f"),
                      extension == QLatin1String("mkv") ? QStringLiteral("matroska")
                      : extension.isEmpty() ? QStringLiteral("mp4") : extension);
    }
    const QString presetFormat = params.value(QStringLiteral("f")).toLower();
    if (params.value(QStringLiteral("vcodec")).isEmpty() && !isAudioOnlyFormat(presetFormat)
        && params.value(QStringLiteral("vn")) != QLatin1String("1")) {
        params.insert(QStringLiteral("vcodec"),
                      presetFormat == QLatin1String("webm") ? QStringLiteral("libvpx-vp9")
                                                            : QStringLiteral("libx264"));
    }
    if (params.value(QStringLiteral("acodec")).isEmpty()
        && params.value(QStringLiteral("an")) != QLatin1String("1")) {
        params.insert(QStringLiteral("acodec"),
                      presetFormat == QLatin1String("webm") ? QStringLiteral("libopus")
                      : presetFormat == QLatin1String("mp3") ? QStringLiteral("libmp3lame")
                      : presetFormat == QLatin1String("wav") ? QStringLiteral("pcm_s16le")
                                                             : QStringLiteral("aac"));
    }
    if (ToolResult check = validateParams(params, QStringLiteral("preset params")); check.isError) {
        return check;
    }
    if (extension.isEmpty()) {
        extension = params.value(QStringLiteral("f")) == QLatin1String("matroska")
            ? QStringLiteral("mkv")
            : params.value(QStringLiteral("f"));
    }
    static const QRegularExpression extensionSafe(QStringLiteral("^[a-z0-9]{1,10}$"));
    if (!extensionSafe.match(extension).hasMatch() || isDeniedOutputSuffix(extension)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"extension\" '%1' is not a plain file extension. Pass e.g. \"mp4\", "
                                         "\"mkv\", \"webm\", \"mov\", \"mp3\" (no dot, no path).")
                              .arg(extension));
    }
    // Same codec/container validation as render start: explicit bad
    // combos error here instead of being saved into a preset that only
    // fails at render time; inherited ones ride back as warnings.
    QJsonArray presetWarnings;
    if (ToolResult check = validateCodecCompat(params, QStringLiteral("preset.%1").arg(extension), explicitKeys, presetWarnings);
        check.isError) {
        return check;
    }
    QString group = args.value(QStringLiteral("group")).toString().trimmed();
    if (group.isEmpty()) {
        group = QStringLiteral("custom");
    }
    const QMap<QString, QString> categories = repo->getAllCategories();
    if (!categories.contains(group)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown \"group\" '%1'. Valid groups: %2. Omit it for \"custom\".")
                              .arg(group, QStringList(categories.keys()).join(QStringLiteral(", "))));
    }
    QStringList paramTokens;
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        paramTokens.append(QStringLiteral("%1=%2").arg(it.key(), it.value()));
    }
    const QString paramString = paramTokens.join(QLatin1Char(' '));
    auto numberOr = [&params](const QString &key, const QString &fallback) {
        const QString value = params.value(key);
        return value.isEmpty() ? fallback : value;
    };
    // manualPreset=true: params are stored verbatim (concrete tokens only;
    // GUI %bitrate/%quality placeholders are rejected by validateParams).
    RenderPresetModel model(name, group, paramString, extension, numberOr(QStringLiteral("vb"), QStringLiteral("0")),
                            numberOr(QStringLiteral("crf"), QStringLiteral("23")), QString(),
                            numberOr(QStringLiteral("ab"), QStringLiteral("160k")), QStringLiteral("0"), QString(), true);
    if (!model.isValid()) {
        return codedError(QStringLiteral("invalid_preset"),
                          QStringLiteral("Preset '%1' would be invalid (%2). Fix the codec/format params "
                                         "(installed codecs only) and retry; nothing was saved.")
                              .arg(name, model.error()));
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("preset_save"));
    out.insert(QStringLiteral("name"), name);
    out.insert(QStringLiteral("extension"), extension);
    out.insert(QStringLiteral("group"), group);
    out.insert(QStringLiteral("replace"), replace && exists);
    QJsonObject paramJson;
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        paramJson.insert(it.key(), it.value());
    }
    out.insert(QStringLiteral("params"), paramJson);
    if (!presetWarnings.isEmpty()) {
        out.insert(QStringLiteral("warnings"), presetWarnings);
    }
    if (args.value(QStringLiteral("dry_run")).toBool(false)) {
        out.insert(QStringLiteral("dry_run"), true);
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("Dry run: nothing saved. Repeat without dry_run to write the custom preset."));
        return ToolResult::ok(out);
    }
    // editMode=replace&&exists: the only path that overwrites without the
    // modal name-collision dialog (checked above for the new-name path).
    const QString savedName = repo->savePreset(&model, replace && exists);
    if (savedName.isEmpty() || !repo->presetExists(savedName)) {
        return codedError(QStringLiteral("preset_save_failed"),
                          QStringLiteral("Could not save preset '%1' to customprofiles.xml (check write "
                                         "permissions on the app data export folder). Nothing was changed.")
                              .arg(name));
    }
    out.insert(QStringLiteral("name"), savedName);
    out.insert(QStringLiteral("dry_run"), false);
    out.insert(QStringLiteral("custom"), true);
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Saved as a custom preset (visible in the GUI export dialog). Render with "
                              "render action \"start\", preset=\"%1\".")
                   .arg(savedName));
    return ToolResult::ok(out);
}

ToolResult renderPresetDelete(const QJsonObject &args)
{
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("preset_delete needs \"name\" (exact custom preset name from action "
                                         "\"presets\")."));
    }
    auto &repo = RenderPresetRepository::get();
    if (!repo || !repo->presetExists(name)) {
        return codedError(QStringLiteral("unknown_preset"),
                          QStringLiteral("No render preset named '%1', so nothing was deleted. List exact names "
                                         "with render action \"presets\".")
                              .arg(name));
    }
    if (repo->getPreset(name)->installType() != RenderPresetModel::Custom) {
        return codedError(QStringLiteral("preset_not_custom"),
                          QStringLiteral("Preset '%1' is not a custom preset, so it cannot be deleted via MCP "
                                         "(built-in presets are read-only in the GUI; downloaded ones are removed "
                                         "through KNewStuff). Only presets saved by you (install_type=custom) "
                                         "can be deleted.")
                              .arg(name));
    }
    // Defense in depth, mirroring overwrite: the permission gate marks
    // preset_delete destructive and runs confirm_token/elicitation.
    if (args.value(QStringLiteral("confirm_token")).toString().isEmpty() && !elicitationConfirmedForCurrentCall()) {
        return codedError(QStringLiteral("confirmation_required"),
                          QStringLiteral("Deleting custom preset '%1' needs confirmation. Repeat the identical "
                                         "call and approve the confirmation / pass the issued confirm_token.")
                              .arg(name));
    }
    if (!repo->deletePreset(name) || repo->presetExists(name)) {
        return codedError(QStringLiteral("preset_delete_failed"),
                          QStringLiteral("Could not delete custom preset '%1' from customprofiles.xml (check "
                                         "write permissions). It still exists.")
                              .arg(name));
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("preset_delete"));
    out.insert(QStringLiteral("name"), name);
    out.insert(QStringLiteral("deleted"), true);
    return ToolResult::ok(out);
}


// ------------------------------------------------------- two-pass (Phase 13 a03)
// GUI parity: RenderWidget enables checkTwoPass only when the preset has
// no crf and vcodec contains x26/vpx (or a passes param), and
// RenderRequest::setTwoPass(true) then emits two RenderJobs: pass 1 to
// /dev/null (fastfirstpass, no audio, writes <output>_2pass.log), pass 2
// to the real file. MCP previously ran only renderJobs.front(), which
// with two-pass would have rendered pass 1 and validated a missing file.

ToolResult validateTwoPass(RenderPresetParams &params, bool twoPass)
{
    if (!twoPass) {
        return ToolResult::ok({});
    }
    const QString vcodec = params.value(QStringLiteral("vcodec"));
    if (!(vcodec.contains(QLatin1String("x26")) || vcodec.contains(QLatin1String("vpx")))) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("two_pass needs a two-pass-capable video codec (libx264, libx265 or "
                                         "libvpx-vp9, same rule as the GUI checkbox); current vcodec is '%1'. "
                                         "Set export.video_codec to one of those, or drop two_pass.")
                              .arg(vcodec.isEmpty() ? QStringLiteral("(none/audio-only)") : vcodec));
    }
    if (!params.contains(QStringLiteral("vb")) || params.value(QStringLiteral("vb")) == QLatin1String("0")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("two_pass controls the final file size from a target bitrate, so it "
                                         "needs export.video_bitrate (e.g. \"12M\") and cannot use crf quality "
                                         "mode (the GUI disables the checkbox for crf presets). Set "
                                         "video_bitrate, or drop two_pass and keep crf."));
    }
    // Bitrate mode wins: drop crf (format defaults inject one) so the
    // encoder actually runs average-bitrate two-pass, like the GUI.
    params.remove(QStringLiteral("crf"));
    return ToolResult::ok({});
}

/** Launch kdenlive_render for one pass playlist; chains to the pending
 *  pass-2 playlist on success, validates only after the final pass. */
bool launchPass(const std::shared_ptr<RenderJobState> &job, const QString &playlistPath)
{
    // Re-validate at launch: a queued job may start long after the
    // start-time checks, and melt truncates whatever outputPath
    // names then (planted symlink -> outside the roots, or a file
    // created meanwhile despite overwrite=false).
    {
        const QFileInfo outInfo(job->outputPath);
        const QFileInfo logInfo(job->outputPath + QStringLiteral("_2pass.log"));
        const bool logBad = job->twoPass && job->currentPass == 1
            && (logInfo.isSymLink() || (logInfo.exists() && (!logInfo.isFile() || !job->overwrite)));
        if (!pathAllowed(job->outputPath, true) || outInfo.isSymLink()
            || (outInfo.exists() && !outInfo.isFile())
            || (outInfo.exists() && !job->overwrite) || logBad) {
            job->state = QStringLiteral("failed");
            job->finishedAt = QDateTime::currentDateTimeUtc();
            job->error = QStringLiteral("Refusing to render to '%1': the output (or its two-pass log) became a symlink, "
                                        "left the allowed roots, or appeared after the overwrite=false check. "
                                        "Remove it or restart with overwrite=true and confirmation.")
                             .arg(job->outputPath);
            mirrorFinish(job);
            return false;
        }
    }
    ensureProgressServer();
    auto *process = new QProcess();
    job->process = process;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // Phase 13 a09: per-job hw_decode override wins over the GUI setting.
    if (job->hwDecodeSet) {
        if (job->hwDecode == QLatin1String("none")) {
            env.remove(QLatin1String("MLT_AVFORMAT_HWACCEL"));
        } else if (!job->hwDecode.isEmpty()) {
            env.insert(QLatin1String("MLT_AVFORMAT_HWACCEL"), job->hwDecode);
        } else if (!KdenliveSettings::hwDecoding().isEmpty()) {
            env.insert(QLatin1String("MLT_AVFORMAT_HWACCEL"), KdenliveSettings::hwDecoding());
        }
    } else if (!KdenliveSettings::hwDecoding().isEmpty()) {
        env.insert(QLatin1String("MLT_AVFORMAT_HWACCEL"), KdenliveSettings::hwDecoding());
    }
    process->setProcessEnvironment(env);
    QString renderer = KdenliveSettings::kdenliverendererpath();
    if (renderer.isEmpty() || !QFileInfo::exists(renderer)) {
        const QString sibling = QCoreApplication::applicationDirPath() + QStringLiteral("/kdenlive_render");
        renderer = QFileInfo::exists(sibling) ? sibling : QStandardPaths::findExecutable(QStringLiteral("kdenlive_render"));
    }
    process->setProgram(renderer);
    RenderRequest::RenderJob passJob;
    passJob.playlistPath = playlistPath;
    passJob.outputPath = job->outputPath;
    passJob.outputFile = job->outputPath;
    passJob.subtitlePath = job->subtitlePath;
    process->setArguments(RenderRequest::argsByJob(passJob));
    // Drain stdout/stderr continuously: an undrained pipe fills (64 KiB)
    // and kdenlive_render blocks forever mid-render, holding the queue
    // slot. Keep only a stderr tail for diagnostics.
    auto stderrTail = std::make_shared<QByteArray>();
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [process]() { process->readAllStandardOutput(); });
    QObject::connect(process, &QProcess::readyReadStandardError, process, [process, stderrTail]() {
        stderrTail->append(process->readAllStandardError());
        if (stderrTail->size() > 8192) {
            stderrTail->remove(0, stderrTail->size() - 8192);
        }
    });
    QObject::connect(process, &QProcess::finished, process,
                     [job, process, stderrTail](int exitCode, QProcess::ExitStatus exitStatus) {
                         if (job->process != process) {
                             process->deleteLater();
                             return; // stale pass process; the current pass owns the job
                         }
                         stderrTail->append(process->readAllStandardError());
                         job->process = nullptr;
                         if (job->cancelRequested) {
                             job->state = QStringLiteral("cancelled");
                             job->finishedAt = QDateTime::currentDateTimeUtc();
                         } else if (exitStatus != QProcess::NormalExit || exitCode != 0) {
                             job->state = QStringLiteral("failed");
                             job->finishedAt = QDateTime::currentDateTimeUtc();
                             job->error = QStringLiteral("kdenlive_render exited with code %1 on pass %2/%3. %4")
                                              .arg(exitCode)
                                              .arg(job->currentPass)
                                              .arg(job->twoPass ? 2 : 1)
                                              .arg(QString::fromUtf8(*stderrTail).left(500));
                             QJsonObject validation;
                             validation.insert(QStringLiteral("ok"), false);
                             validation.insert(QStringLiteral("file_exists"), QFileInfo::exists(job->outputPath));
                             job->validation = validation;
                         } else if (!job->pendingPlaylists.isEmpty()) {
                             // Pass 1 done: chain pass 2, no validation yet
                             // (pass 1 wrote /dev/null + the 2pass log).
                             const QString next = job->pendingPlaylists.takeFirst();
                             job->currentPass += 1;
                             job->progress = 50;
                             mirrorProgress(job, QStringLiteral("pass 1 done, starting pass 2"));
                             process->deleteLater();
                             launchPass(job, next);
                             return;
                         } else {
                             validateOutput(job);
                         }
                         if (job->state != QLatin1String("validating")) {
                             mirrorFinish(job);
                         }
                         process->deleteLater();
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job, process](QProcess::ProcessError error) {
        // Only FailedToStart settles here: Crashed/ReadError/WriteError
        // are followed by finished(), and settling early freed the
        // queue slot while this process was still exiting (next render
        // started over the concurrency cap, then finished() re-settled).
        if (error == QProcess::FailedToStart && job->process == process && !job->cancelRequested
            && (job->state == QLatin1String("queued") || job->state == QLatin1String("running"))) {
            job->process = nullptr;
            job->state = QStringLiteral("failed");
            job->finishedAt = QDateTime::currentDateTimeUtc();
            job->error = QStringLiteral("Could not run kdenlive_render (%1) on pass %2: %3. Check the "
                                        "installation / KdenliveSettings renderer path.")
                             .arg(process->program())
                             .arg(job->currentPass)
                             .arg(process->errorString());
            mirrorFinish(job);
            process->deleteLater();
        }
    });
    job->state = QStringLiteral("running");
    if (!job->startedAt.isValid()) {
        job->startedAt = QDateTime::currentDateTimeUtc(); // a04: only when it leaves the queue
        job->startedAtIso = job->startedAt.toString(Qt::ISODate);
    }
    JobRegistry::instance().markRunning(
        job->id, job->twoPass ? QStringLiteral("rendering pass %1/2 to %2").arg(job->currentPass).arg(job->outputPath)
                              : QStringLiteral("rendering to %1").arg(job->outputPath));
    process->start();
    if (!process->waitForStarted(5000)) {
        if (job->state != QLatin1String("failed")) { // errorOccurred may have settled it
            job->state = QStringLiteral("failed");
            job->finishedAt = QDateTime::currentDateTimeUtc();
            job->error = QStringLiteral("kdenlive_render did not start (%1) on pass %2: %3")
                             .arg(process->program())
                             .arg(job->currentPass)
                             .arg(process->errorString());
            mirrorFinish(job);
        }
        if (job->process == process) {
            job->process = nullptr;
        }
        process->kill();
        QObject::connect(process, &QProcess::finished, process, &QObject::deleteLater);
        if (process->state() == QProcess::NotRunning) {
            process->deleteLater();
        }
        return false;
    }
    return true;
}


// ------------------------------------------------- render queue (Phase 13 a04)
// GUI parity: jobs queue (WAITINGJOB) instead of all spawning at once;
// priority higher first, FIFO within a priority, at most
// maxConcurrentRenders() running+validating (default 1, env
// MCPLIVE_MCP_RENDER_MAX_CONCURRENT=1..8). The queue is outside the
// job, two-pass chaining (a03 launchPass) is inside it: a queued
// two-pass job occupies one slot across both passes.

void pumpQueue()
{
    static bool pumping = false;
    if (pumping) {
        return; // outer pump loop picks up freed slots / failures
    }
    pumping = true;
    while (true) {
        int active = 0;
        std::shared_ptr<RenderJobState> next;
        for (const auto &candidate : jobs()) {
            if (candidate->state == QLatin1String("running") || candidate->state == QLatin1String("validating")) {
                ++active;
            } else if (candidate->state == QLatin1String("queued") && !candidate->cancelRequested) {
                if (!next || candidate->priority > next->priority
                    || (candidate->priority == next->priority && candidate->seq < next->seq)) {
                    next = candidate;
                }
            }
        }
        if (!next || active >= maxConcurrentRenders()) {
            break;
        }
        launchPass(next, next->playlistPath); // passes chain inside the job; sync failure -> loop tries next
    }
    pumping = false;
}

ToolResult renderStart(const QJsonObject &args)
{
    if (!pCore || !pCore->currentDoc()) {
        return codedError(QStringLiteral("no_project"),
                          QStringLiteral("No project is open, so there is nothing to render. Open or create one "
                                         "first (project tool), build the timeline, then render action \"start\"."));
    }
    if (args.contains(QStringLiteral("output_path")) && !args.value(QStringLiteral("output_path")).isString()) {
        return codedError(QStringLiteral("invalid_argument"), QStringLiteral("\"output_path\" must be a string path."));
    }
    const QString outputPath = args.value(QStringLiteral("output_path")).toString().trimmed();
    for (const QChar ch : outputPath) {
        if (ch.unicode() < 0x20 || ch.unicode() == 0x7f) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"output_path\" contains control characters; use a plain file path."));
        }
    }
    if (outputPath.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("render start needs \"output_path\" (file to write, inside the write "
                                         "allowed-roots). Pick a preset first with render action \"presets\" if unsure "
                                         "about the extension."));
    }
    if (!pathAllowed(outputPath, true)) {
        QJsonObject structured;
        structured.insert(QStringLiteral("path"), outputPath);
        return codedError(QStringLiteral("outside_allowed_roots"),
                          QStringLiteral("Output path '%1' is outside the allowed roots for writing. Use a path "
                                         "under an allowed root (MCPLIVE_MCP_WRITE_ROOTS / MCPLIVE_MCP_ROOTS) and retry.")
                              .arg(outputPath),
                          structured);
    }
    const QFileInfo outputInfo(outputPath);
    const QString absoluteOutputPath = outputInfo.absoluteFilePath();
    const bool outputExists = outputInfo.exists();
    if (!outputInfo.absoluteDir().exists()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Output directory '%1' does not exist. Create it or pick another "
                                         "\"output_path\" and retry.")
                              .arg(outputInfo.absolutePath()));
    }
    if ((!outputExists && !QFileInfo(outputInfo.absoluteDir().absolutePath()).isWritable())
        || (outputExists && !outputInfo.isDir() && !outputInfo.isWritable())) {
        return codedError(QStringLiteral("output_not_writable"),
                          QStringLiteral("Output '%1' is not writable by this process (permissions). Pick another output_path or fix permissions; the render was not started.").arg(outputPath));
    }
    if ((args.contains(QStringLiteral("overwrite")) && !args.value(QStringLiteral("overwrite")).isBool())
        || (args.contains(QStringLiteral("dry_run")) && !args.value(QStringLiteral("dry_run")).isBool())) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"overwrite\" and \"dry_run\" must be booleans (true/false), not strings or numbers."));
    }
    const bool overwrite = args.value(QStringLiteral("overwrite")).toBool(false);
    if (outputPath.contains(QLatin1Char('%'))) {
        // image2-style %03d patterns expand to many files the
        // exists()/overwrite check never saw.
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Output path '%1' contains '%': render writes exactly one file, patterns are refused.").arg(outputPath));
    }
    if (outputInfo.exists() && !outputInfo.isFile() && !outputInfo.isSymLink()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Output path '%1' exists and is not a regular file (directory, FIFO or device). Pick a plain file path.").arg(outputPath));
    }
    if (outputInfo.exists() && outputInfo.isDir()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Output path '%1' is a directory. Pick a file path inside it, e.g. '%1/out.mp4'.")
                              .arg(outputPath));
    }
    if (outputPath.contains(QLatin1Char('%'))) {
        // sec-a3: with f=image2 (allowlisted muxer) a printf pattern
        // like frame%04d.png writes a whole sequence, overwriting
        // existing frames the existence check never saw.
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Output path '%1' contains '%': sequence patterns are not accepted. Pick a single file name.").arg(outputPath));
    }
    if (outputInfo.isSymLink()) {
        // Confirmation would name the link, the render would truncate
        // its target: refuse instead of following it silently.
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Output path '%1' is a symbolic link to '%2'; rendering would overwrite "
                                         "the target. Pass the real target path (inside the allowed roots) or remove the link.")
                              .arg(outputPath, outputInfo.symLinkTarget()));
    }
    if (isDeniedOutputSuffix(outputInfo.suffix())) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Refusing to render to '%1': .%2 is not a media output extension. "
                                         "Pick a media file name (e.g. .mp4, .mkv, .webm, .mov, .mp3, .wav).")
                              .arg(outputPath, outputInfo.suffix().toLower()));
    }
    if (outputExists && !overwrite) {
        return codedError(QStringLiteral("output_exists"),
                          QStringLiteral("'%1' already exists and overwrite=false (the default). Pick another "
                                         "\"output_path\", or repeat with overwrite=true — that is destructive and "
                                         "will require confirmation (confirm_token/elicitation).")
                              .arg(outputPath));
    }
    if (outputExists && overwrite
        && args.value(QStringLiteral("confirm_token")).toString().isEmpty() && !elicitationConfirmedForCurrentCall()) {
        // Defense in depth: the permission gate should already have run
        // the confirm flow (main agent marks render+overwrite destructive).
        return codedError(QStringLiteral("confirmation_required"),
                          QStringLiteral("Overwriting '%1' needs confirmation. Repeat the identical call and "
                                         "approve the confirmation / pass the issued confirm_token.")
                              .arg(outputPath));
    }
    for (const auto &job : jobs()) {
        if (job->outputPath == absoluteOutputPath
            && (job->state == QLatin1String("running") || job->state == QLatin1String("queued")
                || job->state == QLatin1String("validating"))) {
            return codedError(QStringLiteral("already_running"),
                              QStringLiteral("Job %1 is already rendering to '%2'. Wait for it (render action "
                                             "\"status\"), cancel it, or pick another output_path.")
                                  .arg(job->id, outputPath));
        }
    }

    // Preset or explicit format+params, never both ambiguous.
    if ((args.contains(QStringLiteral("preset")) && !args.value(QStringLiteral("preset")).isString())
        || (args.contains(QStringLiteral("format")) && !args.value(QStringLiteral("format")).isString())
        || (args.contains(QStringLiteral("params")) && !args.value(QStringLiteral("params")).isObject())
        || (args.contains(QStringLiteral("export")) && !args.value(QStringLiteral("export")).isObject())) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"preset\"/\"format\" must be strings and \"params\"/\"export\" must be objects; "
                                         "wrong-typed values are refused instead of silently ignored."));
    }
    const QString presetName = args.value(QStringLiteral("preset")).toString().trimmed();
    const QString format = args.value(QStringLiteral("format")).toString().trimmed().toLower();
    RenderPresetParams params;
    QString presetLabel;
    if (!presetName.isEmpty() && !format.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Pass either \"preset\" or \"format\" (+ optional \"params\"), not both."));
    }
    if (!presetName.isEmpty()) {
        auto &repo = RenderPresetRepository::get();
        if (!repo || !repo->presetExists(presetName)) {
            return codedError(QStringLiteral("unknown_preset"),
                              QStringLiteral("No render preset named '%1'. List exact names with render action "
                                             "\"presets\" (optional \"query\" filter) and retry.")
                                  .arg(presetName));
        }
        const std::unique_ptr<RenderPresetModel> &model = repo->getPreset(presetName);
        if (!model || !model->isValid() || !model->error().isEmpty()) {
            return codedError(QStringLiteral("invalid_preset"),
                              QStringLiteral("Preset '%1' exists but is not valid (%2). Pick another preset.")
                                  .arg(presetName, model ? model->error() : QStringLiteral("no model")));
        }
        params = model->params();
        if (params.isEmpty()) {
            return codedError(QStringLiteral("invalid_preset"),
                              QStringLiteral("Preset '%1' has no encoder parameters. Pick another preset.").arg(presetName));
        }
        // Parity with the GUI / RenderRequest::loadPresetParams: raw preset
        // params still carry %quality/%audiobitrate placeholders (which the
        // whitelist below rejects) and no encoder speed, so libx264 fell
        // back to preset=medium instead of the preset's default (veryfast
        // for MP4-H264/AAC). Resolve defaults; caller params still win.
        params.refreshX265Params();
        const QStringList presetDefaults = model->defaultValues();
        if (presetDefaults.size() >= 5) {
            params.replacePlaceholder(QLatin1String("%quality"), presetDefaults.at(4));
            params.replacePlaceholder(QLatin1String("%audioquality"), presetDefaults.at(2));
            params.replacePlaceholder(QLatin1String("%audiobitrate+'k'"), QStringLiteral("%1k").arg(presetDefaults.at(1)));
            params.replacePlaceholder(QLatin1String("%audiobitrate"), presetDefaults.at(1));
            params.replacePlaceholder(QLatin1String("%bitrate+'k'"), QStringLiteral("%1k").arg(presetDefaults.at(3)));
            params.replacePlaceholder(QLatin1String("%bitrate"), presetDefaults.at(3));
            params.replacePlaceholder(QLatin1String("%cvbr"), QString::number(presetDefaults.at(1).toInt() * 1000));
            if (pCore && pCore->getCurrentProfile() && pCore->getCurrentProfile()->frame_rate_den() > 0 &&
                pCore->getCurrentProfile()->display_aspect_den() > 0) {
                const double fps = double(pCore->getCurrentProfile()->frame_rate_num()) / pCore->getCurrentProfile()->frame_rate_den();
                QString dvstd = fps > 27.0 ? QStringLiteral("ntsc") : QStringLiteral("pal");
                if (double(pCore->getCurrentProfile()->display_aspect_num()) / pCore->getCurrentProfile()->display_aspect_den() > 1.5) {
                    dvstd += QLatin1String("_wide");
                }
                params.replacePlaceholder(QLatin1String("%dv_standard"), dvstd);
                params.replacePlaceholder(QLatin1String("%dar"),
                                          QStringLiteral("@%1/%2")
                                              .arg(pCore->getCurrentProfile()->display_aspect_num())
                                              .arg(pCore->getCurrentProfile()->display_aspect_den()));
            }
            if (!presetDefaults.first().isEmpty() && presetDefaults.first().contains(QLatin1Char('='))) {
                params.insertFromString(presetDefaults.first(), false);
            }
        }
        presetLabel = presetName;
    } else {
        auto makeParams = [](std::initializer_list<std::pair<QString, QString>> entries) {
            RenderPresetParams built;
            for (const auto &entry : entries) {
                built.insert(entry.first, entry.second);
            }
            return built;
        };
        // Built once; previously rebuilt (6 maps, ~25 strings) per start.
        static const QMap<QString, RenderPresetParams> formats = {
            {QStringLiteral("mp4"),
             makeParams({{QStringLiteral("f"), QStringLiteral("mp4")},
                         {QStringLiteral("vcodec"), QStringLiteral("libx264")},
                         {QStringLiteral("crf"), QStringLiteral("23")},
                         {QStringLiteral("preset"), QStringLiteral("veryfast")},
                         {QStringLiteral("acodec"), QStringLiteral("aac")},
                         {QStringLiteral("ab"), QStringLiteral("160k")},
                         {QStringLiteral("movflags"), QStringLiteral("+faststart")}})},
            {QStringLiteral("mkv"),
             makeParams({{QStringLiteral("f"), QStringLiteral("matroska")},
                         {QStringLiteral("vcodec"), QStringLiteral("libx264")},
                         {QStringLiteral("crf"), QStringLiteral("23")},
                         {QStringLiteral("preset"), QStringLiteral("veryfast")},
                         {QStringLiteral("acodec"), QStringLiteral("aac")},
                         {QStringLiteral("ab"), QStringLiteral("160k")}})},
            {QStringLiteral("webm"),
             makeParams({{QStringLiteral("f"), QStringLiteral("webm")},
                         {QStringLiteral("vcodec"), QStringLiteral("libvpx-vp9")},
                         {QStringLiteral("crf"), QStringLiteral("30")},
                         // libvpx-vp9 barely parallelizes without row-mt/tiles.
                         {QStringLiteral("row-mt"), QStringLiteral("1")},
                         {QStringLiteral("tile-columns"), QStringLiteral("2")},
                         {QStringLiteral("frame-parallel"), QStringLiteral("1")},
                         {QStringLiteral("acodec"), QStringLiteral("libopus")}})},
            {QStringLiteral("mov"),
             makeParams({{QStringLiteral("f"), QStringLiteral("mov")},
                         {QStringLiteral("vcodec"), QStringLiteral("libx264")},
                         {QStringLiteral("crf"), QStringLiteral("18")},
                         {QStringLiteral("preset"), QStringLiteral("veryfast")},
                         {QStringLiteral("acodec"), QStringLiteral("aac")}})},
            {QStringLiteral("mp3"),
             makeParams({{QStringLiteral("f"), QStringLiteral("mp3")},
                         {QStringLiteral("acodec"), QStringLiteral("libmp3lame")},
                         {QStringLiteral("ab"), QStringLiteral("192k")}})},
            {QStringLiteral("wav"),
             makeParams({{QStringLiteral("f"), QStringLiteral("wav")},
                         {QStringLiteral("acodec"), QStringLiteral("pcm_s16le")}})},
        };
        const QString chosen = format.isEmpty() ? QStringLiteral("mp4") : format;
        if (!formats.contains(chosen)) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Unknown \"format\" '%1'. Valid: mp4, mkv, webm, mov, mp3, wav — or "
                                             "pass \"preset\" from render action \"presets\".")
                                  .arg(format));
        }
        params = formats.value(chosen);
        presetLabel = QStringLiteral("format:") + chosen;
    }
    // Caller overrides, whitelist-validated like preset params.
    QSet<QString> explicitKeys;
    const QJsonObject overrides = args.value(QStringLiteral("params")).toObject();
    for (auto it = overrides.constBegin(); it != overrides.constEnd(); ++it) {
        if (!it.value().isString() && !it.value().isDouble()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"params.%1\" must be a string or number encoder token.").arg(it.key()));
        }
        params.insert(it.key(), it.value().isString() ? it.value().toString() : QString::number(it.value().toDouble()));
        explicitKeys.insert(it.key());
    }
    // Raw pass tokens are never accepted: RenderRequest owns them
    // (pass/passlogfile/fastfirstpass per pass), callers use two_pass.
    for (const QString &rawPassKey :
         {QStringLiteral("pass"), QStringLiteral("passes"), QStringLiteral("passlogfile"), QStringLiteral("fastfirstpass")}) {
        if (overrides.contains(rawPassKey)) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("params.%1 is managed by the renderer. Use two_pass=true (top level "
                                             "or export.two_pass) with export.video_bitrate instead.")
                                  .arg(rawPassKey));
        }
    }
    // A preset carrying passes=2/pass=2 checks the GUI two-pass box.
    bool twoPass = params.value(QStringLiteral("passes")) == QLatin1String("2")
        || params.value(QStringLiteral("pass")) == QLatin1String("2");
    params.remove(QStringLiteral("passes"));
    params.remove(QStringLiteral("pass"));
    bool exportTwoPass = false;
    const bool hasExportTwoPass = args.value(QStringLiteral("export")).toObject().contains(QStringLiteral("two_pass"));
    QString subtitlesMode = QStringLiteral("burn");
    bool subtitlesExplicit = false;
    if (args.contains(QStringLiteral("export"))) {
        if (ToolResult check = applyExportOptions(args.value(QStringLiteral("export")).toObject(), params, presetLabel,
                                                  &exportTwoPass, &subtitlesMode, &subtitlesExplicit, &explicitKeys);
            check.isError) {
            return check;
        }
    }
    QJsonArray codecWarnings;
    if (ToolResult check = validateCodecCompat(params, outputInfo.absoluteFilePath(), explicitKeys, codecWarnings);
        check.isError) {
        return check;
    }
    if (hasExportTwoPass) {
        twoPass = exportTwoPass;
    }
    if (args.contains(QStringLiteral("two_pass"))) {
        if (!args.value(QStringLiteral("two_pass")).isBool()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"two_pass\" must be true or false."));
        }
        if (hasExportTwoPass && args.value(QStringLiteral("two_pass")).toBool() != exportTwoPass) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"two_pass\" and \"export.two_pass\" disagree (%1 vs %2). Pass only one.")
                                  .arg(args.value(QStringLiteral("two_pass")).toBool())
                                  .arg(exportTwoPass));
        }
        twoPass = args.value(QStringLiteral("two_pass")).toBool();
    }
    if (ToolResult check = validateTwoPass(params, twoPass); check.isError) {
        return check;
    }
    // Phase 13 a06: GUI inserts the project channel count when the preset
    // does not pin it (renderwidget refreshParams), and warns on muted master.
    const bool audioEnabled = params.value(QStringLiteral("an")) != QLatin1String("1");
    const bool videoEnabled = params.value(QStringLiteral("vn")) != QLatin1String("1")
        && !isAudioOnlyFormat(params.value(QStringLiteral("f")));
    if (audioEnabled && !params.contains(QStringLiteral("channels"))) {
        // ac= alone (export.channels) still needs the MLT profile count,
        // otherwise the snapshot profile (project channels) mixes to a
        // different count than the encoder was asked for.
        params.insert(QStringLiteral("channels"),
                      params.contains(QStringLiteral("ac")) ? params.value(QStringLiteral("ac"))
                                                            : QString::number(pCore->audioChannels()));
    }
    if (audioEnabled && !params.contains(QStringLiteral("ac"))
        && params.value(QStringLiteral("acodec")) != QLatin1String("copy")) {
        params.insert(QStringLiteral("ac"), params.value(QStringLiteral("channels")));
    }
    // Threading parity with RenderWidget::refreshParams: always state
    // real_time/threads explicitly instead of depending on MLT/FFmpeg
    // defaults (a positive/absent real_time risks realtime frame dropping
    // under load; negative = offline, drop nothing). Honour the user's
    // parallel-render opt-in rather than forcing parallel processing,
    // which some MLT filters are not safe under. Caller params win.
    if (!params.contains(QStringLiteral("real_time"))) {
        int processingThreads = 1;
        if (KdenliveSettings::parallelrender()) {
            processingThreads = qBound(1, KdenliveSettings::processingthreads(), qMax(1, QThread::idealThreadCount()));
        }
        params.insert(QStringLiteral("real_time"), QString::number(-processingThreads));
    }
    if (!params.contains(QStringLiteral("threads"))) {
        int encoderThreads = KdenliveSettings::encodethreads(); // 0 = FFmpeg auto
        const int processingThreads = qAbs(params.value(QStringLiteral("real_time")).toInt());
        if (encoderThreads == 0 && processingThreads > 1) {
            // Same thread budget as RenderWidget: auto encoder threads
            // plus a parallel MLT pool oversubscribes and amplifies the
            // pool's spin-wait under load (phase21 profile).
            encoderThreads = qMax(1, QThread::idealThreadCount() - processingThreads + 1);
        }
        if (params.value(QStringLiteral("vcodec")).contains(QLatin1String("libx265"))) {
            encoderThreads = qMin(16, encoderThreads);
        }
        params.insert(QStringLiteral("threads"), QString::number(encoderThreads));
    }
    if (ToolResult check = validateParams(params, QStringLiteral("render params")); check.isError) {
        return check;
    }
    if (audioEnabled && pCore->mixer() && pCore->mixer()->isMasterMute()) {
        codecWarnings.append(QStringLiteral("Master audio is muted, so the rendered file will have silent/no audio (GUI asks before rendering). Unmute the master or pass export.audio_enabled=false."));
    }
    const QString container = params.value(QStringLiteral("f"));
    if (!audioEnabled && isAudioOnlyFormat(container)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Audio is disabled but the container is audio-only (%1); enable audio or pick a video format/preset.").arg(container));
    }
    if (!videoEnabled && !isAudioOnlyFormat(container)) {
        codecWarnings.append(QStringLiteral("Audio-only render into a video container (%1); an audio format (mp3/wav/flac/ogg/opus/m4a) or an audio preset is usually what you want.").arg(container));
    }
    QJsonObject audioSummary;
    audioSummary.insert(QStringLiteral("enabled"), audioEnabled);
    audioSummary.insert(QStringLiteral("video_enabled"), videoEnabled);
    if (audioEnabled) {
        audioSummary.insert(QStringLiteral("codec"), params.value(QStringLiteral("acodec")));
        if (params.contains(QStringLiteral("ab"))) audioSummary.insert(QStringLiteral("bitrate"), params.value(QStringLiteral("ab")));
        if (params.contains(QStringLiteral("aq"))) audioSummary.insert(QStringLiteral("quality"), params.value(QStringLiteral("aq")).toInt());
        if (params.contains(QStringLiteral("ar"))) audioSummary.insert(QStringLiteral("sample_rate"), params.value(QStringLiteral("ar")).toInt());
        audioSummary.insert(QStringLiteral("channels"),
                            params.contains(QStringLiteral("ac")) ? params.value(QStringLiteral("ac")).toInt()
                                                                  : params.value(QStringLiteral("channels")).toInt());
    }
    // Phase 13 a10: subtitle mode vs container/project, mirroring the GUI
    // (embed checkbox is only enabled for matroska; burn is the default
    // subtitle-filter path; none disables the filter in the snapshot).
    if (subtitlesExplicit && subtitlesMode != QLatin1String("none") && !videoEnabled) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("export.subtitles=%1 needs video, but this render is audio-only (video_enabled=false/audio_only=true). Drop export.subtitles or enable video.")
                              .arg(subtitlesMode));
    }
    if (subtitlesExplicit && subtitlesMode != QLatin1String("none")) {
        const QString container = params.value(QStringLiteral("f")).toLower();
        const QString suffix = outputInfo.suffix().toLower();
        // Effective container: an explicit f= wins over the file suffix.
        // Checking "either matches" let f=mp4 + out.mkv embed (silently
        // dropped by the mp4 muxer) and f=mp3 + out.mp4 burn.
        const QString effective = container.isEmpty() ? suffix : container;
        if (isAudioOnlyFormat(effective)) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("export.subtitles=%1 needs a video container, but this render is audio-only "
                                             "(f=%2). Drop export.subtitles or pick a video format/preset.")
                                  .arg(subtitlesMode, container));
        }
        if (subtitlesMode == QLatin1String("embed") && effective != QLatin1String("matroska") && effective != QLatin1String("mkv")) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("export.subtitles=embed only works with the matroska (mkv) format, like the "
                                             "GUI embed checkbox. Use format=mkv (output .mkv), or export.subtitles=burn "
                                             "to render the subtitles into the picture in any container."));
        }
        if (!pCore->currentDoc()->hasSubtitles()) {
            return codedError(QStringLiteral("no_subtitles"),
                              QStringLiteral("export.subtitles=%1 was requested but this project has no subtitles, so "
                                             "there is nothing to %2. Add/import cues first (subtitles action "
                                             "add/import), or use export.subtitles=none.")
                                  .arg(subtitlesMode,
                                       subtitlesMode == QLatin1String("embed") ? QStringLiteral("embed")
                                                                               : QStringLiteral("burn in")));
        }
    }
    // Phase 13 a11: proxy rendering, the GUI "render using proxy" checkbox.
    // Accepted at top level and as export.proxy_render; divergence teaches.
    // Default false = originals even when the project has proxy mode on
    // (RenderRequest swaps proxies back to originals), now explicit.
    bool proxyRender = false;
    {
        const QJsonObject exp = args.value(QStringLiteral("export")).toObject();
        const bool topSet = args.contains(QStringLiteral("proxy_render"));
        const bool expSet = exp.contains(QStringLiteral("proxy_render"));
        if ((topSet && !args.value(QStringLiteral("proxy_render")).isBool())
            || (expSet && !exp.value(QStringLiteral("proxy_render")).isBool())) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("proxy_render must be a boolean (true renders with the low-quality proxy "
                                             "clips for a fast preview, false renders the originals)."));
        }
        if (topSet && expSet
            && args.value(QStringLiteral("proxy_render")).toBool() != exp.value(QStringLiteral("proxy_render")).toBool()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("proxy_render was given twice with different values (top level and "
                                             "export.proxy_render). Pass it once."));
        }
        proxyRender = topSet ? args.value(QStringLiteral("proxy_render")).toBool()
                             : exp.value(QStringLiteral("proxy_render")).toBool(false);
    }
    int clipsWithProxy = 0;
    int proxyFilesMissing = 0;
    if (auto model = pCore->projectItemModel()) {
        for (const QString &id : model->getAllClipIds()) {
            if (auto clip = model->getClipByBinID(id); clip && clip->hasProxy()) {
                ++clipsWithProxy;
                const QString proxyPath = clip->getProducerProperty(QStringLiteral("kdenlive:proxy"));
                if (proxyPath.isEmpty() || proxyPath == QLatin1String("-") || !QFileInfo::exists(proxyPath)) {
                    ++proxyFilesMissing;
                }
            }
        }
    }
    if (proxyRender) {
        if (!pCore->currentDoc()->useProxy()) {
            return codedError(QStringLiteral("proxy_unavailable"),
                              QStringLiteral("proxy_render=true needs proxy mode enabled in the project (the GUI only "
                                             "shows the proxy checkbox then). Enable it (media_proxy action "
                                             "\"enable\", or the project proxy setting), generate proxies, or render "
                                             "the originals with proxy_render=false."));
        }
        if (clipsWithProxy == 0) {
            return codedError(QStringLiteral("proxy_unavailable"),
                              QStringLiteral("proxy_render=true but no clip in the bin has a proxy yet, so the render "
                                             "would silently use the originals. Generate proxies first (media_proxy "
                                             "action \"enable\") and check with media_proxy action \"status\"."));
        }
        if (proxyFilesMissing > 0) {
            codecWarnings.append(QStringLiteral("%1 clip(s) have a proxy registered but the proxy file is missing on "
                                           "disk; those clips may render black or fail. Regenerate them (media_proxy "
                                           "action \"enable\") before trusting this preview.")
                                .arg(proxyFilesMissing));
        }
        codecWarnings.append(QStringLiteral("Rendering using low quality proxy clips (fast preview, not delivery quality), "
                                       "like the GUI proxy checkbox warning."));
    }

    const int duration = pCore->projectDuration();
    for (const char *field : {"from_frame", "to_frame"}) {
        const QJsonValue raw = args.value(QLatin1String(field));
        if (args.contains(QLatin1String(field)) && (!raw.isDouble() || raw.toDouble() != qFloor(raw.toDouble()))) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"%1\" must be an integer frame number.").arg(QLatin1String(field)));
        }
    }
    if (duration <= 0) {
        return codedError(QStringLiteral("empty_project"),
                          QStringLiteral("The timeline is empty (duration 0 frames). Insert clips first "
                                         "(clip_insert / edit_workflow rough_cut), then render."));
    }
    // Phase 13 a07: trecho by frame (existing), seconds, timecode or guides.
    // to_seconds is exclusive ([from,to) in seconds); to_frame/to_timecode
    // are inclusive, matching the GUI zone/guide bounds.
    const double fps = pCore->getCurrentFps() > 0 ? pCore->getCurrentFps() : 25;
    QList<std::pair<QString, int>> fromCandidates, toCandidates;
    if (args.contains(QStringLiteral("from_frame"))) fromCandidates.append({QStringLiteral("from_frame"), args.value(QStringLiteral("from_frame")).toInt()});
    if (args.contains(QStringLiteral("to_frame"))) toCandidates.append({QStringLiteral("to_frame"), args.value(QStringLiteral("to_frame")).toInt()});
    if (args.contains(QStringLiteral("from_seconds"))) {
        const QJsonValue raw = args.value(QStringLiteral("from_seconds"));
        const double sec = raw.toDouble(-1);
        if (!raw.isDouble() || !std::isfinite(sec) || sec < 0 || sec > double(duration) / fps + 1)
            return codedError(QStringLiteral("invalid_argument"), QStringLiteral("from_seconds must be a number >= 0 and within the timeline; got %1.").arg(sec));
        fromCandidates.append({QStringLiteral("from_seconds"), int(std::floor(sec * fps))});
    }
    if (args.contains(QStringLiteral("to_seconds"))) {
        const QJsonValue raw = args.value(QStringLiteral("to_seconds"));
        const double sec = raw.toDouble(-1);
        if (!raw.isDouble() || !std::isfinite(sec) || sec <= 0 || sec > double(duration) / fps + 1)
            return codedError(QStringLiteral("invalid_argument"), QStringLiteral("to_seconds must be a number > 0 (exclusive end) and within the timeline; got %1.").arg(sec));
        toCandidates.append({QStringLiteral("to_seconds"), int(std::ceil(sec * fps)) - 1});
    }
    for (const char *field : {"from_timecode", "to_timecode"}) {
        if (!args.contains(QLatin1String(field))) continue;
        int frame = 0;
        if (ToolResult check = parseTimecode(args.value(QLatin1String(field)).toString(), fps, QLatin1String(field), frame); check.isError) {
            return check;
        }
        (QLatin1String(field).startsWith(QLatin1String("from")) ? fromCandidates : toCandidates)
            .append({QLatin1String(field), frame});
    }
    const bool wantsGuide = args.contains(QStringLiteral("from_guide")) || args.contains(QStringLiteral("to_guide"))
                            || args.contains(QStringLiteral("guide_range"));
    if (wantsGuide) {
        auto model = activeGuideModel();
        if (!model) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("from_guide/to_guide/guide_range need timeline guides, but the active sequence has no guide model. Add guides (guides tool) or use from_frame/from_seconds/from_timecode."));
        }
        const QList<CommentedTime> guides = model->getAllMarkers();
        CommentedTime guide;
        if (args.contains(QStringLiteral("guide_range"))) {
            if (ToolResult check = findGuide(args.value(QStringLiteral("guide_range")).toString().trimmed(), guides, fps, guide); check.isError) return check;
            if (!guide.hasRange()) {
                return codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("Guide '%1' is a point guide (no duration), so guide_range cannot bound a trecho. Use from_guide/to_guide, or give the guide a duration (guides tool). Available: %2.")
                                      .arg(guide.comment(), guideNamesHint(guides, fps)));
            }
            fromCandidates.append({QStringLiteral("guide_range"), guide.time().frames(fps)});
            toCandidates.append({QStringLiteral("guide_range"), guide.endTime().frames(fps) - 1});
        }
        if (args.contains(QStringLiteral("from_guide"))) {
            if (ToolResult check = findGuide(args.value(QStringLiteral("from_guide")).toString().trimmed(), guides, fps, guide); check.isError) return check;
            fromCandidates.append({QStringLiteral("from_guide"), guide.time().frames(fps)});
        }
        if (args.contains(QStringLiteral("to_guide"))) {
            if (ToolResult check = findGuide(args.value(QStringLiteral("to_guide")).toString().trimmed(), guides, fps, guide); check.isError) return check;
            // Ranged guide: render through its end (GUI guide bounds);
            // point guide: that frame is the last rendered frame.
            toCandidates.append({QStringLiteral("to_guide"),
                                 guide.hasRange() ? guide.endTime().frames(fps) - 1 : guide.time().frames(fps)});
        }
    }
    auto resolveBound = [](const QList<std::pair<QString, int>> &candidates, int fallback, const QString &side, int &value) -> ToolResult {
        value = fallback;
        for (const auto &candidate : candidates) {
            if (value == fallback && &candidate == &candidates.first()) {
                value = candidate.second;
            } else if (qAbs(candidate.second - value) > 1) {
                return codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("Conflicting %1 bounds: %2 says frame %3 but another %1 field says frame %4. Pass only one of %1_frame/%1_seconds/%1_timecode/%1_guide (or make them agree).")
                                      .arg(side, candidate.first).arg(candidate.second).arg(value));
            }
        }
        return ToolResult::ok({});
    };
    int from = 0, to = duration - 1;
    if (ToolResult check = resolveBound(fromCandidates, 0, QStringLiteral("from"), from); check.isError) return check;
    if (ToolResult check = resolveBound(toCandidates, duration - 1, QStringLiteral("to"), to); check.isError) return check;
    if (from < 0 || to < from || to >= duration) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Invalid range from=%1 to=%2 (frames): valid frames are 0..%3 and from <= to (omit all bounds for the full timeline; bounds: from/to_frame, from/to_seconds, from/to_timecode, from/to_guide, guide_range).")
                              .arg(from).arg(to).arg(duration - 1));
    }
    // Disk-space preflight (a04): full disk otherwise = truncated
    // file after a long render. Estimate from explicit bitrates.
    const QStorageInfo storage(outputInfo.absolutePath());
    const qint64 diskAvailable = storage.isValid() ? storage.bytesAvailable() : -1;
    qint64 estimatedBytes = -1;
    {
        const qint64 vb = parseBitrate(params.value(QStringLiteral("vb")));
        const qint64 ab = parseBitrate(params.value(QStringLiteral("ab")));
        if (vb > 0) estimatedBytes = qint64((vb + qMax<qint64>(ab, 0)) * double(to - from + 1) / fps / 8.0 * 1.05);
    }
    if (diskAvailable >= 0 && diskAvailable < 1024 * 1024) {
        return codedError(QStringLiteral("disk_full"),
                          QStringLiteral("Only %1 bytes free on the volume holding '%2'. Free space or pick another output_path; the render was not started.").arg(diskAvailable).arg(outputPath));
    }
    if (diskAvailable >= 0 && estimatedBytes > 0 && diskAvailable < estimatedBytes) {
        return codedError(QStringLiteral("disk_full"),
                          QStringLiteral("Estimated output is ~%1 MB (bitrate x trecho) but only %2 MB are free for '%3'. Free space, lower export.video_bitrate, shorten the trecho, or pick another output_path.")
                              .arg(estimatedBytes / 1000000).arg(diskAvailable / 1000000).arg(outputPath));
    }
    ChaptersPlan chapters;
    if (ToolResult check = buildChapters(args, outputInfo, from, to, fps, chapters); check.isError) {
        return check;
    }
    if (twoPass) {
        // Pass 1 writes <output>_2pass.log unconditionally: it is an
        // overwrite target of its own, symlink included.
        const QFileInfo logInfo(absoluteOutputPath + QStringLiteral("_2pass.log"));
        if (logInfo.isSymLink() || (logInfo.exists() && !logInfo.isFile())) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Two-pass log '%1' is a symbolic link or not a regular file; remove it before rendering.").arg(logInfo.absoluteFilePath()));
        }
        if (logInfo.exists() && !overwrite) {
            return codedError(QStringLiteral("output_exists"),
                              QStringLiteral("Two-pass log '%1' already exists and overwrite=false. Remove it, pick another \"output_path\", or repeat with overwrite=true (needs confirmation).").arg(logInfo.absoluteFilePath()));
        }
    }

    int priority = 0;
    if (args.contains(QStringLiteral("priority"))) {
        const QJsonValue value = args.value(QStringLiteral("priority"));
        if (!value.isDouble() || !std::isfinite(value.toDouble()) || value.toDouble() < -100 || value.toDouble() > 100
            || value.toDouble() != std::floor(value.toDouble())) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"priority\" must be an integer -100..100 (default 0; higher runs "
                                             "first, FIFO within a priority; e.g. 10 urgent, -10 background)."));
        }
        priority = value.toInt();
    }
    QJsonObject metadataSummary;
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        if (isMetadataKey(it.key())) {
            QString friendly = it.key().mid(10); // strip meta.attr.
            friendly.chop(7);                    // strip .markup
            metadataSummary.insert(friendly, it.value());
        }
    }
    // Phase 13 a09: hw_decode is per-job env (MLT_AVFORMAT_HWACCEL), not a
    // consumer param; summary/warnings rebuilt from effective params.
    QString hwDecode;
    bool hwDecodeSet = false;
    QJsonObject hardwareSummary;
    {
        const QJsonObject exp = args.value(QStringLiteral("export")).toObject();
        if (exp.contains(QStringLiteral("hw_decode"))) {
            hwDecodeSet = true;
            if (exp.value(QStringLiteral("hw_decode")).isBool()) {
                hwDecode = exp.value(QStringLiteral("hw_decode")).toBool() ? QString() : QStringLiteral("none");
                if (exp.value(QStringLiteral("hw_decode")).toBool() && KdenliveSettings::hwDecoding().isEmpty()) {
                    return codedError(QStringLiteral("invalid_argument"),
                                      QStringLiteral("export.hw_decode=true but no hw decoder is configured (KdenliveSettings hwDecoding is empty). Name one instead: vaapi, nvdec, qsv, videotoolbox, d3d11va; or false to force software decoding."));
                }
            } else {
                hwDecode = exp.value(QStringLiteral("hw_decode")).toString().trimmed().toLower();
                static const QStringList decoders = {QStringLiteral("none"), QStringLiteral("vaapi"), QStringLiteral("nvdec"),
                                                     QStringLiteral("cuda"), QStringLiteral("qsv"), QStringLiteral("videotoolbox"),
                                                     QStringLiteral("d3d11va"), QStringLiteral("dxva2")};
                if (!decoders.contains(hwDecode)) {
                    return codedError(QStringLiteral("invalid_argument"),
                                      QStringLiteral("Unknown export.hw_decode '%1'. Valid: %2, or true/false.").arg(hwDecode, decoders.join(QStringLiteral(", "))));
                }
            }
        }
        const QString vcodec = params.value(QStringLiteral("vcodec"));
        static const QStringList hwSuffixes = {QStringLiteral("_nvenc"), QStringLiteral("_vaapi"), QStringLiteral("_qsv"),
                                               QStringLiteral("_amf"), QStringLiteral("_videotoolbox")};
        bool isHw = false;
        for (const QString &suffix : hwSuffixes) {
            isHw = isHw || vcodec.endsWith(suffix);
        }
        if (isHw || hwDecodeSet || params.contains(QStringLiteral("glsl."))) {
            hardwareSummary.insert(QStringLiteral("encoder"), vcodec);
            hardwareSummary.insert(QStringLiteral("hardware_encoder"), isHw);
            const QStringList detected = KdenliveSettings::supportedHWCodecs();
            QJsonArray detectedJson;
            for (const QString &codec : detected) detectedJson.append(codec);
            hardwareSummary.insert(QStringLiteral("detected_encoders"), detectedJson);
            if (isHw && !detected.isEmpty() && !detected.contains(vcodec)) {
                codecWarnings.append(QStringLiteral("Encoder %1 was not in the wizard-detected list (%2); the render will fail if this machine/GPU/ffmpeg cannot use it. hwaccel=auto picks a detected one.")
                                      .arg(vcodec, detected.join(QStringLiteral(", "))));
            }
            if (isHw && detected.isEmpty()) {
                codecWarnings.append(QStringLiteral("No hw encoders detected by the setup wizard on this machine; %1 is unproven here and the render may fail.").arg(vcodec));
            }
            hardwareSummary.insert(QStringLiteral("hw_decode"),
                                   hwDecodeSet ? (hwDecode.isEmpty() ? KdenliveSettings::hwDecoding() : hwDecode)
                                               : KdenliveSettings::hwDecoding());
            hardwareSummary.insert(QStringLiteral("gpu_effects"), params.contains(QStringLiteral("glsl.")));
            if (params.contains(QStringLiteral("glsl.")) && !KdenliveSettings::gpu_accel()) {
                codecWarnings.append(QStringLiteral("gpu_effects=true (glsl.=1) but GPU acceleration is off in settings; Movit effects may fall back or fail. Enable it in GUI settings first."));
            }
        }
    }
    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool(false);
    if (dryRun) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("start"));
        out.insert(QStringLiteral("dry_run"), true);
        out.insert(QStringLiteral("output_path"), absoluteOutputPath);
        out.insert(QStringLiteral("preset"), presetLabel);
        out.insert(QStringLiteral("from_frame"), from);
        out.insert(QStringLiteral("to_frame"), to);
        out.insert(QStringLiteral("total_frames"), to - from + 1);
        out.insert(QStringLiteral("overwrite"), overwrite);
        if (diskAvailable >= 0) out.insert(QStringLiteral("disk_available_bytes"), double(diskAvailable));
        if (estimatedBytes > 0) out.insert(QStringLiteral("estimated_output_bytes"), double(estimatedBytes));
        out.insert(QStringLiteral("subtitles"), subtitlesMode);
        out.insert(QStringLiteral("has_subtitles"), pCore->currentDoc()->hasSubtitles());
        out.insert(QStringLiteral("proxy_render"), proxyRender);
        out.insert(QStringLiteral("project_proxy_enabled"), pCore->currentDoc()->useProxy());
        out.insert(QStringLiteral("clips_with_proxy"), clipsWithProxy);
        QJsonObject paramJson;
        for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
            paramJson.insert(it.key(), it.value());
        }
        out.insert(QStringLiteral("params"), paramJson);
        out.insert(QStringLiteral("two_pass"), twoPass);
        out.insert(QStringLiteral("total_passes"), twoPass ? 2 : 1);
        if (twoPass) {
            out.insert(QStringLiteral("pass1_output"),
#ifdef Q_OS_WIN
                       QStringLiteral("NUL")
#else
                       QStringLiteral("/dev/null")
#endif
            );
            out.insert(QStringLiteral("pass_log"), QString(outputInfo.absoluteFilePath() + QStringLiteral("_2pass.log")));
        }
        out.insert(QStringLiteral("priority"), priority);
        out.insert(QStringLiteral("max_concurrent"), maxConcurrentRenders());
        int activeJobs = 0;
        int aheadInQueue = 0;
        for (const auto &candidate : jobs()) {
            if (candidate->state == QLatin1String("running") || candidate->state == QLatin1String("validating")) {
                ++activeJobs;
            } else if (candidate->state == QLatin1String("queued") && candidate->priority >= priority) {
                ++aheadInQueue;
            }
        }
        out.insert(QStringLiteral("would_queue"), activeJobs >= maxConcurrentRenders());
        out.insert(QStringLiteral("queue_position_estimate"),
                   activeJobs >= maxConcurrentRenders() ? aheadInQueue + 1 : 0);
        if (!codecWarnings.isEmpty()) {
            out.insert(QStringLiteral("warnings"), codecWarnings);
        }
        out.insert(QStringLiteral("audio"), audioSummary);
        QJsonObject range;
        range.insert(QStringLiteral("from_frame"), from);
        range.insert(QStringLiteral("to_frame"), to);
        range.insert(QStringLiteral("from_seconds"), from / fps);
        range.insert(QStringLiteral("to_seconds_exclusive"), (to + 1) / fps);
        range.insert(QStringLiteral("duration_seconds"), (to - from + 1) / fps);
        range.insert(QStringLiteral("fps"), fps);
        out.insert(QStringLiteral("range"), range);
        if (!chapters.format.isEmpty()) {
            QJsonObject chapterJson;
            chapterJson.insert(QStringLiteral("format"), chapters.format);
            chapterJson.insert(QStringLiteral("path"), chapters.path);
            chapterJson.insert(QStringLiteral("count"), chapters.count);
            chapterJson.insert(QStringLiteral("content_preview"), chapters.content.left(2000));
            if (!chapters.warnings.isEmpty()) chapterJson.insert(QStringLiteral("warnings"), chapters.warnings);
            out.insert(QStringLiteral("chapters"), chapterJson);
        }
        if (!metadataSummary.isEmpty()) out.insert(QStringLiteral("metadata"), metadataSummary);
        if (!hardwareSummary.isEmpty()) out.insert(QStringLiteral("hardware"), hardwareSummary);
        out.insert(QStringLiteral("hint"), QStringLiteral("Dry run: nothing rendered. Repeat without dry_run to start."));
        return ToolResult::ok(out);
    }

    {
        // Hard ceiling over the a04 queue: at most 8 queued+running+
        // validating jobs, so a looping client cannot exhaust
        // CPU/memory/disk with snapshots and encoder processes.
        int active = 0;
        for (const auto &existing : jobs()) {
            if (existing->state == QLatin1String("running") || existing->state == QLatin1String("queued")
                || existing->state == QLatin1String("validating")) {
                ++active;
            }
        }
        if (active >= 8) {
            return codedError(QStringLiteral("too_many_jobs"),
                              QStringLiteral("%1 renders are already active (limit 8). Poll render action "
                                             "\"list\"/\"status\", cancel one, or wait for a job to finish.")
                                  .arg(active));
        }
    }
    // Immutable snapshot: RenderRequest serializes the current project
    // into a temp .mlt playlist; later edits do not affect this job.
    RenderRequest request;
    request.setOutputFile(absoluteOutputPath);
    request.setPresetParams(params);
    request.setTwoPass(twoPass);
    request.setBounds(from, to);
    request.setEmbedSubtitles(subtitlesMode == QLatin1String("embed"));
    request.setDisableSubtitles(subtitlesMode == QLatin1String("none"));
    request.setProxyRendering(proxyRender);
    const std::vector<RenderRequest::RenderJob> renderJobs = request.process();
    if (renderJobs.empty() || (twoPass && renderJobs.size() < 2) || !request.errorMessages().isEmpty()) {
        return codedError(QStringLiteral("snapshot_failed"),
                          QStringLiteral("Could not snapshot the project for rendering: %1. Check the timeline "
                                         "is valid (qc_report) and retry.")
                              .arg(request.errorMessages().join(QStringLiteral("; "))));
    }
    const RenderRequest::RenderJob &renderJob = renderJobs.front();

    auto job = std::make_shared<RenderJobState>();
    job->outputPath = absoluteOutputPath;
    job->playlistPath = renderJob.playlistPath;
    job->preset = presetLabel;
    job->twoPass = twoPass;
    job->overwrite = overwrite;
    job->currentPass = 1;
    job->subtitlePath = renderJob.subtitlePath;
    for (size_t i = 1; i < renderJobs.size(); ++i) {
        job->pendingPlaylists.append(renderJobs[i].playlistPath);
    }
    job->priority = priority;
    static qint64 nextSeq = 0;
    job->seq = ++nextSeq;
    job->warnings = codecWarnings;
    job->audioEnabled = audioEnabled;
    job->videoEnabled = videoEnabled;
    job->audioSummary = audioSummary;
    job->chaptersPath = chapters.path;
    job->chaptersFormat = chapters.format;
    job->chaptersContent = chapters.content;
    job->chaptersCount = chapters.count;
    job->metadata = metadataSummary;
    job->hardware = hardwareSummary;
    job->hwDecode = hwDecode;
    job->hwDecodeSet = hwDecodeSet;
    job->subtitlesMode = subtitlesMode;
    job->proxyRender = proxyRender;
    job->clipsWithProxy = clipsWithProxy;
    job->totalFrames = to - from + 1;
    job->queuedAt = QDateTime::currentDateTimeUtc();
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("output_path"), job->outputPath);
        detail.insert(QStringLiteral("preset"), job->preset);
        detail.insert(QStringLiteral("total_frames"), job->totalFrames);
        detail.insert(QStringLiteral("snapshot_playlist"), job->playlistPath);
        detail.insert(QStringLiteral("priority"), job->priority);
        std::weak_ptr<RenderJobState> weak = job;
        job->id = JobRegistry::instance().create(QStringLiteral("render"), detail, [weak]() {
            // May run on any thread; QProcess/QLocalSocket are GUI-owned.
            auto locked = weak.lock();
            if (!locked) {
                return;
            }
            if (QCoreApplication::instance() && QThread::currentThread() != QCoreApplication::instance()->thread()) {
                QMetaObject::invokeMethod(
                    QCoreApplication::instance(), [locked]() { requestCancel(locked); }, Qt::QueuedConnection);
            } else {
                requestCancel(locked);
            }
        });
    }
    jobs().insert(job->id, job);
    jobsByOutput().insert(job->outputPath, job);
    pruneRenderJobs();

    pumpQueue(); // launches now if a slot is free, else stays queued
    if (job->state == QLatin1String("failed")) {
        QJsonObject out = jobJson(*job);
        out.insert(QStringLiteral("action"), QStringLiteral("start"));
        return ToolResult::error(job->error, out);
    }

    QJsonObject out = jobJson(*job);
    out.insert(QStringLiteral("action"), QStringLiteral("start"));
    out.insert(QStringLiteral("dry_run"), false);
    if (!codecWarnings.isEmpty()) {
        out.insert(QStringLiteral("warnings"), codecWarnings);
    }
    out.insert(QStringLiteral("progress_source"),
               progressServerOwned() ? QStringLiteral("socket") : QStringLiteral("process_exit"));
    out.insert(QStringLiteral("max_concurrent"), maxConcurrentRenders());
    out.insert(QStringLiteral("hint"),
               job->state == QLatin1String("queued")
                   ? QStringLiteral("Queued at position %1 (priority %2); it starts automatically when a "
                                    "render slot frees. Poll render action \"status\"; cancel removes it "
                                    "from the queue. Snapshot was taken now, editing can continue.")
                         .arg(queuePosition(*job))
                         .arg(job->priority)
                   : QStringLiteral("Rendering in a separate process; editing can continue. Poll render "
                                    "action \"status\" with this job_id; completion includes ffprobe "
                                    "validation."));
    return ToolResult::ok(out);
}

ToolResult renderStatus(const QJsonObject &args)
{
    ToolResult error;
    auto job = findJob(args, error);
    if (!job) {
        return error;
    }
    QJsonObject out = jobJson(*job);
    out.insert(QStringLiteral("action"), QStringLiteral("status"));
    return ToolResult::ok(out);
}

ToolResult renderList(const QJsonObject &args)
{
    std::vector<std::shared_ptr<RenderJobState>> ordered;
    for (const auto &job : jobs()) {
        ordered.push_back(job);
    }
    auto rank = [](const QString &state) {
        if (state == QLatin1String("running") || state == QLatin1String("validating")) return 0;
        if (state == QLatin1String("queued")) return 1;
        return 2;
    };
    std::sort(ordered.begin(), ordered.end(), [&rank](const auto &a, const auto &b) {
        if (rank(a->state) != rank(b->state)) return rank(a->state) < rank(b->state);
        if (a->priority != b->priority) return a->priority > b->priority;
        return a->seq < b->seq;
    });
    // Bounded page by default (50, max 200) + offset: polling list must
    // not re-serialize the whole session history on every call.
    const int limit = qBound(1, args.value(QStringLiteral("limit")).toInt(50), 200);
    const int offset = qMax(0, args.value(QStringLiteral("offset")).toInt(0));
    QJsonArray list;
    int running = 0;
    int queued = 0;
    int seen = 0;
    for (const auto &job : ordered) {
        if (job->state == QLatin1String("running") || job->state == QLatin1String("validating")) ++running;
        if (job->state == QLatin1String("queued")) ++queued;
        if (seen++ < offset || list.size() >= limit) {
            continue;
        }
        list.append(jobJson(*job));
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("list"));
    out.insert(QStringLiteral("count"), list.size());
    out.insert(QStringLiteral("total"), int(ordered.size()));
    out.insert(QStringLiteral("offset"), offset);
    out.insert(QStringLiteral("jobs"), list);
    out.insert(QStringLiteral("max_concurrent"), maxConcurrentRenders());
    out.insert(QStringLiteral("running"), running);
    out.insert(QStringLiteral("queued"), queued);
    if (offset + list.size() < int(ordered.size())) {
        out.insert(QStringLiteral("truncated"), true);
        out.insert(QStringLiteral("next_offset"), offset + list.size());
    }
    return ToolResult::ok(out);
}

ToolResult renderCancel(const QJsonObject &args)
{
    ToolResult error;
    auto job = findJob(args, error);
    if (!job) {
        return error;
    }
    if (job->state == QLatin1String("completed") || job->state == QLatin1String("failed")
        || job->state == QLatin1String("cancelled")) {
        QJsonObject out = jobJson(*job);
        out.insert(QStringLiteral("action"), QStringLiteral("cancel"));
        out.insert(QStringLiteral("hint"), QStringLiteral("Job already finished; nothing to cancel."));
        return ToolResult::ok(out);
    }
    // Route through the generic registry so both views agree: it marks
    // the job cancelled and invokes our callback (requestCancel), which
    // aborts via socket and kills kdenlive_render. If the registry
    // already has it terminal (jobs-cancel raced us), request directly.
    QString registryError;
    if (!JobRegistry::instance().cancel(job->id, registryError)) {
        requestCancel(job);
    }
    QJsonObject out = jobJson(*job);
    out.insert(QStringLiteral("action"), QStringLiteral("cancel"));
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Cancel requested; poll render action \"status\" until state=cancelled. "
                              "A partial output file may remain — it is not validated as complete."));
    return ToolResult::ok(out);
}

ToolResult renderTool(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("presets")) {
        return renderPresets(args);
    }
    if (action == QLatin1String("preset_get")) {
        return renderPresetGet(args);
    }
    if (action == QLatin1String("preset_save")) {
        return renderPresetSave(args);
    }
    if (action == QLatin1String("preset_delete")) {
        return renderPresetDelete(args);
    }
    if (action == QLatin1String("start")) {
        return renderStart(args);
    }
    if (action == QLatin1String("status")) {
        return renderStatus(args);
    }
    if (action == QLatin1String("list")) {
        return renderList(args);
    }
    if (action == QLatin1String("cancel")) {
        return renderCancel(args);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown render action '%1'. Valid: presets, preset_get, preset_save, preset_delete, start, status, list, cancel.")
                          .arg(action));
}

} // namespace

void registerRenderTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("presets: list render presets (optional query). start: snapshot + "
                                             "async render, returns job_id. status/list: job progress. cancel: abort job. "
                                             "preset_get/preset_save/preset_delete: manage custom (user) presets."));
    action.insert(QStringLiteral("enum"),
                  QJsonArray{QStringLiteral("presets"), QStringLiteral("preset_get"), QStringLiteral("preset_save"),
                             QStringLiteral("preset_delete"), QStringLiteral("start"), QStringLiteral("status"),
                             QStringLiteral("list"), QStringLiteral("cancel")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("query"), prop(QStringLiteral("string"), QStringLiteral("Substring filter for presets.")));
    properties.insert(QStringLiteral("name"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Preset name (preset_get/preset_save/preset_delete).")));
    properties.insert(QStringLiteral("from_preset"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Clone this preset as the base for preset_save, then apply params/export.")));
    properties.insert(QStringLiteral("extension"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("File extension for preset_save, e.g. mp4/mkv/webm (default: from f/from_preset).")));
    properties.insert(QStringLiteral("group"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Preset group for preset_save (default custom; valid groups taught on error).")));
    properties.insert(QStringLiteral("replace"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("preset_save: overwrite an existing custom preset (default false; needs confirmation).")));
    properties.insert(QStringLiteral("preset"),
                      prop(QStringLiteral("string"), QStringLiteral("Exact preset name from action \"presets\". Mutually exclusive with format.")));
    QJsonObject format = prop(QStringLiteral("string"), QStringLiteral("Built-in format instead of a preset (default mp4)."));
    format.insert(QStringLiteral("enum"),
                  QJsonArray{QStringLiteral("mp4"), QStringLiteral("mkv"), QStringLiteral("webm"), QStringLiteral("mov"),
                             QStringLiteral("mp3"), QStringLiteral("wav")});
    properties.insert(QStringLiteral("format"), format);
    QJsonObject params = prop(QStringLiteral("object"),
                              QStringLiteral("Encoder param overrides (whitelisted keys like crf/vcodec/ab; "
                                             "target= and paths are refused)."));
    params.insert(QStringLiteral("additionalProperties"), true);
    properties.insert(QStringLiteral("params"), params);
    QJsonObject exportObj = prop(QStringLiteral("object"),
                                 QStringLiteral("Phase 13 GUI-parity export options: platform (youtube|youtube-4k|reels|tiktok|shorts|square), "
                                                "width, height, fps, video_codec, audio_codec, crf, video_bitrate, audio_bitrate, "
                                                "sample_rate, channels, channel_layout (mono|stereo|2.1|5.1|7.1), audio_quality (aq, excludes audio_bitrate), "
                                                "audio_enabled, video_enabled, audio_only, encoder_preset, gop, pix_fmt, alpha (true keeps transparency: WebM VP9 / ProRes 4444), two_pass, "
                                                "metadata{title,author,copyright,year,comment,genre,album,custom{}}, "
                                                "include_project_metadata, strip_metadata, include_timecode, "
                                                "hwaccel (none|auto|nvenc|vaapi|qsv|amf|videotoolbox), "
                                                "hw_decode (vaapi|nvdec|qsv|videotoolbox|d3d11va|none|true|false), gpu_effects, "
                                                "subtitles (burn|embed|none; embed is mkv-only). Overrides preset/format defaults."));
    exportObj.insert(QStringLiteral("additionalProperties"), true);
    properties.insert(QStringLiteral("export"), exportObj);
    properties.insert(QStringLiteral("two_pass"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Two-pass encoding (GUI checkbox): needs libx264/libx265/libvpx-vp9 + "
                                          "export.video_bitrate, no crf. Progress spans both passes; validation "
                                          "runs after pass 2. Same as export.two_pass.")));
    properties.insert(QStringLiteral("output_path"),
                      prop(QStringLiteral("string"), QStringLiteral("Output file inside write allowed-roots (start).")));
    QJsonObject from = prop(QStringLiteral("integer"), QStringLiteral("First frame to render (default 0)."));
    from.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("from_frame"), from);
    QJsonObject to = prop(QStringLiteral("integer"), QStringLiteral("Last frame to render, inclusive (default last)."));
    to.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("to_frame"), to);
    properties.insert(QStringLiteral("from_seconds"), prop(QStringLiteral("number"), QStringLiteral("Range start in seconds (alternative to from_frame/from_timecode/from_guide).")));
    properties.insert(QStringLiteral("to_seconds"), prop(QStringLiteral("number"), QStringLiteral("Range end in seconds, exclusive: renders [from,to).")));
    properties.insert(QStringLiteral("from_timecode"), prop(QStringLiteral("string"), QStringLiteral("Range start timecode SS|MM:SS|HH:MM:SS|HH:MM:SS:FF.")));
    properties.insert(QStringLiteral("to_timecode"), prop(QStringLiteral("string"), QStringLiteral("Range end timecode, inclusive frame.")));
    properties.insert(QStringLiteral("from_guide"), prop(QStringLiteral("string"), QStringLiteral("Guide comment or guide:<frame> bounding the range start.")));
    properties.insert(QStringLiteral("to_guide"), prop(QStringLiteral("string"), QStringLiteral("Guide bounding the range end (ranged guide renders through its end).")));
    properties.insert(QStringLiteral("guide_range"), prop(QStringLiteral("string"), QStringLiteral("Ranged guide whose span is the whole trecho.")));
    QJsonObject chaptersFormat = prop(QStringLiteral("string"), QStringLiteral("Write chapters from guides in range as a sidecar after validation: youtube|ffmpeg|json|none."));
    chaptersFormat.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("youtube"), QStringLiteral("ffmpeg"), QStringLiteral("json"), QStringLiteral("none")});
    properties.insert(QStringLiteral("chapters_format"), chaptersFormat);
    properties.insert(QStringLiteral("chapters_path"), prop(QStringLiteral("string"), QStringLiteral("Chapters sidecar path (default next to output).")));
    properties.insert(QStringLiteral("chapters_category"), prop(QStringLiteral("integer"), QStringLiteral("Guide category/type filter for chapters (-1 = all).")));
    properties.insert(QStringLiteral("proxy_render"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Render with low-quality proxy clips for a fast preview (default false = "
                                          "originals; true needs project proxy mode + generated proxies). Also "
                                          "accepted as export.proxy_render.")));
    properties.insert(QStringLiteral("overwrite"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Overwrite existing output (default false; true needs confirmation).")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from start (status/cancel).")));
    properties.insert(QStringLiteral("dry_run"), prop(QStringLiteral("boolean"), QStringLiteral("Plan start without rendering.")));
    QJsonObject priority = prop(QStringLiteral("integer"),
                                QStringLiteral("Queue priority -100..100 (default 0, higher first, FIFO within "
                                               "priority). Renders queue instead of all launching at once "
                                               "(MCPLIVE_MCP_RENDER_MAX_CONCURRENT, default 1)."));
    priority.insert(QStringLiteral("minimum"), -100);
    priority.insert(QStringLiteral("maximum"), 100);
    properties.insert(QStringLiteral("priority"), priority);
    QJsonObject limit = prop(QStringLiteral("integer"),
                             QStringLiteral("list only: max jobs to return (default 50, max 200; use offset to page)."));
    limit.insert(QStringLiteral("minimum"), 1);
    limit.insert(QStringLiteral("maximum"), 200);
    properties.insert(QStringLiteral("limit"), limit);
    QJsonObject offsetProp = prop(QStringLiteral("integer"), QStringLiteral("list only: page offset (default 0)."));
    offsetProp.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("offset"), offsetProp);
    properties.insert(QStringLiteral("confirm_token"),
                      prop(QStringLiteral("string"), QStringLiteral("Single-use token from a confirmation_required response.")));
    properties.insert(QStringLiteral("expected_revision"),
                      prop(QStringLiteral("integer"), QStringLiteral("Accepted for consistency; render snapshots current state.")));

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    schema.insert(QStringLiteral("additionalProperties"), false);

    ToolDef def;
    def.name = QStringLiteral("render");
    def.title = QStringLiteral("Render timeline");
    def.description = QStringLiteral("Async render of the open timeline: presets list, start (immutable snapshot, "
                                     "separate kdenlive_render process, returns job_id immediately), status with "
                                     "progress and post-render ffprobe validation, list, cancel. Output must be inside "
                                     "write allowed-roots; overwrite=false by default and overwriting needs confirmation; "
                                     "preset params are whitelist-validated (no target= redirection).");
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), true);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("render"), args, error)) { auditLog(QStringLiteral("render"), args, false); return error; }
        ToolResult result = renderTool(args);
        auditLog(QStringLiteral("render"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
