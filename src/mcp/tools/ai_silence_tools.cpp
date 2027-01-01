/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_silence_tools.h"

#include "mcp/tools/ai_contract.h"

#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "kdenlivesettings.h"
#include "mcp/ids.h"
#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "profiles/profilemodel.hpp"
#include "pythoninterfaces/speechtotextwhisper.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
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
#include <QUuid>

#include <algorithm>
#include <cmath>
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

constexpr int kExtractTimeoutMs = 1800000; // ffmpeg wav extract: 30 min
constexpr int kDetectTimeoutMs = 1800000;  // VAD / silencedetect: 30 min
constexpr int kProbeTimeoutMs = 15000;     // python import-spec probe
constexpr int kMaxRanges = 20000;
constexpr int kMaxJobsKept = 32;
constexpr int kMaxCapturedBytes = 16 * 1024 * 1024; // backend stdout/stderr cap

ToolResult codedError(const QString &code, const QString &message, QJsonObject extra = {})
{
    extra.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, extra);
}

struct Fps {
    int num = 25;
    int den = 1;
    double value() const { return den > 0 ? double(num) / double(den) : 25.0; }
    int frames(double seconds) const
    {
        // Backend-reported seconds are untrusted magnitudes: clamp
        // before llround/cast so a bogus 1e300 timestamp cannot hit
        // overflow UB. 100M frames matches the frame-arg caps.
        if (!std::isfinite(seconds) || seconds <= 0) {
            return 0;
        }
        return int(std::llround(std::min(seconds, 100000000.0 / value()) * value()));
    }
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

// ------------------------------------------------------------- parameters

struct Params {
    QString backend = QStringLiteral("auto"); // auto|silero|webrtc|ffmpeg
    double threshold = 0.5;                   // VAD speech probability limiar
    double noiseDb = -40.0;                   // ffmpeg fallback limiar
    int minSilenceFrames = 12;                // shortest silence worth cutting
    int minSpeechFrames = 6;                  // shorter speech blips are dropped
    int paddingFrames = 3;                    // respiro kept on each side of a cut
    int aggressiveness = -1;                  // WebRTC 0..3, -1 = derive from threshold
    QString modelPath;                        // Silero .onnx model (optional)
};

bool intArg(const QJsonObject &args, const QString &key, int fallback, int minValue, int maxValue, int &out, ToolResult &error)
{
    out = fallback;
    if (!args.contains(key)) {
        return true;
    }
    const QJsonValue value = args.value(key);
    if (!value.isDouble() || std::floor(value.toDouble()) != value.toDouble()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be an integer number of frames, got %2.").arg(key).arg(value.toDouble()));
        return false;
    }
    if (!std::isfinite(value.toDouble()) || value.toDouble() < -1000000000.0 || value.toDouble() > 1000000000.0) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" is out of range (got %2). Retry inside the documented range.").arg(key).arg(value.toDouble()));
        return false;
    }
    out = int(value.toDouble());
    if (out < minValue || out > maxValue) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be within [%2, %3], got %4.").arg(key).arg(minValue).arg(maxValue).arg(out));
        return false;
    }
    return true;
}

bool doubleArg(const QJsonObject &args, const QString &key, double fallback, double minValue, double maxValue, double &out, ToolResult &error)
{
    out = fallback;
    if (!args.contains(key)) {
        return true;
    }
    const QJsonValue value = args.value(key);
    if (!value.isDouble()) {
        error = codedError(QStringLiteral("invalid_argument"), QStringLiteral("\"%1\" must be a number.").arg(key));
        return false;
    }
    out = value.toDouble();
    if (!std::isfinite(out) || out < minValue || out > maxValue) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be within [%2, %3], got %4.").arg(key).arg(minValue).arg(maxValue).arg(out));
        return false;
    }
    return true;
}

bool parseParams(const QJsonObject &args, Params &params, ToolResult &error)
{
    QString backend = args.value(QStringLiteral("backend")).toString().trimmed().toLower();
    if (backend.isEmpty()) {
        backend = QStringLiteral("auto");
    }
    if (backend == QLatin1String("silero-vad")) {
        backend = QStringLiteral("silero");
    } else if (backend == QLatin1String("webrtc-vad") || backend == QLatin1String("webrtcvad")) {
        backend = QStringLiteral("webrtc");
    } else if (backend == QLatin1String("ffmpeg-silencedetect") || backend == QLatin1String("silencedetect")) {
        backend = QStringLiteral("ffmpeg");
    }
    if (backend != QLatin1String("auto") && backend != QLatin1String("silero") && backend != QLatin1String("webrtc")
        && backend != QLatin1String("ffmpeg")) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("Unknown backend \"%1\". Valid: auto (Silero, then WebRTC, then the declared ffmpeg silencedetect "
                                          "fallback), silero, webrtc, ffmpeg.")
                               .arg(backend));
        return false;
    }
    params.backend = backend;
    if (!doubleArg(args, QStringLiteral("threshold"), 0.5, 0.0, 1.0, params.threshold, error)
        || !doubleArg(args, QStringLiteral("noise_db"), -40.0, -90.0, 0.0, params.noiseDb, error)
        || !intArg(args, QStringLiteral("min_silence_frames"), 12, 1, 100000, params.minSilenceFrames, error)
        || !intArg(args, QStringLiteral("min_speech_frames"), 6, 0, 100000, params.minSpeechFrames, error)
        || !intArg(args, QStringLiteral("padding_frames"), 3, 0, 100000, params.paddingFrames, error)
        || !intArg(args, QStringLiteral("vad_aggressiveness"), -1, -1, 3, params.aggressiveness, error)) {
        return false;
    }
    params.modelPath = args.value(QStringLiteral("model_path")).toString().trimmed();
    if (params.modelPath.isEmpty()) {
        params.modelPath = QString::fromUtf8(qgetenv("MCPLIVE_SILERO_MODEL")).trimmed();
    }
    if (!params.modelPath.isEmpty()) {
        if (!pathAllowed(params.modelPath, false)) {
            error = codedError(QStringLiteral("path_not_allowed"),
                               QStringLiteral("model_path '%1' is outside the allowed roots for reading. Move the Silero .onnx model under an "
                                              "allowed root (MCPLIVE_MCP_ROOTS) and retry.")
                                   .arg(params.modelPath));
            return false;
        }
        if (!QFileInfo::exists(params.modelPath)) {
            error = codedError(QStringLiteral("not_found"),
                               QStringLiteral("Silero model not found: %1. Pass model_path to an existing silero_vad.onnx file, or omit it to use "
                                              "the silero_vad Python package.")
                                   .arg(params.modelPath));
            return false;
        }
    }
    return true;
}

int effectiveAggressiveness(const Params &params)
{
    if (params.aggressiveness >= 0) {
        return params.aggressiveness;
    }
    // Higher probability limiar = stricter speech gate = higher WebRTC
    // aggressiveness (more non-speech filtered out).
    if (params.threshold < 0.3) {
        return 0;
    }
    if (params.threshold < 0.5) {
        return 1;
    }
    if (params.threshold < 0.7) {
        return 2;
    }
    return 3;
}

QJsonObject paramsJson(const Params &params)
{
    QJsonObject out;
    out.insert(QStringLiteral("backend_requested"), params.backend);
    out.insert(QStringLiteral("threshold"), params.threshold);
    out.insert(QStringLiteral("noise_db"), params.noiseDb);
    out.insert(QStringLiteral("min_silence_frames"), params.minSilenceFrames);
    out.insert(QStringLiteral("min_speech_frames"), params.minSpeechFrames);
    out.insert(QStringLiteral("padding_frames"), params.paddingFrames);
    out.insert(QStringLiteral("vad_aggressiveness"), effectiveAggressiveness(params));
    return out;
}

// ----------------------------------------------------------------- source

struct ClipAnchor {
    bool hasClip = false;
    QString clipIdText;     // as passed / minted for display
    QString sequenceIdText; // sequence:<uuid>
    QString binId;          // bin:<uuid> when known
    QString sourcePath;
    int clipPos = 0;   // timeline frames
    int clipIn = 0;    // source frames
    int playtime = 0;  // timeline frames
};

struct Source {
    QString path;
    QString binId;
    ClipAnchor anchor;
    ToolResult error;
    bool ok = false;
};

QString normalizeUuidString(QString value)
{
    value = value.trimmed();
    if (value.startsWith(QLatin1Char('{')) && value.endsWith(QLatin1Char('}'))) {
        value = value.mid(1, value.size() - 2);
    }
    return value.toLower();
}

