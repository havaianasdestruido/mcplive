/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_interpolate_tools.h"

#include "mcp/tools/ai_contract.h"

#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "kdenlivesettings.h"
#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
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
#include <filesystem>
#include <system_error>
#include <string>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// Poll-side frame counting (a18): QDir::entryList allocated a QString
// per frame file and stat'ed each one just to return .size(). Count
// directory entries by name suffix only, no allocation per entry.
// (A subdirectory named "*.png" in the job's own frame dir would be
// miscounted; frame dirs are created empty by the job and only the
// backend writes frame files into them.)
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
constexpr int kStageTimeoutMs = 7200000; // 2 h ceiling per pipeline stage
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

// Exact rational frame rate. All frame counts derived from it are
// integers; the double is only ever a display/progress convenience.
struct Fps {
    qint64 num = 25;
    qint64 den = 1;
    double value() const { return den > 0 ? double(num) / double(den) : 25.0; }
    Fps reduced() const
    {
        Fps out = *this;
        if (out.num > 0 && out.den > 0) {
            const qint64 g = std::gcd(out.num, out.den);
            if (g > 1) {
                out.num /= g;
                out.den /= g;
            }
        }
        return out;
    }
    Fps times(int factor) const { return Fps{num * factor, den}.reduced(); }
    QString rational() const { return QStringLiteral("%1/%2").arg(num).arg(den); }
    QJsonObject json() const
    {
        QJsonObject fps;
        fps.insert(QStringLiteral("num"), double(num));
        fps.insert(QStringLiteral("den"), double(den));
        fps.insert(QStringLiteral("value"), value());
        return fps;
    }
};

bool parseRational(const QString &text, Fps &fps)
{
    const QStringList parts = text.trimmed().split(QLatin1Char('/'));
    bool okNum = false;
    bool okDen = false;
    if (parts.size() == 2) {
        fps.num = parts.at(0).toLongLong(&okNum);
        fps.den = parts.at(1).toLongLong(&okDen);
    } else if (parts.size() == 1) {
        fps.num = parts.at(0).toLongLong(&okNum);
        fps.den = 1;
        okDen = true;
    }
    if (!okNum || !okDen || fps.num <= 0 || fps.den <= 0) {
        return false;
    }
    fps = fps.reduced();
    return fps.value() >= 1.0 && fps.value() <= 1000.0;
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
    const QString ffmpeg = ffmpegProgram();
    if (!ffmpeg.isEmpty()) {
        const QString sibling = QDir(QFileInfo(ffmpeg).absolutePath()).absoluteFilePath(QStringLiteral("ffprobe"));
        if (QFileInfo::exists(sibling)) {
            return sibling;
        }
    }
    return QStandardPaths::findExecutable(QStringLiteral("ffprobe"));
}

// Run a short probe command synchronously (detection/ffprobe only; the
// interpolation itself is always an async QProcess chain).
bool runSync(const QString &program, const QStringList &arguments, int timeoutMs, QString &output)
{
    if (program.isEmpty()) {
        return false;
    }
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.setProcessEnvironment(scrubbedChildEnvironment());
    process.start(program, arguments);
    process.closeWriteChannel();
    if (!process.waitForStarted(5000)) {
        return false;
    }
    if (!process.waitForFinished(timeoutMs)) {
        process.kill();
        process.waitForFinished(5000);
        return false;
    }
    output = QString::fromUtf8(process.readAllStandardOutput());
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}

struct Probe {
    bool ok = false;
    QString error;
    Fps fps;
    qint64 frames = 0; // integer frame count (nb_frames, else duration*fps)
    double durationSeconds = 0;
    int width = 0;
    int height = 0;
    bool hasAudio = false;
    QString videoCodec;
};

Probe probeMedia(const QString &path)
{
    Probe probe;
    const QString ffprobe = ffprobeProgram();
    if (ffprobe.isEmpty()) {
        probe.error = QStringLiteral("ffprobe was not found (next to ffmpeg / on PATH); ai_interpolate needs it to read the exact source fps and frame "
                                     "count. Install ffmpeg (which ships ffprobe) or fix the Kdenlive ffmpeg path setting, then retry.");
        return probe;
    }
    QString output;
    if (!runSync(ffprobe,
                 {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-select_streams"), QStringLiteral("v:0"), QStringLiteral("-show_entries"),
                  QStringLiteral("stream=codec_name,width,height,avg_frame_rate,r_frame_rate,nb_frames,duration"), QStringLiteral("-show_entries"),
                  QStringLiteral("format=duration"), QStringLiteral("-of"), QStringLiteral("json"), path},
                 kProbeTimeoutMs, output)) {
        probe.error = QStringLiteral("ffprobe could not parse %1 as media (truncated/corrupt, or no video stream). Verify it with media_probe and retry.").arg(path);
        return probe;
    }
    const QJsonObject root = QJsonDocument::fromJson(output.toUtf8()).object();
    const QJsonArray streams = root.value(QStringLiteral("streams")).toArray();
    if (streams.isEmpty()) {
        probe.error = QStringLiteral("%1 has no video stream, so there are no frames to interpolate. Pick a video clip/file.").arg(path);
        return probe;
    }
    const QJsonObject stream = streams.at(0).toObject();
    probe.videoCodec = stream.value(QStringLiteral("codec_name")).toString();
    probe.width = stream.value(QStringLiteral("width")).toInt();
    probe.height = stream.value(QStringLiteral("height")).toInt();
    if (!parseRational(stream.value(QStringLiteral("avg_frame_rate")).toString(), probe.fps)
        && !parseRational(stream.value(QStringLiteral("r_frame_rate")).toString(), probe.fps)) {
        probe.error = QStringLiteral("ffprobe reported no usable frame rate for %1 (avg_frame_rate/r_frame_rate missing or zero); "
                                     "interpolation needs an exact rational fps. Re-wrap/re-encode the source with a constant frame rate first.")
                          .arg(path);
        return probe;
    }
    probe.durationSeconds = stream.value(QStringLiteral("duration")).toString().toDouble();
    if (probe.durationSeconds <= 0) {
        probe.durationSeconds = root.value(QStringLiteral("format")).toObject().value(QStringLiteral("duration")).toString().toDouble();
    }
    bool framesOk = false;
    probe.frames = stream.value(QStringLiteral("nb_frames")).toString().toLongLong(&framesOk);
    if (!framesOk || probe.frames <= 0) {
        probe.frames = probe.durationSeconds > 0 ? qint64(std::llround(probe.durationSeconds * probe.fps.value())) : 0;
    }
    // Audio presence needs a second, cheap look (select_streams v:0 hid it).
    QString audioOut;
    if (runSync(ffprobe,
                {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-select_streams"), QStringLiteral("a"), QStringLiteral("-show_entries"),
                 QStringLiteral("stream=index"), QStringLiteral("-of"), QStringLiteral("csv=p=0"), path},
                kProbeTimeoutMs, audioOut)) {
        probe.hasAudio = !audioOut.trimmed().isEmpty();
    }
    probe.ok = true;
    return probe;
}

