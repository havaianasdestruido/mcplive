/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "render_tools.h"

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

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMap>
#include <QMetaObject>
#include <QThread>
#include <QProcess>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QUuid>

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
    QString error;
    QJsonObject validation; // ffprobe result once finished
    QDateTime startedAt;
    QDateTime finishedAt;
    bool cancelRequested = false;
    int lastMirroredProgress = -1; // throttle JobRegistry notifications
    QProcess *process = nullptr;   // kdenlive_render child, GUI thread
    QLocalSocket *socket = nullptr; // progress socket, when we own the server
};

QMap<QString, std::shared_ptr<RenderJobState>> &jobs()
{
    static QMap<QString, std::shared_ptr<RenderJobState>> registry;
    return registry;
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
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    if (!job.validation.isEmpty()) {
        out.insert(QStringLiteral("validation"), job.validation);
    }
    out.insert(QStringLiteral("started_at"), job.startedAt.toString(Qt::ISODate));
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
    if (job->socket && job->socket->state() == QLocalSocket::ConnectedState) {
        job->socket->write("abort");
        job->socket->flush();
    }
    if (job->process) {
        job->process->kill(); // finished handler settles state=cancelled
    } else {
        job->state = QStringLiteral("cancelled");
        job->finishedAt = QDateTime::currentDateTimeUtc();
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
    auto &registry = JobRegistry::instance();
    if (job->state == QLatin1String("completed")) {
        registry.complete(job->id, jobJson(*job), QStringLiteral("render complete and validated"));
    } else if (job->state == QLatin1String("failed")) {
        registry.fail(job->id, job->error, jobJson(*job));
    } else if (job->state == QLatin1String("cancelled")) {
        QString ignored;
        registry.cancel(job->id, ignored); // no-op if jobs-cancel got here first
    }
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
    for (const auto &candidate : jobs()) {
        if (candidate->outputPath == url) {
            job = candidate;
            break;
        }
    }
    if (json.contains(QStringLiteral("setRenderingProgress"))) {
        const QJsonObject obj = json.value(QStringLiteral("setRenderingProgress")).toObject();
        if (!job) {
            for (const auto &candidate : jobs()) {
                if (candidate->outputPath == obj.value(QStringLiteral("url")).toString()) {
                    job = candidate;
                    break;
                }
            }
        }
        if (job) {
            job->socket = socket;
            job->progress = qBound(0, obj.value(QStringLiteral("progress")).toInt(), 100);
            job->frame = obj.value(QStringLiteral("frame")).toInt();
            job->totalFrames = obj.value(QStringLiteral("totalFrames")).toInt();
            if (job->state == QLatin1String("queued")) {
                job->state = QStringLiteral("running");
            }
            mirrorProgress(job);
        }
    }
    if (json.contains(QStringLiteral("setRenderingFinished")) && job) {
        const QJsonObject obj = json.value(QStringLiteral("setRenderingFinished")).toObject();
        const int status = obj.value(QStringLiteral("status")).toInt();
        if (status != 0 && job->error.isEmpty()) {
            job->error = obj.value(QStringLiteral("error")).toString();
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
            // Messages are indented JSON objects ending with "\n}\n"
            // (same framing as RenderServer::takeMessages).
            const QByteArray end("\n}\n");
            int ix = buffer->indexOf(end);
            while (ix >= 0) {
                const QByteArray message = buffer->left(ix + end.size());
                buffer->remove(0, ix + end.size());
                const QJsonObject json = QJsonDocument::fromJson(message).object();
                if (!json.isEmpty()) {
                    handleProgressJson(json, socket);
                }
                ix = buffer->indexOf(end);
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
    QObject::connect(probe, &QProcess::finished, probe,
                     [job, probe](int exitCode, QProcess::ExitStatus exitStatus) {
                         QJsonObject validation;
                         const QFileInfo info(job->outputPath);
                         validation.insert(QStringLiteral("file_exists"), info.exists());
                         validation.insert(QStringLiteral("file_size"), double(info.size()));
                         bool ok = info.exists() && info.size() > 0;
                         if (exitStatus == QProcess::NormalExit && exitCode == 0) {
                             const QJsonObject root = QJsonDocument::fromJson(probe->readAllStandardOutput()).object();
                             const QJsonArray streams = root.value(QStringLiteral("streams")).toArray();
                             validation.insert(QStringLiteral("stream_count"), streams.size());
                             ok = ok && !streams.isEmpty();
                             for (const QJsonValue &value : streams) {
                                 const QJsonObject stream = value.toObject();
                                 if (stream.value(QStringLiteral("codec_type")).toString() == QLatin1String("video")) {
                                     validation.insert(QStringLiteral("width"), stream.value(QStringLiteral("width")).toInt());
                                     validation.insert(QStringLiteral("height"), stream.value(QStringLiteral("height")).toInt());
                                     validation.insert(QStringLiteral("video_codec"),
                                                       stream.value(QStringLiteral("codec_name")).toString());
                                     break;
                                 }
                             }
                             const double duration = root.value(QStringLiteral("format"))
                                                         .toObject()
                                                         .value(QStringLiteral("duration"))
                                                         .toString()
                                                         .toDouble();
                             validation.insert(QStringLiteral("duration_seconds"), duration);
                             ok = ok && duration > 0;
                         } else {
                             validation.insert(QStringLiteral("ffprobe_error"),
                                               QString::fromUtf8(probe->readAllStandardError()).left(500));
                             ok = false;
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
        mirrorFinish(job);
        probe->deleteLater();
    }
}

// ------------------------------------------------------- preset / params safety
// Presets are untrusted input (PLAN §8): a param like target= would
// redirect the output file. Whitelist keys and value shapes for both
// preset params (checked before use) and caller-supplied params.

bool paramKeyAllowed(const QString &key)
{
    static const QStringList allowed = {
        QStringLiteral("f"),       QStringLiteral("vcodec"),  QStringLiteral("acodec"), QStringLiteral("crf"),
        QStringLiteral("vb"),      QStringLiteral("ab"),      QStringLiteral("aq"),     QStringLiteral("qscale"),
        QStringLiteral("g"),       QStringLiteral("preset"),  QStringLiteral("movflags"), QStringLiteral("pix_fmt"),
        QStringLiteral("width"),   QStringLiteral("height"),  QStringLiteral("r"),      QStringLiteral("ar"),
        QStringLiteral("ac"),      QStringLiteral("threads"), QStringLiteral("qcomp"),  QStringLiteral("bf"),
        QStringLiteral("subq"),    QStringLiteral("cmp"),     QStringLiteral("trellis"), QStringLiteral("properties"),
        QStringLiteral("vpre"),    QStringLiteral("real_time"), QStringLiteral("quality"), QStringLiteral("x265-params"),
    };
    return allowed.contains(key);
}

bool paramValueSafe(const QString &value)
{
    // No paths, no shell/MLT separators, no placeholders left unresolved.
    static const QRegularExpression safe(QStringLiteral("^[A-Za-z0-9_+.:=-]+$"));
    return !value.isEmpty() && value.size() <= 128 && safe.match(value).hasMatch() && !value.contains(QLatin1Char('%'));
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
        if (!paramValueSafe(it.value())) {
            return codedError(QStringLiteral("unsafe_preset_param"),
                              QStringLiteral("Refusing %1: value of '%2' ('%3') is not a plain encoder token. "
                                             "Paths, separators and %placeholders are rejected.")
                                  .arg(origin, it.key(), it.value()));
        }
    }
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
            entry.insert(QStringLiteral("valid"), model->isValid());
            entry.insert(QStringLiteral("note"), model->note());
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

ToolResult renderStart(const QJsonObject &args)
{
    if (!pCore || !pCore->currentDoc()) {
        return codedError(QStringLiteral("no_project"),
                          QStringLiteral("No project is open, so there is nothing to render. Open or create one "
                                         "first (project tool), build the timeline, then render action \"start\"."));
    }
    const QString outputPath = args.value(QStringLiteral("output_path")).toString().trimmed();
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
    if (!outputInfo.absoluteDir().exists()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Output directory '%1' does not exist. Create it or pick another "
                                         "\"output_path\" and retry.")
                              .arg(outputInfo.absolutePath()));
    }
    const bool overwrite = args.value(QStringLiteral("overwrite")).toBool(false);
    if (outputInfo.exists() && !overwrite) {
        return codedError(QStringLiteral("output_exists"),
                          QStringLiteral("'%1' already exists and overwrite=false (the default). Pick another "
                                         "\"output_path\", or repeat with overwrite=true — that is destructive and "
                                         "will require confirmation (confirm_token/elicitation).")
                              .arg(outputPath));
    }
    if (outputInfo.exists() && overwrite
        && args.value(QStringLiteral("confirm_token")).toString().isEmpty() && !elicitationConfirmedForCurrentCall()) {
        // Defense in depth: the permission gate should already have run
        // the confirm flow (main agent marks render+overwrite destructive).
        return codedError(QStringLiteral("confirmation_required"),
                          QStringLiteral("Overwriting '%1' needs confirmation. Repeat the identical call and "
                                         "approve the confirmation / pass the issued confirm_token.")
                              .arg(outputPath));
    }
    for (const auto &job : jobs()) {
        if (job->outputPath == outputInfo.absoluteFilePath()
            && (job->state == QLatin1String("running") || job->state == QLatin1String("queued")
                || job->state == QLatin1String("validating"))) {
            return codedError(QStringLiteral("already_running"),
                              QStringLiteral("Job %1 is already rendering to '%2'. Wait for it (render action "
                                             "\"status\"), cancel it, or pick another output_path.")
                                  .arg(job->id, outputPath));
        }
    }

    // Preset or explicit format+params, never both ambiguous.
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
        if (!model || !model->isValid()) {
            return codedError(QStringLiteral("invalid_preset"),
                              QStringLiteral("Preset '%1' exists but is not valid (%2). Pick another preset.")
                                  .arg(presetName, model ? model->error() : QStringLiteral("no model")));
        }
        params = model->params();
        presetLabel = presetName;
    } else {
        auto makeParams = [](std::initializer_list<std::pair<QString, QString>> entries) {
            RenderPresetParams built;
            for (const auto &entry : entries) {
                built.insert(entry.first, entry.second);
            }
            return built;
        };
        const QMap<QString, RenderPresetParams> formats = {
            {QStringLiteral("mp4"),
             makeParams({{QStringLiteral("f"), QStringLiteral("mp4")},
                         {QStringLiteral("vcodec"), QStringLiteral("libx264")},
                         {QStringLiteral("crf"), QStringLiteral("23")},
                         {QStringLiteral("acodec"), QStringLiteral("aac")},
                         {QStringLiteral("ab"), QStringLiteral("160k")},
                         {QStringLiteral("movflags"), QStringLiteral("+faststart")}})},
            {QStringLiteral("mkv"),
             makeParams({{QStringLiteral("f"), QStringLiteral("matroska")},
                         {QStringLiteral("vcodec"), QStringLiteral("libx264")},
                         {QStringLiteral("crf"), QStringLiteral("23")},
                         {QStringLiteral("acodec"), QStringLiteral("aac")},
                         {QStringLiteral("ab"), QStringLiteral("160k")}})},
            {QStringLiteral("webm"),
             makeParams({{QStringLiteral("f"), QStringLiteral("webm")},
                         {QStringLiteral("vcodec"), QStringLiteral("libvpx-vp9")},
                         {QStringLiteral("crf"), QStringLiteral("30")},
                         {QStringLiteral("acodec"), QStringLiteral("libopus")}})},
            {QStringLiteral("mov"),
             makeParams({{QStringLiteral("f"), QStringLiteral("mov")},
                         {QStringLiteral("vcodec"), QStringLiteral("libx264")},
                         {QStringLiteral("crf"), QStringLiteral("18")},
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
    const QJsonObject overrides = args.value(QStringLiteral("params")).toObject();
    for (auto it = overrides.constBegin(); it != overrides.constEnd(); ++it) {
        if (!it.value().isString() && !it.value().isDouble()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"params.%1\" must be a string or number encoder token.").arg(it.key()));
        }
        params.insert(it.key(), it.value().isString() ? it.value().toString() : QString::number(it.value().toDouble()));
    }
    if (ToolResult check = validateParams(params, QStringLiteral("render params")); check.isError) {
        return check;
    }

    const int duration = pCore->projectDuration();
    int from = args.contains(QStringLiteral("from_frame")) ? args.value(QStringLiteral("from_frame")).toInt() : 0;
    int to = args.contains(QStringLiteral("to_frame")) ? args.value(QStringLiteral("to_frame")).toInt() : duration - 1;
    if (duration <= 0) {
        return codedError(QStringLiteral("empty_project"),
                          QStringLiteral("The timeline is empty (duration 0 frames). Insert clips first "
                                         "(clip_insert / edit_workflow rough_cut), then render."));
    }
    if (from < 0 || to < from || to >= duration) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Invalid range from_frame=%1 to_frame=%2: valid frames are 0..%3 and "
                                         "from_frame <= to_frame (omit both for the full timeline).")
                              .arg(from)
                              .arg(to)
                              .arg(duration - 1));
    }

    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool(false);
    if (dryRun) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("start"));
        out.insert(QStringLiteral("dry_run"), true);
        out.insert(QStringLiteral("output_path"), outputInfo.absoluteFilePath());
        out.insert(QStringLiteral("preset"), presetLabel);
        out.insert(QStringLiteral("from_frame"), from);
        out.insert(QStringLiteral("to_frame"), to);
        out.insert(QStringLiteral("total_frames"), to - from + 1);
        out.insert(QStringLiteral("overwrite"), overwrite);
        QJsonObject paramJson;
        for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
            paramJson.insert(it.key(), it.value());
        }
        out.insert(QStringLiteral("params"), paramJson);
        out.insert(QStringLiteral("hint"), QStringLiteral("Dry run: nothing rendered. Repeat without dry_run to start."));
        return ToolResult::ok(out);
    }

    // Immutable snapshot: RenderRequest serializes the current project
    // into a temp .mlt playlist; later edits do not affect this job.
    RenderRequest request;
    request.setOutputFile(outputInfo.absoluteFilePath());
    request.setPresetParams(params);
    request.setBounds(from, to);
    const std::vector<RenderRequest::RenderJob> renderJobs = request.process();
    if (renderJobs.empty() || !request.errorMessages().isEmpty()) {
        return codedError(QStringLiteral("snapshot_failed"),
                          QStringLiteral("Could not snapshot the project for rendering: %1. Check the timeline "
                                         "is valid (qc_report) and retry.")
                              .arg(request.errorMessages().join(QStringLiteral("; "))));
    }
    const RenderRequest::RenderJob &renderJob = renderJobs.front();

    auto job = std::make_shared<RenderJobState>();
    job->outputPath = outputInfo.absoluteFilePath();
    job->playlistPath = renderJob.playlistPath;
    job->preset = presetLabel;
    job->totalFrames = to - from + 1;
    job->startedAt = QDateTime::currentDateTimeUtc();
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("output_path"), job->outputPath);
        detail.insert(QStringLiteral("preset"), job->preset);
        detail.insert(QStringLiteral("total_frames"), job->totalFrames);
        detail.insert(QStringLiteral("snapshot_playlist"), job->playlistPath);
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

    ensureProgressServer();
    auto *process = new QProcess();
    job->process = process;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    if (!KdenliveSettings::hwDecoding().isEmpty()) {
        env.insert(QLatin1String("MLT_AVFORMAT_HWACCEL"), KdenliveSettings::hwDecoding());
    }
    process->setProcessEnvironment(env);
    QString renderer = KdenliveSettings::kdenliverendererpath();
    if (renderer.isEmpty() || !QFileInfo::exists(renderer)) {
        // Headless: the GUI normally fills this setting. Fall back to the
        // sibling binary, then PATH.
        const QString sibling = QCoreApplication::applicationDirPath() + QStringLiteral("/kdenlive_render");
        renderer = QFileInfo::exists(sibling) ? sibling : QStandardPaths::findExecutable(QStringLiteral("kdenlive_render"));
    }
    process->setProgram(renderer);
    process->setArguments(RenderRequest::argsByJob(renderJob));
    QObject::connect(process, &QProcess::finished, process,
                     [job, process](int exitCode, QProcess::ExitStatus exitStatus) {
                         job->process = nullptr;
                         if (job->cancelRequested) {
                             job->state = QStringLiteral("cancelled");
                             job->finishedAt = QDateTime::currentDateTimeUtc();
                         } else if (exitStatus != QProcess::NormalExit || exitCode != 0) {
                             job->state = QStringLiteral("failed");
                             job->finishedAt = QDateTime::currentDateTimeUtc();
                             job->error = QStringLiteral("kdenlive_render exited with code %1. %2")
                                              .arg(exitCode)
                                              .arg(QString::fromUtf8(process->readAllStandardError()).left(500));
                             // Still validate: a partial file must not look done.
                             QJsonObject validation;
                             validation.insert(QStringLiteral("ok"), false);
                             validation.insert(QStringLiteral("file_exists"), QFileInfo::exists(job->outputPath));
                             job->validation = validation;
                         } else {
                             validateOutput(job);
                         }
                         if (job->state != QLatin1String("validating")) {
                             mirrorFinish(job);
                         }
                         process->deleteLater();
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job, process](QProcess::ProcessError) {
        if (!job->cancelRequested
            && (job->state == QLatin1String("queued") || job->state == QLatin1String("running"))) {
            job->state = QStringLiteral("failed");
            job->finishedAt = QDateTime::currentDateTimeUtc();
            job->error = QStringLiteral("Could not run kdenlive_render (%1): %2. Check the installation / "
                                        "KdenliveSettings renderer path.")
                             .arg(process->program(), process->errorString());
            mirrorFinish(job);
        }
    });
    job->state = QStringLiteral("running");
    JobRegistry::instance().markRunning(job->id, QStringLiteral("rendering to %1").arg(job->outputPath));
    process->start();
    if (!process->waitForStarted(5000)) {
        job->state = QStringLiteral("failed");
        job->finishedAt = QDateTime::currentDateTimeUtc();
        job->error = QStringLiteral("kdenlive_render did not start (%1): %2")
                         .arg(process->program(), process->errorString());
        mirrorFinish(job);
        QJsonObject out = jobJson(*job);
        out.insert(QStringLiteral("action"), QStringLiteral("start"));
        return ToolResult::error(job->error, out);
    }

    QJsonObject out = jobJson(*job);
    out.insert(QStringLiteral("action"), QStringLiteral("start"));
    out.insert(QStringLiteral("dry_run"), false);
    out.insert(QStringLiteral("progress_source"),
               progressServerOwned() ? QStringLiteral("socket") : QStringLiteral("process_exit"));
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Rendering in a separate process; editing can continue. Poll render action "
                              "\"status\" with this job_id; completion includes ffprobe validation."));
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

