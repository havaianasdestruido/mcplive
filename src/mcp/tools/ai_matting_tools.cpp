/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_matting_tools.h"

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

#include <cmath>
#include <filesystem>
#include <string>
#include <functional>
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

constexpr int kExtractTimeoutMs = 1800000;  // ffmpeg frame extraction: 30 min
constexpr int kMattingTimeoutMs = 7200000;  // backend inference: 2 h ceiling
constexpr int kEncodeTimeoutMs = 3600000;   // ffmpeg alpha encode: 1 h
constexpr int kMaxFrames = 36000;           // ~20 min at 30 fps; trim longer sources
constexpr int kMaxJobsKept = 32;

// rembg models we accept. SAM is excluded (needs point prompts).
// bria-rmbg is rembg's own default and is NOT commercial-use free
// (BRIA licence, paid agreement required), so it is never our default
// and only runs when explicitly named. Every rembg invocation passes
// -m explicitly so the upstream default can never sneak in.
const QStringList &rembgModels()
{
    static const QStringList models = {QStringLiteral("u2net"),          QStringLiteral("u2netp"),
                                       QStringLiteral("u2net_human_seg"), QStringLiteral("u2net_cloth_seg"),
                                       QStringLiteral("silueta"),         QStringLiteral("isnet-general-use"),
                                       QStringLiteral("isnet-anime"),     QStringLiteral("birefnet-general"),
                                       QStringLiteral("birefnet-general-lite"), QStringLiteral("birefnet-portrait"),
                                       QStringLiteral("birefnet-dis"),    QStringLiteral("birefnet-hrsod"),
                                       QStringLiteral("birefnet-cod"),    QStringLiteral("birefnet-massive"),
                                       QStringLiteral("bria-rmbg")};
    return models;
}
const QString kDefaultRembgModel = QStringLiteral("u2net");
const QString kBriaLicenseWarning =
    QStringLiteral("bria-rmbg (RMBG-2.0) is under a BRIA licence that requires a paid agreement for commercial use. "
                   "It was used only because it was named explicitly; for commercial work pick e.g. birefnet-general or u2net.");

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
    const QString configured = KdenliveSettings::ffprobepath();
    if (!configured.isEmpty() && QFileInfo::exists(configured)) {
        return configured;
    }
    return QStandardPaths::findExecutable(QStringLiteral("ffprobe"));
}

QString aiPython()
{
    const QString configured = QString::fromUtf8(qgetenv("MCPLIVE_AI_PYTHON")).trimmed();
    if (!configured.isEmpty()) {
        return configured;
    }
    QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
    if (python.isEmpty()) {
        python = QStandardPaths::findExecutable(QStringLiteral("python"));
    }
    return python;
}

// Synchronous import probe, cached per interpreter+module set. Only run
// when a backend candidate actually exists, so `backends` stays cheap
// on machines without any AI setup.
bool pythonImports(const QString &python, const QString &imports)
{
    static QMap<QString, bool> cache;
    const QString key = python + QLatin1Char('|') + imports;
    auto it = cache.constFind(key);
    if (it != cache.constEnd()) {
        return it.value();
    }
    bool ok = false;
    if (!python.isEmpty() && QFileInfo::exists(python)) {
        QProcess process;
        process.setProcessEnvironment(scrubbedChildEnvironment());
        process.start(python, {QStringLiteral("-c"), QStringLiteral("import ") + imports});
        process.closeWriteChannel();
        if (process.waitForFinished(20000)) {
            ok = process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
        } else {
            process.kill();
            process.waitForFinished(2000);
        }
    }
    cache.insert(key, ok);
    return ok;
}

// ----------------------------------------------------------------- source

struct Source {
    QString path;
    QString binId;
    ToolResult error;
    bool ok = false;
};

// Exactly one of bin_id / path; path respects allowed roots for reading
// (same gate and messages as transcribe).
Source resolveSource(const QJsonObject &args)
{
    Source source;
    const QString binId = args.value(QStringLiteral("bin_id")).toString().trimmed();
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    if (!binId.isEmpty() && !path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("Pass either \"bin_id\" or \"path\" for ai_matting start, not both."));
        return source;
    }
    if (binId.isEmpty() && path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("ai_matting start needs \"bin_id\" (bin:<uuid> from bin_list) or \"path\" (image/video file inside the allowed roots)."));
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
                                  QStringLiteral("Bin clip %1 source file is missing on disk (%2). Relink it first (media_relink), then run ai_matting.")
                                      .arg(source.binId, source.path));
        return source;
    }
    source.ok = true;
    return source;
}

// ------------------------------------------------------------------ probe

struct Probe {
    bool isImage = false;
    int width = 0;
    int height = 0;
    Fps fps;             // source fps (project fps fallback)
    bool fpsFromSource = false;
    int frameCount = -1; // estimated total frames, -1 unknown
    bool hasAudio = false;
    bool probed = false;
};

bool isImageExtension(const QString &path)
{
    static const QStringList exts = {QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"),
                                     QStringLiteral("webp"), QStringLiteral("bmp"), QStringLiteral("tif"),
                                     QStringLiteral("tiff"), QStringLiteral("avif"), QStringLiteral("heic")};
    return exts.contains(QFileInfo(path).suffix().toLower());
}

Fps parseRational(const QString &value, bool &ok)
{
    ok = false;
    const QStringList parts = value.split(QLatin1Char('/'));
    if (parts.size() == 2) {
        bool okNum = false, okDen = false;
        const int num = parts.at(0).toInt(&okNum);
        const int den = parts.at(1).toInt(&okDen);
        if (okNum && okDen && num > 0 && den > 0) {
            ok = true;
            return Fps{num, den};
        }
    }
    return Fps{};
}

// ffprobe (bounded, synchronous like a media_probe call). Without
// ffprobe we fall back to extension + project fps and learn the real
// frame count from the extracted PNGs.
Probe probeSource(const QString &path)
{
    Probe probe;
    probe.isImage = isImageExtension(path);
    probe.fps = projectFps();
    const QString ffprobe = ffprobeProgram();
    if (ffprobe.isEmpty()) {
        return probe;
    }
    QProcess process;
    process.setProcessEnvironment(scrubbedChildEnvironment());
    process.start(ffprobe, {QStringLiteral("-hide_banner"), QStringLiteral("-v"), QStringLiteral("error"),
                            QStringLiteral("-show_streams"), QStringLiteral("-show_format"), QStringLiteral("-of"),
                            QStringLiteral("json"), path});
    process.closeWriteChannel();
    if (!process.waitForFinished(20000)) {
        process.kill();
        process.waitForFinished(2000);
        return probe;
    }
    const QJsonObject root = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
    if (root.isEmpty()) {
        return probe;
    }
    probe.probed = true;
    double duration = root.value(QStringLiteral("format")).toObject().value(QStringLiteral("duration")).toString().toDouble();
    for (const QJsonValue &value : root.value(QStringLiteral("streams")).toArray()) {
        const QJsonObject stream = value.toObject();
        const QString type = stream.value(QStringLiteral("codec_type")).toString();
        if (type == QLatin1String("audio")) {
            probe.hasAudio = true;
        } else if (type == QLatin1String("video") && probe.width == 0) {
            probe.width = stream.value(QStringLiteral("width")).toInt();
            probe.height = stream.value(QStringLiteral("height")).toInt();
            bool ok = false;
            Fps fps = parseRational(stream.value(QStringLiteral("avg_frame_rate")).toString(), ok);
            if (!ok) {
                fps = parseRational(stream.value(QStringLiteral("r_frame_rate")).toString(), ok);
            }
            // Still images probe as a 1-frame video stream, often 25/1.
            const int nbFrames = stream.value(QStringLiteral("nb_frames")).toString().toInt();
            if (probe.isImage || nbFrames == 1) {
                probe.isImage = true;
                probe.frameCount = 1;
            } else if (ok) {
                probe.fps = fps;
                probe.fpsFromSource = true;
            }
            if (!probe.isImage) {
                if (nbFrames > 0) {
                    probe.frameCount = nbFrames;
                } else if (duration > 0 && probe.fps.value() > 0) {
                    probe.frameCount = int(std::llround(duration * probe.fps.value()));
                }
            }
            if (duration <= 0) {
                duration = stream.value(QStringLiteral("duration")).toString().toDouble();
            }
        }
    }
    return probe;
}