// ----------------------------------------------------------------- source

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
                                  QStringLiteral("Pass either \"bin_id\" or \"path\" for ai_interpolate start, not both."));
        return source;
    }
    if (binId.isEmpty() && path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("ai_interpolate start needs \"bin_id\" (bin:<uuid> from bin_list) or \"path\" (video file inside the allowed roots)."));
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
                                  QStringLiteral("Bin clip %1 source file is missing on disk (%2). Relink it first (media_relink), then interpolate.")
                                      .arg(source.binId, source.path));
        return source;
    }
    source.ok = true;
    return source;
}

// --------------------------------------------------------------- backends
//
// Detection is evidence-based: a backend is "available" only when every
// piece it needs is actually present (binary on PATH / env override,
// plus a RIFE model directory containing flownet.param + flownet.bin,
// plus the minterpolate filter really listed by this ffmpeg build).
// ffmpeg-minterpolate is classical motion compensation, NOT a neural
// model: it is declared as a fallback (is_ai:false) everywhere it
// appears, and allow_fallback:false refuses it.

struct Backend {
    QString id; // rife-ncnn | dain-ncnn | ffmpeg-minterpolate
    bool available = false;
    bool isAi = true;
    QString detail; // why available / what is missing
    QString program;
    QString modelPath; // resolved model dir (rife) / model path (dain, may be empty)
    QStringList models; // installed model names, when enumerable
    QString videoCodec; // ffmpeg fallback encode codec actually present
};

QString envExecutable(const char *variable, const QStringList &names)
{
    const QString overridePath = QString::fromUtf8(qgetenv(variable)).trimmed();
    if (!overridePath.isEmpty()) {
        return QFileInfo::exists(overridePath) ? overridePath : QString();
    }
    for (const QString &name : names) {
        const QString found = QStandardPaths::findExecutable(name);
        if (!found.isEmpty()) {
            return found;
        }
    }
    return QString();
}

bool isRifeModelDir(const QString &dir)
{
    return QFileInfo::exists(QDir(dir).absoluteFilePath(QStringLiteral("flownet.param")))
        && QFileInfo::exists(QDir(dir).absoluteFilePath(QStringLiteral("flownet.bin")));
}

// Model roots searched for RIFE, in order: explicit model arg/env,
// next to the binary (the upstream zip layout), share/ next to it,
// and the per-user app-data locations.
QStringList rifeModelRoots(const QString &program)
{
    QStringList roots;
    const QString envModel = QString::fromUtf8(qgetenv("MCPLIVE_RIFE_MODEL")).trimmed();
    if (!envModel.isEmpty()) {
        roots.append(envModel);
    }
    if (!program.isEmpty()) {
        const QString binDir = QFileInfo(program).absolutePath();
        roots.append(QDir(binDir).absoluteFilePath(QStringLiteral("models")));
        roots.append(QDir(binDir).absoluteFilePath(QStringLiteral("../share/rife-ncnn-vulkan/models")));
        roots.append(binDir);
    }
    const QString appData = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (!appData.isEmpty()) {
        roots.append(QDir(appData).absoluteFilePath(QStringLiteral("rife/models")));
        roots.append(QDir(appData).absoluteFilePath(QStringLiteral("models")));
    }
    const QString genericData = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (!genericData.isEmpty()) {
        roots.append(QDir(genericData).absoluteFilePath(QStringLiteral("rife-ncnn-vulkan/models")));
    }
    roots.removeDuplicates();
    return roots;
}

// Resolve a RIFE model: explicit arg (path or name), env, else the
// newest-looking installed model directory under the searched roots.
QString resolveRifeModel(const QString &program, const QString &requested, QStringList &installed)
{
    installed.clear();
    QStringList candidates; // model dirs, best first
    for (const QString &root : rifeModelRoots(program)) {
        if (isRifeModelDir(root)) {
            candidates.append(QDir::cleanPath(root));
            installed.append(QFileInfo(root).fileName());
            continue;
        }
        const QDir dir(root);
        if (!dir.exists()) {
            continue;
        }
        QStringList names = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        // Prefer higher RIFE versions (rife-v4.6 > rife-v4 > rife-v2.4).
        std::sort(names.begin(), names.end(), [](const QString &a, const QString &b) { return a > b; });
        for (const QString &name : names) {
            const QString candidate = dir.absoluteFilePath(name);
            if (isRifeModelDir(candidate)) {
                candidates.append(candidate);
                if (!installed.contains(name)) {
                    installed.append(name);
                }
            }
        }
    }
    if (!requested.isEmpty()) {
        if (isRifeModelDir(requested)) {
            return QDir::cleanPath(QFileInfo(requested).absoluteFilePath());
        }
        for (const QString &candidate : candidates) {
            if (QFileInfo(candidate).fileName() == requested) {
                return candidate;
            }
        }
        return QString(); // requested but not installed: caller reports it
    }
    return candidates.isEmpty() ? QString() : candidates.at(0);
}

Backend detectRife(const QString &requestedModel)
{
    Backend b;
    b.id = QStringLiteral("rife-ncnn");
    b.isAi = true;
    b.program = envExecutable("MCPLIVE_RIFE_NCNN_BIN", {QStringLiteral("rife-ncnn-vulkan"), QStringLiteral("rife-ncnn")});
    if (b.program.isEmpty()) {
        const QString overridePath = QString::fromUtf8(qgetenv("MCPLIVE_RIFE_NCNN_BIN")).trimmed();
        b.detail = overridePath.isEmpty()
            ? QStringLiteral("rife-ncnn-vulkan not on PATH (install RIFE ncnn Vulkan from nihui/rife-ncnn-vulkan releases, or set MCPLIVE_RIFE_NCNN_BIN)")
            : QStringLiteral("MCPLIVE_RIFE_NCNN_BIN points at a missing file: %1").arg(overridePath);
        return b;
    }
    b.modelPath = resolveRifeModel(b.program, requestedModel, b.models);
    if (b.modelPath.isEmpty()) {
        b.detail = requestedModel.isEmpty()
            ? QStringLiteral("%1 found, but no RIFE model directory (flownet.param + flownet.bin) under models/ next to the binary or app data; "
                             "download a model (e.g. rife-v4.6) from the rife-ncnn-vulkan release and pass it as \"model\" or set MCPLIVE_RIFE_MODEL")
                  .arg(b.program)
            : QStringLiteral("RIFE model \"%1\" not installed (installed: %2). Pass an installed name or a model directory path as \"model\".")
                  .arg(requestedModel, b.models.isEmpty() ? QStringLiteral("none") : b.models.join(QStringLiteral(", ")));
        return b;
    }
    b.available = true;
    b.detail = QStringLiteral("%1, model %2 (Vulkan GPU; falls back to CPU in ncnn when no GPU)").arg(b.program, b.modelPath);
    return b;
}

