/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_denoise_tools.h"

#include "mcp/tools/ai_contract.h"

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
#include <QDataStream>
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

constexpr int kSampleRate = 48000; // DeepFilterNet and RNNoise are 48 kHz models
constexpr int kProbeTimeoutMs = 60000;
constexpr int kExtractTimeoutMs = 300000;
constexpr int kDenoiseTimeoutMs = 3600000; // 1 h ceiling, like transcribe
constexpr int kFinalizeTimeoutMs = 300000;
constexpr int kMaxJobsKept = 32;

/** Concurrent denoise jobs allowed. Env override for farms, shared
 *  with transcribe/separate. */
int maxConcurrentDenoiseJobs()
{
    bool ok = false;
    const int value = qEnvironmentVariableIntValue("MCPLIVE_MCP_AUDIO_MAX_CONCURRENT", &ok);
    return ok ? qBound(1, value, 8) : 2;
}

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

// Rational project fps; frames in JSON are integers, seconds derived.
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

QString ffprobeProgram()
{
    const QString configured = KdenliveSettings::ffprobepath();
    if (!configured.isEmpty() && QFileInfo::exists(configured)) {
        return configured;
    }
    return QStandardPaths::findExecutable(QStringLiteral("ffprobe"));
}

// Which audio filters the installed ffmpeg really has (afftdn/arnndn are
// build-time options). Probed once per process; a failed probe reports
// "absent" rather than assuming, so detection stays honest.
bool ffmpegHasFilter(const QString &filter)
{
    static QMap<QString, bool> cache;
    const auto cached = cache.constFind(filter);
    if (cached != cache.constEnd()) {
        return cached.value();
    }
    bool found = false;
    const QString ffmpeg = ffmpegProgram();
    if (!ffmpeg.isEmpty()) {
        QProcess probe;
        probe.setProcessChannelMode(QProcess::MergedChannels);
        probe.setProcessEnvironment(scrubbedChildEnvironment());
        probe.start(ffmpeg, {QStringLiteral("-hide_banner"), QStringLiteral("-filters")});
        probe.closeWriteChannel();
        if (probe.waitForStarted(5000) && probe.waitForFinished(10000)) {
            const QString listing = QString::fromUtf8(probe.readAllStandardOutput());
            for (const QString &line : listing.split(QLatin1Char('\n'))) {
                // " TS afftdn            A->A       Denoise ..."
                const QStringList fields = line.simplified().split(QLatin1Char(' '));
                if (fields.size() >= 2 && fields.at(1) == filter) {
                    found = true;
                    break;
                }
            }
        }
    }
    cache.insert(filter, found);
    return found;
}

// Escape a value for an ffmpeg filtergraph argument (arnndn model path):
// backslash, quote, colon and brackets are special there.
QString escapeFilterValue(const QString &value)
{
    QString out;
    for (const QChar c : value) {
        if (c == QLatin1Char('\\') || c == QLatin1Char('\'') || c == QLatin1Char(':') || c == QLatin1Char('[') || c == QLatin1Char(']')
            || c == QLatin1Char(',') || c == QLatin1Char(';')) {
            out += QLatin1Char('\\');
        }
        out += c;
    }
    return out;
}

// Duration of the PCM WAV we wrote, from its own header (no ffprobe
// round-trip): walk RIFF chunks to fmt (byte rate) + data (size).
double wavDurationSeconds(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return -1;
    }
    QDataStream in(&file);
    in.setByteOrder(QDataStream::LittleEndian);
    char riff[4] = {};
    quint32 riffSize = 0;
    char wave[4] = {};
    if (in.readRawData(riff, 4) != 4 || QString::fromLatin1(riff, 4) != QLatin1String("RIFF")) {
        return -1;
    }
    in >> riffSize;
    if (in.readRawData(wave, 4) != 4 || QString::fromLatin1(wave, 4) != QLatin1String("WAVE")) {
        return -1;
    }
    quint32 byteRate = 0;
    qint64 dataBytes = -1;
    while (!file.atEnd()) {
        char id[4] = {};
        quint32 chunkSize = 0;
        if (in.readRawData(id, 4) != 4) {
            break;
        }
        in >> chunkSize;
        if (in.status() != QDataStream::Ok) {
            break;
        }
        const QString chunkId = QString::fromLatin1(id, 4);
        if (chunkId == QLatin1String("fmt ") && chunkSize >= 16) {
            quint16 audioFormat = 0;
            quint16 channels = 0;
            quint32 sampleRate = 0;
            in >> audioFormat >> channels >> sampleRate >> byteRate;
            file.seek(file.pos() + (chunkSize - 12));
        } else if (chunkId == QLatin1String("data")) {
            dataBytes = chunkSize;
            break; // data is last for our writer; header is enough
        } else {
            file.seek(file.pos() + chunkSize);
        }
        if (chunkSize % 2 == 1) {
            file.seek(file.pos() + 1); // RIFF chunks are word-aligned
        }
    }
    if (byteRate == 0 || dataBytes < 0) {
        return -1;
    }
    return double(dataBytes) / double(byteRate);
}

struct Source {
    QString path;
    QString binId; // bin:<uuid> when resolved from the bin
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
                                  QStringLiteral("Pass either \"bin_id\" or \"path\" for ai_denoise start, not both."));
        return source;
    }
    if (binId.isEmpty() && path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("ai_denoise start needs \"bin_id\" (bin:<uuid> from bin_list) or \"path\" (media file inside the allowed roots)."));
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
                                  QStringLiteral("Bin clip %1 source file is missing on disk (%2). Relink it first (media_relink), then denoise.")
                                      .arg(source.binId, source.path));
        return source;
    }
    source.ok = true;
    return source;
}

// ------------------------------------------------------------- backends
//
// Detection is executable/filter presence only (like transcribe): a
// backend is "available" when everything it needs to run is actually
// there. ffmpeg-afftdn is a declared non-AI fallback (is_ai=false),
// never a silent substitute for a forced AI backend.

struct Backend {
    QString id; // deepfilternet | rnnoise | ffmpeg-afftdn
    QString variant; // deep-filter | deepFilter | rnnoise_demo | arnndn | afftdn
    bool available = false;
    bool isAi = true;
    QString detail; // why available / what is missing
    QString program;
    QString model; // resolved model path/name (env), when applicable
};

Backend detectDeepFilterNet()
{
    Backend b;
    b.id = QStringLiteral("deepfilternet");
    b.model = QString::fromUtf8(qgetenv("MCPLIVE_DEEPFILTER_MODEL")).trimmed();
    b.program = QStandardPaths::findExecutable(QStringLiteral("deep-filter"));
    if (!b.program.isEmpty()) {
        b.variant = QStringLiteral("deep-filter");
    } else {
        b.program = QStandardPaths::findExecutable(QStringLiteral("deepFilter"));
        if (!b.program.isEmpty()) {
            b.variant = QStringLiteral("deepFilter");
        }
    }
    b.available = !b.program.isEmpty();
    if (b.available) {
        b.detail = QStringLiteral("%1 (%2, 48 kHz WAV; strength maps to its attenuation limit%3)")
                       .arg(b.program, b.variant,
                            b.model.isEmpty() ? QStringLiteral(", built-in/default model")
                                              : QStringLiteral(", model %1").arg(b.model));
    } else {
        b.detail = QStringLiteral("deep-filter (Rust CLI) and deepFilter (Python CLI) not on PATH "
                                  "(pip install deepfilternet, or build libDF from the DeepFilterNet repo)");
    }
    return b;
}

