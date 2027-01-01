/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_detect_tools.h"

#include "mcp/tools/ai_contract.h"

#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "kdenlivesettings.h"
#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "profiles/profilemodel.hpp"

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

constexpr int kExtractTimeoutMs = 600000;   // ffmpeg frame sampling
constexpr int kDetectTimeoutMs = 3600000;   // detector: 1 h ceiling
constexpr int kSceneTimeoutMs = 1800000;    // ffmpeg scene pass
constexpr int kProbeTimeoutMs = 20000;      // python import probe (cached)
constexpr int kMaxDetectionsStored = 100000;
constexpr int kMaxSampledFrames = 20000;
constexpr int kMaxJobsKept = 32;
constexpr qsizetype kMaxRawLogChars = 16 * 1024 * 1024;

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

struct Source {
    QString path;
    QString binId;
    ToolResult error;
    bool ok = false;
};

// Exactly one of bin_id / path; path respects allowed roots for reading
// (same gate and messages as media_analyze / transcribe).
Source resolveSource(const QJsonObject &args)
{
    Source source;
    const QString binId = args.value(QStringLiteral("bin_id")).toString().trimmed();
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    if (!binId.isEmpty() && !path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("Pass either \"bin_id\" or \"path\" for ai_detect start, not both."));
        return source;
    }
    if (binId.isEmpty() && path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("ai_detect start needs \"bin_id\" (bin:<uuid> from bin_list) or \"path\" (media file inside the allowed roots)."));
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
        source.path = path;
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
                                  QStringLiteral("Bin clip %1 source file is missing on disk (%2). Relink it first (media_relink), then detect.")
                                      .arg(source.binId, source.path));
        return source;
    }
    source.ok = true;
    return source;
}

bool numberArg(const QJsonObject &args, const QString &name, double fallback, double min, double max, double &value, ToolResult &error)
{
    value = fallback;
    if (!args.contains(name)) {
        return true;
    }
    const QJsonValue raw = args.value(name);
    if (!raw.isDouble()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be a number between %2 and %3 (default %4).").arg(name).arg(min).arg(max).arg(fallback));
        return false;
    }
    value = raw.toDouble();
    if (!std::isfinite(value) || value < min || value > max) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" value %2 is out of range: valid %3..%4 (default %5). Retry inside the range.")
                               .arg(name)
                               .arg(value)
                               .arg(min)
                               .arg(max)
                               .arg(fallback));
        return false;
    }
    return true;
}

bool stringListArg(const QJsonObject &args, const QString &name, QStringList &value, ToolResult &error)
{
    value.clear();
    if (!args.contains(name)) {
        return true;
    }
    const QJsonValue raw = args.value(name);
    if (!raw.isArray()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be an array of strings, e.g. [\"person\", \"car\"].").arg(name));
        return false;
    }
    for (const QJsonValue &entry : raw.toArray()) {
        const QString text = entry.toString().trimmed();
        if (!entry.isString() || text.isEmpty() || text.size() > 80) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("\"%1\" entries must be non-empty strings of at most 80 characters.").arg(name));
            return false;
        }
        value.append(text);
    }
    return true;
}

QString ffmpegProgram()
{
    const QString configured = KdenliveSettings::ffmpegpath();
    if (!configured.isEmpty() && QFileInfo::exists(configured)) {
        return configured;
    }
    return QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
}

// ------------------------------------------------------------- backends
//
// Detection is honest probing, not guessing: ffmpeg must exist, Python
// candidates are actually run with an import probe (cached per path),
// and a model file must be present where one is required. A backend is
// only "available" when every piece it needs is really there.

struct PythonProbe {
    bool ran = false;
    bool numpy = false;
    bool image = false; // cv2 or PIL
    QString onnxVersion;
    QString mediapipeVersion;
    bool mediapipeSolutionsFace = false;
    bool mediapipeTasks = false;
    QString detail;
};

QMap<QString, PythonProbe> &probeCache()
{
    static QMap<QString, PythonProbe> cache;
    return cache;
}

PythonProbe probePython(const QString &python)
{
    auto cached = probeCache().find(python);
    if (cached != probeCache().end()) {
        return cached.value();
    }
    PythonProbe probe;
    static const QString script = QStringLiteral(
        "import json\n"
        "out={}\n"
        "try:\n import numpy; out['numpy']=numpy.__version__\n"
        "except Exception as e: out['numpy_error']=str(e)\n"
        "try:\n import cv2; out['image']='cv2 '+cv2.__version__\n"
        "except Exception:\n"
        " try:\n  import PIL; out['image']='Pillow '+PIL.__version__\n"
        " except Exception as e: out['image_error']=str(e)\n"
        "try:\n import onnxruntime; out['onnxruntime']=onnxruntime.__version__\n"
        "except Exception as e: out['onnxruntime_error']=str(e)\n"
        "try:\n"
        " import mediapipe as mp; out['mediapipe']=mp.__version__\n"
        " out['mp_solutions_face']=bool(getattr(getattr(mp,'solutions',None),'face_detection',None))\n"
        " try:\n  from mediapipe.tasks.python import vision; out['mp_tasks']=True\n"
        " except Exception: out['mp_tasks']=False\n"
        "except Exception as e: out['mediapipe_error']=str(e)\n"
        "print(json.dumps(out))\n");
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.setProcessEnvironment(scrubbedChildEnvironment());
    process.start(python, {QStringLiteral("-c"), script});
    process.closeWriteChannel();
    if (!process.waitForStarted(5000)) {
        probe.detail = QStringLiteral("could not start %1").arg(python);
        probeCache().insert(python, probe);
        return probe;
    }
    if (!process.waitForFinished(kProbeTimeoutMs)) {
        process.kill();
        process.waitForFinished(5000);
        probe.detail = QStringLiteral("import probe timed out after %1s").arg(kProbeTimeoutMs / 1000);
        probeCache().insert(python, probe);
        return probe;
    }
    probe.ran = true;
    const QString output = QString::fromUtf8(process.readAllStandardOutput());
    QJsonObject root;
    for (const QString &line : output.split(QLatin1Char('\n'))) {
        const QJsonDocument doc = QJsonDocument::fromJson(line.trimmed().toUtf8());
        if (doc.isObject() && doc.object().contains(QStringLiteral("numpy"))) {
            root = doc.object();
        } else if (doc.isObject() && root.isEmpty()) {
            root = doc.object();
        }
    }
    probe.numpy = root.contains(QStringLiteral("numpy"));
    probe.image = root.contains(QStringLiteral("image"));
    probe.onnxVersion = root.value(QStringLiteral("onnxruntime")).toString();
    probe.mediapipeVersion = root.value(QStringLiteral("mediapipe")).toString();
    probe.mediapipeSolutionsFace = root.value(QStringLiteral("mp_solutions_face")).toBool(false);
    probe.mediapipeTasks = root.value(QStringLiteral("mp_tasks")).toBool(false);
    QStringList parts;
    parts.append(probe.numpy ? QStringLiteral("numpy %1").arg(root.value(QStringLiteral("numpy")).toString())
                             : QStringLiteral("no numpy"));
    parts.append(probe.image ? root.value(QStringLiteral("image")).toString() : QStringLiteral("no cv2/Pillow"));
    parts.append(probe.onnxVersion.isEmpty() ? QStringLiteral("no onnxruntime")
                                             : QStringLiteral("onnxruntime %1").arg(probe.onnxVersion));
    parts.append(probe.mediapipeVersion.isEmpty() ? QStringLiteral("no mediapipe")
                                                  : QStringLiteral("mediapipe %1%2%3")
                                                        .arg(probe.mediapipeVersion,
                                                             probe.mediapipeSolutionsFace ? QStringLiteral(" +solutions.face_detection") : QString(),
                                                             probe.mediapipeTasks ? QStringLiteral(" +tasks") : QString()));
    probe.detail = parts.join(QStringLiteral(", "));
    probeCache().insert(python, probe);
    return probe;
}

QStringList pythonCandidates()
{
    QStringList candidates;
    const QString env = QString::fromUtf8(qgetenv("MCPLIVE_AI_DETECT_PYTHON")).trimmed();
    if (!env.isEmpty()) {
        candidates.append(env.contains(QLatin1Char('/')) ? env : QStandardPaths::findExecutable(env));
    }
    // Kdenlive's own venvs, by path only: AbstractPythonInterface::
    // venvPythonExecs() can try to recreate a broken venv, which a
    // read-only detection probe must never trigger.
    const QString localData = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (!localData.isEmpty()) {
#ifdef Q_OS_WIN
        const QStringList venvs = {QStringLiteral("venv-sam/Scripts/python.exe"), QStringLiteral("venv/Scripts/python.exe")};
#else
        const QStringList venvs = {QStringLiteral("venv-sam/bin/python3"), QStringLiteral("venv/bin/python3")};
#endif
        for (const QString &venv : venvs) {
            candidates.append(QDir(localData).absoluteFilePath(venv));
        }
    }
    candidates.append(QStandardPaths::findExecutable(QStringLiteral("python3")));
    candidates.append(QStandardPaths::findExecutable(QStringLiteral("python")));
    QStringList existing;
    for (const QString &candidate : candidates) {
        if (!candidate.isEmpty() && QFileInfo::exists(candidate) && !existing.contains(candidate)) {
            existing.append(candidate);
        }
    }
    return existing;
}

QString aiModelsDir()
{
    const QString appData = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return appData.isEmpty() ? QString() : QDir(appData).absoluteFilePath(QStringLiteral("ai-models"));
}

QStringList modelCandidates(const QStringList &patterns)
{
    const QString dir = aiModelsDir();
    if (dir.isEmpty() || !QDir(dir).exists()) {
        return {};
    }
    QStringList out;
    for (const QString &name : QDir(dir).entryList(patterns, QDir::Files, QDir::Name)) {
        out.append(QDir(dir).absoluteFilePath(name));
    }
    return out;
}