Backend detectDain(const QString &requestedModel)
{
    Backend b;
    b.id = QStringLiteral("dain-ncnn");
    b.isAi = true;
    b.program = envExecutable("MCPLIVE_DAIN_NCNN_BIN", {QStringLiteral("dain-ncnn-vulkan"), QStringLiteral("dain-ncnn")});
    if (b.program.isEmpty()) {
        const QString overridePath = QString::fromUtf8(qgetenv("MCPLIVE_DAIN_NCNN_BIN")).trimmed();
        b.detail = overridePath.isEmpty()
            ? QStringLiteral("dain-ncnn-vulkan not on PATH (install DAIN ncnn Vulkan from nihui/dain-ncnn-vulkan releases, or set MCPLIVE_DAIN_NCNN_BIN)")
            : QStringLiteral("MCPLIVE_DAIN_NCNN_BIN points at a missing file: %1").arg(overridePath);
        return b;
    }
    QString model = requestedModel;
    if (model.isEmpty()) {
        model = QString::fromUtf8(qgetenv("MCPLIVE_DAIN_MODEL")).trimmed();
    }
    if (!model.isEmpty() && !QFileInfo::exists(model)) {
        b.detail = QStringLiteral("DAIN model path \"%1\" does not exist. Pass an existing model directory as \"model\", set MCPLIVE_DAIN_MODEL, "
                                  "or omit \"model\" to use the binary's bundled default.")
                       .arg(model);
        return b;
    }
    b.modelPath = model;
    b.available = true;
    b.detail = model.isEmpty() ? QStringLiteral("%1 (bundled default model; 2x per pass, 4x runs two passes)").arg(b.program)
                               : QStringLiteral("%1, model %2 (2x per pass, 4x runs two passes)").arg(b.program, model);
    return b;
}

Backend detectFfmpegFallback()
{
    Backend b;
    b.id = QStringLiteral("ffmpeg-minterpolate");
    b.isAi = false; // classical motion compensation, declared as fallback
    b.program = ffmpegProgram();
    if (b.program.isEmpty()) {
        b.detail = QStringLiteral("ffmpeg not found (Kdenlive ffmpeg path setting / PATH), so even the minterpolate fallback is unavailable");
        return b;
    }
    // Probe this ffmpeg build once per process: filter + encoder lists.
    static QString filters;
    static QString encoders;
    static QString probedProgram;
    if (probedProgram != b.program) {
        probedProgram = b.program;
        filters.clear();
        encoders.clear();
        runSync(b.program, {QStringLiteral("-hide_banner"), QStringLiteral("-filters")}, kProbeTimeoutMs, filters);
        runSync(b.program, {QStringLiteral("-hide_banner"), QStringLiteral("-encoders")}, kProbeTimeoutMs, encoders);
    }
    if (!filters.contains(QStringLiteral("minterpolate"))) {
        b.detail = QStringLiteral("%1 has no minterpolate filter (built without it); use a full ffmpeg build or install RIFE/DAIN").arg(b.program);
        return b;
    }
    b.videoCodec = encoders.contains(QStringLiteral("libx264")) ? QStringLiteral("libx264") : QStringLiteral("mpeg4");
    b.available = true;
    b.detail = QStringLiteral("%1 minterpolate filter (mi_mode=mci motion compensation -- classical fallback, NOT a neural/AI model), encode %2")
                   .arg(b.program, b.videoCodec);
    return b;
}

std::vector<Backend> detectBackends(const QString &requestedModel)
{
    std::vector<Backend> out;
    out.push_back(detectRife(requestedModel));
    out.push_back(detectDain(requestedModel));
    out.push_back(detectFfmpegFallback());
    return out;
}

QJsonArray backendsJson(const std::vector<Backend> &backends)
{
    QJsonArray array;
    for (const Backend &b : backends) {
        QJsonObject entry;
        entry.insert(QStringLiteral("backend"), b.id);
        entry.insert(QStringLiteral("available"), b.available);
        entry.insert(QStringLiteral("is_ai"), b.isAi);
        entry.insert(QStringLiteral("kind"), b.isAi ? QStringLiteral("neural_model") : QStringLiteral("fallback_not_ai"));
        entry.insert(QStringLiteral("detail"), b.detail);
        if (!b.models.isEmpty()) {
            entry.insert(QStringLiteral("models"), QJsonArray::fromStringList(b.models));
        }
        array.append(entry);
    }
    return array;
}

QString noBackendMessage(bool allowFallback)
{
    QString message = QStringLiteral("No frame-interpolation backend is installed/configured, so nothing was interpolated. Options: "
                                     "(1) RIFE ncnn Vulkan: install rife-ncnn-vulkan (nihui/rife-ncnn-vulkan) plus a model directory such as rife-v4.6 "
                                     "(flownet.param + flownet.bin), on PATH or via MCPLIVE_RIFE_NCNN_BIN / MCPLIVE_RIFE_MODEL; "
                                     "(2) DAIN ncnn Vulkan: install dain-ncnn-vulkan (nihui/dain-ncnn-vulkan), on PATH or via MCPLIVE_DAIN_NCNN_BIN.");
    message += allowFallback
        ? QStringLiteral(" (3) the declared non-AI fallback needs an ffmpeg build with the minterpolate filter. "
                         "Call ai_interpolate action \"backends\" to see what was detected.")
        : QStringLiteral(" The ffmpeg minterpolate fallback was refused because allow_fallback is false (it is classical motion compensation, "
                         "not AI). Call ai_interpolate action \"backends\" to see what was detected.");
    return message;
}

// -------------------------------------------------------------------- job

struct Stage {
    QString label; // extract | interpolate | interpolate-2 | encode | minterpolate
    QString program;
    QStringList arguments;
    double weightStart = 0; // progress window for this stage, 0..1
    double weightEnd = 1;
    QString countDir; // when set, progress = files present / countTarget
    qint64 countTarget = 0;
    qint64 frameTarget = 0; // ffmpeg frame= counter target, when known
};