Backend detectRnNoise()
{
    Backend b;
    b.id = QStringLiteral("rnnoise");
    b.model = QString::fromUtf8(qgetenv("MCPLIVE_RNNOISE_MODEL")).trimmed();
    const QString demo = QStandardPaths::findExecutable(QStringLiteral("rnnoise_demo"));
    const bool arnndn = ffmpegHasFilter(QStringLiteral("arnndn"));
    if (!demo.isEmpty()) {
        b.variant = QStringLiteral("rnnoise_demo");
        b.program = demo;
        b.available = true;
        b.detail = QStringLiteral("%1 (raw 48 kHz mono PCM; fixed model, strength scales the wet mix)").arg(demo);
    } else if (arnndn && !b.model.isEmpty() && QFileInfo::exists(b.model)) {
        b.variant = QStringLiteral("arnndn");
        b.program = ffmpegProgram();
        b.available = true;
        b.detail = QStringLiteral("ffmpeg arnndn with model %1 (MCPLIVE_RNNOISE_MODEL)").arg(b.model);
    } else if (arnndn) {
        b.variant = QStringLiteral("arnndn");
        b.program = ffmpegProgram();
        b.detail = QStringLiteral("rnnoise_demo not on PATH; ffmpeg arnndn is present but needs a .rnnn model: "
                                  "pass \"model\" as its path or set MCPLIVE_RNNOISE_MODEL");
    } else {
        b.detail = QStringLiteral("rnnoise_demo not on PATH and ffmpeg has no arnndn filter "
                                  "(build RNNoise from gitlab.xiph.org/xiph/rnnoise, or use an ffmpeg with arnndn plus a .rnnn model)");
    }
    return b;
}

Backend detectAfftdn()
{
    Backend b;
    b.id = QStringLiteral("ffmpeg-afftdn");
    b.variant = QStringLiteral("afftdn");
    b.isAi = false;
    b.program = ffmpegProgram();
    b.available = !b.program.isEmpty() && ffmpegHasFilter(QStringLiteral("afftdn"));
    if (b.available) {
        b.detail = QStringLiteral("%1 afftdn filter (FFT spectral subtraction, NOT an AI model; declared fallback)").arg(b.program);
    } else if (b.program.isEmpty()) {
        b.detail = QStringLiteral("ffmpeg not found (Kdenlive ffmpegpath setting / PATH)");
    } else {
        b.detail = QStringLiteral("ffmpeg at %1 has no afftdn filter (needs ffmpeg built with libavfilter afftdn, 4.1+)").arg(b.program);
    }
    return b;
}

std::vector<Backend> detectBackends()
{
    return {detectDeepFilterNet(), detectRnNoise(), detectAfftdn()};
}

QJsonArray backendsJson(const std::vector<Backend> &backends)
{
    QJsonArray array;
    for (const Backend &b : backends) {
        QJsonObject entry;
        entry.insert(QStringLiteral("backend"), b.id);
        entry.insert(QStringLiteral("available"), b.available);
        entry.insert(QStringLiteral("is_ai"), b.isAi);
        entry.insert(QStringLiteral("kind"), b.isAi ? QStringLiteral("ai") : QStringLiteral("fallback"));
        if (!b.variant.isEmpty()) {
            entry.insert(QStringLiteral("variant"), b.variant);
        }
        entry.insert(QStringLiteral("detail"), b.detail);
        array.append(entry);
    }
    return array;
}

QString noBackendMessage()
{
    return QStringLiteral("No denoise backend is available, so nothing was processed. Options: (1) DeepFilterNet: pip install deepfilternet "
                          "(deepFilter CLI) or build the deep-filter Rust CLI; (2) RNNoise: build rnnoise_demo, or use ffmpeg arnndn with a .rnnn "
                          "model passed as \"model\" / MCPLIVE_RNNOISE_MODEL; (3) the non-AI fallback needs ffmpeg with the afftdn filter. "
                          "Call ai_denoise action \"backends\" to see what was detected.");
}

// Strength (0..1) -> native backend parameters. Kept in one place so
// start/result can report exactly what will/did run.
struct StrengthMap {
    double attenLimDb = -1; // DeepFilterNet; -1 = unlimited (omit flag)
    double nrDb = 0; // afftdn noise_reduction
    double nfDb = 0; // afftdn noise_floor
    QString mode; // human/machine description of the mapping used
};

StrengthMap mapStrength(const Backend &backend, double strength)
{
    StrengthMap map;
    if (backend.id == QLatin1String("deepfilternet")) {
        // Attenuation limit: gentler strength caps suppression harder.
        map.attenLimDb = strength >= 0.999 ? -1 : std::round(4.0 + strength * 32.0);
        map.mode = QStringLiteral("attenuation_limit");
    } else if (backend.id == QLatin1String("ffmpeg-afftdn")) {
        map.nrDb = 3.0 + strength * 27.0; // 3..30 dB (afftdn nr range 0.01..97)
        map.nfDb = -50.0 + strength * 15.0; // -50..-35 dB (nf range -80..-20)
        map.mode = QStringLiteral("afftdn_nr_nf");
    } else if (backend.variant == QLatin1String("arnndn")) {
        map.mode = QStringLiteral("arnndn_mix"); // native mix = strength
    } else {
        map.mode = QStringLiteral("wet_mix_approximation"); // rnnoise_demo has no knob
    }
    return map;
}

// Wet proportion actually blended in the final stage.
double effectiveMix(const Backend &backend, double strength, double mix)
{
    if (backend.id == QLatin1String("rnnoise") && backend.variant == QLatin1String("rnnoise_demo")) {
        return mix * strength;
    }
    return mix;
}

// ------------------------------------------------------------------ job