std::shared_ptr<ProjectClip> binClipByText(const QString &binText)
{
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    if (!model) {
        return nullptr;
    }
    const QString bare = binText.startsWith(QLatin1String("bin:")) ? binText.mid(4) : binText;
    std::shared_ptr<ProjectClip> clip = model->getClipByBinID(bare);
    if (clip) {
        return clip;
    }
    const QString wanted = normalizeUuidString(bare);
    for (const QString &id : model->getAllClipIds()) {
        auto candidate = model->getClipByBinID(id);
        if (candidate && normalizeUuidString(candidate->getControlUuid()) == wanted) {
            return candidate;
        }
    }
    return nullptr;
}

QString binIdText(const std::shared_ptr<ProjectClip> &clip)
{
    const QString uuid = normalizeUuidString(clip->getControlUuid());
    return QLatin1String("bin:") + (uuid.isEmpty() ? clip->clipId() : uuid);
}

/** Resolve a timeline clip (active sequence unless sequence_id given)
 *  to its anchor + source file. Same resolution shape as workflow. */
bool resolveClipAnchor(const QJsonObject &args, const QString &clipKey, ClipAnchor &anchor, ToolResult &error)
{
    KdenliveDoc *doc = pCore ? pCore->currentDoc() : nullptr;
    if (doc == nullptr) {
        error = codedError(QStringLiteral("no_project"),
                           QStringLiteral("No project is open, so clip_id cannot resolve. Open a project first (project tool action "
                                          "\"open\"/\"new\"), or start from bin_id/path and pass clip_id only to apply."));
        return false;
    }
    QUuid uuid;
    const QString sequenceId = args.value(QStringLiteral("sequence_id")).toString().trimmed();
    if (!sequenceId.isEmpty()) {
        QString uuidText = sequenceId;
        if (uuidText.startsWith(QLatin1String("sequence:"))) {
            uuidText = uuidText.mid(9);
        }
        uuid = QUuid(uuidText);
        if (uuid.isNull()) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("sequence_id '%1' is not a valid sequence id. Use sequence:<uuid> as returned by the sequences tool.")
                                   .arg(sequenceId));
            return false;
        }
    } else {
        uuid = doc->activeUuid;
        if (uuid.isNull()) {
            const QList<QUuid> all = doc->getTimelinesUuids();
            if (!all.isEmpty()) {
                uuid = all.first();
            }
        }
    }
    if (uuid.isNull()) {
        error = codedError(QStringLiteral("no_sequence"),
                           QStringLiteral("The open project has no sequence yet. Create one with the sequences tool, then retry."));
        return false;
    }
    const std::shared_ptr<TimelineItemModel> model = doc->getTimeline(uuid, true);
    if (!model) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("Sequence %1 is not loaded in the open project. Omit sequence_id for the active sequence, or pass one "
                                          "from the sequences tool.")
                               .arg(uuid.toString(QUuid::WithoutBraces)));
        return false;
    }
    const QString clipText = args.value(clipKey).toString().trimmed();
    const std::optional<ResolvedId> resolved = resolveId(clipText);
    if (!resolved.has_value() || resolved->kind != QLatin1String("clip") || resolved->sessionId < 0 || !model->isClip(resolved->sessionId)) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("stale_id: '%1' does not name a clip on this sequence. Re-list with timeline_get and use a current clip id.")
                               .arg(clipText));
        return false;
    }
    const int clipId = resolved->sessionId;
    anchor.hasClip = true;
    anchor.clipIdText = clipText;
    anchor.sequenceIdText = QLatin1String("sequence:") + uuid.toString(QUuid::WithoutBraces);
    anchor.clipPos = model->getClipPosition(clipId);
    anchor.clipIn = model->getClipInOut(clipId).first;
    anchor.playtime = model->getClipPlaytime(clipId);
    const QString binId = model->getClipBinId(clipId);
    std::shared_ptr<ProjectClip> binClip;
    if (!binId.isEmpty() && pCore->projectItemModel()) {
        binClip = pCore->projectItemModel()->getClipByBinID(binId);
    }
    if (binClip) {
        anchor.binId = binIdText(binClip);
        anchor.sourcePath = binClip->url();
    }
    if (anchor.sourcePath.isEmpty() || !QFileInfo::exists(anchor.sourcePath)) {
        error = codedError(QStringLiteral("missing_media"),
                           QStringLiteral("Clip %1 source file could not be resolved on disk (%2). Relink it first (media_relink), then retry.")
                               .arg(clipText, anchor.sourcePath));
        return false;
    }
    return true;
}

// Exactly one of clip_id / bin_id / path. path respects allowed roots
// for reading (same gate as transcribe / media_analyze).
Source resolveSource(const QJsonObject &args)
{
    Source source;
    const QString clipId = args.value(QStringLiteral("clip_id")).toString().trimmed();
    const QString binId = args.value(QStringLiteral("bin_id")).toString().trimmed();
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    const int given = int(!clipId.isEmpty()) + int(!binId.isEmpty()) + int(!path.isEmpty());
    if (given != 1) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("ai_silence start needs exactly one source: \"clip_id\" (timeline clip, preferred when the cuts will be "
                                                 "applied), \"bin_id\" (bin:<uuid> from bin_list) or \"path\" (media file inside the allowed roots)."));
        return source;
    }
    if (!clipId.isEmpty()) {
        ToolResult error;
        if (!resolveClipAnchor(args, QStringLiteral("clip_id"), source.anchor, error)) {
            source.error = error;
            return source;
        }
        source.path = source.anchor.sourcePath;
        source.binId = source.anchor.binId;
        source.ok = true;
        return source;
    }
    if (!path.isEmpty()) {
        if (!pathAllowed(path, false)) {
            QJsonObject extra;
            extra.insert(QStringLiteral("path"), path);
            source.error = codedError(QStringLiteral("path_not_allowed"),
                                      QStringLiteral("Path '%1' (argument \"path\") is outside the allowed roots for reading. Use a path under an allowed "
                                                     "root (MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.")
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
    if (!pCore || !pCore->projectItemModel()) {
        source.error = codedError(QStringLiteral("no_project"),
                                  QStringLiteral("No project is open, so bin_id cannot resolve. Open a project first (project tool action "
                                                 "\"open\"/\"new\"), or pass \"path\" instead."));
        return source;
    }
    const std::shared_ptr<ProjectClip> clip = binClipByText(binId);
    if (!clip) {
        source.error = codedError(QStringLiteral("stale_id"),
                                  QStringLiteral("No bin clip with id '%1' exists in the open project. Call bin_list to get current bin:<uuid> ids; ids "
                                                 "from another project do not carry over.")
                                      .arg(binId));
        return source;
    }
    source.path = clip->url();
    source.binId = binIdText(clip);
    if (source.path.isEmpty() || !QFileInfo::exists(source.path)) {
        source.error = codedError(QStringLiteral("missing_media"),
                                  QStringLiteral("Bin clip %1 source file is missing on disk (%2). Relink it first (media_relink), then retry.")
                                      .arg(source.binId, source.path));
        return source;
    }
    source.ok = true;
    return source;
}

// --------------------------------------------------------------- backends
//
// Detection is honest and local: a VAD backend is only "available"
// when an interpreter that can import it (find_spec probe, cached) or
// a model file it needs is actually present. Nothing is downloaded;
// torch.hub-style fetching is deliberately not used. ffmpeg
// silencedetect is always reported as what it is: a declared energy
// fallback, not VAD.

struct Backend {
    QString id;      // silero | webrtc | ffmpeg
    QString variant; // silero_vad package | onnxruntime+model | webrtcvad module | silencedetect filter
    bool available = false;
    bool isVad = false;
    bool fallback = false;
    QString detail;
    QString python; // interpreter for VAD variants
    QString program; // ffmpeg for the fallback
};

const char kProbeScript[] = R"PY(
import importlib.util, json, sys
mods = ["silero_vad", "torch", "onnxruntime", "webrtcvad", "numpy"]
print(json.dumps({m: importlib.util.find_spec(m) is not None for m in mods}))
)PY";

struct PythonProbe {
    QString python;
    bool probed = false;
    QMap<QString, bool> modules;
    QString error;
};

QStringList pythonCandidates()
{
    QStringList candidates;
    const QString fromEnv = QString::fromUtf8(qgetenv("MCPLIVE_AI_PYTHON")).trimmed();
    if (!fromEnv.isEmpty()) {
        candidates.append(fromEnv);
    }
    {
        SpeechToTextWhisper stt;
        const QString venvPython = stt.venvPythonExecs().python;
        if (!venvPython.isEmpty() && QFileInfo::exists(venvPython)) {
            candidates.append(venvPython);
        }
    }
    for (const QString &name : {QStringLiteral("python3"), QStringLiteral("python")}) {
        const QString found = QStandardPaths::findExecutable(name);
        if (!found.isEmpty()) {
            candidates.append(found);
        }
    }
    candidates.removeDuplicates();
    return candidates;
}

PythonProbe probePython(const QString &python, bool refresh)
{
    static QMap<QString, PythonProbe> cache;
    if (!refresh && cache.contains(python)) {
        return cache.value(python);
    }
    PythonProbe probe;
    probe.python = python;
    QProcess process;
    process.setProcessEnvironment(scrubbedChildEnvironment());
    process.start(python, {QStringLiteral("-c"), QString::fromUtf8(kProbeScript)});
    process.closeWriteChannel();
    if (!process.waitForStarted(5000)) {
        probe.error = QStringLiteral("could not start");
    } else if (!process.waitForFinished(kProbeTimeoutMs)) {
        process.kill();
        process.waitForFinished(2000);
        probe.error = QStringLiteral("probe timed out");
    } else {
        const QJsonObject root = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
        if (root.isEmpty()) {
            probe.error = QString::fromUtf8(process.readAllStandardError()).trimmed().right(200);
            if (probe.error.isEmpty()) {
                probe.error = QStringLiteral("probe produced no output");
            }
        } else {
            probe.probed = true;
            for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
                probe.modules.insert(it.key(), it.value().toBool(false));
            }
        }
    }
    cache.insert(python, probe);
    return probe;
}