struct Job {
    QString id;
    QString state = QStringLiteral("queued"); // queued|running|done|error|cancelled
    QString stage;
    QString backend;
    bool isAi = false;
    QString model;
    int factor = 2;
    QString sourcePath;
    QString binId;
    QString outputPath;
    bool addToBin = true;
    bool overwrite = false;
    Fps sourceFps;
    Fps targetFps;
    qint64 sourceFrames = 0;
    qint64 targetFrames = 0;
    int width = 0;
    int height = 0;
    bool hasAudio = false;
    double progress = -1; // 0..1, -1 unknown
    double lastMirroredProgress = -2;
    QString error;
    QString logTail;
    QString newBinId; // bin:<uuid> of the imported clip, when imported
    QString importError; // file produced but bin import failed/skipped
    QJsonObject validation; // ffprobe of the output, filled on done
    std::shared_ptr<QTemporaryDir> tmp;
    std::vector<Stage> stages;
    int stageIndex = -1;
    QProcess *process = nullptr;
    QTimer *timer = nullptr; // stage timeout
    QTimer *pollTimer = nullptr; // output-frame counting for ncnn stages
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
// job_id, local state stays authoritative for result detail, and
// `jobs cancel` kills the real process via the registry cancel
// callback (marshalled to the GUI thread, which owns QProcess/QTimer).

void mirrorProgress(const std::shared_ptr<Job> &job)
{
    if (job->progress < 0 || job->progress == job->lastMirroredProgress) {
        return;
    }
    job->lastMirroredProgress = job->progress;
    JobRegistry::instance().updateProgress(job->id, job->progress,
                                           QStringLiteral("interpolating %1x (%2, %3)").arg(job->factor).arg(job->backend, job->stage));
}

void setStageProgress(const std::shared_ptr<Job> &job, const Stage &stage, double fraction)
{
    const double clamped = qBound(0.0, fraction, 1.0);
    job->progress = stage.weightStart + clamped * (stage.weightEnd - stage.weightStart);
    mirrorProgress(job);
}

QJsonObject resultJson(const Job &job); // defined with the actions below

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
    // A cancelled/failed job must not leave a half-written file that
    // looks like a result. (With overwrite:true the previous file was
    // already replaced by the encoder; removing the partial is still
    // the honest outcome and is stated in the error.)
    if (state != QLatin1String("done") && !job->outputPath.isEmpty() && QFileInfo::exists(job->outputPath)) {
        QFile::remove(job->outputPath);
    }
    auto &registry = JobRegistry::instance();
    if (state == QLatin1String("done")) {
        registry.complete(job->id, resultJson(*job), QStringLiteral("interpolation done"));
    } else if (state == QLatin1String("error")) {
        QJsonObject result;
        result.insert(QStringLiteral("backend"), job->backend);
        result.insert(QStringLiteral("is_ai"), job->isAi);
        result.insert(QStringLiteral("source"), job->sourcePath);
        result.insert(QStringLiteral("output_path"), job->outputPath);
        registry.fail(job->id, error, result);
    } else if (state == QLatin1String("cancelled")) {
        QString ignored;
        registry.cancel(job->id, ignored); // no-op if jobs-cancel got here first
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

// ------------------------------------------------------------- bin import
// The interpolated file becomes a NEW bin clip (original untouched)
// inside one named undo step. Runs on the GUI thread at job
// completion; runMutation re-checks permissions, so a client that
// dropped to read-only mid-job gets the file but no import, stated
// plainly in import_error instead of failing the whole job.

void importResultClip(const std::shared_ptr<Job> &job)
{
    if (!job->addToBin) {
        job->importError = QStringLiteral("add_to_bin was false; import the file with bin_import when wanted.");
        return;
    }
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    if (!model || !pCore->currentDoc()) {
        job->importError = QStringLiteral("No project is open anymore, so the result was not imported. The file is at output_path; "
                                          "open a project and bin_import it.");
        return;
    }
    if (model->urlExists(job->outputPath)) {
        job->importError = QStringLiteral("Output is already in the project bin (duplicate import refused); the existing clip is the result.");
        return;
    }
    QJsonObject gateArgs;
    gateArgs.insert(QStringLiteral("action"), QStringLiteral("import_result"));
    gateArgs.insert(QStringLiteral("job_id"), job->id);
    QString importedId;
    QString failure;
    const ToolResult gate = runMutation(QStringLiteral("ai_interpolate"), gateArgs, [&](bool dryRun) -> ToolResult {
        if (dryRun) {
            return ToolResult::ok(QJsonObject());
        }
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        const QString binId = ClipCreator::createClipFromFile(job->outputPath, QStringLiteral("-1"), model, undo, redo);
        if (binId.isEmpty() || binId == QLatin1String("-1")) {
            failure = QStringLiteral("ClipCreator refused the interpolated file (unsupported/unreadable?). The file remains at output_path.");
            QJsonObject structured;
            structured.insert(QStringLiteral("code"), QStringLiteral("import_failed"));
            return ToolResult::error(failure, structured);
        }
        pCore->pushUndo(undo, redo, QStringLiteral("AI interpolate clip"));
        if (auto clip = model->getClipByBinID(binId)) {
            const QString controlUuid = normalizeUuidString(clip->getControlUuid());
            importedId = QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
        } else {
            importedId = QString(QLatin1String("bin:") + binId);
        }
        QJsonObject out;
        out.insert(QStringLiteral("new_bin_id"), importedId);
        return ToolResult::ok(out);
    });
    if (gate.isError) {
        job->importError = failure.isEmpty() ? gate.errorText : failure;
        return;
    }
    job->newBinId = importedId;
}

// ------------------------------------------------------------ job chain

void runNextStage(const std::shared_ptr<Job> &job);

void completeJob(const std::shared_ptr<Job> &job)
{
    const Probe probe = probeMedia(job->outputPath);
    if (!probe.ok || !QFileInfo::exists(job->outputPath) || QFileInfo(job->outputPath).size() == 0) {
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Interpolation produced no valid output at %1 (%2). Log tail: %3")
                      .arg(job->outputPath, probe.ok ? QStringLiteral("empty file") : probe.error, job->logTail.right(600)));
        return;
    }
    QJsonObject validation;
    validation.insert(QStringLiteral("fps"), probe.fps.json());
    validation.insert(QStringLiteral("frames"), double(probe.frames));
    validation.insert(QStringLiteral("expected_frames"), double(job->targetFrames));
    validation.insert(QStringLiteral("width"), probe.width);
    validation.insert(QStringLiteral("height"), probe.height);
    validation.insert(QStringLiteral("has_audio"), probe.hasAudio);
    validation.insert(QStringLiteral("video_codec"), probe.videoCodec);
    validation.insert(QStringLiteral("size_bytes"), double(QFileInfo(job->outputPath).size()));
    const double fpsRatio = job->targetFps.value() > 0 ? probe.fps.value() / job->targetFps.value() : 0;
    validation.insert(QStringLiteral("fps_matches_target"), fpsRatio > 0.99 && fpsRatio < 1.01);
    job->validation = validation;
    importResultClip(job);
    finishJob(job, QStringLiteral("done"));
}

void runNextStage(const std::shared_ptr<Job> &job)
{
    if (isTerminal(*job)) {
        return;
    }
    ++job->stageIndex;
    if (job->stageIndex >= int(job->stages.size())) {
        completeJob(job);
        return;
    }
    const Stage stage = job->stages.at(size_t(job->stageIndex));
    job->state = QStringLiteral("running");
    job->stage = stage.label;
    setStageProgress(job, stage, 0.0);

    auto *process = new QProcess();
    job->process = process;
    process->setProcessChannelMode(QProcess::MergedChannels);
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [job, stage, process]() {
        const QString chunk = QString::fromUtf8(process->readAllStandardOutput());
        appendLog(*job, chunk);
        // ffmpeg -stats frame= counter, or an ncnn percentage.
        static const QRegularExpression framePattern(QStringLiteral("frame=\\s*(\\d+)"));
        static const QRegularExpression percentPattern(QStringLiteral("(\\d{1,3}(?:\\.\\d+)?)%"));
        bool updated = false;
        if (stage.frameTarget > 0) {
            auto it = framePattern.globalMatch(chunk);
            while (it.hasNext()) {
                setStageProgress(job, stage, double(it.next().captured(1).toLongLong()) / double(stage.frameTarget));
                updated = true;
            }
        }
        if (!updated && stage.countDir.isEmpty()) {
            auto it = percentPattern.globalMatch(chunk);
            while (it.hasNext()) {
                const double value = it.next().captured(1).toDouble();
                if (value >= 0 && value <= 100) {
                    setStageProgress(job, stage, value / 100.0);
                }
            }
        }
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [job, stage](int exitCode, QProcess::ExitStatus status) {
                         if (isTerminal(*job)) {
                             return;
                         }
                         if (job->timer) {
                             job->timer->stop();
                         }
                         if (job->pollTimer) {
                             job->pollTimer->stop();
                         }
                         if (status == QProcess::CrashExit || exitCode != 0) {
                             finishJob(job, QStringLiteral("error"),
                                       QStringLiteral("Interpolation stage \"%1\" failed (exit %2, backend %3). Log tail: %4")
                                           .arg(stage.label)
                                           .arg(exitCode)
                                           .arg(job->backend, job->logTail.right(800)));
                             return;
                         }
                         if (!stage.countDir.isEmpty() && stage.countTarget > 0) {
                             const qint64 produced = countPngFiles(stage.countDir);
                             if (produced < stage.countTarget) {
                                 finishJob(job, QStringLiteral("error"),
                                           QStringLiteral("Interpolation stage \"%1\" exited cleanly but produced %2 of %3 expected frames in %4. "
                                                          "The backend/model may not support this resolution or factor; try the other AI backend, "
                                                          "or backend \"ffmpeg-minterpolate\" (declared non-AI fallback). Log tail: %5")
                                               .arg(stage.label)
                                               .arg(produced)
                                               .arg(stage.countTarget)
                                               .arg(stage.countDir, job->logTail.right(500)));
                                 return;
                             }
                         }
                         setStageProgress(job, stage, 1.0);
                         runNextStage(job);
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job, stage](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && !isTerminal(*job)) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Failed to start \"%1\" for stage \"%2\". Check the backend install (ai_interpolate action \"backends\").")
                          .arg(stage.program, stage.label));
        }
    });
    auto *timer = new QTimer();
    job->timer = timer;
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [job, stage, process]() {
        process->kill();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Interpolation stage \"%1\" timed out after %2 h and was killed; the partial output was removed. "
                                 "Try a shorter clip, a lower resolution source, or the ffmpeg-minterpolate fallback.")
                      .arg(stage.label)
                      .arg(kStageTimeoutMs / 3600000));
    });
    timer->start(kStageTimeoutMs);
    if (!stage.countDir.isEmpty() && stage.countTarget > 0) {
        auto *poll = new QTimer();
        job->pollTimer = poll;
        QObject::connect(poll, &QTimer::timeout, poll, [job, stage]() {
            const qint64 produced = countPngFiles(stage.countDir);
            setStageProgress(job, stage, double(produced) / double(stage.countTarget));
        });
        poll->start(1000); // was 500: full-dir recount per tick (a18)
    }
    process->setProcessEnvironment(scrubbedChildEnvironment());
    process->start(stage.program, stage.arguments);
    process->closeWriteChannel();
}