struct Job {
    QString id;
    QString state = QStringLiteral("queued"); // queued|probing|extracting|denoising|finalizing|done|error|cancelled
    Backend backend;
    QString model; // model actually used (may be empty = backend default)
    double strength = 0.7;
    double mix = 1.0;
    QString sourcePath;
    QString sourceBinId;
    QString outputPath;
    bool addToBin = true;
    bool fallbackUsed = false;
    Fps fps;
    int channels = 2; // channels of dry/wet/output (rnnoise_demo forces 1)
    int sourceChannels = 0; // 0 = probe could not tell
    double sourceDurationSeconds = -1;
    double outputDurationSeconds = -1;
    QString newBinId; // bin:<uuid> of the created clip, when added
    bool addedToBin = false;
    bool undoable = false;
    QStringList warnings;
    double progress = 0;
    QString error;
    QString logTail;
    std::shared_ptr<QTemporaryDir> tmp;
    QProcess *process = nullptr;
    QTimer *timer = nullptr;
    QString stagingPath; // finalize writes here; moved to outputPath only if still absent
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

QJsonObject resultJson(const Job &job)
{
    const StrengthMap map = mapStrength(job.backend, job.strength);
    QJsonObject out;
    out.insert(QStringLiteral("job_id"), job.id);
    out.insert(QStringLiteral("state"), job.state);
    out.insert(QStringLiteral("backend"), job.backend.id);
    out.insert(QStringLiteral("variant"), job.backend.variant);
    out.insert(QStringLiteral("is_ai"), job.backend.isAi);
    out.insert(QStringLiteral("fallback_used"), job.fallbackUsed);
    out.insert(QStringLiteral("model"), job.model.isEmpty() ? QJsonValue() : QJsonValue(job.model));
    out.insert(QStringLiteral("source"), job.sourcePath);
    if (!job.sourceBinId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.sourceBinId);
    }
    out.insert(QStringLiteral("output_path"), job.outputPath);
    out.insert(QStringLiteral("strength"), job.strength);
    out.insert(QStringLiteral("mix"), job.mix);
    out.insert(QStringLiteral("effective_mix"), effectiveMix(job.backend, job.strength, job.mix));
    out.insert(QStringLiteral("strength_mode"), map.mode);
    if (job.backend.id == QLatin1String("deepfilternet")) {
        out.insert(QStringLiteral("atten_lim_db"), map.attenLimDb < 0 ? QJsonValue() : QJsonValue(map.attenLimDb));
    }
    if (job.backend.id == QLatin1String("ffmpeg-afftdn")) {
        out.insert(QStringLiteral("nr_db"), map.nrDb);
        out.insert(QStringLiteral("nf_db"), map.nfDb);
    }
    out.insert(QStringLiteral("sample_rate"), kSampleRate);
    out.insert(QStringLiteral("channels"), job.channels);
    if (job.sourceChannels > 0) {
        out.insert(QStringLiteral("source_channels"), job.sourceChannels);
    }
    out.insert(QStringLiteral("fps"), job.fps.json());
    const double duration = job.outputDurationSeconds >= 0 ? job.outputDurationSeconds : job.sourceDurationSeconds;
    if (duration >= 0) {
        const int durationFrames = job.fps.frames(duration);
        out.insert(QStringLiteral("duration_seconds"), duration);
        out.insert(QStringLiteral("duration_frames"), durationFrames);
        out.insert(QStringLiteral("start_frame"), 0);
        out.insert(QStringLiteral("end_frame"), durationFrames);
    }
    if (QFileInfo::exists(job.outputPath)) {
        out.insert(QStringLiteral("size_bytes"), static_cast<qint64>(QFileInfo(job.outputPath).size()));
    }
    out.insert(QStringLiteral("added_to_bin"), job.addedToBin);
    out.insert(QStringLiteral("new_bin_id"), job.newBinId.isEmpty() ? QJsonValue() : QJsonValue(job.newBinId));
    out.insert(QStringLiteral("undoable"), job.undoable);
    if (!job.warnings.isEmpty()) {
        out.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(job.warnings));
    }
    return out;
}

// ------------------------------------------------------- JobRegistry mirror
// Same contract as transcribe/render: the generic registry mints the
// job_id, local state stays authoritative, `jobs cancel` kills the real
// process via the registry cancel callback (marshalled to GUI thread).

void mirrorProgress(const std::shared_ptr<Job> &job, const QString &message)
{
    JobRegistry::instance().updateProgress(job->id, job->progress, message);
}

void requestCancel(const std::shared_ptr<Job> &job); // defined after finishJob

void finishJob(const std::shared_ptr<Job> &job, const QString &state, const QString &error = QString())
{
    if (job->state == QLatin1String("done") || job->state == QLatin1String("error") || job->state == QLatin1String("cancelled")) {
        return; // terminal is final (cancel race)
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
    // outputPath is never written directly (finalize stages in the
    // job temp dir and moves only into an absent target), so an
    // error/cancel here must not delete whatever sits at outputPath:
    // it may be another job's result or a file the user created
    // while this job ran (onda 3 a07).
    auto &registry = JobRegistry::instance();
    if (state == QLatin1String("done")) {
        QJsonObject result = resultJson(*job);
        result.insert(QStringLiteral("hint"), QStringLiteral("Full result via ai_denoise action \"result\" with this job_id."));
        registry.complete(job->id, result, QStringLiteral("denoise done (%1)").arg(job->backend.id));
    } else if (state == QLatin1String("error")) {
        QJsonObject result;
        result.insert(QStringLiteral("backend"), job->backend.id);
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

// Add the finished WAV to the bin as a new clip, one undo step. Runs on
// the GUI thread (process finished handler). Failure here does not fail
// the job: the file exists and is reported, with a warning.
void addResultToBin(const std::shared_ptr<Job> &job)
{
    if (!job->addToBin) {
        return;
    }
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    KdenliveDoc *doc = pCore ? pCore->currentDoc() : nullptr;
    if (!model || !doc) {
        job->warnings.append(QStringLiteral("Project was closed before the job finished, so the denoised file was not added to the bin. "
                                            "Import output_path with bin_import."));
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
        job->warnings.append(QStringLiteral("Output file was already in the bin; no duplicate clip was created."));
        return;
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    // "-1" is the bin root folder id (same convention as bin_import).
    const QString binId = ClipCreator::createClipFromFile(job->outputPath, QStringLiteral("-1"), model, undo, redo);
    if (binId.isEmpty() || binId == QLatin1String("-1")) {
        job->warnings.append(QStringLiteral("Denoised file was written but bin clip creation failed; import output_path with bin_import."));
        return;
    }
    pCore->pushUndo(undo, redo, QStringLiteral("AI denoise (%1)").arg(job->backend.id));
    doc->setModified(true);
    job->addedToBin = true;
    job->undoable = true;
    auto clip = model->getClipByBinID(binId);
    const QString controlUuid = clip ? normalizeUuidString(clip->getControlUuid()) : QString();
    job->newBinId = QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? binId : controlUuid));
}

// ------------------------------------------------------------ job chain
// ffprobe -> ffmpeg extract (48 kHz WAV) -> denoiser -> ffmpeg
// mix/finalize -> new bin clip (undo). Every stage is a QProcess on the
// GUI thread, like transcribe; nothing blocks.

void runStep(const std::shared_ptr<Job> &job, const QString &stage, double progress, const QString &program, const QStringList &arguments,
             int timeoutMs, const std::function<void(int, QProcess::ExitStatus, const QString &)> &onFinished)
{
    if (job->state == QLatin1String("cancelled") || job->state == QLatin1String("done")
        || job->state == QLatin1String("error")) {
        return; // never chain a new stage into a terminal job
    }
    job->state = stage;
    job->progress = progress;
    mirrorProgress(job, QStringLiteral("denoising (%1, %2)").arg(job->backend.id, stage));
    // Retire the previous stage's objects instead of leaking them by
    // pointer overwrite (its timer was stopped on finished, but the
    // QProcess/QTimer themselves lived for the whole session).
    if (job->timer) {
        job->timer->stop();
        job->timer->deleteLater();
        job->timer = nullptr;
    }
    if (job->process) {
        job->process->deleteLater();
        job->process = nullptr;
    }
    auto *process = new QProcess();
    job->process = process;
    process->setProcessChannelMode(QProcess::MergedChannels);
    auto captured = std::make_shared<QString>();
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [job, process, captured]() {
        if (job->process != process) {
            return;
        }
        const QString chunk = QString::fromUtf8(process->readAllStandardOutput());
        *captured += chunk;
        if (captured->size() > 65536) {
            captured->truncate(65536);
        }
        appendLog(*job, chunk);
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [job, process, captured, onFinished](int exitCode, QProcess::ExitStatus status) {
                         if (job->process != process || job->state == QLatin1String("cancelled")
                             || job->state == QLatin1String("done")
                             || job->state == QLatin1String("error")) {
                             return;
                         }
                         if (job->timer) {
                             job->timer->stop();
                         }
                         onFinished(exitCode, status, *captured);
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job, process, stage](QProcess::ProcessError error) {
        if (job->process == process && error == QProcess::FailedToStart && job->state != QLatin1String("cancelled")
            && job->state != QLatin1String("done") && job->state != QLatin1String("error")) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Failed to start %1 process for ai_denoise. Check the backend install (ai_denoise action \"backends\"). Log: %2")
                          .arg(stage, job->logTail.right(500)));
        }
    });
    auto *timer = new QTimer();
    job->timer = timer;
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [job, process, stage]() {
        if (job->process != process) {
            return;
        }
        process->kill();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("ai_denoise %1 stage timed out and was killed. Try a shorter clip or a lighter backend. Log tail: %2")
                      .arg(stage, job->logTail.right(500)));
    });
    timer->start(timeoutMs);
    process->setProcessEnvironment(scrubbedChildEnvironment());
    process->start(program, arguments);
    process->closeWriteChannel();
}