// --------------------------------------------------------------- backends

struct Backend {
    QString id; // rembg | modnet | rvm
    bool available = false;
    QString detail;
    QString program;   // rembg executable, or python for modnet/rvm
    QString modelPath; // ONNX path for modnet/rvm (env default)
};

Backend detectOnnxBackend(const QString &id, const char *envVar, const QString &label)
{
    Backend b;
    b.id = id;
    b.program = aiPython();
    b.modelPath = QString::fromUtf8(qgetenv(envVar)).trimmed();
    if (b.modelPath.isEmpty()) {
        b.detail = QStringLiteral("no model configured: set %1 to a %2 ONNX file (or pass it as \"model\" with backend \"%3\")")
                       .arg(QString::fromLatin1(envVar), label, id);
    } else if (!QFileInfo::exists(b.modelPath)) {
        b.detail = QStringLiteral("%1 points to a missing file: %2").arg(QString::fromLatin1(envVar), b.modelPath);
    } else if (b.program.isEmpty()) {
        b.detail = QStringLiteral("no Python interpreter found (set MCPLIVE_AI_PYTHON)");
    } else if (!pythonImports(b.program, QStringLiteral("onnxruntime, PIL, numpy"))) {
        b.detail = QStringLiteral("%1 lacks onnxruntime/Pillow/numpy (pip install onnxruntime pillow numpy, or set MCPLIVE_AI_PYTHON)").arg(b.program);
    } else {
        b.available = true;
        b.detail = QStringLiteral("model %1 via %2 (onnxruntime)").arg(b.modelPath, b.program);
    }
    return b;
}

std::vector<Backend> detectBackends()
{
    std::vector<Backend> out;
    {
        Backend b;
        b.id = QStringLiteral("rembg");
        b.program = QStandardPaths::findExecutable(QStringLiteral("rembg"));
        b.available = !b.program.isEmpty();
        b.detail = b.available
            ? QStringLiteral("%1 (model always passed explicitly with -m; our default %2, never rembg's bria-rmbg default; "
                             "first use of a model downloads it into ~/.rembg/models)")
                  .arg(b.program, kDefaultRembgModel)
            : QStringLiteral("rembg not on PATH (pip install \"rembg[cpu,cli]\")");
        out.push_back(b);
    }
    out.push_back(detectOnnxBackend(QStringLiteral("rvm"), "MCPLIVE_RVM_ONNX", QStringLiteral("RobustVideoMatting")));
    out.push_back(detectOnnxBackend(QStringLiteral("modnet"), "MCPLIVE_MODNET_ONNX", QStringLiteral("MODNet")));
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
        if (b.id == QLatin1String("rembg")) {
            entry.insert(QStringLiteral("models"), QJsonArray::fromStringList(rembgModels()));
            entry.insert(QStringLiteral("default_model"), kDefaultRembgModel);
            entry.insert(QStringLiteral("license_note"),
                         QStringLiteral("rembg is MIT, model weights carry their own licences. bria-rmbg (rembg's upstream default) "
                                        "requires a paid BRIA agreement for commercial use, so ai_matting always passes -m explicitly and "
                                        "defaults to u2net; bria-rmbg runs only when named explicitly."));
        } else if (b.id == QLatin1String("rvm")) {
            entry.insert(QStringLiteral("license_note"),
                         QStringLiteral("RobustVideoMatting code/weights are GPL-3.0; recurrent state is carried across frames "
                                        "(temporally stable video matting, people). Model: MCPLIVE_RVM_ONNX or \"model\" path."));
        } else {
            entry.insert(QStringLiteral("license_note"),
                         QStringLiteral("MODNet is Apache-2.0 (portrait matting, per-frame). Model: MCPLIVE_MODNET_ONNX or \"model\" path."));
        }
        array.append(entry);
    }
    return array;
}

QString noBackendMessage()
{
    return QStringLiteral("No background-removal backend is installed/configured, so nothing was matted. Options: "
                          "(1) pip install \"rembg[cpu,cli]\" so `rembg` is on PATH (ai_matting always passes -m explicitly, default u2net -- "
                          "rembg's own bria-rmbg default needs a paid BRIA licence for commercial use); "
                          "(2) RobustVideoMatting ONNX (best for video of people): pip install onnxruntime pillow numpy and set "
                          "MCPLIVE_RVM_ONNX to the .onnx file; "
                          "(3) MODNet ONNX (portraits): same Python packages and MCPLIVE_MODNET_ONNX. "
                          "Call ai_matting action \"backends\" to see what was detected.");
}

// -------------------------------------------------------- embedded python
// Written into the job temp dir at runtime. MODNet: per-frame matte,
// input resized to a multiple of 32 (or the export's fixed size),
// normalized to [-1, 1]. RVM: recurrent, state tensors carried frame
// to frame in filename order; fgr (decontaminated foreground) + pha
// become RGBA. Both print "frame i/n" progress lines.

const char *kOnnxScript = R"PY(
import os, sys
import numpy as np
from PIL import Image
import onnxruntime as ort

kind, model, in_dir, out_dir = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
os.makedirs(out_dir, exist_ok=True)
names = sorted(n for n in os.listdir(in_dir) if n.lower().endswith(".png"))
if not names:
    sys.exit("no input frames")
providers = [p for p in ("CUDAExecutionProvider", "CPUExecutionProvider")
             if p in ort.get_available_providers()]
sess = ort.InferenceSession(model, providers=providers)
inputs = sess.get_inputs()
out_names = [o.name for o in sess.get_outputs()]

def save_rgba(rgb, alpha, name):
    rgba = np.dstack([rgb, (np.clip(alpha, 0, 1) * 255).astype(np.uint8)])
    Image.fromarray(rgba, "RGBA").save(os.path.join(out_dir, name))

if kind == "modnet":
    shape = inputs[0].shape  # [1, 3, H, W], H/W may be dynamic
    fixed_h = shape[2] if isinstance(shape[2], int) and shape[2] > 0 else None
    fixed_w = shape[3] if isinstance(shape[3], int) and shape[3] > 0 else None
    for i, name in enumerate(names):
        img = Image.open(os.path.join(in_dir, name)).convert("RGB")
        w, h = img.size
        if fixed_h and fixed_w:
            rw, rh = fixed_w, fixed_h
        else:
            scale = min(1.0, 1024.0 / max(w, h))
            rw = max(32, int(round(w * scale / 32)) * 32)
            rh = max(32, int(round(h * scale / 32)) * 32)
        small = img.resize((rw, rh), Image.BILINEAR)
        x = (np.asarray(small, dtype=np.float32) / 255.0 - 0.5) / 0.5
        x = np.transpose(x, (2, 0, 1))[None]
        matte = sess.run(None, {inputs[0].name: x})[0][0, 0]
        alpha = np.asarray(Image.fromarray((np.clip(matte, 0, 1) * 255).astype(np.uint8))
                           .resize((w, h), Image.BILINEAR), dtype=np.float32) / 255.0
        save_rgba(np.asarray(img), alpha, name)
        print("frame %d/%d" % (i + 1, len(names)), flush=True)