// ---------------------------------------------------------------- actions

QStringList encodeArguments(const QString &codec)
{
    if (codec == QLatin1String("libx264")) {
        return {QStringLiteral("-c:v"), QStringLiteral("libx264"), QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"), QStringLiteral("-crf"),
                QStringLiteral("17"), QStringLiteral("-preset"), QStringLiteral("medium")};
    }
    return {QStringLiteral("-c:v"), QStringLiteral("mpeg4"), QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"), QStringLiteral("-q:v"),
            QStringLiteral("3")};
}

std::vector<Stage> buildStages(const std::shared_ptr<Job> &job, const Backend &backend)
{
    std::vector<Stage> stages;
    const QString ffmpeg = ffmpegProgram();
    const QString codec = backend.videoCodec.isEmpty() ? detectFfmpegFallback().videoCodec : backend.videoCodec;
    const QString targetRational = job->targetFps.rational();
    if (backend.id == QLatin1String("ffmpeg-minterpolate")) {
        Stage stage;
        stage.label = QStringLiteral("minterpolate");
        stage.program = backend.program;
        stage.weightStart = 0.0;
        stage.weightEnd = 1.0;
        stage.frameTarget = job->targetFrames;
        stage.arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"), QStringLiteral("-i"), job->sourcePath,
                           QStringLiteral("-map"), QStringLiteral("0:v:0"), QStringLiteral("-map"), QStringLiteral("0:a?"),
                           QStringLiteral("-filter:v"),
                           QStringLiteral("minterpolate=fps=%1:mi_mode=mci:mc_mode=aobmc:me_mode=bidir:vsbmc=1").arg(targetRational),
                           QStringLiteral("-r"), targetRational};
        stage.arguments += encodeArguments(codec);
        stage.arguments += {QStringLiteral("-c:a"), QStringLiteral("copy")};
        if (job->outputPath.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive)
            || job->outputPath.endsWith(QLatin1String(".mov"), Qt::CaseInsensitive)) {
            stage.arguments += {QStringLiteral("-movflags"), QStringLiteral("+faststart")};
        }
        stage.arguments.append(job->outputPath);
        stages.push_back(stage);
        return stages;
    }

    // Neural backends work on frame sequences: extract PNGs, run the
    // ncnn binary, re-encode at the exact target fps with the source
    // audio stream-copied. PNG intermediates can be large; they live
    // in the job temp dir and die with the job.
    const QString tmpDir = job->tmp->path();
    const QString inDir = QDir(tmpDir).absoluteFilePath(QStringLiteral("in"));
    const QString outDir = QDir(tmpDir).absoluteFilePath(QStringLiteral("out"));
    const QString out2Dir = QDir(tmpDir).absoluteFilePath(QStringLiteral("out2"));
    QDir().mkpath(inDir);
    QDir().mkpath(outDir);
    QDir().mkpath(out2Dir);

    Stage extract;
    extract.label = QStringLiteral("extract");
    extract.program = ffmpeg;
    extract.weightStart = 0.0;
    extract.weightEnd = 0.15;
    extract.frameTarget = job->sourceFrames;
    extract.arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"), QStringLiteral("-i"), job->sourcePath,
                         QStringLiteral("-map"), QStringLiteral("0:v:0"), QDir(inDir).absoluteFilePath(QStringLiteral("%08d.png"))};
    stages.push_back(extract);

    if (backend.id == QLatin1String("rife-ncnn")) {
        Stage interpolate;
        interpolate.label = QStringLiteral("interpolate");
        interpolate.program = backend.program;
        interpolate.weightStart = 0.15;
        interpolate.weightEnd = 0.85;
        interpolate.countDir = outDir;
        interpolate.countTarget = job->targetFrames;
        // -n is RIFE's target frame count: endpoints preserved, so
        // (source-1)*factor+1 frames at factor*source fps = same duration.
        interpolate.arguments = {QStringLiteral("-i"), inDir, QStringLiteral("-o"), outDir, QStringLiteral("-m"), backend.modelPath,
                                 QStringLiteral("-n"), QString::number(job->targetFrames)};
        stages.push_back(interpolate);
    } else { // dain-ncnn: 2x per pass; 4x chains a second pass
        const int passes = job->factor == 4 ? 2 : 1;
        QString passIn = inDir;
        qint64 passFrames = job->sourceFrames;
        for (int pass = 0; pass < passes; ++pass) {
            const QString passOut = pass == 0 ? outDir : out2Dir;
            passFrames = (passFrames - 1) * 2 + 1;
            Stage interpolate;
            interpolate.label = pass == 0 ? QStringLiteral("interpolate") : QStringLiteral("interpolate-2");
            interpolate.program = backend.program;
            interpolate.weightStart = passes == 1 ? 0.15 : (pass == 0 ? 0.15 : 0.5);
            interpolate.weightEnd = passes == 1 ? 0.85 : (pass == 0 ? 0.5 : 0.85);
            interpolate.countDir = passOut;
            interpolate.countTarget = passFrames;
            interpolate.arguments = {QStringLiteral("-i"), passIn, QStringLiteral("-o"), passOut};
            if (!backend.modelPath.isEmpty()) {
                interpolate.arguments += {QStringLiteral("-m"), backend.modelPath};
            }
            stages.push_back(interpolate);
            passIn = passOut;
        }
    }

    const QString framesDir = (backend.id == QLatin1String("dain-ncnn") && job->factor == 4) ? out2Dir : outDir;
    Stage encode;
    encode.label = QStringLiteral("encode");
    encode.program = ffmpeg;
    encode.weightStart = 0.85;
    encode.weightEnd = 1.0;
    encode.frameTarget = job->targetFrames;
    encode.arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"), QStringLiteral("-framerate"), targetRational,
                        QStringLiteral("-pattern_type"), QStringLiteral("glob"), QStringLiteral("-i"),
                        QDir(framesDir).absoluteFilePath(QStringLiteral("*.png")), QStringLiteral("-i"), job->sourcePath, QStringLiteral("-map"),
                        QStringLiteral("0:v:0"), QStringLiteral("-map"), QStringLiteral("1:a?"), QStringLiteral("-r"), targetRational};
    encode.arguments += encodeArguments(codec);
    encode.arguments += {QStringLiteral("-c:a"), QStringLiteral("copy")};
    if (job->outputPath.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive)
        || job->outputPath.endsWith(QLatin1String(".mov"), Qt::CaseInsensitive)) {
        encode.arguments += {QStringLiteral("-movflags"), QStringLiteral("+faststart")};
    }
    encode.arguments.append(job->outputPath);
    stages.push_back(encode);
    return stages;
}