bool stepFailed(const std::shared_ptr<Job> &job, const QString &stage, int exitCode, QProcess::ExitStatus status, const QString &expectedFile)
{
    if (status == QProcess::CrashExit || exitCode != 0 || (!expectedFile.isEmpty() && !QFileInfo::exists(expectedFile))) {
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("ai_denoise %1 stage failed (exit %2%3). Log tail: %4")
                      .arg(stage)
                      .arg(exitCode)
                      .arg(expectedFile.isEmpty() ? QString() : QStringLiteral(", expected output %1").arg(expectedFile))
                      .arg(job->logTail.right(800)));
        return true;
    }
    return false;
}

void finalizeStep(const std::shared_ptr<Job> &job, const QString &dryPath, const QString &wetPath)
{
    const double wet = effectiveMix(job->backend, job->strength, job->mix);
    QStringList arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y")};
    if (wet >= 0.999) {
        arguments += {QStringLiteral("-i"), wetPath};
    } else {
        // Dry/wet blend. rnnoise_demo output lags ~20 ms (two 10 ms
        // frames of lookahead), so delay the dry side to match before
        // mixing; DeepFilterNet runs with delay compensation and
        // afftdn/arnndn are sample-aligned enough for a blend.
        const int dryDelayMs = job->backend.variant == QLatin1String("rnnoise_demo") ? 20 : 0;
        QStringList delays;
        for (int i = 0; i < job->channels; ++i) {
            delays.append(QString::number(dryDelayMs));
        }
        QString graph = QStringLiteral("[0:a]adelay=%1[dry];[dry][1:a]amix=inputs=2:weights=%2 %3:normalize=0:duration=first:"
                                       "dropout_transition=0[mix]")
                            .arg(delays.join(QLatin1Char('|')))
                            .arg(1.0 - wet, 0, 'f', 4)
                            .arg(wet, 0, 'f', 4);
        if (dryDelayMs > 0 && job->sourceDurationSeconds > 0) {
            // The dry delay would otherwise stretch the blend by 20 ms.
            graph += QStringLiteral(";[mix]atrim=end=%1[out]").arg(job->sourceDurationSeconds, 0, 'f', 3);
        } else {
            graph += QStringLiteral(";[mix]anull[out]");
        }
        arguments += {QStringLiteral("-i"), dryPath, QStringLiteral("-i"), wetPath, QStringLiteral("-filter_complex"), graph,
                      QStringLiteral("-map"), QStringLiteral("[out]")};
    }
    job->stagingPath = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("final.wav"));
    arguments += {QStringLiteral("-ar"), QString::number(kSampleRate), QStringLiteral("-ac"), QString::number(job->channels),
                  QStringLiteral("-c:a"), QStringLiteral("pcm_s16le"), job->stagingPath};
    if (wet >= 0.999 && job->backend.variant == QLatin1String("rnnoise_demo")) {
        job->warnings.append(QStringLiteral("rnnoise_demo output lags the source by ~20 ms (model lookahead); use mix < 1 for a "
                                            "delay-compensated blend, or nudge the clip by 20 ms on the timeline."));
    }
    runStep(job, QStringLiteral("finalizing"), 0.9, ffmpegProgram(), arguments, kFinalizeTimeoutMs,
            [job](int exitCode, QProcess::ExitStatus status, const QString &) {
                if (stepFailed(job, QStringLiteral("finalizing"), exitCode, status, job->stagingPath)) {
                    return;
                }
                // ai_denoise never overwrites: re-check at move time,
                // not only at start. A file that appeared meanwhile
                // (concurrent job with the same output_path, user
                // export) wins; ours stays in staging for recovery.
                if (QFileInfo::exists(job->outputPath)) {
                    finishJob(job, QStringLiteral("error"),
                              QStringLiteral("Output file %1 appeared while the job ran and ai_denoise never overwrites, so it was left "
                                             "untouched. The denoised audio is at %2 until this session ends; move it manually or rerun "
                                             "with another output_path.")
                                  .arg(job->outputPath, job->stagingPath));
                    return;
                }
                bool moved = QFile::rename(job->stagingPath, job->outputPath);
                if (!moved && QFile::copy(job->stagingPath, job->outputPath)) {
                    QFile::remove(job->stagingPath); // best effort; copy is the result
                    moved = true;
                }
                if (!moved) {
                    // A failed copy may have left a partial target we
                    // created ourselves (target was absent above).
                    QFile::remove(job->outputPath);
                    finishJob(job, QStringLiteral("error"),
                              QStringLiteral("Could not move denoised audio to %1 (disk full or not writable?). It is at %2 until this "
                                             "session ends.")
                                  .arg(job->outputPath, job->stagingPath));
                    return;
                }
                job->outputDurationSeconds = wavDurationSeconds(job->outputPath);
                addResultToBin(job);
                finishJob(job, QStringLiteral("done"));
            });
}

