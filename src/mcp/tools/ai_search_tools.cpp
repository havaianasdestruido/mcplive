/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_search_tools.h"

#include "mcp/tools/ai_contract.h"

#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "kdenlivesettings.h"
#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "profiles/profilemodel.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <thread>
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

// Semantic bin search (Phase 15). Indexing samples frames with ffmpeg
// and embeds them with a local CLIP/SigLIP backend; the index is a
// JSON cache file per source, keyed by a hash that includes the
// SHA-256 of the source bytes, so a changed file never reuses stale
// embeddings. Query embeds the text with the same backend and ranks
// cached frame embeddings by cosine similarity. No backend / no
// index => declared filename fallback (never dressed up as semantic).
//
// Embedder protocol (external executable and the embedded Python
// helpers alike): the process reads JSON lines on stdin,
//   {"kind":"text","text":"..."} | {"kind":"image","path":"/abs.jpg"}
// and writes one JSON line per request on stdout,
//   {"embedding":[0.01,...]} | {"error":"..."}
// then exits 0 at EOF. It is invoked with no arguments; the model
// name travels in MCPLIVE_AI_SEARCH_MODEL. Nothing here downloads a
// model: open_clip gets a local checkpoint path, transformers gets
// local_files_only=true, an external embedder is the user's own.

constexpr int kEmbedTimeoutMs = 1800000; // per clip batch: model load + frames
constexpr int kQueryTimeoutMs = 300000;  // text embedding incl. model load
constexpr int kFfmpegTimeoutMs = 600000;
constexpr int kProbeTimeoutMs = 15000; // python module probe
constexpr int kMaxSources = 500;
constexpr int kMaxJobsKept = 32;
constexpr int kIndexVersion = 1;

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
    qint64 frames(double seconds) const { return qint64(std::llround(seconds * value())); }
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

QString envValue(const char *name)
{
    return QString::fromLocal8Bit(qgetenv(name)).trimmed();
}

// ------------------------------------------------------------- processes
// Run a process to completion feeding @p stdinData, polling so a
// cancel flag (index job) or the timeout can kill it. Safe on the
// worker thread: the QProcess is created and waited on there, no
// event loop or cross-thread signal delivery is involved.
constexpr int kMaxProcOutBytes = 64 * 1024 * 1024;
constexpr int kMaxProcErrBytes = 4 * 1024 * 1024;
struct ProcResult {
    bool started = false;
    bool cancelled = false;
    bool timedOut = false;
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
};

ProcResult runProcess(const QString &program, const QStringList &arguments, const QByteArray &stdinData, int timeoutMs,
                      const std::atomic<bool> *cancelFlag, const QProcessEnvironment &extraEnv = QProcessEnvironment())
{
    ProcResult result;
    QProcess process;
    {
        QProcessEnvironment env = scrubbedChildEnvironment();
        const QStringList keys = extraEnv.keys();
        for (const QString &key : keys) {
            env.insert(key, extraEnv.value(key));
        }
        process.setProcessEnvironment(env);
    }
    process.start(program, arguments);
    if (!process.waitForStarted(10000)) {
        result.err = process.errorString().toUtf8();
        return result;
    }
    result.started = true;
    if (!stdinData.isEmpty()) {
        process.write(stdinData);
    }
    process.closeWriteChannel();
    qint64 waited = 0;
    while (!process.waitForFinished(250)) {
        waited += 250;
        result.out += process.readAllStandardOutput();
        result.err += process.readAllStandardError();
        if (result.out.size() > 64 * 1024 * 1024 || result.err.size() > 16 * 1024 * 1024) {
            // Unbounded capture: a flooding embedder/ffmpeg must not OOM
            // the editor over a 30 min stage. Truncated output is
            // unusable anyway; fail the stage instead.
            result.err += QByteArrayLiteral("\n[mcplive] output limit exceeded; process killed");
            process.kill();
            process.waitForFinished(5000);
            break;
        }
        if (cancelFlag && cancelFlag->load()) {
            result.cancelled = true;
            process.kill();
            process.waitForFinished(5000);
            break;
        }
        if (waited >= timeoutMs) {
            result.timedOut = true;
            process.kill();
            process.waitForFinished(5000);
            break;
        }
    }
    result.out += process.readAllStandardOutput();
    result.err += process.readAllStandardError();
    result.exitCode = process.exitCode();
    if (process.exitStatus() == QProcess::CrashExit && !result.cancelled && !result.timedOut) {
        result.exitCode = -1;
    }
    return result;
}

QString tailText(const QByteArray &bytes, int maxChars = 600)
{
    QString text = QString::fromUtf8(bytes).trimmed();
    if (text.size() > maxChars) {
        text = QString(QLatin1String("...") + text.right(maxChars));
    }
    return text;
}

// ------------------------------------------------------------- backends

struct Backend {
    QString id; // env-embedder | siglip-embed | clip-embed | open-clip-embed | python-open-clip | python-siglip
    bool available = false;
    QString detail;
    QString program;     // executable to run
    QStringList arguments; // fixed arguments (python -c <script>)
    QString defaultModel;
};

// Embedded helpers: local files only, no downloads, JSON-lines protocol.
const char *kOpenClipScript = R"PY(
import sys, os, json
try:
    import torch, open_clip
    from PIL import Image
    name = os.environ.get("MCPLIVE_AI_SEARCH_MODEL") or "ViT-B-32"
    ckpt = os.environ.get("MCPLIVE_AI_SEARCH_CHECKPOINT") or ""
    model, _, preprocess = open_clip.create_model_and_transforms(name, pretrained=ckpt)
    tokenizer = open_clip.get_tokenizer(name)
    model.eval()
except Exception as e:
    for line in sys.stdin:
        if line.strip():
            print(json.dumps({"error": "open_clip load failed: %s" % e}), flush=True)
    sys.exit(0)
for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        req = json.loads(line)
        with torch.no_grad():
            if req.get("kind") == "text":
                feats = model.encode_text(tokenizer([req.get("text", "")]))
            else:
                img = preprocess(Image.open(req["path"]).convert("RGB")).unsqueeze(0)
                feats = model.encode_image(img)
            feats = feats / feats.norm(dim=-1, keepdim=True)
        print(json.dumps({"embedding": [float(x) for x in feats[0].tolist()]}), flush=True)
    except Exception as e:
        print(json.dumps({"error": str(e)}), flush=True)
)PY";

const char *kSiglipScript = R"PY(
import sys, os, json
try:
    import torch
    from PIL import Image
    from transformers import AutoModel, AutoProcessor
    path = os.environ.get("MCPLIVE_AI_SEARCH_SIGLIP_DIR") or ""
    model = AutoModel.from_pretrained(path, local_files_only=True, trust_remote_code=False)
    processor = AutoProcessor.from_pretrained(path, local_files_only=True, trust_remote_code=False)
    model.eval()
except Exception as e:
    for line in sys.stdin:
        if line.strip():
            print(json.dumps({"error": "siglip load failed: %s" % e}), flush=True)
    sys.exit(0)
for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        req = json.loads(line)
        with torch.no_grad():
            if req.get("kind") == "text":
                inputs = processor(text=[req.get("text", "")], padding="max_length", return_tensors="pt")
                feats = model.get_text_features(**inputs)
            else:
                inputs = processor(images=Image.open(req["path"]).convert("RGB"), return_tensors="pt")
                feats = model.get_image_features(**inputs)
            feats = feats / feats.norm(dim=-1, keepdim=True)
        print(json.dumps({"embedding": [float(x) for x in feats[0].tolist()]}), flush=True)
    except Exception as e:
        print(json.dumps({"error": str(e)}), flush=True)
)PY";

// True when python3 can import every module in @p modules. Bounded
// probe; import of torch can be slow, hence the generous timeout.
bool pythonHasModules(const QString &python, const QStringList &modules, QString &detail)
{
    QStringList checks;
    for (const QString &module : modules) {
        checks << QString(QLatin1String("importlib.util.find_spec('") + module + QLatin1String("') is not None"));
    }
    const QString code = QString(QLatin1String("import importlib.util,sys; sys.exit(0 if (") + checks.join(QStringLiteral(" and ")) +
                                 QLatin1String(") else 1)"));
    const ProcResult probe = runProcess(python, {QStringLiteral("-c"), code}, {}, kProbeTimeoutMs, nullptr);
    if (!probe.started) {
        detail = QStringLiteral("python3 could not start: %1").arg(tailText(probe.err, 200));
        return false;
    }
    if (probe.timedOut) {
        detail = QStringLiteral("python3 module probe timed out after %1s").arg(kProbeTimeoutMs / 1000);
        return false;
    }
    if (probe.exitCode != 0) {
        detail = QStringLiteral("python3 lacks module(s): %1 (pip install %2)").arg(modules.join(QStringLiteral(", ")), modules.join(QLatin1Char(' ')));
        return false;
    }
    return true;
}

