/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_upscale_tools.h"

#include "mcp/tools/ai_contract.h"

#include "bin/abstractprojectitem.h"
#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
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
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <memory>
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

constexpr int kProbeTimeoutMs = 30000;
constexpr int kExtractTimeoutMs = 3600000;   // ffmpeg frame extraction: 1 h
constexpr int kUpscaleTimeoutMs = 43200000;  // ncnn upscale: 12 h ceiling
constexpr int kEncodeTimeoutMs = 14400000;   // ffmpeg re-encode: 4 h
constexpr int kPollIntervalMs = 2000;        // finished-frame counting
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

// Rational fps; frame counts are integers, seconds are derived.
struct Fps {
    int num = 25;
    int den = 1;
    double value() const { return den > 0 ? double(num) / double(den) : 25.0; }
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

// Integer argument with range check. Schema validation already rejects
// wrong types; this guards integrality (2.5 is not a scale) and range
// with a teaching message. Returns false and fills @p error on failure.
bool intArg(const QJsonObject &args, const QString &key, int fallback, int minimum, int maximum, int &out, ToolResult &error)
{
    out = fallback;
    if (!args.contains(key) || args.value(key).isNull()) {
        return true;
    }
    const QJsonValue value = args.value(key);
    if (!value.isDouble() || value.toDouble() != std::floor(value.toDouble())) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be an integer between %2 and %3.").arg(key).arg(minimum).arg(maximum));
        return false;
    }
    out = value.toInt();
    if (out < minimum || out > maximum) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be between %2 and %3 (got %4).").arg(key).arg(minimum).arg(maximum).arg(out));
        return false;
    }
    return true;
}

struct Source {
    QString path;
    QString binId;          // wire id when resolved from the bin
    QString parentFolderId; // bin folder for the imported result ("-1" root)
    ToolResult error;
    bool ok = false;
};

// Exactly one of bin_id / path; path respects allowed roots for reading
// (same gate and messages as transcribe / media_analyze).
Source resolveSource(const QJsonObject &args)
{
    Source source;
    source.parentFolderId = QStringLiteral("-1");
    const QString binId = args.value(QStringLiteral("bin_id")).toString().trimmed();
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    if (!binId.isEmpty() && !path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("Pass either \"bin_id\" or \"path\" for ai_upscale start, not both."));
        return source;
    }
    if (binId.isEmpty() && path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("ai_upscale start needs \"bin_id\" (bin:<uuid> from bin_list) or \"path\" (video/image file inside the allowed roots)."));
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
    if (auto parent = clip->parent()) {
        source.parentFolderId = parent->clipId();
    }
    if (source.path.isEmpty() || !QFileInfo::exists(source.path)) {
        source.error = codedError(QStringLiteral("missing_media"),
                                  QStringLiteral("Bin clip %1 source file is missing on disk (%2). Relink it first (media_relink), then upscale.")
                                      .arg(source.binId, source.path));
        return source;
    }
    source.ok = true;
    return source;
}

// ------------------------------------------------------------- backends
//
// Both backends are ncnn/Vulkan CLIs from release zips that bundle the
// binary next to its models; neither is a Kdenlive dependency, so
// detection is: env override (MCPLIVE_*_PATH / MCPLIVE_*_MODELS) or PATH,
// plus a models directory that actually contains models. A binary without
// models is reported unavailable with the reason, never half-used.

struct Backend {
    QString id; // realesrgan-ncnn | waifu2x-ncnn
    bool available = false;
    QString detail; // why available / what is missing
    QString program;
    QString modelsDir;   // dir holding realesrgan *.param / waifu2x models-*
    QStringList models;  // model names as passed to -n / -m basename
};

QString envValue(const char *name)
{
    return QString::fromUtf8(qgetenv(name)).trimmed();
}

// Env override wins outright: if the user pointed us at a binary that is
// not executable, say so instead of silently using another one.
QString findProgram(const char *envName, const QStringList &names, QString &problem)
{
    const QString overridePath = envValue(envName);
    if (!overridePath.isEmpty()) {
        const QFileInfo info(overridePath);
        if (info.isFile() && info.isExecutable()) {
            return info.absoluteFilePath();
        }
        problem = QStringLiteral("%1 is set to '%2' but that is not an executable file").arg(QString::fromLatin1(envName), overridePath);
        return QString();
    }
    for (const QString &name : names) {
        const QString found = QStandardPaths::findExecutable(name);
        if (!found.isEmpty()) {
            return found;
        }
    }
    return QString();
}

QStringList realesrganModelsIn(const QString &dir)
{
    QStringList models;
    const QDir modelsDir(dir);
    if (!modelsDir.exists()) {
        return models;
    }
    for (const QString &file : modelsDir.entryList({QStringLiteral("*.param")}, QDir::Files, QDir::Name)) {
        models.append(QFileInfo(file).completeBaseName());
    }
    return models;
}

QStringList waifu2xModelsIn(const QString &dir)
{
    QStringList models;
    const QDir modelsDir(dir);
    if (!modelsDir.exists()) {
        return models;
    }
    for (const QString &entry : modelsDir.entryList({QStringLiteral("models-*")}, QDir::Dirs, QDir::Name)) {
        // A usable waifu2x model dir holds *.param/*.bin pairs.
        if (!QDir(modelsDir.absoluteFilePath(entry)).entryList({QStringLiteral("*.param")}, QDir::Files).isEmpty()) {
            models.append(entry);
        }
    }
    return models;
}

// Candidate model locations, most specific first: env dir, next to the
// binary (release-zip layout), then system data dirs (distro packages).
QStringList modelDirCandidates(const char *envName, const QString &program, const QString &shareName, bool modelsSubdir)
{
    QStringList candidates;
    const QString overrideDir = envValue(envName);
    if (!overrideDir.isEmpty()) {
        candidates.append(overrideDir);
        return candidates; // explicit configuration: do not second-guess it
    }
    if (!program.isEmpty()) {
        const QString exeDir = QFileInfo(program).absolutePath();
        candidates.append(modelsSubdir ? QDir(exeDir).absoluteFilePath(QStringLiteral("models")) : exeDir);
    }
    for (const QString &base : QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation)) {
        const QString share = QDir(base).absoluteFilePath(shareName);
        candidates.append(modelsSubdir ? QDir(share).absoluteFilePath(QStringLiteral("models")) : share);
    }
    candidates.removeDuplicates();
    return candidates;
}