else:  # rvm
    first = Image.open(os.path.join(in_dir, names[0])).convert("RGB")
    w, h = first.size
    ratio = min(1.0, max(0.1, 512.0 / max(w, h)))
    hd, wd = max(1, int(round(h * ratio))), max(1, int(round(w * ratio)))
    channels = [16, 20, 40, 64]
    divisors = [2, 4, 8, 16]
    state = []
    for idx in range(4):
        meta = inputs[1 + idx].shape if len(inputs) > 1 + idx else []
        dims = []
        for axis, fallback in enumerate([1, channels[idx],
                                         max(1, -(-hd // divisors[idx])),
                                         max(1, -(-wd // divisors[idx]))]):
            v = meta[axis] if axis < len(meta) else None
            dims.append(v if isinstance(v, int) and v > 0 else fallback)
        state.append(np.zeros(dims, dtype=np.float32))
    for i, name in enumerate(names):
        img = Image.open(os.path.join(in_dir, name)).convert("RGB")
        x = np.transpose(np.asarray(img, dtype=np.float32) / 255.0, (2, 0, 1))[None]
        feed = {inputs[0].name: x}
        for idx in range(4):
            feed[inputs[1 + idx].name] = state[idx]
        if len(inputs) > 5:
            feed[inputs[5].name] = np.array([ratio], dtype=np.float32)
        outs = sess.run(None, feed)
        by_name = dict(zip(out_names, outs))
        fgr = by_name.get("fgr", outs[0])[0]
        pha = by_name.get("pha", outs[1])[0, 0]
        state = list(outs[2:6]) if len(outs) >= 6 else state
        rgb = (np.clip(np.transpose(fgr, (1, 2, 0)), 0, 1) * 255).astype(np.uint8)
        save_rgba(rgb, pha, name)
        print("frame %d/%d" % (i + 1, len(names)), flush=True)
)PY";

// Alpha threshold (below -> 0, rest rescaled) + feather (Gaussian blur
// of the alpha channel, radius in px), in place on RGBA PNGs.
const char *kPostScript = R"PY(
import os, sys
import numpy as np
from PIL import Image, ImageFilter

directory, threshold, feather = sys.argv[1], float(sys.argv[2]), float(sys.argv[3])
names = sorted(n for n in os.listdir(directory) if n.lower().endswith(".png"))
for i, name in enumerate(names):
    path = os.path.join(directory, name)
    img = Image.open(path).convert("RGBA")
    arr = np.asarray(img).astype(np.float32)
    alpha = arr[:, :, 3] / 255.0
    if threshold > 0:
        alpha = np.clip((alpha - threshold) / max(1e-6, 1.0 - threshold), 0, 1)
    alpha_img = Image.fromarray((alpha * 255).astype(np.uint8), "L")
    if feather > 0:
        alpha_img = alpha_img.filter(ImageFilter.GaussianBlur(feather))
    img.putalpha(alpha_img)
    img.save(path)
    print("frame %d/%d" % (i + 1, len(names)), flush=True)
)PY";

bool writeScript(const QString &path, const char *content)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return false;
    }
    file.write(content);
    return true;
}

// -------------------------------------------------------------------- job

struct Job {
    QString id;
    QString state = QStringLiteral("queued"); // queued|extracting|matting|post|encoding|done|error|cancelled
    QString backend;
    QString model;      // rembg model name, or ONNX path
    QString edgeMode;   // rembg only
    double alphaThreshold = 0;
    double featherPx = 0;
    QString sourcePath;
    QString binId;      // source bin clip, when given
    QString outputPath;
    QString outputFormat; // png|webm|mov
    bool keepAudio = true;
    bool addToBin = true;
    bool overwrite = false;
    bool isImage = false;
    bool hasAudio = false;
    int width = 0;
    int height = 0;
    Fps fps;
    int startFrame = 0;
    int endFrame = -1;      // exclusive; -1 = to the end (resolved after extract)
    int framesExpected = -1;
    int framesProcessed = 0;
    QString newBinId;       // wire id bin:<uuid> after import
    QString binError;
    double progress = -1;
    double lastMirroredProgress = -2;
    QString error;
    QString logTail;
    std::shared_ptr<QTemporaryDir> tmp;
    QProcess *process = nullptr;
    QTimer *timer = nullptr;      // stage timeout
    QTimer *pollTimer = nullptr;  // matting output-count progress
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

void mirrorProgress(const std::shared_ptr<Job> &job)
{
    if (job->progress < 0 || job->progress == job->lastMirroredProgress) {
        return;
    }
    job->lastMirroredProgress = job->progress;
    JobRegistry::instance().updateProgress(job->id, job->progress,
                                           QStringLiteral("matting (%1, %2)").arg(job->backend, job->state));
}

// Stage progress windows: extract 0-0.10, matting 0.10-0.85,
// post 0.85-0.90 (skipped when unused), encode 0.90-1.0.
void setStageProgress(const std::shared_ptr<Job> &job, double fraction)
{
    double lo = 0, hi = 1;
    if (job->state == QLatin1String("extracting")) {
        lo = 0.0; hi = 0.10;
    } else if (job->state == QLatin1String("matting")) {
        lo = 0.10; hi = 0.85;
    } else if (job->state == QLatin1String("post")) {
        lo = 0.85; hi = 0.90;
    } else if (job->state == QLatin1String("encoding")) {
        lo = 0.90; hi = 1.0;
    }
    job->progress = lo + (hi - lo) * qBound(0.0, fraction, 1.0);
    mirrorProgress(job);
}

void appendLog(Job &job, const QString &chunk)
{
    job.logTail += chunk.right(8192);
    if (job.logTail.size() > 4000) {
        job.logTail = job.logTail.right(4000);
    }
}

void requestCancel(const std::shared_ptr<Job> &job); // defined after finishJob

QJsonObject resultJson(const Job &job); // defined with the actions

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
    auto &registry = JobRegistry::instance();
    if (state == QLatin1String("done")) {
        registry.complete(job->id, resultJson(*job), QStringLiteral("background removal done"));
    } else if (state == QLatin1String("error")) {
        QJsonObject result;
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
    if (isTerminal(*job)) {
        return;
    }
    if (job->process) {
        job->process->kill();
    }
    // The output only lands at outputPath on success, so a cancelled
    // job leaves no partial file behind (a pre-existing file being
    // overwritten is preserved).
    finishJob(job, QStringLiteral("cancelled"));
}

// ------------------------------------------------------------- job chain

QString framesInDir(const std::shared_ptr<Job> &job)
{
    return QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("frames-in"));
}
QString framesOutDir(const std::shared_ptr<Job> &job)
{
    return QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("frames-out"));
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

int countPngs(const QString &dir)
{
    return int(countPngFiles(dir));
}

void startProcess(const std::shared_ptr<Job> &job, const QString &program, const QStringList &arguments, int timeoutMs,
                  const std::function<void(int, QProcess::ExitStatus)> &onFinished)
{
    if (job->timer) {
        job->timer->stop();
        job->timer->deleteLater();
        job->timer = nullptr;
    }
    auto *process = new QProcess();
    job->process = process;
    process->setProcessChannelMode(QProcess::MergedChannels);
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [job, process]() {
        const QString chunk = QString::fromUtf8(process->readAllStandardOutput());
        appendLog(*job, chunk);
        // ffmpeg -progress prints frame=N; embedded python prints
        // "frame i/n". Both map into the current stage window.
        static const QRegularExpression ffmpegFrame(QStringLiteral("(?:^|\\n)frame=(\\d+)"));
        static const QRegularExpression pythonFrame(QStringLiteral("frame (\\d+)/(\\d+)"));
        auto py = pythonFrame.globalMatch(chunk);
        bool matched = false;
        while (py.hasNext()) {
            const auto match = py.next();
            const int total = match.captured(2).toInt();
            if (total > 0) {
                setStageProgress(job, double(match.captured(1).toInt()) / double(total));
                matched = true;
            }
        }
        if (!matched && job->framesExpected > 0) {
            auto ff = ffmpegFrame.globalMatch(chunk);
            while (ff.hasNext()) {
                setStageProgress(job, double(ff.next().captured(1).toInt()) / double(job->framesExpected));
            }
        }
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [job, onFinished](int exitCode, QProcess::ExitStatus status) {
                         if (job->state == QLatin1String("cancelled") || job->state == QLatin1String("error")
                             || job->state == QLatin1String("done")) {
                             return; // timeout/cancel already finished the job
                         }
                         onFinished(exitCode, status);
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && job->state != QLatin1String("cancelled")) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Failed to start %1 process. Check the backend install (ai_matting action \"backends\"). Log: %2")
                          .arg(job->state, job->logTail.right(500)));
        }
    });
    auto *timer = new QTimer();
    job->timer = timer;
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [job, process]() {
        process->kill();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Background removal timed out in stage \"%1\" and was killed. Trim the range (start_frame/end_frame) "
                                 "or pick a faster model (u2netp). Log tail: %2")
                      .arg(job->state, job->logTail.right(500)));
    });
    timer->start(timeoutMs);
    process->setProcessEnvironment(scrubbedChildEnvironment());
    process->start(program, arguments);
    process->closeWriteChannel();
}