bool ffmpegHasSilencedetect(const QString &ffmpeg)
{
    static QMap<QString, bool> cache;
    if (cache.contains(ffmpeg)) {
        return cache.value(ffmpeg);
    }
    bool found = false;
    QProcess process;
    process.setProcessEnvironment(scrubbedChildEnvironment());
    process.start(ffmpeg, {QStringLiteral("-hide_banner"), QStringLiteral("-filters")});
    process.closeWriteChannel();
    if (process.waitForStarted(5000) && process.waitForFinished(15000)) {
        found = QString::fromUtf8(process.readAllStandardOutput()).contains(QLatin1String("silencedetect"));
    }
    cache.insert(ffmpeg, found);
    return found;
}

std::vector<Backend> detectBackends(const QString &modelPath, bool refresh)
{
    std::vector<Backend> out;
    const QStringList candidates = pythonCandidates();
    std::vector<PythonProbe> probes;
    for (const QString &python : candidates) {
        probes.push_back(probePython(python, refresh));
    }
    const auto firstWith = [&probes](const QStringList &modules) -> const PythonProbe * {
        for (const PythonProbe &probe : probes) {
            bool all = probe.probed;
            for (const QString &module : modules) {
                all = all && probe.modules.value(module, false);
            }
            if (all) {
                return &probe;
            }
        }
        return nullptr;
    };
    const auto probeSummary = [&probes]() {
        QStringList parts;
        for (const PythonProbe &probe : probes) {
            if (!probe.probed) {
                parts.append(QStringLiteral("%1 (%2)").arg(probe.python, probe.error));
            } else {
                QStringList present;
                for (auto it = probe.modules.constBegin(); it != probe.modules.constEnd(); ++it) {
                    if (it.value()) {
                        present.append(it.key());
                    }
                }
                parts.append(QStringLiteral("%1 [%2]").arg(probe.python, present.isEmpty() ? QStringLiteral("no VAD modules") : present.join(QStringLiteral(", "))));
            }
        }
        return parts.isEmpty() ? QStringLiteral("no Python interpreter found (MCPLIVE_AI_PYTHON, speech venv, python3/python on PATH)")
                               : parts.join(QStringLiteral("; "));
    };

    {
        Backend b;
        b.id = QStringLiteral("silero");
        b.isVad = true;
        if (const PythonProbe *probe = firstWith({QStringLiteral("silero_vad"), QStringLiteral("torch")})) {
            b.available = true;
            b.variant = QStringLiteral("silero_vad package");
            b.python = probe->python;
            b.detail = QStringLiteral("silero_vad + torch importable by %1").arg(probe->python);
        } else if (!modelPath.isEmpty() && QFileInfo::exists(modelPath)) {
            if (const PythonProbe *probe = firstWith({QStringLiteral("onnxruntime"), QStringLiteral("numpy")})) {
                b.available = true;
                b.variant = QStringLiteral("onnxruntime+model");
                b.python = probe->python;
                b.detail = QStringLiteral("onnxruntime in %1 with model %2").arg(probe->python, modelPath);
            } else {
                b.variant = QStringLiteral("onnxruntime+model");
                b.detail = QStringLiteral("model %1 present but no probed Python has onnxruntime+numpy. Probed: %2").arg(modelPath, probeSummary());
            }
        } else {
            b.variant = QStringLiteral("silero_vad package");
            b.detail = QStringLiteral("no probed Python has silero_vad+torch, and no Silero .onnx model was given (model_path / "
                                      "MCPLIVE_SILERO_MODEL). Probed: %1")
                           .arg(probeSummary());
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("webrtc");
        b.isVad = true;
        b.variant = QStringLiteral("webrtcvad module");
        if (const PythonProbe *probe = firstWith({QStringLiteral("webrtcvad")})) {
            b.available = true;
            b.python = probe->python;
            b.detail = QStringLiteral("webrtcvad importable by %1").arg(probe->python);
        } else {
            b.detail = QStringLiteral("no probed Python has the webrtcvad module. Probed: %1").arg(probeSummary());
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("ffmpeg");
        b.isVad = false;
        b.fallback = true;
        b.variant = QStringLiteral("silencedetect filter");
        b.program = ffmpegProgram();
        if (b.program.isEmpty()) {
            b.detail = QStringLiteral("ffmpeg not found (Kdenlive ffmpegpath setting / PATH)");
        } else if (!ffmpegHasSilencedetect(b.program)) {
            b.detail = QStringLiteral("%1 has no silencedetect filter").arg(b.program);
        } else {
            b.available = true;
            b.detail = QStringLiteral("%1 silencedetect (energy threshold in dB -- declared fallback, NOT voice activity detection)").arg(b.program);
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
        entry.insert(QStringLiteral("is_vad"), b.isVad);
        entry.insert(QStringLiteral("fallback"), b.fallback);
        entry.insert(QStringLiteral("variant"), b.variant);
        entry.insert(QStringLiteral("detail"), b.detail);
        array.append(entry);
    }
    return array;
}

QString noBackendMessage()
{
    return QStringLiteral("No silence-detection backend is available, so nothing was detected. Options: (1) pip install silero-vad (pulls torch) "
                          "into a Python and point MCPLIVE_AI_PYTHON at it, or install onnxruntime and pass model_path to a silero_vad.onnx file "
                          "(or set MCPLIVE_SILERO_MODEL); (2) pip install webrtcvad-wheels for WebRTC VAD; (3) install ffmpeg for the declared "
                          "silencedetect fallback (energy threshold, not VAD). Call ai_silence action \"backends\" to see what was detected.");
}

QString fallbackWarning()
{
    return QStringLiteral("ffmpeg silencedetect fallback used: this is an energy threshold (noise_db), NOT voice activity detection -- quiet speech "
                          "below the limiar counts as silence and loud non-speech counts as speech. Install Silero or WebRTC VAD (ai_silence "
                          "action \"backends\") for real VAD.");
}

// ----------------------------------------------------------------- ranges

struct RangeSec {
    double from = 0; // inclusive, source seconds
    double to = 0;   // exclusive
};

std::vector<RangeSec> mergeRanges(std::vector<RangeSec> ranges, double maxGap)
{
    std::sort(ranges.begin(), ranges.end(), [](const RangeSec &a, const RangeSec &b) { return a.from < b.from; });
    std::vector<RangeSec> merged;
    for (const RangeSec &range : ranges) {
        if (range.to <= range.from) {
            continue;
        }
        if (!merged.empty() && range.from <= merged.back().to + maxGap) {
            merged.back().to = std::max(merged.back().to, range.to);
        } else {
            merged.push_back(range);
        }
    }
    return merged;
}

std::vector<RangeSec> complementRanges(const std::vector<RangeSec> &ranges, double duration)
{
    std::vector<RangeSec> out;
    double cursor = 0;
    for (const RangeSec &range : ranges) {
        if (range.from > cursor) {
            out.push_back({cursor, std::min(range.from, duration)});
        }
        cursor = std::max(cursor, range.to);
        if (cursor >= duration) {
            break;
        }
    }
    if (cursor < duration) {
        out.push_back({cursor, duration});
    }
    return mergeRanges(out, 0);
}

/** Uniform post-processing for every backend, so threshold/minimum
 *  semantics do not depend on which engine ran: drop speech blips
 *  shorter than min_speech, merge speech separated by a silence
 *  shorter than min_silence (that pause is not worth cutting), then
 *  silence is the complement, filtered to min_silence. */
void finalizeRanges(std::vector<RangeSec> speech, double duration, const Params &params, const Fps &fps, std::vector<RangeSec> &speechOut,
                    std::vector<RangeSec> &silenceOut)
{
    const double minSpeechSec = params.minSpeechFrames / fps.value();
    const double minSilenceSec = params.minSilenceFrames / fps.value();
    std::vector<RangeSec> kept;
    for (RangeSec range : speech) {
        range.from = std::max(0.0, range.from);
        range.to = std::min(duration, range.to);
        if (range.to - range.from >= minSpeechSec - 1e-9 && range.to > range.from) {
            kept.push_back(range);
        }
    }
    speechOut = mergeRanges(kept, std::max(0.0, minSilenceSec - 1e-9));
    silenceOut.clear();
    for (const RangeSec &range : complementRanges(speechOut, duration)) {
        // Half a frame of tolerance: a silence of exactly min frames
        // must survive float rounding at the fps grid.
        if (range.to - range.from >= minSilenceSec - 0.5 / fps.value()) {
            silenceOut.push_back(range);
        }
    }
    if (int(speechOut.size()) > kMaxRanges) {
        speechOut.resize(size_t(kMaxRanges));
    }
    if (int(silenceOut.size()) > kMaxRanges) {
        silenceOut.resize(size_t(kMaxRanges));
    }
}

/** Same, starting from detected silence (ffmpeg): speech is the
 *  complement, then the uniform rules above apply. */
void finalizeFromSilence(const std::vector<RangeSec> &silence, double duration, const Params &params, const Fps &fps,
                         std::vector<RangeSec> &speechOut, std::vector<RangeSec> &silenceOut)
{
    finalizeRanges(complementRanges(mergeRanges(silence, 0), duration), duration, params, fps, speechOut, silenceOut);
}

struct FrameRange {
    int from = 0; // inclusive
    int to = 0;   // exclusive
};

/** Map source-second ranges to integer frames: timeline frames when
 *  anchored to a clip (clamped to the clip span), else source frames
 *  relative to the file start. */
std::vector<FrameRange> toFrames(const std::vector<RangeSec> &ranges, const ClipAnchor &anchor, const Fps &fps)
{
    std::vector<FrameRange> out;
    for (const RangeSec &range : ranges) {
        FrameRange frame{fps.frames(range.from), fps.frames(range.to)};
        if (anchor.hasClip) {
            frame.from = anchor.clipPos + frame.from - anchor.clipIn;
            frame.to = anchor.clipPos + frame.to - anchor.clipIn;
            frame.from = std::max(frame.from, anchor.clipPos);
            frame.to = std::min(frame.to, anchor.clipPos + anchor.playtime);
        } else {
            frame.from = std::max(frame.from, 0);
        }
        if (frame.to > frame.from) {
            out.push_back(frame);
        }
    }
    std::sort(out.begin(), out.end(), [](const FrameRange &a, const FrameRange &b) { return a.from < b.from; });
    std::vector<FrameRange> merged;
    for (const FrameRange &range : out) {
        if (!merged.empty() && range.from <= merged.back().to) {
            merged.back().to = std::max(merged.back().to, range.to);
        } else {
            merged.push_back(range);
        }
    }
    return merged;
}

/** Cut ranges: silence shrunk by the respiro on each side. */
std::vector<FrameRange> cutRanges(const std::vector<RangeSec> &silence, const ClipAnchor &anchor, const Fps &fps, int paddingFrames)
{
    std::vector<FrameRange> out;
    for (FrameRange range : toFrames(silence, anchor, fps)) {
        range.from += paddingFrames;
        range.to -= paddingFrames;
        if (range.to > range.from) {
            out.push_back(range);
        }
    }
    return out;
}

QJsonArray rangesJson(const std::vector<RangeSec> &ranges, const ClipAnchor &anchor, const Fps &fps)
{
    // Per-range mapping: a range fully outside the clip span drops out
    // without shifting the seconds of the ranges after it.
    QJsonArray array;
    for (const RangeSec &range : ranges) {
        const std::vector<FrameRange> frames = toFrames({range}, anchor, fps);
        if (frames.empty()) {
            continue;
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("from_frame"), frames.front().from);
        entry.insert(QStringLiteral("to_frame"), frames.front().to);
        entry.insert(QStringLiteral("duration_frames"), frames.front().to - frames.front().from);
        entry.insert(QStringLiteral("from_seconds"), range.from);
        entry.insert(QStringLiteral("to_seconds"), range.to);
        array.append(entry);
    }
    return array;
}

QJsonArray frameRangesJson(const std::vector<FrameRange> &ranges)
{
    QJsonArray array;
    for (const FrameRange &range : ranges) {
        QJsonObject entry;
        entry.insert(QStringLiteral("from_frame"), range.from);
        entry.insert(QStringLiteral("to_frame"), range.to);
        entry.insert(QStringLiteral("duration_frames"), range.to - range.from);
        array.append(entry);
    }
    return array;
}

int totalFrames(const std::vector<FrameRange> &ranges)
{
    int total = 0;
    for (const FrameRange &range : ranges) {
        total += range.to - range.from;
    }
    return total;
}

// -------------------------------------------------------------------- job

struct Job {
    QString id;
    QString state = QStringLiteral("queued"); // queued|extracting|running|done|error|cancelled
    QString backend;
    QString variant;
    bool fallback = false;
    Params params;
    QString sourcePath;
    QString binId;
    ClipAnchor anchor;
    Fps fps;
    double durationSeconds = 0;
    std::vector<RangeSec> speech;
    std::vector<RangeSec> silence;
    bool applied = false;
    QString error;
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

void appendLog(Job &job, const QString &chunk)
{
    job.logTail += chunk.right(8192);
    if (job.logTail.size() > 4000) {
        job.logTail = job.logTail.right(4000);
    }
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
    // Mirror terminal state into JobRegistry (terminal there is final,
    // so a jobs-cancel that landed first wins over a late done/error).
    auto &registry = JobRegistry::instance();
    if (state == QLatin1String("done")) {
        QJsonObject result;
        result.insert(QStringLiteral("backend"), job->backend);
        result.insert(QStringLiteral("fallback"), job->fallback);
        result.insert(QStringLiteral("silence_count"), int(job->silence.size()));
        result.insert(QStringLiteral("speech_count"), int(job->speech.size()));
        result.insert(QStringLiteral("source"), job->sourcePath);
        result.insert(QStringLiteral("hint"), QStringLiteral("Ranges via ai_silence action \"result\" with this job_id; cut them with action \"apply\"."));
        registry.complete(job->id, result, QStringLiteral("silence detection done"));
    } else if (state == QLatin1String("error")) {
        QJsonObject result;
        result.insert(QStringLiteral("backend"), job->backend);
        result.insert(QStringLiteral("fallback"), job->fallback);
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

// ------------------------------------------------------------ VAD runner
// Embedded Python, argv-only (no shell): reads the 16 kHz mono wav the
// ffmpeg step produced and prints ONE JSON object on stdout:
// {"speech": [[start_s, end_s], ...], "duration_seconds": ..., ...}.
// Diagnostics/tracebacks go to stderr and become the job log tail.

const char kVadRunnerScript[] = R"PY(
import array, json, sys, wave

backend, variant, wav_path = sys.argv[1], sys.argv[2], sys.argv[3]
threshold = float(sys.argv[4])
aggressiveness = int(sys.argv[5])
min_speech_ms = int(sys.argv[6])
min_silence_ms = int(sys.argv[7])
model_path = sys.argv[8] if len(sys.argv) > 8 else ""

with wave.open(wav_path, "rb") as handle:
    rate = handle.getframerate()
    channels = handle.getnchannels()
    width = handle.getsampwidth()
    frames = handle.getnframes()
    raw = handle.readframes(frames)
if rate != 16000 or channels != 1 or width != 2:
    raise SystemExit("expected 16 kHz mono s16 wav, got rate=%s channels=%s width=%s" % (rate, channels, width))
samples = array.array("h")
samples.frombytes(raw[: len(raw) - (len(raw) % 2)])
duration = len(samples) / 16000.0
speech = []

if backend == "silero" and variant == "silero_vad package":
    import torch
    from silero_vad import get_speech_timestamps, load_silero_vad
    model = load_silero_vad()
    audio = torch.tensor(samples, dtype=torch.float32) / 32768.0
    stamps = get_speech_timestamps(
        audio, model, sampling_rate=16000, threshold=threshold,
        min_speech_duration_ms=max(0, min_speech_ms),
        min_silence_duration_ms=max(0, min_silence_ms),
        speech_pad_ms=0, return_seconds=True)
    speech = [[float(s["start"]), float(s["end"])] for s in stamps]
elif backend == "silero":  # onnxruntime + model file
    import numpy as np
    import onnxruntime as ort
    session = ort.InferenceSession(model_path, providers=["CPUExecutionProvider"])
    state = np.zeros((2, 1, 128), dtype=np.float32)
    context = np.zeros(64, dtype=np.float32)
    neg_threshold = max(0.01, threshold - 0.15)
    in_speech = False
    start = 0.0
    chunk = 512
    for offset in range(0, len(samples), chunk):
        piece = np.asarray(samples[offset:offset + chunk], dtype=np.float32) / 32768.0
        if len(piece) < chunk:
            piece = np.pad(piece, (0, chunk - len(piece)))
        window = np.concatenate([context, piece]).reshape(1, -1)
        out, state = session.run(None, {"input": window, "state": state,
                                        "sr": np.array(16000, dtype=np.int64)})
        context = piece[-64:]
        prob = float(out[0][0])
        now = offset / 16000.0
        if not in_speech and prob >= threshold:
            in_speech, start = True, now
        elif in_speech and prob < neg_threshold:
            in_speech = False
            speech.append([start, now + chunk / 16000.0])
    if in_speech:
        speech.append([start, duration])
elif backend == "webrtc":
    import webrtcvad
    vad = webrtcvad.Vad(aggressiveness)
    frame_samples = 320  # 20 ms at 16 kHz
    in_speech = False
    start = 0.0
    for offset in range(0, len(samples) - frame_samples + 1, frame_samples):
        frame = samples[offset:offset + frame_samples].tobytes()
        now = offset / 16000.0
        if vad.is_speech(frame, 16000):
            if not in_speech:
                in_speech, start = True, now
        elif in_speech:
            in_speech = False
            speech.append([start, now])
    if in_speech:
        speech.append([start, duration])
else:
    raise SystemExit("unknown backend/variant: %s/%s" % (backend, variant))

print(json.dumps({"speech": speech, "duration_seconds": duration, "sample_rate": 16000}))
)PY";

// ------------------------------------------------------------ job chain

void startProcess(const std::shared_ptr<Job> &job, const QString &program, const QStringList &arguments, int timeoutMs,
                  const std::function<void(int, QProcess::ExitStatus, const QByteArray &, const QByteArray &)> &onFinished)
{
    // Chain step: retire the previous step's timer/process first, or its
    // timeout would fire mid-detection and kill this step.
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
    auto stdoutBuffer = std::make_shared<QByteArray>();
    auto stderrBuffer = std::make_shared<QByteArray>();
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [job, process, stdoutBuffer]() {
        const QByteArray chunk = process->readAllStandardOutput();
        if (stdoutBuffer->size() < 16 * 1024 * 1024) {
            *stdoutBuffer += chunk.left(16 * 1024 * 1024 - stdoutBuffer->size());
        }
        appendLog(*job, QString::fromUtf8(chunk));
    });
    QObject::connect(process, &QProcess::readyReadStandardError, process, [job, process, stderrBuffer]() {
        const QByteArray chunk = process->readAllStandardError();
        if (stderrBuffer->size() < 16 * 1024 * 1024) {
            *stderrBuffer += chunk.left(16 * 1024 * 1024 - stderrBuffer->size());
        }
        appendLog(*job, QString::fromUtf8(chunk));
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [job, onFinished, stdoutBuffer, stderrBuffer](int exitCode, QProcess::ExitStatus status) {
                         if (job->state == QLatin1String("cancelled")) {
                             return;
                         }
                         onFinished(exitCode, status, *stdoutBuffer, *stderrBuffer);
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && job->state != QLatin1String("cancelled")) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Failed to start detection process. Check the backend install (ai_silence action \"backends\"). Log: %1")
                          .arg(job->logTail.right(500)));
        }
    });
    auto *timer = new QTimer();
    job->timer = timer;
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [job, process]() {
        process->kill();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Silence detection timed out and was killed. Try a shorter clip. Log tail: %1").arg(job->logTail.right(500)));
    });
    timer->start(timeoutMs);
    process->setProcessEnvironment(scrubbedChildEnvironment());
    process->start(program, arguments);
    process->closeWriteChannel();
}

void runVad(const std::shared_ptr<Job> &job, const Backend &backend, const QString &wavPath)
{
    job->state = QStringLiteral("running");
    JobRegistry::instance().updateProgress(job->id, 0.5, QStringLiteral("voice activity detection (%1)").arg(job->backend));
    const int minSpeechMs = int(std::llround(job->params.minSpeechFrames * 1000.0 / job->fps.value()));
    const int minSilenceMs = int(std::llround(job->params.minSilenceFrames * 1000.0 / job->fps.value()));
    startProcess(job, backend.python,
                 {QStringLiteral("-c"), QString::fromUtf8(kVadRunnerScript), job->backend, job->variant, wavPath,
                  QString::number(job->params.threshold, 'f', 4), QString::number(effectiveAggressiveness(job->params)),
                  QString::number(minSpeechMs), QString::number(minSilenceMs), job->params.modelPath},
                 kDetectTimeoutMs, [job](int exitCode, QProcess::ExitStatus status, const QByteArray &stdoutData, const QByteArray &) {
                     if (status == QProcess::CrashExit || exitCode != 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("VAD backend %1 failed (exit %2). Log tail: %3")
                                       .arg(job->backend)
                                       .arg(exitCode)
                                       .arg(job->logTail.right(800)));
                         return;
                     }
                     // The runner prints one JSON object; tolerate log lines before it.
                     QJsonObject root;
                     const QList<QByteArray> lines = stdoutData.split('\n');
                     for (auto it = lines.crbegin(); it != lines.crend(); ++it) {
                         const QByteArray line = it->trimmed();
                         if (line.startsWith('{')) {
                             root = QJsonDocument::fromJson(line).object();
                             if (!root.isEmpty()) {
                                 break;
                             }
                         }
                     }
                     if (root.isEmpty()) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("VAD backend %1 produced no JSON result. Log tail: %2").arg(job->backend, job->logTail.right(800)));
                         return;
                     }
                     job->durationSeconds = root.value(QStringLiteral("duration_seconds")).toDouble(0);
                     if (job->durationSeconds <= 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("VAD backend %1 reported no audio duration (empty or undecodable audio?).").arg(job->backend));
                         return;
                     }
                     std::vector<RangeSec> speech;
                     for (const QJsonValue &value : root.value(QStringLiteral("speech")).toArray()) {
                         const QJsonArray pair = value.toArray();
                         if (pair.size() == 2) {
                             speech.push_back({pair.at(0).toDouble(), pair.at(1).toDouble()});
                         }
                     }
                     finalizeRanges(speech, job->durationSeconds, job->params, job->fps, job->speech, job->silence);
                     finishJob(job, QStringLiteral("done"));
                 });
}