ToolResult startJob(const QJsonObject &args, bool dryRun)
{
    const Source source = resolveSource(args);
    if (!source.ok) {
        return source.error;
    }
    const int factor = args.value(QStringLiteral("factor")).toInt(2);
    if (factor != 2 && factor != 4) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"factor\" must be 2 or 4 (got %1). For other rates, interpolate 2x/4x then retime, or render at the target fps.")
                              .arg(factor));
    }
    const QString wantedBackend = args.value(QStringLiteral("backend")).toString().trimmed();
    const QString requestedModel = args.value(QStringLiteral("model")).toString().trimmed();
    const bool allowFallback = args.value(QStringLiteral("allow_fallback")).toBool(true);
    const bool addToBin = args.value(QStringLiteral("add_to_bin")).toBool(true);
    const bool overwrite = args.value(QStringLiteral("overwrite")).toBool(false);
    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_interpolate"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_interpolate"));
    }

    if (!requestedModel.isEmpty() && !pathAllowed(requestedModel, false) && QFileInfo::exists(requestedModel)) {
        return codedError(QStringLiteral("path_not_allowed"),
                          QStringLiteral("Model path '%1' is outside the allowed roots for reading. Move it under an allowed root (MCPLIVE_MCP_ROOTS) and retry.")
                              .arg(requestedModel));
    }
    if (addToBin && (!pCore || !pCore->currentDoc() || !pCore->projectItemModel())) {
        return codedError(QStringLiteral("no_project"),
                          QStringLiteral("add_to_bin is true but no project is open, so the interpolated clip would have nowhere to land. Open a project "
                                         "first, or pass add_to_bin:false to only write the file."));
    }

    const Probe probe = probeMedia(source.path);
    if (!probe.ok) {
        return codedError(QStringLiteral("probe_failed"), probe.error);
    }
    if (probe.frames < 2) {
        return codedError(QStringLiteral("too_short"),
                          QStringLiteral("%1 has %2 frame(s); interpolation needs at least 2 frames to synthesize between. Pick a longer clip.")
                              .arg(source.path)
                              .arg(probe.frames));
    }
    const Fps targetFps = probe.fps.times(factor);
    const qint64 targetFrames = (probe.frames - 1) * factor + 1;

    const std::vector<Backend> backends = detectBackends(requestedModel);
    const Backend *chosen = nullptr;
    if (!wantedBackend.isEmpty() && wantedBackend != QLatin1String("auto")) {
        for (const Backend &b : backends) {
            if (b.id == wantedBackend) {
                chosen = &b;
                break;
            }
        }
        if (!chosen) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Unknown backend \"%1\". Valid: auto, rife-ncnn, dain-ncnn, ffmpeg-minterpolate.").arg(wantedBackend));
        }
        if (!chosen->available) {
            if (dryRun) {
                return AiContract::dryPlan(QStringLiteral("ai_interpolate"), chosen->id, false, backendsJson(backends));
            }
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"),
                              QStringLiteral("Backend \"%1\" is not available: %2. %3").arg(chosen->id, chosen->detail, noBackendMessage(allowFallback)),
                              extra);
        }
        if (!chosen->isAi && !allowFallback) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"),
                              QStringLiteral("Backend \"ffmpeg-minterpolate\" is the declared non-AI fallback and allow_fallback is false, so it was "
                                             "refused. %1")
                                  .arg(noBackendMessage(allowFallback)),
                              extra);
        }
    } else {
        for (const Backend &b : backends) { // rife, dain, ffmpeg fallback
            if (b.available && (b.isAi || allowFallback)) {
                chosen = &b;
                break;
            }
        }
        if (!chosen) {
            if (dryRun) {
                return AiContract::dryPlan(QStringLiteral("ai_interpolate"), QString(), false, backendsJson(backends));
            }
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"), noBackendMessage(allowFallback), extra);
        }
    }

    // Output path: explicit (validated, no silent overwrite) or derived
    // next to the source and uniquified.
    QString outputPath = args.value(QStringLiteral("output_path")).toString().trimmed();
    const QFileInfo sourceInfo(source.path);
    if (outputPath.isEmpty()) {
        const QString base = sourceInfo.completeBaseName() + QStringLiteral("-interp%1x-%2").arg(factor).arg(chosen->id);
        outputPath = sourceInfo.absoluteDir().absoluteFilePath(base + QStringLiteral(".mp4"));
        for (int n = 2; QFileInfo::exists(outputPath) && !overwrite; ++n) {
            outputPath = sourceInfo.absoluteDir().absoluteFilePath(QStringLiteral("%1-%2.mp4").arg(base).arg(n));
        }
    } else {
        outputPath = QFileInfo(outputPath).absoluteFilePath();
        const QString suffix = QFileInfo(outputPath).suffix().toLower();
        if (suffix != QLatin1String("mp4") && suffix != QLatin1String("mkv") && suffix != QLatin1String("mov")) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"output_path\" must end in .mp4, .mkv or .mov (got \"%1\"); the encode is H.264/mpeg4 + copied audio.")
                                  .arg(outputPath));
        }
        if (QFileInfo::exists(outputPath) && !overwrite) {
            return codedError(QStringLiteral("output_exists"),
                              QStringLiteral("Output file already exists: %1. Pass overwrite:true to replace it, or choose another output_path. "
                                             "Nothing was started.")
                                  .arg(outputPath));
        }
        if (outputPath == source.path) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"output_path\" is the source file itself; interpolation never modifies the original. Choose a different path."));
        }
    }
    if (!pathAllowed(outputPath, true)) {
        QJsonObject extra;
        extra.insert(QStringLiteral("output_path"), outputPath);
        return codedError(QStringLiteral("path_not_allowed"),
                          QStringLiteral("Output path '%1' is outside the allowed roots for writing (MCPLIVE_MCP_WRITE_ROOTS / MCPLIVE_MCP_ROOTS; "
                                         "default: working directory + home). Choose a path under an allowed root and retry.")
                              .arg(outputPath),
                          extra);
    }
    if (!QFileInfo(QFileInfo(outputPath).absolutePath()).isDir()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Output directory does not exist: %1. Create it or choose another output_path.")
                              .arg(QFileInfo(outputPath).absolutePath()));
    }

    QJsonObject plan;
    plan.insert(QStringLiteral("action"), QStringLiteral("start"));
    plan.insert(QStringLiteral("backend"), chosen->id);
    plan.insert(QStringLiteral("is_ai"), chosen->isAi);
    plan.insert(QStringLiteral("kind"), chosen->isAi ? QStringLiteral("neural_model") : QStringLiteral("fallback_not_ai"));
    if (!chosen->modelPath.isEmpty()) {
        plan.insert(QStringLiteral("model"), chosen->modelPath);
    }
    plan.insert(QStringLiteral("factor"), factor);
    plan.insert(QStringLiteral("source"), source.path);
    if (!source.binId.isEmpty()) {
        plan.insert(QStringLiteral("bin_id"), source.binId);
    }
    plan.insert(QStringLiteral("output_path"), outputPath);
    plan.insert(QStringLiteral("source_fps"), probe.fps.json());
    plan.insert(QStringLiteral("target_fps"), targetFps.json());
    plan.insert(QStringLiteral("source_frames"), double(probe.frames));
    plan.insert(QStringLiteral("target_frames"), double(targetFrames));
    plan.insert(QStringLiteral("duration_frames"), double(targetFrames));
    plan.insert(QStringLiteral("width"), probe.width);
    plan.insert(QStringLiteral("height"), probe.height);
    plan.insert(QStringLiteral("has_audio"), probe.hasAudio);
    plan.insert(QStringLiteral("add_to_bin"), addToBin);
    if (!chosen->isAi) {
        plan.insert(QStringLiteral("note"),
                    QStringLiteral("ffmpeg-minterpolate is classical motion-compensated interpolation, NOT an AI/neural model. It was used only "
                                   "because no RIFE/DAIN backend is installed and allow_fallback is true; pass allow_fallback:false to refuse it."));
    }
    if (dryRun) {
        plan.insert(QStringLiteral("hint"), QStringLiteral("Dry run: nothing was started or written. Repeat without dry_run to start the job."));
        QJsonObject planObj;
        planObj.insert(QStringLiteral("tool"), QStringLiteral("ai_interpolate"));
        planObj.insert(QStringLiteral("action"), QStringLiteral("start"));
        planObj.insert(QStringLiteral("backend"), chosen->id);
        planObj.insert(QStringLiteral("factor"), factor);
        plan.insert(QStringLiteral("plan"), planObj);
        return ToolResult::ok(plan);
    }

    auto job = std::make_shared<Job>();
    job->backend = chosen->id;
    job->isAi = chosen->isAi;
    job->model = chosen->modelPath;
    job->factor = factor;
    job->sourcePath = source.path;
    job->binId = source.binId;
    job->outputPath = outputPath;
    job->addToBin = addToBin;
    job->overwrite = overwrite;
    job->sourceFps = probe.fps;
    job->targetFps = targetFps;
    job->sourceFrames = probe.frames;
    job->targetFrames = targetFrames;
    job->width = probe.width;
    job->height = probe.height;
    job->hasAudio = probe.hasAudio;
    job->startedMs = QDateTime::currentMSecsSinceEpoch();
    job->tmp = std::make_shared<QTemporaryDir>();
    if (!job->tmp->isValid()) {
        return codedError(QStringLiteral("io_error"),
                          QStringLiteral("Could not create a temporary directory for the interpolation job (frame intermediates need disk space)."));
    }
    job->stages = buildStages(job, *chosen);
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("backend"), job->backend);
        detail.insert(QStringLiteral("is_ai"), job->isAi);
        detail.insert(QStringLiteral("factor"), job->factor);
        detail.insert(QStringLiteral("source"), job->sourcePath);
        detail.insert(QStringLiteral("output_path"), job->outputPath);
        detail.insert(QStringLiteral("target_frames"), double(job->targetFrames));
        if (!job->binId.isEmpty()) {
            detail.insert(QStringLiteral("bin_id"), job->binId);
        }
        std::weak_ptr<Job> weak = job;
        job->id = JobRegistry::instance().create(QStringLiteral("ai_interpolate"), detail, [weak]() {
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
    JobRegistry::instance().markRunning(job->id, QStringLiteral("interpolating %1x (%2)").arg(factor).arg(job->backend));
    runNextStage(job);

    QJsonObject out = plan;
    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("state"), job->state);
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Poll ai_interpolate action \"status\" with this job_id, then action \"result\" for the output file and the new bin "
                              "clip id (import is one undo step; the original is untouched). The generic jobs tool can also cancel it."));
    return ToolResult::ok(out);
}