void runMatting(const std::shared_ptr<Job> &job, const Backend &backend);
void runPostOrEncode(const std::shared_ptr<Job> &job);
void runEncode(const std::shared_ptr<Job> &job);
void finalizeOutput(const std::shared_ptr<Job> &job, const QString &tmpOutput);

void runExtract(const std::shared_ptr<Job> &job, const Backend &backend)
{
    job->state = QStringLiteral("extracting");
    setStageProgress(job, 0);
    JobRegistry::instance().markRunning(job->id, QStringLiteral("extracting frames (ffmpeg)"));
    QDir().mkpath(framesInDir(job));
    QDir().mkpath(framesOutDir(job));
    QStringList arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-progress"),
                             QStringLiteral("pipe:1"), QStringLiteral("-y"), QStringLiteral("-i"), job->sourcePath,
                             QStringLiteral("-map"), QStringLiteral("0:v:0"), QStringLiteral("-an")};
    if (job->isImage) {
        arguments << QStringLiteral("-frames:v") << QStringLiteral("1");
    } else {
        const int end = job->endFrame > 0 ? job->endFrame : job->startFrame + kMaxFrames;
        arguments << QStringLiteral("-vf")
                  << QStringLiteral("select='between(n\\,%1\\,%2)'").arg(job->startFrame).arg(end - 1)
                  << QStringLiteral("-fps_mode") << QStringLiteral("passthrough");
    }
    arguments << QStringLiteral("-pix_fmt") << QStringLiteral("rgb24")
              << QDir(framesInDir(job)).absoluteFilePath(QStringLiteral("frame_%06d.png"));
    startProcess(job, ffmpegProgram(), arguments, kExtractTimeoutMs,
                 [job, backend](int exitCode, QProcess::ExitStatus status) {
                     const int extracted = countPngs(framesInDir(job));
                     if (status == QProcess::CrashExit || exitCode != 0 || extracted == 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("ffmpeg could not extract frames from %1 (exit %2, %3 frames; check start_frame/end_frame "
                                                  "against the clip length). Log tail: %4")
                                       .arg(job->sourcePath).arg(exitCode).arg(extracted).arg(job->logTail.right(500)));
                         return;
                     }
                     if (extracted > kMaxFrames) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("Range is %1 frames, over the %2-frame cap. Trim with start_frame/end_frame and retry.")
                                       .arg(extracted).arg(kMaxFrames));
                         return;
                     }
                     job->framesExpected = extracted;
                     if (job->endFrame < 0) {
                         job->endFrame = job->startFrame + extracted;
                     }
                     runMatting(job, backend);
                 });
}

void runMatting(const std::shared_ptr<Job> &job, const Backend &backend)
{
    job->state = QStringLiteral("matting");
    setStageProgress(job, 0);
    QString program;
    QStringList arguments;
    if (backend.id == QLatin1String("rembg")) {
        program = backend.program;
        // -m is ALWAYS explicit: rembg's upstream default (bria-rmbg)
        // is not commercial-use free and must never be picked silently.
        arguments = {QStringLiteral("p"), QStringLiteral("-m"), job->model};
        if (job->edgeMode == QLatin1String("decontaminate")) {
            arguments << QStringLiteral("-dc");
        } else if (job->edgeMode == QLatin1String("alpha_matting")) {
            arguments << QStringLiteral("-a") << QStringLiteral("-af") << QStringLiteral("240")
                      << QStringLiteral("-ab") << QStringLiteral("10") << QStringLiteral("-ae") << QStringLiteral("10");
        } else if (job->edgeMode == QLatin1String("vitmatte")) {
            arguments << QStringLiteral("-vm");
        }
        arguments << framesInDir(job) << framesOutDir(job);
        // rembg folder mode reports no parseable per-frame progress;
        // poll the output folder instead.
        auto *poll = new QTimer();
        job->pollTimer = poll;
        QObject::connect(poll, &QTimer::timeout, poll, [job]() {
            if (job->framesExpected > 0) {
                setStageProgress(job, double(countPngs(framesOutDir(job))) / double(job->framesExpected));
            }
        });
        poll->start(1000);
    } else {
        program = backend.program; // python
        const QString script = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("matting_onnx.py"));
        if (!writeScript(script, kOnnxScript)) {
            finishJob(job, QStringLiteral("error"), QStringLiteral("Could not write the ONNX matting helper into the job temp dir."));
            return;
        }
        arguments = {script, backend.id, job->model, framesInDir(job), framesOutDir(job)};
    }
    startProcess(job, program, arguments, kMattingTimeoutMs,
                 [job](int exitCode, QProcess::ExitStatus status) {
                     if (job->pollTimer) {
                         job->pollTimer->stop();
                         job->pollTimer->deleteLater();
                         job->pollTimer = nullptr;
                     }
                     const int matted = countPngs(framesOutDir(job));
                     if (status == QProcess::CrashExit || exitCode != 0 || matted == 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("Background removal failed (%1, exit %2, %3/%4 frames matted). Log tail: %5")
                                       .arg(job->backend).arg(exitCode).arg(matted).arg(job->framesExpected)
                                       .arg(job->logTail.right(800)));
                         return;
                     }
                     if (matted < job->framesExpected) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("Backend matted only %1 of %2 frames; refusing to encode a truncated clip. Log tail: %3")
                                       .arg(matted).arg(job->framesExpected).arg(job->logTail.right(500)));
                         return;
                     }
                     job->framesProcessed = matted;
                     runPostOrEncode(job);
                 });
}