// Model resolution order: explicit arg, env var, single file in the
// ai-models folder. Several candidates is ambiguous, never guessed.
struct ModelChoice {
    QString path;
    QString detail;
};

ModelChoice chooseModel(const QString &modelArg, const char *envName, const QStringList &patterns, const QString &what)
{
    ModelChoice choice;
    if (!modelArg.isEmpty()) {
        choice.path = modelArg;
        choice.detail = QFileInfo::exists(modelArg) ? QStringLiteral("model %1 (argument)").arg(modelArg)
                                                    : QStringLiteral("model argument %1 does not exist").arg(modelArg);
        return choice;
    }
    const QString env = QString::fromUtf8(qgetenv(envName)).trimmed();
    if (!env.isEmpty()) {
        choice.path = env;
        choice.detail = QFileInfo::exists(env) ? QStringLiteral("model %1 (%2)").arg(env, QString::fromLatin1(envName))
                                               : QStringLiteral("%1=%2 does not exist").arg(QString::fromLatin1(envName), env);
        return choice;
    }
    const QStringList candidates = modelCandidates(patterns);
    if (candidates.size() == 1) {
        choice.path = candidates.first();
        choice.detail = QStringLiteral("model %1 (ai-models folder)").arg(choice.path);
    } else if (candidates.size() > 1) {
        choice.detail = QStringLiteral("several %1 models in %2 (%3); pass \"model\" to choose one")
                            .arg(what, aiModelsDir(), candidates.join(QStringLiteral(", ")));
    } else {
        choice.detail = QStringLiteral("no %1 model: pass \"model\" as a file path, set %2, or put exactly one in %3")
                            .arg(what, QString::fromLatin1(envName), aiModelsDir());
    }
    return choice;
}

struct Backend {
    QString id; // ffmpeg-scene | yolo-onnx | mediapipe
    QStringList kinds;
    bool available = false;
    QString detail;
    QString program; // ffmpeg or python
    QString model;
    QString license;
    QString install;
};

std::vector<Backend> detectBackends(const QString &modelArg)
{
    std::vector<Backend> out;
    {
        Backend b;
        b.id = QStringLiteral("ffmpeg-scene");
        b.kinds = {QStringLiteral("scenes")};
        b.program = ffmpegProgram();
        b.available = !b.program.isEmpty();
        b.detail = b.available ? QStringLiteral("%1; scene-score cuts (select='gt(scene,threshold)'), the honest base: it finds hard cuts, "
                                                 "not semantic scenes, and gradual dissolves may be missed")
                                      .arg(b.program)
                               : QStringLiteral("ffmpeg not found (Kdenlive ffmpegpath setting / PATH)");
        b.license = QStringLiteral("ffmpeg itself is LGPL/GPL depending on build; no model weights involved");
        b.install = QStringLiteral("install ffmpeg or fix Kdenlive Settings ffmpegpath");
        out.push_back(b);
    }
    // Probe Python candidates once; yolo and mediapipe may live in
    // different venvs, so keep the first python satisfying each.
    QString yoloPython;
    PythonProbe yoloProbe;
    QString mpPython;
    PythonProbe mpProbe;
    QStringList probed;
    for (const QString &python : pythonCandidates()) {
        if (!yoloPython.isEmpty() && !mpPython.isEmpty()) {
            break;
        }
        const PythonProbe probe = probePython(python);
        probed.append(QStringLiteral("%1 [%2]").arg(python, probe.detail));
        if (yoloPython.isEmpty() && probe.numpy && probe.image && !probe.onnxVersion.isEmpty()) {
            yoloPython = python;
            yoloProbe = probe;
        }
        if (mpPython.isEmpty() && probe.numpy && probe.image && !probe.mediapipeVersion.isEmpty()) {
            mpPython = python;
            mpProbe = probe;
        }
    }
    const QString probedDetail = probed.isEmpty() ? QStringLiteral("no Python interpreter found (MCPLIVE_AI_DETECT_PYTHON, Kdenlive venvs, PATH)")
                                                  : QStringLiteral("probed: %1").arg(probed.join(QStringLiteral("; ")));
    {
        Backend b;
        b.id = QStringLiteral("yolo-onnx");
        b.kinds = {QStringLiteral("objects")};
        b.program = yoloPython;
        const ModelChoice model = chooseModel(modelArg, "MCPLIVE_YOLO_ONNX_MODEL", {QStringLiteral("*.onnx")}, QStringLiteral("YOLO ONNX (.onnx)"));
        b.model = QFileInfo::exists(model.path) && model.path.endsWith(QLatin1String(".onnx"), Qt::CaseInsensitive) ? model.path : QString();
        b.available = !yoloPython.isEmpty() && !b.model.isEmpty();
        QStringList missing;
        if (yoloPython.isEmpty()) {
            missing.append(QStringLiteral("no Python with onnxruntime+numpy+cv2/Pillow (%1)").arg(probedDetail));
        }
        if (b.model.isEmpty()) {
            missing.append(model.detail);
        }
        b.detail = b.available ? QStringLiteral("python %1 [%2]; %3").arg(yoloPython, yoloProbe.detail, model.detail)
                               : missing.join(QStringLiteral("; "));
        b.license = QStringLiteral("WARNING: Ultralytics YOLO (v5/v8/v11) code and official weights are AGPL-3.0 (commercial license sold separately); "
                                   "using such a model can impose AGPL obligations on distribution. YOLOX (Megvii) is Apache-2.0 and is the permissive "
                                   "recommendation; its ONNX export must use decode_in_inference. Check the license of the exact weights file you pass.");
        b.install = QStringLiteral("pip install onnxruntime opencv-python-headless (into a venv; point MCPLIVE_AI_DETECT_PYTHON at it) and provide a "
                                   "YOLOX/YOLO .onnx model via \"model\", MCPLIVE_YOLO_ONNX_MODEL, or the ai-models folder");
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("mediapipe");
        b.program = mpPython;
        const ModelChoice model = chooseModel(modelArg, "MCPLIVE_MEDIAPIPE_MODEL",
                                              {QStringLiteral("*.tflite"), QStringLiteral("*.task")}, QStringLiteral("MediaPipe (.tflite)"));
        b.model = QFileInfo::exists(model.path)
                && (model.path.endsWith(QLatin1String(".tflite"), Qt::CaseInsensitive)
                    || model.path.endsWith(QLatin1String(".task"), Qt::CaseInsensitive))
            ? model.path
            : QString();
        const bool facesReady = !mpPython.isEmpty() && (mpProbe.mediapipeSolutionsFace || (!b.model.isEmpty() && mpProbe.mediapipeTasks));
        const bool objectsReady = !mpPython.isEmpty() && mpProbe.mediapipeTasks && !b.model.isEmpty();
        if (facesReady) {
            b.kinds.append(QStringLiteral("faces"));
        }
        if (objectsReady) {
            b.kinds.append(QStringLiteral("objects"));
        }
        b.available = facesReady || objectsReady;
        QStringList missing;
        if (mpPython.isEmpty()) {
            missing.append(QStringLiteral("no Python with mediapipe+numpy+cv2/Pillow (%1)").arg(probedDetail));
        } else {
            if (!facesReady) {
                missing.append(QStringLiteral("faces need legacy solutions.face_detection or a BlazeFace .tflite model for tasks FaceDetector (%1)")
                                   .arg(model.detail));
            }
            if (!objectsReady) {
                missing.append(QStringLiteral("objects need tasks ObjectDetector plus an EfficientDet .tflite model (%1)").arg(model.detail));
            }
        }
        b.detail = QStringLiteral("python %1 [%2]; %3%4")
                       .arg(mpPython.isEmpty() ? QStringLiteral("(none)") : mpPython, mpProbe.detail, model.detail,
                            missing.isEmpty() ? QString() : QStringLiteral("; missing: %1").arg(missing.join(QStringLiteral("; "))));
        b.license = QStringLiteral("MediaPipe is Apache-2.0; BlazeFace/EfficientDet model files carry their own (permissive) terms -- check the file you pass. "
                                   "Face detection here reports position only, never identity.");
        b.install = QStringLiteral("pip install mediapipe opencv-python-headless (into a venv; point MCPLIVE_AI_DETECT_PYTHON at it); faces work with the "
                                   "bundled legacy solution when present, otherwise pass a BlazeFace .tflite as \"model\"");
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
        entry.insert(QStringLiteral("kinds"), QJsonArray::fromStringList(b.kinds));
        entry.insert(QStringLiteral("available"), b.available);
        entry.insert(QStringLiteral("detail"), b.detail);
        entry.insert(QStringLiteral("license"), b.license);
        entry.insert(QStringLiteral("install"), b.install);
        if (!b.model.isEmpty()) {
            entry.insert(QStringLiteral("model"), b.model);
        }
        array.append(entry);
    }
    return array;
}

QString noBackendMessage(const QString &kind)
{
    return QStringLiteral("No detection backend for kind \"%1\" is installed/configured, so nothing was detected (no fabricated results). "
                          "scenes: install ffmpeg (ffmpeg-scene). objects: pip install onnxruntime opencv-python-headless plus a YOLOX (Apache-2.0, "
                          "preferred) or YOLO .onnx model passed as \"model\" / MCPLIVE_YOLO_ONNX_MODEL -- note Ultralytics YOLO is AGPL-3.0; or "
                          "mediapipe tasks ObjectDetector with an EfficientDet .tflite. faces: pip install mediapipe (position only, no "
                          "identification). Point MCPLIVE_AI_DETECT_PYTHON at the venv python if needed, and call ai_detect action \"backends\" "
                          "to see exactly what was probed.")
        .arg(kind);
}

// ------------------------------------------------------------------ job

struct Detection {
    int sampleIndex = 0;
    double seconds = 0;
    QString label;
    double confidence = 0;
    double x = 0; // normalized box, top-left + size
    double y = 0;
    double w = 0;
    double h = 0;
    int trackId = -1;
};

struct SceneCut {
    double seconds = 0;
    double score = 0;
};