std::vector<Backend> detectBackends()
{
    std::vector<Backend> out;
    {
        Backend b;
        b.id = QStringLiteral("env-embedder");
        b.defaultModel = QStringLiteral("default");
        const QString configured = envValue("MCPLIVE_AI_SEARCH_EMBEDDER");
        if (configured.isEmpty()) {
            b.detail = QStringLiteral("MCPLIVE_AI_SEARCH_EMBEDDER is not set (path to a local CLIP/SigLIP embedder executable speaking the JSON-lines protocol)");
        } else if (!QFileInfo(configured).isExecutable()) {
            b.detail = QStringLiteral("MCPLIVE_AI_SEARCH_EMBEDDER=%1 is not an executable file").arg(configured);
        } else {
            b.available = true;
            b.program = configured;
            b.detail = QStringLiteral("embedder executable %1").arg(configured);
        }
        out.push_back(b);
    }
    for (const QString &name : {QStringLiteral("siglip-embed"), QStringLiteral("clip-embed"), QStringLiteral("open-clip-embed")}) {
        Backend b;
        b.id = name;
        b.defaultModel = QStringLiteral("default");
        b.program = QStandardPaths::findExecutable(name);
        if (b.program.isEmpty()) {
            b.detail = QStringLiteral("%1 not found on PATH").arg(name);
        } else {
            b.available = true;
            b.detail = QStringLiteral("embedder executable %1 (JSON-lines protocol)").arg(b.program);
        }
        out.push_back(b);
    }
    const QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
    {
        Backend b;
        b.id = QStringLiteral("python-open-clip");
        b.defaultModel = QStringLiteral("ViT-B-32");
        const QString checkpoint = envValue("MCPLIVE_AI_SEARCH_CHECKPOINT");
        if (python.isEmpty()) {
            b.detail = QStringLiteral("python3 not found on PATH");
        } else if (checkpoint.isEmpty() || !QFileInfo::exists(checkpoint)) {
            b.detail = QStringLiteral("no local CLIP checkpoint: set MCPLIVE_AI_SEARCH_CHECKPOINT to a downloaded open_clip checkpoint file "
                                      "(this tool never downloads models); MCPLIVE_AI_SEARCH_MODEL names the architecture, default ViT-B-32");
        } else {
            QString probeDetail;
            if (pythonHasModules(python, {QStringLiteral("open_clip"), QStringLiteral("torch"), QStringLiteral("PIL")}, probeDetail)) {
                b.available = true;
                b.program = python;
                b.arguments = {QStringLiteral("-c"), QString::fromLatin1(kOpenClipScript)};
                b.detail = QStringLiteral("open_clip via %1, checkpoint %2").arg(python, checkpoint);
            } else {
                b.detail = probeDetail;
            }
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("python-siglip");
        const QString dir = envValue("MCPLIVE_AI_SEARCH_SIGLIP_DIR");
        b.defaultModel = dir.isEmpty() ? QStringLiteral("siglip") : QFileInfo(dir).fileName();
        if (python.isEmpty()) {
            b.detail = QStringLiteral("python3 not found on PATH");
        } else if (dir.isEmpty() || !QFileInfo(dir).isDir()) {
            b.detail = QStringLiteral("no local SigLIP model directory: set MCPLIVE_AI_SEARCH_SIGLIP_DIR to a downloaded transformers SigLIP "
                                      "directory (loaded with local_files_only; this tool never downloads models)");
        } else {
            QString probeDetail;
            if (pythonHasModules(python, {QStringLiteral("transformers"), QStringLiteral("torch"), QStringLiteral("PIL")}, probeDetail)) {
                b.available = true;
                b.program = python;
                b.arguments = {QStringLiteral("-c"), QString::fromLatin1(kSiglipScript)};
                b.detail = QStringLiteral("transformers SigLIP via %1, model dir %2").arg(python, dir);
            } else {
                b.detail = probeDetail;
            }
        }
        out.push_back(b);
    }
    return out;
}

// Pick the requested backend (or first available). On failure @p error
// is an actionable no_backend / invalid_argument result.
bool chooseBackend(const QJsonObject &args, Backend &chosen, QString &model, ToolResult &error)
{
    const QString wanted = args.value(QStringLiteral("backend")).toString().trimmed();
    const std::vector<Backend> backends = detectBackends();
    const Backend *found = nullptr;
    for (const Backend &backend : backends) {
        if (!wanted.isEmpty() && backend.id == wanted) {
            found = &backend;
            break;
        }
        if (wanted.isEmpty() && backend.available) {
            found = &backend;
            break;
        }
    }
    if (!wanted.isEmpty() && !found) {
        QStringList ids;
        for (const Backend &backend : backends) {
            ids << backend.id;
        }
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("Unknown ai_search backend '%1'. Valid backends: %2 (action \"backends\" shows what is installed).")
                               .arg(wanted, ids.join(QStringLiteral(", "))));
        return false;
    }
    if (!found || !found->available) {
        QJsonArray report;
        for (const Backend &backend : backends) {
            QJsonObject entry;
            entry.insert(QStringLiteral("id"), backend.id);
            entry.insert(QStringLiteral("backend"), backend.id);
            entry.insert(QStringLiteral("available"), backend.available);
            entry.insert(QStringLiteral("detail"), backend.detail);
            report.append(entry);
        }
        QJsonObject extra;
        extra.insert(QStringLiteral("backends"), report);
        error = codedError(QStringLiteral("no_backend"),
                           QStringLiteral("No local CLIP/SigLIP embedding backend is available, so semantic indexing cannot run. Install one: "
                                          "(1) set MCPLIVE_AI_SEARCH_EMBEDDER to a local embedder executable (JSON-lines protocol, see action \"backends\"), "
                                          "(2) pip install open_clip_torch and set MCPLIVE_AI_SEARCH_CHECKPOINT to a local checkpoint file, or "
                                          "(3) pip install transformers and set MCPLIVE_AI_SEARCH_SIGLIP_DIR to a local SigLIP model directory. "
                                          "Models are never downloaded by this tool. Query without a backend uses the declared filename fallback."),
                           extra);
        return false;
    }
    chosen = *found;
    model = args.value(QStringLiteral("model")).toString().trimmed();
    if (model.isEmpty()) {
        model = envValue("MCPLIVE_AI_SEARCH_MODEL");
    }
    if (model.isEmpty()) {
        model = chosen.defaultModel;
    }
    return true;
}