ToolResult renderList(const QJsonObject &)
{
    QJsonArray list;
    for (const auto &job : jobs()) {
        list.append(jobJson(*job));
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("list"));
    out.insert(QStringLiteral("count"), list.size());
    out.insert(QStringLiteral("jobs"), list);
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
                      QStringLiteral("Unknown render action '%1'. Valid: presets, start, status, list, cancel.")
                          .arg(action));
}

} // namespace

void registerRenderTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("presets: list render presets (optional query). start: snapshot + "
                                             "async render, returns job_id. status/list: job progress. cancel: abort job."));
    action.insert(QStringLiteral("enum"),
                  QJsonArray{QStringLiteral("presets"), QStringLiteral("start"), QStringLiteral("status"),
                             QStringLiteral("list"), QStringLiteral("cancel")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("query"), prop(QStringLiteral("string"), QStringLiteral("Substring filter for presets.")));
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
    properties.insert(QStringLiteral("output_path"),
                      prop(QStringLiteral("string"), QStringLiteral("Output file inside write allowed-roots (start).")));
    QJsonObject from = prop(QStringLiteral("integer"), QStringLiteral("First frame to render (default 0)."));
    from.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("from_frame"), from);
    QJsonObject to = prop(QStringLiteral("integer"), QStringLiteral("Last frame to render, inclusive (default last)."));
    to.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("to_frame"), to);
    properties.insert(QStringLiteral("overwrite"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Overwrite existing output (default false; true needs confirmation).")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from start (status/cancel).")));
    properties.insert(QStringLiteral("dry_run"), prop(QStringLiteral("boolean"), QStringLiteral("Plan start without rendering.")));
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