std::vector<Backend> detectBackends()
{
    std::vector<Backend> out;
    {
        Backend b;
        b.id = QStringLiteral("realesrgan-ncnn");
        QString problem;
        b.program = findProgram("MCPLIVE_REALESRGAN_PATH", {QStringLiteral("realesrgan-ncnn-vulkan")}, problem);
        if (b.program.isEmpty()) {
            b.detail = problem.isEmpty()
                ? QStringLiteral("realesrgan-ncnn-vulkan not on PATH (set MCPLIVE_REALESRGAN_PATH to the binary)")
                : problem;
        } else {
            for (const QString &candidate :
                 modelDirCandidates("MCPLIVE_REALESRGAN_MODELS", b.program, QStringLiteral("realesrgan-ncnn-vulkan"), true)) {
                QStringList models = realesrganModelsIn(candidate);
                if (!models.isEmpty()) {
                    b.modelsDir = candidate;
                    b.models = models;
                    break;
                }
            }
            if (b.models.isEmpty()) {
                b.detail = QStringLiteral("binary found at %1 but no models/*.param next to it; use the full release zip (binary + models/) "
                                          "or set MCPLIVE_REALESRGAN_MODELS to the models directory")
                               .arg(b.program);
            } else {
                b.available = true;
                b.detail = QStringLiteral("%1, models in %2: %3").arg(b.program, b.modelsDir, b.models.join(QStringLiteral(", ")));
            }
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("waifu2x-ncnn");
        QString problem;
        b.program = findProgram("MCPLIVE_WAIFU2X_PATH", {QStringLiteral("waifu2x-ncnn-vulkan")}, problem);
        if (b.program.isEmpty()) {
            b.detail = problem.isEmpty()
                ? QStringLiteral("waifu2x-ncnn-vulkan not on PATH (set MCPLIVE_WAIFU2X_PATH to the binary)")
                : problem;
        } else {
            for (const QString &candidate :
                 modelDirCandidates("MCPLIVE_WAIFU2X_MODELS", b.program, QStringLiteral("waifu2x-ncnn-vulkan"), false)) {
                QStringList models = waifu2xModelsIn(candidate);
                if (!models.isEmpty()) {
                    b.modelsDir = candidate;
                    b.models = models;
                    break;
                }
            }
            if (b.models.isEmpty()) {
                b.detail = QStringLiteral("binary found at %1 but no models-* directories next to it; use the full release zip "
                                          "(binary + models-cunet/ etc.) or set MCPLIVE_WAIFU2X_MODELS to the directory containing them")
                               .arg(b.program);
            } else {
                b.available = true;
                b.detail = QStringLiteral("%1, models in %2: %3").arg(b.program, b.modelsDir, b.models.join(QStringLiteral(", ")));
            }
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
        entry.insert(QStringLiteral("scales"), QJsonArray{2, 4});
        entry.insert(QStringLiteral("gpu"), QStringLiteral("Vulkan via ncnn; gpu_id -1 forces CPU (much slower)"));
        if (!b.program.isEmpty()) {
            entry.insert(QStringLiteral("program"), b.program);
        }
        if (!b.models.isEmpty()) {
            entry.insert(QStringLiteral("models"), QJsonArray::fromStringList(b.models));
            entry.insert(QStringLiteral("models_dir"), b.modelsDir);
        }
        array.append(entry);
    }
    return array;
}

QString noBackendMessage()
{
    return QStringLiteral("No AI upscale backend is installed, so nothing was upscaled (a plain ffmpeg scale would not be AI upscaling and is not "
                          "substituted). Install one of: (1) Real-ESRGAN ncnn Vulkan release (github.com/xinntao/Real-ESRGAN-ncnn-vulkan): unzip so "
                          "realesrgan-ncnn-vulkan sits next to its models/ folder, put it on PATH or set MCPLIVE_REALESRGAN_PATH (+ MCPLIVE_REALESRGAN_MODELS "
                          "if models live elsewhere); (2) waifu2x ncnn Vulkan release (github.com/nihui/waifu2x-ncnn-vulkan): same layout with models-cunet/ "
                          "etc., on PATH or MCPLIVE_WAIFU2X_PATH (+ MCPLIVE_WAIFU2X_MODELS). Both need a Vulkan GPU for usable speed. "
                          "Call ai_upscale action \"backends\" to see what was detected.");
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
    const QString configured = KdenliveSettings::ffprobepath();
    if (!configured.isEmpty() && QFileInfo::exists(configured)) {
        return configured;
    }
    return QStandardPaths::findExecutable(QStringLiteral("ffprobe"));
}

// ------------------------------------------------------------------ probe

struct Probe {
    bool ok = false;
    QString error;
    bool isImage = false;
    int width = 0;
    int height = 0;
    Fps fps;                       // source fps (project fps fallback)
    double durationSeconds = 0;
    qint64 frameCount = -1;        // -1 = unknown until extraction counts
    bool hasAudio = false;
    QString videoCodec;
    QString pixFmt;
    QString colorTransfer;
};

bool parseRate(const QString &rate, int &num, int &den)
{
    const QStringList parts = rate.split(QLatin1Char('/'));
    if (parts.size() != 2) {
        return false;
    }
    bool okNum = false;
    bool okDen = false;
    num = parts.at(0).toInt(&okNum);
    den = parts.at(1).toInt(&okDen);
    return okNum && okDen && num > 0 && den > 0;
}

Probe probeSource(const QString &ffprobe, const QString &path)
{
    Probe probe;
    probe.fps = projectFps();
    QProcess process;
    process.setProcessEnvironment(scrubbedChildEnvironment());
    process.start(ffprobe,
                  {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-show_format"), QStringLiteral("-show_streams"),
                   QStringLiteral("-of"), QStringLiteral("json"), path});
    process.closeWriteChannel();
    if (!process.waitForStarted(5000)) {
        probe.error = QStringLiteral("ffprobe could not start (%1). Fix the ffprobe path setting or install ffmpeg, then retry.").arg(ffprobe);
        return probe;
    }
    if (!process.waitForFinished(kProbeTimeoutMs)) {
        process.kill();
        process.waitForFinished(5000);
        probe.error = QStringLiteral("ffprobe timed out probing %1 (slow mount?). Check the file with media_probe and retry.").arg(path);
        return probe;
    }
    const QJsonObject root = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
    const QJsonObject format = root.value(QStringLiteral("format")).toObject();
    const QString formatName = format.value(QStringLiteral("format_name")).toString();
    probe.durationSeconds = format.value(QStringLiteral("duration")).toString().toDouble();
    QJsonObject video;
    for (const QJsonValue &value : root.value(QStringLiteral("streams")).toArray()) {
        const QJsonObject stream = value.toObject();
        const QString type = stream.value(QStringLiteral("codec_type")).toString();
        if (type == QLatin1String("audio")) {
            probe.hasAudio = true;
        } else if (type == QLatin1String("video") && video.isEmpty()
                   && stream.value(QStringLiteral("disposition")).toObject().value(QStringLiteral("attached_pic")).toInt() != 1) {
            video = stream;
        }
    }
    if (video.isEmpty()) {
        probe.error = QStringLiteral("%1 has no video stream to upscale (audio-only?). Pick a video or image clip; media_probe shows its streams.").arg(path);
        return probe;
    }
    probe.width = video.value(QStringLiteral("width")).toInt();
    probe.height = video.value(QStringLiteral("height")).toInt();
    probe.videoCodec = video.value(QStringLiteral("codec_name")).toString();
    probe.pixFmt = video.value(QStringLiteral("pix_fmt")).toString();
    probe.colorTransfer = video.value(QStringLiteral("color_transfer")).toString();
    if (probe.width <= 0 || probe.height <= 0) {
        probe.error = QStringLiteral("ffprobe reports no dimensions for %1; the file may be corrupt. Verify it with media_probe / render_validate.").arg(path);
        return probe;
    }
    int num = 0;
    int den = 0;
    if (parseRate(video.value(QStringLiteral("avg_frame_rate")).toString(), num, den)
        || parseRate(video.value(QStringLiteral("r_frame_rate")).toString(), num, den)) {
        probe.fps.num = num;
        probe.fps.den = den;
    }
    const qint64 nbFrames = video.value(QStringLiteral("nb_frames")).toString().toLongLong();
    const double streamDuration = video.value(QStringLiteral("duration")).toString().toDouble();
    if (streamDuration > 0) {
        probe.durationSeconds = streamDuration;
    }
    static const QStringList imageExtensions = {QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"),
                                                QStringLiteral("webp"), QStringLiteral("bmp"), QStringLiteral("tif"),
                                                QStringLiteral("tiff")};
    probe.isImage = imageExtensions.contains(QFileInfo(path).suffix().toLower())
        || formatName.contains(QLatin1String("image2")) || formatName.endsWith(QLatin1String("_pipe"));
    if (probe.isImage) {
        probe.frameCount = 1;
        probe.hasAudio = false;
    } else if (nbFrames > 0) {
        probe.frameCount = nbFrames;
    } else if (probe.durationSeconds > 0) {
        probe.frameCount = qint64(std::llround(probe.durationSeconds * probe.fps.value()));
    }
    probe.ok = true;
    return probe;
}

// --------------------------------------------------------------- estimate
//
// Heuristic only, labelled as such in every response: seconds per frame
// for a 1080p input on a mid-range Vulkan GPU, scaled by input pixels.
// Real speed varies by an order of magnitude with GPU/model/tile size,
// and CPU-only runs are 10-50x slower, hence the wide low/high range.

struct Estimate {
    qint64 frames = -1; // frames that will be processed (-1 unknown)
    int outWidth = 0;
    int outHeight = 0;
    double secondsLow = -1;
    double secondsHigh = -1;
    qint64 tempBytes = -1; // PNG frames in + out, rough
    QStringList warnings;
};

Estimate makeEstimate(const QString &backendId, const QString &model, int scale, int gpuId, bool hasGpuId,
                      const Probe &probe, int maxFrames)
{
    Estimate estimate;
    estimate.outWidth = probe.width * scale;
    estimate.outHeight = probe.height * scale;
    estimate.frames = probe.frameCount;
    if (maxFrames > 0 && (estimate.frames < 0 || estimate.frames > maxFrames)) {
        estimate.frames = maxFrames;
    }
    const double megapixels = double(probe.width) * double(probe.height) / 1000000.0;
    double secondsPerFrame = 0.35; // realesrgan 2x at 1080p
    if (backendId == QLatin1String("realesrgan-ncnn")) {
        secondsPerFrame = scale == 4 ? 0.8 : 0.35;
        if (scale == 2 && model.contains(QLatin1String("x4"))) {
            secondsPerFrame = 0.8; // native 4x inference, downsampled to 2x
            estimate.warnings.append(QStringLiteral("Model %1 is native 4x: scale=2 still runs 4x inference and downsamples, so it costs "
                                                    "about as much as scale=4. A native x2 model would be faster if installed.")
                                         .arg(model));
        }
    } else {
        secondsPerFrame = scale == 4 ? 0.45 : 0.15; // waifu2x 4x = two 2x passes
        if (scale == 4) {
            estimate.warnings.append(QStringLiteral("waifu2x scale=4 runs two 2x passes per frame, roughly doubling the time of scale=2."));
        }
    }
    secondsPerFrame *= std::max(0.05, megapixels / 2.07);
    if (estimate.frames > 0) {
        estimate.secondsLow = estimate.frames * secondsPerFrame * 0.4;
        estimate.secondsHigh = estimate.frames * secondsPerFrame * 3.0;
        // PNG frames on disk: ~1.2 bytes/px in, ~1.2 bytes/px out.
        const double inBytes = double(probe.width) * double(probe.height) * 1.2;
        const double outBytes = double(estimate.outWidth) * double(estimate.outHeight) * 1.2;
        estimate.tempBytes = qint64(estimate.frames * (inBytes + outBytes));
    }
    estimate.warnings.append(
        QStringLiteral("AI upscaling is GPU-heavy and slow: every frame runs a neural network (Vulkan via ncnn). "
                       "The time estimate assumes a mid-range Vulkan GPU; a weaker GPU, large tile size or CPU-only run "
                       "(gpu_id=-1) can be 10-50x slower or run out of VRAM. The job is async: poll ai_upscale status, "
                       "cancel any time; the source file/clip is never modified."));
    if (hasGpuId && gpuId == -1) {
        estimate.warnings.append(QStringLiteral("gpu_id=-1 forces CPU inference: expect this to be extremely slow for video. "
                                                "Omit gpu_id to use the Vulkan GPU unless it is broken."));
    }
    if (maxFrames > 0 && !probe.isImage) {
        estimate.warnings.append(QStringLiteral("max_frames=%1: only the first %1 frame(s) are upscaled, so the output is a short preview, "
                                                "not the full clip. Omit max_frames for the whole clip once speed/quality look right.")
                                     .arg(maxFrames));
    }
    if (estimate.tempBytes > qint64(2) * 1024 * 1024 * 1024) {
        estimate.warnings.append(QStringLiteral("Temporary PNG frames will need roughly %1 GB of free disk in the system temp directory "
                                                "during the job (deleted afterwards). Free space or use max_frames / a shorter clip if that is tight.")
                                     .arg(QString::number(double(estimate.tempBytes) / 1073741824.0, 'f', 1)));
    }
    if (probe.colorTransfer == QLatin1String("smpte2084") || probe.colorTransfer == QLatin1String("arib-std-b67")
        || probe.pixFmt.contains(QLatin1String("10le")) || probe.pixFmt.contains(QLatin1String("12le"))) {
        estimate.warnings.append(QStringLiteral("Source looks HDR / >8-bit (%1, %2): the ncnn models work on 8-bit PNG frames and the output "
                                                "is 8-bit SDR, so HDR grading will not survive the upscale.")
                                     .arg(probe.pixFmt, probe.colorTransfer));
    }
    return estimate;
}

QJsonObject estimateJson(const Estimate &estimate, const Probe &probe, int scale)
{
    QJsonObject out;
    out.insert(QStringLiteral("basis"), QStringLiteral("heuristic, not measured: mid-range Vulkan GPU, scaled by input pixels; "
                                                       "real speed varies widely by GPU/model/tile"));
    out.insert(QStringLiteral("frames"), estimate.frames > 0 ? QJsonValue(estimate.frames) : QJsonValue());
    out.insert(QStringLiteral("input_width"), probe.width);
    out.insert(QStringLiteral("input_height"), probe.height);
    out.insert(QStringLiteral("output_width"), estimate.outWidth);
    out.insert(QStringLiteral("output_height"), estimate.outHeight);
    out.insert(QStringLiteral("scale"), scale);
    out.insert(QStringLiteral("seconds_low"), estimate.secondsLow >= 0 ? QJsonValue(estimate.secondsLow) : QJsonValue());
    out.insert(QStringLiteral("seconds_high"), estimate.secondsHigh >= 0 ? QJsonValue(estimate.secondsHigh) : QJsonValue());
    out.insert(QStringLiteral("temp_disk_bytes"), estimate.tempBytes > 0 ? QJsonValue(estimate.tempBytes) : QJsonValue());
    return out;
}

// ------------------------------------------------------------------ job

struct Job {
    QString id;
    // queued|extracting|upscaling|encoding|done|error|cancelled
    QString state = QStringLiteral("queued");
    QString backend;
    QString model;
    int scale = 2;
    int denoise = -1;
    int tile = 0;
    int gpuId = 0;
    bool hasGpuId = false;
    QString sourcePath;
    QString binId; // source bin clip wire id, empty for path
    QString outputPath;
    QString parentFolderId = QStringLiteral("-1");
    bool addToBin = true;
    bool isImage = false;
    bool hasAudio = false;
    int width = 0;
    int height = 0;
    Fps fps;
    qint64 frameCount = -1; // updated to the extracted count (authoritative)
    int maxFrames = 0;
    qint64 framesDone = 0;  // upscaled frames counted in the output dir
    double progress = -1;   // 0..1, -1 unknown
    double lastMirroredProgress = -2;
    QString error;
    QString logTail;
    QStringList warnings;
    QString outputBinId;   // imported clip wire id, empty when not imported
    QString importError;   // why the finished file was not imported
    qint64 outputBytes = -1;
    std::shared_ptr<QTemporaryDir> tmp;
    QProcess *process = nullptr;
    QTimer *timer = nullptr;     // stage timeout
    QTimer *pollTimer = nullptr; // finished-frame counting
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
            if (job.state == QLatin1String("done") || job.state == QLatin1String("error")
                || job.state == QLatin1String("cancelled")) {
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

void appendLog(Job &job, const QString &chunk)
{
    job.logTail += chunk.right(8192);
    if (job.logTail.size() > 4000) {
        job.logTail = job.logTail.right(4000);
    }
}

QString framesInDir(const std::shared_ptr<Job> &job)
{
    return QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("in"));
}

QString framesOutDir(const std::shared_ptr<Job> &job)
{
    return QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("out"));
}

// Poll-side frame counting (every 0.5-2 s while a job runs):
// QDir::entryList allocated a QString per frame file and stat'ed
// each one just to return .size() -- with tens of thousands of
// frames that is the dominant GUI-thread cost of the poll. Count
// directory entries by name suffix only, no allocation per entry.
// (A subdirectory named "*.png" inside the job's own frame dir
// would be miscounted; frame dirs are created empty by the job and
// only the backend writes frame files into them.)
qint64 countPngFiles(const QString &dir)
{
    qint64 count = 0;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(dir.toStdString(), ec)) {
        const std::string name = entry.path().filename().string();
        if (name.size() > 4 && name.compare(name.size() - 4, 4, ".png") == 0) {
            ++count;
        }
    }
    return count;
}

qint64 countFrames(const QString &dir)
{
    return countPngFiles(dir);
}

// Overall progress: extraction 0-5%, upscale 5-90% by finished frames,
// encode 90-99%. Unknown frame count keeps progress unknown (-1) while
// frames_done still reports real counted frames.
void refreshProgress(const std::shared_ptr<Job> &job)
{
    if (!job->tmp) {
        return; // terminal: frame dirs already dropped
    }
    if (job->state == QLatin1String("upscaling") || job->state == QLatin1String("encoding")) {
        job->framesDone = countFrames(framesOutDir(job));
    }
    if (job->frameCount > 0) {
        const double fraction = std::min(1.0, double(job->framesDone) / double(job->frameCount));
        if (job->state == QLatin1String("extracting")) {
            job->progress = 0.05 * std::min(1.0, double(countFrames(framesInDir(job))) / double(job->frameCount));
        } else if (job->state == QLatin1String("upscaling")) {
            job->progress = 0.05 + 0.85 * fraction;
        } else if (job->state == QLatin1String("encoding")) {
            job->progress = 0.90;
        }
    }
}

// ------------------------------------------------------- JobRegistry mirror
// Same contract as transcribe/render: the generic registry mints the
// job_id, local state stays authoritative for result/import, and
// `jobs cancel` kills the real process via the registry cancel callback
// (marshalled to the GUI thread, which owns QProcess/QTimer).

void mirrorProgress(const std::shared_ptr<Job> &job)
{
    if (job->progress < 0 || std::abs(job->progress - job->lastMirroredProgress) < 0.005) {
        return;
    }
    job->lastMirroredProgress = job->progress;
    QString message = QStringLiteral("upscaling %1x (%2, %3)").arg(job->scale).arg(job->backend, job->state);
    if (job->frameCount > 0) {
        message += QStringLiteral(" frame %1/%2").arg(job->framesDone).arg(job->frameCount);
    }
    JobRegistry::instance().updateProgress(job->id, job->progress, message);
}

void requestCancel(const std::shared_ptr<Job> &job); // defined after finishJob

void finishJob(const std::shared_ptr<Job> &job, const QString &state, const QString &error = QString())
{
    if (job->state == QLatin1String("done") || job->state == QLatin1String("error") || job->state == QLatin1String("cancelled")) {
        return; // terminal is final (cancel/timeout race must not resurrect)
    }
    job->state = state;
    job->error = error;
    job->finishedMs = QDateTime::currentMSecsSinceEpoch();
    if (state == QLatin1String("done")) {
        job->progress = 1.0;
        job->framesDone = job->frameCount > 0 ? job->frameCount : job->framesDone;
    }
    if (job->timer) {
        job->timer->stop();
        job->timer->deleteLater();
        job->timer = nullptr;
    }
    if (job->pollTimer) {
        job->pollTimer->stop();
        job->pollTimer->deleteLater();
        job->pollTimer = nullptr;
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
        result.insert(QStringLiteral("backend"), job->backend);
        result.insert(QStringLiteral("model"), job->model);
        result.insert(QStringLiteral("scale"), job->scale);
        result.insert(QStringLiteral("output_width"), job->width * job->scale);
        result.insert(QStringLiteral("output_height"), job->height * job->scale);
        result.insert(QStringLiteral("frame_count"), job->frameCount);
        if (!job->outputBinId.isEmpty()) {
            result.insert(QStringLiteral("output_bin_id"), job->outputBinId);
        }
        result.insert(QStringLiteral("hint"), QStringLiteral("Full result via ai_upscale action \"result\" with this job_id."));
        registry.complete(job->id, result, QStringLiteral("upscale done"));
    } else if (state == QLatin1String("error")) {
        QJsonObject result;
        result.insert(QStringLiteral("backend"), job->backend);
        result.insert(QStringLiteral("source"), job->sourcePath);
        result.insert(QStringLiteral("output_path"), job->outputPath);
        registry.fail(job->id, error, result);
    } else if (state == QLatin1String("cancelled")) {
        QString ignored;
        registry.cancel(job->id, ignored); // no-op if jobs-cancel got here first
    }
    // Frame dirs can be gigabytes: drop them at the terminal state. The
    // output file was already moved out of the temp dir on success, and
    // a killed process writing into a removed dir is harmless.
    job->tmp.reset();
}

void requestCancel(const std::shared_ptr<Job> &job)
{
    if (job->state == QLatin1String("done") || job->state == QLatin1String("error")
        || job->state == QLatin1String("cancelled")) {
        return;
    }
    if (job->process) {
        job->process->kill();
    }
    finishJob(job, QStringLiteral("cancelled"));
}

// ------------------------------------------------------------ job chain

void startProcess(const std::shared_ptr<Job> &job, const QString &stage, const QString &program,
                  const QStringList &arguments, int timeoutMs,
                  const std::function<void(int, QProcess::ExitStatus)> &onFinished)
{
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
    job->process = process;
    process->setProcessChannelMode(QProcess::MergedChannels);
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [job, process]() {
        appendLog(*job, QString::fromUtf8(process->readAllStandardOutput()));
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [job, onFinished](int exitCode, QProcess::ExitStatus status) {
                         if (job->state == QLatin1String("cancelled") || job->state == QLatin1String("error")
                             || job->state == QLatin1String("done")) {
                             return; // timeout/cancel already finished the job
                         }
                         onFinished(exitCode, status);
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job, stage, program](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && job->state != QLatin1String("cancelled")) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Failed to start %1 (%2). Check the install (ai_upscale action \"backends\"). Log: %3")
                          .arg(stage, program, job->logTail.right(500)));
        }
    });
    auto *timer = new QTimer();
    job->timer = timer;
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [job, stage, process, timeoutMs]() {
        process->kill();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("AI upscale %1 timed out after %2 h and was killed; no output was written. Try max_frames to gauge speed, "
                                 "scale=2, a smaller tile, or a shorter clip. Log tail: %3")
                      .arg(stage)
                      .arg(timeoutMs / 3600000)
                      .arg(job->logTail.right(500)));
    });
    timer->start(timeoutMs);
    process->setProcessEnvironment(scrubbedChildEnvironment());
    process->start(program, arguments);
    process->closeWriteChannel();
}