// Embed a batch of requests; returns one vector per request (empty
// vector + @p error set on failure). Embeddings are L2-normalized
// here so cosine similarity is a plain dot product downstream.
bool embedBatch(const Backend &backend, const QString &model, const QJsonArray &requests, int timeoutMs,
                const std::atomic<bool> *cancelFlag, std::vector<std::vector<double>> &embeddings, QString &error)
{
    QByteArray stdinData;
    for (const QJsonValue &request : requests) {
        stdinData += QJsonDocument(request.toObject()).toJson(QJsonDocument::Compact);
        stdinData += '\n';
    }
    QProcessEnvironment extraEnv;
    extraEnv.insert(QStringLiteral("MCPLIVE_AI_SEARCH_MODEL"), model);
    const ProcResult proc = runProcess(backend.program, backend.arguments, stdinData, timeoutMs, cancelFlag, extraEnv);
    if (proc.cancelled) {
        error = QStringLiteral("cancelled");
        return false;
    }
    if (!proc.started) {
        error = QStringLiteral("embedder %1 failed to start: %2").arg(backend.program, tailText(proc.err, 300));
        return false;
    }
    if (proc.timedOut) {
        error = QStringLiteral("embedder %1 timed out after %2s").arg(backend.id).arg(timeoutMs / 1000);
        return false;
    }
    const QList<QByteArray> lines = proc.out.split('\n');
    embeddings.clear();
    for (const QByteArray &line : lines) {
        if (line.trimmed().isEmpty()) {
            continue;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        if (!doc.isObject()) {
            continue; // tolerate stray log lines on stdout
        }
        const QJsonObject obj = doc.object();
        if (obj.contains(QStringLiteral("error"))) {
            error = QStringLiteral("embedder %1 error: %2").arg(backend.id, obj.value(QStringLiteral("error")).toString());
            return false;
        }
        if (!obj.contains(QStringLiteral("embedding"))) {
            continue;
        }
        std::vector<double> vector;
        const QJsonArray values = obj.value(QStringLiteral("embedding")).toArray();
        vector.reserve(size_t(values.size()));
        double norm = 0.0;
        for (const QJsonValue &value : values) {
            const double component = value.toDouble();
            vector.push_back(component);
            norm += component * component;
        }
        if (vector.empty() || norm <= 0.0) {
            error = QStringLiteral("embedder %1 returned an empty/zero embedding").arg(backend.id);
            return false;
        }
        norm = std::sqrt(norm);
        for (double &component : vector) {
            component /= norm;
        }
        embeddings.push_back(vector);
    }
    if (int(embeddings.size()) != requests.size()) {
        error = QStringLiteral("embedder %1 returned %2 embeddings for %3 requests (exit %4). Log: %5")
                    .arg(backend.id)
                    .arg(qint64(embeddings.size()))
                    .arg(qint64(requests.size()))
                    .arg(proc.exitCode)
                    .arg(tailText(proc.err));
        return false;
    }
    return true;
}

// ------------------------------------------------------------- sources

struct Source {
    QString path;
    QString binId; // "bin:<uuid>" or empty for plain paths
    QString name;
    QString tags;
    qint64 durationFrames = 0; // at project fps, 0 when unknown
};

bool isImagePath(const QString &path)
{
    static const QStringList extensions = {QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"), QStringLiteral("webp"),
                                           QStringLiteral("bmp"), QStringLiteral("tif"),  QStringLiteral("tiff")};
    return extensions.contains(QFileInfo(path).suffix().toLower());
}

// Resolve the clip scope: explicit bin_ids and/or paths, else every
// bin clip with an existing source file. @p skipped collects
// {bin_id|path, reason} for default-scope clips that cannot index.
bool resolveSources(const QJsonObject &args, bool requireScope, std::vector<Source> &sources, QJsonArray &skipped, ToolResult &error)
{
    const QJsonArray binIds = args.value(QStringLiteral("bin_ids")).toArray();
    const QJsonArray paths = args.value(QStringLiteral("paths")).toArray();
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    auto addClip = [&](const std::shared_ptr<ProjectClip> &clip, const QString &requestedId) -> bool {
        Source source;
        source.path = clip->url();
        const QString controlUuid = normalizeUuidString(clip->getControlUuid());
        source.binId = QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? requestedId : controlUuid));
        source.name = clip->clipName();
        source.tags = clip->tags();
        source.durationFrames = qint64(clip->frameDuration());
        if (source.path.isEmpty() || !QFileInfo::exists(source.path)) {
            if (requireScope) {
                error = codedError(QStringLiteral("missing_media"),
                                   QStringLiteral("Bin clip %1 source file is missing on disk (%2). Relink it first (media_relink), then index.")
                                       .arg(source.binId, source.path));
                return false;
            }
            QJsonObject entry;
            entry.insert(QStringLiteral("bin_id"), source.binId);
            entry.insert(QStringLiteral("reason"), QStringLiteral("source file missing on disk"));
            skipped.append(entry);
            return true;
        }
        sources.push_back(source);
        return true;
    };
    if (!binIds.isEmpty() || !paths.isEmpty()) {
        for (const QJsonValue &value : binIds) {
            const QString binId = value.toString().trimmed();
            if (!model) {
                error = codedError(QStringLiteral("no_project"),
                                   QStringLiteral("No project is open, so bin_ids cannot resolve. Open a project first, or pass \"paths\" instead."));
                return false;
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
                error = codedError(QStringLiteral("stale_id"),
                                   QStringLiteral("No bin clip with id '%1' exists in the open project. Call bin_list for current bin:<uuid> ids.")
                                       .arg(binId));
                return false;
            }
            if (!addClip(clip, bare)) {
                return false;
            }
        }
        for (const QJsonValue &value : paths) {
            const QString path = value.toString().trimmed();
            if (!pathAllowed(path, false)) {
                QJsonObject extra;
                extra.insert(QStringLiteral("path"), path);
                error = codedError(QStringLiteral("path_not_allowed"),
                                   QStringLiteral("Path '%1' (argument \"paths\") is outside the allowed roots for reading. Use a path under an allowed "
                                                  "root (MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.")
                                       .arg(path),
                                   extra);
                return false;
            }
            if (!QFileInfo::exists(path)) {
                error = codedError(QStringLiteral("not_found"), QStringLiteral("Media file not found: %1.").arg(path));
                return false;
            }
            Source source;
            source.path = QFileInfo(path).absoluteFilePath();
            source.name = QFileInfo(path).fileName();
            sources.push_back(source);
        }
    } else if (model) {
        for (const QString &id : model->getAllClipIds()) {
            auto clip = model->getClipByBinID(id);
            if (clip && !addClip(clip, id)) {
                return false;
            }
        }
    }
    // De-duplicate by canonical path (same file via bin + path).
    std::vector<Source> unique;
    QSet<QString> seen;
    for (const Source &source : sources) {
        const QString key = QFileInfo(source.path).canonicalFilePath();
        const QString dedupeKey = key.isEmpty() ? source.path : key;
        if (!seen.contains(dedupeKey)) {
            seen.insert(dedupeKey);
            unique.push_back(source);
        }
    }
    sources = unique;
    if (int(sources.size()) > kMaxSources) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("Scope has %1 clips; ai_search indexes at most %2 per job. Pass explicit bin_ids/paths in batches.")
                               .arg(qint64(sources.size()))
                               .arg(kMaxSources));
        return false;
    }
    return true;
}

// ------------------------------------------------------------- index cache

QDir indexDir()
{
    QString base = envValue("MCPLIVE_AI_SEARCH_CACHE_DIR");
    if (base.isEmpty()) {
        base = QString(QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + QLatin1String("/mcplive/ai-search-index"));
    }
    return QDir(base);
}

// Cache identity: content hash + backend + model + sampling, so any
// change in file bytes or embedding space misses the cache.
QString cacheKey(const QString &contentSha256, const QString &backendId, const QString &model, double intervalSeconds, int maxFramesPerClip)
{
    const QString material = QString(contentSha256 + QLatin1Char('|') + backendId + QLatin1Char('|') + model + QLatin1Char('|') +
                                     QString::number(intervalSeconds, 'f', 3) + QLatin1Char('|') + QString::number(maxFramesPerClip));
    return QString::fromLatin1(QCryptographicHash::hash(material.toUtf8(), QCryptographicHash::Sha256).toHex());
}

QString sha256File(const QString &path, const std::atomic<bool> *cancelFlag, QString &error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        error = QStringLiteral("cannot read %1: %2").arg(path, file.errorString());
        return {};
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!file.atEnd()) {
        if (cancelFlag && cancelFlag->load()) {
            error = QStringLiteral("cancelled");
            return {};
        }
        const QByteArray chunk = file.read(1024 * 1024);
        if (chunk.isEmpty() && file.error() != QFile::NoError) {
            error = QStringLiteral("cannot read %1: %2").arg(path, file.errorString());
            return {};
        }
        hash.addData(chunk);
    }
    return QString::fromLatin1(hash.result().toHex());
}

struct IndexEntry {
    QString cacheFile;
    QString backend;
    QString model;
    double intervalSeconds = 0;
    Source source;
    qint64 sizeBytes = 0;
    qint64 mtimeMs = 0;
    QString contentSha256;
    Fps fps;
    struct Frame {
        qint64 frame = 0;
        double seconds = 0;
        std::vector<double> embedding;
    };
    std::vector<Frame> frames;
};