void runFfmpegSilencedetect(const std::shared_ptr<Job> &job, const Backend &backend)
{
    job->state = QStringLiteral("running");
    JobRegistry::instance().updateProgress(job->id, 0.5, QStringLiteral("ffmpeg silencedetect (declared fallback, not VAD)"));
    const double minSeconds = job->params.minSilenceFrames / job->fps.value();
    startProcess(job, backend.program,
                 {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-i"), job->sourcePath, QStringLiteral("-vn"),
                  QStringLiteral("-af"),
                  QStringLiteral("silencedetect=noise=%1dB:d=%2").arg(job->params.noiseDb, 0, 'f', 1).arg(minSeconds, 0, 'f', 3),
                  QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")},
                 kDetectTimeoutMs, [job](int exitCode, QProcess::ExitStatus status, const QByteArray &, const QByteArray &stderrData) {
                     const QString output = QString::fromUtf8(stderrData);
                     if (status == QProcess::CrashExit || exitCode != 0) {
                         const bool noAudio = output.contains(QLatin1String("Stream #")) && !output.contains(QLatin1String("Audio:"));
                         finishJob(job, QStringLiteral("error"),
                                   noAudio ? QStringLiteral("No audio stream found in %1, so silence cannot be detected. Check the file with media_probe.")
                                                 .arg(job->sourcePath)
                                           : QStringLiteral("ffmpeg silencedetect failed (exit %1). Log tail: %2")
                                                 .arg(exitCode)
                                                 .arg(job->logTail.right(800)));
                         return;
                     }
                     double duration = 0;
                     const QRegularExpression durationRe(QStringLiteral("Duration:\\s*(\\d+):(\\d+):([0-9.]+)"));
                     const QRegularExpressionMatch durationMatch = durationRe.match(output);
                     if (durationMatch.hasMatch()) {
                         duration = durationMatch.captured(1).toDouble() * 3600 + durationMatch.captured(2).toDouble() * 60
                             + durationMatch.captured(3).toDouble();
                     }
                     std::vector<RangeSec> silence;
                     const QRegularExpression startRe(QStringLiteral("silence_start:\\s*([0-9.]+)"));
                     const QRegularExpression endRe(QStringLiteral("silence_end:\\s*([0-9.]+)"));
                     double pendingStart = -1;
                     for (const QString &line : output.split(QLatin1Char('\n'))) {
                         const QRegularExpressionMatch startMatch = startRe.match(line);
                         if (startMatch.hasMatch()) {
                             pendingStart = startMatch.captured(1).toDouble();
                             continue;
                         }
                         const QRegularExpressionMatch endMatch = endRe.match(line);
                         if (endMatch.hasMatch() && pendingStart >= 0) {
                             silence.push_back({pendingStart, endMatch.captured(1).toDouble()});
                             pendingStart = -1;
                         }
                     }
                     if (duration <= 0) {
                         // No Duration header: close a trailing silence at its
                         // start + minimum, and bound the file there. Declared
                         // in the result via duration_seconds being that bound.
                         duration = silence.empty() ? (pendingStart >= 0 ? pendingStart : 0) : silence.back().to;
                         if (pendingStart >= 0) {
                             duration = std::max(duration, pendingStart);
                         }
                     }
                     if (pendingStart >= 0 && duration > pendingStart) {
                         silence.push_back({pendingStart, duration});
                     }
                     if (duration <= 0) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("ffmpeg could not determine the duration of %1 (no audio stream?). Check it with media_probe.")
                                       .arg(job->sourcePath));
                         return;
                     }
                     job->durationSeconds = duration;
                     finalizeFromSilence(silence, duration, job->params, job->fps, job->speech, job->silence);
                     finishJob(job, QStringLiteral("done"));
                 });
}