void denoiseStep(const std::shared_ptr<Job> &job, const QString &dryPath)
{
    const QString tmpDir = job->tmp->path();
    const QString wetPath = QDir(tmpDir).absoluteFilePath(QStringLiteral("wet.wav"));
    const StrengthMap map = mapStrength(job->backend, job->strength);
    const QString ffmpeg = ffmpegProgram();

    if (job->backend.id == QLatin1String("deepfilternet")) {
        const QString outDir = QDir(tmpDir).absoluteFilePath(QStringLiteral("df-out"));
        QDir().mkpath(outDir);
        QStringList arguments;
        if (job->backend.variant == QLatin1String("deep-filter")) {
            arguments = {QStringLiteral("-D"), QStringLiteral("-o"), outDir};
            if (map.attenLimDb >= 0) {
                arguments += {QStringLiteral("-a"), QString::number(map.attenLimDb, 'f', 1)};
            }
            if (!job->model.isEmpty()) {
                arguments += {QStringLiteral("-m"), job->model};
            }
        } else { // deepFilter (Python)
            arguments = {QStringLiteral("--compensate-delay"), QStringLiteral("-o"), outDir};
            if (map.attenLimDb >= 0) {
                arguments += {QStringLiteral("-a"), QString::number(int(map.attenLimDb))};
            }
            if (!job->model.isEmpty()) {
                arguments += {QStringLiteral("--model-base-dir"), job->model};
            }
        }
        arguments.append(dryPath);
        runStep(job, QStringLiteral("denoising"), 0.45, job->backend.program, arguments, kDenoiseTimeoutMs,
                [job, dryPath, outDir](int exitCode, QProcess::ExitStatus status, const QString &) {
                    if (stepFailed(job, QStringLiteral("denoising"), exitCode, status, QString())) {
                        return;
                    }
                    // Output name carries a model suffix (Python) or not
                    // (Rust); take the WAV the tool actually produced.
                    const QStringList produced = QDir(outDir).entryList({QStringLiteral("*.wav")}, QDir::Files, QDir::Name);
                    if (produced.isEmpty()) {
                        finishJob(job, QStringLiteral("error"),
                                  QStringLiteral("DeepFilterNet exited cleanly but produced no WAV in %1. Log tail: %2")
                                      .arg(outDir, job->logTail.right(800)));
                        return;
                    }
                    finalizeStep(job, dryPath, QDir(outDir).absoluteFilePath(produced.first()));
                });
        return;
    }

    if (job->backend.variant == QLatin1String("rnnoise_demo")) {
        const QString rawIn = QDir(tmpDir).absoluteFilePath(QStringLiteral("dry.raw"));
        const QString rawOut = QDir(tmpDir).absoluteFilePath(QStringLiteral("wet.raw"));
        runStep(job, QStringLiteral("denoising"), 0.45, ffmpeg,
                {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"), QStringLiteral("-i"), dryPath,
                 QStringLiteral("-ac"), QStringLiteral("1"), QStringLiteral("-ar"), QString::number(kSampleRate), QStringLiteral("-f"),
                 QStringLiteral("s16le"), rawIn},
                kExtractTimeoutMs, [job, dryPath, rawIn, rawOut, wetPath, ffmpeg](int exitCode, QProcess::ExitStatus status, const QString &) {
                    if (stepFailed(job, QStringLiteral("denoising"), exitCode, status, rawIn)) {
                        return;
                    }
                    runStep(job, QStringLiteral("denoising"), 0.6, job->backend.program, {rawIn, rawOut}, kDenoiseTimeoutMs,
                            [job, dryPath, rawOut, wetPath, ffmpeg](int exitCode2, QProcess::ExitStatus status2, const QString &) {
                                if (stepFailed(job, QStringLiteral("denoising"), exitCode2, status2, rawOut)) {
                                    return;
                                }
                                runStep(job, QStringLiteral("denoising"), 0.8, ffmpeg,
                                        {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"), QStringLiteral("-f"),
                                         QStringLiteral("s16le"), QStringLiteral("-ar"), QString::number(kSampleRate), QStringLiteral("-ac"),
                                         QStringLiteral("1"), QStringLiteral("-i"), rawOut, QStringLiteral("-c:a"), QStringLiteral("pcm_s16le"),
                                         wetPath},
                                        kExtractTimeoutMs,
                                        [job, dryPath, wetPath](int exitCode3, QProcess::ExitStatus status3, const QString &) {
                                            if (stepFailed(job, QStringLiteral("denoising"), exitCode3, status3, wetPath)) {
                                                return;
                                            }
                                            finalizeStep(job, dryPath, wetPath);
                                        });
                            });
                });
        return;
    }

    // ffmpeg filter backends: arnndn (AI, needs model) / afftdn (fallback)
    QString filter;
    if (job->backend.variant == QLatin1String("arnndn")) {
        filter = QStringLiteral("arnndn=m=%1:mix=%2").arg(escapeFilterValue(job->model)).arg(job->strength, 0, 'f', 3);
    } else {
        filter = QStringLiteral("afftdn=nr=%1:nf=%2:tn=1").arg(map.nrDb, 0, 'f', 2).arg(map.nfDb, 0, 'f', 2);
    }
    runStep(job, QStringLiteral("denoising"), 0.45, ffmpeg,
            {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"), QStringLiteral("-i"), dryPath,
             QStringLiteral("-af"), filter, QStringLiteral("-c:a"), QStringLiteral("pcm_s16le"), wetPath},
            kDenoiseTimeoutMs, [job, dryPath, wetPath](int exitCode, QProcess::ExitStatus status, const QString &) {
                if (stepFailed(job, QStringLiteral("denoising"), exitCode, status, wetPath)) {
                    return;
                }
                finalizeStep(job, dryPath, wetPath);
            });
}

void extractStep(const std::shared_ptr<Job> &job)
{
    const QString dryPath = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("dry.wav"));
    runStep(job, QStringLiteral("extracting"), 0.2, ffmpegProgram(),
            {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y"), QStringLiteral("-i"), job->sourcePath,
             QStringLiteral("-vn"), QStringLiteral("-ac"), QString::number(job->channels), QStringLiteral("-ar"),
             QString::number(kSampleRate), QStringLiteral("-c:a"), QStringLiteral("pcm_s16le"), dryPath},
            kExtractTimeoutMs, [job, dryPath](int exitCode, QProcess::ExitStatus status, const QString &) {
                if (stepFailed(job, QStringLiteral("extracting"), exitCode, status, dryPath)) {
                    return;
                }
                denoiseStep(job, dryPath);
            });
}