bool loadIndexEntry(const QString &cacheFile, IndexEntry &entry)
{
    QFile file(cacheFile);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) {
        return false;
    }
    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("version")).toInt() != kIndexVersion) {
        return false;
    }
    entry.cacheFile = cacheFile;
    entry.backend = root.value(QStringLiteral("backend")).toString();
    entry.model = root.value(QStringLiteral("model")).toString();
    entry.intervalSeconds = root.value(QStringLiteral("interval_seconds")).toDouble();
    const QJsonObject source = root.value(QStringLiteral("source")).toObject();
    entry.source.path = source.value(QStringLiteral("path")).toString();
    entry.source.binId = source.value(QStringLiteral("bin_id")).toString();
    entry.source.name = source.value(QStringLiteral("name")).toString();
    entry.source.tags = source.value(QStringLiteral("tags")).toString();
    entry.source.durationFrames = qint64(source.value(QStringLiteral("duration_frames")).toDouble());
    entry.sizeBytes = qint64(source.value(QStringLiteral("size_bytes")).toDouble());
    entry.mtimeMs = qint64(source.value(QStringLiteral("mtime_ms")).toDouble());
    entry.contentSha256 = source.value(QStringLiteral("content_sha256")).toString();
    const QJsonObject fps = root.value(QStringLiteral("fps")).toObject();
    entry.fps.num = fps.value(QStringLiteral("num")).toInt(25);
    entry.fps.den = fps.value(QStringLiteral("den")).toInt(1);
    entry.frames.clear();
    for (const QJsonValue &value : root.value(QStringLiteral("frames")).toArray()) {
        const QJsonObject frameObj = value.toObject();
        IndexEntry::Frame frame;
        frame.frame = qint64(frameObj.value(QStringLiteral("frame")).toDouble());
        frame.seconds = frameObj.value(QStringLiteral("seconds")).toDouble();
        for (const QJsonValue &component : frameObj.value(QStringLiteral("embedding")).toArray()) {
            frame.embedding.push_back(component.toDouble());
        }
        if (!frame.embedding.empty()) {
            entry.frames.push_back(frame);
        }
    }
    return !entry.frames.empty() && !entry.source.path.isEmpty();
}

std::vector<IndexEntry> loadAllIndexEntries()
{
    std::vector<IndexEntry> entries;
    const QDir dir = indexDir();
    const QStringList files = dir.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Time);
    for (const QString &file : files) {
        IndexEntry entry;
        if (loadIndexEntry(dir.absoluteFilePath(file), entry)) {
            entries.push_back(entry);
        }
        if (int(entries.size()) >= 1000) {
            break;
        }
    }
    return entries;
}

// ------------------------------------------------------------- index job

struct IndexJob {
    QString id;
    Backend backend;
    QString model;
    double intervalSeconds = 2.0;
    int maxFramesPerClip = 60;
    bool forceReindex = false;
    Fps fps;
    std::vector<Source> sources;
    std::atomic<bool> cancelRequested{false};
    std::mutex mutex;
    QString state = QStringLiteral("queued"); // queued|running|done|failed|cancelled
    double progress = 0.0;
    QString message;
    QString error;
    QJsonObject result;
    qint64 startedMs = 0;
    qint64 finishedMs = 0;
};

QMap<QString, std::shared_ptr<IndexJob>> &indexJobs()
{
    static QMap<QString, std::shared_ptr<IndexJob>> jobs;
    return jobs;
}

void pruneIndexJobs()
{
    auto &jobs = indexJobs();
    while (jobs.size() > kMaxJobsKept) {
        bool removed = false;
        for (auto it = jobs.begin(); it != jobs.end(); ++it) {
            std::lock_guard<std::mutex> lock(it.value()->mutex);
            const QString state = it.value()->state;
            if (state == QLatin1String("done") || state == QLatin1String("failed") || state == QLatin1String("cancelled")) {
                jobs.erase(it);
                removed = true;
                break;
            }
        }
        if (!removed) {
            break;
        }
    }
}

void setJobState(const std::shared_ptr<IndexJob> &job, const QString &state, double progress, const QString &message)
{
    {
        std::lock_guard<std::mutex> lock(job->mutex);
        job->state = state;
        job->progress = progress;
        job->message = message;
    }
    if (state == QLatin1String("running")) {
        JobRegistry::instance().updateProgress(job->id, progress, message);
    }
}

// Sample frames of one source into @p tmpDir; returns (seconds, jpg)
// pairs in time order. Images embed directly as a single frame 0.
bool sampleFrames(const std::shared_ptr<IndexJob> &job, const Source &source, const QString &ffmpeg, const QDir &tmpDir,
                  std::vector<std::pair<double, QString>> &samples, QString &error)
{
    if (isImagePath(source.path)) {
        samples.push_back({0.0, source.path});
        return true;
    }
    if (ffmpeg.isEmpty()) {
        error = QStringLiteral("ffmpeg was not found (Kdenlive ffmpegpath setting / PATH); indexing video frames needs it. Install ffmpeg or fix the setting.");
        return false;
    }
    const QString pattern = tmpDir.absoluteFilePath(QStringLiteral("frame_%05d.jpg"));
    const QString filter = QString(QLatin1String("fps=1/") + QString::number(job->intervalSeconds, 'f', 3) + QLatin1String(",scale=224:-2"));
    const QStringList arguments = {QStringLiteral("-nostdin"), QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-i"), source.path,
                                   QStringLiteral("-vf"), filter, QStringLiteral("-frames:v"), QString::number(job->maxFramesPerClip),
                                   QStringLiteral("-q:v"), QStringLiteral("4"), pattern};
    const ProcResult proc = runProcess(ffmpeg, arguments, {}, kFfmpegTimeoutMs, &job->cancelRequested);
    if (proc.cancelled) {
        error = QStringLiteral("cancelled");
        return false;
    }
    if (!proc.started || proc.timedOut || proc.exitCode != 0) {
        error = QStringLiteral("ffmpeg frame sampling failed for %1 (exit %2): %3").arg(source.path).arg(proc.exitCode).arg(tailText(proc.err, 300));
        return false;
    }
    const QStringList frames = tmpDir.entryList({QStringLiteral("frame_*.jpg")}, QDir::Files, QDir::Name);
    for (int i = 0; i < frames.size(); ++i) {
        // fps filter emits the first frame at t=0, then one per interval.
        samples.push_back({i * job->intervalSeconds, tmpDir.absoluteFilePath(frames.at(i))});
    }
    if (samples.empty()) {
        error = QStringLiteral("ffmpeg sampled no frames from %1 (audio-only or unreadable video?).").arg(source.path);
        return false;
    }
    return true;
}