void runPostOrEncode(const std::shared_ptr<Job> &job)
{
    if (job->alphaThreshold <= 0 && job->featherPx <= 0) {
        runEncode(job);
        return;
    }
    job->state = QStringLiteral("post");
    setStageProgress(job, 0);
    const QString script = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("alpha_post.py"));
    if (!writeScript(script, kPostScript)) {
        finishJob(job, QStringLiteral("error"), QStringLiteral("Could not write the alpha post-processing helper into the job temp dir."));
        return;
    }
    startProcess(job, aiPython(),
                 {script, framesOutDir(job), QString::number(job->alphaThreshold, 'f', 4),
                  QString::number(job->featherPx, 'f', 2)},
                 kMattingTimeoutMs, [job](int exitCode, QProcess::ExitStatus status) {
                     if (status == QProcess::CrashExit || exitCode != 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("Alpha threshold/feather post-processing failed (exit %1). Log tail: %2")
                                       .arg(exitCode).arg(job->logTail.right(500)));
                         return;
                     }
                     runEncode(job);
                 });
}

void runEncode(const std::shared_ptr<Job> &job)
{
    if (job->outputFormat == QLatin1String("png")) {
        const QStringList frames = QDir(framesOutDir(job)).entryList({QStringLiteral("*.png")}, QDir::Files, QDir::Name);
        if (frames.isEmpty()) {
            finishJob(job, QStringLiteral("error"), QStringLiteral("Matting produced no PNG to deliver."));
            return;
        }
        finalizeOutput(job, QDir(framesOutDir(job)).absoluteFilePath(frames.first()));
        return;
    }
    job->state = QStringLiteral("encoding");
    setStageProgress(job, 0);
    const QString tmpOutput = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("output.") + job->outputFormat);
    const double durationSeconds = job->fps.value() > 0 ? job->framesProcessed / job->fps.value() : 0;
    QStringList arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-progress"),
                             QStringLiteral("pipe:1"), QStringLiteral("-y"),
                             QStringLiteral("-framerate"), QStringLiteral("%1/%2").arg(job->fps.num).arg(job->fps.den),
                             QStringLiteral("-i"),
                             QDir(framesOutDir(job)).absoluteFilePath(QStringLiteral("frame_%06d.png"))};
    const bool withAudio = job->keepAudio && job->hasAudio && !job->isImage;
    if (withAudio) {
        const double startSeconds = job->fps.value() > 0 ? job->startFrame / job->fps.value() : 0;
        arguments << QStringLiteral("-ss") << QString::number(startSeconds, 'f', 3)
                  << QStringLiteral("-i") << job->sourcePath;
    }
    arguments << QStringLiteral("-map") << QStringLiteral("0:v:0");
    if (withAudio) {
        arguments << QStringLiteral("-map") << QStringLiteral("1:a:0");
    }
    if (job->outputFormat == QLatin1String("webm")) {
        arguments << QStringLiteral("-c:v") << QStringLiteral("libvpx-vp9")
                  << QStringLiteral("-pix_fmt") << QStringLiteral("yuva420p")
                  << QStringLiteral("-b:v") << QStringLiteral("0")
                  << QStringLiteral("-crf") << QStringLiteral("18")
                  << QStringLiteral("-auto-alt-ref") << QStringLiteral("0")
                  << QStringLiteral("-cpu-used") << QStringLiteral("2");
        if (withAudio) {
            arguments << QStringLiteral("-c:a") << QStringLiteral("libopus")
                      << QStringLiteral("-b:a") << QStringLiteral("128k");
        }
    } else if (job->outputFormat == QLatin1String("mkv")) { // FFV1 lossless alpha
        arguments << QStringLiteral("-c:v") << QStringLiteral("ffv1")
                  << QStringLiteral("-level") << QStringLiteral("3")
                  << QStringLiteral("-pix_fmt") << QStringLiteral("yuva420p");
        if (withAudio) {
            arguments << QStringLiteral("-c:a") << QStringLiteral("flac");
        }
    } else { // mov, ProRes 4444 with alpha
        arguments << QStringLiteral("-c:v") << QStringLiteral("prores_ks")
                  << QStringLiteral("-profile:v") << QStringLiteral("4444")
                  << QStringLiteral("-pix_fmt") << QStringLiteral("yuva444p10le")
                  << QStringLiteral("-vendor") << QStringLiteral("apl0");
        if (withAudio) {
            arguments << QStringLiteral("-c:a") << QStringLiteral("aac")
                      << QStringLiteral("-b:a") << QStringLiteral("192k");
        }
    }
    if (durationSeconds > 0) {
        arguments << QStringLiteral("-t") << QString::number(durationSeconds, 'f', 3);
    }
    arguments << tmpOutput;
    startProcess(job, ffmpegProgram(), arguments, kEncodeTimeoutMs,
                 [job, tmpOutput](int exitCode, QProcess::ExitStatus status) {
                     if (status == QProcess::CrashExit || exitCode != 0 || !QFileInfo::exists(tmpOutput)) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("ffmpeg could not encode the alpha %1 (exit %2). Log tail: %3")
                                       .arg(job->outputFormat).arg(exitCode).arg(job->logTail.right(800)));
                         return;
                     }
                     finalizeOutput(job, tmpOutput);
                 });
}

// Move the finished file to outputPath (only now does anything appear
// there), then import into the bin as one undo step.
void finalizeOutput(const std::shared_ptr<Job> &job, const QString &tmpOutput)
{
    const QString parent = QFileInfo(job->outputPath).absolutePath();
    if (!QDir().mkpath(parent)) {
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Could not create output directory %1.").arg(parent));
        return;
    }
    if (QFileInfo::exists(job->outputPath) && !QFile::remove(job->outputPath)) {
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Output %1 exists and could not be replaced.").arg(job->outputPath));
        return;
    }
    if (!QFile::rename(tmpOutput, job->outputPath) && !QFile::copy(tmpOutput, job->outputPath)) {
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Could not move the matted result to %1 (check write permission / allowed roots).").arg(job->outputPath));
        return;
    }
    if (job->addToBin) {
        auto model = pCore ? pCore->projectItemModel() : nullptr;
        if (!model) {
            job->binError = QStringLiteral("no project open at completion; file written but not imported");
        } else {
            Fun undo = []() { return true; };
            Fun redo = []() { return true; };
            const QString binId = ClipCreator::createClipFromFile(job->outputPath, QStringLiteral("-1"), model, undo, redo);
            if (binId.isEmpty() || binId == QLatin1String("-1")) {
                job->binError = QStringLiteral("bin import failed (unsupported media?); file written, import it with bin_import");
            } else {
                pCore->pushUndo(undo, redo, QStringLiteral("AI background removal"));
                if (auto clip = model->getClipByBinID(binId)) {
                    const QString controlUuid = normalizeUuidString(clip->getControlUuid());
                    job->newBinId = QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
                } else {
                    job->newBinId = QString(QLatin1String("bin:") + binId);
                }
            }
        }
    }
    finishJob(job, QStringLiteral("done"));
}

// ---------------------------------------------------------------- actions

bool intArg(const QJsonObject &args, const QString &key, int fallback, int &out)
{
    if (!args.contains(key) || args.value(key).isNull()) {
        out = fallback;
        return true;
    }
    const QJsonValue value = args.value(key);
    // Range-check as double first: int(1e20) is UB, and an uncapped
    // start_frame near INT_MAX overflows startFrame + kMaxFrames later.
    if (!value.isDouble() || !std::isfinite(value.toDouble()) || std::floor(value.toDouble()) != value.toDouble()
        || value.toDouble() < -1 || value.toDouble() > 100000000) {
        return false;
    }
    out = int(value.toDouble());
    return true;
}