// ---------------------------------------------------------------- actions

QJsonObject jobStatusJson(const Job &job)
{
    QJsonObject out;
    out.insert(QStringLiteral("job_id"), job.id);
    out.insert(QStringLiteral("state"), job.state);
    out.insert(QStringLiteral("backend"), job.backend);
    out.insert(QStringLiteral("variant"), job.variant);
    out.insert(QStringLiteral("fallback"), job.fallback);
    out.insert(QStringLiteral("source"), job.sourcePath);
    if (!job.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.binId);
    }
    if (job.anchor.hasClip) {
        out.insert(QStringLiteral("clip_id"), job.anchor.clipIdText);
        out.insert(QStringLiteral("sequence_id"), job.anchor.sequenceIdText);
    }
    out.insert(QStringLiteral("params"), paramsJson(job.params));
    out.insert(QStringLiteral("elapsed_seconds"),
               double((job.finishedMs > 0 ? job.finishedMs : QDateTime::currentMSecsSinceEpoch()) - job.startedMs) / 1000.0);
    if (job.state == QLatin1String("done")) {
        out.insert(QStringLiteral("silence_count"), int(job.silence.size()));
        out.insert(QStringLiteral("speech_count"), int(job.speech.size()));
        out.insert(QStringLiteral("applied"), job.applied);
    }
    if (job.fallback) {
        out.insert(QStringLiteral("warning"), fallbackWarning());
    }
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    return out;
}