// Index one source; @p outcome is "indexed" or "reused".
bool indexSource(const std::shared_ptr<IndexJob> &job, const Source &source, const QString &ffmpeg, QString &outcome, qint64 &frameCount,
                 QString &error)
{
    QString hashError;
    const QString contentSha = sha256File(source.path, &job->cancelRequested, hashError);
    if (contentSha.isEmpty()) {
        error = hashError;
        return false;
    }
    const QDir dir = indexDir();
    if (!QDir().mkpath(dir.absolutePath())) {
        error = QStringLiteral("cannot create index cache directory %1").arg(dir.absolutePath());
        return false;
    }
    const QString cacheFile = dir.absoluteFilePath(
        QString(cacheKey(contentSha, job->backend.id, job->model, job->intervalSeconds, job->maxFramesPerClip) + QLatin1String(".json")));
    if (!job->forceReindex && QFileInfo::exists(cacheFile)) {
        IndexEntry existing;
        if (loadIndexEntry(cacheFile, existing) && existing.contentSha256 == contentSha) {
            outcome = QStringLiteral("reused");
            frameCount = qint64(existing.frames.size());
            return true;
        }
    }
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        error = QStringLiteral("could not create a temporary directory for frame sampling");
        return false;
    }
    std::vector<std::pair<double, QString>> samples;
    if (!sampleFrames(job, source, ffmpeg, QDir(tmp.path()), samples, error)) {
        return false;
    }
    QJsonArray requests;
    for (const auto &sample : samples) {
        QJsonObject request;
        request.insert(QStringLiteral("kind"), QStringLiteral("image"));
        request.insert(QStringLiteral("path"), sample.second);
        requests.append(request);
    }
    std::vector<std::vector<double>> embeddings;
    if (!embedBatch(job->backend, job->model, requests, kEmbedTimeoutMs, &job->cancelRequested, embeddings, error)) {
        return false;
    }
    const QFileInfo info(source.path);
    QJsonObject root;
    root.insert(QStringLiteral("version"), kIndexVersion);
    root.insert(QStringLiteral("backend"), job->backend.id);
    root.insert(QStringLiteral("model"), job->model);
    root.insert(QStringLiteral("interval_seconds"), job->intervalSeconds);
    root.insert(QStringLiteral("fps"), job->fps.json());
    root.insert(QStringLiteral("indexed_ms"), QDateTime::currentMSecsSinceEpoch());
    QJsonObject sourceObj;
    sourceObj.insert(QStringLiteral("path"), info.absoluteFilePath());
    sourceObj.insert(QStringLiteral("bin_id"), source.binId);
    sourceObj.insert(QStringLiteral("name"), source.name);
    sourceObj.insert(QStringLiteral("tags"), source.tags);
    sourceObj.insert(QStringLiteral("duration_frames"), source.durationFrames);
    sourceObj.insert(QStringLiteral("size_bytes"), info.size());
    sourceObj.insert(QStringLiteral("mtime_ms"), info.lastModified().toMSecsSinceEpoch());
    sourceObj.insert(QStringLiteral("content_sha256"), contentSha);
    root.insert(QStringLiteral("source"), sourceObj);
    QJsonArray frames;
    for (size_t i = 0; i < samples.size(); ++i) {
        QJsonObject frameObj;
        frameObj.insert(QStringLiteral("frame"), job->fps.frames(samples.at(i).first));
        frameObj.insert(QStringLiteral("seconds"), samples.at(i).first);
        QJsonArray embedding;
        for (const double component : embeddings.at(i)) {
            embedding.append(component);
        }
        frameObj.insert(QStringLiteral("embedding"), embedding);
        frames.append(frameObj);
    }
    root.insert(QStringLiteral("frames"), frames);
    QSaveFile out(cacheFile);
    if (!out.open(QIODevice::WriteOnly) || out.write(QJsonDocument(root).toJson(QJsonDocument::Compact)) < 0 || !out.commit()) {
        error = QStringLiteral("cannot write index cache file %1: %2").arg(cacheFile, out.errorString());
        return false;
    }
    outcome = QStringLiteral("indexed");
    frameCount = qint64(samples.size());
    return true;
}

void runIndexJob(std::shared_ptr<IndexJob> job)
{
    const QString ffmpeg = ffmpegProgram();
    JobRegistry::instance().markRunning(job->id, QStringLiteral("indexing %1 clip(s) with %2").arg(qint64(job->sources.size())).arg(job->backend.id));
    setJobState(job, QStringLiteral("running"), 0.0, QStringLiteral("indexing"));
    QJsonArray clips;
    qint64 indexed = 0;
    qint64 reused = 0;
    qint64 failed = 0;
    qint64 totalFrames = 0;
    for (size_t i = 0; i < job->sources.size(); ++i) {
        if (job->cancelRequested.load()) {
            break;
        }
        const Source &source = job->sources.at(i);
        setJobState(job, QStringLiteral("running"), double(i) / double(job->sources.size()),
                    QStringLiteral("indexing %1 (%2/%3)").arg(source.name).arg(qint64(i + 1)).arg(qint64(job->sources.size())));
        QString outcome;
        QString error;
        qint64 frameCount = 0;
        QJsonObject clip;
        clip.insert(QStringLiteral("bin_id"), source.binId.isEmpty() ? QJsonValue::Null : QJsonValue(source.binId));
        clip.insert(QStringLiteral("path"), source.path);
        clip.insert(QStringLiteral("name"), source.name);
        if (indexSource(job, source, ffmpeg, outcome, frameCount, error)) {
            clip.insert(QStringLiteral("outcome"), outcome);
            clip.insert(QStringLiteral("frames"), qint64(frameCount));
            totalFrames += frameCount;
            if (outcome == QLatin1String("reused")) {
                ++reused;
            } else {
                ++indexed;
            }
        } else if (error == QLatin1String("cancelled")) {
            break;
        } else {
            clip.insert(QStringLiteral("outcome"), QStringLiteral("failed"));
            clip.insert(QStringLiteral("error"), error);
            ++failed;
        }
        clips.append(clip);
    }
    QJsonObject result;
    result.insert(QStringLiteral("backend"), job->backend.id);
    result.insert(QStringLiteral("model"), job->model);
    result.insert(QStringLiteral("interval_seconds"), job->intervalSeconds);
    result.insert(QStringLiteral("index_dir"), indexDir().absolutePath());
    result.insert(QStringLiteral("clips_indexed"), qint64(indexed));
    result.insert(QStringLiteral("clips_reused_from_cache"), qint64(reused));
    result.insert(QStringLiteral("clips_failed"), qint64(failed));
    result.insert(QStringLiteral("frames_total"), qint64(totalFrames));
    result.insert(QStringLiteral("clips"), clips);
    result.insert(QStringLiteral("next"), QStringLiteral("Query with ai_search action \"query\" and \"text\"."));
    const bool cancelled = job->cancelRequested.load();
    {
        std::lock_guard<std::mutex> lock(job->mutex);
        job->result = result;
        job->finishedMs = QDateTime::currentMSecsSinceEpoch();
        job->progress = cancelled ? job->progress : 1.0;
        job->state = cancelled ? QStringLiteral("cancelled") : (failed > 0 && indexed + reused == 0 ? QStringLiteral("failed") : QStringLiteral("done"));
        job->message = cancelled ? QStringLiteral("cancelled")
                                 : QStringLiteral("indexed %1, reused %2, failed %3").arg(indexed).arg(reused).arg(failed);
        if (job->state == QLatin1String("failed")) {
            job->error = QStringLiteral("every clip failed to index; see result.clips[].error");
        }
    }
    if (cancelled) {
        QString registryError;
        JobRegistry::instance().cancel(job->id, registryError); // no-op if already cancelled via jobs tool
    } else if (failed > 0 && indexed + reused == 0) {
        JobRegistry::instance().fail(job->id, QStringLiteral("every clip failed to index; see result.clips[].error"), result);
    } else {
        JobRegistry::instance().complete(job->id, result,
                                         QStringLiteral("indexed %1, reused %2, failed %3").arg(indexed).arg(reused).arg(failed));
    }
}

QJsonObject jobSnapshot(const std::shared_ptr<IndexJob> &job)
{
    std::lock_guard<std::mutex> lock(job->mutex);
    QJsonObject out;
    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("state"), job->state);
    out.insert(QStringLiteral("progress"), job->progress);
    out.insert(QStringLiteral("message"), job->message);
    out.insert(QStringLiteral("backend"), job->backend.id);
    out.insert(QStringLiteral("model"), job->model);
    out.insert(QStringLiteral("clips_total"), double(job->sources.size()));
    if (!job->error.isEmpty()) {
        out.insert(QStringLiteral("error"), job->error);
    }
    if (!job->result.isEmpty()) {
        out.insert(QStringLiteral("result"), job->result);
    }
    return out;
}

// ------------------------------------------------------------- query

QStringList tokenize(const QString &text)
{
    static const QRegularExpression separators(QStringLiteral("[^\\p{L}\\p{N}]+"));
    QStringList tokens;
    for (const QString &token : text.toLower().split(separators, Qt::SkipEmptyParts)) {
        if (token.size() >= 2 && !tokens.contains(token)) {
            tokens << token;
        }
    }
    return tokens;
}