void startPolling(const std::shared_ptr<Job> &job)
{
    if (job->pollTimer) {
        return;
    }
    auto *timer = new QTimer();
    job->pollTimer = timer;
    QObject::connect(timer, &QTimer::timeout, timer, [job]() {
        refreshProgress(job);
        mirrorProgress(job);
    });
    timer->start(kPollIntervalMs);
}

void runUpscale(const std::shared_ptr<Job> &job, const Backend &backend);
void runEncode(const std::shared_ptr<Job> &job);

// Import the finished file as a new bin clip, one undo step. Failure to
// import (project closed mid-job, duplicate, model error) does not fail
// the job: the output file exists and importError says how to add it.
void importResult(const std::shared_ptr<Job> &job)
{
    if (!job->addToBin) {
        return;
    }
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    KdenliveDoc *doc = pCore ? pCore->currentDoc() : nullptr;
    if (!model || !doc) {
        job->importError = QStringLiteral("No project was open when the upscale finished, so the output was not imported. "
                                          "Open a project and bin_import %1 to add it.")
                               .arg(job->outputPath);
        return;
    }
    if (model->urlExists(job->outputPath)) {
        job->importError = QStringLiteral("Output %1 is already in the project bin, so no duplicate clip was created.").arg(job->outputPath);
        return;
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    const QString binId = ClipCreator::createClipFromFile(job->outputPath, job->parentFolderId, model, undo, redo);
    if (binId.isEmpty() || binId == QLatin1String("-1")) {
        job->importError = QStringLiteral("Clip creation failed for %1 (unsupported or unreadable media?). The file is on disk; "
                                          "probe it with media_probe, then bin_import it manually.")
                               .arg(job->outputPath);
        return;
    }
    pCore->pushUndo(undo, redo, QStringLiteral("AI upscale clip"));
    doc->setModified(true);
    job->outputBinId = QString(QLatin1String("bin:") + binId);
    if (auto clip = model->getClipByBinID(binId)) {
        const QString controlUuid = normalizeUuidString(clip->getControlUuid());
        if (!controlUuid.isEmpty()) {
            job->outputBinId = QString(QLatin1String("bin:") + controlUuid);
        }
    }
}

// Move the encoded temp file to output_path. Only here is an existing
// output (overwrite=true, confirmed) replaced, so a cancelled/failed
// job never destroys or partially writes the target.
bool moveOutput(const std::shared_ptr<Job> &job, const QString &encodedPath, QString &error)
{
    // The temp dir is deleted when the job finishes, so on failure the
    // finished file is rescued next to the intended output first.
    auto fail = [&job, &encodedPath, &error](const QString &reason) {
        const QString rescuePath = job->outputPath + QStringLiteral(".upscaled-partial");
        if (!QFileInfo::exists(rescuePath) && QFile::copy(encodedPath, rescuePath)) {
            error = QStringLiteral("%1 The finished file was rescued to %2; rename it manually.").arg(reason, rescuePath);
        } else {
            error = QStringLiteral("%1 Rescuing it next to the output also failed; free space / fix permissions and rerun. "
                                   "The source is untouched.")
                        .arg(reason);
        }
        return false;
    };
    if (QFileInfo::exists(job->outputPath) && !QFile::remove(job->outputPath)) {
        return fail(QStringLiteral("Could not replace existing output %1 (locked or read-only?).").arg(job->outputPath));
    }
    if (QFile::rename(encodedPath, job->outputPath)) {
        return true;
    }
    // Cross-filesystem temp dir: copy, then remove the temp copy.
    if (QFile::copy(encodedPath, job->outputPath)) {
        QFile::remove(encodedPath);
        return true;
    }
    return fail(QStringLiteral("Could not move the upscaled file to %1 (disk full or permissions?).").arg(job->outputPath));
}

void runEncode(const std::shared_ptr<Job> &job)
{
    job->state = QStringLiteral("encoding");
    refreshProgress(job);
    mirrorProgress(job);
    const QString suffix = QFileInfo(job->outputPath).suffix().toLower();
    const QString encodedPath = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("encoded.") + suffix);
    const QString pattern = QDir(framesOutDir(job)).absoluteFilePath(QStringLiteral("frame_%06d.png"));
    QStringList arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y")};
    if (job->isImage) {
        arguments << QStringLiteral("-i") << pattern << QStringLiteral("-frames:v") << QStringLiteral("1");
    } else {
        arguments << QStringLiteral("-framerate")
                  << QStringLiteral("%1/%2").arg(job->fps.num).arg(job->fps.den)
                  << QStringLiteral("-i") << pattern;
        if (job->hasAudio) {
            arguments << QStringLiteral("-i") << job->sourcePath
                      << QStringLiteral("-map") << QStringLiteral("0:v:0")
                      << QStringLiteral("-map") << QStringLiteral("1:a?")
                      << QStringLiteral("-c:a") << QStringLiteral("copy");
            if (job->maxFrames > 0) {
                arguments << QStringLiteral("-t")
                          << QString::number(double(job->frameCount) / job->fps.value(), 'f', 3);
            }
        }
        if (suffix == QLatin1String("webm")) {
            arguments << QStringLiteral("-c:v") << QStringLiteral("libvpx-vp9")
                      << QStringLiteral("-b:v") << QStringLiteral("0")
                      << QStringLiteral("-crf") << QStringLiteral("24")
                      << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p");
        } else {
            arguments << QStringLiteral("-c:v") << QStringLiteral("libx264")
                      << QStringLiteral("-preset") << QStringLiteral("medium")
                      << QStringLiteral("-crf") << QStringLiteral("16")
                      << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p");
            if (suffix == QLatin1String("mp4") || suffix == QLatin1String("mov")) {
                arguments << QStringLiteral("-movflags") << QStringLiteral("+faststart");
            }
        }
    }
    arguments << encodedPath;
    startProcess(job, QStringLiteral("encoding"), ffmpegProgram(), arguments, kEncodeTimeoutMs,
                 [job, encodedPath](int exitCode, QProcess::ExitStatus status) {
                     if (status == QProcess::CrashExit || exitCode != 0 || !QFileInfo::exists(encodedPath)
                         || QFileInfo(encodedPath).size() == 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("ffmpeg re-encode of the upscaled frames failed (exit %1); no output was written. "
                                                  "If the log names a missing encoder (libx264/libvpx-vp9), pick another output extension. Log tail: %2")
                                       .arg(exitCode)
                                       .arg(job->logTail.right(800)));
                         return;
                     }
                     QString error;
                     if (!moveOutput(job, encodedPath, error)) {
                         // Keep the temp dir alive would lose the file on
                         // finishJob cleanup; surface the path in the error
                         // before that, and do not claim success.
                         finishJob(job, QStringLiteral("error"), error);
                         return;
                     }
                     job->outputBytes = QFileInfo(job->outputPath).size();
                     importResult(job);
                     finishJob(job, QStringLiteral("done"));
                 });
}