ToolResult startJob(const QJsonObject &args)
{
    const Source source = resolveSource(args);
    if (!source.ok) {
        return source.error;
    }
    const QString wantedBackend = args.value(QStringLiteral("backend")).toString().trimmed();
    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_matting"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_matting"));
    }
    if (AiContract::dryRun(args)) {
        const std::vector<Backend> backends = detectBackends();
        bool available = false;
        for (const Backend &b : backends) {
            available = available || (b.available && (wantedBackend.isEmpty() || b.id == wantedBackend));
        }
        return AiContract::dryPlan(QStringLiteral("ai_matting"), wantedBackend, available, backendsJson(backends));
    }
    QString model = args.value(QStringLiteral("model")).toString().trimmed();
    const QString edgeMode = args.value(QStringLiteral("edge_mode")).toString().trimmed().isEmpty()
        ? QStringLiteral("none") : args.value(QStringLiteral("edge_mode")).toString().trimmed();
    if (!QStringList{QStringLiteral("none"), QStringLiteral("decontaminate"), QStringLiteral("alpha_matting"),
                     QStringLiteral("vitmatte")}.contains(edgeMode)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"edge_mode\" must be none, decontaminate, alpha_matting or vitmatte (rembg only; got \"%1\").").arg(edgeMode));
    }
    const double alphaThreshold = args.contains(QStringLiteral("alpha_threshold"))
        ? args.value(QStringLiteral("alpha_threshold")).toDouble(-1) : 0.0;
    if (alphaThreshold < 0 || alphaThreshold > 0.95) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"alpha_threshold\" must be between 0 and 0.95 (alpha at/below it becomes transparent, the rest is rescaled)."));
    }
    const double featherPx = args.contains(QStringLiteral("feather_px"))
        ? args.value(QStringLiteral("feather_px")).toDouble(-1) : 0.0;
    if (featherPx < 0 || featherPx > 50) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"feather_px\" must be between 0 and 50 (Gaussian blur radius applied to the alpha edge)."));
    }
    if ((alphaThreshold > 0 || featherPx > 0)
        && !pythonImports(aiPython(), QStringLiteral("PIL, numpy"))) {
        return codedError(QStringLiteral("no_backend"),
                          QStringLiteral("alpha_threshold/feather_px post-processing needs a Python with Pillow+numpy (pip install pillow numpy, "
                                         "or set MCPLIVE_AI_PYTHON). Drop both parameters to skip post-processing."));
    }
    int startFrame = 0;
    int endFrame = -1;
    if (!intArg(args, QStringLiteral("start_frame"), 0, startFrame) || startFrame < 0) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"start_frame\" must be an integer frame >= 0 (source frames, inclusive)."));
    }
    if (!intArg(args, QStringLiteral("end_frame"), -1, endFrame) || endFrame == 0 || endFrame < -1) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"end_frame\" must be an integer frame > start_frame (exclusive), or omitted for the end of the source."));
    }
    if (endFrame > 0 && endFrame <= startFrame) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"end_frame\" (%1, exclusive) must be greater than \"start_frame\" (%2).").arg(endFrame).arg(startFrame));
    }
    if (endFrame > 0 && endFrame - startFrame > kMaxFrames) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Range is %1 frames, over the %2-frame cap. Split it into shorter start_frame/end_frame ranges.")
                              .arg(endFrame - startFrame).arg(kMaxFrames));
    }

    const Probe probe = probeSource(source.path);
    if (probe.isImage && (startFrame != 0 || endFrame > 1)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Source is a still image; start_frame/end_frame do not apply. Omit them."));
    }
    if (!probe.isImage && probe.frameCount > 0 && startFrame >= probe.frameCount) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"start_frame\" %1 is past the end of the source (~%2 frames at %3/%4 fps).")
                              .arg(startFrame).arg(probe.frameCount).arg(probe.fps.num).arg(probe.fps.den));
    }

    QString outputFormat = args.value(QStringLiteral("output_format")).toString().trimmed().toLower();
    if (outputFormat.isEmpty() || outputFormat == QLatin1String("auto")) {
        outputFormat = probe.isImage ? QStringLiteral("png") : QStringLiteral("mov");
    }
    if (!QStringList{QStringLiteral("png"), QStringLiteral("webm"), QStringLiteral("mov"), QStringLiteral("mkv")}.contains(outputFormat)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"output_format\" must be auto, png (still), mov (ProRes 4444 alpha), mkv (FFV1 alpha, lossless) or webm (VP9 alpha)."));
    }
    if (probe.isImage && outputFormat != QLatin1String("png")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Source is a still image, so output_format must be png (got \"%1\").").arg(outputFormat));
    }
    if (!probe.isImage && outputFormat == QLatin1String("png")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Source is video; output_format png would keep only one frame. Use mov, mkv or webm, or trim to a still first."));
    }

    const bool addToBin = args.contains(QStringLiteral("add_to_bin"))
        ? args.value(QStringLiteral("add_to_bin")).toBool(true) : true;
    if (addToBin && !(pCore && pCore->projectItemModel())) {
        return codedError(QStringLiteral("no_project"),
                          QStringLiteral("add_to_bin is true but no project is open. Open a project first, or pass add_to_bin:false to only write the file."));
    }
    const bool overwrite = args.value(QStringLiteral("overwrite")).toBool(false);
    QString outputPath = args.value(QStringLiteral("output_path")).toString().trimmed();
    const QFileInfo sourceInfo(source.path);
    if (outputPath.isEmpty()) {
        const QString base = sourceInfo.absolutePath() + QLatin1Char('/') + sourceInfo.completeBaseName()
            + QStringLiteral("-nobg.");
        outputPath = base + outputFormat;
        for (int i = 1; QFileInfo::exists(outputPath) && i < 1000; ++i) {
            outputPath = base.left(base.size() - 1) + QStringLiteral("-%1.").arg(i) + outputFormat;
        }
    } else {
        if (!outputPath.endsWith(QLatin1Char('.') + outputFormat, Qt::CaseInsensitive)) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"output_path\" must end in .%1 for output_format \"%1\" (got \"%2\").")
                                  .arg(outputFormat, outputPath));
        }
        if (QFileInfo::exists(outputPath) && !overwrite) {
            return codedError(QStringLiteral("output_exists"),
                              QStringLiteral("Output %1 already exists. Pick another output_path, or pass overwrite:true to replace it "
                                             "(the old file is only replaced once matting succeeds).").arg(outputPath));
        }
    }
    if (!pathAllowed(outputPath, true)) {
        QJsonObject extra;
        extra.insert(QStringLiteral("output_path"), outputPath);
        return codedError(QStringLiteral("path_not_allowed"),
                          QStringLiteral("Output path '%1' is outside the allowed roots for writing. Use a path under an allowed root "
                                         "(MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.").arg(outputPath),
                          extra);
    }
    if (QFileInfo(outputPath).absoluteFilePath() == sourceInfo.absoluteFilePath()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"output_path\" must differ from the source; matting never overwrites its input."));
    }

    // Backend selection: explicit, else rembg > rvm (video) > modnet.
    // For video, RVM is preferred over MODNet (temporal stability);
    // rembg first because it needs no model-path configuration.
    const std::vector<Backend> backends = detectBackends();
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
                              QStringLiteral("Unknown backend \"%1\". Valid: rembg, rvm, modnet (or omit to autodetect).").arg(wantedBackend));
        }
        // An explicit ONNX model path can make modnet/rvm usable even
        // when the env var is unset; re-check with the given model.
        if (!chosen->available && chosen->id != QLatin1String("rembg") && !model.isEmpty()
            && QFileInfo::exists(model)
            && pythonImports(aiPython(), QStringLiteral("onnxruntime, PIL, numpy"))) {
            static thread_local Backend patched;
            patched = *chosen;
            patched.available = true;
            patched.program = aiPython();
            patched.modelPath = model;
            chosen = &patched;
        }
        if (!chosen->available) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"),
                              QStringLiteral("Backend \"%1\" is not available: %2. %3").arg(chosen->id, chosen->detail, noBackendMessage()), extra);
        }
    } else {
        const QStringList preference = probe.isImage
            ? QStringList{QStringLiteral("rembg"), QStringLiteral("modnet"), QStringLiteral("rvm")}
            : QStringList{QStringLiteral("rembg"), QStringLiteral("rvm"), QStringLiteral("modnet")};
        for (const QString &id : preference) {
            for (const Backend &b : backends) {
                if (b.id == id && b.available) {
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
            return codedError(QStringLiteral("no_backend"), noBackendMessage(), extra);
        }
    }

    if (chosen->id == QLatin1String("rembg")) {
        if (model.isEmpty()) {
            model = kDefaultRembgModel; // never rembg's bria-rmbg default
        }
        if (!rembgModels().contains(model)) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Unknown rembg model \"%1\". Valid: %2.").arg(model, rembgModels().join(QStringLiteral(", "))));
        }
    } else {
        if (edgeMode != QLatin1String("none")) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"edge_mode\" only applies to the rembg backend; %1 already produces a soft matte. "
                                             "Use alpha_threshold/feather_px to tune its edge.").arg(chosen->id));
        }
        if (model.isEmpty()) {
            model = chosen->modelPath;
        }
        if (model.isEmpty() || !QFileInfo::exists(model)) {
            return codedError(QStringLiteral("model_not_installed"),
                              QStringLiteral("%1 needs an ONNX model file: pass \"model\" as its path (inside the allowed roots) or set %2.")
                                  .arg(chosen->id, chosen->id == QLatin1String("rvm")
                                       ? QStringLiteral("MCPLIVE_RVM_ONNX") : QStringLiteral("MCPLIVE_MODNET_ONNX")));
        }
        if (!pathAllowed(model, false)) {
            return codedError(QStringLiteral("path_not_allowed"),
                              QStringLiteral("Model path '%1' is outside the allowed roots for reading. Move it under an allowed root (MCPLIVE_MCP_ROOTS) and retry.")
                                  .arg(model));
        }
    }

    if (ffmpegProgram().isEmpty()) {
        return codedError(QStringLiteral("no_ffmpeg"),
                          QStringLiteral("ffmpeg was not found (Kdenlive ffmpegpath setting / PATH); matting needs it to extract frames and encode alpha. "
                                         "Install ffmpeg or fix the setting, then retry."));
    }

    auto job = std::make_shared<Job>();
    job->backend = chosen->id;
    job->model = model;
    job->edgeMode = edgeMode;
    job->alphaThreshold = alphaThreshold;
    job->featherPx = featherPx;
    job->sourcePath = source.path;
    job->binId = source.binId;
    job->outputPath = QFileInfo(outputPath).absoluteFilePath();
    job->outputFormat = outputFormat;
    job->keepAudio = args.contains(QStringLiteral("keep_audio"))
        ? args.value(QStringLiteral("keep_audio")).toBool(true) : true;
    job->addToBin = addToBin;
    job->overwrite = overwrite;
    job->isImage = probe.isImage;
    job->hasAudio = probe.hasAudio;
    job->width = probe.width;
    job->height = probe.height;
    job->fps = probe.fps;
    job->startFrame = startFrame;
    job->endFrame = endFrame;
    job->framesExpected = probe.isImage ? 1
        : (endFrame > 0 ? endFrame - startFrame
                        : (probe.frameCount > 0 ? probe.frameCount - startFrame : -1));
    job->startedMs = QDateTime::currentMSecsSinceEpoch();
    job->tmp = std::make_shared<QTemporaryDir>();
    if (!job->tmp->isValid()) {
        return codedError(QStringLiteral("io_error"), QStringLiteral("Could not create a temporary directory for the matting job."));
    }
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("backend"), job->backend);
        detail.insert(QStringLiteral("model"), job->model);
        detail.insert(QStringLiteral("source"), job->sourcePath);
        detail.insert(QStringLiteral("output_path"), job->outputPath);
        if (!job->binId.isEmpty()) {
            detail.insert(QStringLiteral("bin_id"), job->binId);
        }
        std::weak_ptr<Job> weak = job;
        job->id = JobRegistry::instance().create(QStringLiteral("ai_matting"), detail, [weak]() {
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
    runExtract(job, *chosen);

    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("start"));
    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("state"), job->state);
    out.insert(QStringLiteral("backend"), job->backend);
    out.insert(QStringLiteral("model"), job->model);
    out.insert(QStringLiteral("source"), job->sourcePath);
    out.insert(QStringLiteral("output_path"), job->outputPath);
    out.insert(QStringLiteral("output_format"), job->outputFormat);
    if (job->backend == QLatin1String("rembg") && job->model == QLatin1String("bria-rmbg")) {
        out.insert(QStringLiteral("license_warning"), kBriaLicenseWarning);
    }
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Poll ai_matting action \"status\" with this job_id, then action \"result\". The output file appears at "
                              "output_path only on success; on success it is also imported into the bin (one undo step) unless add_to_bin was false."));
    return ToolResult::ok(out);
}

