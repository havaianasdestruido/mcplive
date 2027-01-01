/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_colorize_tools.h"

#include "mcp/tools/ai_contract.h"

#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "kdenlivesettings.h"
#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "profiles/profilemodel.hpp"
#include "undohelper.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QMetaObject>
#include <QObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// Child processes (ffmpeg, python backends, third-party CLIs) must not
// inherit MCP/cloud API keys or interpreter/loader hijack variables.
// Everything else (PATH, HOME, CUDA_*, HF_HOME, ...) passes through.
QProcessEnvironment scrubbedChildEnvironment()
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const QString &key : env.keys()) {
        if ((key.startsWith(QLatin1String("MCPLIVE_")) && key.contains(QLatin1String("API_KEY")))
            || key == QLatin1String("OPENAI_API_KEY")) {
            env.remove(key);
        }
    }
    env.remove(QStringLiteral("PYTHONPATH"));
    env.remove(QStringLiteral("PYTHONHOME"));
    env.remove(QStringLiteral("LD_PRELOAD"));
    env.remove(QStringLiteral("DYLD_INSERT_LIBRARIES"));
    return env;
}

// ---------------------------------------------------------------- helpers

constexpr int kProbeTimeoutMs = 60000;
constexpr int kExtractTimeoutMs = 1800000;   // 30 min frame extraction
constexpr int kColorizeTimeoutMs = 14400000; // model: 4 h ceiling
constexpr int kEncodeTimeoutMs = 3600000;    // 1 h encode
constexpr int kMaxFrames = 36000;            // PNG sequence on disk; trim longer clips
constexpr int kMaxJobsKept = 32;

ToolResult codedError(const QString &code, const QString &message, QJsonObject extra = {})
{
    extra.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, extra);
}

QString normalizeUuidString(QString value)
{
    value = value.trimmed();
    if (value.startsWith(QLatin1Char('{')) && value.endsWith(QLatin1Char('}'))) {
        value = value.mid(1, value.size() - 2);
    }
    return value.toLower();
}

struct Fps {
    int num = 25;
    int den = 1;
    double value() const { return den > 0 ? double(num) / double(den) : 25.0; }
    int frames(double seconds) const { return int(std::llround(seconds * value())); }
    QJsonObject json() const
    {
        QJsonObject fps;
        fps.insert(QStringLiteral("num"), num);
        fps.insert(QStringLiteral("den"), den);
        return fps;
    }
};

Fps projectFps()
{
    Fps fps;
    if (pCore) {
        const std::unique_ptr<ProfileModel> &profile = pCore->getCurrentProfile();
        if (profile && profile->frame_rate_num() > 0 && profile->frame_rate_den() > 0) {
            fps.num = profile->frame_rate_num();
            fps.den = profile->frame_rate_den();
        }
    }
    return fps;
}

QString ffmpegProgram()
{
    const QString configured = KdenliveSettings::ffmpegpath();
    if (!configured.isEmpty() && QFileInfo::exists(configured)) {
        return configured;
    }
    return QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
}

QString ffprobeProgram()
{
    // ffprobe ships next to ffmpeg; prefer that sibling over PATH so the
    // pair stays consistent when Kdenlive points at a custom ffmpeg.
    const QString ffmpeg = ffmpegProgram();
    if (!ffmpeg.isEmpty()) {
        const QString sibling = QFileInfo(ffmpeg).absoluteDir().absoluteFilePath(QStringLiteral("ffprobe"));
        if (QFileInfo::exists(sibling)) {
            return sibling;
        }
    }
    return QStandardPaths::findExecutable(QStringLiteral("ffprobe"));
}

// ------------------------------------------------------------- source clip

struct Source {
    QString path;
    QString binId;
    ToolResult error;
    bool ok = false;
};

// Exactly one of bin_id / path; path respects allowed roots for reading
// (same gate and messages as transcribe / media_analyze).
Source resolveSource(const QJsonObject &args)
{
    Source source;
    const QString binId = args.value(QStringLiteral("bin_id")).toString().trimmed();
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    if (!binId.isEmpty() && !path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("Pass either \"bin_id\" or \"path\" for ai_colorize start, not both."));
        return source;
    }
    if (binId.isEmpty() && path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("ai_colorize start needs \"bin_id\" (bin:<uuid> from bin_list) or \"path\" (video file inside the allowed roots)."));
        return source;
    }
    if (!path.isEmpty()) {
        if (!pathAllowed(path, false)) {
            QJsonObject extra;
            extra.insert(QStringLiteral("path"), path);
            source.error = codedError(QStringLiteral("path_not_allowed"),
                                      QStringLiteral("Path '%1' (argument \"path\") is outside the allowed roots for reading. Use a path under an allowed root "
                                                     "(MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.")
                                          .arg(path),
                                      extra);
            return source;
        }
        if (!QFileInfo::exists(path)) {
            source.error = codedError(QStringLiteral("not_found"),
                                      QStringLiteral("Media file not found: %1. Check the path (media_probe can verify a file) and retry.").arg(path));
            return source;
        }
        source.path = QFileInfo(path).absoluteFilePath();
        source.ok = true;
        return source;
    }
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    if (!model) {
        source.error = codedError(QStringLiteral("no_project"),
                                  QStringLiteral("No project is open, so bin_id cannot resolve. Open a project first (project tool action \"open\"/\"new\"), "
                                                 "or pass \"path\" instead."));
        return source;
    }
    const QString bare = binId.startsWith(QLatin1String("bin:")) ? binId.mid(4) : binId;
    std::shared_ptr<ProjectClip> clip = model->getClipByBinID(bare);
    if (!clip) {
        const QString wanted = normalizeUuidString(bare);
        for (const QString &id : model->getAllClipIds()) {
            auto candidate = model->getClipByBinID(id);
            if (candidate && normalizeUuidString(candidate->getControlUuid()) == wanted) {
                clip = candidate;
                break;
            }
        }
    }
    if (!clip) {
        source.error = codedError(QStringLiteral("stale_id"),
                                  QStringLiteral("No bin clip with id '%1' exists in the open project. Call bin_list to get current bin:<uuid> ids; ids from "
                                                 "another project do not carry over.")
                                      .arg(binId));
        return source;
    }
    source.path = clip->url();
    const QString controlUuid = normalizeUuidString(clip->getControlUuid());
    source.binId = QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
    if (source.path.isEmpty() || !QFileInfo::exists(source.path)) {
        source.error = codedError(QStringLiteral("missing_media"),
                                  QStringLiteral("Bin clip %1 source file is missing on disk (%2). Relink it first (media_relink), then colorize.")
                                      .arg(source.binId, source.path));
        return source;
    }
    source.ok = true;
    return source;
}

// --------------------------------------------------------------- backends
//
// Neither model ships with Kdenlive, so detection is explicit and
// honest: a backend is "available" only when its checkout (marker file),
// a Python interpreter and (DeOldify) its weights are actually on disk.
// Python dependencies (torch, cv2 / fastai) are NOT probed here --
// importing torch from the GUI thread would stall the editor; if they
// are missing the job fails with the interpreter's own log tail.
// Locations, first hit wins:
//   DDColor:  $MCPLIVE_DDCOLOR_HOME, ~/DDColor, ~/ddcolor,
//             <GenericData>/mcplive/DDColor   (marker: scripts/infer.py)
//   DeOldify: $MCPLIVE_DEOLDIFY_HOME, ~/DeOldify, ~/deoldify,
//             <GenericData>/mcplive/DeOldify  (marker: deoldify/visualize.py)
//   Python:   $MCPLIVE_<BACKEND>_PYTHON, <home>/.venv, <home>/venv,
//             python3/python on PATH.

struct Backend {
    QString id; // ddcolor | deoldify
    bool available = false;
    QString detail; // why available / what is missing
    QString home;
    QString python;
    QStringList models; // model names usable with "model"
};

QString envValue(const char *name)
{
    return QString::fromUtf8(qgetenv(name)).trimmed();
}

QString findHome(const char *envName, const QStringList &candidates, const QString &marker)
{
    QStringList all;
    const QString fromEnv = envValue(envName);
    if (!fromEnv.isEmpty()) {
        all.append(fromEnv);
    }
    all += candidates;
    for (const QString &candidate : all) {
        if (!candidate.isEmpty() && QFileInfo::exists(QDir(candidate).absoluteFilePath(marker))) {
            return QFileInfo(candidate).absoluteFilePath();
        }
    }
    return QString();
}