std::shared_ptr<Job> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (the job:<uuid> returned by ai_interpolate action \"start\")."));
        return nullptr;
    }
    auto it = jobs().find(jobId);
    if (it == jobs().end()) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No ai_interpolate job \"%1\" in this session (jobs are in-memory and pruned). Start a new one with "
                                          "ai_interpolate action \"start\".")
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
    if (!job.stage.isEmpty() && !isTerminal(job)) {
        out.insert(QStringLiteral("stage"), job.stage);
    }
    out.insert(QStringLiteral("backend"), job.backend);
    out.insert(QStringLiteral("is_ai"), job.isAi);
    out.insert(QStringLiteral("kind"), job.isAi ? QStringLiteral("neural_model") : QStringLiteral("fallback_not_ai"));
    if (!job.model.isEmpty()) {
        out.insert(QStringLiteral("model"), job.model);
    }
    out.insert(QStringLiteral("factor"), job.factor);
    out.insert(QStringLiteral("source"), job.sourcePath);
    if (!job.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.binId);
    }
    out.insert(QStringLiteral("output_path"), job.outputPath);
    out.insert(QStringLiteral("source_fps"), job.sourceFps.json());
    out.insert(QStringLiteral("target_fps"), job.targetFps.json());
    out.insert(QStringLiteral("source_frames"), double(job.sourceFrames));
    out.insert(QStringLiteral("target_frames"), double(job.targetFrames));
    out.insert(QStringLiteral("duration_frames"), double(job.targetFrames));
    out.insert(QStringLiteral("progress"), job.progress < 0 ? QJsonValue() : QJsonValue(job.progress));
    out.insert(QStringLiteral("elapsed_seconds"),
               double((job.finishedMs > 0 ? job.finishedMs : QDateTime::currentMSecsSinceEpoch()) - job.startedMs) / 1000.0);
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    return out;
}