struct Job {
    QString id;
    QString state = QStringLiteral("queued"); // queued|extracting|running|done|error|cancelled
    QString kind;                             // scenes|objects|faces
    QString backend;
    QString model;
    QString python;
    QString sourcePath;
    QString binId;
    Fps fps;
    double sampleFps = 2.0;
    double confidence = 0.25;
    double sceneThreshold = 0.4;
    double trackIou = 0.3;
    int maxWidth = 1280;
    int maxDetections = 2000;
    bool trackEnabled = true;
    QStringList classes;
    QStringList classNames;
    double progress = -1; // 0..1, -1 unknown
    double lastMirroredProgress = -2;
    QString error;
    QString logTail;
    QString rawLog; // scene/extract ffmpeg log (capped), parsed at finish
    bool rawLogTruncated = false;
    std::vector<double> frameTimes; // sampled frame index -> source seconds
    int sampledFrames = 0;
    bool samplingCapped = false;
    int frameWidth = 0;
    int frameHeight = 0;
    QString backendDetail;
    std::vector<Detection> detections;
    std::vector<SceneCut> cuts;
    bool detectionsTruncated = false;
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

void appendLog(Job &job, const QString &chunk, bool keepRaw)
{
    job.logTail += chunk.right(8192);
    if (job.logTail.size() > 4000) {
        job.logTail = job.logTail.right(4000);
    }
    if (keepRaw) {
        if (job.rawLog.size() < kMaxRawLogChars) {
            job.rawLog += chunk.left(kMaxRawLogChars - job.rawLog.size());
            job.rawLogTruncated = job.rawLog.size() >= kMaxRawLogChars;
        } else {
            job.rawLogTruncated = true;
        }
    }
    // Runner progress lines: "PROGRESS done total".
    static const QRegularExpression progressRe(QStringLiteral("PROGRESS (\\d+) (\\d+)"));
    auto it = progressRe.globalMatch(chunk);
    while (it.hasNext()) {
        const auto match = it.next();
        const double done = match.captured(1).toDouble();
        const double total = match.captured(2).toDouble();
        if (total > 0) {
            job.progress = std::clamp(done / total, 0.0, 1.0);
        }
    }
}

// ------------------------------------------------------- JobRegistry mirror
// Same contract as transcribe/render: the generic registry mints the
// job_id, local state stays authoritative for detections/result, and
// `jobs cancel` kills the real process via the registry callback.

void mirrorProgress(const std::shared_ptr<Job> &job)
{
    if (job->progress < 0 || job->progress == job->lastMirroredProgress) {
        return;
    }
    job->lastMirroredProgress = job->progress;
    JobRegistry::instance().updateProgress(job->id, job->progress,
                                           QStringLiteral("detecting %1 (%2, %3)").arg(job->kind, job->backend, job->state));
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
        result.insert(QStringLiteral("kind"), job->kind);
        result.insert(QStringLiteral("backend"), job->backend);
        if (!job->model.isEmpty()) {
            result.insert(QStringLiteral("model"), job->model);
        }
        result.insert(QStringLiteral("source"), job->sourcePath);
        if (job->kind == QLatin1String("scenes")) {
            result.insert(QStringLiteral("scene_cut_count"), int(job->cuts.size()));
        } else {
            result.insert(QStringLiteral("detection_count"), int(job->detections.size()));
            result.insert(QStringLiteral("sampled_frames"), job->sampledFrames);
        }
        result.insert(QStringLiteral("hint"), QStringLiteral("Full result via ai_detect action \"result\" with this job_id."));
        registry.complete(job->id, result, QStringLiteral("detection done"));
    } else if (state == QLatin1String("error")) {
        QJsonObject result;
        result.insert(QStringLiteral("kind"), job->kind);
        result.insert(QStringLiteral("backend"), job->backend);
        result.insert(QStringLiteral("source"), job->sourcePath);
        registry.fail(job->id, error, result);
    } else if (state == QLatin1String("cancelled")) {
        QString ignored;
        registry.cancel(job->id, ignored);
    }
}

void requestCancel(const std::shared_ptr<Job> &job)
{
    if (job->state == QLatin1String("done") || job->state == QLatin1String("error") || job->state == QLatin1String("cancelled")) {
        return;
    }
    if (job->process) {
        job->process->kill();
    }
    finishJob(job, QStringLiteral("cancelled"));
}

// -------------------------------------------------------------- tracking
// Greedy IoU association over sampled frames, same label only. A track
// is positional continuity of a box -- for faces it is explicitly NOT
// an identity: two people crossing can swap tracks, and nothing about
// who someone is is computed or stored.

double boxIou(const Detection &a, const Detection &b)
{
    const double x1 = std::max(a.x, b.x);
    const double y1 = std::max(a.y, b.y);
    const double x2 = std::min(a.x + a.w, b.x + b.w);
    const double y2 = std::min(a.y + a.h, b.y + b.h);
    const double inter = std::max(0.0, x2 - x1) * std::max(0.0, y2 - y1);
    const double unionArea = a.w * a.h + b.w * b.h - inter;
    return unionArea > 0 ? inter / unionArea : 0.0;
}

void assignTracks(Job &job)
{
    std::sort(job.detections.begin(), job.detections.end(), [](const Detection &a, const Detection &b) {
        if (a.seconds != b.seconds) {
            return a.seconds < b.seconds;
        }
        return a.confidence > b.confidence;
    });
    if (!job.trackEnabled) {
        return;
    }
    struct Active {
        int trackId;
        QString label;
        double lastSeconds;
        Detection last;
    };
    std::vector<Active> active;
    const double maxGap = std::max(1.0, 2.5 / std::max(job.sampleFps, 0.01));
    int nextTrackId = 0;
    for (Detection &detection : job.detections) {
        int bestIndex = -1;
        double bestIou = job.trackIou;
        for (int i = 0; i < int(active.size()); ++i) {
            const Active &candidate = active[size_t(i)];
            if (candidate.label != detection.label || detection.seconds - candidate.lastSeconds > maxGap
                || detection.seconds <= candidate.lastSeconds) {
                continue;
            }
            const double iou = boxIou(candidate.last, detection);
            if (iou >= bestIou) {
                bestIou = iou;
                bestIndex = i;
            }
        }
        if (bestIndex >= 0) {
            detection.trackId = active[size_t(bestIndex)].trackId;
            active[size_t(bestIndex)].lastSeconds = detection.seconds;
            active[size_t(bestIndex)].last = detection;
        } else {
            detection.trackId = nextTrackId++;
            active.push_back(Active{detection.trackId, detection.label, detection.seconds, detection});
        }
        // Drop tracks that can no longer match (keeps the scan small).
        active.erase(std::remove_if(active.begin(), active.end(),
                                    [&detection, maxGap](const Active &a) { return detection.seconds - a.lastSeconds > maxGap; }),
                     active.end());
    }
}

// ---------------------------------------------------------------- parsing

bool parseSceneLog(Job &job, QString &error)
{
    static const QRegularExpression ptsRe(QStringLiteral("pts_time:([0-9]+(?:\\.[0-9]+)?)"));
    static const QRegularExpression scoreRe(QStringLiteral("lavfi\\.scene_score=([0-9]+(?:\\.[0-9]+)?)"));
    double pendingPts = -1;
    for (const QString &line : job.rawLog.split(QLatin1Char('\n'))) {
        const auto ptsMatch = ptsRe.match(line);
        if (ptsMatch.hasMatch()) {
            pendingPts = ptsMatch.captured(1).toDouble();
            continue;
        }
        const auto scoreMatch = scoreRe.match(line);
        if (scoreMatch.hasMatch() && pendingPts >= 0) {
            job.cuts.push_back(SceneCut{pendingPts, scoreMatch.captured(1).toDouble()});
            pendingPts = -1;
        }
    }
    if (job.cuts.empty() && job.rawLog.contains(QLatin1String("Stream #")) && !job.rawLog.contains(QLatin1String("Video:"))) {
        error = QStringLiteral("No video stream found in %1, so scenes cannot be detected. Check the file with media_probe.").arg(job.sourcePath);
        return false;
    }
    return true;
}

void parseFrameTimes(Job &job)
{
    static const QRegularExpression ptsRe(QStringLiteral("pts_time:([0-9]+(?:\\.[0-9]+)?)"));
    job.frameTimes.clear();
    auto it = ptsRe.globalMatch(job.rawLog);
    while (it.hasNext()) {
        job.frameTimes.push_back(it.next().captured(1).toDouble());
    }
}

bool parseDetections(const QString &path, Job &job, QString &error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        error = QStringLiteral("Detector produced no readable output at %1. Log tail: %2").arg(path, job.logTail.right(500));
        return false;
    }
    bool sawMeta = false;
    const QString content = QString::fromUtf8(file.readAll());
    for (const QString &line : content.split(QLatin1Char('\n'))) {
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty()) {
            continue;
        }
        const QJsonObject entry = QJsonDocument::fromJson(trimmed.toUtf8()).object();
        if (entry.isEmpty()) {
            continue;
        }
        if (entry.value(QStringLiteral("type")).toString() == QLatin1String("meta")) {
            sawMeta = true;
            job.frameWidth = entry.value(QStringLiteral("width")).toInt();
            job.frameHeight = entry.value(QStringLiteral("height")).toInt();
            job.sampledFrames = entry.value(QStringLiteral("frames")).toInt(job.sampledFrames);
            job.backendDetail = entry.value(QStringLiteral("detail")).toString();
            continue;
        }
        const QJsonArray box = entry.value(QStringLiteral("box")).toArray();
        if (box.size() != 4) {
            continue;
        }
        Detection detection;
        detection.sampleIndex = entry.value(QStringLiteral("frame_index")).toInt(-1);
        detection.label = entry.value(QStringLiteral("label")).toString();
        detection.confidence = entry.value(QStringLiteral("confidence")).toDouble();
        detection.x = std::clamp(box.at(0).toDouble(), 0.0, 1.0);
        detection.y = std::clamp(box.at(1).toDouble(), 0.0, 1.0);
        detection.w = std::clamp(box.at(2).toDouble(), 0.0, 1.0);
        detection.h = std::clamp(box.at(3).toDouble(), 0.0, 1.0);
        if (detection.sampleIndex < 0 || detection.label.isEmpty() || detection.w <= 0 || detection.h <= 0) {
            continue;
        }
        detection.seconds = detection.sampleIndex < int(job.frameTimes.size())
            ? job.frameTimes[size_t(detection.sampleIndex)]
            : double(detection.sampleIndex) / std::max(job.sampleFps, 0.01);
        if (int(job.detections.size()) < kMaxDetectionsStored) {
            job.detections.push_back(detection);
        } else {
            job.detectionsTruncated = true;
        }
    }
    if (!sawMeta) {
        error = QStringLiteral("Detector output at %1 is incomplete (no meta line; it may have crashed mid-run). Log tail: %2")
                    .arg(path, job.logTail.right(800));
        return false;
    }
    assignTracks(job);
    return true;
}