// Declared non-semantic fallback: query-token overlap against clip
// name + tags + file name. Scores are token ratios, NOT embeddings.
ToolResult filenameFallback(const QString &text, const std::vector<Source> &scope, int topK, const QString &reason)
{
    const QStringList queryTokens = tokenize(text);
    struct Hit {
        Source source;
        double score = 0;
        QStringList matched;
    };
    std::vector<Hit> hits;
    for (const Source &source : scope) {
        const QString haystack = QString(source.name + QLatin1Char(' ') + source.tags + QLatin1Char(' ') + QFileInfo(source.path).fileName());
        const QStringList hayTokens = tokenize(haystack);
        Hit hit;
        hit.source = source;
        for (const QString &token : queryTokens) {
            bool matched = hayTokens.contains(token);
            if (!matched) {
                for (const QString &hayToken : hayTokens) {
                    if (hayToken.contains(token) || token.contains(hayToken)) {
                        matched = true;
                        break;
                    }
                }
            }
            if (matched) {
                hit.matched << token;
            }
        }
        if (!queryTokens.isEmpty() && !hit.matched.isEmpty()) {
            hit.score = double(hit.matched.size()) / double(queryTokens.size());
            hits.push_back(hit);
        }
    }
    std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) { return a.score > b.score; });
    if (int(hits.size()) > topK) {
        hits.resize(size_t(topK));
    }
    QJsonArray clips;
    for (const Hit &hit : hits) {
        QJsonObject clip;
        clip.insert(QStringLiteral("bin_id"), hit.source.binId.isEmpty() ? QJsonValue::Null : QJsonValue(hit.source.binId));
        clip.insert(QStringLiteral("path"), hit.source.path);
        clip.insert(QStringLiteral("name"), hit.source.name);
        clip.insert(QStringLiteral("score"), hit.score);
        clip.insert(QStringLiteral("best_frame"), qint64(0));
        clip.insert(QStringLiteral("matched_tokens"), QJsonArray::fromStringList(hit.matched));
        clips.append(clip);
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("query"));
    out.insert(QStringLiteral("mode"), QStringLiteral("filename_fallback"));
    out.insert(QStringLiteral("semantic"), false);
    out.insert(QStringLiteral("fallback_reason"), reason);
    out.insert(QStringLiteral("warning"),
               QStringLiteral("These are filename/tag token matches, not semantic CLIP/SigLIP results. %1").arg(reason));
    out.insert(QStringLiteral("query"), text);
    out.insert(QStringLiteral("clips"), clips);
    out.insert(QStringLiteral("frames"), QJsonArray());
    out.insert(QStringLiteral("next"),
               QStringLiteral("For semantic search, install a local backend (action \"backends\"), run action \"index\", then query again."));
    return ToolResult::ok(out);
}

bool intArg(const QJsonObject &args, const QString &name, int fallback, int minValue, int maxValue, int &value, ToolResult &error)
{
    value = fallback;
    if (!args.contains(name)) {
        return true;
    }
    if (!args.value(name).isDouble()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be an integer between %2 and %3.").arg(name).arg(minValue).arg(maxValue));
        return false;
    }
    const double raw = args.value(name).toDouble(double(fallback));
    if (!std::isfinite(raw) || raw < minValue || raw > maxValue || std::floor(raw) != raw) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be an integer between %2 and %3 (got %4).").arg(name).arg(minValue).arg(maxValue).arg(raw));
        return false;
    }
    value = int(raw);
    return true;
}

bool doubleArg(const QJsonObject &args, const QString &name, double fallback, double minValue, double maxValue, double &value, ToolResult &error)
{
    value = fallback;
    if (!args.contains(name)) {
        return true;
    }
    if (!args.value(name).isDouble()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be a number between %2 and %3.").arg(name).arg(minValue).arg(maxValue));
        return false;
    }
    value = args.value(name).toDouble(fallback);
    if (!std::isfinite(value) || value < minValue || value > maxValue) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be between %2 and %3 (got %4).").arg(name).arg(minValue).arg(maxValue).arg(value));
        return false;
    }
    return true;
}

ToolResult actionBackends()
{
    QJsonArray report;
    QString firstAvailable;
    for (const Backend &backend : detectBackends()) {
        QJsonObject entry;
        entry.insert(QStringLiteral("id"), backend.id);
        entry.insert(QStringLiteral("backend"), backend.id);
        entry.insert(QStringLiteral("available"), backend.available);
        entry.insert(QStringLiteral("detail"), backend.detail);
        entry.insert(QStringLiteral("default_model"), backend.defaultModel);
        report.append(entry);
        if (backend.available && firstAvailable.isEmpty()) {
            firstAvailable = backend.id;
        }
    }
    QJsonObject fallback;
    fallback.insert(QStringLiteral("id"), QStringLiteral("filename"));
    fallback.insert(QStringLiteral("backend"), QStringLiteral("filename"));
    fallback.insert(QStringLiteral("available"), true);
    fallback.insert(QStringLiteral("semantic"), false);
    fallback.insert(QStringLiteral("detail"),
                    QStringLiteral("declared fallback: query-token match over clip name/tags/file name when no backend or no index; "
                                   "results carry mode \"filename_fallback\" and are never presented as semantic scores"));
    report.append(fallback);
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("backends"));
    out.insert(QStringLiteral("backends"), report);
    out.insert(QStringLiteral("cloud_requires_opt_in"), true);
    out.insert(QStringLiteral("selected"), firstAvailable.isEmpty() ? QJsonValue::Null : QJsonValue(firstAvailable));
    out.insert(QStringLiteral("ffmpeg"), ffmpegProgram());
    out.insert(QStringLiteral("index_dir"), indexDir().absolutePath());
    out.insert(QStringLiteral("embedder_protocol"),
               QStringLiteral("External embedders read JSON lines on stdin ({\"kind\":\"text\",\"text\":...} / {\"kind\":\"image\",\"path\":...}) "
                              "and write one {\"embedding\":[...]} JSON line per request on stdout; invoked with no arguments, model name in "
                              "MCPLIVE_AI_SEARCH_MODEL. Models are local only and never downloaded by this tool."));
    return ToolResult::ok(out);
}

ToolResult actionIndex(const QJsonObject &args)
{
    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_search"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_search"));
    }
    if (AiContract::dryRun(args)) {
        const QString wanted = args.value(QStringLiteral("backend")).toString().trimmed();
        bool available = false;
        QJsonArray report;
        for (const Backend &backend : detectBackends()) {
            QJsonObject entry;
            entry.insert(QStringLiteral("id"), backend.id);
            entry.insert(QStringLiteral("backend"), backend.id);
            entry.insert(QStringLiteral("available"), backend.available);
            entry.insert(QStringLiteral("detail"), backend.detail);
            report.append(entry);
            available = available || (backend.available && (wanted.isEmpty() || backend.id == wanted));
        }
        return AiContract::dryPlan(QStringLiteral("ai_search"), wanted, available, report, {}, QStringLiteral("index"));
    }
    Backend backend;
    QString model;
    ToolResult error;
    if (!chooseBackend(args, backend, model, error)) {
        return error;
    }
    double interval = 2.0;
    int maxFrames = 60;
    if (!doubleArg(args, QStringLiteral("interval_seconds"), 2.0, 0.25, 60.0, interval, error) ||
        !intArg(args, QStringLiteral("max_frames_per_clip"), 60, 1, 500, maxFrames, error)) {
        return error;
    }
    std::vector<Source> sources;
    QJsonArray skipped;
    if (!resolveSources(args, true, sources, skipped, error)) {
        return error;
    }
    if (sources.empty()) {
        return codedError(QStringLiteral("no_sources"),
                          QStringLiteral("Nothing to index: the bin has no clips with existing source files. Add media to the bin or pass \"paths\"."));
    }
    auto job = std::make_shared<IndexJob>();
    job->backend = backend;
    job->model = model;
    job->intervalSeconds = interval;
    job->maxFramesPerClip = maxFrames;
    job->forceReindex = args.value(QStringLiteral("force_reindex")).toBool(false);
    job->fps = projectFps();
    job->sources = sources;
    job->startedMs = QDateTime::currentMSecsSinceEpoch();
    QJsonObject detail;
    detail.insert(QStringLiteral("backend"), backend.id);
    detail.insert(QStringLiteral("model"), model);
    detail.insert(QStringLiteral("clips"), qint64(sources.size()));
    std::weak_ptr<IndexJob> weak = job;
    job->id = JobRegistry::instance().create(QStringLiteral("ai_search_index"), detail, [weak]() {
        if (auto locked = weak.lock()) {
            locked->cancelRequested.store(true);
        }
    });
    indexJobs().insert(job->id, job);
    pruneIndexJobs();
    std::thread([job]() { runIndexJob(job); }).detach();
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("index"));
    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("backend"), backend.id);
    out.insert(QStringLiteral("model"), model);
    out.insert(QStringLiteral("clips_total"), qint64(sources.size()));
    out.insert(QStringLiteral("skipped"), skipped);
    out.insert(QStringLiteral("index_dir"), indexDir().absolutePath());
    out.insert(QStringLiteral("next"),
               QStringLiteral("Poll ai_search action \"status\" with this job_id (or the jobs tool), then action \"query\" with \"text\"."));
    return ToolResult::ok(out);
}