QJsonObject resultJson(const Job &job)
{
    QJsonObject out = jobStatusJson(job);
    out.insert(QStringLiteral("action"), QStringLiteral("result"));
    out.insert(QStringLiteral("validation"), job.validation);
    out.insert(QStringLiteral("add_to_bin"), job.addToBin);
    if (!job.newBinId.isEmpty()) {
        out.insert(QStringLiteral("new_bin_id"), job.newBinId);
        out.insert(QStringLiteral("undoable"), true);
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("New clip %1 is in the bin at %2 fps; the import is a single undo step and the original clip/file is untouched.")
                       .arg(job.newBinId, job.targetFps.rational()));
    } else {
        out.insert(QStringLiteral("undoable"), false);
        if (!job.importError.isEmpty()) {
            out.insert(QStringLiteral("import_error"), job.importError);
        }
    }
    if (!job.isAi) {
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Produced by ffmpeg minterpolate (classical motion compensation), NOT an AI/neural model. Install RIFE/DAIN "
                                  "ncnn for neural interpolation; ai_interpolate action \"backends\" shows what was detected."));
    }
    return out;
}

ToolResult aiInterpolate(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        const std::vector<Backend> backends = detectBackends(args.value(QStringLiteral("model")).toString().trimmed());
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("backends"), backendsJson(backends));
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        QString autoChoice;
        for (const Backend &b : backends) {
            if (b.available) {
                autoChoice = b.id;
                break;
            }
        }
        out.insert(QStringLiteral("auto_backend"), autoChoice.isEmpty() ? QJsonValue() : QJsonValue(autoChoice));
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Auto order: rife-ncnn, dain-ncnn, then ffmpeg-minterpolate (declared non-AI fallback, refused when "
                                  "allow_fallback:false)."));
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("start")) {
        // Permission/revision/dry_run/audit gates; the document itself
        // is only mutated later, when the finished file is imported.
        return runMutation(QStringLiteral("ai_interpolate"), args, [args](bool dryRun) { return startJob(args, dryRun); });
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
        out.insert(QStringLiteral("note"), QStringLiteral("Cancelled; any partial output file was removed and nothing was imported."));
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("result")) {
        if (job->state == QLatin1String("error")) {
            return codedError(QStringLiteral("interpolation_failed"), job->error, jobStatusJson(*job));
        }
        if (job->state == QLatin1String("cancelled")) {
            return codedError(QStringLiteral("cancelled"),
                              QStringLiteral("Job %1 was cancelled and its partial output removed. Start a new job with ai_interpolate action \"start\".")
                                  .arg(job->id),
                              jobStatusJson(*job));
        }
        if (job->state != QLatin1String("done")) {
            return codedError(QStringLiteral("not_ready"),
                              QStringLiteral("Job %1 is still %2 (%3). Poll ai_interpolate action \"status\" until state is \"done\", then call \"result\".")
                                  .arg(job->id, job->state, job->stage),
                              jobStatusJson(*job));
        }
        return ToolResult::ok(resultJson(*job));
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_interpolate action '%1'. Valid actions: backends, start, status, result, cancel.").arg(action));
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

} // namespace

void registerAiInterpolateTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("backends: report detected interpolation backends. start: begin async interpolation of bin_id|path at "
                                             "factor 2|4 -> job_id. status/result/cancel: by job_id."));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("backends"), QStringLiteral("start"), QStringLiteral("status"),
                                                     QStringLiteral("result"), QStringLiteral("cancel")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("bin_id"), prop(QStringLiteral("string"), QStringLiteral("bin:<uuid> from bin_list. Mutually exclusive with path.")));
    properties.insert(QStringLiteral("path"),
                      prop(QStringLiteral("string"), QStringLiteral("Video file to interpolate (inside allowed roots). Mutually exclusive with bin_id.")));
    QJsonObject factor = prop(QStringLiteral("integer"),
                              QStringLiteral("Frame-rate multiplier: 2 or 4 (default 2). Target fps is the exact rational source fps times this factor; "
                                             "duration and audio are preserved."));
    factor.insert(QStringLiteral("enum"), QJsonArray{2, 4});
    factor.insert(QStringLiteral("default"), 2);
    properties.insert(QStringLiteral("factor"), factor);
    QJsonObject backend = prop(QStringLiteral("string"),
                               QStringLiteral("Force a backend; omit/auto prefers rife-ncnn, then dain-ncnn, then the declared non-AI ffmpeg-minterpolate "
                                              "fallback."));
    backend.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("auto"), QStringLiteral("rife-ncnn"), QStringLiteral("dain-ncnn"),
                                                      QStringLiteral("ffmpeg-minterpolate"), QStringLiteral("cloud")});
    properties.insert(QStringLiteral("backend"), backend);
    properties.insert(QStringLiteral("model"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("RIFE model name (e.g. rife-v4.6) or model directory path; DAIN model directory path. Omit for the detected default.")));
    properties.insert(QStringLiteral("output_path"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Output .mp4/.mkv/.mov inside the write roots. Omit to derive <source>-interp<factor>x-<backend>.mp4 next to the source.")));
    properties.insert(QStringLiteral("overwrite"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Replace output_path if it exists (default false; derived names are uniquified instead).")));
    properties.insert(QStringLiteral("add_to_bin"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Import the result as a NEW bin clip in one undo step when done (default true; original untouched). "
                                          "false writes only the file.")));
    properties.insert(QStringLiteral("allow_fallback"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Allow the declared non-AI ffmpeg minterpolate fallback when no RIFE/DAIN backend is installed (default true). "
                                          "false fails with no_backend instead of using classical interpolation.")));
    properties.insert(QStringLiteral("allow_cloud"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Explicit opt-in for backend \"cloud\" (no cloud backend is configured for ai_interpolate; without it cloud is refused).")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from ai_interpolate start (status/result/cancel).")));

    ToolDef def;
    def.name = QStringLiteral("ai_interpolate");
    def.title = QStringLiteral("AI frame interpolation");
    def.description = QStringLiteral("Frame interpolation / fps upconversion as an async job: start {bin_id|path, factor 2|4, backend?, model?, "
                                     "output_path?, add_to_bin?} -> job_id, poll status, fetch result {output_path, new_bin_id, source/target fps as exact "
                                     "rationals, integer frame counts, ffprobe validation}. Neural backends: RIFE ncnn (rife-ncnn-vulkan + model) and DAIN "
                                     "ncnn (dain-ncnn-vulkan), detected honestly; ffmpeg minterpolate is only a declared non-AI fallback (is_ai:false, "
                                     "refusable via allow_fallback:false). With no usable backend it errors no_backend with install steps and fabricates "
                                     "nothing. The result is imported as a new bin clip in one undo step; the original is never modified.");
    def.inputSchema = mutationArgsSchema(properties, QJsonArray{QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) {
        const QString action = args.value(QStringLiteral("action")).toString();
        if (action == QLatin1String("start")) {
            return aiInterpolate(args); // runMutation does permission + audit
        }
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_interpolate"), args, error)) {
            auditLog(QStringLiteral("ai_interpolate"), args, false);
            return error;
        }
        ToolResult result = aiInterpolate(args);
        auditLog(QStringLiteral("ai_interpolate"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