// ------------------------------------------------------------ job chain

void startProcess(const std::shared_ptr<Job> &job, const QString &program, const QStringList &arguments, int timeoutMs, bool keepRaw,
                  const std::function<void(int, QProcess::ExitStatus)> &onFinished)
{
    auto *process = new QProcess();
    job->process = process;
    process->setProcessChannelMode(QProcess::MergedChannels);
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [job, process, keepRaw]() {
        appendLog(*job, QString::fromUtf8(process->readAllStandardOutput()), keepRaw);
        mirrorProgress(job);
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [job, process, keepRaw, onFinished](int exitCode, QProcess::ExitStatus status) {
                         appendLog(*job, QString::fromUtf8(process->readAllStandardOutput()), keepRaw);
                         if (job->state == QLatin1String("cancelled") || job->state == QLatin1String("error")
                             || job->state == QLatin1String("done")) {
                             return; // cancel/timeout/failed-start already finished the job
                         }
                         onFinished(exitCode, status);
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job, program](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && job->state != QLatin1String("cancelled")) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Failed to start %1. Check the backend install (ai_detect action \"backends\"). Log: %2")
                          .arg(program, job->logTail.right(500)));
        }
    });
    auto *timer = new QTimer();
    job->timer = timer;
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [job, process]() {
        process->kill();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Detection timed out and was killed. Try a lower \"sample_fps\", a smaller \"max_width\"/model, or a shorter clip. Log tail: %1")
                      .arg(job->logTail.right(500)));
    });
    timer->start(timeoutMs);
    process->setProcessEnvironment(scrubbedChildEnvironment());
    process->start(program, arguments);
    process->closeWriteChannel();
}

QString runnerScript(); // embedded Python, defined below

void runDetector(const std::shared_ptr<Job> &job)
{
    job->state = QStringLiteral("running");
    JobRegistry::instance().updateProgress(job->id, 0.0, QStringLiteral("detecting %1 (%2)").arg(job->kind, job->backend));
    const QString tmpDir = job->tmp->path();
    const QString framesDir = QDir(tmpDir).absoluteFilePath(QStringLiteral("frames"));
    const QString outputPath = QDir(tmpDir).absoluteFilePath(QStringLiteral("detections.jsonl"));
    const QString runnerPath = QDir(tmpDir).absoluteFilePath(QStringLiteral("ai_detect_runner.py"));
    const QString configPath = QDir(tmpDir).absoluteFilePath(QStringLiteral("config.json"));
    QJsonObject config;
    config.insert(QStringLiteral("mode"), job->backend == QLatin1String("yolo-onnx")
                       ? QStringLiteral("yolo")
                       : (job->kind == QLatin1String("faces") ? QStringLiteral("mediapipe-faces") : QStringLiteral("mediapipe-objects")));
    config.insert(QStringLiteral("model"), job->model);
    config.insert(QStringLiteral("confidence"), job->confidence);
    config.insert(QStringLiteral("classes"), QJsonArray::fromStringList(job->classes));
    config.insert(QStringLiteral("class_names"), QJsonArray::fromStringList(job->classNames));
    config.insert(QStringLiteral("frames_dir"), framesDir);
    config.insert(QStringLiteral("output"), outputPath);
    QFile runnerFile(runnerPath);
    QFile configFile(configPath);
    if (!runnerFile.open(QIODevice::WriteOnly | QIODevice::Text) || runnerFile.write(runnerScript().toUtf8()) < 0
        || !configFile.open(QIODevice::WriteOnly) || configFile.write(QJsonDocument(config).toJson()) < 0) {
        finishJob(job, QStringLiteral("error"), QStringLiteral("Could not write the detector runner/config into %1.").arg(tmpDir));
        return;
    }
    runnerFile.close();
    configFile.close();
    job->rawLog.clear();
    startProcess(job, job->python, {runnerPath, configPath}, kDetectTimeoutMs, false,
                 [job, outputPath](int exitCode, QProcess::ExitStatus status) {
                     if (status == QProcess::CrashExit || exitCode != 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("Detector failed (exit %1). Log tail: %2").arg(exitCode).arg(job->logTail.right(800)));
                         return;
                     }
                     QString error;
                     if (!parseDetections(outputPath, *job, error)) {
                         finishJob(job, QStringLiteral("error"), error);
                         return;
                     }
                     finishJob(job, QStringLiteral("done"));
                 });
}

// ---------------------------------------------------------------- actions

bool backendSupports(const Backend &backend, const QString &kind)
{
    // Kind compatibility is structural, independent of availability:
    // mediapipe may support faces/objects once installed even when the
    // probed kinds list is still empty.
    if (backend.id == QLatin1String("ffmpeg-scene")) {
        return kind == QLatin1String("scenes");
    }
    if (backend.id == QLatin1String("yolo-onnx")) {
        return kind == QLatin1String("objects");
    }
    return kind == QLatin1String("faces") || kind == QLatin1String("objects");
}