ToolResult actionStatus(const QJsonObject &args)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (!jobId.isEmpty()) {
        auto it = indexJobs().find(jobId);
        if (it == indexJobs().end()) {
            return codedError(QStringLiteral("not_found"),
                              QStringLiteral("No ai_search index job \"%1\" in this session (jobs are in-memory). Start one with action \"index\"; "
                                             "the on-disk index cache survives restarts, see action \"status\" without job_id.")
                                  .arg(jobId));
        }
        QJsonObject out = jobSnapshot(it.value());
        out.insert(QStringLiteral("action"), QStringLiteral("status"));
        return ToolResult::ok(out);
    }
    const std::vector<IndexEntry> entries = loadAllIndexEntries();
    qint64 totalFrames = 0;
    QJsonArray clips;
    for (const IndexEntry &entry : entries) {
        totalFrames += qint64(entry.frames.size());
        QJsonObject clip;
        clip.insert(QStringLiteral("bin_id"), entry.source.binId.isEmpty() ? QJsonValue::Null : QJsonValue(entry.source.binId));
        clip.insert(QStringLiteral("path"), entry.source.path);
        clip.insert(QStringLiteral("name"), entry.source.name);
        clip.insert(QStringLiteral("backend"), entry.backend);
        clip.insert(QStringLiteral("model"), entry.model);
        clip.insert(QStringLiteral("frames"), qint64(entry.frames.size()));
        const QFileInfo info(entry.source.path);
        clip.insert(QStringLiteral("stale"), !info.exists() || info.size() != entry.sizeBytes ||
                                                 info.lastModified().toMSecsSinceEpoch() != entry.mtimeMs);
        clips.append(clip);
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("status"));
    out.insert(QStringLiteral("index_dir"), indexDir().absolutePath());
    out.insert(QStringLiteral("indexed_clips"), qint64(entries.size()));
    out.insert(QStringLiteral("indexed_frames"), totalFrames);
    out.insert(QStringLiteral("clips"), clips);
    out.insert(QStringLiteral("active_jobs"), qint64(JobRegistry::instance().activeCount()));
    return ToolResult::ok(out);
}

ToolResult actionCancel(const QJsonObject &args)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("ai_search cancel needs \"job_id\" (the job:<uuid> returned by action \"index\")."));
    }
    auto it = indexJobs().find(jobId);
    if (it == indexJobs().end()) {
        return codedError(QStringLiteral("not_found"), QStringLiteral("No ai_search index job \"%1\" in this session.").arg(jobId));
    }
    QString registryError;
    const bool cancelled = JobRegistry::instance().cancel(jobId, registryError);
    if (!cancelled) {
        // Already terminal in the registry: report the local snapshot
        // instead of pretending a cancel happened.
        QJsonObject out = jobSnapshot(it.value());
        out.insert(QStringLiteral("action"), QStringLiteral("cancel"));
        out.insert(QStringLiteral("cancelled"), false);
        out.insert(QStringLiteral("note"), registryError);
        return ToolResult::ok(out);
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("cancel"));
    out.insert(QStringLiteral("job_id"), jobId);
    out.insert(QStringLiteral("cancelled"), true);
    out.insert(QStringLiteral("note"),
               QStringLiteral("Cancellation requested; clips already written to the index cache stay valid and will be reused."));
    return ToolResult::ok(out);
}

ToolResult actionQuery(const QJsonObject &args)
{
    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_search"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_search"));
    }
    const QString text = args.value(QStringLiteral("text")).toString().trimmed();
    if (text.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("ai_search query needs \"text\" (what to look for, e.g. \"dog running on a beach\")."));
    }
    ToolResult error;
    int topK = 20;
    double minScore = 0.0;
    if (!intArg(args, QStringLiteral("top_k"), 20, 1, 200, topK, error) ||
        !doubleArg(args, QStringLiteral("min_score"), 0.0, -1.0, 1.0, minScore, error)) {
        return error;
    }
    const bool allowFallback = args.value(QStringLiteral("allow_fallback")).toBool(true);
    std::vector<Source> scope;
    QJsonArray skipped;
    if (!resolveSources(args, false, scope, skipped, error)) {
        return error;
    }
    Backend backend;
    QString model;
    ToolResult backendError;
    const bool haveBackend = chooseBackend(args, backend, model, backendError);
    if (!haveBackend && backendError.structured.value(QStringLiteral("code")).toString() == QLatin1String("invalid_argument")) {
        return backendError; // unknown backend name is a caller bug, not a fallback case
    }
    // Candidate index entries: same backend+model, in scope (or every
    // entry when there is no bin scope), source file unchanged since
    // indexing (size+mtime; content hash was verified at index time).
    std::vector<IndexEntry> candidates;
    qint64 stale = 0;
    if (haveBackend) {
        QSet<QString> scopePaths;
        QSet<QString> scopeBinIds;
        for (const Source &source : scope) {
            scopePaths.insert(QFileInfo(source.path).absoluteFilePath());
            if (!source.binId.isEmpty()) {
                scopeBinIds.insert(source.binId);
            }
        }
        for (const IndexEntry &entry : loadAllIndexEntries()) {
            if (entry.backend != backend.id || entry.model != model) {
                continue;
            }
            if (!scope.empty() && !scopePaths.contains(QFileInfo(entry.source.path).absoluteFilePath()) &&
                !scopeBinIds.contains(entry.source.binId)) {
                continue;
            }
            const QFileInfo info(entry.source.path);
            if (!info.exists() || info.size() != entry.sizeBytes || info.lastModified().toMSecsSinceEpoch() != entry.mtimeMs) {
                ++stale;
                continue;
            }
            candidates.push_back(entry);
        }
    }
    if (!haveBackend || candidates.empty()) {
        const QString reason = !haveBackend ? QStringLiteral("No local CLIP/SigLIP backend is available (action \"backends\" shows what is missing).")
                                            : QStringLiteral("No indexed clips in scope for backend %1 model %2; run action \"index\" first.")
                                                  .arg(backend.id, model);
        if (!allowFallback) {
            QJsonObject extra;
            extra.insert(QStringLiteral("stale_entries"), stale);
            if (!haveBackend) {
                extra.insert(QStringLiteral("backends"),
                             backendError.structured.value(QStringLiteral("backends")).toArray());
                extra.insert(QStringLiteral("cloud_requires_opt_in"), true);
            }
            return codedError(!haveBackend ? QStringLiteral("no_backend") : QStringLiteral("no_index"),
                              QString(reason + QLatin1String(" allow_fallback=false, so no filename fallback was used.")), extra);
        }
        if (scope.empty()) {
            // No bin scope: fall back over whatever the cache knows.
            for (const IndexEntry &entry : loadAllIndexEntries()) {
                scope.push_back(entry.source);
            }
        }
        ToolResult result = filenameFallback(text, scope, topK, reason);
        result.structured.insert(QStringLiteral("stale_entries"), stale);
        return result;
    }
    QJsonObject request;
    request.insert(QStringLiteral("kind"), QStringLiteral("text"));
    request.insert(QStringLiteral("text"), text);
    std::vector<std::vector<double>> embeddings;
    QString embedError;
    if (!embedBatch(backend, model, QJsonArray{request}, kQueryTimeoutMs, nullptr, embeddings, embedError)) {
        return codedError(QStringLiteral("embed_failed"),
                          QStringLiteral("Text embedding failed: %1. Check the backend install (action \"backends\") and retry.").arg(embedError));
    }
    const std::vector<double> &queryVector = embeddings.at(0);
    struct FrameHit {
        const IndexEntry *entry;
        qint64 frame;
        double seconds;
        double score;
    };
    std::vector<FrameHit> hits;
    qint64 dimensionMismatches = 0;
    for (const IndexEntry &entry : candidates) {
        for (const IndexEntry::Frame &frame : entry.frames) {
            if (frame.embedding.size() != queryVector.size()) {
                ++dimensionMismatches;
                continue;
            }
            double dot = 0.0;
            for (size_t i = 0; i < queryVector.size(); ++i) {
                dot += queryVector.at(i) * frame.embedding.at(i);
            }
            if (dot >= minScore) {
                hits.push_back({&entry, frame.frame, frame.seconds, dot});
            }
        }
    }
    std::sort(hits.begin(), hits.end(), [](const FrameHit &a, const FrameHit &b) { return a.score > b.score; });
    const Fps fps = projectFps();
    QJsonArray frames;
    QMap<QString, QJsonObject> bestByClip;
    QMap<QString, double> bestScoreByClip;
    const int frameLimit = std::min(topK, int(hits.size()));
    for (int i = 0; i < frameLimit; ++i) {
        const FrameHit &hit = hits.at(size_t(i));
        QJsonObject frameObj;
        frameObj.insert(QStringLiteral("bin_id"),
                        hit.entry->source.binId.isEmpty() ? QJsonValue::Null : QJsonValue(hit.entry->source.binId));
        frameObj.insert(QStringLiteral("path"), hit.entry->source.path);
        frameObj.insert(QStringLiteral("name"), hit.entry->source.name);
        frameObj.insert(QStringLiteral("frame"), hit.frame);
        frameObj.insert(QStringLiteral("seconds"), hit.seconds);
        frameObj.insert(QStringLiteral("score"), hit.score);
        frames.append(frameObj);
    }
    for (const FrameHit &hit : hits) {
        const QString key = hit.entry->source.path;
        if (!bestScoreByClip.contains(key) || hit.score > bestScoreByClip.value(key)) {
            bestScoreByClip.insert(key, hit.score);
            QJsonObject clip;
            clip.insert(QStringLiteral("bin_id"),
                        hit.entry->source.binId.isEmpty() ? QJsonValue::Null : QJsonValue(hit.entry->source.binId));
            clip.insert(QStringLiteral("path"), hit.entry->source.path);
            clip.insert(QStringLiteral("name"), hit.entry->source.name);
            clip.insert(QStringLiteral("score"), hit.score);
            clip.insert(QStringLiteral("best_frame"), hit.frame);
            clip.insert(QStringLiteral("best_seconds"), hit.seconds);
            bestByClip.insert(key, clip);
        }
    }
    std::vector<QJsonObject> clipList;
    for (auto it = bestByClip.begin(); it != bestByClip.end(); ++it) {
        clipList.push_back(it.value());
    }
    std::sort(clipList.begin(), clipList.end(),
              [](const QJsonObject &a, const QJsonObject &b) { return a.value(QStringLiteral("score")).toDouble() > b.value(QStringLiteral("score")).toDouble(); });
    if (int(clipList.size()) > topK) {
        clipList.resize(size_t(topK));
    }
    QJsonArray clips;
    for (const QJsonObject &clip : clipList) {
        clips.append(clip);
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("query"));
    out.insert(QStringLiteral("mode"), QStringLiteral("semantic"));
    out.insert(QStringLiteral("semantic"), true);
    out.insert(QStringLiteral("backend"), backend.id);
    out.insert(QStringLiteral("model"), model);
    out.insert(QStringLiteral("query"), text);
    out.insert(QStringLiteral("fps"), fps.json());
    out.insert(QStringLiteral("indexed_clips_searched"), qint64(candidates.size()));
    out.insert(QStringLiteral("stale_entries_skipped"), stale);
    if (dimensionMismatches > 0) {
        out.insert(QStringLiteral("dimension_mismatches_skipped"), dimensionMismatches);
    }
    out.insert(QStringLiteral("clips"), clips);
    out.insert(QStringLiteral("frames"), frames);
    if (clips.isEmpty()) {
        out.insert(QStringLiteral("note"),
                   QStringLiteral("No indexed frame scored at or above min_score %1. Lower min_score or index more clips (action \"index\").")
                       .arg(minScore));
    }
    return ToolResult::ok(out);
}