QString findPython(const char *envName, const QString &home)
{
    const QString fromEnv = envValue(envName);
    if (!fromEnv.isEmpty()) {
        if (QFileInfo::exists(fromEnv)) {
            return QFileInfo(fromEnv).absoluteFilePath();
        }
        const QString onPath = QStandardPaths::findExecutable(fromEnv);
        if (!onPath.isEmpty()) {
            return onPath;
        }
    }
    if (!home.isEmpty()) {
        const QStringList venvPythons = {QStringLiteral(".venv/bin/python"), QStringLiteral("venv/bin/python"),
                                         QStringLiteral(".venv/Scripts/python.exe"), QStringLiteral("venv/Scripts/python.exe")};
        for (const QString &relative : venvPythons) {
            const QString candidate = QDir(home).absoluteFilePath(relative);
            if (QFileInfo::exists(candidate)) {
                return candidate;
            }
        }
    }
    QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
    if (python.isEmpty()) {
        python = QStandardPaths::findExecutable(QStringLiteral("python"));
    }
    return python;
}

QString genericDataHome(const QString &name)
{
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    return base.isEmpty() ? QString() : QDir(base).absoluteFilePath(QString(QLatin1String("mcplive/") + name));
}

std::vector<Backend> detectBackends()
{
    std::vector<Backend> out;
    {
        Backend b;
        b.id = QStringLiteral("ddcolor");
        b.home = findHome("MCPLIVE_DDCOLOR_HOME",
                          {QDir::home().absoluteFilePath(QStringLiteral("DDColor")), QDir::home().absoluteFilePath(QStringLiteral("ddcolor")),
                           genericDataHome(QStringLiteral("DDColor"))},
                          QStringLiteral("scripts/infer.py"));
        b.python = findPython("MCPLIVE_DDCOLOR_PYTHON", b.home);
        b.models = {QStringLiteral("ddcolor_modelscope"), QStringLiteral("ddcolor_paper"), QStringLiteral("ddcolor_artistic"),
                    QStringLiteral("ddcolor_paper_tiny")};
        const QString envModel = envValue("MCPLIVE_DDCOLOR_MODEL");
        if (b.home.isEmpty()) {
            b.detail = QStringLiteral("DDColor checkout not found (looked in $MCPLIVE_DDCOLOR_HOME, ~/DDColor, ~/ddcolor, %1; marker scripts/infer.py)")
                           .arg(genericDataHome(QStringLiteral("DDColor")));
        } else if (b.python.isEmpty()) {
            b.detail = QStringLiteral("checkout at %1 but no Python found (set MCPLIVE_DDCOLOR_PYTHON or create %1/.venv)").arg(b.home);
        } else {
            b.available = true;
            b.detail = QStringLiteral("checkout %1, python %2; model names download weights on first use unless \"model\"/MCPLIVE_DDCOLOR_MODEL "
                                      "points at a local checkpoint%3; torch/cv2 in that python are not probed")
                           .arg(b.home, b.python,
                                QFileInfo::exists(envModel) ? QStringLiteral(" (local checkpoint: %1)").arg(envModel) : QString());
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("deoldify");
        b.home = findHome("MCPLIVE_DEOLDIFY_HOME",
                          {QDir::home().absoluteFilePath(QStringLiteral("DeOldify")), QDir::home().absoluteFilePath(QStringLiteral("deoldify")),
                           genericDataHome(QStringLiteral("DeOldify"))},
                          QStringLiteral("deoldify/visualize.py"));
        b.python = findPython("MCPLIVE_DEOLDIFY_PYTHON", b.home);
        QStringList weights;
        if (!b.home.isEmpty()) {
            const QMap<QString, QString> known = {{QStringLiteral("artistic"), QStringLiteral("models/ColorizeArtistic_gen.pth")},
                                                  {QStringLiteral("stable"), QStringLiteral("models/ColorizeStable_gen.pth")},
                                                  {QStringLiteral("video"), QStringLiteral("models/ColorizeVideo_gen.pth")}};
            for (auto it = known.constBegin(); it != known.constEnd(); ++it) {
                if (QFileInfo::exists(QDir(b.home).absoluteFilePath(it.value()))) {
                    weights.append(it.key());
                    // Frame-by-frame uses the image colorizer; the video
                    // weights alone cannot drive it.
                    if (it.key() != QLatin1String("video")) {
                        b.models.append(it.key());
                    }
                }
            }
        }
        if (b.home.isEmpty()) {
            b.detail = QStringLiteral("DeOldify checkout not found (looked in $MCPLIVE_DEOLDIFY_HOME, ~/DeOldify, ~/deoldify, %1; marker deoldify/visualize.py)")
                           .arg(genericDataHome(QStringLiteral("DeOldify")));
        } else if (b.python.isEmpty()) {
            b.detail = QStringLiteral("checkout at %1 but no Python found (set MCPLIVE_DEOLDIFY_PYTHON or create %1/.venv)").arg(b.home);
        } else if (b.models.isEmpty()) {
            b.detail = QStringLiteral("checkout at %1 but no usable weights: put ColorizeArtistic_gen.pth and/or ColorizeStable_gen.pth in %1/models "
                                      "(found: %2)")
                           .arg(b.home, weights.isEmpty() ? QStringLiteral("none") : weights.join(QStringLiteral(", ")));
        } else {
            b.available = true;
            b.detail = QStringLiteral("checkout %1, python %2, weights: %3; torch/fastai in that python are not probed")
                           .arg(b.home, b.python, weights.join(QStringLiteral(", ")));
        }
        out.push_back(b);
    }
    return out;
}

QJsonArray backendsJson(const std::vector<Backend> &backends)
{
    QJsonArray array;
    for (const Backend &b : backends) {
        QJsonObject entry;
        entry.insert(QStringLiteral("backend"), b.id);
        entry.insert(QStringLiteral("available"), b.available);
        entry.insert(QStringLiteral("detail"), b.detail);
        if (!b.home.isEmpty()) {
            entry.insert(QStringLiteral("home"), b.home);
        }
        if (!b.python.isEmpty()) {
            entry.insert(QStringLiteral("python"), b.python);
        }
        if (!b.models.isEmpty()) {
            entry.insert(QStringLiteral("models"), QJsonArray::fromStringList(b.models));
        }
        array.append(entry);
    }
    return array;
}

QString noBackendMessage()
{
    return QStringLiteral("No colorization backend is installed, so nothing was colorized. Options: (1) DDColor: clone piddnad/DDColor to ~/DDColor "
                          "(or set MCPLIVE_DDCOLOR_HOME), install its Python deps (torch, opencv) in that checkout's .venv or set MCPLIVE_DDCOLOR_PYTHON; "
                          "weights download on first use, or point \"model\"/MCPLIVE_DDCOLOR_MODEL at a local checkpoint. "
                          "(2) DeOldify: clone jantic/DeOldify to ~/DeOldify (or set MCPLIVE_DEOLDIFY_HOME), install its deps (torch, fastai) and put "
                          "ColorizeArtistic_gen.pth and/or ColorizeStable_gen.pth in its models/ folder. "
                          "Call ai_colorize action \"backends\" to see what was detected.");
}

// -------------------------------------------------------------------- job

struct Job {
    QString id;
    // queued|probing|extracting|colorizing|encoding|importing|done|error|cancelled
    QString state = QStringLiteral("queued");
    Backend backend;
    QString model;       // effective model name or checkpoint path
    bool modelIsPath = false;
    QString sourcePath;
    QString binId;       // source bin clip, when started from bin_id
    QString outputPath;
    QString folderId = QStringLiteral("-1"); // bin folder for the new clip
    Fps fps;                                 // project fps (frame arguments)
    Fps sourceFps;                           // probed source fps
    int startFrame = 0;                      // project-fps frames, [start, end)
    int endFrame = -1;                       // -1 = to the end of the file
    int durationFrames = -1;                 // whole file, project fps
    int width = 0;
    int height = 0;
    bool hasAudio = false;
    bool includeAudio = true;
    bool vfrSuspected = false;
    double durationSeconds = 0;
    double rangeStartSeconds = 0;
    double rangeSeconds = 0;
    int estimatedFrames = 0;
    int processedFrames = 0;
    int renderFactor = 21;  // DeOldify
    int inputSize = 512;    // DDColor
    QString temporal = QStringLiteral("chroma_smooth"); // none|chroma_smooth
    double temporalStrength = 0.35;
    int crf = 18;
    bool addToBin = true;
    QString newBinId;       // bin:<uuid> of the imported result clip
    QString binImportError; // set when colorizing worked but import did not
    bool outputCreated = false; // encode stage touched outputPath
    double progress = -1;       // 0..1, -1 unknown
    double lastMirroredProgress = -2;
    QString error;
    QString errorCode;
    QString logTail;
    std::shared_ptr<QTemporaryDir> tmp;
    QProcess *process = nullptr;
    QTimer *timer = nullptr;
    qint64 startedMs = 0;
    qint64 finishedMs = 0;
};

QMap<QString, std::shared_ptr<Job>> &jobs()
{
    static QMap<QString, std::shared_ptr<Job>> map;
    return map;
}

void pruneJobs()
{
    while (jobs().size() > kMaxJobsKept) {
        QString oldestId;
        qint64 oldest = -1;
        for (auto it = jobs().constBegin(); it != jobs().constEnd(); ++it) {
            const Job &job = *it.value();
            if (job.state == QLatin1String("done") || job.state == QLatin1String("error") || job.state == QLatin1String("cancelled")) {
                if (oldest < 0 || job.startedMs < oldest) {
                    oldest = job.startedMs;
                    oldestId = it.key();
                }
            }
        }
        if (oldestId.isEmpty()) {
            break;
        }
        jobs().remove(oldestId);
    }
}

bool isTerminal(const Job &job)
{
    return job.state == QLatin1String("done") || job.state == QLatin1String("error") || job.state == QLatin1String("cancelled");
}

void appendLog(Job &job, const QString &chunk)
{
    job.logTail += chunk.right(8192);
    if (job.logTail.size() > 4000) {
        job.logTail = job.logTail.right(4000);
    }
}

// ------------------------------------------------------- JobRegistry mirror
// Same contract as transcribe/render: the generic registry mints the
// job_id, local state stays authoritative, progress/state/result sync
// into JobRegistry, and `jobs cancel` kills the real process via the
// registry cancel callback (marshalled to the GUI thread).

void mirrorProgress(const std::shared_ptr<Job> &job)
{
    if (job->progress < 0 || job->progress == job->lastMirroredProgress) {
        return;
    }
    job->lastMirroredProgress = job->progress;
    JobRegistry::instance().updateProgress(job->id, job->progress,
                                           QStringLiteral("colorizing (%1, %2)").arg(job->backend.id, job->state));
}

void setStage(const std::shared_ptr<Job> &job, const QString &state, double progress)
{
    job->state = state;
    if (progress >= 0) {
        job->progress = std::max(job->progress, progress);
    }
    JobRegistry::instance().updateProgress(job->id, job->progress < 0 ? 0.0 : job->progress,
                                           QStringLiteral("colorizing (%1, %2)").arg(job->backend.id, state));
    job->lastMirroredProgress = job->progress;
}

void requestCancel(const std::shared_ptr<Job> &job); // defined after finishJob

void removePartialOutput(const std::shared_ptr<Job> &job)
{
    // Only ever removes a file this job created: start refuses an
    // existing output_path, so outputCreated implies ownership.
    if (job->outputCreated && QFileInfo::exists(job->outputPath)) {
        QFile::remove(job->outputPath);
    }
    job->outputCreated = false;
}

void finishJob(const std::shared_ptr<Job> &job, const QString &state, const QString &error = QString(),
               const QString &errorCode = QString())
{
    if (job->state == QLatin1String("done") || job->state == QLatin1String("error") || job->state == QLatin1String("cancelled")) {
        return; // terminal is final (cancel/timeout race must not resurrect)
    }
    job->state = state;
    job->error = error;
    job->errorCode = errorCode;
    job->finishedMs = QDateTime::currentMSecsSinceEpoch();
    if (state == QLatin1String("done")) {
        job->progress = 1.0;
    } else {
        removePartialOutput(job);
    }
    if (job->timer) {
        job->timer->stop();
        job->timer->deleteLater();
        job->timer = nullptr;
    }
    if (job->process) {
        // Reap, don't orphan: deleteLater on a running QProcess drops
        // the finished signal and leaves the child (and its children)
        // running against a deleted tmp dir / removed partial output.
        QProcess *dying = job->process;
        job->process = nullptr;
        if (dying->state() != QProcess::NotRunning) {
            QObject::connect(dying, &QProcess::finished, dying, &QObject::deleteLater);
            dying->kill();
        } else {
            dying->deleteLater();
        }
    }
    auto &registry = JobRegistry::instance();
    if (state == QLatin1String("done")) {
        QJsonObject result;
        result.insert(QStringLiteral("output_path"), job->outputPath);
        result.insert(QStringLiteral("backend"), job->backend.id);
        result.insert(QStringLiteral("model"), job->model);
        result.insert(QStringLiteral("processed_frames"), job->processedFrames);
        if (!job->newBinId.isEmpty()) {
            result.insert(QStringLiteral("new_bin_id"), job->newBinId);
        }
        result.insert(QStringLiteral("hint"), QStringLiteral("Full result via ai_colorize action \"result\" with this job_id."));
        registry.complete(job->id, result, QStringLiteral("colorization done"));
    } else if (state == QLatin1String("error")) {
        QJsonObject result;
        result.insert(QStringLiteral("backend"), job->backend.id);
        result.insert(QStringLiteral("source"), job->sourcePath);
        if (!errorCode.isEmpty()) {
            result.insert(QStringLiteral("code"), errorCode);
        }
        registry.fail(job->id, error, result);
    } else if (state == QLatin1String("cancelled")) {
        QString ignored;
        registry.cancel(job->id, ignored);
    }
}

void requestCancel(const std::shared_ptr<Job> &job)
{
    if (isTerminal(*job)) {
        return;
    }
    if (job->process) {
        job->process->kill();
    }
    finishJob(job, QStringLiteral("cancelled"));
}

// ------------------------------------------------------------ job process

// One subprocess stage. onLine sees merged stdout/stderr chunks (for
// progress parsing); onFinished runs on the GUI thread unless the job
// was cancelled meanwhile.
void startProcess(const std::shared_ptr<Job> &job, const QString &program, const QStringList &arguments,
                  const QString &workingDirectory, int timeoutMs, const std::function<void(const QString &)> &onChunk,
                  const std::function<void(int, QProcess::ExitStatus)> &onFinished)
{
    job->logTail.clear(); // log tail in errors = this stage only
    // Retire the previous stage's process/timer first: a leftover
    // single-shot timer would otherwise fire during a later stage and
    // kill it (probe's 60 s ceiling must not abort colorization).
    if (job->timer) {
        job->timer->stop();
        job->timer->deleteLater();
        job->timer = nullptr;
    }
    if (job->process) {
        // Reap, don't orphan: deleteLater on a running QProcess drops
        // the finished signal and leaves the child (and its children)
        // running against a deleted tmp dir / removed partial output.
        QProcess *dying = job->process;
        job->process = nullptr;
        if (dying->state() != QProcess::NotRunning) {
            QObject::connect(dying, &QProcess::finished, dying, &QObject::deleteLater);
            dying->kill();
        } else {
            dying->deleteLater();
        }
    }
    auto *process = new QProcess();
    auto *timer = new QTimer();
    job->process = process;
    job->timer = timer;
    timer->setSingleShot(true);
    process->setProcessChannelMode(QProcess::MergedChannels);
    if (!workingDirectory.isEmpty()) {
        process->setWorkingDirectory(workingDirectory);
    }
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [job, process, onChunk]() {
        const QString chunk = QString::fromUtf8(process->readAllStandardOutput());
        appendLog(*job, chunk);
        if (onChunk) {
            onChunk(chunk);
        }
        mirrorProgress(job);
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [job, timer, onFinished](int exitCode, QProcess::ExitStatus status) {
                         timer->stop();
                         if (job->state == QLatin1String("cancelled") || job->state == QLatin1String("error")
                             || job->state == QLatin1String("done")) {
                             return; // timeout/cancel already finished the job
                         }
                         onFinished(exitCode, status);
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job, program](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && job->state != QLatin1String("cancelled")) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Failed to start %1. Check the backend install (ai_colorize action \"backends\"). Log: %2")
                          .arg(program, job->logTail.right(500)),
                      QStringLiteral("process_failed"));
        }
    });
    QObject::connect(timer, &QTimer::timeout, timer, [job, process]() {
        process->kill();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Colorization stage \"%1\" timed out and was killed. Try a shorter range (start_frame/end_frame), "
                                 "a smaller model/input_size, or a lower render_factor. Log tail: %2")
                      .arg(job->state, job->logTail.right(500)),
                  QStringLiteral("timeout"));
    });
    timer->start(timeoutMs);
    process->setProcessEnvironment(scrubbedChildEnvironment());
    process->start(program, arguments);
    process->closeWriteChannel();
}