void probeStep(const std::shared_ptr<Job> &job)
{
    const QString ffprobe = ffprobeProgram();
    if (ffprobe.isEmpty()) {
        job->channels = job->backend.variant == QLatin1String("rnnoise_demo") ? 1 : 2;
        job->warnings.append(QStringLiteral("ffprobe not found; channel count assumed (%1) and duration taken from the output WAV.")
                                 .arg(job->channels));
        extractStep(job);
        return;
    }
    runStep(job, QStringLiteral("probing"), 0.05, ffprobe,
            {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-select_streams"), QStringLiteral("a:0"),
             QStringLiteral("-show_entries"), QStringLiteral("stream=channels"), QStringLiteral("-show_entries"),
             QStringLiteral("format=duration"), QStringLiteral("-of"), QStringLiteral("json"), job->sourcePath},
            kProbeTimeoutMs, [job](int exitCode, QProcess::ExitStatus status, const QString &captured) {
                if (status == QProcess::CrashExit || exitCode != 0) {
                    finishJob(job, QStringLiteral("error"),
                              QStringLiteral("ffprobe could not read %1 (exit %2). Verify the file with media_probe and retry. Log tail: %3")
                                  .arg(job->sourcePath)
                                  .arg(exitCode)
                                  .arg(job->logTail.right(500)));
                    return;
                }
                const QJsonObject root = QJsonDocument::fromJson(captured.toUtf8()).object();
                const QJsonArray streams = root.value(QStringLiteral("streams")).toArray();
                if (streams.isEmpty()) {
                    finishJob(job, QStringLiteral("error"),
                              QStringLiteral("%1 has no audio stream to denoise. Pick a clip with audio (media_probe shows streams).")
                                  .arg(job->sourcePath));
                    return;
                }
                job->sourceChannels = streams.first().toObject().value(QStringLiteral("channels")).toInt(0);
                job->sourceDurationSeconds = root.value(QStringLiteral("format")).toObject().value(QStringLiteral("duration")).toString().toDouble();
                if (job->sourceDurationSeconds <= 0) {
                    job->sourceDurationSeconds = -1;
                }
                const int wanted = job->sourceChannels > 0 ? job->sourceChannels : 2;
                job->channels = job->backend.variant == QLatin1String("rnnoise_demo") ? 1 : qBound(1, wanted, 2);
                if (job->channels < wanted) {
                    job->warnings.append(QStringLiteral("Source has %1 channels; output is %2 channel(s) (%3).")
                                             .arg(wanted)
                                             .arg(job->channels)
                                             .arg(job->backend.variant == QLatin1String("rnnoise_demo")
                                                      ? QStringLiteral("rnnoise_demo is mono-only")
                                                      : QStringLiteral("downmixed to stereo")));
                }
                extractStep(job);
            });
}

// ---------------------------------------------------------------- actions

bool unitInterval(const QJsonObject &args, const QString &key, double fallback, double &value, ToolResult &error)
{
    value = fallback;
    if (!args.contains(key)) {
        return true;
    }
    const QJsonValue raw = args.value(key);
    if (!raw.isDouble()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be a number between 0 and 1.").arg(key));
        return false;
    }
    value = raw.toDouble();
    if (!std::isfinite(value) || value < 0.0 || value > 1.0) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be between 0 and 1 (got %2).").arg(key).arg(value));
        return false;
    }
    return true;
}

// Default output: <source-base>-denoised-<backend>.wav beside the
// source, uniquified (-1, -2, ...) -- ai_denoise never overwrites.
QString defaultOutputPath(const QString &sourcePath, const QString &backendId)
{
    const QFileInfo info(sourcePath);
    const QString base = info.completeBaseName() + QStringLiteral("-denoised-") + backendId;
    QString candidate = info.dir().absoluteFilePath(base + QStringLiteral(".wav"));
    for (int i = 1; QFileInfo::exists(candidate) && i < 1000; ++i) {
        candidate = info.dir().absoluteFilePath(base + QStringLiteral("-%1.wav").arg(i));
    }
    // Exhausted: never hand back an existing file to overwrite.
    return QFileInfo::exists(candidate) ? QString() : candidate;
}