void runUpscale(const std::shared_ptr<Job> &job, const Backend &backend)
{
    job->state = QStringLiteral("upscaling");
    refreshProgress(job);
    mirrorProgress(job);
    QStringList arguments = {QStringLiteral("-i"), framesInDir(job), QStringLiteral("-o"), framesOutDir(job),
                             QStringLiteral("-s"), QString::number(job->scale), QStringLiteral("-f"), QStringLiteral("png"),
                             QStringLiteral("-v")};
    if (backend.id == QLatin1String("realesrgan-ncnn")) {
        arguments << QStringLiteral("-n") << job->model << QStringLiteral("-m") << backend.modelsDir;
    } else {
        arguments << QStringLiteral("-n") << QString::number(job->denoise)
                  << QStringLiteral("-m") << QDir(backend.modelsDir).absoluteFilePath(job->model);
    }
    if (job->tile > 0) {
        arguments << QStringLiteral("-t") << QString::number(job->tile);
    }
    if (job->hasGpuId) {
        arguments << QStringLiteral("-g") << QString::number(job->gpuId);
    }
    startProcess(job, QStringLiteral("upscaling"), backend.program, arguments, kUpscaleTimeoutMs,
                 [job](int exitCode, QProcess::ExitStatus status) {
                     refreshProgress(job);
                     if (status == QProcess::CrashExit || exitCode != 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("AI upscale failed (exit %1) after %2/%3 frame(s); no output was written and the source is "
                                                  "untouched. Common causes: no Vulkan GPU/driver, out of VRAM (try a smaller \"tile\", e.g. 256, "
                                                  "or scale=2), or a model/scale mismatch. Log tail: %4")
                                       .arg(exitCode)
                                       .arg(job->framesDone)
                                       .arg(job->frameCount)
                                       .arg(job->logTail.right(800)));
                         return;
                     }
                     if (job->frameCount > 0 && job->framesDone < job->frameCount) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("Upscaler exited cleanly but produced only %1 of %2 frame(s); refusing to encode an "
                                                  "incomplete clip. Check the log tail and retry, possibly with a smaller \"tile\". Log tail: %3")
                                       .arg(job->framesDone)
                                       .arg(job->frameCount)
                                       .arg(job->logTail.right(800)));
                         return;
                     }
                     runEncode(job);
                 });
}