// Progress parsers. ffmpeg stats lines carry "frame=  123"; DeOldify's
// driver prints "MCPLIVE_PROGRESS i n"; DDColor prints tqdm percentages.
std::function<void(const QString &)> frameProgress(const std::shared_ptr<Job> &job, double from, double to)
{
    return [job, from, to](const QString &chunk) {
        static const QRegularExpression framePattern(QStringLiteral("frame=\\s*(\\d+)"));
        auto it = framePattern.globalMatch(chunk);
        int frame = -1;
        while (it.hasNext()) {
            frame = it.next().captured(1).toInt();
        }
        if (frame >= 0 && job->estimatedFrames > 0) {
            const double fraction = std::min(1.0, double(frame) / double(job->estimatedFrames));
            job->progress = std::max(job->progress, from + (to - from) * fraction);
        }
    };
}

std::function<void(const QString &)> colorizeProgress(const std::shared_ptr<Job> &job)
{
    return [job](const QString &chunk) {
        static const QRegularExpression driverPattern(QStringLiteral("MCPLIVE_PROGRESS\\s+(\\d+)\\s+(\\d+)"));
        auto it = driverPattern.globalMatch(chunk);
        bool seen = false;
        while (it.hasNext()) {
            const auto match = it.next();
            const int done = match.captured(1).toInt();
            const int total = match.captured(2).toInt();
            if (total > 0) {
                job->progress = std::max(job->progress, 0.10 + 0.75 * std::min(1.0, double(done) / double(total)));
                seen = true;
            }
        }
        if (seen) {
            return;
        }
        static const QRegularExpression percent(QStringLiteral("(\\d{1,3})%"));
        auto pit = percent.globalMatch(chunk);
        while (pit.hasNext()) {
            const int value = pit.next().captured(1).toInt();
            if (value >= 0 && value <= 100) {
                job->progress = std::max(job->progress, 0.10 + 0.75 * (value / 100.0));
            }
        }
    };
}