ToolResult startJob(const QJsonObject &args)
{
    const Source source = resolveSource(args);
    if (!source.ok) {
        return source.error;
    }
    double strength = 0.7;
    double mix = 1.0;
    ToolResult error;
    if (!unitInterval(args, QStringLiteral("strength"), 0.7, strength, error)
        || !unitInterval(args, QStringLiteral("mix"), 1.0, mix, error)) {
        return error;
    }
    const QString wantedBackend = args.value(QStringLiteral("backend")).toString().trimmed();
    const QString modelArg = args.value(QStringLiteral("model")).toString().trimmed();
    const bool addToBin = args.value(QStringLiteral("add_to_bin")).toBool(true);
    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool(false);

    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_denoise"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_denoise"));
    }
    const std::vector<Backend> backends = detectBackends();
    if (dryRun) {
        bool available = false;
        for (const Backend &b : backends) {
            available = available
                        || (b.available && (wantedBackend.isEmpty() || wantedBackend == QLatin1String("auto") || b.id == wantedBackend));
        }
        QJsonObject extra;
        extra.insert(QStringLiteral("strength"), strength);
        extra.insert(QStringLiteral("source"), source.path);
        return AiContract::dryPlan(QStringLiteral("ai_denoise"),
                                   wantedBackend == QLatin1String("auto") ? QString() : wantedBackend, available,
                                   backendsJson(backends), extra);
    }
    Backend chosen;
    bool haveChosen = false;
    if (wantedBackend.isEmpty() || wantedBackend == QLatin1String("auto")) {
        if (!modelArg.isEmpty()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"model\" only applies to an explicit backend; pass backend \"deepfilternet\" or \"rnnoise\" with it, "
                                             "or omit model to autodetect."));
        }
        for (const Backend &b : backends) { // deepfilternet > rnnoise > afftdn fallback
            if (b.available) {
                chosen = b;
                haveChosen = true;
                break;
            }
        }
        if (!haveChosen) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"), noBackendMessage(), extra);
        }
    } else {
        for (const Backend &b : backends) {
            if (b.id == wantedBackend) {
                chosen = b;
                haveChosen = true;
                break;
            }
        }
        if (!haveChosen) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Unknown backend \"%1\". Valid: auto, deepfilternet, rnnoise, ffmpeg-afftdn.").arg(wantedBackend));
        }
        // rnnoise can become available through an explicit .rnnn model
        // (ffmpeg arnndn) even when detection alone said unavailable.
        if (chosen.id == QLatin1String("rnnoise") && !modelArg.isEmpty() && ffmpegHasFilter(QStringLiteral("arnndn"))) {
            chosen.variant = QStringLiteral("arnndn");
            chosen.program = ffmpegProgram();
            chosen.available = true;
        }
        if (!chosen.available) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"),
                              QStringLiteral("Backend \"%1\" is not available: %2. %3 No other backend was substituted.")
                                  .arg(chosen.id, chosen.detail, noBackendMessage()),
                              extra);
        }
    }

    // Resolve/validate the model for the chosen backend.
    QString model = modelArg.isEmpty() ? chosen.model : modelArg;
    if (chosen.id == QLatin1String("ffmpeg-afftdn") && !modelArg.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Backend \"ffmpeg-afftdn\" is a classical FFT filter and takes no \"model\". Omit model, or pick an AI backend."));
    }
    if (chosen.variant == QLatin1String("rnnoise_demo") && !modelArg.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("rnnoise_demo uses its built-in model and cannot load \"%1\". Omit model to use rnnoise_demo, or install an "
                                         "ffmpeg with arnndn to run that .rnnn model.")
                              .arg(modelArg));
    }
    if (!model.isEmpty() && (chosen.variant == QLatin1String("arnndn") || chosen.variant == QLatin1String("deep-filter"))) {
        // Model is a file path for these variants (tar.gz / .rnnn).
        if (!QFileInfo::exists(model)) {
            return codedError(QStringLiteral("model_not_installed"),
                              QStringLiteral("Model file not found: %1. Pass an existing %2 path as \"model\"%3.")
                                  .arg(model,
                                       chosen.variant == QLatin1String("arnndn") ? QStringLiteral(".rnnn") : QStringLiteral("DeepFilterNet tar.gz"),
                                       chosen.variant == QLatin1String("arnndn") ? QStringLiteral(" or set MCPLIVE_RNNOISE_MODEL")
                                                                                 : QStringLiteral(" or set MCPLIVE_DEEPFILTER_MODEL")));
        }
        if (!pathAllowed(model, false)) {
            return codedError(QStringLiteral("path_not_allowed"),
                              QStringLiteral("Model path '%1' is outside the allowed roots for reading. Move it under an allowed root "
                                             "(MCPLIVE_MCP_ROOTS) and retry.")
                                  .arg(model));
        }
        model = QFileInfo(model).absoluteFilePath();
    }
    if (chosen.variant == QLatin1String("deepFilter") && !model.isEmpty() && QFileInfo::exists(model) && !pathAllowed(model, false)) {
        return codedError(QStringLiteral("path_not_allowed"),
                          QStringLiteral("Model path '%1' is outside the allowed roots for reading. Move it under an allowed root "
                                         "(MCPLIVE_MCP_ROOTS) and retry.")
                              .arg(model));
    }
    if (ffmpegProgram().isEmpty()) {
        return codedError(QStringLiteral("no_ffmpeg"),
                          QStringLiteral("ffmpeg was not found (Kdenlive ffmpegpath setting / PATH); ai_denoise needs it to extract/mix audio. "
                                         "Install ffmpeg or fix the setting, then retry."));
    }
    if (addToBin && (!pCore || !pCore->currentDoc() || !pCore->projectItemModel())) {
        return codedError(QStringLiteral("no_project"),
                          QStringLiteral("No project is open, so the denoised clip cannot be added to a bin. Open a project first, or pass "
                                         "\"add_to_bin\": false to only write the WAV file."));
    }

    QString outputPath = args.value(QStringLiteral("output_path")).toString().trimmed();
    if (outputPath.isEmpty()) {
        outputPath = defaultOutputPath(source.path, chosen.id);
        if (outputPath.isEmpty()) {
            return codedError(QStringLiteral("output_exists"),
                              QStringLiteral("Could not find a free auto-uniquified output name beside %1 (1000 denoised variants already "
                                             "exist) and ai_denoise never overwrites. Pass an explicit output_path.")
                                  .arg(source.path));
        }
    } else {
        if (!outputPath.endsWith(QLatin1String(".wav"), Qt::CaseInsensitive)) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"output_path\" must end in .wav (lossless 48 kHz PCM), got '%1'.").arg(outputPath));
        }
        outputPath = QFileInfo(outputPath).absoluteFilePath();
        if (QFileInfo::exists(outputPath)) {
            return codedError(QStringLiteral("output_exists"),
                              QStringLiteral("Output file already exists and ai_denoise never overwrites: %1. Pick another output_path, "
                                             "or omit it for an auto-uniquified name beside the source.")
                                  .arg(outputPath));
        }
        if (!QFileInfo(QFileInfo(outputPath).dir().absolutePath()).isDir()) {
            return codedError(QStringLiteral("not_found"),
                              QStringLiteral("Output directory does not exist: %1. Create it first or pick another output_path.")
                                  .arg(QFileInfo(outputPath).dir().absolutePath()));
        }
    }
    if (!pathAllowed(outputPath, true)) {
        return codedError(QStringLiteral("path_not_allowed"),
                          QStringLiteral("Output path '%1' is outside the allowed roots for writing. Use a path under an allowed root "
                                         "(MCPLIVE_MCP_ROOTS; default: working directory + home), e.g. via \"output_path\", and retry.")
                              .arg(outputPath));
    }

    const bool fallbackUsed = !chosen.isAi;
    if (dryRun) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("start"));
        out.insert(QStringLiteral("dry_run"), true);
        out.insert(QStringLiteral("would_run"), true);
        out.insert(QStringLiteral("backend"), chosen.id);
        out.insert(QStringLiteral("variant"), chosen.variant);
        out.insert(QStringLiteral("is_ai"), chosen.isAi);
        out.insert(QStringLiteral("fallback_used"), fallbackUsed);
        out.insert(QStringLiteral("model"), model.isEmpty() ? QJsonValue() : QJsonValue(model));
        out.insert(QStringLiteral("source"), source.path);
        out.insert(QStringLiteral("output_path"), outputPath);
        out.insert(QStringLiteral("strength"), strength);
        out.insert(QStringLiteral("mix"), mix);
        out.insert(QStringLiteral("effective_mix"), effectiveMix(chosen, strength, mix));
        out.insert(QStringLiteral("add_to_bin"), addToBin);
        return ToolResult::ok(out);
    }

    auto job = std::make_shared<Job>();
    job->backend = chosen;
    job->model = model;
    job->strength = strength;
    job->mix = mix;
    job->sourcePath = source.path;
    job->sourceBinId = source.binId;
    job->outputPath = outputPath;
    job->addToBin = addToBin;
    job->fallbackUsed = fallbackUsed;
    job->fps = projectFps();
    job->startedMs = QDateTime::currentMSecsSinceEpoch();
    job->tmp = std::make_shared<QTemporaryDir>();
    if (!job->tmp->isValid()) {
        return codedError(QStringLiteral("io_error"), QStringLiteral("Could not create a temporary directory for the denoise job."));
    }
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("backend"), job->backend.id);
        detail.insert(QStringLiteral("is_ai"), job->backend.isAi);
        detail.insert(QStringLiteral("source"), job->sourcePath);
        detail.insert(QStringLiteral("output_path"), job->outputPath);
        if (!job->sourceBinId.isEmpty()) {
            detail.insert(QStringLiteral("bin_id"), job->sourceBinId);
        }
        std::weak_ptr<Job> weak = job;
        QString capError;
        job->id = JobRegistry::instance().createCapped(QStringLiteral("ai_denoise"), detail, [weak]() {
            auto locked = weak.lock();
            if (!locked) {
                return;
            }
            if (QCoreApplication::instance() && QThread::currentThread() != QCoreApplication::instance()->thread()) {
                QMetaObject::invokeMethod(QCoreApplication::instance(), [locked]() { requestCancel(locked); }, Qt::QueuedConnection);
            } else {
                requestCancel(locked);
            }
        }, maxConcurrentDenoiseJobs(), capError);
        if (job->id.isEmpty()) {
            return codedError(QStringLiteral("too_many_jobs"), capError);
        }
    }
    jobs().insert(job->id, job);
    pruneJobs();
    probeStep(job);

    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("start"));
    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("state"), job->state);
    out.insert(QStringLiteral("backend"), job->backend.id);
    out.insert(QStringLiteral("variant"), job->backend.variant);
    out.insert(QStringLiteral("is_ai"), job->backend.isAi);
    out.insert(QStringLiteral("fallback_used"), job->fallbackUsed);
    out.insert(QStringLiteral("source"), job->sourcePath);
    if (!job->sourceBinId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job->sourceBinId);
    }
    out.insert(QStringLiteral("output_path"), job->outputPath);
    out.insert(QStringLiteral("strength"), job->strength);
    out.insert(QStringLiteral("mix"), job->mix);
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Poll ai_denoise action \"status\" with this job_id, then action \"result\" for the new bin clip id (one undo step) "
                              "and integer duration_frames at the project fps."));
    if (job->fallbackUsed) {
        out.insert(QStringLiteral("note"),
                   QStringLiteral("No AI denoise backend is installed, so the declared non-AI ffmpeg afftdn fallback is running. "
                                  "Install DeepFilterNet or RNNoise for AI suppression (ai_denoise action \"backends\")."));
    }
    return ToolResult::ok(out);
}