ToolResult startJob(const QJsonObject &args)
{
    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_silence"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_silence"));
    }
    Params params;
    ToolResult error;
    if (!parseParams(args, params, error)) {
        return error;
    }
    const Source source = resolveSource(args);
    if (!source.ok) {
        return source.error;
    }
    const std::vector<Backend> backends = detectBackends(params.modelPath, false);
    if (AiContract::dryRun(args)) {
        bool available = false;
        for (const Backend &b : backends) {
            available = available || (b.available && (params.backend == QLatin1String("auto") || b.id == params.backend));
        }
        return AiContract::dryPlan(QStringLiteral("ai_silence"),
                                   params.backend == QLatin1String("auto") ? QString() : params.backend, available,
                                   backendsJson(backends));
    }
    const Backend *chosen = nullptr;
    if (params.backend != QLatin1String("auto")) {
        for (const Backend &b : backends) {
            if (b.id == params.backend) {
                chosen = &b;
                break;
            }
        }
        if (chosen == nullptr || !chosen->available) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"),
                              QStringLiteral("Backend \"%1\" is not available: %2. %3")
                                  .arg(params.backend, chosen ? chosen->detail : QStringLiteral("unknown"), noBackendMessage()),
                              extra);
        }
    } else {
        // Auto: real VAD first (Silero, then WebRTC); ffmpeg only as
        // the declared fallback when neither VAD is installed.
        for (const QString &id : {QStringLiteral("silero"), QStringLiteral("webrtc"), QStringLiteral("ffmpeg")}) {
            for (const Backend &b : backends) {
                if (b.id == id && b.available) {
                    chosen = &b;
                    break;
                }
            }
            if (chosen != nullptr) {
                break;
            }
        }
        if (chosen == nullptr) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"), noBackendMessage(), extra);
        }
    }
    const QString ffmpeg = ffmpegProgram();
    if (ffmpeg.isEmpty()) {
        return codedError(QStringLiteral("no_ffmpeg"),
                          QStringLiteral("ffmpeg was not found (Kdenlive ffmpegpath setting / PATH); ai_silence needs it to extract audio for VAD "
                                         "and for the silencedetect fallback. Install ffmpeg or fix the setting, then retry."));
    }

    auto job = std::make_shared<Job>();
    job->backend = chosen->id;
    job->variant = chosen->variant;
    job->fallback = chosen->fallback;
    job->params = params;
    job->sourcePath = source.path;
    job->binId = source.binId;
    job->anchor = source.anchor;
    job->fps = projectFps();
    job->startedMs = QDateTime::currentMSecsSinceEpoch();
    job->tmp = std::make_shared<QTemporaryDir>();
    if (!job->tmp->isValid()) {
        return codedError(QStringLiteral("io_error"), QStringLiteral("Could not create a temporary directory for the detection job."));
    }
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("backend"), job->backend);
        detail.insert(QStringLiteral("fallback"), job->fallback);
        detail.insert(QStringLiteral("source"), job->sourcePath);
        if (!job->binId.isEmpty()) {
            detail.insert(QStringLiteral("bin_id"), job->binId);
        }
        if (job->anchor.hasClip) {
            detail.insert(QStringLiteral("clip_id"), job->anchor.clipIdText);
        }
        std::weak_ptr<Job> weak = job;
        job->id = JobRegistry::instance().create(QStringLiteral("ai_silence"), detail, [weak]() {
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

    const Backend backendCopy = *chosen;
    JobRegistry::instance().markRunning(job->id, QStringLiteral("detecting silence (%1)").arg(job->backend));
    if (job->fallback) {
        runFfmpegSilencedetect(job, backendCopy);
    } else {
        const QString wavPath = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("audio.wav"));
        job->state = QStringLiteral("extracting");
        JobRegistry::instance().updateProgress(job->id, 0.1, QStringLiteral("extracting audio (ffmpeg)"));
        startProcess(job, ffmpeg,
                     {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"), QStringLiteral("-i"), source.path,
                      QStringLiteral("-vn"), QStringLiteral("-ac"), QStringLiteral("1"), QStringLiteral("-ar"), QStringLiteral("16000"),
                      QStringLiteral("-c:a"), QStringLiteral("pcm_s16le"), wavPath},
                     kExtractTimeoutMs, [job, backendCopy, wavPath](int exitCode, QProcess::ExitStatus status, const QByteArray &, const QByteArray &) {
                         if (status == QProcess::CrashExit || exitCode != 0 || !QFileInfo::exists(wavPath)) {
                             finishJob(job, QStringLiteral("error"),
                                       QStringLiteral("ffmpeg could not extract audio from %1 (exit %2; the file may have no audio stream). Log tail: %3")
                                           .arg(job->sourcePath)
                                           .arg(exitCode)
                                           .arg(job->logTail.right(500)));
                             return;
                         }
                         runVad(job, backendCopy, wavPath);
                     });
    }

    QJsonObject out = jobStatusJson(*job);
    out.insert(QStringLiteral("action"), QStringLiteral("start"));
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Poll ai_silence action \"status\" with this job_id, then action \"result\" for speech/silence/cut ranges in integer "
                              "frames. Cut them with action \"apply\" (dry_run first for the plan)."));
    return ToolResult::ok(out);
}

std::shared_ptr<Job> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (the job:<uuid> returned by ai_silence action \"start\")."));
        return nullptr;
    }
    auto it = jobs().find(jobId);
    if (it == jobs().end()) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No ai_silence job \"%1\" in this session (jobs are in-memory and pruned). Start a new one with ai_silence "
                                          "action \"start\".")
                               .arg(jobId));
        return nullptr;
    }
    return it.value();
}