void runExtract(const std::shared_ptr<Job> &job, const Backend &backend)
{
    job->state = QStringLiteral("extracting");
    JobRegistry::instance().markRunning(job->id, QStringLiteral("extracting frames (ffmpeg)"));
    startPolling(job);
    QStringList arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"),
                             QStringLiteral("-i"), job->sourcePath, QStringLiteral("-map"), QStringLiteral("0:v:0")};
    if (job->isImage) {
        arguments << QStringLiteral("-frames:v") << QStringLiteral("1");
    } else if (job->maxFrames > 0) {
        arguments << QStringLiteral("-frames:v") << QString::number(job->maxFrames);
    }
    arguments << QDir(framesInDir(job)).absoluteFilePath(QStringLiteral("frame_%06d.png"));
    startProcess(job, QStringLiteral("frame extraction"), ffmpegProgram(), arguments, kExtractTimeoutMs,
                 [job, backend](int exitCode, QProcess::ExitStatus status) {
                     const qint64 extracted = countFrames(framesInDir(job));
                     if (status == QProcess::CrashExit || exitCode != 0 || extracted == 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("ffmpeg could not extract frames from %1 (exit %2, %3 frame(s) written). "
                                                  "Verify the file with media_probe. Log tail: %4")
                                       .arg(job->sourcePath)
                                       .arg(exitCode)
                                       .arg(extracted)
                                       .arg(job->logTail.right(500)));
                         return;
                     }
                     // Extracted count is authoritative (probe nb_frames
                     // is often absent or wrong in mkv/webm).
                     job->frameCount = extracted;
                     runUpscale(job, backend);
                 });
}