std::shared_ptr<Job> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (the job:<uuid> returned by ai_matting action \"start\")."));
        return nullptr;
    }
    auto it = jobs().find(jobId);
    if (it == jobs().end()) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No matting job \"%1\" in this session (jobs are in-memory and pruned). Start a new one with ai_matting action \"start\".")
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
    out.insert(QStringLiteral("source"), job.sourcePath);
    out.insert(QStringLiteral("output_path"), job.outputPath);
    out.insert(QStringLiteral("output_format"), job.outputFormat);
    if (!job.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.binId);
    }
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
    out.insert(QStringLiteral("has_alpha"), true);
    out.insert(QStringLiteral("frames_processed"), job.framesProcessed);
    out.insert(QStringLiteral("start_frame"), job.startFrame);
    out.insert(QStringLiteral("end_frame"), job.endFrame);
    out.insert(QStringLiteral("fps"), job.fps.json());
    if (job.width > 0 && job.height > 0) {
        out.insert(QStringLiteral("width"), job.width);
        out.insert(QStringLiteral("height"), job.height);
    }
    out.insert(QStringLiteral("alpha_threshold"), job.alphaThreshold);
    out.insert(QStringLiteral("feather_px"), job.featherPx);
    if (job.backend == QLatin1String("rembg")) {
        out.insert(QStringLiteral("edge_mode"), job.edgeMode);
        if (job.model == QLatin1String("bria-rmbg")) {
            out.insert(QStringLiteral("license_warning"), kBriaLicenseWarning);
        }
    }
    if (!job.newBinId.isEmpty()) {
        out.insert(QStringLiteral("new_bin_id"), job.newBinId);
        out.insert(QStringLiteral("undoable"), true);
    }
    if (!job.binError.isEmpty()) {
        out.insert(QStringLiteral("bin_error"), job.binError);
    }
    out.insert(QStringLiteral("note"),
               QStringLiteral("Alpha is in the file (transparent background). Place the new bin clip on a track above the background; "
                              "undo removes the bin clip but keeps the file. Frames are source frames [start_frame, end_frame)."));
    return out;
}