// ------------------------------------------------------------- pipeline

void runExtract(const std::shared_ptr<Job> &job);
void runColorize(const std::shared_ptr<Job> &job);
void runEncode(const std::shared_ptr<Job> &job, const QString &sequencePattern);
void runImport(const std::shared_ptr<Job> &job);

QString framesDir(const std::shared_ptr<Job> &job)
{
    return QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("frames"));
}
QString colorDir(const std::shared_ptr<Job> &job)
{
    return QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("color"));
}
QString normalizedDir(const std::shared_ptr<Job> &job)
{
    return QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("normalized"));
}

bool parseRational(const QString &value, int &num, int &den)
{
    const QStringList parts = value.split(QLatin1Char('/'));
    if (parts.size() != 2) {
        return false;
    }
    bool okNum = false;
    bool okDen = false;
    num = parts.at(0).toInt(&okNum);
    den = parts.at(1).toInt(&okDen);
    return okNum && okDen && num > 0 && den > 0;
}

void runProbe(const std::shared_ptr<Job> &job)
{
    setStage(job, QStringLiteral("probing"), 0.0);
    const QString ffprobe = ffprobeProgram();
    auto output = std::make_shared<QString>();
    startProcess(job, ffprobe,
                 {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-show_entries"),
                  QStringLiteral("stream=codec_type,codec_name,width,height,avg_frame_rate,r_frame_rate,duration"),
                  QStringLiteral("-show_entries"), QStringLiteral("format=duration"), QStringLiteral("-of"), QStringLiteral("json"),
                  job->sourcePath},
                 QString(), kProbeTimeoutMs,
                 [output](const QString &chunk) { *output += chunk; },
                 [job, output](int exitCode, QProcess::ExitStatus status) {
                     const QJsonObject root = QJsonDocument::fromJson(output->toUtf8()).object();
                     QJsonObject video;
                     for (const QJsonValue &value : root.value(QStringLiteral("streams")).toArray()) {
                         const QJsonObject stream = value.toObject();
                         const QString type = stream.value(QStringLiteral("codec_type")).toString();
                         if (type == QLatin1String("video") && video.isEmpty()) {
                             video = stream;
                         } else if (type == QLatin1String("audio")) {
                             job->hasAudio = true;
                         }
                     }
                     if (status == QProcess::CrashExit || exitCode != 0 || video.isEmpty()) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("ffprobe found no video stream in %1 (exit %2; audio-only or unsupported file?). "
                                                  "Probe it with media_probe and colorize a video clip. Log tail: %3")
                                       .arg(job->sourcePath)
                                       .arg(exitCode)
                                       .arg(job->logTail.right(500)),
                                   QStringLiteral("no_video_stream"));
                         return;
                     }
                     job->width = video.value(QStringLiteral("width")).toInt();
                     job->height = video.value(QStringLiteral("height")).toInt();
                     int num = 0;
                     int den = 0;
                     if (parseRational(video.value(QStringLiteral("avg_frame_rate")).toString(), num, den)) {
                         job->sourceFps.num = num;
                         job->sourceFps.den = den;
                     }
                     int rNum = 0;
                     int rDen = 0;
                     if (parseRational(video.value(QStringLiteral("r_frame_rate")).toString(), rNum, rDen)
                         && std::abs(double(rNum) / double(rDen) - job->sourceFps.value()) > 0.01 * job->sourceFps.value()) {
                         job->vfrSuspected = true;
                     }
                     double duration = root.value(QStringLiteral("format")).toObject().value(QStringLiteral("duration")).toString().toDouble();
                     if (duration <= 0) {
                         duration = video.value(QStringLiteral("duration")).toString().toDouble();
                     }
                     if (duration <= 0 || job->width <= 0 || job->height <= 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("ffprobe could not determine duration/size of %1. Probe it with media_probe; "
                                                  "a truncated file cannot be colorized.")
                                       .arg(job->sourcePath),
                                   QStringLiteral("probe_failed"));
                         return;
                     }
                     job->durationSeconds = duration;
                     job->durationFrames = job->fps.frames(duration);
                     job->rangeStartSeconds = double(job->startFrame) / job->fps.value();
                     if (job->rangeStartSeconds >= duration) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("start_frame %1 is at/past the end of the clip (%2 frames at the project fps). "
                                                  "Pick a start_frame below %2.")
                                       .arg(job->startFrame)
                                       .arg(job->durationFrames),
                                   QStringLiteral("invalid_argument"));
                         return;
                     }
                     const double rangeEnd = job->endFrame > 0 ? std::min(duration, double(job->endFrame) / job->fps.value()) : duration;
                     job->rangeSeconds = rangeEnd - job->rangeStartSeconds;
                     job->estimatedFrames = int(std::llround(job->rangeSeconds * job->sourceFps.value()));
                     if (job->estimatedFrames <= 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("The requested frame range contains no frames. Widen start_frame/end_frame."),
                                   QStringLiteral("invalid_argument"));
                         return;
                     }
                     if (job->estimatedFrames > kMaxFrames) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("Range is about %1 frames; ai_colorize caps one job at %2 frames (PNG sequence on disk, "
                                                  "model time per frame). Colorize it in chunks with start_frame/end_frame.")
                                       .arg(job->estimatedFrames)
                                       .arg(kMaxFrames),
                                   QStringLiteral("range_too_large"));
                         return;
                     }
                     runExtract(job);
                 });
}