// ---------------------------------------------------------------- actions

QString defaultModel(const Backend &backend)
{
    if (backend.id == QLatin1String("realesrgan-ncnn")) {
        for (const QString &preferred : {QStringLiteral("realesrgan-x4plus"), QStringLiteral("realesrgan-x4plus-anime")}) {
            if (backend.models.contains(preferred)) {
                return preferred;
            }
        }
    } else if (backend.models.contains(QStringLiteral("models-cunet"))) {
        return QStringLiteral("models-cunet");
    }
    return backend.models.isEmpty() ? QString() : backend.models.first();
}

ToolResult startJob(const QJsonObject &args)
{
    const Source source = resolveSource(args);
    if (!source.ok) {
        return source.error;
    }
    ToolResult error;
    int scale = 2;
    int denoise = -1;
    int tile = 0;
    int gpuId = 0;
    int maxFrames = 0;
    if (!intArg(args, QStringLiteral("scale"), 2, 2, 4, scale, error)
        || !intArg(args, QStringLiteral("denoise"), -1, -1, 3, denoise, error)
        || !intArg(args, QStringLiteral("tile"), 0, 0, 4096, tile, error)
        || !intArg(args, QStringLiteral("gpu_id"), 0, -1, 15, gpuId, error)
        || !intArg(args, QStringLiteral("max_frames"), 0, 0, 10000000, maxFrames, error)) {
        return error;
    }
    if (scale != 2 && scale != 4) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"scale\" must be 2 or 4 (got %1). The ncnn models upscale by 2x steps; "
                                         "run scale=2 twice on the result only if you really need an intermediate model pass.")
                              .arg(scale));
    }
    const bool hasGpuId = args.contains(QStringLiteral("gpu_id")) && !args.value(QStringLiteral("gpu_id")).isNull();
    const bool hasDenoise = args.contains(QStringLiteral("denoise")) && !args.value(QStringLiteral("denoise")).isNull();
    const bool overwrite = args.value(QStringLiteral("overwrite")).toBool(false);
    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool(false);
    const bool addToBinExplicit = args.contains(QStringLiteral("add_to_bin"));
    const bool addToBin = args.value(QStringLiteral("add_to_bin")).toBool(true);
    const QString wantedBackend = args.value(QStringLiteral("backend")).toString().trimmed();
    QString model = args.value(QStringLiteral("model")).toString().trimmed();

    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_upscale"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_upscale"));
    }
    const std::vector<Backend> backends = detectBackends();
    if (dryRun) {
        bool available = false;
        for (const Backend &b : backends) {
            available = available || (b.available && (wantedBackend.isEmpty() || b.id == wantedBackend));
        }
        QJsonObject extra;
        extra.insert(QStringLiteral("scale"), scale);
        extra.insert(QStringLiteral("source"), source.path);
        return AiContract::dryPlan(QStringLiteral("ai_upscale"), wantedBackend, available, backendsJson(backends), extra);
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
                              QStringLiteral("Unknown backend \"%1\". Valid: realesrgan-ncnn, waifu2x-ncnn (or omit to autodetect).")
                                  .arg(wantedBackend));
        }
        if (!chosen->available) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"),
                              QStringLiteral("Backend \"%1\" is not available: %2. %3").arg(chosen->id, chosen->detail, noBackendMessage()), extra);
        }
    } else {
        // Real-ESRGAN first (general video/photo), waifu2x for anime.
        for (const Backend &b : backends) {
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

    if (model.isEmpty()) {
        model = defaultModel(*chosen);
    } else if (!chosen->models.contains(model)) {
        QJsonObject extra;
        extra.insert(QStringLiteral("backends"), backendsJson(backends));
        return codedError(QStringLiteral("model_not_installed"),
                          QStringLiteral("Model \"%1\" is not installed for backend %2. Installed: %3. Pass one of those as \"model\", "
                                         "or add the model files next to the binary (see ai_upscale action \"backends\").")
                              .arg(model, chosen->id, chosen->models.join(QStringLiteral(", "))),
                          extra);
    }
    if (chosen->id == QLatin1String("realesrgan-ncnn")) {
        if (hasDenoise) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"denoise\" only applies to waifu2x-ncnn; Real-ESRGAN models denoise as part of the model. "
                                             "Omit \"denoise\" or pass backend=\"waifu2x-ncnn\"."));
        }
        if (scale == 4 && model.contains(QLatin1String("x2"))) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Model %1 is native 2x and cannot produce scale=4. Use scale=2, or an x4 model (%2).")
                                  .arg(model, chosen->models.join(QStringLiteral(", "))));
        }
    } else if (model.contains(QLatin1String("upconv")) && denoise > 1) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("waifu2x model %1 supports denoise -1..1 (got %2). Use models-cunet for denoise up to 3.")
                              .arg(model)
                              .arg(denoise));
    }

    const QString ffmpeg = ffmpegProgram();
    const QString ffprobe = ffprobeProgram();
    if (ffmpeg.isEmpty() || ffprobe.isEmpty()) {
        return codedError(QStringLiteral("no_ffmpeg"),
                          QStringLiteral("ffmpeg/ffprobe were not found (Kdenlive ffmpegpath/ffprobepath settings / PATH); ai_upscale needs them to "
                                         "extract and re-encode frames. Install ffmpeg or fix the settings, then retry."));
    }
    const Probe probe = probeSource(ffprobe, source.path);
    if (!probe.ok) {
        return codedError(QStringLiteral("probe_failed"), probe.error);
    }

    // Output path: explicit, or <source>-upscale<scale>x.<ext> alongside.
    QString outputPath = args.value(QStringLiteral("output_path")).toString().trimmed();
    if (outputPath.isEmpty()) {
        const QFileInfo sourceInfo(source.path);
        const QString suffix = probe.isImage ? sourceInfo.suffix().toLower() : QStringLiteral("mp4");
        outputPath = sourceInfo.absoluteDir().absoluteFilePath(
            QStringLiteral("%1-upscale%2x.%3").arg(sourceInfo.completeBaseName()).arg(scale).arg(suffix));
    }
    const QFileInfo outputInfo(outputPath);
    outputPath = outputInfo.absoluteFilePath();
    static const QStringList videoExtensions = {QStringLiteral("mp4"), QStringLiteral("mov"), QStringLiteral("mkv"),
                                                QStringLiteral("webm")};
    static const QStringList imageExtensions = {QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"),
                                                QStringLiteral("webp")};
    const QString outputSuffix = outputInfo.suffix().toLower();
    if (probe.isImage && !imageExtensions.contains(outputSuffix)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Source is a still image, so \"output_path\" must end in .png/.jpg/.jpeg/.webp (got '%1').").arg(outputPath));
    }
    if (!probe.isImage && !videoExtensions.contains(outputSuffix)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Source is video, so \"output_path\" must end in .mp4/.mov/.mkv/.webm (got '%1').").arg(outputPath));
    }
    if (!pathAllowed(outputPath, true)) {
        QJsonObject extra;
        extra.insert(QStringLiteral("path"), outputPath);
        return codedError(QStringLiteral("path_not_allowed"),
                          QStringLiteral("Output path '%1' is outside the allowed roots for writing. Use a path under an allowed root "
                                         "(MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.")
                              .arg(outputPath),
                          extra);
    }
    if (!outputInfo.absoluteDir().exists()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Output directory '%1' does not exist. Create it or pick another \"output_path\" and retry.")
                              .arg(outputInfo.absolutePath()));
    }
    if (outputPath == QFileInfo(source.path).absoluteFilePath()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"output_path\" must differ from the source file; ai_upscale never overwrites its input. "
                                         "Pick another output_path (the default adds -upscale%1x).")
                              .arg(scale));
    }
    if (outputInfo.exists() && !overwrite) {
        return codedError(QStringLiteral("output_exists"),
                          QStringLiteral("'%1' already exists and overwrite=false (the default). Pick another \"output_path\", or repeat with "
                                         "overwrite=true — that is destructive and will require confirmation (confirm_token/elicitation).")
                              .arg(outputPath));
    }
    if (outputInfo.exists() && overwrite
        && args.value(QStringLiteral("confirm_token")).toString().isEmpty() && !elicitationConfirmedForCurrentCall()) {
        // Defense in depth, same as render: the permission gate runs the
        // confirm flow for ai_upscale+overwrite (integrator classification).
        return codedError(QStringLiteral("confirmation_required"),
                          QStringLiteral("Overwriting '%1' needs confirmation. Repeat the identical call and approve the confirmation / "
                                         "pass the issued confirm_token.")
                              .arg(outputPath));
    }
    for (const auto &running : jobs()) {
        if (running->outputPath == outputPath
            && (running->state == QLatin1String("queued") || running->state == QLatin1String("extracting")
                || running->state == QLatin1String("upscaling") || running->state == QLatin1String("encoding"))) {
            return codedError(QStringLiteral("already_running"),
                              QStringLiteral("Job %1 is already upscaling to '%2'. Wait for it (ai_upscale action \"status\"), cancel it, "
                                             "or pick another output_path.")
                                  .arg(running->id, outputPath));
        }
    }
    const bool projectOpen = pCore && pCore->currentDoc() != nullptr;
    if (addToBin && addToBinExplicit && !projectOpen) {
        return codedError(QStringLiteral("no_project"),
                          QStringLiteral("add_to_bin=true needs an open project to import the result into. Open a project first "
                                         "(project tool action \"open\"/\"new\"), or pass add_to_bin=false to only write the file."));
    }

    const Estimate estimate = makeEstimate(chosen->id, model, scale, gpuId, hasGpuId, probe, maxFrames);
    QStringList warnings = estimate.warnings;
    if (addToBin && !projectOpen) {
        warnings.append(QStringLiteral("No project is open, so the finished file will not be imported into a bin; "
                                       "bin_import it later or open a project before starting."));
    }
    const qint64 diskFree = QStorageInfo(QDir::tempPath()).bytesAvailable();
    if (estimate.tempBytes > 0 && diskFree > 0 && diskFree < estimate.tempBytes) {
        warnings.append(QStringLiteral("Temp directory %1 has about %2 GB free, less than the roughly %3 GB of PNG frames this job "
                                       "may need; it can fail midway with a full disk. Free space, shorten the clip, or use max_frames.")
                            .arg(QDir::tempPath())
                            .arg(QString::number(double(diskFree) / 1073741824.0, 'f', 1),
                                 QString::number(double(estimate.tempBytes) / 1073741824.0, 'f', 1)));
    }

    QJsonObject plan;
    plan.insert(QStringLiteral("action"), QStringLiteral("start"));
    plan.insert(QStringLiteral("backend"), chosen->id);
    plan.insert(QStringLiteral("model"), model);
    plan.insert(QStringLiteral("scale"), scale);
    if (chosen->id == QLatin1String("waifu2x-ncnn")) {
        plan.insert(QStringLiteral("denoise"), denoise);
    }
    plan.insert(QStringLiteral("source"), source.path);
    if (!source.binId.isEmpty()) {
        plan.insert(QStringLiteral("bin_id"), source.binId);
    }
    plan.insert(QStringLiteral("output_path"), outputPath);
    plan.insert(QStringLiteral("is_image"), probe.isImage);
    plan.insert(QStringLiteral("has_audio"), probe.hasAudio);
    plan.insert(QStringLiteral("fps"), probe.fps.json());
    plan.insert(QStringLiteral("duration_seconds"), probe.durationSeconds);
    plan.insert(QStringLiteral("duration_frames"),
                probe.frameCount > 0 ? QJsonValue(probe.frameCount) : QJsonValue());
    plan.insert(QStringLiteral("estimate"), estimateJson(estimate, probe, scale));
    plan.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(warnings));
    plan.insert(QStringLiteral("add_to_bin"), addToBin && projectOpen);
    plan.insert(QStringLiteral("overwrite"), overwrite);

    if (dryRun) {
        plan.insert(QStringLiteral("dry_run"), true);
        plan.insert(QStringLiteral("hint"),
                    QStringLiteral("Dry run: nothing upscaled, no job started. Check the estimate/warnings (GPU time!), then repeat "
                                   "without dry_run to start. Tip: max_frames=30 first gauges real speed on this machine."));
        return ToolResult::ok(plan);
    }

    auto job = std::make_shared<Job>();
    job->backend = chosen->id;
    job->model = model;
    job->scale = scale;
    job->denoise = denoise;
    job->tile = tile;
    job->gpuId = gpuId;
    job->hasGpuId = hasGpuId;
    job->sourcePath = source.path;
    job->binId = source.binId;
    job->outputPath = outputPath;
    job->parentFolderId = source.parentFolderId;
    job->addToBin = addToBin;
    job->isImage = probe.isImage;
    job->hasAudio = probe.hasAudio;
    job->width = probe.width;
    job->height = probe.height;
    job->fps = probe.fps;
    job->frameCount = estimate.frames;
    job->maxFrames = maxFrames;
    job->warnings = warnings;
    job->startedMs = QDateTime::currentMSecsSinceEpoch();
    job->tmp = std::make_shared<QTemporaryDir>();
    if (!job->tmp->isValid() || !QDir(job->tmp->path()).mkpath(QStringLiteral("in"))
        || !QDir(job->tmp->path()).mkpath(QStringLiteral("out"))) {
        return codedError(QStringLiteral("io_error"),
                          QStringLiteral("Could not create a temporary directory for the upscale job (temp space/permissions?)."));
    }
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("backend"), job->backend);
        detail.insert(QStringLiteral("model"), job->model);
        detail.insert(QStringLiteral("scale"), job->scale);
        detail.insert(QStringLiteral("source"), job->sourcePath);
        detail.insert(QStringLiteral("output_path"), job->outputPath);
        if (!job->binId.isEmpty()) {
            detail.insert(QStringLiteral("bin_id"), job->binId);
        }
        std::weak_ptr<Job> weak = job;
        job->id = JobRegistry::instance().create(QStringLiteral("ai_upscale"), detail, [weak]() {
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
    const Backend backendCopy = *chosen;
    runExtract(job, backendCopy);

    QJsonObject out = plan;
    out.insert(QStringLiteral("dry_run"), false);
    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("state"), job->state);
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Poll ai_upscale action \"status\" with this job_id (frames_done/frame_count), then action \"result\". "
                              "On completion the output is imported as a new bin clip (one undo step) unless add_to_bin=false. "
                              "Cancel with ai_upscale action \"cancel\" or the jobs tool; cancelling writes no output."));
    return ToolResult::ok(out);
}