ToolResult dispatch(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        return actionBackends();
    }
    if (action == QLatin1String("index")) {
        return actionIndex(args);
    }
    if (action == QLatin1String("status")) {
        return actionStatus(args);
    }
    if (action == QLatin1String("query")) {
        return actionQuery(args);
    }
    if (action == QLatin1String("cancel")) {
        return actionCancel(args);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_search action '%1'. Valid actions: backends, index, status, query, cancel.").arg(action));
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject rangedProp(const QString &description, double minValue, double maxValue)
{
    QJsonObject p = prop(QStringLiteral("number"), description);
    p.insert(QStringLiteral("minimum"), minValue);
    p.insert(QStringLiteral("maximum"), maxValue);
    return p;
}

} // namespace

void registerAiSearchTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("backends: report detected local CLIP/SigLIP backends. index: start an async indexing job over bin_ids/paths "
                                             "(default: whole bin) -> job_id. status: job_id, or index-cache summary without one. query: text -> ranked "
                                             "clips/frames. cancel: job_id."));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("backends"), QStringLiteral("index"), QStringLiteral("status"),
                                                     QStringLiteral("query"), QStringLiteral("cancel")});
    properties.insert(QStringLiteral("action"), action);
    QJsonObject binIds = prop(QStringLiteral("array"), QStringLiteral("bin:<uuid> ids from bin_list to index/search (default: whole bin)."));
    binIds.insert(QStringLiteral("items"), prop(QStringLiteral("string"), QStringLiteral("bin:<uuid>")));
    properties.insert(QStringLiteral("bin_ids"), binIds);
    QJsonObject paths = prop(QStringLiteral("array"), QStringLiteral("Media file paths inside the allowed roots to index/search."));
    paths.insert(QStringLiteral("items"), prop(QStringLiteral("string"), QStringLiteral("absolute or root-relative path")));
    properties.insert(QStringLiteral("paths"), paths);
    properties.insert(QStringLiteral("text"), prop(QStringLiteral("string"), QStringLiteral("query: what to look for, in natural language.")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from action \"index\" (status/cancel).")));
    properties.insert(QStringLiteral("backend"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("env-embedder | siglip-embed | clip-embed | open-clip-embed | python-open-clip | python-siglip "
                                          "(default: first available; action \"backends\" reports detection).")));
    properties.insert(QStringLiteral("model"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Model name for the backend (default: MCPLIVE_AI_SEARCH_MODEL or the backend default, e.g. ViT-B-32). "
                                          "Index and query must use the same backend+model.")));
    properties.insert(QStringLiteral("interval_seconds"),
                      rangedProp(QStringLiteral("index: seconds between sampled frames (default 2)."), 0.25, 60));
    properties.insert(QStringLiteral("max_frames_per_clip"),
                      rangedProp(QStringLiteral("index: cap on sampled frames per clip (default 60)."), 1, 500));
    properties.insert(QStringLiteral("force_reindex"),
                      prop(QStringLiteral("boolean"), QStringLiteral("index: ignore the hash-keyed cache and re-embed (default false).")));
    properties.insert(QStringLiteral("top_k"), rangedProp(QStringLiteral("query: max clips/frames returned (default 20)."), 1, 200));
    properties.insert(QStringLiteral("min_score"),
                      rangedProp(QStringLiteral("query: minimum cosine score for a frame hit (default 0)."), -1, 1));
    properties.insert(QStringLiteral("allow_cloud"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Explicit opt-in for backend \"cloud\" (no cloud search backend is configured; without it cloud is refused).")));
    properties.insert(QStringLiteral("dry_run"),
                      prop(QStringLiteral("boolean"), QStringLiteral("index only: return the plan and index nothing (succeeds even with no backend installed).")));
    properties.insert(QStringLiteral("allow_fallback"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("query: when no backend/index is available, fall back to declared filename/tag matching (default true).")));

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    schema.insert(QStringLiteral("additionalProperties"), false);

    ToolDef def;
    def.name = QStringLiteral("ai_search");
    def.title = QStringLiteral("AI semantic bin search");
    def.description = QStringLiteral("Semantic search over bin clips with a local CLIP/SigLIP backend: action \"index\" samples frames (ffmpeg), embeds "
                                     "them and caches the index on disk keyed by the source file's SHA-256 (async job, poll action \"status\"); action "
                                     "\"query\" with \"text\" returns clips and frames ranked by cosine score, frames as integers at the project fps. "
                                     "Backends are local only and models are never downloaded (action \"backends\" reports detection and setup). Without "
                                     "a backend or index, query falls back to declared filename/tag matching (mode \"filename_fallback\", semantic:false) "
                                     "unless allow_fallback=false. Nothing in the project is mutated.");
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_search"), args, error)) {
            auditLog(QStringLiteral("ai_search"), args, false);
            return error;
        }
        ToolResult result = dispatch(args);
        auditLog(QStringLiteral("ai_search"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