ToolResult aiMatting(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("backends"), backendsJson(detectBackends()));
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        out.insert(QStringLiteral("ffmpeg"), ffmpegProgram().isEmpty() ? QJsonValue() : QJsonValue(ffmpegProgram()));
        out.insert(QStringLiteral("ffprobe"), ffprobeProgram().isEmpty() ? QJsonValue() : QJsonValue(ffprobeProgram()));
        out.insert(QStringLiteral("python"), aiPython().isEmpty() ? QJsonValue() : QJsonValue(aiPython()));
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
            return codedError(QStringLiteral("matting_failed"), job->error, jobStatusJson(*job));
        }
        if (job->state == QLatin1String("cancelled")) {
            return codedError(QStringLiteral("cancelled"),
                              QStringLiteral("Job %1 was cancelled; no output file was written. Start again with ai_matting action \"start\".").arg(job->id),
                              jobStatusJson(*job));
        }
        if (job->state != QLatin1String("done")) {
            return codedError(QStringLiteral("not_ready"),
                              QStringLiteral("Job %1 is still %2. Poll ai_matting action \"status\" until state is \"done\", then call \"result\".")
                                  .arg(job->id, job->state),
                              jobStatusJson(*job));
        }
        QJsonObject out = resultJson(*job);
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_matting action '%1'. Valid actions: start, status, result, cancel, backends.").arg(action));
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject enumProp(const QStringList &values, const QString &description)
{
    QJsonObject p = prop(QStringLiteral("string"), description);
    p.insert(QStringLiteral("enum"), QJsonArray::fromStringList(values));
    return p;
}

} // namespace

void registerAiMattingTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp({QStringLiteral("start"), QStringLiteral("status"), QStringLiteral("result"),
                                QStringLiteral("cancel"), QStringLiteral("backends")},
                               QStringLiteral("start: begin async background removal of bin_id|path -> job_id. "
                                              "status/result/cancel: by job_id. backends: report detected matting backends and model licences.")));
    properties.insert(QStringLiteral("bin_id"), prop(QStringLiteral("string"), QStringLiteral("bin:<uuid> from bin_list. Mutually exclusive with path.")));
    properties.insert(QStringLiteral("path"),
                      prop(QStringLiteral("string"), QStringLiteral("Image/video file to matte (inside allowed roots). Mutually exclusive with bin_id.")));
    properties.insert(QStringLiteral("output_path"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Where the alpha result lands (inside allowed write roots; extension must match output_format). "
                                          "Omit for \"<source>-nobg.<ext>\" next to the source. The file appears only on success.")));
    properties.insert(QStringLiteral("backend"),
                      enumProp({QStringLiteral("rembg"), QStringLiteral("rvm"), QStringLiteral("modnet"), QStringLiteral("cloud")},
                               QStringLiteral("Force a backend; omit to autodetect (rembg, then rvm for video / modnet for stills). "
                                              "rvm = RobustVideoMatting (recurrent, temporally stable, people); modnet = portrait matting.")));
    properties.insert(QStringLiteral("model"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("rembg model name (default u2net; birefnet-general for quality, u2net_human_seg for people, "
                                          "bria-rmbg only explicitly -- it needs a paid BRIA licence for commercial use), or ONNX model "
                                          "file path for rvm/modnet (else MCPLIVE_RVM_ONNX / MCPLIVE_MODNET_ONNX).")));
    properties.insert(QStringLiteral("edge_mode"),
                      enumProp({QStringLiteral("none"), QStringLiteral("decontaminate"), QStringLiteral("alpha_matting"),
                                QStringLiteral("vitmatte")},
                               QStringLiteral("rembg edge refinement: decontaminate (-dc, colour halo), alpha_matting (-a, hair/fur shape, slow), "
                                              "vitmatte (-vm, neural, extra download). Default none.")));
    QJsonObject threshold = prop(QStringLiteral("number"),
                                 QStringLiteral("Alpha threshold 0..0.95: alpha at/below it becomes fully transparent, the rest is rescaled. "
                                                "Cleans faint background residue. Default 0. Needs Python Pillow+numpy."));
    threshold.insert(QStringLiteral("minimum"), 0);
    threshold.insert(QStringLiteral("maximum"), 0.95);
    properties.insert(QStringLiteral("alpha_threshold"), threshold);
    QJsonObject feather = prop(QStringLiteral("number"),
                               QStringLiteral("Feather radius in px, 0..50: Gaussian blur of the alpha edge. Default 0. Needs Python Pillow+numpy."));
    feather.insert(QStringLiteral("minimum"), 0);
    feather.insert(QStringLiteral("maximum"), 50);
    properties.insert(QStringLiteral("feather_px"), feather);
    QJsonObject startFrame = prop(QStringLiteral("integer"),
                                  QStringLiteral("First source frame to matte (inclusive, integer frames). Default 0. Video only."));
    startFrame.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("start_frame"), startFrame);
    QJsonObject endFrame = prop(QStringLiteral("integer"),
                                QStringLiteral("End source frame (exclusive, integer frames). Omit for the end of the source. "
                                               "Range cap 36000 frames. Video only."));
    endFrame.insert(QStringLiteral("minimum"), 1);
    properties.insert(QStringLiteral("end_frame"), endFrame);
    properties.insert(QStringLiteral("output_format"),
                      enumProp({QStringLiteral("auto"), QStringLiteral("png"), QStringLiteral("mov"), QStringLiteral("mkv"), QStringLiteral("webm")},
                               QStringLiteral("auto (default): png for stills, mov for video. mov = ProRes 4444 alpha (large, edit-friendly, alpha decodes everywhere); "
                                              "mkv = FFV1 lossless alpha; webm = VP9 alpha (small, but some decoders ignore VP9 alpha and show it opaque).")));
    properties.insert(QStringLiteral("keep_audio"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Carry the source audio (trimmed to the frame range) into the output video. Default true.")));
    properties.insert(QStringLiteral("add_to_bin"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Import the result into the project bin as one undo step. Default true; false only writes the file.")));
    properties.insert(QStringLiteral("overwrite"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Replace an existing explicit output_path (only once matting succeeds). Default false.")));
    properties.insert(QStringLiteral("allow_cloud"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Explicit opt-in for backend \"cloud\" (no cloud matting backend is configured; without it cloud is refused).")));
    properties.insert(QStringLiteral("dry_run"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Start only: return the plan and run nothing (succeeds even with no backend installed).")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from ai_matting start (status/result/cancel).")));

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    schema.insert(QStringLiteral("additionalProperties"), false);

    ToolDef def;
    def.name = QStringLiteral("ai_matting");
    def.title = QStringLiteral("AI background removal");
    def.description = QStringLiteral("Remove the background (alpha matting) of an image or video clip as an async job: start {bin_id|path, "
                                     "output_path?, backend?, model?, edge_mode?, alpha_threshold?, feather_px?, start_frame?, end_frame?, "
                                     "output_format?, keep_audio?, add_to_bin?} -> job_id, poll status, fetch result {output_path, new_bin_id, "
                                     "frames_processed}. Backends: rembg CLI (always explicit -m, default u2net -- rembg's bria-rmbg default is "
                                     "not commercial-use free), RobustVideoMatting ONNX (recurrent, stable video), MODNet ONNX (portraits); "
                                     "with none installed it errors honestly with install steps. Output is png (still), mov ProRes-4444-alpha (default video), mkv FFV1-alpha or webm VP9-alpha, "
                                     "imported into the bin as one undo step.");
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_matting"), args, error)) { auditLog(QStringLiteral("ai_matting"), args, false); return error; }
        ToolResult result = aiMatting(args);
        auditLog(QStringLiteral("ai_matting"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