std::shared_ptr<Job> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (the job:<uuid> returned by ai_upscale action \"start\")."));
        return nullptr;
    }
    auto it = jobs().find(jobId);
    if (it == jobs().end()) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No ai_upscale job \"%1\" in this session (jobs are in-memory and pruned). Start a new one with ai_upscale action \"start\".")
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
    out.insert(QStringLiteral("backend"), job.backend);
    out.insert(QStringLiteral("model"), job.model);
    out.insert(QStringLiteral("scale"), job.scale);
    out.insert(QStringLiteral("source"), job.sourcePath);
    if (!job.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.binId);
    }
    out.insert(QStringLiteral("output_path"), job.outputPath);
    out.insert(QStringLiteral("input_width"), job.width);
    out.insert(QStringLiteral("input_height"), job.height);
    out.insert(QStringLiteral("output_width"), job.width * job.scale);
    out.insert(QStringLiteral("output_height"), job.height * job.scale);
    out.insert(QStringLiteral("frame_count"), job.frameCount > 0 ? QJsonValue(job.frameCount) : QJsonValue());
    out.insert(QStringLiteral("frames_done"), job.framesDone);
    out.insert(QStringLiteral("progress"), job.progress < 0 ? QJsonValue() : QJsonValue(job.progress));
    out.insert(QStringLiteral("elapsed_seconds"),
               double((job.finishedMs > 0 ? job.finishedMs : QDateTime::currentMSecsSinceEpoch()) - job.startedMs) / 1000.0);
    out.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(job.warnings));
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    return out;
}