void runExtract(const std::shared_ptr<Job> &job)
{
    setStage(job, QStringLiteral("extracting"), 0.02);
    QDir().mkpath(framesDir(job));
    const QString pattern = QDir(framesDir(job)).absoluteFilePath(QStringLiteral("frame_%06d.png"));
    startProcess(job, ffmpegProgram(),
                 {QStringLiteral("-hide_banner"), QStringLiteral("-y"), QStringLiteral("-ss"),
                  QString::number(job->rangeStartSeconds, 'f', 6), QStringLiteral("-i"), job->sourcePath, QStringLiteral("-t"),
                  QString::number(job->rangeSeconds, 'f', 6), QStringLiteral("-map"), QStringLiteral("0:v:0"),
                  QStringLiteral("-fps_mode"), QStringLiteral("passthrough"), QStringLiteral("-an"), pattern},
                 QString(), kExtractTimeoutMs, frameProgress(job, 0.02, 0.10),
                 [job](int exitCode, QProcess::ExitStatus status) {
                     const QStringList frames = QDir(framesDir(job)).entryList({QStringLiteral("frame_*.png")}, QDir::Files, QDir::Name);
                     if (status == QProcess::CrashExit || exitCode != 0 || frames.isEmpty()) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("ffmpeg could not extract frames from %1 (exit %2). Log tail: %3")
                                       .arg(job->sourcePath)
                                       .arg(exitCode)
                                       .arg(job->logTail.right(500)),
                                   QStringLiteral("extract_failed"));
                         return;
                     }
                     job->processedFrames = int(frames.size());
                     runColorize(job);
                 });
}

// DeOldify has no CLI: drive its image colorizer frame by frame from a
// small embedded script (written into the job tmp dir). The checkout is
// the working directory because DeOldify loads models/ relative to it.
QString deoldifyDriver()
{
    return QStringLiteral(R"PY(
import os
import sys

home, frames_dir, color_dir, model, render_factor = sys.argv[1:6]
os.chdir(home)
sys.path.insert(0, home)
try:
    from deoldify import device
    from deoldify.device_id import DeviceId
    device.set(device=DeviceId.GPU0)
except Exception:
    pass
try:
    import torch
    torch.backends.cudnn.benchmark = True
except Exception:
    pass
from deoldify.visualize import get_image_colorizer

colorizer = get_image_colorizer(artistic=(model == "artistic"))
names = sorted(n for n in os.listdir(frames_dir) if n.startswith("frame_") and n.endswith(".png"))
os.makedirs(color_dir, exist_ok=True)
for index, name in enumerate(names, 1):
    image = colorizer.get_transformed_image(
        os.path.join(frames_dir, name), int(render_factor), False)
    image.convert("RGB").save(os.path.join(color_dir, name))
    print("MCPLIVE_PROGRESS %d %d" % (index, len(names)), flush=True)
)PY");
}

void runColorize(const std::shared_ptr<Job> &job)
{
    setStage(job, QStringLiteral("colorizing"), 0.10);
    QDir().mkpath(colorDir(job));
    QString program = job->backend.python;
    QStringList arguments;
    QString workingDirectory = job->backend.home;
    if (job->backend.id == QLatin1String("ddcolor")) {
        arguments = {QDir(job->backend.home).absoluteFilePath(QStringLiteral("scripts/infer.py"))};
        if (job->modelIsPath) {
            arguments << QStringLiteral("--model_path") << job->model;
            if (QFileInfo(job->model).fileName().contains(QStringLiteral("tiny"), Qt::CaseInsensitive)) {
                arguments << QStringLiteral("--model_size") << QStringLiteral("tiny");
            }
        } else {
            arguments << QStringLiteral("--model_name") << job->model;
        }
        arguments << QStringLiteral("--input") << framesDir(job) << QStringLiteral("--output") << colorDir(job)
                  << QStringLiteral("--input_size") << QString::number(job->inputSize);
    } else { // deoldify
        const QString driverPath = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("deoldify_driver.py"));
        QFile driver(driverPath);
        if (!driver.open(QIODevice::WriteOnly | QIODevice::Text)) {
            finishJob(job, QStringLiteral("error"), QStringLiteral("Could not write the DeOldify driver script in the job temp dir."),
                      QStringLiteral("io_error"));
            return;
        }
        driver.write(deoldifyDriver().toUtf8());
        driver.close();
        arguments = {driverPath, job->backend.home, framesDir(job), colorDir(job), job->model, QString::number(job->renderFactor)};
    }
    startProcess(job, program, arguments, workingDirectory, kColorizeTimeoutMs, colorizeProgress(job),
                 [job](int exitCode, QProcess::ExitStatus status) {
                     if (status == QProcess::CrashExit || exitCode != 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("%1 colorization failed (exit %2). Usual causes: torch/model deps missing in %3, "
                                                  "weights download blocked, or out of GPU memory (lower input_size/render_factor). Log tail: %4")
                                       .arg(job->backend.id)
                                       .arg(exitCode)
                                       .arg(job->backend.python, job->logTail.right(800)),
                                   QStringLiteral("colorize_failed"));
                         return;
                     }
                     // Normalize backend output to frame_%06d.<ext>: the
                     // count must match the extracted frames exactly --
                     // a partial sequence is an error, never padded.
                     const QStringList images = QDir(colorDir(job)).entryList(
                         {QStringLiteral("*.png"), QStringLiteral("*.jpg"), QStringLiteral("*.jpeg"), QStringLiteral("*.bmp"),
                          QStringLiteral("*.webp")},
                         QDir::Files, QDir::Name);
                     if (int(images.size()) != job->processedFrames) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("%1 produced %2 colorized frames for %3 extracted frames; refusing to encode a "
                                                  "partial/shifted sequence. Log tail: %4")
                                       .arg(job->backend.id)
                                       .arg(int(images.size()))
                                       .arg(job->processedFrames)
                                       .arg(job->logTail.right(500)),
                                   QStringLiteral("frame_count_mismatch"));
                         return;
                     }
                     QDir().mkpath(normalizedDir(job));
                     QString extension;
                     for (int i = 0; i < images.size(); ++i) {
                         const QString ext = QFileInfo(images.at(i)).suffix().toLower();
                         if (extension.isEmpty()) {
                             extension = ext;
                         } else if (ext != extension) {
                             finishJob(job, QStringLiteral("error"),
                                       QStringLiteral("%1 produced mixed image formats (%2 and %3); cannot build a frame sequence.")
                                           .arg(job->backend.id, extension, ext),
                                       QStringLiteral("frame_count_mismatch"));
                             return;
                         }
                         const QString from = QDir(colorDir(job)).absoluteFilePath(images.at(i));
                         const QString to = QDir(normalizedDir(job))
                                                .absoluteFilePath(QStringLiteral("frame_%1.%2")
                                                                      .arg(i + 1, 6, 10, QLatin1Char('0'))
                                                                      .arg(extension));
                         if (!QFile::link(from, to) && !QFile::copy(from, to)) {
                             finishJob(job, QStringLiteral("error"),
                                       QStringLiteral("Could not stage colorized frame %1 for encoding.").arg(images.at(i)),
                                       QStringLiteral("io_error"));
                             return;
                         }
                     }
                     runEncode(job, QDir(normalizedDir(job)).absoluteFilePath(QString(QLatin1String("frame_%06d.") + extension)));
                 });
}