std::shared_ptr<Job> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (the job:<uuid> returned by ai_denoise action \"start\")."));
        return nullptr;
    }
    auto it = jobs().find(jobId);
    if (it == jobs().end()) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No ai_denoise job \"%1\" in this session (jobs are in-memory and pruned). Start a new one with "
                                          "ai_denoise action \"start\".")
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
    out.insert(QStringLiteral("is_ai"), job.backend.isAi);
    out.insert(QStringLiteral("fallback_used"), job.fallbackUsed);
    out.insert(QStringLiteral("source"), job.sourcePath);
    out.insert(QStringLiteral("output_path"), job.outputPath);
    out.insert(QStringLiteral("progress"), job.progress);
    out.insert(QStringLiteral("elapsed_seconds"),
               double((job.finishedMs > 0 ? job.finishedMs : QDateTime::currentMSecsSinceEpoch()) - job.startedMs) / 1000.0);
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    return out;
}

ToolResult aiDenoise(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        const std::vector<Backend> backends = detectBackends();
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("backends"), backendsJson(backends));
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        QString autoBackend;
        for (const Backend &b : backends) {
            if (b.available) {
                autoBackend = b.id;
                break;
            }
        }
        out.insert(QStringLiteral("auto_backend"), autoBackend.isEmpty() ? QJsonValue() : QJsonValue(autoBackend));
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Auto order: deepfilternet > rnnoise > ffmpeg-afftdn. ffmpeg-afftdn is a classical FFT filter, not AI; "
                                  "it only runs when no AI backend is available or when explicitly forced, and is always declared "
                                  "(is_ai=false, fallback_used=true)."));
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
        if (job->state == QLatin1String("error")) {
            return codedError(QStringLiteral("denoise_failed"), job->error, jobStatusJson(*job));
        }
        if (job->state == QLatin1String("cancelled")) {
            return codedError(QStringLiteral("cancelled"),
                              QStringLiteral("Job %1 was cancelled. Start a new denoise with ai_denoise action \"start\".").arg(job->id),
                              jobStatusJson(*job));
        }
        if (job->state != QLatin1String("done")) {
            return codedError(QStringLiteral("not_ready"),
                              QStringLiteral("Job %1 is still %2. Poll ai_denoise action \"status\" until state is \"done\", then call \"result\".")
                                  .arg(job->id, job->state),
                              jobStatusJson(*job));
        }
        QJsonObject out = resultJson(*job);
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Whole source file denoised (clip trim not applied); frames are integers at the project fps. "
                                  "The source clip/file was not modified; the new bin clip is one undo step when added_to_bin is true."));
        return ToolResult::ok(out);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_denoise action '%1'. Valid actions: start, status, result, cancel, backends.").arg(action));
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject unitProp(const QString &description)
{
    QJsonObject p = prop(QStringLiteral("number"), description);
    p.insert(QStringLiteral("minimum"), 0);
    p.insert(QStringLiteral("maximum"), 1);
    return p;
}

} // namespace

void registerAiDenoiseTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("backends: report detected denoise backends. start: begin async denoise of bin_id|path -> job_id. "
                                             "status/result/cancel: by job_id."));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("start"), QStringLiteral("status"), QStringLiteral("result"),
                                                     QStringLiteral("cancel"), QStringLiteral("backends")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("bin_id"), prop(QStringLiteral("string"), QStringLiteral("bin:<uuid> from bin_list. Mutually exclusive with path.")));
    properties.insert(QStringLiteral("path"),
                      prop(QStringLiteral("string"), QStringLiteral("Media file to denoise (inside allowed roots). Mutually exclusive with bin_id.")));
    QJsonObject backend = prop(QStringLiteral("string"),
                               QStringLiteral("auto (default): DeepFilterNet, else RNNoise, else the declared non-AI ffmpeg afftdn fallback. "
                                              "Forcing an unavailable backend errors with no_backend instead of substituting."));
    backend.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("auto"), QStringLiteral("deepfilternet"), QStringLiteral("rnnoise"),
                                                      QStringLiteral("ffmpeg-afftdn"), QStringLiteral("cloud")});
    properties.insert(QStringLiteral("backend"), backend);
    properties.insert(QStringLiteral("strength"),
                      unitProp(QStringLiteral("Suppression strength 0..1 (default 0.7). DeepFilterNet: attenuation limit 4..36 dB "
                                              "(1 = unlimited). afftdn: nr 3..30 dB, nf -50..-35 dB. arnndn: native mix. "
                                              "rnnoise_demo has no knob: strength scales the wet mix.")));
    properties.insert(QStringLiteral("mix"),
                      unitProp(QStringLiteral("Wet proportion 0..1 in the final dry/wet blend (default 1 = fully denoised; "
                                              "0.7 keeps some room tone).")));
    properties.insert(QStringLiteral("model"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Explicit backend only. DeepFilterNet: model tar.gz path (deep-filter) or model name/dir (deepFilter). "
                                          "RNNoise: .rnnn model path for ffmpeg arnndn. Env defaults: MCPLIVE_DEEPFILTER_MODEL / "
                                          "MCPLIVE_RNNOISE_MODEL.")));
    properties.insert(QStringLiteral("output_path"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Output .wav path inside the allowed roots; must not exist (never overwrites). "
                                          "Default: <source>-denoised-<backend>.wav beside the source, uniquified.")));
    properties.insert(QStringLiteral("add_to_bin"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Add the result to the bin as a new clip in one undo step (default true; needs an open project). "
                                          "false only writes the WAV file.")));
    properties.insert(QStringLiteral("dry_run"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Validate and report the plan (backend, output_path) without starting a job.")));
    properties.insert(QStringLiteral("allow_cloud"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Explicit opt-in for backend \"cloud\" (no cloud backend is configured for ai_denoise; without it cloud is refused).")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from ai_denoise start (status/result/cancel).")));

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    schema.insert(QStringLiteral("additionalProperties"), false);

    ToolDef def;
    def.name = QStringLiteral("ai_denoise");
    def.title = QStringLiteral("AI denoise audio");
    def.description = QStringLiteral("Speech noise suppression as an async job: start {bin_id|path, backend?, strength 0..1, mix 0..1, model?, "
                                     "output_path?, add_to_bin?} -> job_id, poll status, fetch result (new_bin_id, integer duration_frames at project fps). "
                                     "AI backends: DeepFilterNet (deep-filter/deepFilter CLI) and RNNoise (rnnoise_demo / ffmpeg arnndn + .rnnn model); "
                                     "ffmpeg afftdn is a declared non-AI fallback (is_ai=false, fallback_used=true), never a silent substitute. "
                                     "Writes a new 48 kHz WAV (never overwrites, source untouched) and adds it to the bin as a new clip in one undo step. "
                                     "With no backend available it errors honestly with install steps.");
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_denoise"), args, error)) {
            auditLog(QStringLiteral("ai_denoise"), args, false);
            return error;
        }
        ToolResult result = aiDenoise(args);
        auditLog(QStringLiteral("ai_denoise"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