ToolResult startJob(const QJsonObject &args)
{
    const QString kind = args.value(QStringLiteral("kind")).toString().trimmed();
    if (kind != QLatin1String("scenes") && kind != QLatin1String("objects") && kind != QLatin1String("faces")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("ai_detect start needs \"kind\": \"scenes\" (ffmpeg cuts), \"objects\" (YOLO ONNX / MediaPipe) or \"faces\" "
                                         "(MediaPipe, position only). Got \"%1\". Call ai_detect action \"backends\" to see what is installed.")
                              .arg(kind));
    }
    const Source source = resolveSource(args);
    if (!source.ok) {
        return source.error;
    }
    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_detect"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_detect"));
    }
    if (AiContract::dryRun(args)) {
        const QString wanted = args.value(QStringLiteral("backend")).toString().trimmed();
        const std::vector<Backend> backends = detectBackends(args.value(QStringLiteral("model")).toString().trimmed());
        bool available = false;
        for (const Backend &b : backends) {
            available = available || (b.available && b.kinds.contains(kind) && (wanted.isEmpty() || b.id == wanted));
        }
        QJsonObject extra;
        extra.insert(QStringLiteral("kind"), kind);
        return AiContract::dryPlan(QStringLiteral("ai_detect"), wanted, available, backendsJson(backends), extra);
    }
    ToolResult error;
    double sampleFps = 2.0;
    double confidence = -1; // backend default when absent
    double sceneThreshold = 0.4;
    double trackIou = 0.3;
    if (!numberArg(args, QStringLiteral("sample_fps"), 2.0, 0.1, 30.0, sampleFps, error)
        || !numberArg(args, QStringLiteral("confidence"), -1.0, -1.0, 1.0, confidence, error)
        || !numberArg(args, QStringLiteral("scene_threshold"), 0.4, 0.01, 1.0, sceneThreshold, error)
        || !numberArg(args, QStringLiteral("track_iou"), 0.3, 0.0, 1.0, trackIou, error)) {
        return error;
    }
    if (args.contains(QStringLiteral("confidence")) && confidence < 0) {
        return codedError(QStringLiteral("invalid_argument"), QStringLiteral("\"confidence\" must be between 0 and 1 (omit it for the backend default)."));
    }
    const int maxWidth = std::clamp(args.value(QStringLiteral("max_width")).toInt(1280), 320, 3840);
    const int maxDetections = std::clamp(args.value(QStringLiteral("max_detections")).toInt(2000), 1, 20000);
    const bool trackEnabled = args.value(QStringLiteral("track")).toBool(true);
    QStringList classes;
    QStringList classNames;
    if (!stringListArg(args, QStringLiteral("classes"), classes, error)
        || !stringListArg(args, QStringLiteral("class_names"), classNames, error)) {
        return error;
    }
    if (!classes.isEmpty() && kind != QLatin1String("objects")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"classes\" only applies to kind \"objects\" (faces are always labeled \"face\", scenes have no labels). "
                                         "Remove it or switch kind."));
    }
    if (!classNames.isEmpty() && kind != QLatin1String("objects")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"class_names\" only applies to kind \"objects\" with the yolo-onnx backend. Remove it or switch kind."));
    }
    const QString modelArg = args.value(QStringLiteral("model")).toString().trimmed();
    if (!modelArg.isEmpty()) {
        if (!QFileInfo::exists(modelArg)) {
            return codedError(QStringLiteral("model_not_installed"),
                              QStringLiteral("Model file not found: %1. Pass an existing .onnx (yolo-onnx) or .tflite (mediapipe) path, or omit \"model\" "
                                             "to use the env var / ai-models folder (see ai_detect action \"backends\").")
                                  .arg(modelArg));
        }
        if (!pathAllowed(modelArg, false)) {
            return codedError(QStringLiteral("path_not_allowed"),
                              QStringLiteral("Model path '%1' is outside the allowed roots for reading. Move it under an allowed root (MCPLIVE_MCP_ROOTS) and retry.")
                                  .arg(modelArg));
        }
    }

    const std::vector<Backend> backends = detectBackends(modelArg);
    const QString wantedBackend = args.value(QStringLiteral("backend")).toString().trimmed();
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
                              QStringLiteral("Unknown backend \"%1\". Valid: ffmpeg-scene, yolo-onnx, mediapipe (or omit to autodetect).").arg(wantedBackend));
        }
        if (!backendSupports(*chosen, kind)) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Backend \"%1\" cannot detect kind \"%2\" (ffmpeg-scene: scenes; yolo-onnx: objects; mediapipe: faces/objects). "
                                             "Pick a matching backend or omit \"backend\" to autodetect.")
                                  .arg(chosen->id, kind));
        }
        if (!chosen->available || !chosen->kinds.contains(kind)) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"),
                              QStringLiteral("Backend \"%1\" is not ready for kind \"%2\": %3 Install: %4. %5")
                                  .arg(chosen->id, kind, chosen->detail, chosen->install, noBackendMessage(kind)),
                              extra);
        }
    } else {
        const QStringList preference = kind == QLatin1String("scenes")
            ? QStringList{QStringLiteral("ffmpeg-scene")}
            : (kind == QLatin1String("faces") ? QStringList{QStringLiteral("mediapipe")}
                                              : QStringList{QStringLiteral("yolo-onnx"), QStringLiteral("mediapipe")});
        for (const QString &id : preference) {
            for (const Backend &b : backends) {
                if (b.id == id && b.available && b.kinds.contains(kind)) {
                    chosen = &b;
                    break;
                }
            }
            if (chosen) {
                break;
            }
        }
        if (!chosen) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"), noBackendMessage(kind), extra);
        }
    }
    if (!modelArg.isEmpty() && chosen->id == QLatin1String("yolo-onnx") && !modelArg.endsWith(QLatin1String(".onnx"), Qt::CaseInsensitive)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("yolo-onnx needs an .onnx model file; \"%1\" does not look like one. Export YOLOX/YOLO to ONNX or pick another backend.")
                              .arg(modelArg));
    }
    if (!modelArg.isEmpty() && chosen->id == QLatin1String("mediapipe")
        && !modelArg.endsWith(QLatin1String(".tflite"), Qt::CaseInsensitive) && !modelArg.endsWith(QLatin1String(".task"), Qt::CaseInsensitive)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("mediapipe tasks needs a .tflite model file; \"%1\" does not look like one (an .onnx belongs to yolo-onnx).")
                              .arg(modelArg));
    }
    if (!classNames.isEmpty() && chosen->id != QLatin1String("yolo-onnx")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"class_names\" only applies to the yolo-onnx backend (chosen: %1). Remove it, or force backend \"yolo-onnx\".")
                              .arg(chosen->id));
    }
    if (confidence < 0) {
        confidence = chosen->id == QLatin1String("yolo-onnx") ? 0.25 : (kind == QLatin1String("faces") ? 0.5 : 0.3);
    }

    auto job = std::make_shared<Job>();
    job->kind = kind;
    job->backend = chosen->id;
    job->model = chosen->model;
    job->python = chosen->id == QLatin1String("ffmpeg-scene") ? QString() : chosen->program;
    job->sourcePath = source.path;
    job->binId = source.binId;
    job->fps = projectFps();
    job->sampleFps = sampleFps;
    job->confidence = confidence;
    job->sceneThreshold = sceneThreshold;
    job->trackIou = trackIou;
    job->maxWidth = maxWidth;
    job->maxDetections = maxDetections;
    job->trackEnabled = trackEnabled;
    job->classes = classes;
    job->classNames = classNames;
    job->startedMs = QDateTime::currentMSecsSinceEpoch();
    job->tmp = std::make_shared<QTemporaryDir>();
    if (!job->tmp->isValid()) {
        return codedError(QStringLiteral("io_error"), QStringLiteral("Could not create a temporary directory for the detection job."));
    }
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("kind"), job->kind);
        detail.insert(QStringLiteral("backend"), job->backend);
        if (!job->model.isEmpty()) {
            detail.insert(QStringLiteral("model"), job->model);
        }
        detail.insert(QStringLiteral("source"), job->sourcePath);
        if (!job->binId.isEmpty()) {
            detail.insert(QStringLiteral("bin_id"), job->binId);
        }
        std::weak_ptr<Job> weak = job;
        job->id = JobRegistry::instance().create(QStringLiteral("ai_detect"), detail, [weak]() {
            auto locked = weak.lock();
            if (!locked) {
                return;
            }
            if (QCoreApplication::instance() && QThread::currentThread() != QCoreApplication::instance()->thread()) {
                QMetaObject::invokeMethod(QCoreApplication::instance(), [locked]() { requestCancel(locked); }, Qt::QueuedConnection);
            } else {
                requestCancel(locked);
            }
        });
    }
    jobs().insert(job->id, job);
    pruneJobs();

    const QString ffmpeg = ffmpegProgram();
    if (kind == QLatin1String("scenes")) {
        job->state = QStringLiteral("running");
        JobRegistry::instance().markRunning(job->id, QStringLiteral("detecting scene cuts (ffmpeg)"));
        const QString filter = QStringLiteral("select='gt(scene,%1)',metadata=print").arg(sceneThreshold, 0, 'f', 3);
        startProcess(job, ffmpeg,
                     {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-i"), source.path, QStringLiteral("-an"),
                      QStringLiteral("-vf"), filter, QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")},
                     kSceneTimeoutMs, true, [job](int exitCode, QProcess::ExitStatus status) {
                         QString parseError;
                         if (!parseSceneLog(*job, parseError)) {
                             finishJob(job, QStringLiteral("error"), parseError);
                             return;
                         }
                         if ((status == QProcess::CrashExit || exitCode != 0) && job->cuts.empty()) {
                             finishJob(job, QStringLiteral("error"),
                                       QStringLiteral("ffmpeg scene detection failed for %1 (exit %2). Log tail: %3")
                                           .arg(job->sourcePath)
                                           .arg(exitCode)
                                           .arg(job->logTail.right(500)));
                             return;
                         }
                         finishJob(job, QStringLiteral("done"));
                     });
    } else {
        const QString framesDir = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("frames"));
        if (!QDir().mkpath(framesDir)) {
            finishJob(job, QStringLiteral("error"), QStringLiteral("Could not create frame sampling directory %1.").arg(framesDir));
            return codedError(QStringLiteral("io_error"), job->error);
        }
        job->state = QStringLiteral("extracting");
        JobRegistry::instance().markRunning(job->id, QStringLiteral("sampling frames (ffmpeg)"));
        // fps sampling + showinfo: pts_time per sampled frame maps the
        // runner's frame_index back to exact source seconds.
        const QString filter = QStringLiteral("fps=%1,scale='min(%2,iw)':-2,showinfo").arg(sampleFps, 0, 'f', 3).arg(maxWidth);
        startProcess(job, ffmpeg,
                     {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"), QStringLiteral("-i"), source.path,
                      QStringLiteral("-an"), QStringLiteral("-vf"), filter, QStringLiteral("-frames:v"), QString::number(kMaxSampledFrames),
                      QStringLiteral("-q:v"), QStringLiteral("3"), QDir(framesDir).absoluteFilePath(QStringLiteral("frame_%06d.jpg"))},
                     kExtractTimeoutMs, true, [job, framesDir](int exitCode, QProcess::ExitStatus status) {
                         parseFrameTimes(*job);
                         const QStringList frames = QDir(framesDir).entryList({QStringLiteral("*.jpg")}, QDir::Files);
                         job->sampledFrames = int(frames.size());
                         job->samplingCapped = job->sampledFrames >= kMaxSampledFrames;
                         if (status == QProcess::CrashExit || exitCode != 0 || frames.isEmpty()) {
                             const bool noVideo = job->rawLog.contains(QLatin1String("Stream #")) && !job->rawLog.contains(QLatin1String("Video:"));
                             finishJob(job, QStringLiteral("error"),
                                       noVideo ? QStringLiteral("No video stream found in %1, so %2 cannot be detected. Check the file with media_probe.")
                                                     .arg(job->sourcePath, job->kind)
                                               : QStringLiteral("ffmpeg could not sample frames from %1 (exit %2). Log tail: %3")
                                                     .arg(job->sourcePath)
                                                     .arg(exitCode)
                                                     .arg(job->logTail.right(500)));
                             return;
                         }
                         runDetector(job);
                     });
    }

    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("start"));
    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("state"), job->state);
    out.insert(QStringLiteral("kind"), job->kind);
    out.insert(QStringLiteral("backend"), job->backend);
    if (!job->model.isEmpty()) {
        out.insert(QStringLiteral("model"), job->model);
    }
    out.insert(QStringLiteral("source"), job->sourcePath);
    if (!job->binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job->binId);
    }
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Poll ai_detect action \"status\" with this job_id, then action \"result\" for scene cuts / detections with tracks. "
                              "The generic jobs tool can also list/cancel it."));
    return ToolResult::ok(out);
}

std::shared_ptr<Job> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (the job:<uuid> returned by ai_detect action \"start\")."));
        return nullptr;
    }
    auto it = jobs().find(jobId);
    if (it == jobs().end()) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No ai_detect job \"%1\" in this session (jobs are in-memory and pruned). Start a new one with ai_detect action \"start\".")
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
    out.insert(QStringLiteral("kind"), job.kind);
    out.insert(QStringLiteral("backend"), job.backend);
    if (!job.model.isEmpty()) {
        out.insert(QStringLiteral("model"), job.model);
    }
    out.insert(QStringLiteral("source"), job.sourcePath);
    if (!job.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.binId);
    }
    out.insert(QStringLiteral("progress"), job.progress < 0 ? QJsonValue() : QJsonValue(job.progress));
    out.insert(QStringLiteral("elapsed_seconds"),
               double((job.finishedMs > 0 ? job.finishedMs : QDateTime::currentMSecsSinceEpoch()) - job.startedMs) / 1000.0);
    if (job.state == QLatin1String("done")) {
        if (job.kind == QLatin1String("scenes")) {
            out.insert(QStringLiteral("scene_cut_count"), int(job.cuts.size()));
        } else {
            out.insert(QStringLiteral("detection_count"), int(job.detections.size()));
            out.insert(QStringLiteral("sampled_frames"), job.sampledFrames);
        }
    }
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    return out;
}