void runEncode(const std::shared_ptr<Job> &job, const QString &sequencePattern)
{
    setStage(job, QStringLiteral("encoding"), 0.85);
    // Temporal consistency: per-frame colorizers flicker in chroma.
    // tmix over 3 frames restricted to the U/V planes (planes=0x6)
    // smooths color decisions across neighbours while luma -- detail,
    // motion edges -- passes through untouched, so no ghosting.
    QString filter = QStringLiteral("scale=trunc(iw/2)*2:trunc(ih/2)*2");
    if (job->temporal == QLatin1String("chroma_smooth") && job->temporalStrength > 0 && job->processedFrames >= 3) {
        const double s = std::min(0.9, job->temporalStrength);
        const double neighbourWeight = s / (2.0 * (1.0 - s));
        filter += QStringLiteral(",format=yuv444p,tmix=frames=3:weights='%1 1 %1':planes=0x6")
                      .arg(QString::number(neighbourWeight, 'f', 4));
    }
    filter += QStringLiteral(",format=yuv420p");

    const bool withAudio = job->hasAudio && job->includeAudio;
    QStringList arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-y"), QStringLiteral("-framerate"),
                             QStringLiteral("%1/%2").arg(job->sourceFps.num).arg(job->sourceFps.den), QStringLiteral("-i"),
                             sequencePattern};
    if (withAudio) {
        arguments << QStringLiteral("-ss") << QString::number(job->rangeStartSeconds, 'f', 6) << QStringLiteral("-t")
                  << QString::number(job->rangeSeconds, 'f', 6) << QStringLiteral("-i") << job->sourcePath;
    }
    arguments << QStringLiteral("-map") << QStringLiteral("0:v:0");
    if (withAudio) {
        arguments << QStringLiteral("-map") << QStringLiteral("1:a:0");
    }
    arguments << QStringLiteral("-vf") << filter << QStringLiteral("-c:v") << QStringLiteral("libx264")
              << QStringLiteral("-preset") << QStringLiteral("medium") << QStringLiteral("-crf") << QString::number(job->crf);
    if (withAudio) {
        arguments << QStringLiteral("-c:a") << QStringLiteral("aac") << QStringLiteral("-b:a") << QStringLiteral("192k");
    }
    arguments << QStringLiteral("-movflags") << QStringLiteral("+faststart") << job->outputPath;

    job->outputCreated = true;
    startProcess(job, ffmpegProgram(), arguments, QString(), kEncodeTimeoutMs, frameProgress(job, 0.85, 0.99),
                 [job](int exitCode, QProcess::ExitStatus status) {
                     if (status == QProcess::CrashExit || exitCode != 0 || !QFileInfo::exists(job->outputPath)
                         || QFileInfo(job->outputPath).size() <= 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("ffmpeg could not encode the colorized video to %1 (exit %2). Log tail: %3")
                                       .arg(job->outputPath)
                                       .arg(exitCode)
                                       .arg(job->logTail.right(500)),
                                   QStringLiteral("encode_failed"));
                         return;
                     }
                     job->outputCreated = false; // finished file, no longer partial
                     runImport(job);
                 });
}

void runImport(const std::shared_ptr<Job> &job)
{
    if (!job->addToBin) {
        finishJob(job, QStringLiteral("done"));
        return;
    }
    setStage(job, QStringLiteral("importing"), 0.99);
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    if (!model) {
        job->binImportError = QStringLiteral("no project open at completion; file written but not imported (bin_import it manually)");
        finishJob(job, QStringLiteral("done"));
        return;
    }
    if (model->urlExists(job->outputPath)) {
        for (const QString &id : model->getAllClipIds()) {
            auto clip = model->getClipByBinID(id);
            if (clip && clip->url() == job->outputPath) {
                const QString controlUuid = normalizeUuidString(clip->getControlUuid());
                job->newBinId = QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
                break;
            }
        }
        job->binImportError = QStringLiteral("output already in the bin; reusing the existing clip instead of importing a duplicate");
        finishJob(job, QStringLiteral("done"));
        return;
    }
    // One undoable step, exactly like bin_import: createClipFromFile
    // builds the undo/redo pair, pushUndo lands it on the stack.
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    const QString binId = ClipCreator::createClipFromFile(job->outputPath, job->folderId, model, undo, redo);
    if (binId.isEmpty() || binId == QLatin1String("-1")) {
        job->binImportError = QStringLiteral("clip creation failed for the colorized file (unsupported/unreadable media?); "
                                             "the file itself is written, bin_import it manually");
        finishJob(job, QStringLiteral("done"));
        return;
    }
    pCore->pushUndo(undo, redo, QStringLiteral("AI colorize"));
    if (auto clip = model->getClipByBinID(binId)) {
        const QString controlUuid = normalizeUuidString(clip->getControlUuid());
        job->newBinId = QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
    } else {
        job->newBinId = QString(QLatin1String("bin:") + binId);
    }
    finishJob(job, QStringLiteral("done"));
}

// ---------------------------------------------------------------- actions