ToolResult resultJob(const std::shared_ptr<Job> &job)
{
    if (job->state == QLatin1String("error")) {
        return codedError(QStringLiteral("detection_failed"), job->error, jobStatusJson(*job));
    }
    if (job->state == QLatin1String("cancelled")) {
        return codedError(QStringLiteral("cancelled"),
                          QStringLiteral("Job %1 was cancelled. Start a new detection with ai_silence action \"start\".").arg(job->id),
                          jobStatusJson(*job));
    }
    if (job->state != QLatin1String("done")) {
        return codedError(QStringLiteral("not_ready"),
                          QStringLiteral("Job %1 is still %2. Poll ai_silence action \"status\" until state is \"done\", then call \"result\".")
                              .arg(job->id, job->state),
                          jobStatusJson(*job));
    }
    const std::vector<FrameRange> cuts = cutRanges(job->silence, job->anchor, job->fps, job->params.paddingFrames);
    QJsonObject out = jobStatusJson(*job);
    out.insert(QStringLiteral("action"), QStringLiteral("result"));
    out.insert(QStringLiteral("fps"), job->fps.json());
    out.insert(QStringLiteral("duration_seconds"), job->durationSeconds);
    out.insert(QStringLiteral("duration_frames"), job->fps.frames(job->durationSeconds));
    out.insert(QStringLiteral("frames_are"), job->anchor.hasClip ? QStringLiteral("timeline") : QStringLiteral("source"));
    out.insert(QStringLiteral("speech_ranges"), rangesJson(job->speech, job->anchor, job->fps));
    out.insert(QStringLiteral("silence_ranges"), rangesJson(job->silence, job->anchor, job->fps));
    out.insert(QStringLiteral("cut_ranges"), frameRangesJson(cuts));
    out.insert(QStringLiteral("total_silence_frames"), totalFrames(toFrames(job->silence, job->anchor, job->fps)));
    out.insert(QStringLiteral("total_cut_frames"), totalFrames(cuts));
    out.insert(QStringLiteral("note"),
               job->anchor.hasClip ? QStringLiteral("Frames are timeline frames for the anchored clip (clamped to its span; re-anchored at apply "
                                                     "time if the clip moved). cut_ranges already keep padding_frames of respiro on each side.")
                                   : QStringLiteral("Frames are source frames relative to the file start. Pass clip_id to apply to map them onto a "
                                                    "timeline clip of the same source. cut_ranges already keep padding_frames of respiro on each side."));
    if (job->silence.empty()) {
        out.insert(QStringLiteral("hint"),
                   job->fallback ? QStringLiteral("No silence at noise_db %1 for at least %2 frames. Raise \"noise_db\" (e.g. -35) or lower "
                                                  "\"min_silence_frames\", or install a VAD backend.")
                                       .arg(job->params.noiseDb)
                                       .arg(job->params.minSilenceFrames)
                                 : QStringLiteral("No silence of at least %1 frames at threshold %2. Lower \"threshold\" (less strict speech gate) or "
                                                  "lower \"min_silence_frames\" and retry.")
                                       .arg(job->params.minSilenceFrames)
                                       .arg(job->params.threshold));
    }
    return ToolResult::ok(out);
}

/** apply: delegate the actual cut to edit_workflow remove_silences
 *  (same registry, looked up at call time) so the timeline edit is
 *  exactly the workflow's: one undo step, dry_run plan,
 *  expected_revision, rollback and the destructive confirm_token
 *  flow. This handler must NOT wrap the call in runMutation itself --
 *  the workflow's runMutation would then fail as reentrant. */
ToolResult applyJob(ToolRegistry &registry, const std::shared_ptr<Job> &job, const QJsonObject &args)
{
    if (job->state != QLatin1String("done")) {
        return codedError(QStringLiteral("not_ready"),
                          QStringLiteral("Job %1 is %2; apply needs a finished detection. Poll ai_silence action \"status\" until \"done\" (or start "
                                         "a new job if it failed/was cancelled).")
                              .arg(job->id, job->state),
                          jobStatusJson(*job));
    }
    // Anchor: an explicit clip_id re-anchors (and is required when the
    // job started from bin_id/path); otherwise re-resolve the job's
    // clip so a moved/trimmed clip maps with its current position.
    ClipAnchor anchor;
    ToolResult error;
    if (!args.value(QStringLiteral("clip_id")).toString().trimmed().isEmpty()) {
        if (!resolveClipAnchor(args, QStringLiteral("clip_id"), anchor, error)) {
            return error;
        }
        if (QFileInfo(anchor.sourcePath).canonicalFilePath() != QFileInfo(job->sourcePath).canonicalFilePath()) {
            return codedError(QStringLiteral("source_mismatch"),
                              QStringLiteral("Clip %1 source (%2) is not the file this job detected on (%3). Apply to a clip of the detected "
                                             "source, or start a new job on that clip.")
                                  .arg(anchor.clipIdText, anchor.sourcePath, job->sourcePath));
        }
    } else if (job->anchor.hasClip) {
        QJsonObject reanchor;
        reanchor.insert(QStringLiteral("clip_id"), job->anchor.clipIdText);
        reanchor.insert(QStringLiteral("sequence_id"), job->anchor.sequenceIdText);
        if (!resolveClipAnchor(reanchor, QStringLiteral("clip_id"), anchor, error)) {
            return codedError(QStringLiteral("stale_id"),
                              QStringLiteral("The clip this job was anchored to no longer resolves (%1). Pass clip_id explicitly to apply the "
                                             "ranges to a current clip of the same source.")
                                  .arg(error.errorText));
        }
    } else {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("This job started from %1, so apply needs \"clip_id\": the timeline clip of the same source to cut "
                                         "(timeline_get lists clips). Or start a new job with clip_id.")
                              .arg(job->binId.isEmpty() ? QStringLiteral("path") : QStringLiteral("bin_id")));
    }
    int padding = job->params.paddingFrames;
    if (!intArg(args, QStringLiteral("padding_frames"), padding, 0, 100000, padding, error)) {
        return error;
    }
    const bool rippleAll = args.value(QStringLiteral("ripple_all_tracks")).toBool(true);
    const std::vector<FrameRange> cuts = cutRanges(job->silence, anchor, job->fps, padding);

    QJsonObject out = jobStatusJson(*job);
    out.insert(QStringLiteral("action"), QStringLiteral("apply"));
    out.insert(QStringLiteral("clip_id"), anchor.clipIdText);
    out.insert(QStringLiteral("sequence_id"), anchor.sequenceIdText);
    out.insert(QStringLiteral("padding_frames"), padding);
    out.insert(QStringLiteral("ripple_all_tracks"), rippleAll);
    out.insert(QStringLiteral("cut_ranges"), frameRangesJson(cuts));
    out.insert(QStringLiteral("total_cut_frames"), totalFrames(cuts));
    out.insert(QStringLiteral("delegated_to"), QStringLiteral("edit_workflow.remove_silences"));
    if (cuts.empty()) {
        out.insert(QStringLiteral("note"),
                   QStringLiteral("No cut range survived padding/clamping to the clip; nothing to cut. Lower padding_frames or "
                                  "min_silence_frames (new job) and retry."));
        return ToolResult::ok(out);
    }
    const ToolDef *workflow = registry.findTool(QStringLiteral("edit_workflow"));
    if (workflow == nullptr || !workflow->handler) {
        return codedError(QStringLiteral("workflow_unavailable"),
                          QStringLiteral("edit_workflow is not registered in this server, so apply cannot reuse remove_silences. Use the "
                                         "cut_ranges from ai_silence action \"result\" with edit_workflow action \"remove_silences\" silence_ranges "
                                         "where available."),
                          out);
    }
    QJsonArray silenceRanges;
    for (const FrameRange &cut : cuts) {
        QJsonObject range;
        range.insert(QStringLiteral("from"), cut.from);
        range.insert(QStringLiteral("to"), cut.to);
        silenceRanges.append(range);
    }
    QJsonObject workflowArgs;
    workflowArgs.insert(QStringLiteral("action"), QStringLiteral("remove_silences"));
    workflowArgs.insert(QStringLiteral("sequence_id"), anchor.sequenceIdText);
    workflowArgs.insert(QStringLiteral("clip_id"), anchor.clipIdText);
    workflowArgs.insert(QStringLiteral("silence_ranges"), silenceRanges);
    // Respiro already applied above; workflow padding stays 0 so it is
    // not subtracted twice.
    workflowArgs.insert(QStringLiteral("padding_frames"), 0);
    workflowArgs.insert(QStringLiteral("ripple_all_tracks"), rippleAll);
    for (const QString &key : {QStringLiteral("dry_run"), QStringLiteral("expected_revision"), QStringLiteral("confirm_token")}) {
        if (args.contains(key)) {
            workflowArgs.insert(key, args.value(key));
        }
    }
    // Copy the handler before calling: the registry vector may not be
    // touched during the call, but the copy keeps this obviously safe.
    const std::function<ToolResult(const QJsonObject &)> handler = workflow->handler;
    ToolResult inner = handler(workflowArgs);
    for (auto it = inner.structured.constBegin(); it != inner.structured.constEnd(); ++it) {
        out.insert(it.key(), it.value());
    }
    // Our identity fields win over the workflow's (action, job, backend).
    out.insert(QStringLiteral("action"), QStringLiteral("apply"));
    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("backend"), job->backend);
    out.insert(QStringLiteral("fallback"), job->fallback);
    out.insert(QStringLiteral("delegated_to"), QStringLiteral("edit_workflow.remove_silences"));
    if (inner.isError) {
        if (out.value(QStringLiteral("code")).toString() == QLatin1String("confirmation_required")) {
            out.insert(QStringLiteral("hint"),
                       QStringLiteral("Destructive cut: show the summary to the user, then repeat this identical ai_silence apply call with "
                                      "confirm_token set to the token above."));
        }
        return ToolResult::error(inner.errorText, out);
    }
    if (!args.value(QStringLiteral("dry_run")).toBool(false)) {
        job->applied = true;
        out.insert(QStringLiteral("applied"), true);
    }
    return ToolResult::ok(out);
}