QJsonObject boxJson(const Detection &detection)
{
    QJsonObject box;
    box.insert(QStringLiteral("x"), detection.x);
    box.insert(QStringLiteral("y"), detection.y);
    box.insert(QStringLiteral("width"), detection.w);
    box.insert(QStringLiteral("height"), detection.h);
    return box;
}

ToolResult resultJob(const std::shared_ptr<Job> &job)
{
    if (job->state == QLatin1String("error")) {
        return codedError(QStringLiteral("detection_failed"), job->error, jobStatusJson(*job));
    }
    if (job->state == QLatin1String("cancelled")) {
        return codedError(QStringLiteral("cancelled"),
                          QStringLiteral("Job %1 was cancelled. Start a new detection with ai_detect action \"start\".").arg(job->id),
                          jobStatusJson(*job));
    }
    if (job->state != QLatin1String("done")) {
        return codedError(QStringLiteral("not_ready"),
                          QStringLiteral("Job %1 is still %2. Poll ai_detect action \"status\" until state is \"done\", then call \"result\".")
                              .arg(job->id, job->state),
                          jobStatusJson(*job));
    }
    QJsonObject out = jobStatusJson(*job);
    out.insert(QStringLiteral("action"), QStringLiteral("result"));
    out.insert(QStringLiteral("fps"), job->fps.json());
    if (job->kind == QLatin1String("scenes")) {
        QJsonArray cuts;
        for (const SceneCut &cut : job->cuts) {
            if (cuts.size() >= job->maxDetections) {
                break;
            }
            QJsonObject entry;
            entry.insert(QStringLiteral("frame"), job->fps.frames(cut.seconds));
            entry.insert(QStringLiteral("seconds"), cut.seconds);
            entry.insert(QStringLiteral("score"), cut.score);
            cuts.append(entry);
        }
        out.insert(QStringLiteral("scene_threshold"), job->sceneThreshold);
        out.insert(QStringLiteral("scene_cuts"), cuts);
        out.insert(QStringLiteral("count"), int(job->cuts.size()));
        out.insert(QStringLiteral("truncated"), int(job->cuts.size()) > cuts.size() || job->rawLogTruncated);
        out.insert(QStringLiteral("note"),
                   QStringLiteral("ffmpeg scene-score cuts over the whole source file (trimming not applied), frames at the project fps. This is the "
                                  "honest base detector: hard cuts only, no semantic scene labels; lower \"scene_threshold\" (e.g. 0.2) for gradual "
                                  "transitions. media_analyze scenes is the synchronous equivalent."));
        return ToolResult::ok(out);
    }
    QJsonArray detections;
    for (const Detection &detection : job->detections) {
        if (detections.size() >= job->maxDetections) {
            break;
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("frame"), job->fps.frames(detection.seconds));
        entry.insert(QStringLiteral("seconds"), detection.seconds);
        entry.insert(QStringLiteral("sample_index"), detection.sampleIndex);
        entry.insert(QStringLiteral("label"), detection.label);
        entry.insert(QStringLiteral("confidence"), detection.confidence);
        entry.insert(QStringLiteral("box"), boxJson(detection));
        if (detection.trackId >= 0) {
            entry.insert(QStringLiteral("track_id"), detection.trackId);
        }
        detections.append(entry);
    }
    out.insert(QStringLiteral("detections"), detections);
    out.insert(QStringLiteral("count"), int(job->detections.size()));
    out.insert(QStringLiteral("truncated"), int(job->detections.size()) > detections.size() || job->detectionsTruncated);
    out.insert(QStringLiteral("sample_fps"), job->sampleFps);
    out.insert(QStringLiteral("sampled_frames"), job->sampledFrames);
    out.insert(QStringLiteral("sampling_capped"), job->samplingCapped);
    out.insert(QStringLiteral("confidence"), job->confidence);
    if (job->frameWidth > 0) {
        QJsonObject frameSize;
        frameSize.insert(QStringLiteral("width"), job->frameWidth);
        frameSize.insert(QStringLiteral("height"), job->frameHeight);
        out.insert(QStringLiteral("sampled_frame_size"), frameSize);
    }
    if (!job->backendDetail.isEmpty()) {
        out.insert(QStringLiteral("backend_detail"), job->backendDetail);
    }
    if (job->trackEnabled) {
        QMap<int, std::vector<const Detection *>> byTrack;
        for (const Detection &detection : job->detections) {
            if (detection.trackId >= 0) {
                byTrack[detection.trackId].push_back(&detection);
            }
        }
        QJsonArray tracks;
        int trackBoxBudget = job->maxDetections;
        for (auto it = byTrack.constBegin(); it != byTrack.constEnd(); ++it) {
            const std::vector<const Detection *> &members = it.value();
            QJsonObject track;
            track.insert(QStringLiteral("track_id"), it.key());
            track.insert(QStringLiteral("label"), members.front()->label);
            track.insert(QStringLiteral("start_frame"), job->fps.frames(members.front()->seconds));
            track.insert(QStringLiteral("end_frame"), job->fps.frames(members.back()->seconds));
            track.insert(QStringLiteral("start_seconds"), members.front()->seconds);
            track.insert(QStringLiteral("end_seconds"), members.back()->seconds);
            track.insert(QStringLiteral("count"), int(members.size()));
            double maxConfidence = 0;
            double sumConfidence = 0;
            QJsonArray boxes;
            bool boxesTruncated = false;
            for (const Detection *member : members) {
                maxConfidence = std::max(maxConfidence, member->confidence);
                sumConfidence += member->confidence;
                if (trackBoxBudget <= 0) {
                    boxesTruncated = true;
                    continue;
                }
                --trackBoxBudget;
                QJsonObject entry;
                entry.insert(QStringLiteral("frame"), job->fps.frames(member->seconds));
                entry.insert(QStringLiteral("seconds"), member->seconds);
                entry.insert(QStringLiteral("confidence"), member->confidence);
                entry.insert(QStringLiteral("box"), boxJson(*member));
                boxes.append(entry);
            }
            track.insert(QStringLiteral("max_confidence"), maxConfidence);
            track.insert(QStringLiteral("mean_confidence"), sumConfidence / double(members.size()));
            track.insert(QStringLiteral("boxes"), boxes);
            track.insert(QStringLiteral("boxes_truncated"), boxesTruncated);
            tracks.append(track);
        }
        out.insert(QStringLiteral("tracks"), tracks);
        out.insert(QStringLiteral("track_count"), int(byTrack.size()));
    }
    QString note = QStringLiteral("Whole source file (trimming not applied), sampled at sample_fps; frames are integer frames at the project fps, "
                                  "boxes normalized 0..1 (x,y top-left) in the sampled frame. Tracks are greedy IoU positional continuity between "
                                  "samples, not identity: crossing subjects can swap track_id.");
    if (job->kind == QLatin1String("faces")) {
        note += QStringLiteral(" Faces are position only: no identification, embeddings, landmarks or attributes (age/gender/emotion) are "
                               "computed or returned.");
    }
    if (job->detections.empty()) {
        note += QStringLiteral(" No detections above confidence %1; lower \"confidence\", raise \"sample_fps\"/\"max_width\", or check the model "
                               "matches the content.")
                    .arg(job->confidence);
    }
    out.insert(QStringLiteral("note"), note);
    return ToolResult::ok(out);
}

ToolResult aiDetect(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        const QString modelArg = args.value(QStringLiteral("model")).toString().trimmed();
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("backends"), backendsJson(detectBackends(modelArg)));
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        out.insert(QStringLiteral("ai_models_dir"), aiModelsDir());
        out.insert(QStringLiteral("python_env"), QStringLiteral("MCPLIVE_AI_DETECT_PYTHON"));
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Python candidates (env, Kdenlive venv-sam/venv, PATH) are import-probed once and cached. Faces are position "
                                  "only, never identification. Ultralytics YOLO is AGPL-3.0; YOLOX (Apache-2.0) is the permissive recommendation."));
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
        if (job->state == QLatin1String("done") || job->state == QLatin1String("error") || job->state == QLatin1String("cancelled")) {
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
        return resultJob(job);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_detect action '%1'. Valid actions: backends, start, status, result, cancel.").arg(action));
}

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

QJsonObject stringArray(const QString &description)
{
    QJsonObject p = prop(QStringLiteral("array"), description);
    QJsonObject items;
    items.insert(QStringLiteral("type"), QStringLiteral("string"));
    p.insert(QStringLiteral("items"), items);
    p.insert(QStringLiteral("maxItems"), 256);
    return p;
}

} // namespace

void registerAiDetectTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("backends: report probed detection backends (ffmpeg-scene, yolo-onnx, mediapipe) with licenses/install steps. "
                                             "start: begin async detection {kind, bin_id|path} -> job_id. status/result/cancel: by job_id."));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("backends"), QStringLiteral("start"), QStringLiteral("status"),
                                                     QStringLiteral("result"), QStringLiteral("cancel")});
    properties.insert(QStringLiteral("action"), action);
    QJsonObject kind = prop(QStringLiteral("string"),
                            QStringLiteral("What to detect (start): scenes = ffmpeg scene-score cuts; objects = labeled boxes (YOLO ONNX / MediaPipe); "
                                           "faces = face boxes, position only, never identification."));
    kind.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("scenes"), QStringLiteral("objects"), QStringLiteral("faces")});
    properties.insert(QStringLiteral("kind"), kind);
    QJsonObject backend = prop(QStringLiteral("string"), QStringLiteral("Force a backend; omit to autodetect for the kind."));
    backend.insert(QStringLiteral("enum"),
                   QJsonArray{QStringLiteral("ffmpeg-scene"), QStringLiteral("yolo-onnx"), QStringLiteral("mediapipe"), QStringLiteral("cloud")});
    properties.insert(QStringLiteral("backend"), backend);
    properties.insert(QStringLiteral("bin_id"), prop(QStringLiteral("string"), QStringLiteral("bin:<uuid> from bin_list. Mutually exclusive with path.")));
    properties.insert(QStringLiteral("path"),
                      prop(QStringLiteral("string"), QStringLiteral("Media file to detect in (inside allowed roots). Mutually exclusive with bin_id.")));
    properties.insert(QStringLiteral("model"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Model file path: .onnx for yolo-onnx (YOLOX Apache-2.0 preferred; Ultralytics YOLO is AGPL-3.0), .tflite for "
                                          "mediapipe tasks. Omit to use MCPLIVE_YOLO_ONNX_MODEL / MCPLIVE_MEDIAPIPE_MODEL or a single file in the ai-models "
                                          "folder. Also accepted by backends to check a specific model.")));
    properties.insert(QStringLiteral("classes"),
                      stringArray(QStringLiteral("Objects only: keep only these labels, e.g. [\"person\", \"car\"]. Omit for all labels.")));
    properties.insert(QStringLiteral("class_names"),
                      stringArray(QStringLiteral("yolo-onnx only: class names in model output order for custom models. Omit for COCO-80.")));
    properties.insert(QStringLiteral("confidence"),
                      ranged(QStringLiteral("Minimum detection confidence 0..1 (default: yolo-onnx 0.25, mediapipe faces 0.5, mediapipe objects 0.3)."), 0.0, 1.0));
    properties.insert(QStringLiteral("sample_fps"),
                      ranged(QStringLiteral("Frames sampled per second for objects/faces (default 2, max 30; capped at 20000 sampled frames)."), 0.1, 30.0));
    properties.insert(QStringLiteral("scene_threshold"),
                      ranged(QStringLiteral("Scene-cut score threshold for kind scenes (default 0.4; lower = more cuts)."), 0.01, 1.0));
    QJsonObject maxWidth = prop(QStringLiteral("integer"),
                                QStringLiteral("Sampled frames are downscaled to at most this width for objects/faces (default 1280)."));
    maxWidth.insert(QStringLiteral("minimum"), 320);
    maxWidth.insert(QStringLiteral("maximum"), 3840);
    properties.insert(QStringLiteral("max_width"), maxWidth);
    QJsonObject maxDetections = prop(QStringLiteral("integer"),
                                     QStringLiteral("Maximum detections/cuts in result (default 2000); count/truncated report the rest."));
    maxDetections.insert(QStringLiteral("minimum"), 1);
    maxDetections.insert(QStringLiteral("maximum"), 20000);
    properties.insert(QStringLiteral("max_detections"), maxDetections);
    properties.insert(QStringLiteral("track"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Group detections into positional IoU tracks (default true). Tracks are continuity, not identity.")));
    properties.insert(QStringLiteral("track_iou"),
                      ranged(QStringLiteral("Minimum box IoU to continue a track between samples (default 0.3)."), 0.0, 1.0));
    properties.insert(QStringLiteral("allow_cloud"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Explicit opt-in for backend \"cloud\" (no cloud detect backend is configured; without it cloud is refused).")));
    properties.insert(QStringLiteral("dry_run"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Start only: return the plan and run nothing (succeeds even with no backend installed).")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from ai_detect start (status/result/cancel).")));

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    schema.insert(QStringLiteral("additionalProperties"), false);

    ToolDef def;
    def.name = QStringLiteral("ai_detect");
    def.title = QStringLiteral("Detect scenes, objects and faces");
    def.description = QStringLiteral("Scene/object/face detection as an async job: start {kind: scenes|objects|faces, bin_id|path, backend?, model?, classes?, "
                                     "confidence?, sample_fps?} -> job_id, poll status, fetch result (scene_cuts or detections[{frame,label,confidence,box}] "
                                     "plus positional tracks; integer frames at the project fps, boxes normalized 0..1). scenes uses ffmpeg scene score (honest "
                                     "base, hard cuts only); objects uses YOLO ONNX via ONNX Runtime (YOLOX Apache-2.0 preferred, Ultralytics YOLO AGPL-3.0) or "
                                     "MediaPipe; faces uses MediaPipe, position only -- never identification. With no backend installed it errors honestly "
                                     "(no_backend) with install steps. Read-only: nothing in the project is mutated.");
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), true);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_detect"), args, error)) {
            auditLog(QStringLiteral("ai_detect"), args, false);
            return error;
        }
        ToolResult result = aiDetect(args);
        auditLog(QStringLiteral("ai_detect"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

namespace {

// Embedded detector runner (written to the job temp dir; see
// runDetector). Keeping it in this file means the tool ships without
// new installed data files; a future phase may move it to data/scripts
// alongside the speech/SAM scripts.
QString runnerScript()
{
    return QString::fromUtf8(R"MCPLIVE_PY(# mcplive ai_detect runner (embedded in ai_detect_tools.cpp, written to a
# temp dir per job). Reads config.json, runs one detector over sampled
# frames extracted by ffmpeg, writes detections.jsonl:
#   {"type":"meta","width":W,"height":H,"frames":N,"detail":"..."}
#   {"frame_index":i,"label":"person","confidence":0.9,"box":[x,y,w,h]}
# box is normalized 0..1 (x,y = top-left). Faces: position only -- no
# identity, embeddings, landmarks, age/gender/emotion are ever emitted.
import json
import os
import sys

COCO80 = [
    "person", "bicycle", "car", "motorcycle", "airplane", "bus", "train",
    "truck", "boat", "traffic light", "fire hydrant", "stop sign",
    "parking meter", "bench", "bird", "cat", "dog", "horse", "sheep",
    "cow", "elephant", "bear", "zebra", "giraffe", "backpack", "umbrella",
    "handbag", "tie", "suitcase", "frisbee", "skis", "snowboard",
    "sports ball", "kite", "baseball bat", "baseball glove", "skateboard",
    "surfboard", "tennis racket", "bottle", "wine glass", "cup", "fork",
    "knife", "spoon", "bowl", "banana", "apple", "sandwich", "orange",
    "broccoli", "carrot", "hot dog", "pizza", "donut", "cake", "chair",
    "couch", "potted plant", "bed", "dining table", "toilet", "tv",
    "laptop", "mouse", "remote", "keyboard", "cell phone", "microwave",
    "oven", "toaster", "sink", "refrigerator", "book", "clock", "vase",
    "scissors", "teddy bear", "hair drier", "toothbrush",
]


def load_image_rgb(path):
    """Return an HxWx3 uint8 RGB numpy array via cv2 or PIL."""
    try:
        import cv2
        import numpy as np
        img = cv2.imread(path, cv2.IMREAD_COLOR)
        if img is None:
            raise IOError("cv2 could not read " + path)
        return cv2.cvtColor(img, cv2.COLOR_BGR2RGB)
    except ImportError:
        from PIL import Image
        import numpy as np
        with Image.open(path) as im:
            return np.asarray(im.convert("RGB"))


def resize_rgb(img, width, height):
    try:
        import cv2
        return cv2.resize(img, (width, height), interpolation=cv2.INTER_LINEAR)
    except ImportError:
        from PIL import Image
        import numpy as np
        return np.asarray(Image.fromarray(img).resize((width, height)))


def nms(boxes, scores, labels, iou_threshold=0.45):
    """Class-wise non-maximum suppression. boxes: Nx4 xyxy floats.
    Returns kept indices sorted by descending score."""
    import numpy as np
    if len(boxes) == 0:
        return []
    boxes = np.asarray(boxes, dtype=np.float64)
    scores = np.asarray(scores, dtype=np.float64)
    labels = np.asarray(labels)
    order = scores.argsort()[::-1]
    keep = []
    while len(order) > 0:
        i = int(order[0])
        keep.append(i)
        if len(order) == 1:
            break
        rest = order[1:]
        xx1 = np.maximum(boxes[i, 0], boxes[rest, 0])
        yy1 = np.maximum(boxes[i, 1], boxes[rest, 1])
        xx2 = np.minimum(boxes[i, 2], boxes[rest, 2])
        yy2 = np.minimum(boxes[i, 3], boxes[rest, 3])
        inter = np.maximum(0.0, xx2 - xx1) * np.maximum(0.0, yy2 - yy1)
        area_i = max(0.0, boxes[i, 2] - boxes[i, 0]) * max(0.0, boxes[i, 3] - boxes[i, 1])
        area_r = np.maximum(0.0, boxes[rest, 2] - boxes[rest, 0]) * np.maximum(0.0, boxes[rest, 3] - boxes[rest, 1])
        union = area_i + area_r - inter
        iou = np.where(union > 0, inter / np.maximum(union, 1e-9), 0.0)
        same = labels[rest] == labels[i]
        order = rest[~(same & (iou > iou_threshold))]
    return keep


def decode_yolo(output, input_w, input_h, confidence, class_names):
    """Decode one YOLO-family ONNX output tensor to detections in
    input-pixel xyxy coordinates. Supported layouts:
      [1, 4+nc, N] / [1, N, 4+nc]  Ultralytics YOLOv8/v11 (cx,cy,w,h,scores)
      [1, N, 5+nc]                 YOLOX decoded (cx,cy,w,h,obj,scores);
                                    export must use decode_in_inference
      [1, N, 6]                    end-to-end (x1,y1,x2,y2,conf,class)
    Coordinates <= ~1.5 are treated as normalized and scaled up.
    Returns list of (label, confidence, [x1,y1,x2,y2])."""
    import numpy as np
    arr = np.asarray(output, dtype=np.float64)
    if arr.ndim == 3:
        arr = arr[0]
    if arr.ndim != 2 or arr.size == 0:
        raise ValueError("unexpected YOLO output shape %s" % (np.asarray(output).shape,))
    rows, cols = arr.shape
    # Ultralytics transposed export: [4+nc, N] with N >> 4+nc.
    if rows >= 5 and (cols < 5 or (rows < cols and (rows in (4 + len(class_names), 5 + len(class_names)) or cols > 1000))):
        arr = arr.T
        rows, cols = arr.shape
    boxes, scores, labels = [], [], []
    if cols == 6:
        for r in arr:
            conf = float(r[4])
            cls = int(round(float(r[5])))
            if conf < confidence or cls < 0:
                continue
            boxes.append([float(r[0]), float(r[1]), float(r[2]), float(r[3])])
            scores.append(conf)
            labels.append(cls)
    elif cols >= 5:
        # Distinguish YOLOX (obj at 4, nc = cols-5) from Ultralytics
        # (nc = cols-4): prefer the interpretation whose class count
        # matches the known names; default Ultralytics for 84 cols,
        # YOLOX for 85 cols with COCO.
        nc_names = len(class_names)
        if cols - 5 == nc_names and cols - 4 != nc_names:
            has_obj = True
        elif cols - 4 == nc_names:
            has_obj = False
        else:
            has_obj = cols == 85
        for r in arr:
            if has_obj:
                obj = float(r[4])
                cls_scores = r[5:]
                cls = int(np.argmax(cls_scores))
                conf = obj * float(cls_scores[cls])
            else:
                cls_scores = r[4:]
                cls = int(np.argmax(cls_scores))
                conf = float(cls_scores[cls])
            if conf < confidence:
                continue
            cx, cy, w, h = float(r[0]), float(r[1]), float(r[2]), float(r[3])
            boxes.append([cx - w / 2.0, cy - h / 2.0, cx + w / 2.0, cy + h / 2.0])
            scores.append(conf)
            labels.append(cls)
    else:
        raise ValueError("unexpected YOLO output shape %s" % (np.asarray(output).shape,))
    if not boxes:
        return []
    # Normalized coordinates (some exports): scale to input pixels.
    if max(max(b) for b in boxes) <= 1.5:
        boxes = [[b[0] * input_w, b[1] * input_h, b[2] * input_w, b[3] * input_h] for b in boxes]
    keep = nms(boxes, scores, labels)
    out = []
    for i in keep:
        cls = labels[i]
        label = class_names[cls] if 0 <= cls < len(class_names) else "class_%d" % cls
        out.append((label, float(scores[i]), [float(v) for v in boxes[i]]))
    return out


def letterbox(img, size):
    """Resize keeping aspect into size x size, pad gray. Returns
    (canvas, scale, pad_x, pad_y)."""
    import numpy as np
    h, w = img.shape[0], img.shape[1]
    scale = min(size / float(w), size / float(h))
    new_w, new_h = int(round(w * scale)), int(round(h * scale))
    resized = resize_rgb(img, new_w, new_h)
    canvas = np.full((size, size, 3), 114, dtype=np.uint8)
    pad_x, pad_y = (size - new_w) // 2, (size - new_h) // 2
    canvas[pad_y:pad_y + new_h, pad_x:pad_x + new_w] = resized
    return canvas, scale, pad_x, pad_y


def run_yolo(cfg, frames, emit):
    import numpy as np
    import onnxruntime as ort
    session = ort.InferenceSession(cfg["model"], providers=["CPUExecutionProvider"])
    inp = session.get_inputs()[0]
    shape = inp.shape
    size = 640
    if len(shape) == 4 and isinstance(shape[2], int) and shape[2] > 0:
        size = int(shape[2])
    class_names = cfg.get("class_names") or COCO80
    wanted = set(c.lower() for c in (cfg.get("classes") or []))
    detail = "onnxruntime %s, input %dx%d" % (ort.__version__, size, size)
    for index, path in enumerate(frames):
        img = load_image_rgb(path)
        height, width = img.shape[0], img.shape[1]
        canvas, scale, pad_x, pad_y = letterbox(img, size)
        tensor = canvas.astype(np.float32) / 255.0
        tensor = np.transpose(tensor, (2, 0, 1))[None, :, :, :]
        outputs = session.run(None, {inp.name: tensor})
        for label, conf, box in decode_yolo(outputs[0], size, size, cfg["confidence"], class_names):
            if wanted and label.lower() not in wanted:
                continue
            x1 = (box[0] - pad_x) / scale / width
            y1 = (box[1] - pad_y) / scale / height
            x2 = (box[2] - pad_x) / scale / width
            y2 = (box[3] - pad_y) / scale / height
            emit(index, label, conf, x1, y1, x2, y2)
        print("PROGRESS %d %d" % (index + 1, len(frames)), flush=True)
    return detail


def run_mediapipe_faces(cfg, frames, emit):
    import mediapipe as mp
    model = cfg.get("model") or ""
    if model:
        from mediapipe.tasks import python as mp_python
        from mediapipe.tasks.python import vision
        options = vision.FaceDetectorOptions(
            base_options=mp_python.BaseOptions(model_asset_path=model),
            running_mode=vision.RunningMode.IMAGE,
            min_detection_confidence=cfg["confidence"])
        detector = vision.FaceDetector.create_from_options(options)
        for index, path in enumerate(frames):
            img = load_image_rgb(path)
            height, width = img.shape[0], img.shape[1]
            result = detector.detect(mp.Image(image_format=mp.ImageFormat.SRGB, data=img))
            for det in result.detections:
                bb = det.bounding_box
                conf = det.categories[0].score if det.categories else 0.0
                # Position only: keypoints are deliberately dropped.
                emit(index, "face", float(conf),
                     bb.origin_x / width, bb.origin_y / height,
                     (bb.origin_x + bb.width) / width, (bb.origin_y + bb.height) / height)
            print("PROGRESS %d %d" % (index + 1, len(frames)), flush=True)
        detector.close()
        return "mediapipe %s tasks FaceDetector" % mp.__version__
    solutions = getattr(mp, "solutions", None)
    if solutions is None or not hasattr(solutions, "face_detection"):
        raise RuntimeError(
            "installed mediapipe %s has no legacy solutions.face_detection; "
            "pass a BlazeFace .tflite as \"model\" for the tasks FaceDetector" % mp.__version__)
    detector = solutions.face_detection.FaceDetection(
        model_selection=1, min_detection_confidence=cfg["confidence"])
    for index, path in enumerate(frames):
        img = load_image_rgb(path)
        result = detector.process(img)
        for det in (result.detections or []):
            bb = det.location_data.relative_bounding_box
            conf = det.score[0] if det.score else 0.0
            # Position only: keypoints are deliberately dropped.
            emit(index, "face", float(conf), bb.xmin, bb.ymin,
                 bb.xmin + bb.width, bb.ymin + bb.height)
        print("PROGRESS %d %d" % (index + 1, len(frames)), flush=True)
    detector.close()
    return "mediapipe %s solutions.face_detection" % mp.__version__


def run_mediapipe_objects(cfg, frames, emit):
    import mediapipe as mp
    from mediapipe.tasks import python as mp_python
    from mediapipe.tasks.python import vision
    options = vision.ObjectDetectorOptions(
        base_options=mp_python.BaseOptions(model_asset_path=cfg["model"]),
        running_mode=vision.RunningMode.IMAGE,
        score_threshold=cfg["confidence"])
    detector = vision.ObjectDetector.create_from_options(options)
    wanted = set(c.lower() for c in (cfg.get("classes") or []))
    for index, path in enumerate(frames):
        img = load_image_rgb(path)
        height, width = img.shape[0], img.shape[1]
        result = detector.detect(mp.Image(image_format=mp.ImageFormat.SRGB, data=img))
        for det in result.detections:
            if not det.categories:
                continue
            cat = det.categories[0]
            label = cat.category_name or "object"
            if wanted and label.lower() not in wanted:
                continue
            bb = det.bounding_box
            emit(index, label, float(cat.score),
                 bb.origin_x / width, bb.origin_y / height,
                 (bb.origin_x + bb.width) / width, (bb.origin_y + bb.height) / height)
        print("PROGRESS %d %d" % (index + 1, len(frames)), flush=True)
    detector.close()
    return "mediapipe %s tasks ObjectDetector" % mp.__version__


def clamp01(v):
    return max(0.0, min(1.0, float(v)))


def main(argv):
    if len(argv) != 2:
        sys.stderr.write("usage: ai_detect_runner.py config.json\n")
        return 2
    with open(argv[1], "r", encoding="utf-8") as fh:
        cfg = json.load(fh)
    frames_dir = cfg["frames_dir"]
    frames = [os.path.join(frames_dir, name) for name in sorted(os.listdir(frames_dir))
              if name.lower().endswith((".jpg", ".jpeg", ".png"))]
    if not frames:
        sys.stderr.write("no sampled frames in %s\n" % frames_dir)
        return 1
    first = load_image_rgb(frames[0])
    height, width = int(first.shape[0]), int(first.shape[1])
    out = open(cfg["output"], "w", encoding="utf-8")

    def emit(index, label, conf, x1, y1, x2, y2):
        x1, y1, x2, y2 = clamp01(x1), clamp01(y1), clamp01(x2), clamp01(y2)
        if x2 <= x1 or y2 <= y1:
            return
        out.write(json.dumps({
            "frame_index": index, "label": label,
            "confidence": round(float(conf), 4),
            "box": [round(x1, 5), round(y1, 5), round(x2 - x1, 5), round(y2 - y1, 5)],
        }) + "\n")

    mode = cfg["mode"]
    if mode == "yolo":
        detail = run_yolo(cfg, frames, emit)
    elif mode == "mediapipe-faces":
        detail = run_mediapipe_faces(cfg, frames, emit)
    elif mode == "mediapipe-objects":
        detail = run_mediapipe_objects(cfg, frames, emit)
    else:
        sys.stderr.write("unknown mode %s\n" % mode)
        out.close()
        return 2
    out.write(json.dumps({"type": "meta", "width": width, "height": height,
                          "frames": len(frames), "detail": detail}) + "\n")
    out.close()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv)))MCPLIVE_PY");
}

} // namespace
} // namespace Mcp