ToolResult startJob(const QJsonObject &args)
{
    const Source source = resolveSource(args);
    if (!source.ok) {
        return source.error;
    }
    const QString wantedBackend = args.value(QStringLiteral("backend")).toString().trimmed();
    QString model = args.value(QStringLiteral("model")).toString().trimmed();
    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_colorize"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_colorize"));
    }
    const std::vector<Backend> backends = detectBackends();
    if (AiContract::dryRun(args)) {
        bool available = false;
        for (const Backend &b : backends) {
            available = available || (b.available && (wantedBackend.isEmpty() || b.id == wantedBackend));
        }
        return AiContract::dryPlan(QStringLiteral("ai_colorize"), wantedBackend, available, backendsJson(backends));
    }
    const Backend *chosen = nullptr;
    if (!wantedBackend.isEmpty()) {
        for (const Backend &b : backends) {
            if (b.id == wantedBackend) {
                chosen = &b;
                break;
            }
        }
        if (!chosen) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Unknown backend \"%1\". Valid: ddcolor, deoldify (or omit to autodetect).").arg(wantedBackend));
        }
        if (!chosen->available) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"),
                              QStringLiteral("Backend \"%1\" is not available: %2. %3").arg(chosen->id, chosen->detail, noBackendMessage()),
                              extra);
        }
    } else {
        for (const Backend &b : backends) { // ddcolor first, then deoldify
            if (b.available) {
                chosen = &b;
                break;
            }
        }
        if (!chosen) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"), noBackendMessage(), extra);
        }
    }

    bool modelIsPath = false;
    if (chosen->id == QLatin1String("ddcolor")) {
        if (model.isEmpty()) {
            const QString envModel = envValue("MCPLIVE_DDCOLOR_MODEL");
            model = QFileInfo::exists(envModel) ? envModel : QStringLiteral("ddcolor_modelscope");
        }
        if (chosen->models.contains(model)) {
            modelIsPath = false;
        } else if (QFileInfo::exists(model) && QFileInfo(model).isFile()) {
            if (!pathAllowed(model, false)) {
                return codedError(QStringLiteral("path_not_allowed"),
                                  QStringLiteral("Model path '%1' is outside the allowed roots for reading. Move it under an allowed root "
                                                 "(MCPLIVE_MCP_ROOTS) and retry.")
                                      .arg(model));
            }
            model = QFileInfo(model).absoluteFilePath();
            modelIsPath = true;
        } else {
            return codedError(QStringLiteral("model_not_installed"),
                              QStringLiteral("DDColor model \"%1\" is neither a known model name (%2) nor an existing checkpoint file. "
                                             "Pass a model name (weights download on first use) or a local checkpoint path.")
                                  .arg(model, chosen->models.join(QStringLiteral(", "))));
        }
    } else { // deoldify
        if (model.isEmpty()) {
            model = chosen->models.contains(QStringLiteral("artistic")) ? QStringLiteral("artistic") : chosen->models.first();
        }
        if (!chosen->models.contains(model)) {
            return codedError(QStringLiteral("model_not_installed"),
                              QStringLiteral("DeOldify model \"%1\" is not installed. Installed: %2 (weights in %3/models). "
                                             "Pass one of those as \"model\".")
                                  .arg(model, chosen->models.join(QStringLiteral(", ")), chosen->home));
        }
    }

    if (ffmpegProgram().isEmpty() || ffprobeProgram().isEmpty()) {
        return codedError(QStringLiteral("no_ffmpeg"),
                          QStringLiteral("ffmpeg/ffprobe were not found (Kdenlive ffmpegpath setting / PATH); colorization needs them to "
                                         "extract frames and encode. Install ffmpeg or fix the setting, then retry."));
    }

    // Output: never overwrite. Default next to the source.
    QString outputPath = args.value(QStringLiteral("output_path")).toString().trimmed();
    if (outputPath.isEmpty()) {
        const QFileInfo sourceInfo(source.path);
        outputPath = sourceInfo.absoluteDir().absoluteFilePath(sourceInfo.completeBaseName() + QStringLiteral("-colorized.mp4"));
    } else {
        outputPath = QFileInfo(outputPath).absoluteFilePath();
    }
    if (!pathAllowed(outputPath, true)) {
        QJsonObject extra;
        extra.insert(QStringLiteral("output_path"), outputPath);
        return codedError(QStringLiteral("path_not_allowed"),
                          QStringLiteral("Output path '%1' is outside the allowed roots for writing. Use a path under an allowed root "
                                         "(MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.")
                              .arg(outputPath),
                          extra);
    }
    if (!QFileInfo(outputPath).absoluteDir().exists()) {
        return codedError(QStringLiteral("not_found"),
                          QStringLiteral("Output directory %1 does not exist. Create it or pick another \"output_path\".")
                              .arg(QFileInfo(outputPath).absoluteDir().absolutePath()));
    }
    if (QFileInfo::exists(outputPath)) {
        return codedError(QStringLiteral("output_exists"),
                          QStringLiteral("Output file %1 already exists and ai_colorize never overwrites. Pick another \"output_path\" "
                                         "(or delete/rename the existing file) and retry.")
                              .arg(outputPath));
    }
    if (outputPath == QFileInfo(source.path).absoluteFilePath()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"output_path\" must differ from the source file; the original is never modified."));
    }

    const int startFrame = args.value(QStringLiteral("start_frame")).toInt(0);
    const int endFrame = args.contains(QStringLiteral("end_frame")) ? args.value(QStringLiteral("end_frame")).toInt(-1) : -1;
    if (startFrame < 0 || (endFrame >= 0 && endFrame <= startFrame)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Frame range must satisfy 0 <= start_frame < end_frame (project-fps frames, end exclusive; "
                                         "omit end_frame for the whole clip). Got start_frame=%1, end_frame=%2.")
                              .arg(startFrame)
                              .arg(endFrame));
    }

    QString folderId = QStringLiteral("-1");
    const QString rawFolder = args.value(QStringLiteral("folder_id")).toString().trimmed();
    if (!rawFolder.isEmpty() && rawFolder != QLatin1String("folder:root") && rawFolder != QLatin1String("-1")) {
        auto modelPtr = pCore ? pCore->projectItemModel() : nullptr;
        const QString bare = rawFolder.startsWith(QLatin1String("folder:")) ? rawFolder.mid(7) : rawFolder;
        if (!modelPtr || !modelPtr->getFolderByBinId(bare)) {
            return codedError(QStringLiteral("stale_id"),
                              QStringLiteral("No bin folder with id '%1' exists. Call bin_list with type \"folder\" to discover folder ids, "
                                             "or omit folder_id for the bin root.")
                                  .arg(rawFolder));
        }
        folderId = bare;
    }

    auto job = std::make_shared<Job>();
    job->backend = *chosen;
    job->model = model;
    job->modelIsPath = modelIsPath;
    job->sourcePath = source.path;
    job->binId = source.binId;
    job->outputPath = outputPath;
    job->folderId = folderId;
    job->fps = projectFps();
    job->startFrame = startFrame;
    job->endFrame = endFrame;
    job->renderFactor = args.value(QStringLiteral("render_factor")).toInt(21);
    job->inputSize = args.value(QStringLiteral("input_size")).toInt(512);
    job->temporal = args.value(QStringLiteral("temporal")).toString(QStringLiteral("chroma_smooth"));
    job->temporalStrength = args.value(QStringLiteral("temporal_strength")).toDouble(0.35);
    job->crf = args.value(QStringLiteral("crf")).toInt(18);
    job->includeAudio = args.value(QStringLiteral("include_audio")).toBool(true);
    job->addToBin = args.value(QStringLiteral("add_to_bin")).toBool(true);
    job->startedMs = QDateTime::currentMSecsSinceEpoch();
    job->tmp = std::make_shared<QTemporaryDir>();
    if (!job->tmp->isValid()) {
        return codedError(QStringLiteral("io_error"), QStringLiteral("Could not create a temporary directory for the colorization job."));
    }
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("backend"), job->backend.id);
        detail.insert(QStringLiteral("model"), job->model);
        detail.insert(QStringLiteral("source"), job->sourcePath);
        detail.insert(QStringLiteral("output_path"), job->outputPath);
        if (!job->binId.isEmpty()) {
            detail.insert(QStringLiteral("bin_id"), job->binId);
        }
        std::weak_ptr<Job> weak = job;
        job->id = JobRegistry::instance().create(QStringLiteral("ai_colorize"), detail, [weak]() {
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
    pruneJobs();
    JobRegistry::instance().markRunning(job->id, QStringLiteral("probing source (ffprobe)"));
    runProbe(job);

    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("start"));
    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("state"), job->state);
    out.insert(QStringLiteral("backend"), job->backend.id);
    out.insert(QStringLiteral("model"), job->model);
    out.insert(QStringLiteral("source"), job->sourcePath);
    if (!job->binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job->binId);
    }
    out.insert(QStringLiteral("output_path"), job->outputPath);
    out.insert(QStringLiteral("start_frame"), job->startFrame);
    out.insert(QStringLiteral("end_frame"), job->endFrame < 0 ? QJsonValue() : QJsonValue(job->endFrame));
    out.insert(QStringLiteral("fps"), job->fps.json());
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Poll ai_colorize action \"status\" with this job_id, then action \"result\". The colorized file is imported "
                              "as a new bin clip (one undo step) unless add_to_bin was false; the source is never modified."));
    return ToolResult::ok(out);
}

std::shared_ptr<Job> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (the job:<uuid> returned by ai_colorize action \"start\")."));
        return nullptr;
    }
    auto it = jobs().find(jobId);
    if (it == jobs().end()) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No colorization job \"%1\" in this session (jobs are in-memory and pruned). Start a new one with "
                                          "ai_colorize action \"start\".")
                               .arg(jobId));
        return nullptr;
    }
    return it.value();
}

QJsonObject jobStatusJson(const Job &job)
{
    QJsonObject out;
    out.insert(QStringLiteral("job_id"), job.id);
    out.insert(QStringLiteral("state"), job.state);
    out.insert(QStringLiteral("backend"), job.backend.id);
    out.insert(QStringLiteral("model"), job.model);
    out.insert(QStringLiteral("source"), job.sourcePath);
    if (!job.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.binId);
    }
    out.insert(QStringLiteral("output_path"), job.outputPath);
    out.insert(QStringLiteral("progress"), job.progress < 0 ? QJsonValue() : QJsonValue(job.progress));
    out.insert(QStringLiteral("elapsed_seconds"),
               double((job.finishedMs > 0 ? job.finishedMs : QDateTime::currentMSecsSinceEpoch()) - job.startedMs) / 1000.0);
    out.insert(QStringLiteral("start_frame"), job.startFrame);
    out.insert(QStringLiteral("end_frame"), job.endFrame < 0 ? QJsonValue() : QJsonValue(job.endFrame));
    if (job.durationFrames >= 0) {
        out.insert(QStringLiteral("duration_frames"), job.durationFrames);
    }
    if (job.processedFrames > 0) {
        out.insert(QStringLiteral("processed_frames"), job.processedFrames);
    }
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    if (!job.errorCode.isEmpty()) {
        out.insert(QStringLiteral("code"), job.errorCode);
    }
    return out;
}