ToolResult aiSilence(ToolRegistry &registry, const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        Params params;
        ToolResult error;
        if (!parseParams(args, params, error)) {
            return error;
        }
        const std::vector<Backend> backends = detectBackends(params.modelPath, args.value(QStringLiteral("refresh")).toBool(false));
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("backends"), backendsJson(backends));
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        out.insert(QStringLiteral("auto_order"), QJsonArray{QStringLiteral("silero"), QStringLiteral("webrtc"), QStringLiteral("ffmpeg")});
        out.insert(QStringLiteral("note"),
                   QStringLiteral("ffmpeg is a declared silencedetect fallback (energy threshold), never VAD; auto uses it only when neither "
                                  "Silero nor WebRTC VAD is installed."));
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("start")) {
        return startJob(args);
    }
    if (action != QLatin1String("status") && action != QLatin1String("result") && action != QLatin1String("apply")
        && action != QLatin1String("cancel")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown ai_silence action '%1'. Valid actions: backends, start, status, result, apply, cancel.").arg(action));
    }
    ToolResult error;
    const std::shared_ptr<Job> job = findJob(args, error);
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
    return applyJob(registry, job, args);
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject rangedProp(const QString &type, const QString &description, double minValue, double maxValue)
{
    QJsonObject p = prop(type, description);
    p.insert(QStringLiteral("minimum"), minValue);
    p.insert(QStringLiteral("maximum"), maxValue);
    return p;
}

} // namespace

void registerAiSilenceTools(ToolRegistry &registry)
{
    QJsonObject props;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("backends: report detected Silero/WebRTC VAD and the declared ffmpeg silencedetect fallback. "
                                             "start: begin async detection on clip_id|bin_id|path -> job_id. status/result/cancel: by job_id. "
                                             "apply: cut the detected silences on the timeline via edit_workflow remove_silences (one undo step, "
                                             "dry_run plan, confirm_token flow)."));
    action.insert(QStringLiteral("enum"),
                  QJsonArray{QStringLiteral("backends"), QStringLiteral("start"), QStringLiteral("status"), QStringLiteral("result"),
                             QStringLiteral("apply"), QStringLiteral("cancel")});
    props.insert(QStringLiteral("action"), action);
    props.insert(QStringLiteral("clip_id"),
                 prop(QStringLiteral("string"),
                      QStringLiteral("start: timeline clip to detect on (clip:<uuid> from timeline_get; ranges come back as timeline frames). "
                                     "apply: clip to cut (required when the job started from bin_id/path; must be the same source).")));
    props.insert(QStringLiteral("sequence_id"),
                 prop(QStringLiteral("string"), QStringLiteral("Sequence holding clip_id (sequence:<uuid>); omit for the active sequence.")));
    props.insert(QStringLiteral("bin_id"),
                 prop(QStringLiteral("string"), QStringLiteral("start: bin:<uuid> from bin_list. Mutually exclusive with clip_id/path.")));
    props.insert(QStringLiteral("path"),
                 prop(QStringLiteral("string"),
                      QStringLiteral("start: media file to detect on (inside allowed roots). Mutually exclusive with clip_id/bin_id.")));
    QJsonObject backend = prop(QStringLiteral("string"),
                               QStringLiteral("Force a backend; omit/auto = Silero VAD, then WebRTC VAD, then the declared ffmpeg silencedetect "
                                              "fallback (energy threshold, NOT VAD)."));
    backend.insert(QStringLiteral("enum"),
                   QJsonArray{QStringLiteral("auto"), QStringLiteral("silero"), QStringLiteral("webrtc"), QStringLiteral("ffmpeg"), QStringLiteral("cloud")});
    props.insert(QStringLiteral("backend"), backend);
    props.insert(QStringLiteral("threshold"),
                 rangedProp(QStringLiteral("number"),
                            QStringLiteral("VAD speech-probability limiar in [0,1], default 0.5. Higher = stricter speech gate (more counted as "
                                           "silence). Ignored by the ffmpeg fallback (use noise_db)."),
                            0, 1));
    props.insert(QStringLiteral("noise_db"),
                 rangedProp(QStringLiteral("number"),
                            QStringLiteral("ffmpeg fallback silence limiar in dB, [-90,0], default -40. Ignored by VAD backends (use threshold)."),
                            -90, 0));
    props.insert(QStringLiteral("min_silence_frames"),
                 rangedProp(QStringLiteral("integer"),
                            QStringLiteral("Shortest silence worth reporting/cutting, in project frames. Default 12."),
                            1, 100000));
    props.insert(QStringLiteral("min_speech_frames"),
                 rangedProp(QStringLiteral("integer"),
                            QStringLiteral("Speech blips shorter than this many frames are dropped (merged into silence). Default 6."),
                            0, 100000));
    props.insert(QStringLiteral("padding_frames"),
                 rangedProp(QStringLiteral("integer"),
                            QStringLiteral("Respiro: frames of silence kept on each side of every cut. Default 3 at start; apply may override."),
                            0, 100000));
    props.insert(QStringLiteral("vad_aggressiveness"),
                 rangedProp(QStringLiteral("integer"),
                            QStringLiteral("WebRTC VAD aggressiveness 0..3. Omit to derive it from threshold (0.5 -> 2)."),
                            0, 3));
    props.insert(QStringLiteral("model_path"),
                 prop(QStringLiteral("string"),
                      QStringLiteral("Silero .onnx model file (inside allowed roots) for the onnxruntime variant; or set MCPLIVE_SILERO_MODEL. "
                                     "Omit to use the silero_vad Python package.")));
    props.insert(QStringLiteral("allow_cloud"),
                 prop(QStringLiteral("boolean"), QStringLiteral("Explicit opt-in for backend \"cloud\" (no cloud silence backend is configured; without it cloud is refused).")));
    props.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from ai_silence start (status/result/apply/cancel).")));
    props.insert(QStringLiteral("ripple_all_tracks"),
                 prop(QStringLiteral("boolean"),
                      QStringLiteral("apply: extract each cut on every unlocked track (keeps A/V in sync). Default true; false cuts only the "
                                     "clip's track.")));
    props.insert(QStringLiteral("refresh"),
                 prop(QStringLiteral("boolean"), QStringLiteral("backends: re-probe Python interpreters instead of using the cached detection.")));

    ToolDef def;
    def.name = QStringLiteral("ai_silence");
    def.title = QStringLiteral("AI silence detection (VAD)");
    def.description = QStringLiteral("Voice-activity silence detection as an async job: start {clip_id|bin_id|path, backend?, threshold?, "
                                     "min_silence_frames?, padding_frames?} -> job_id, poll status, fetch result speech/silence/cut ranges in integer "
                                     "frames at the project fps, then apply to cut them on the timeline in ONE undo step (dry_run plan first). "
                                     "Backends: Silero VAD, WebRTC VAD, and -- only when no VAD is installed or explicitly requested -- ffmpeg "
                                     "silencedetect as a declared fallback (energy threshold, not VAD; results say fallback:true). Nothing is "
                                     "downloaded; backends action reports what is installed.");
    def.inputSchema = mutationArgsSchema(props, {QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), true);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    // Capture the registry by reference: apply looks edit_workflow up in
    // it at call time. The registry owns this handler, so it outlives it.
    def.handler = [&registry](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_silence"), args, error)) {
            auditLog(QStringLiteral("ai_silence"), args, false);
            return error;
        }
        ToolResult result = aiSilence(registry, args);
        auditLog(QStringLiteral("ai_silence"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