QJsonObject jobResultJson(const Job &job)
{
    QJsonObject out = jobStatusJson(job);
    out.insert(QStringLiteral("is_image"), job.isImage);
    out.insert(QStringLiteral("has_audio"), job.hasAudio);
    out.insert(QStringLiteral("fps"), job.fps.json());
    out.insert(QStringLiteral("duration_frames"), job.frameCount > 0 ? QJsonValue(job.frameCount) : QJsonValue());
    out.insert(QStringLiteral("duration_seconds"),
               job.frameCount > 0 ? QJsonValue(double(job.frameCount) / job.fps.value()) : QJsonValue());
    out.insert(QStringLiteral("output_bytes"), job.outputBytes > 0 ? QJsonValue(job.outputBytes) : QJsonValue());
    out.insert(QStringLiteral("imported"), !job.outputBinId.isEmpty());
    if (!job.outputBinId.isEmpty()) {
        out.insert(QStringLiteral("output_bin_id"), job.outputBinId);
    }
    if (!job.importError.isEmpty()) {
        out.insert(QStringLiteral("import_error"), job.importError);
    }
    return out;
}

ToolResult aiUpscale(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("backends"), backendsJson(detectBackends()));
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        out.insert(QStringLiteral("ffmpeg"), ffmpegProgram());
        out.insert(QStringLiteral("ffprobe"), ffprobeProgram());
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("A backend is available only with binary + models present. Nothing is downloaded automatically. "
                                  "Install steps are in the no_backend error of ai_upscale start; scales are 2 and 4."));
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
        refreshProgress(job);
        QJsonObject out = jobStatusJson(*job);
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("cancel")) {
        if (job->state == QLatin1String("done") || job->state == QLatin1String("error")
            || job->state == QLatin1String("cancelled")) {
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
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Cancelled: no output file was written and the source clip/file is untouched."));
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("result")) {
        if (job->state == QLatin1String("error")) {
            return codedError(QStringLiteral("upscale_failed"), job->error, jobStatusJson(*job));
        }
        if (job->state == QLatin1String("cancelled")) {
            return codedError(QStringLiteral("cancelled"),
                              QStringLiteral("Job %1 was cancelled; no output was written. Start a new upscale with ai_upscale action \"start\".")
                                  .arg(job->id),
                              jobStatusJson(*job));
        }
        if (job->state != QLatin1String("done")) {
            const QString frames = job->frameCount > 0
                ? QStringLiteral(" (%1/%2 frame(s) upscaled)").arg(job->framesDone).arg(job->frameCount)
                : QStringLiteral(" (%1 frame(s) upscaled so far)").arg(job->framesDone);
            return codedError(QStringLiteral("not_ready"),
                              QStringLiteral("Job %1 is still %2%3. Poll ai_upscale action \"status\" until state is \"done\", then call \"result\".")
                                  .arg(job->id, job->state, frames),
                              jobStatusJson(*job));
        }
        QJsonObject out = jobResultJson(*job);
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("note"),
                   job->outputBinId.isEmpty()
                       ? QStringLiteral("Output file written; it was not imported into the bin (see import_error, or add_to_bin=false). "
                                        "The source clip is unchanged.")
                       : QStringLiteral("Output imported as a NEW bin clip (output_bin_id), in the same folder as the source clip, as one undo "
                                        "step; undo removes the bin clip, not the output file. The source clip is unchanged. Insert the new "
                                        "clip on the timeline to use it."));
        return ToolResult::ok(out);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_upscale action '%1'. Valid actions: backends, start, status, result, cancel.").arg(action));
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

void registerAiUpscaleTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("backends: report detected Real-ESRGAN/waifu2x ncnn backends. "
                                             "start: begin async AI upscale of bin_id|path (scale 2|4) -> job_id + estimate/warnings. "
                                             "status/result/cancel: by job_id."));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("backends"), QStringLiteral("start"), QStringLiteral("status"),
                                                     QStringLiteral("result"), QStringLiteral("cancel")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("bin_id"), prop(QStringLiteral("string"), QStringLiteral("bin:<uuid> from bin_list. Mutually exclusive with path.")));
    properties.insert(QStringLiteral("path"),
                      prop(QStringLiteral("string"), QStringLiteral("Video or image file to upscale (inside allowed roots). Mutually exclusive with bin_id.")));
    QJsonObject scale = intProp(QStringLiteral("Upscale factor: 2 or 4 (default 2). 4x costs much more GPU time than 2x."), 2, 4);
    scale.insert(QStringLiteral("enum"), QJsonArray{2, 4});
    properties.insert(QStringLiteral("scale"), scale);
    QJsonObject backend = prop(QStringLiteral("string"),
                               QStringLiteral("Force a backend; omit to autodetect (Real-ESRGAN first, then waifu2x)."));
    backend.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("realesrgan-ncnn"), QStringLiteral("waifu2x-ncnn"), QStringLiteral("cloud")});
    properties.insert(QStringLiteral("backend"), backend);
    properties.insert(QStringLiteral("model"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Installed model name (see action \"backends\"; e.g. realesrgan-x4plus, realesrgan-x4plus-anime, "
                                          "models-cunet). Omit for the backend default.")));
    properties.insert(QStringLiteral("output_path"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Output file inside write allowed-roots (.mp4/.mov/.mkv/.webm video, .png/.jpg/.webp image). "
                                          "Default: <source>-upscale<scale>x next to the source. Never the source path itself.")));
    properties.insert(QStringLiteral("denoise"),
                      intProp(QStringLiteral("waifu2x only: denoise level -1 (none, default) to 3 (models-cunet; upconv models -1..1)."), -1, 3));
    properties.insert(QStringLiteral("tile"),
                      intProp(QStringLiteral("ncnn tile size; 0 = auto (default). Smaller (e.g. 256) uses less VRAM, slower."), 0, 4096));
    properties.insert(QStringLiteral("gpu_id"),
                      intProp(QStringLiteral("Vulkan GPU id; omit for auto, -1 forces CPU (extremely slow for video)."), -1, 15));
    properties.insert(QStringLiteral("max_frames"),
                      intProp(QStringLiteral("Only upscale the first N frames (0 = whole clip, default). Use e.g. 30 to gauge speed/quality first; "
                                             "output is then a short preview."), 0, 10000000));
    properties.insert(QStringLiteral("add_to_bin"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Import the finished output as a new bin clip, one undo step (default true when a project is open).")));
    properties.insert(QStringLiteral("overwrite"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Overwrite existing output (default false; true needs confirmation).")));
    properties.insert(QStringLiteral("dry_run"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Plan start (probe + estimate + warnings) without upscaling or starting a job.")));
    properties.insert(QStringLiteral("confirm_token"),
                      prop(QStringLiteral("string"), QStringLiteral("Single-use token from a confirmation_required response.")));
    properties.insert(QStringLiteral("expected_revision"),
                      prop(QStringLiteral("integer"), QStringLiteral("Accepted for consistency; the job snapshots the source file path.")));
    properties.insert(QStringLiteral("allow_cloud"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Explicit opt-in for backend \"cloud\" (no cloud upscale backend is configured; without it cloud is refused).")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from ai_upscale start (status/result/cancel).")));

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    schema.insert(QStringLiteral("additionalProperties"), false);

    ToolDef def;
    def.name = QStringLiteral("ai_upscale");
    def.title = QStringLiteral("AI upscale clip");
    def.description = QStringLiteral("AI-upscale a bin clip or media file (video or still image) 2x/4x as an async job: backends reports detected "
                                     "Real-ESRGAN / waifu2x ncnn-Vulkan installs, start {bin_id|path, scale} -> job_id with a GPU-time estimate and "
                                     "warnings (dry_run plans without running), poll status (frames_done/frame_count), fetch result. The output is a new "
                                     "file imported as a new bin clip in one undo step; the source is never modified and cancel/failure writes no output. "
                                     "With no backend installed it errors honestly (no_backend) with install steps instead of faking an ffmpeg scale.");
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), true);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_upscale"), args, error)) { auditLog(QStringLiteral("ai_upscale"), args, false); return error; }
        ToolResult result = aiUpscale(args);
        auditLog(QStringLiteral("ai_upscale"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