ToolResult aiColorize(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("backends"), backendsJson(detectBackends()));
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        out.insert(QStringLiteral("ffmpeg"), ffmpegProgram().isEmpty() ? QJsonValue() : QJsonValue(ffmpegProgram()));
        out.insert(QStringLiteral("ffprobe"), ffprobeProgram().isEmpty() ? QJsonValue() : QJsonValue(ffprobeProgram()));
        out.insert(QStringLiteral("note"),
                   QStringLiteral("A backend is available only when its checkout, Python and (DeOldify) weights are on disk; Python deps "
                                  "(torch etc.) are not probed. With no backend, start fails with no_backend and install steps."));
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("start")) {
        return startJob(args);
    }
    ToolResult error;
    auto job = findJob(args, error);
    if (!job) {
        return error;
    }
    if (action == QLatin1String("status")) {
        QJsonObject out = jobStatusJson(*job);
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("cancel")) {
        if (isTerminal(*job)) {
            QJsonObject out = jobStatusJson(*job);
            out.insert(QStringLiteral("action"), action);
            out.insert(QStringLiteral("note"), QStringLiteral("Job already finished; nothing to cancel."));
            return ToolResult::ok(out);
        }
        QString registryError;
        if (!JobRegistry::instance().cancel(job->id, registryError)) {
            requestCancel(job);
        }
        QJsonObject out = jobStatusJson(*job);
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("result")) {
        if (job->state == QLatin1String("error")) {
            return codedError(job->errorCode.isEmpty() ? QStringLiteral("colorize_failed") : job->errorCode, job->error,
                              jobStatusJson(*job));
        }
        if (job->state == QLatin1String("cancelled")) {
            return codedError(QStringLiteral("cancelled"),
                              QStringLiteral("Job %1 was cancelled. Start a new colorization with ai_colorize action \"start\".").arg(job->id),
                              jobStatusJson(*job));
        }
        if (job->state != QLatin1String("done")) {
            return codedError(QStringLiteral("not_ready"),
                              QStringLiteral("Job %1 is still %2. Poll ai_colorize action \"status\" until state is \"done\", then call \"result\".")
                                  .arg(job->id, job->state),
                              jobStatusJson(*job));
        }
        QJsonObject out = jobStatusJson(*job);
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("fps"), job->fps.json());
        out.insert(QStringLiteral("source_fps"), job->sourceFps.json());
        out.insert(QStringLiteral("width"), job->width - (job->width % 2));
        out.insert(QStringLiteral("height"), job->height - (job->height % 2));
        out.insert(QStringLiteral("has_audio"), job->hasAudio);
        out.insert(QStringLiteral("audio_included"), job->hasAudio && job->includeAudio);
        out.insert(QStringLiteral("vfr_suspected"), job->vfrSuspected);
        QJsonObject temporal;
        temporal.insert(QStringLiteral("mode"), job->temporal);
        temporal.insert(QStringLiteral("strength"), job->temporalStrength);
        temporal.insert(QStringLiteral("applied"),
                        job->temporal == QLatin1String("chroma_smooth") && job->temporalStrength > 0 && job->processedFrames >= 3);
        out.insert(QStringLiteral("temporal"), temporal);
        if (job->backend.id == QLatin1String("deoldify")) {
            out.insert(QStringLiteral("render_factor"), job->renderFactor);
        } else {
            out.insert(QStringLiteral("input_size"), job->inputSize);
        }
        out.insert(QStringLiteral("crf"), job->crf);
        out.insert(QStringLiteral("new_bin_id"), job->newBinId.isEmpty() ? QJsonValue() : QJsonValue(job->newBinId));
        out.insert(QStringLiteral("undoable"), !job->newBinId.isEmpty() && job->binImportError.isEmpty());
        if (!job->binImportError.isEmpty()) {
            out.insert(QStringLiteral("bin_import_note"), job->binImportError);
        }
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Frames are integer frames at the project fps, relative to the start of the source file. The new clip is "
                                  "in the bin (undo removes the import, not the file); place it on the timeline with the clip tools. "
                                  "Colorization is a model guess, not recovered truth."));
        return ToolResult::ok(out);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_colorize action '%1'. Valid actions: start, status, result, cancel, backends.").arg(action));
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject intProp(const QString &description, int minimum, int maximum)
{
    QJsonObject p = prop(QStringLiteral("integer"), description);
    p.insert(QStringLiteral("minimum"), minimum);
    p.insert(QStringLiteral("maximum"), maximum);
    return p;
}

} // namespace

void registerAiColorizeTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("start: begin async colorization of bin_id|path -> job_id. status/result/cancel: by job_id. "
                                             "backends: report detected DDColor/DeOldify installs."));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("start"), QStringLiteral("status"), QStringLiteral("result"),
                                                     QStringLiteral("cancel"), QStringLiteral("backends")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("bin_id"), prop(QStringLiteral("string"), QStringLiteral("bin:<uuid> from bin_list. Mutually exclusive with path.")));
    properties.insert(QStringLiteral("path"),
                      prop(QStringLiteral("string"), QStringLiteral("Video file to colorize (inside allowed roots). Mutually exclusive with bin_id.")));
    QJsonObject backend = prop(QStringLiteral("string"), QStringLiteral("Force a backend; omit to autodetect (ddcolor first, then deoldify)."));
    backend.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("ddcolor"), QStringLiteral("deoldify"), QStringLiteral("cloud")});
    properties.insert(QStringLiteral("backend"), backend);
    properties.insert(QStringLiteral("model"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("DDColor: ddcolor_modelscope|ddcolor_paper|ddcolor_artistic|ddcolor_paper_tiny or a local checkpoint "
                                          "path. DeOldify: artistic|stable. Omit for the backend default.")));
    properties.insert(QStringLiteral("output_path"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Where to write the colorized MP4 (inside allowed roots, must not exist; never overwritten). "
                                          "Default: <source-stem>-colorized.mp4 next to the source.")));
    properties.insert(QStringLiteral("start_frame"),
                      intProp(QStringLiteral("First frame to colorize, integer frames at the project fps from the file start. Default 0."), 0, 10000000));
    properties.insert(QStringLiteral("end_frame"),
                      intProp(QStringLiteral("End frame (exclusive), integer frames at the project fps. Omit for the whole clip."), 1, 10000000));
    properties.insert(QStringLiteral("render_factor"),
                      intProp(QStringLiteral("DeOldify only: color render resolution factor 5..44, default 21 (higher = steadier, more VRAM)."), 5, 44));
    properties.insert(QStringLiteral("input_size"),
                      intProp(QStringLiteral("DDColor only: model input size, default 512 (256/384/512/768/1024 typical; lower = faster)."), 128, 1024));
    QJsonObject temporal = prop(QStringLiteral("string"),
                                QStringLiteral("Temporal consistency: chroma_smooth (default) blends U/V chroma across 3 frames against "
                                               "per-frame color flicker, luma untouched; none disables it."));
    temporal.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("chroma_smooth"), QStringLiteral("none")});
    properties.insert(QStringLiteral("temporal"), temporal);
    QJsonObject strength = prop(QStringLiteral("number"),
                                QStringLiteral("chroma_smooth strength 0..0.9, default 0.35 (share of chroma taken from neighbouring frames)."));
    strength.insert(QStringLiteral("minimum"), 0.0);
    strength.insert(QStringLiteral("maximum"), 0.9);
    properties.insert(QStringLiteral("temporal_strength"), strength);
    properties.insert(QStringLiteral("crf"), intProp(QStringLiteral("H.264 CRF 0..51, default 18 (lower = better quality, bigger file)."), 0, 51));
    properties.insert(QStringLiteral("include_audio"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Mux the original audio (same range) into the result. Default true.")));
    properties.insert(QStringLiteral("add_to_bin"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Import the result as a new bin clip in one undoable step. Default true; false only writes the file.")));
    properties.insert(QStringLiteral("folder_id"),
                      prop(QStringLiteral("string"), QStringLiteral("Bin folder for the new clip (folder:<id> from bin_list). Default: bin root.")));
    properties.insert(QStringLiteral("allow_cloud"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Explicit opt-in for backend \"cloud\" (no cloud colorize backend is configured; without it cloud is refused).")));
    properties.insert(QStringLiteral("dry_run"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Start only: return the plan and run nothing (succeeds even with no backend installed).")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from ai_colorize start (status/result/cancel).")));

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    schema.insert(QStringLiteral("additionalProperties"), false);

    ToolDef def;
    def.name = QStringLiteral("ai_colorize");
    def.title = QStringLiteral("AI colorize clip");
    def.description = QStringLiteral("Colorize a black-and-white clip with a local AI model (DDColor or DeOldify, whichever is installed) as an "
                                     "async job: start {bin_id|path, backend?, model?, output_path?, start_frame?, end_frame?} -> job_id, poll "
                                     "status, fetch result. Frames are colorized one by one, chroma is smoothed across neighbours against flicker, "
                                     "original audio is muxed back, and the result lands in the bin as a new clip (one undo step); the source is "
                                     "never modified and existing outputs are never overwritten. With no backend installed it errors honestly "
                                     "with install steps (action \"backends\" shows detection).");
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), true); // DDColor model names may download weights on first use
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_colorize"), args, error)) { auditLog(QStringLiteral("ai_colorize"), args, false); return error; }
        ToolResult result = aiColorize(args);
        auditLog(QStringLiteral("ai_colorize"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
