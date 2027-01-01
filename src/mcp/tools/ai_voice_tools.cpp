/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/ai_voice_tools.h"

#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "kdenlivesettings.h"
#include "mcp/ids.h"
#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "profiles/profilemodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "undohelper.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QModelIndex>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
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
#include <QUrl>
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

constexpr int kMaxTextChars = 20000;
constexpr int kMaxSegmentChars = 2000;
constexpr int kMaxSegments = 200;
constexpr int kMaxVoicesListed = 500;
constexpr int kMaxJobsKept = 32;
constexpr int kSynthTimeoutMs = 900000; // per segment: Coqui/XTTS first load is slow
constexpr int kMixTimeoutMs = 300000;
constexpr int kCloudTimeoutMs = 300000;
constexpr int kApplyWaitMs = 30000; // bin clip loading before insertion
constexpr qint64 kMaxCloudAudioBytes = 100 * 1024 * 1024;
const QString kXttsModel = QStringLiteral("tts_models/multilingual/multi-dataset/xtts_v2");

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

bool validToken(const QString &value, const QString &pattern)
{
    return QRegularExpression(pattern).match(value).hasMatch();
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
    qint64 frameToMs(int frame) const { return qint64(std::llround(double(frame) * 1000.0 / value())); }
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

// Duration of a RIFF/WAVE file from its fmt/data chunks; -1 when the
// header does not say (streaming sizes, RF64, truncated). Only used
// for reporting and frame conversion, never for placement decisions.
double wavDurationSeconds(const QString &path, int *sampleRate = nullptr)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return -1;
    }
    const QByteArray header = file.read(12);
    if (header.size() < 12 || !header.startsWith("RIFF") || header.mid(8, 4) != "WAVE") {
        return -1;
    }
    auto u32le = [](const QByteArray &bytes, int offset) -> quint32 {
        return quint32(quint8(bytes.at(offset))) | (quint32(quint8(bytes.at(offset + 1))) << 8)
            | (quint32(quint8(bytes.at(offset + 2))) << 16) | (quint32(quint8(bytes.at(offset + 3))) << 24);
    };
    quint32 byteRate = 0;
    while (!file.atEnd()) {
        const QByteArray chunk = file.read(8);
        if (chunk.size() < 8) {
            break;
        }
        const quint32 chunkSize = u32le(chunk, 4);
        if (chunk.startsWith("fmt ")) {
            const QByteArray fmt = file.read(qMin<quint32>(chunkSize, 64));
            if (fmt.size() >= 16) {
                byteRate = u32le(fmt, 8);
                if (sampleRate) {
                    *sampleRate = int(u32le(fmt, 4));
                }
            }
            if (chunkSize > quint32(fmt.size())) {
                file.seek(file.pos() + (chunkSize - quint32(fmt.size())));
            }
        } else if (chunk.startsWith("data")) {
            if (byteRate == 0 || chunkSize == 0xFFFFFFFFu) {
                return -1;
            }
            return double(chunkSize) / double(byteRate);
        } else {
            file.seek(file.pos() + chunkSize);
        }
        if (chunkSize % 2 == 1) {
            file.seek(file.pos() + 1); // RIFF chunks are word-aligned
        }
    }
    return -1;
}

bool looksLikeWav(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QByteArray header = file.read(12);
    return header.size() == 12 && header.startsWith("RIFF") && header.mid(8, 4) == "WAVE" && QFileInfo(path).size() > 44;
}

// ------------------------------------------------------------- backends
//
// Detection is real and cheap: PATH lookup plus voice/model files on
// disk (espeak-ng --voices is the one subprocess, a fast C binary run
// with a hard timeout and cached). A backend is "available" when its
// program exists; whether a specific voice/model resolves is checked
// per start call, because Piper voices and Coqui models are files the
// user may point at explicitly.

struct PiperVoice {
    QString id; // e.g. pt_BR-faber-medium
    QString path; // .onnx file
    QString languageCode; // from the .onnx.json sidecar, may be empty
    int sampleRate = 0;
    int numSpeakers = 1;
};

QStringList piperVoiceDirs()
{
    QStringList dirs;
    const QString env = QString::fromUtf8(qgetenv("MCPLIVE_PIPER_VOICES"));
    if (!env.isEmpty()) {
        dirs += env.split(QDir::listSeparator(), Qt::SkipEmptyParts);
    }
    const QString generic = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (!generic.isEmpty()) {
        dirs << generic + QStringLiteral("/piper/voices") << generic + QStringLiteral("/piper");
    }
    dirs << QDir::homePath() + QStringLiteral("/.local/share/piper/voices")
         << QStringLiteral("/usr/share/piper/voices") << QStringLiteral("/usr/local/share/piper/voices");
    dirs.removeDuplicates();
    return dirs;
}

std::vector<PiperVoice> piperVoices()
{
    std::vector<PiperVoice> voices;
    QStringList seen;
    for (const QString &dirPath : piperVoiceDirs()) {
        const QDir dir(dirPath);
        if (!dir.exists()) {
            continue;
        }
        const QFileInfoList entries = dir.entryInfoList({QStringLiteral("*.onnx")}, QDir::Files, QDir::Name);
        for (const QFileInfo &entry : entries) {
            PiperVoice voice;
            voice.id = entry.completeBaseName();
            voice.path = entry.absoluteFilePath();
            if (seen.contains(voice.path)) {
                continue;
            }
            seen.append(voice.path);
            // Sidecar config: {"audio":{"sample_rate":22050},
            // "language":{"code":"pt_BR",...},"num_speakers":1,...}
            QFile config(voice.path + QStringLiteral(".json"));
            if (config.open(QIODevice::ReadOnly)) {
                const QJsonObject root = QJsonDocument::fromJson(config.readAll()).object();
                voice.sampleRate = root.value(QStringLiteral("audio")).toObject().value(QStringLiteral("sample_rate")).toInt(0);
                voice.languageCode = root.value(QStringLiteral("language")).toObject().value(QStringLiteral("code")).toString();
                voice.numSpeakers = qMax(1, root.value(QStringLiteral("num_speakers")).toInt(1));
            }
            voices.push_back(voice);
        }
    }
    std::sort(voices.begin(), voices.end(), [](const PiperVoice &a, const PiperVoice &b) { return a.id < b.id; });
    return voices;
}

struct EspeakVoice {
    QString id; // language code espeak-ng -v accepts, e.g. pt-BR
    QString name; // e.g. Portuguese_(Brazil)
    QString file; // voice file inside espeak-ng-data
};

// Cached: --voices output only changes when espeak-ng-data changes.
const std::vector<EspeakVoice> &espeakVoices(const QString &program)
{
    static std::vector<EspeakVoice> cached;
    static QString cachedProgram;
    static bool loaded = false;
    if (loaded && cachedProgram == program) {
        return cached;
    }
    cached.clear();
    cachedProgram = program;
    loaded = true;
    if (program.isEmpty()) {
        return cached;
    }
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.setProcessEnvironment(scrubbedChildEnvironment());
    process.start(program, {QStringLiteral("--voices")});
    process.closeWriteChannel();
    if (!process.waitForStarted(2000) || !process.waitForFinished(3000)) {
        process.kill();
        process.waitForFinished(1000);
        return cached;
    }
    const QString output = QString::fromUtf8(process.readAllStandardOutput());
    for (const QString &line : output.split(QLatin1Char('\n'))) {
        // Columns: Pty Language Age/Gender VoiceName File [Other...]
        const QStringList columns = line.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (columns.size() < 5 || columns.at(0) == QLatin1String("Pty")) {
            continue;
        }
        bool priorityOk = false;
        columns.at(0).toInt(&priorityOk);
        if (!priorityOk) {
            continue;
        }
        EspeakVoice voice;
        voice.id = columns.at(1);
        voice.name = columns.at(3);
        voice.file = columns.at(4);
        cached.push_back(voice);
    }
    return cached;
}

QStringList espeakVariantDirs()
{
    return {QStringLiteral("/usr/share/espeak-ng-data/voices/!v"), QStringLiteral("/usr/local/share/espeak-ng-data/voices/!v"),
            QStringLiteral("/usr/share/espeak-data/voices/!v")};
}

QStringList espeakVariants()
{
    QStringList variants;
    for (const QString &dirPath : espeakVariantDirs()) {
        const QDir dir(dirPath);
        if (!dir.exists()) {
            continue;
        }
        for (const QFileInfo &entry : dir.entryInfoList(QDir::Files, QDir::Name)) {
            if (!variants.contains(entry.fileName())) {
                variants.append(entry.fileName());
            }
        }
    }
    variants.sort();
    return variants;
}

struct CoquiModel {
    QString name; // tts_models/<lang>/<dataset>/<model>
    QString path; // cache directory
    bool cloning = false; // xtts / your_tts style reference-audio models
};

QStringList coquiCacheDirs()
{
    QStringList dirs;
    const QString env = QString::fromUtf8(qgetenv("MCPLIVE_COQUI_MODELS"));
    if (!env.isEmpty()) {
        dirs += env.split(QDir::listSeparator(), Qt::SkipEmptyParts);
    }
    const QString ttsHome = QString::fromUtf8(qgetenv("TTS_HOME"));
    if (!ttsHome.isEmpty()) {
        dirs << ttsHome;
    }
    const QString generic = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (!generic.isEmpty()) {
        dirs << generic + QStringLiteral("/tts");
    }
    dirs << QDir::homePath() + QStringLiteral("/.local/share/tts");
    dirs.removeDuplicates();
    return dirs;
}

// Coqui caches downloads as tts_models--<lang>--<dataset>--<model>
// directories under the data dir; that layout is the detection.
std::vector<CoquiModel> coquiModels()
{
    std::vector<CoquiModel> models;
    QStringList seen;
    for (const QString &dirPath : coquiCacheDirs()) {
        const QDir dir(dirPath);
        if (!dir.exists()) {
            continue;
        }
        const QFileInfoList entries = dir.entryInfoList({QStringLiteral("tts_models--*")}, QDir::Dirs, QDir::Name);
        for (const QFileInfo &entry : entries) {
            CoquiModel model;
            model.name = entry.fileName().replace(QStringLiteral("--"), QStringLiteral("/"));
            model.path = entry.absoluteFilePath();
            model.cloning = model.name.contains(QLatin1String("xtts")) || model.name.contains(QLatin1String("your_tts"));
            if (seen.contains(model.name)) {
                continue;
            }
            seen.append(model.name);
            models.push_back(model);
        }
    }
    std::sort(models.begin(), models.end(), [](const CoquiModel &a, const CoquiModel &b) { return a.name < b.name; });
    return models;
}

struct CloudConfig {
    QString endpoint;
    QString apiKey;
    QString voice;
    QString model;
    bool configured = false;
    QString detail;
};

CloudConfig cloudConfig()
{
    CloudConfig config;
    config.endpoint = QString::fromUtf8(qgetenv("MCPLIVE_TTS_CLOUD_ENDPOINT")).trimmed();
    config.apiKey = QString::fromUtf8(qgetenv("MCPLIVE_TTS_CLOUD_API_KEY")).trimmed();
    config.voice = QString::fromUtf8(qgetenv("MCPLIVE_TTS_CLOUD_VOICE")).trimmed();
    config.model = QString::fromUtf8(qgetenv("MCPLIVE_TTS_CLOUD_MODEL")).trimmed();
    if (config.endpoint.isEmpty() || config.apiKey.isEmpty()) {
        config.detail = QStringLiteral("not configured (user sets MCPLIVE_TTS_CLOUD_ENDPOINT + MCPLIVE_TTS_CLOUD_API_KEY in the server environment; "
                                       "the agent cannot supply either)");
        return config;
    }
    const QUrl url(config.endpoint);
    const bool loopback = url.host() == QLatin1String("127.0.0.1") || url.host() == QLatin1String("localhost")
        || url.host() == QLatin1String("::1");
    if (!url.isValid() || url.host().isEmpty() || (url.scheme() != QLatin1String("https") && !(loopback && url.scheme() == QLatin1String("http")))) {
        config.detail = QStringLiteral("MCPLIVE_TTS_CLOUD_ENDPOINT is not a valid https URL (http allowed only for loopback); fix the server environment");
        return config;
    }
    config.configured = true;
    // Scheme + host only: the full endpoint may carry a token in its
    // query, and the key is never reported anywhere.
    config.detail = QStringLiteral("configured (%1://%2), opt-in per call with backend=\"cloud\" + allow_cloud=true")
                        .arg(url.scheme(), url.host());
    return config;
}

struct Backend {
    QString id; // piper | espeak-ng | coqui | cloud
    bool available = false;
    bool local = true;
    QString detail;
    QString program;
};

std::vector<Backend> detectBackends()
{
    std::vector<Backend> out;
    {
        Backend b;
        b.id = QStringLiteral("piper");
        b.program = QStandardPaths::findExecutable(QStringLiteral("piper"));
        const std::vector<PiperVoice> voices = piperVoices();
        b.available = !b.program.isEmpty();
        if (!b.available) {
            b.detail = QStringLiteral("piper not on PATH (install Piper, then put .onnx voices in MCPLIVE_PIPER_VOICES or ~/.local/share/piper/voices)");
        } else if (voices.empty()) {
            b.detail = QStringLiteral("%1, but no .onnx voices found in %2 (download a voice .onnx + .onnx.json there, or pass voice as an .onnx path)")
                           .arg(b.program, piperVoiceDirs().join(QStringLiteral(", ")));
        } else {
            QStringList ids;
            for (const PiperVoice &voice : voices) {
                ids.append(voice.id);
            }
            b.detail = QStringLiteral("%1, voices: %2").arg(b.program, ids.join(QStringLiteral(", ")));
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("coqui");
        b.program = QStandardPaths::findExecutable(QStringLiteral("tts"));
        const std::vector<CoquiModel> models = coquiModels();
        b.available = !b.program.isEmpty();
        if (!b.available) {
            b.detail = QStringLiteral("Coqui tts CLI not on PATH (pip install TTS; heavy: pulls PyTorch)");
        } else if (models.empty()) {
            b.detail = QStringLiteral("%1, no downloaded models cached in %2 (first use of a model downloads it: pass allow_model_download=true, "
                                      "or pre-download with `tts --model_name <model> --text test --out_path /tmp/x.wav`)")
                           .arg(b.program, coquiCacheDirs().join(QStringLiteral(", ")));
        } else {
            QStringList names;
            for (const CoquiModel &model : models) {
                names.append(model.name);
            }
            b.detail = QStringLiteral("%1, downloaded models: %2").arg(b.program, names.join(QStringLiteral(", ")));
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("espeak-ng");
        b.program = QStandardPaths::findExecutable(QStringLiteral("espeak-ng"));
        if (b.program.isEmpty()) {
            b.program = QStandardPaths::findExecutable(QStringLiteral("espeak"));
        }
        b.available = !b.program.isEmpty();
        if (!b.available) {
            b.detail = QStringLiteral("espeak-ng not on PATH (install the espeak-ng package; robotic but instant and offline)");
        } else {
            const std::vector<EspeakVoice> &voices = espeakVoices(b.program);
            b.detail = voices.empty() ? QStringLiteral("%1 (voice list could not be read; pass voice explicitly, e.g. \"pt-BR\")").arg(b.program)
                                      : QStringLiteral("%1, %2 voices (ai_voice action \"voices\")").arg(b.program).arg(int(voices.size()));
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("cloud");
        b.local = false;
        const CloudConfig config = cloudConfig();
        b.available = config.configured;
        b.detail = config.detail;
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
        entry.insert(QStringLiteral("local"), b.local);
        entry.insert(QStringLiteral("detail"), b.detail);
        array.append(entry);
    }
    return array;
}

QString noBackendMessage()
{
    return QStringLiteral("No usable local text-to-speech backend was detected, so nothing was synthesized and nothing was sent anywhere. Options: "
                          "(1) Piper: install piper on PATH and put a voice .onnx + .onnx.json in ~/.local/share/piper/voices (or MCPLIVE_PIPER_VOICES), "
                          "or pass voice as an .onnx path inside the allowed roots; (2) espeak-ng: install the espeak-ng package; "
                          "(3) Coqui: pip install TTS so `tts` is on PATH, with a downloaded model or allow_model_download=true. "
                          "Cloud synthesis is never automatic: it needs backend=\"cloud\" + allow_cloud=true + a user-configured "
                          "MCPLIVE_TTS_CLOUD_ENDPOINT/API_KEY. Call ai_voice action \"backends\" to see what was detected.");
}

// ------------------------------------------------------------------ plan
//
// resolvePlan validates EVERYTHING a start call needs (text, backend,
// voice/model, consent/cloud gates, output path, destination target)
// without mutating anything, so dry_run and the real run share one
// code path and the async job never discovers a fixable argument
// problem after synthesis.

struct SegmentInput {
    QString text;
    int startFrame = -1; // -1: sequential
};

struct Plan {
    QString backend;
    QString program;
    QString voice; // display/resolved voice (piper id, espeak id, coqui speaker, cloud voice)
    QString voicePath; // piper .onnx
    QString model; // coqui model_name / cloud model
    QString language;
    double speed = 1.0;
    int speakerId = -1; // piper multi-speaker
    std::vector<SegmentInput> segments;
    bool timed = false;
    int totalChars = 0;
    QString destination = QStringLiteral("bin"); // bin | clip | file
    QString outputPath;
    bool overwrite = false;
    QString folderId = QStringLiteral("-1");
    QUuid sequenceUuid;
    int trackId = -1;
    int frame = -1; // -1: append at timeline end (clip destination)
    QString insertMode = QStringLiteral("overwrite");
    bool cloning = false;
    QString referencePath;
    bool allowCloud = false;
    bool allowModelDownload = false;
    QString projectPath;
    QUuid projectUuid;
    bool hasExpectedRevision = false;
    double expectedRevision = 0;
    Fps fps;
    QString ffmpeg;
    bool needsFfmpeg = false;
    bool atempo = false; // speed applied in the ffmpeg step
    QStringList warnings;
};

QString cleanText(const QString &raw)
{
    QString text;
    text.reserve(raw.size());
    for (const QChar ch : raw) {
        // Keep speakable text plus whitespace; drop other C0/C1
        // controls, which backends would read aloud or choke on.
        if (ch == QLatin1Char('\n') || ch == QLatin1Char('\t') || (ch.unicode() >= 0x20 && ch.unicode() != 0x7f)) {
            text.append(ch);
        }
    }
    return text.trimmed();
}

bool parseSegments(const QJsonObject &args, Plan &plan, ToolResult &error)
{
    const QString text = args.value(QStringLiteral("text")).toString();
    const QJsonValue segmentsValue = args.value(QStringLiteral("segments"));
    if (!text.trimmed().isEmpty() && segmentsValue.isArray() && !segmentsValue.toArray().isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("Pass either \"text\" (one utterance) or \"segments\" (dubbing lines), not both."));
        return false;
    }
    if (segmentsValue.isArray() && !segmentsValue.toArray().isEmpty()) {
        const QJsonArray array = segmentsValue.toArray();
        if (array.size() > kMaxSegments) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("segments has %1 entries; the cap is %2 per call. Split the dubbing into chunks.")
                                   .arg(array.size())
                                   .arg(kMaxSegments));
            return false;
        }
        int timedCount = 0;
        int previousFrame = -1;
        for (int i = 0; i < array.size(); ++i) {
            const QJsonObject entry = array.at(i).toObject();
            SegmentInput segment;
            segment.text = cleanText(entry.value(QStringLiteral("text")).toString());
            if (segment.text.isEmpty() || segment.text.size() > kMaxSegmentChars) {
                error = codedError(QStringLiteral("invalid_argument"),
                                   QStringLiteral("segments[%1].text must be 1..%2 characters of speakable text.").arg(i).arg(kMaxSegmentChars));
                return false;
            }
            if (entry.contains(QStringLiteral("start_frame"))) {
                const QJsonValue frameValue = entry.value(QStringLiteral("start_frame"));
                if (!frameValue.isDouble() || frameValue.toDouble() < 0 || frameValue.toDouble() > 100000000
                    || std::floor(frameValue.toDouble()) != frameValue.toDouble()) {
                    error = codedError(QStringLiteral("invalid_argument"),
                                       QStringLiteral("segments[%1].start_frame must be an integer frame >= 0 (timeline frames at the project fps).").arg(i));
                    return false;
                }
                segment.startFrame = int(frameValue.toDouble());
                ++timedCount;
                if (segment.startFrame < previousFrame) {
                    error = codedError(QStringLiteral("invalid_argument"),
                                       QStringLiteral("segments must be ordered by start_frame (segments[%1] starts before the previous line). "
                                                      "Sort the dubbing lines by start_frame and retry.")
                                           .arg(i));
                    return false;
                }
                previousFrame = segment.startFrame;
            }
            plan.totalChars += segment.text.size();
            plan.segments.push_back(segment);
        }
        if (timedCount > 0 && timedCount != int(plan.segments.size())) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("segments start_frame is all-or-none: give every line a start_frame for timed dubbing, "
                                              "or none for back-to-back narration."));
            return false;
        }
        plan.timed = timedCount > 0;
    } else {
        SegmentInput segment;
        segment.text = cleanText(text);
        if (segment.text.isEmpty()) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("ai_voice start needs \"text\" (one utterance) or \"segments\" [{text, start_frame?}] for dubbing lines."));
            return false;
        }
        if (segment.text.size() > kMaxSegmentChars) {
            // Long narration: split into sentence-ish chunks so every
            // backend gets bounded input; chunks play back-to-back.
            QString rest = segment.text;
            while (!rest.isEmpty()) {
                if (rest.size() <= kMaxSegmentChars) {
                    plan.segments.push_back({rest, -1});
                    break;
                }
                int cut = rest.lastIndexOf(QRegularExpression(QStringLiteral("[.!?…]\\s")), kMaxSegmentChars);
                if (cut < kMaxSegmentChars / 2) {
                    cut = rest.lastIndexOf(QLatin1Char(' '), kMaxSegmentChars);
                }
                if (cut < 1) {
                    cut = kMaxSegmentChars;
                } else {
                    cut += 1;
                }
                plan.segments.push_back({rest.left(cut).trimmed(), -1});
                rest = rest.mid(cut).trimmed();
                if (int(plan.segments.size()) > kMaxSegments) {
                    error = codedError(QStringLiteral("invalid_argument"),
                                       QStringLiteral("text is too long to synthesize in one call (cap %1 characters). Split it into several ai_voice calls.")
                                           .arg(kMaxTextChars));
                    return false;
                }
            }
        } else {
            plan.segments.push_back(segment);
        }
        plan.totalChars = segment.text.size();
    }
    if (plan.totalChars > kMaxTextChars) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("Total text is %1 characters; the cap is %2 per call. Split it into several ai_voice calls.")
                               .arg(plan.totalChars)
                               .arg(kMaxTextChars));
        return false;
    }
    for (const SegmentInput &segment : plan.segments) {
        if (segment.text.contains(QLatin1String("<speak")) || segment.text.contains(QLatin1String("<prosody"))) {
            plan.warnings.append(QStringLiteral("SSML markup is not interpreted by these backends and will be read literally; pass plain text."));
            break;
        }
    }
    return true;
}

// Resolve sequence/track for destination=clip, mirroring
// writetools_clips (sequence_id optional = active, track:<id> ids).
bool resolveClipTarget(const QJsonObject &args, KdenliveDoc *doc, Plan &plan, ToolResult &error)
{
    QUuid uuid;
    const QString sequenceId = args.value(QStringLiteral("sequence_id")).toString().trimmed();
    if (!sequenceId.isEmpty()) {
        QString uuidText = sequenceId;
        if (uuidText.startsWith(QLatin1String("sequence:"))) {
            uuidText = uuidText.mid(9);
        }
        uuid = QUuid(uuidText);
        if (uuid.isNull() || !doc->getTimelinesUuids().contains(uuid)) {
            error = codedError(QStringLiteral("stale_id"),
                               QStringLiteral("sequence_id '%1' is not a sequence in the open project. Use sequence:<uuid> from the sequences tool, "
                                              "or omit it for the active sequence.")
                                   .arg(sequenceId));
            return false;
        }
    } else {
        uuid = doc->activeUuid;
        if (uuid.isNull() && !doc->getTimelinesUuids().isEmpty()) {
            uuid = doc->getTimelinesUuids().first();
        }
    }
    if (uuid.isNull()) {
        error = codedError(QStringLiteral("no_sequence"),
                           QStringLiteral("The open project has no sequence yet. Create one with the sequences tool, or use destination=\"bin\"."));
        return false;
    }
    const std::shared_ptr<TimelineItemModel> model = doc->getTimeline(uuid, true);
    if (!model) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("Sequence %1 is not loaded. List sequences with the sequences tool and pass a loaded sequence_id.")
                               .arg(uuid.toString(QUuid::WithoutBraces)));
        return false;
    }
    plan.sequenceUuid = uuid;

    const QString trackText = args.value(QStringLiteral("track_id")).toString().trimmed();
    if (!trackText.isEmpty()) {
        const auto resolved = resolveId(trackText);
        if (!resolved.has_value() || resolved->kind != QLatin1String("track") || resolved->sessionId < 0
            || !model->isTrack(resolved->sessionId)) {
            error = codedError(QStringLiteral("stale_id"),
                               QStringLiteral("track_id '%1' is not a track on this sequence. Re-list with timeline_get and use a current track:<id>.")
                                   .arg(trackText));
            return false;
        }
        plan.trackId = resolved->sessionId;
    } else {
        // First unlocked audio track in visual (row) order.
        const int rows = model->rowCount();
        for (int row = 0; row < rows && plan.trackId < 0; ++row) {
            const QModelIndex trackIndex = model->index(row, 0);
            const int id = model->data(trackIndex, TimelineModel::ItemIdRole).toInt();
            if (model->isTrack(id) && model->isAudioTrack(id) && !model->trackIsLocked(id)) {
                plan.trackId = id;
            }
        }
        if (plan.trackId < 0) {
            error = codedError(QStringLiteral("no_audio_track"),
                               QStringLiteral("No unlocked audio track on this sequence to place the voice on. Unlock/add an audio track "
                                              "(track_edit), pass track_id explicitly, or use destination=\"bin\"."));
            return false;
        }
    }
    if (!model->isAudioTrack(plan.trackId)) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("track_id '%1' is a video track; synthesized voice goes on an audio track. Pick an audio track from timeline_get.")
                               .arg(trackText));
        return false;
    }
    if (model->trackIsLocked(plan.trackId)) {
        error = codedError(QStringLiteral("track_locked"),
                           QStringLiteral("Track track:%1 is locked. Unlock it first (track_edit) or choose another track.").arg(plan.trackId));
        return false;
    }
    if (args.contains(QStringLiteral("frame"))) {
        const QJsonValue frameValue = args.value(QStringLiteral("frame"));
        if (!frameValue.isDouble() || frameValue.toDouble() < 0 || frameValue.toDouble() > 100000000
            || std::floor(frameValue.toDouble()) != frameValue.toDouble()) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("\"frame\" must be an integer timeline frame >= 0, or omitted to append at the end of the timeline."));
            return false;
        }
        plan.frame = int(frameValue.toDouble());
    }
    plan.insertMode = args.value(QStringLiteral("insert_mode")).toString(QStringLiteral("overwrite"));
    if (plan.insertMode != QLatin1String("overwrite") && plan.insertMode != QLatin1String("insert")) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"insert_mode\" must be \"overwrite\" (default) or \"insert\" (ripple existing clips right)."));
        return false;
    }
    return true;
}

bool resolveDestination(const QJsonObject &args, Plan &plan, ToolResult &error)
{
    plan.destination = args.value(QStringLiteral("destination")).toString(QStringLiteral("bin"));
    if (plan.destination != QLatin1String("bin") && plan.destination != QLatin1String("clip")
        && plan.destination != QLatin1String("file")) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"destination\" must be \"bin\" (default: import into the project bin), \"clip\" (bin + insert on an "
                                          "audio track) or \"file\" (only write the .wav)."));
        return false;
    }
    KdenliveDoc *doc = pCore ? pCore->currentDoc() : nullptr;
    if (plan.destination != QLatin1String("file") && !doc) {
        error = codedError(QStringLiteral("no_project"),
                           QStringLiteral("No project is open, so destination=\"%1\" cannot apply. Open a project first (project tool), "
                                          "or use destination=\"file\" with an explicit output_path.")
                               .arg(plan.destination));
        return false;
    }
    if (doc) {
        plan.projectPath = doc->url().toLocalFile();
        plan.projectUuid = doc->uuid();
    }
    const bool hasTrackArgs = args.contains(QStringLiteral("track_id")) || args.contains(QStringLiteral("frame"))
        || args.contains(QStringLiteral("sequence_id")) || args.contains(QStringLiteral("insert_mode"));
    if (plan.destination == QLatin1String("file")) {
        if (hasTrackArgs || args.contains(QStringLiteral("folder_id"))) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("destination=\"file\" only writes the .wav; track_id/frame/sequence_id/insert_mode/folder_id do not "
                                              "apply. Use destination=\"clip\" to place it on the timeline, or drop those arguments."));
            return false;
        }
    } else if (plan.destination == QLatin1String("bin")) {
        if (hasTrackArgs) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("destination=\"bin\" only imports into the bin; track_id/frame/sequence_id/insert_mode need "
                                              "destination=\"clip\"."));
            return false;
        }
        const QString rawFolder = args.value(QStringLiteral("folder_id")).toString().trimmed();
        if (!rawFolder.isEmpty() && rawFolder != QLatin1String("folder:root") && rawFolder != QLatin1String("-1")) {
            const QString bare = rawFolder.startsWith(QLatin1String("folder:")) ? rawFolder.mid(7) : rawFolder;
            auto model = pCore->projectItemModel();
            if (!model || !model->getFolderByBinId(bare)) {
                error = codedError(QStringLiteral("stale_id"),
                                   QStringLiteral("No bin folder with id '%1' exists. Call bin_list with type \"folder\", or omit folder_id for the bin root.")
                                       .arg(rawFolder));
                return false;
            }
            plan.folderId = bare;
        }
    } else { // clip
        if (args.contains(QStringLiteral("folder_id"))) {
            const QString rawFolder = args.value(QStringLiteral("folder_id")).toString().trimmed();
            if (!rawFolder.isEmpty() && rawFolder != QLatin1String("folder:root") && rawFolder != QLatin1String("-1")) {
                const QString bare = rawFolder.startsWith(QLatin1String("folder:")) ? rawFolder.mid(7) : rawFolder;
                auto model = pCore->projectItemModel();
                if (!model || !model->getFolderByBinId(bare)) {
                    error = codedError(QStringLiteral("stale_id"),
                                       QStringLiteral("No bin folder with id '%1' exists. Call bin_list with type \"folder\", or omit folder_id.").arg(rawFolder));
                    return false;
                }
                plan.folderId = bare;
            }
        }
        if (!resolveClipTarget(args, doc, plan, error)) {
            return false;
        }
    }

    // Output path: explicit, or generated next to the project file.
    plan.overwrite = args.value(QStringLiteral("overwrite")).toBool(false);
    QString output = args.value(QStringLiteral("output_path")).toString().trimmed();
    if (output.isEmpty()) {
        if (plan.destination == QLatin1String("file")) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("destination=\"file\" needs an explicit \"output_path\" (.wav inside the allowed write roots)."));
            return false;
        }
        if (plan.projectPath.isEmpty()) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("The project has not been saved yet, so there is no project folder for the generated .wav. "
                                              "Save the project first, or pass an explicit output_path inside the allowed write roots."));
            return false;
        }
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
        const QString suffix = QUuid::createUuid().toString(QUuid::WithoutBraces).left(6);
        output = QFileInfo(plan.projectPath).absolutePath() + QStringLiteral("/ai-voice/voice-") + stamp + QLatin1Char('-') + suffix
            + QStringLiteral(".wav");
    }
    if (!QFileInfo(output).isAbsolute()) {
        output = QDir::current().absoluteFilePath(output);
    }
    output = QDir::cleanPath(output);
    if (!output.endsWith(QLatin1String(".wav"), Qt::CaseInsensitive)) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("output_path must end in .wav (synthesized voice is written as WAV), got '%1'.").arg(output));
        return false;
    }
    if (!pathAllowed(output, true)) {
        QJsonObject extra;
        extra.insert(QStringLiteral("path"), output);
        error = codedError(QStringLiteral("path_not_allowed"),
                           QStringLiteral("output_path '%1' is outside the allowed roots for writing. Use a path under an allowed root "
                                          "(MCPLIVE_MCP_WRITE_ROOTS / MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.")
                               .arg(output),
                           extra);
        return false;
    }
    if (QFileInfo::exists(output) && !plan.overwrite) {
        error = codedError(QStringLiteral("output_exists"),
                           QStringLiteral("output_path '%1' already exists and overwrite is false; nothing was synthesized. Pick another "
                                          "output_path, or repeat with overwrite=true (destructive: confirmation flow applies).")
                               .arg(output));
        return false;
    }
    plan.outputPath = output;
    return true;
}

// XTTS language codes (Coqui xtts_v2); user language is mapped down
// from BCP-47 (pt-BR -> pt, zh-Hans -> zh-cn).
QString xttsLanguage(const QString &language)
{
    static const QStringList supported = {QStringLiteral("en"), QStringLiteral("es"), QStringLiteral("fr"), QStringLiteral("de"),
                                          QStringLiteral("it"), QStringLiteral("pt"), QStringLiteral("pl"), QStringLiteral("tr"),
                                          QStringLiteral("ru"), QStringLiteral("nl"), QStringLiteral("cs"), QStringLiteral("ar"),
                                          QStringLiteral("zh-cn"), QStringLiteral("ja"), QStringLiteral("hu"), QStringLiteral("ko"),
                                          QStringLiteral("hi")};
    QString code = language.toLower();
    if (code.startsWith(QLatin1String("zh"))) {
        return QStringLiteral("zh-cn");
    }
    code = code.section(QLatin1Char('-'), 0, 0);
    return supported.contains(code) ? code : QString();
}

bool resolvePiper(const QJsonObject &args, const Backend &backend, Plan &plan, ToolResult &error)
{
    plan.program = backend.program;
    const QString voiceArg = args.value(QStringLiteral("voice")).toString().trimmed();
    const std::vector<PiperVoice> voices = piperVoices();
    const PiperVoice *chosen = nullptr;
    if (!voiceArg.isEmpty() && voiceArg.endsWith(QLatin1String(".onnx"), Qt::CaseInsensitive)) {
        QString path = voiceArg;
        if (!QFileInfo(path).isAbsolute()) {
            path = QDir::current().absoluteFilePath(path);
        }
        path = QDir::cleanPath(path);
        if (!pathAllowed(path, false)) {
            error = codedError(QStringLiteral("path_not_allowed"),
                               QStringLiteral("Piper voice path '%1' is outside the allowed roots for reading. Move the .onnx under an allowed "
                                              "root (MCPLIVE_MCP_ROOTS) and retry.")
                                   .arg(path));
            return false;
        }
        if (!QFileInfo::exists(path)) {
            error = codedError(QStringLiteral("not_found"),
                               QStringLiteral("Piper voice file not found: %1. Download the voice .onnx + .onnx.json pair, or call ai_voice "
                                              "action \"voices\" with backend=\"piper\" to list installed voices.")
                                   .arg(path));
            return false;
        }
        plan.voicePath = path;
        plan.voice = QFileInfo(path).completeBaseName();
        if (!QFileInfo::exists(path + QStringLiteral(".json"))) {
            plan.warnings.append(QStringLiteral("Piper voice has no .onnx.json sidecar next to it; Piper may fail or use defaults. "
                                                "Download the matching .onnx.json next to the .onnx."));
        }
    } else if (!voiceArg.isEmpty()) {
        for (const PiperVoice &voice : voices) {
            if (voice.id == voiceArg) {
                chosen = &voice;
                break;
            }
        }
        if (!chosen) {
            QStringList ids;
            for (const PiperVoice &voice : voices) {
                ids.append(voice.id);
            }
            error = codedError(QStringLiteral("voice_not_found"),
                               QStringLiteral("Piper voice \"%1\" is not installed. Installed: %2. Download it into ~/.local/share/piper/voices "
                                              "(.onnx + .onnx.json), pass voice as an .onnx path, or pick an installed voice.")
                                   .arg(voiceArg, ids.isEmpty() ? QStringLiteral("(none)") : ids.join(QStringLiteral(", "))));
            return false;
        }
        plan.voice = chosen->id;
        plan.voicePath = chosen->path;
    } else if (!plan.language.isEmpty()) {
        const QString prefix = QString(plan.language).replace(QLatin1Char('-'), QLatin1Char('_'));
        std::vector<const PiperVoice *> matches;
        for (const PiperVoice &voice : voices) {
            if (voice.id.startsWith(prefix + QLatin1Char('-')) || voice.languageCode.compare(prefix, Qt::CaseInsensitive) == 0
                || (prefix.size() == 2 && voice.id.startsWith(prefix + QLatin1Char('_')))) {
                matches.push_back(&voice);
            }
        }
        if (matches.empty()) {
            error = codedError(QStringLiteral("voice_not_found"),
                               QStringLiteral("No installed Piper voice matches language \"%1\". Call ai_voice action \"voices\" with "
                                              "backend=\"piper\", download a %2 voice into ~/.local/share/piper/voices, or pass voice explicitly.")
                                   .arg(plan.language, prefix));
            return false;
        }
        chosen = matches.front();
        plan.voice = chosen->id;
        plan.voicePath = chosen->path;
        if (matches.size() > 1) {
            plan.warnings.append(QStringLiteral("Several Piper voices match \"%1\"; using %2. Pass voice to choose another.")
                                     .arg(plan.language, plan.voice));
        }
    } else if (voices.size() == 1) {
        chosen = &voices.front();
        plan.voice = chosen->id;
        plan.voicePath = chosen->path;
    } else {
        QStringList ids;
        for (const PiperVoice &voice : voices) {
            ids.append(voice.id);
        }
        error = codedError(QStringLiteral("voice_required"),
                           QStringLiteral("Piper needs a voice: pass \"voice\" (installed: %1) or \"language\" to pick by language. "
                                          "ai_voice action \"voices\" lists them with languages.")
                               .arg(ids.isEmpty() ? QStringLiteral("(none installed)") : ids.join(QStringLiteral(", "))));
        return false;
    }
    if (chosen && !plan.language.isEmpty() && !chosen->languageCode.isEmpty()
        && chosen->languageCode.compare(QString(plan.language).replace(QLatin1Char('-'), QLatin1Char('_')), Qt::CaseInsensitive) != 0
        && !chosen->id.startsWith(QString(plan.language).replace(QLatin1Char('-'), QLatin1Char('_')))) {
        plan.warnings.append(QStringLiteral("Voice %1 is %2 but language=\"%3\" was requested; the voice wins (Piper voices are single-language).")
                                 .arg(plan.voice, chosen->languageCode, plan.language));
    }
    if (args.contains(QStringLiteral("speaker_id"))) {
        const int speakerId = args.value(QStringLiteral("speaker_id")).toInt(-1);
        if (speakerId < 0 || speakerId > 999) {
            error = codedError(QStringLiteral("invalid_argument"), QStringLiteral("\"speaker_id\" must be an integer >= 0 (Piper multi-speaker voices)."));
            return false;
        }
        if (chosen && speakerId >= chosen->numSpeakers) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("speaker_id %1 is out of range: voice %2 has %3 speaker(s) (0..%4).")
                                   .arg(speakerId)
                                   .arg(plan.voice)
                                   .arg(chosen->numSpeakers)
                                   .arg(chosen->numSpeakers - 1));
            return false;
        }
        plan.speakerId = speakerId;
    }
    return true;
}

bool resolveEspeak(const QJsonObject &args, const Backend &backend, Plan &plan, ToolResult &error)
{
    plan.program = backend.program;
    QString voice = args.value(QStringLiteral("voice")).toString().trimmed();
    if (voice.isEmpty()) {
        voice = plan.language;
    }
    if (voice.isEmpty()) {
        plan.voice = QStringLiteral("default");
        plan.warnings.append(QStringLiteral("No voice/language given; espeak-ng will use its built-in default voice (usually English). "
                                            "Pass language=\"pt-BR\" or a voice from ai_voice action \"voices\" for Portuguese."));
        return true;
    }
    if (!validToken(voice, QStringLiteral(R"(^[A-Za-z][A-Za-z0-9_\-]*(\+[A-Za-z0-9_\-]+)?$)"))) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"voice\" for espeak-ng must be a voice/language id like \"pt-BR\" or \"pt-BR+f2\" (got \"%1\"). "
                                          "ai_voice action \"voices\" with backend=\"espeak-ng\" lists them.")
                               .arg(voice));
        return false;
    }
    const QString base = voice.section(QLatin1Char('+'), 0, 0);
    const std::vector<EspeakVoice> &voices = espeakVoices(backend.program);
    if (!voices.empty()) {
        bool found = false;
        for (const EspeakVoice &candidate : voices) {
            if (candidate.id.compare(base, Qt::CaseInsensitive) == 0) {
                found = true;
                voice = candidate.id + (voice.contains(QLatin1Char('+')) ? QString(QStringLiteral("+") + voice.section(QLatin1Char('+'), 1)) : QString());
                break;
            }
        }
        if (!found) {
            error = codedError(QStringLiteral("voice_not_found"),
                               QStringLiteral("espeak-ng has no voice/language \"%1\" installed. Call ai_voice action \"voices\" with "
                                              "backend=\"espeak-ng\" (optionally language=\"%2\") to see what exists.")
                                   .arg(base, base.section(QLatin1Char('-'), 0, 0)));
            return false;
        }
    }
    plan.voice = voice;
    return true;
}

bool validCoquiModelName(const QString &model)
{
    if (!validToken(model, QStringLiteral(R"(^[A-Za-z0-9][A-Za-z0-9_.\-]*(/[A-Za-z0-9][A-Za-z0-9_.\-]*){2,4}$)"))) {
        return false;
    }
    for (const QString &segment : model.split(QLatin1Char('/'))) {
        if (segment == QLatin1String(".") || segment == QLatin1String("..")) {
            return false;
        }
    }
    return true;
}

bool resolveCoqui(const QJsonObject &args, const Backend &backend, Plan &plan, ToolResult &error)
{
    plan.program = backend.program;
    QString model = args.value(QStringLiteral("model")).toString().trimmed();
    const std::vector<CoquiModel> cached = coquiModels();
    if (model.isEmpty()) {
        if (plan.cloning) {
            model = kXttsModel;
        } else if (cached.size() == 1 && !cached.front().cloning) {
            model = cached.front().name;
        } else {
            QStringList names;
            for (const CoquiModel &entry : cached) {
                names.append(entry.name);
            }
            error = codedError(QStringLiteral("model_required"),
                               QStringLiteral("Coqui needs a \"model\" (e.g. tts_models/en/ljspeech/tacotron2-DDC, or %1 for cloning/multilingual). "
                                              "Downloaded models: %2. ai_voice action \"voices\" with backend=\"coqui\" lists them.")
                                   .arg(kXttsModel, names.isEmpty() ? QStringLiteral("(none)") : names.join(QStringLiteral(", "))));
            return false;
        }
    }
    if (!validCoquiModelName(model)) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"model\" must be a Coqui model name like tts_models/en/ljspeech/tacotron2-DDC (got \"%1\").").arg(model));
        return false;
    }
    plan.model = model;
    const bool isXtts = model.contains(QLatin1String("xtts"));
    const bool isYourTts = model.contains(QLatin1String("your_tts"));
    if (plan.cloning && !isXtts && !isYourTts) {
        error = codedError(QStringLiteral("cloning_unsupported_model"),
                           QStringLiteral("Voice cloning needs a reference-audio model (%1 or a your_tts model); \"%2\" cannot clone. "
                                          "Drop \"model\" to use XTTS, or drop reference_audio_path for a stock voice.")
                               .arg(kXttsModel, model));
        return false;
    }
    bool downloaded = false;
    for (const CoquiModel &entry : cached) {
        if (entry.name == model) {
            downloaded = true;
            break;
        }
    }
    if (!downloaded && !plan.allowModelDownload) {
        error = codedError(QStringLiteral("model_not_downloaded"),
                           QStringLiteral("Coqui model \"%1\" is not downloaded locally, and model downloads are opt-in (they use the network and "
                                          "some models carry their own license, e.g. XTTS CPML). Repeat with allow_model_download=true to let Coqui "
                                          "download it on first use, or pre-download it outside MCP and retry.")
                               .arg(model));
        return false;
    }
    if (!downloaded) {
        plan.warnings.append(QStringLiteral("Coqui model %1 will be downloaded on first use (allow_model_download=true); "
                                            "its license terms are the user's responsibility.").arg(model));
    }
    plan.voice = args.value(QStringLiteral("voice")).toString().trimmed();
    if (!plan.voice.isEmpty() && !validToken(plan.voice, QStringLiteral(R"(^[A-Za-z0-9][A-Za-z0-9 _.\-]{0,79}$)"))) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"voice\" for Coqui is a speaker name/id of the model (speaker_idx), e.g. a VCTK speaker id. Got \"%1\".")
                               .arg(plan.voice));
        return false;
    }
    if (isXtts) {
        if (plan.language.isEmpty()) {
            error = codedError(QStringLiteral("language_required"),
                               QStringLiteral("XTTS needs \"language\" (e.g. \"pt-BR\", \"en\", \"es\") to synthesize in. Pass the language of the text."));
            return false;
        }
        const QString code = xttsLanguage(plan.language);
        if (code.isEmpty()) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("XTTS does not support language \"%1\". Supported: en, es, fr, de, it, pt, pl, tr, ru, nl, cs, ar, "
                                              "zh-cn, ja, hu, ko, hi. Pick another backend/model for this language.")
                                   .arg(plan.language));
            return false;
        }
        plan.language = code;
    } else if (isYourTts && !plan.language.isEmpty()) {
        const QString base = plan.language.section(QLatin1Char('-'), 0, 0).toLower();
        if (base == QLatin1String("pt")) {
            plan.language = QStringLiteral("pt-br");
        } else if (base == QLatin1String("fr")) {
            plan.language = QStringLiteral("fr-fr");
        } else if (base == QLatin1String("en")) {
            plan.language = QStringLiteral("en");
        } else {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("YourTTS supports en, fr-fr and pt-br; language \"%1\" is not one of them. Use XTTS for more languages.")
                                   .arg(plan.language));
            return false;
        }
    } else if (!plan.language.isEmpty() && !plan.cloning) {
        plan.warnings.append(QStringLiteral("Coqui model %1 has a fixed language; language=\"%2\" is ignored.").arg(model, plan.language));
    }
    return true;
}

bool resolveCloud(const QJsonObject &args, Plan &plan, ToolResult &error)
{
    if (!plan.allowCloud) {
        error = codedError(QStringLiteral("cloud_opt_in_required"),
                           QStringLiteral("Cloud synthesis sends the text to a third-party endpoint and is opt-in per call: repeat with "
                                          "backend=\"cloud\" and allow_cloud=true only if the user agreed to send this text out. "
                                          "Local backends (piper/espeak-ng/coqui) never send anything."));
        return false;
    }
    const CloudConfig config = cloudConfig();
    if (!config.configured) {
        error = codedError(QStringLiteral("cloud_not_configured"),
                           QStringLiteral("Cloud TTS is %1. The user configures it in the server environment; until then use a local backend "
                                          "(ai_voice action \"backends\" shows what is installed).")
                               .arg(config.detail));
        return false;
    }
    plan.model = args.value(QStringLiteral("model")).toString().trimmed();
    if (plan.model.isEmpty()) {
        plan.model = config.model;
    }
    plan.voice = args.value(QStringLiteral("voice")).toString().trimmed();
    if (plan.voice.isEmpty()) {
        plan.voice = config.voice;
    }
    if (plan.model.isEmpty() || plan.voice.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("Cloud TTS needs \"model\" and \"voice\" (or MCPLIVE_TTS_CLOUD_MODEL / MCPLIVE_TTS_CLOUD_VOICE in the "
                                          "server environment). No provider default is assumed."));
        return false;
    }
    if (!validToken(plan.model, QStringLiteral(R"(^[A-Za-z0-9][A-Za-z0-9_.\-/]{0,99}$)"))
        || !validToken(plan.voice, QStringLiteral(R"(^[A-Za-z0-9][A-Za-z0-9_.\-]{0,79}$)"))) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("Cloud \"model\"/\"voice\" must be plain provider identifiers (letters, digits, _ . - /)."));
        return false;
    }
    plan.warnings.append(QStringLiteral("Text will be sent to the user-configured cloud endpoint (%1).").arg(config.detail));
    return true;
}

bool resolvePlan(const QJsonObject &args, Plan &plan, ToolResult &error)
{
    plan.fps = projectFps();
    plan.allowCloud = args.value(QStringLiteral("allow_cloud")).toBool(false);
    plan.allowModelDownload = args.value(QStringLiteral("allow_model_download")).toBool(false);
    if (args.contains(QStringLiteral("expected_revision"))) {
        plan.hasExpectedRevision = true;
        plan.expectedRevision = args.value(QStringLiteral("expected_revision")).toDouble(-1);
    }
    plan.language = args.value(QStringLiteral("language")).toString().trimmed().replace(QLatin1Char('_'), QLatin1Char('-'));
    if (!plan.language.isEmpty() && !validToken(plan.language, QStringLiteral(R"(^[A-Za-z]{2,3}(-[A-Za-z0-9]{2,8})*$)"))) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"language\" must be a BCP-47-ish code like \"pt-BR\", \"pt\" or \"en\" (got \"%1\").").arg(plan.language));
        return false;
    }
    if (args.contains(QStringLiteral("speed"))) {
        const QJsonValue speedValue = args.value(QStringLiteral("speed"));
        if (!speedValue.isDouble() || !std::isfinite(speedValue.toDouble()) || speedValue.toDouble() < 0.25 || speedValue.toDouble() > 4.0) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("\"speed\" must be a number between 0.25 and 4 (1 = normal pace)."));
            return false;
        }
        plan.speed = speedValue.toDouble();
    }
    if (!parseSegments(args, plan, error)) {
        return false;
    }

    // Cloning consent gate, before any backend work: reference audio
    // means cloning, and cloning without explicit consent never runs.
    plan.referencePath = args.value(QStringLiteral("reference_audio_path")).toString().trimmed();
    const bool consent = args.value(QStringLiteral("voice_cloning_consent")).toBool(false);
    const QString consentStatement = args.value(QStringLiteral("consent_statement")).toString().trimmed();
    if (!plan.referencePath.isEmpty()) {
        plan.cloning = true;
        if (!consent || consentStatement.size() < 8) {
            error = codedError(QStringLiteral("consent_required"),
                               QStringLiteral("Voice cloning requires explicit consent in the same call: voice_cloning_consent=true AND a "
                                              "consent_statement naming the rights basis (e.g. \"I am the speaker and consent to cloning my voice "
                                              "for this video\" or the permission the rights holder gave). Nothing was synthesized. "
                                              "For a stock voice, drop reference_audio_path."));
            return false;
        }
        QString path = plan.referencePath;
        if (!QFileInfo(path).isAbsolute()) {
            path = QDir::current().absoluteFilePath(path);
        }
        path = QDir::cleanPath(path);
        if (!pathAllowed(path, false)) {
            error = codedError(QStringLiteral("path_not_allowed"),
                               QStringLiteral("reference_audio_path '%1' is outside the allowed roots for reading (MCPLIVE_MCP_ROOTS).").arg(path));
            return false;
        }
        if (!QFileInfo::exists(path)) {
            error = codedError(QStringLiteral("not_found"),
                               QStringLiteral("Reference audio not found: %1. Provide a clean speech sample (wav/mp3/flac/ogg, a few seconds) "
                                              "of the consenting speaker.")
                                   .arg(path));
            return false;
        }
        const QString suffix = QFileInfo(path).suffix().toLower();
        if (!QStringList{QStringLiteral("wav"), QStringLiteral("mp3"), QStringLiteral("flac"), QStringLiteral("ogg"),
                         QStringLiteral("m4a")}
                 .contains(suffix)) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("reference_audio_path must be wav/mp3/flac/ogg/m4a audio, got '%1'.").arg(path));
            return false;
        }
        plan.referencePath = path;
    } else if (consent) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("voice_cloning_consent=true without reference_audio_path does nothing. Pass the reference sample to "
                                          "clone (with consent_statement), or drop the consent flag for a stock voice."));
        return false;
    }

    const QString wantedBackend = args.value(QStringLiteral("backend")).toString().trimmed();
    const QString modelArg = args.value(QStringLiteral("model")).toString().trimmed();
    const QString voiceArg = args.value(QStringLiteral("voice")).toString().trimmed();
    if (args.contains(QStringLiteral("speaker_id")) && !wantedBackend.isEmpty() && wantedBackend != QLatin1String("piper")) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"speaker_id\" only applies to Piper multi-speaker voices. For Coqui use \"voice\" (speaker name/id)."));
        return false;
    }
    if (!modelArg.isEmpty() && wantedBackend.isEmpty() && !plan.cloning) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"model\" needs an explicit backend (\"coqui\" or \"cloud\") so the model namespace is unambiguous."));
        return false;
    }

    const std::vector<Backend> backends = detectBackends();
    auto findBackend = [&backends](const QString &id) -> const Backend * {
        for (const Backend &b : backends) {
            if (b.id == id) {
                return &b;
            }
        }
        return nullptr;
    };

    QString backendId = wantedBackend;
    if (backendId.isEmpty()) {
        if (plan.cloning) {
            backendId = QStringLiteral("coqui");
        } else if (voiceArg.endsWith(QLatin1String(".onnx"), Qt::CaseInsensitive)) {
            backendId = QStringLiteral("piper");
        } else {
            // Local autodetect only, quality first. Piper needs a
            // resolvable voice; Coqui needs a cached model (downloads
            // stay opt-in even here); espeak-ng always works.
            const Backend *piper = findBackend(QStringLiteral("piper"));
            const Backend *coqui = findBackend(QStringLiteral("coqui"));
            const Backend *espeak = findBackend(QStringLiteral("espeak-ng"));
            if (piper && piper->available && (!piperVoices().empty() || !voiceArg.isEmpty())) {
                backendId = QStringLiteral("piper");
            } else if (coqui && coqui->available && !coquiModels().empty()) {
                backendId = QStringLiteral("coqui");
            } else if (espeak && espeak->available) {
                backendId = QStringLiteral("espeak-ng");
            } else if (piper && piper->available) {
                backendId = QStringLiteral("piper"); // resolvePiper teaches the missing voice
            } else if (coqui && coqui->available) {
                backendId = QStringLiteral("coqui"); // resolveCoqui teaches model/download
            } else {
                QJsonObject extra;
                extra.insert(QStringLiteral("backends"), backendsJson(backends));
                error = codedError(QStringLiteral("no_backend"), noBackendMessage(), extra);
                return false;
            }
            if (plan.allowCloud) {
                plan.warnings.append(QStringLiteral("allow_cloud=true noted, but autodetect stays local; pass backend=\"cloud\" explicitly for cloud."));
            }
        }
    }
    const Backend *backend = findBackend(backendId);
    if (!backend) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("Unknown backend \"%1\". Valid: piper, coqui, espeak-ng, cloud (or omit to autodetect locally).")
                               .arg(backendId));
        return false;
    }
    if (plan.cloning && backendId != QLatin1String("coqui")) {
        error = codedError(QStringLiteral("cloning_unsupported_backend"),
                           QStringLiteral("Voice cloning runs locally with Coqui XTTS only; backend \"%1\" cannot clone, and reference audio is "
                                          "never uploaded to a cloud endpoint. Use backend=\"coqui\" (or omit backend) with the consent fields, "
                                          "or drop reference_audio_path.")
                               .arg(backendId));
        return false;
    }
    if (backendId != QLatin1String("cloud") && !backend->available) {
        QJsonObject extra;
        extra.insert(QStringLiteral("backends"), backendsJson(backends));
        error = codedError(QStringLiteral("no_backend"),
                           QStringLiteral("Backend \"%1\" is not available: %2. %3").arg(backend->id, backend->detail, noBackendMessage()), extra);
        return false;
    }
    plan.backend = backendId;
    bool ok = false;
    if (backendId == QLatin1String("piper")) {
        ok = resolvePiper(args, *backend, plan, error);
    } else if (backendId == QLatin1String("espeak-ng")) {
        ok = resolveEspeak(args, *backend, plan, error);
    } else if (backendId == QLatin1String("coqui")) {
        ok = resolveCoqui(args, *backend, plan, error);
    } else {
        ok = resolveCloud(args, plan, error);
    }
    if (!ok) {
        return false;
    }
    if (args.contains(QStringLiteral("speaker_id")) && backendId != QLatin1String("piper")) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"speaker_id\" only applies to Piper multi-speaker voices. For Coqui use \"voice\" (speaker name/id)."));
        return false;
    }

    if (!resolveDestination(args, plan, error)) {
        return false;
    }

    plan.ffmpeg = ffmpegProgram();
    plan.atempo = (backendId == QLatin1String("coqui") || backendId == QLatin1String("cloud"))
        && std::abs(plan.speed - 1.0) > 0.001;
    plan.needsFfmpeg = plan.segments.size() > 1 || plan.timed || plan.atempo;
    if (plan.needsFfmpeg && plan.ffmpeg.isEmpty()) {
        error = codedError(QStringLiteral("no_ffmpeg"),
                           QStringLiteral("ffmpeg was not found (Kdenlive ffmpegpath setting / PATH); %1 needs it to mix/normalize segments. "
                                          "Install ffmpeg or fix the setting, then retry. A single untimed segment at speed 1 works without it.")
                               .arg(plan.timed ? QStringLiteral("timed dubbing") : QStringLiteral("multi-segment synthesis")));
        return false;
    }
    return true;
}

QJsonObject planJson(const Plan &plan)
{
    QJsonObject out;
    out.insert(QStringLiteral("backend"), plan.backend);
    out.insert(QStringLiteral("voice"), plan.voice);
    if (!plan.model.isEmpty()) {
        out.insert(QStringLiteral("model"), plan.model);
    }
    out.insert(QStringLiteral("language"), plan.language.isEmpty() ? QJsonValue() : QJsonValue(plan.language));
    out.insert(QStringLiteral("speed"), plan.speed);
    out.insert(QStringLiteral("segment_count"), int(plan.segments.size()));
    out.insert(QStringLiteral("total_chars"), plan.totalChars);
    out.insert(QStringLiteral("timed"), plan.timed);
    out.insert(QStringLiteral("cloning"), plan.cloning);
    out.insert(QStringLiteral("cloud"), plan.backend == QLatin1String("cloud"));
    out.insert(QStringLiteral("destination"), plan.destination);
    out.insert(QStringLiteral("output_path"), plan.outputPath);
    out.insert(QStringLiteral("overwrite"), plan.overwrite);
    if (plan.destination == QLatin1String("clip")) {
        out.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(plan.trackId)));
        out.insert(QStringLiteral("frame"), plan.frame < 0 ? QJsonValue() : QJsonValue(plan.frame));
        out.insert(QStringLiteral("append"), plan.frame < 0);
        out.insert(QStringLiteral("insert_mode"), plan.insertMode);
    }
    if (!plan.warnings.isEmpty()) {
        out.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(plan.warnings));
    }
    return out;
}

// ------------------------------------------------------------------ job

struct Job {
    QString id;
    QString state = QStringLiteral("queued"); // queued|synthesizing|mixing|applying|done|error|cancelled
    Plan plan;
    double progress = 0;
    double lastMirroredProgress = -2;
    QString error;
    QString logTail;
    std::shared_ptr<QTemporaryDir> tmp;
    QStringList partPaths;
    int partIndex = 0;
    QProcess *process = nullptr;
    QTimer *timer = nullptr;
    QNetworkAccessManager *network = nullptr;
    QNetworkReply *reply = nullptr;
    QString stagingPath;
    bool keepStaging = false; // finalize failed: staging holds the only copy
    double durationSeconds = -1;
    QString binId; // bin:<uuid> once imported/reused
    QString binSessionId;
    bool reusedBinClip = false;
    bool clipLoading = false;
    int clipSessionId = -1;
    int appliedTrackId = -1;
    int appliedStartFrame = -1;
    int appliedDurationFrames = -1;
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

void setProgress(const std::shared_ptr<Job> &job, double progress, const QString &message)
{
    job->progress = qBound(0.0, progress, 1.0);
    if (job->progress == job->lastMirroredProgress) {
        return;
    }
    job->lastMirroredProgress = job->progress;
    JobRegistry::instance().updateProgress(job->id, job->progress, message);
}

QJsonObject resultJson(const Job &job)
{
    QJsonObject out;
    out.insert(QStringLiteral("backend"), job.plan.backend);
    out.insert(QStringLiteral("voice"), job.plan.voice);
    if (!job.plan.model.isEmpty()) {
        out.insert(QStringLiteral("model"), job.plan.model);
    }
    out.insert(QStringLiteral("language"), job.plan.language.isEmpty() ? QJsonValue() : QJsonValue(job.plan.language));
    out.insert(QStringLiteral("speed"), job.plan.speed);
    out.insert(QStringLiteral("segment_count"), int(job.plan.segments.size()));
    out.insert(QStringLiteral("timed"), job.plan.timed);
    out.insert(QStringLiteral("cloning"), job.plan.cloning);
    out.insert(QStringLiteral("destination"), job.plan.destination);
    out.insert(QStringLiteral("output_path"), job.plan.outputPath);
    out.insert(QStringLiteral("fps"), job.plan.fps.json());
    if (job.durationSeconds >= 0) {
        out.insert(QStringLiteral("duration_seconds"), job.durationSeconds);
        out.insert(QStringLiteral("duration_frames"), job.plan.fps.frames(job.durationSeconds));
    }
    if (!job.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.binId);
        out.insert(QStringLiteral("reused_existing_bin_clip"), job.reusedBinClip);
        out.insert(QStringLiteral("clip_loading"), job.clipLoading);
    }
    if (job.clipSessionId >= 0) {
        const QString persistent = existingPersistentId(QStringLiteral("clip"), job.clipSessionId);
        out.insert(QStringLiteral("clip_id"),
                   persistent.isEmpty() ? QString(QLatin1String("clip:") + QString::number(job.clipSessionId))
                                        : (persistent.startsWith(QLatin1String("clip:")) ? persistent
                                                                                         : QString(QLatin1String("clip:") + persistent)));
        out.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(job.appliedTrackId)));
        out.insert(QStringLiteral("start_frame"), job.appliedStartFrame);
        out.insert(QStringLiteral("clip_duration_frames"), job.appliedDurationFrames);
    }
    if (!job.plan.warnings.isEmpty()) {
        out.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(job.plan.warnings));
    }
    return out;
}

void requestCancel(const std::shared_ptr<Job> &job); // defined after finishJob

void finishJob(const std::shared_ptr<Job> &job, const QString &state, const QString &error = QString())
{
    if (job->state == QLatin1String("done") || job->state == QLatin1String("error") || job->state == QLatin1String("cancelled")) {
        return; // terminal is final (cancel racing completion)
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
    if (job->reply) {
        job->reply->deleteLater();
        job->reply = nullptr;
    }
    if (job->network) {
        job->network->deleteLater();
        job->network = nullptr;
    }
    if (state != QLatin1String("done") && !job->stagingPath.isEmpty() && !job->keepStaging) {
        QFile::remove(job->stagingPath);
    }
    auto &registry = JobRegistry::instance();
    if (state == QLatin1String("done")) {
        QJsonObject result = resultJson(*job);
        result.insert(QStringLiteral("hint"), QStringLiteral("Full result via ai_voice action \"result\" with this job_id."));
        registry.complete(job->id, result, QStringLiteral("voice synthesis done"));
    } else if (state == QLatin1String("error")) {
        QJsonObject result = resultJson(*job);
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
    if (job->reply) {
        job->reply->abort();
    }
    finishJob(job, QStringLiteral("cancelled"));
}

bool jobActive(const std::shared_ptr<Job> &job)
{
    return job->state != QLatin1String("done") && job->state != QLatin1String("error") && job->state != QLatin1String("cancelled");
}

// One QProcess step with stdin text, merged log, hard timeout.
void startProcess(const std::shared_ptr<Job> &job, const QString &program, const QStringList &arguments, const QByteArray &stdinData,
                  int timeoutMs, const QString &timeoutHint,
                  const std::function<void(int, QProcess::ExitStatus)> &onFinished)
{
    auto *process = new QProcess();
    job->process = process;
    process->setProcessChannelMode(QProcess::MergedChannels);
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [job, process]() {
        appendLog(*job, QString::fromUtf8(process->readAllStandardOutput()));
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [job, onFinished](int exitCode, QProcess::ExitStatus status) {
                         if (!jobActive(job)) {
                             return;
                         }
                         if (job->timer) {
                             job->timer->stop();
                         }
                         onFinished(exitCode, status);
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job](QProcess::ProcessError processError) {
        if (processError == QProcess::FailedToStart && jobActive(job)) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Failed to start %1 process. Check the backend install (ai_voice action \"backends\"). Log: %2")
                          .arg(job->plan.backend, job->logTail.right(500)));
        }
    });
    auto *timer = new QTimer();
    job->timer = timer;
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [job, process, timeoutHint]() {
        process->kill();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Voice synthesis timed out and was killed. %1 Log tail: %2").arg(timeoutHint, job->logTail.right(500)));
    });
    timer->start(timeoutMs);
    process->setProcessEnvironment(scrubbedChildEnvironment());
    process->start(program, arguments);
    if (!stdinData.isEmpty()) {
        process->write(stdinData);
    }
    process->closeWriteChannel();
}

void runNextPart(const std::shared_ptr<Job> &job);
void mixParts(const std::shared_ptr<Job> &job);
void applyResult(const std::shared_ptr<Job> &job);

QString partPath(const std::shared_ptr<Job> &job, int index)
{
    return QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("part-%1.wav").arg(index));
}

void partDone(const std::shared_ptr<Job> &job, const QString &path)
{
    if (!looksLikeWav(path)) {
        QString hint;
        if (job->plan.backend == QLatin1String("coqui")
            && (job->logTail.contains(QLatin1String("license"), Qt::CaseInsensitive)
                || job->logTail.contains(QLatin1String("Terms"), Qt::CaseInsensitive)
                || job->logTail.contains(QLatin1String("CPML"), Qt::CaseInsensitive))) {
            hint = QStringLiteral(" The log mentions model license terms: run the Coqui `tts` command once in a terminal to review/accept "
                                  "them yourself; MCP never accepts licenses on the user's behalf.");
        }
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("%1 produced no valid WAV for segment %2.%3 Log tail: %4")
                      .arg(job->plan.backend)
                      .arg(job->partIndex)
                      .arg(hint, job->logTail.right(800)));
        return;
    }
    job->partPaths.append(path);
    ++job->partIndex;
    setProgress(job, 0.8 * double(job->partIndex) / double(qMax(1, int(job->plan.segments.size()))),
                QStringLiteral("synthesizing (%1, segment %2/%3)")
                    .arg(job->plan.backend)
                    .arg(job->partIndex)
                    .arg(int(job->plan.segments.size())));
    runNextPart(job);
}

void synthCloudPart(const std::shared_ptr<Job> &job, const SegmentInput &segment, const QString &path)
{
    const CloudConfig config = cloudConfig();
    if (!config.configured) {
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Cloud TTS configuration disappeared before synthesis (%1). Nothing was sent.").arg(config.detail));
        return;
    }
    if (!job->network) {
        job->network = new QNetworkAccessManager();
    }
    QNetworkRequest request(QUrl(config.endpoint));
    request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    request.setRawHeader("Authorization", QByteArray("Bearer ") + config.apiKey.toUtf8());
    // Never follow a redirect with the Authorization header attached.
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    QJsonObject payload;
    payload.insert(QStringLiteral("model"), job->plan.model);
    payload.insert(QStringLiteral("voice"), job->plan.voice);
    payload.insert(QStringLiteral("input"), segment.text);
    payload.insert(QStringLiteral("response_format"), QStringLiteral("wav"));
    // Speed is applied locally with ffmpeg (atempo) so endpoints that
    // reject unknown fields still work; the text is the only user
    // content sent, to the user-configured endpoint only.
    const QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    QNetworkReply *reply = job->network->post(request, body);
    job->reply = reply;
    auto *timer = new QTimer();
    job->timer = timer;
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [job, reply]() {
        reply->abort();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Cloud TTS request timed out and was aborted. Retry, or use a local backend (ai_voice action \"backends\")."));
    });
    timer->start(kCloudTimeoutMs);
    QObject::connect(reply, &QNetworkReply::finished, reply, [job, reply, path]() {
        if (!jobActive(job)) {
            return;
        }
        if (job->timer) {
            job->timer->stop();
        }
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError || httpStatus < 200 || httpStatus >= 300) {
            // Provider error bodies can echo request details; report
            // status only, never the body or the key.
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Cloud TTS endpoint returned HTTP %1 (%2). Check the model/voice names and the user-configured "
                                     "endpoint/key, or use a local backend.")
                          .arg(httpStatus)
                          .arg(reply->errorString()));
            return;
        }
        if (data.size() > kMaxCloudAudioBytes) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Cloud TTS returned %1 bytes, over the %2 byte cap; refusing to write it. Split the text into segments.")
                          .arg(data.size())
                          .arg(kMaxCloudAudioBytes));
            return;
        }
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) {
            finishJob(job, QStringLiteral("error"), QStringLiteral("Could not write synthesized audio to %1.").arg(path));
            return;
        }
        file.close();
        job->reply = nullptr;
        reply->deleteLater();
        partDone(job, path);
    });
}

void runNextPart(const std::shared_ptr<Job> &job)
{
    if (!jobActive(job)) {
        return;
    }
    if (job->partIndex >= int(job->plan.segments.size())) {
        mixParts(job);
        return;
    }
    job->state = QStringLiteral("synthesizing");
    const SegmentInput &segment = job->plan.segments.at(size_t(job->partIndex));
    const QString path = partPath(job, job->partIndex);
    const Plan &plan = job->plan;

    if (plan.backend == QLatin1String("cloud")) {
        synthCloudPart(job, segment, path);
        return;
    }
    QStringList arguments;
    QByteArray stdinData;
    QString timeoutHint;
    if (plan.backend == QLatin1String("piper")) {
        arguments = {QStringLiteral("--model"), plan.voicePath, QStringLiteral("--output_file"), path,
                     QStringLiteral("--length-scale"), QString::number(1.0 / plan.speed, 'f', 4)};
        if (plan.speakerId >= 0) {
            arguments << QStringLiteral("--speaker") << QString::number(plan.speakerId);
        }
        stdinData = (segment.text + QLatin1Char('\n')).toUtf8();
        timeoutHint = QStringLiteral("Try a shorter segment or a lighter Piper voice (low/medium quality).");
    } else if (plan.backend == QLatin1String("espeak-ng")) {
        const int wpm = qBound(80, int(std::llround(175.0 * plan.speed)), 450);
        arguments = {QStringLiteral("-s"), QString::number(wpm), QStringLiteral("-w"), path};
        if (plan.voice != QLatin1String("default")) {
            arguments.prepend(plan.voice);
            arguments.prepend(QStringLiteral("-v"));
        }
        stdinData = (segment.text + QLatin1Char('\n')).toUtf8();
        timeoutHint = QStringLiteral("espeak-ng is normally instant; check the voice name with ai_voice action \"voices\".");
    } else { // coqui
        arguments = {QStringLiteral("--text=") + segment.text, QStringLiteral("--model_name=") + plan.model,
                     QStringLiteral("--out_path=") + path};
        if (plan.cloning) {
            arguments << QStringLiteral("--speaker_wav=") + plan.referencePath;
        } else if (!plan.voice.isEmpty()) {
            arguments << QStringLiteral("--speaker_idx=") + plan.voice;
        }
        if (plan.model.contains(QLatin1String("xtts")) || plan.model.contains(QLatin1String("your_tts"))) {
            if (!plan.language.isEmpty()) {
                arguments << QStringLiteral("--language_idx=") + plan.language;
            }
        }
        timeoutHint = QStringLiteral("Coqui first run loads PyTorch and may download the model; pre-download it or use piper/espeak-ng for speed.");
    }
    startProcess(job, plan.program, arguments, stdinData, kSynthTimeoutMs, timeoutHint,
                 [job, path](int exitCode, QProcess::ExitStatus status) {
                     if (status == QProcess::CrashExit || exitCode != 0) {
                         QString hint;
                         if (job->plan.backend == QLatin1String("coqui")
                             && (job->logTail.contains(QLatin1String("license"), Qt::CaseInsensitive)
                                 || job->logTail.contains(QLatin1String("CPML"), Qt::CaseInsensitive))) {
                             hint = QStringLiteral(" The log mentions model license terms: run the Coqui `tts` command once in a terminal "
                                                   "to review/accept them yourself; MCP never accepts licenses on the user's behalf.");
                         }
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("%1 failed on segment %2 (exit %3).%4 Log tail: %5")
                                       .arg(job->plan.backend)
                                       .arg(job->partIndex)
                                       .arg(exitCode)
                                       .arg(hint, job->logTail.right(800)));
                         return;
                     }
                     partDone(job, path);
                 });
}

QString atempoFilter(double speed)
{
    // ffmpeg atempo accepts 0.5..100 per instance; chain for slower.
    QStringList stages;
    double remaining = speed;
    while (remaining < 0.5) {
        stages.append(QStringLiteral("atempo=0.5"));
        remaining /= 0.5;
    }
    stages.append(QStringLiteral("atempo=%1").arg(QString::number(remaining, 'f', 4)));
    return stages.join(QLatin1Char(','));
}

void mixParts(const std::shared_ptr<Job> &job)
{
    job->state = QStringLiteral("mixing");
    setProgress(job, 0.85, QStringLiteral("mixing segments (ffmpeg)"));
    const Plan &plan = job->plan;
    job->stagingPath = plan.outputPath + QStringLiteral(".tmp-") + job->id.mid(4, 8) + QStringLiteral(".wav");

    auto finalizeFile = [job]() {
        // Only an explicitly confirmed overwrite may replace a file.
        // A file that appeared at output_path while synthesis ran
        // (another job, the user, an export) was never confirmed for
        // destruction, so keep both and fail honestly (onda 3 a07).
        if (QFileInfo::exists(job->plan.outputPath) && !job->plan.overwrite) {
            job->keepStaging = true;
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("%1 appeared while synthesis ran and overwrite was not confirmed, so it was not replaced. "
                                     "The synthesized audio is at %2; move it manually or rerun with overwrite=true.")
                          .arg(job->plan.outputPath, job->stagingPath));
            return;
        }
        if (QFileInfo::exists(job->plan.outputPath) && !QFile::remove(job->plan.outputPath)) {
            job->keepStaging = true;
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Could not replace existing %1 (locked by another program?). The synthesized audio is at %2.")
                          .arg(job->plan.outputPath, job->stagingPath));
            return;
        }
        if (!QFile::rename(job->stagingPath, job->plan.outputPath)) {
            job->keepStaging = true;
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Could not move synthesized audio to %1. It is at %2.").arg(job->plan.outputPath, job->stagingPath));
            return;
        }
        job->stagingPath.clear();
        job->durationSeconds = wavDurationSeconds(job->plan.outputPath);
        applyResult(job);
    };

    if (plan.ffmpeg.isEmpty()) {
        // Single untimed segment at native speed (enforced in plan):
        // the backend WAV is already the output.
        if (!QFile::copy(job->partPaths.first(), job->stagingPath)) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Could not copy synthesized audio to %1 (disk full or permissions?).").arg(job->stagingPath));
            return;
        }
        finalizeFile();
        return;
    }

    QStringList arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y")};
    for (const QString &part : job->partPaths) {
        arguments << QStringLiteral("-i") << part;
    }
    const QString tempo = plan.atempo ? atempoFilter(plan.speed) : QString();
    QString filter;
    if (job->partPaths.size() == 1) {
        filter = QStringLiteral("[0:a]");
        if (!tempo.isEmpty()) {
            filter += tempo + QLatin1Char(',');
        }
        filter += QStringLiteral("aresample=48000:out_chlayout=mono[out]");
    } else if (plan.timed) {
        QStringList labels;
        for (int i = 0; i < job->partPaths.size(); ++i) {
            const qint64 delayMs = plan.fps.frameToMs(plan.segments.at(size_t(i)).startFrame);
            filter += QStringLiteral("[%1:a]").arg(i);
            if (!tempo.isEmpty()) {
                filter += tempo + QLatin1Char(',');
            }
            filter += QStringLiteral("aresample=48000:out_chlayout=mono,adelay=%1[a%2];").arg(delayMs).arg(i);
            labels.append(QStringLiteral("[a%1]").arg(i));
        }
        filter += labels.join(QString())
            + QStringLiteral("amix=inputs=%1:normalize=0,aresample=48000:out_chlayout=mono[out]").arg(job->partPaths.size());
    } else {
        QStringList labels;
        for (int i = 0; i < job->partPaths.size(); ++i) {
            filter += QStringLiteral("[%1:a]").arg(i);
            if (!tempo.isEmpty()) {
                filter += tempo + QLatin1Char(',');
            }
            filter += QStringLiteral("aresample=48000:out_chlayout=mono[a%1];").arg(i);
            labels.append(QStringLiteral("[a%1]").arg(i));
        }
        filter += labels.join(QString())
            + QStringLiteral("concat=n=%1:v=0:a=1[out]").arg(job->partPaths.size());
    }
    arguments << QStringLiteral("-filter_complex") << filter << QStringLiteral("-map") << QStringLiteral("[out]")
              << QStringLiteral("-ac") << QStringLiteral("1") << QStringLiteral("-ar") << QStringLiteral("48000")
              << QStringLiteral("-c:a") << QStringLiteral("pcm_s16le") << job->stagingPath;
    startProcess(job, plan.ffmpeg, arguments, QByteArray(), kMixTimeoutMs,
                 QStringLiteral("Try fewer/shorter segments."),
                 [job, finalizeFile](int exitCode, QProcess::ExitStatus status) {
                     if (status == QProcess::CrashExit || exitCode != 0 || !looksLikeWav(job->stagingPath)) {
                         finishJob(job, QStringLiteral("error"),
                                   QStringLiteral("ffmpeg could not mix the synthesized segments (exit %1). Log tail: %2")
                                       .arg(exitCode)
                                       .arg(job->logTail.right(800)));
                         return;
                     }
                     finalizeFile();
                 });
}

// Apply the finished .wav to the project: import into the bin and,
// for destination=clip, insert on the audio track, as ONE undo step
// through runMutation (permission + audit + macro + rollback). The
// file stays on disk whatever happens here; failures say so and teach
// the manual bin_import/clip_insert path.
void applyResult(const std::shared_ptr<Job> &job)
{
    if (!jobActive(job)) {
        return;
    }
    if (job->plan.destination == QLatin1String("file")) {
        finishJob(job, QStringLiteral("done"));
        return;
    }
    job->state = QStringLiteral("applying");
    setProgress(job, 0.92, QStringLiteral("importing into project bin"));

    KdenliveDoc *doc = pCore ? pCore->currentDoc() : nullptr;
    if (!doc || doc->uuid() != job->plan.projectUuid
        || (!job->plan.projectPath.isEmpty() && doc->url().toLocalFile() != job->plan.projectPath)) {
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Synthesis finished and the audio is at %1, but the project changed or closed during the job, so it was "
                                 "not imported. Reopen the project and bin_import that file.")
                      .arg(job->plan.outputPath));
        return;
    }
    if (job->plan.hasExpectedRevision
        && quint64(qMax(0.0, job->plan.expectedRevision)) != currentRevision()) {
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Synthesis finished and the audio is at %1, but the project revision moved during the job "
                                 "(expected_revision %2, current %3), so it was not applied. Re-read the timeline, then bin_import the "
                                 "file (and clip_insert it) or rerun ai_voice.")
                      .arg(job->plan.outputPath)
                      .arg(qint64(job->plan.expectedRevision))
                      .arg(currentRevision()));
        return;
    }

    QJsonObject applyArgs;
    applyArgs.insert(QStringLiteral("action"), QStringLiteral("start"));
    applyArgs.insert(QStringLiteral("destination"), job->plan.destination);
    applyArgs.insert(QStringLiteral("output_path"), job->plan.outputPath);
    // No overwrite/confirm_token here: replacing the file was gated at
    // start; this step only mutates the document.
    ToolResult applied = runMutation(QStringLiteral("ai_voice"), applyArgs, [job](bool dryRun) -> ToolResult {
        Q_UNUSED(dryRun)
        auto model = pCore->projectItemModel();
        if (!model) {
            return codedError(QStringLiteral("no_project"), QStringLiteral("Project bin is not available."));
        }
        // Reuse an existing bin clip for the same file (overwrite
        // rerun) instead of importing a duplicate.
        QString binSessionId;
        if (model->urlExists(job->plan.outputPath)) {
            for (const QString &id : model->getAllClipIds()) {
                auto clip = model->getClipByBinID(id);
                if (clip && QDir::cleanPath(clip->url()) == job->plan.outputPath) {
                    binSessionId = id;
                    job->reusedBinClip = true;
                    break;
                }
            }
        }
        if (binSessionId.isEmpty()) {
            Fun undo = []() { return true; };
            Fun redo = []() { return true; };
            binSessionId = ClipCreator::createClipFromFile(job->plan.outputPath, job->plan.folderId, model, undo, redo);
            if (binSessionId.isEmpty() || binSessionId == QLatin1String("-1")) {
                return codedError(QStringLiteral("import_failed"),
                                  QStringLiteral("Importing %1 into the bin failed (unsupported or unreadable audio?). The file is kept; "
                                                 "probe it with media_probe and bin_import it manually.")
                                      .arg(job->plan.outputPath));
            }
            pCore->pushUndo(undo, redo, QStringLiteral("AI voice"));
        }
        job->binSessionId = binSessionId;
        if (auto clip = model->getClipByBinID(binSessionId)) {
            const QString controlUuid = normalizeUuidString(clip->getControlUuid());
            job->binId = QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
        }

        // Wait for the clip to finish loading before inserting (same
        // bounded event pump as bin_import; reentrant mutations fail
        // fast with busy through runMutation's guard).
        QElapsedTimer timer;
        timer.start();
        auto clipStatus = [&model, &binSessionId]() {
            auto clip = model->getClipByBinID(binSessionId);
            return clip ? clip->clipStatus() : FileStatus::StatusMissing;
        };
        while (clipStatus() == FileStatus::StatusWaiting && timer.elapsed() < kApplyWaitMs && jobActive(job)) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QThread::msleep(10);
        }
        if (!jobActive(job)) {
            return codedError(QStringLiteral("cancelled"), QStringLiteral("Cancelled while applying; the bin import was rolled back."));
        }
        job->clipLoading = clipStatus() == FileStatus::StatusWaiting;
        if (job->durationSeconds < 0) {
            if (auto clip = model->getClipByBinID(binSessionId)) {
                const size_t frames = clip->frameDuration();
                if (frames > 0) {
                    job->durationSeconds = double(frames) / job->plan.fps.value();
                }
            }
        }
        if (job->plan.destination == QLatin1String("bin")) {
            QJsonObject out;
            out.insert(QStringLiteral("bin_id"), job->binId);
            return ToolResult::ok(out);
        }
        if (job->clipLoading || clipStatus() == FileStatus::StatusMissing) {
            return codedError(QStringLiteral("clip_not_ready"),
                              QStringLiteral("The synthesized clip did not finish loading in %1 ms, so it was not inserted (import rolled "
                                             "back; audio kept at %2). Wait for the bin to settle, bin_import the file and clip_insert it.")
                                  .arg(kApplyWaitMs)
                                  .arg(job->plan.outputPath));
        }

        KdenliveDoc *current = pCore->currentDoc();
        const std::shared_ptr<TimelineItemModel> timeline = current ? current->getTimeline(job->plan.sequenceUuid, true) : nullptr;
        if (!timeline || !timeline->isTrack(job->plan.trackId) || !timeline->isAudioTrack(job->plan.trackId)
            || timeline->trackIsLocked(job->plan.trackId)) {
            return codedError(QStringLiteral("stale_id"),
                              QStringLiteral("The target audio track changed or locked during synthesis, so the voice was not inserted "
                                             "(import rolled back; audio kept at %1). Re-list tracks with timeline_get, bin_import the file "
                                             "and clip_insert it on a current audio track.")
                                  .arg(job->plan.outputPath));
        }
        const int position = job->plan.frame >= 0 ? job->plan.frame : timeline->duration();
        const TimelineMode::EditMode previousMode = timeline->editMode();
        timeline->setEditMode(job->plan.insertMode == QLatin1String("insert") ? TimelineMode::InsertEdit
                                                                               : TimelineMode::OverwriteEdit);
        int newId = -1;
        const bool inserted = timeline->requestClipInsertion(binSessionId, job->plan.trackId, position, newId, true, false, false);
        timeline->setEditMode(previousMode);
        if (!inserted || newId < 0) {
            return codedError(QStringLiteral("insert_failed"),
                              QStringLiteral("Inserting the voice at frame %1 on track:%2 failed (overlap with locked/mixed content?). "
                                             "The whole apply was rolled back; audio kept at %3. bin_import it and clip_insert at a free "
                                             "frame/track, or rerun with insert_mode=\"insert\".")
                                  .arg(position)
                                  .arg(job->plan.trackId)
                                  .arg(job->plan.outputPath));
        }
        job->clipSessionId = newId;
        persistentIdFor(QStringLiteral("clip"), newId); // mint in mutation context; reads never mint
        job->appliedTrackId = timeline->getClipTrackId(newId);
        job->appliedStartFrame = timeline->getClipPosition(newId);
        job->appliedDurationFrames = timeline->getClipPlaytime(newId);
        QJsonObject out;
        out.insert(QStringLiteral("bin_id"), job->binId);
        out.insert(QStringLiteral("start_frame"), job->appliedStartFrame);
        return ToolResult::ok(out);
    });
    if (applied.isError) {
        if (!jobActive(job)) {
            return; // cancelled during the apply pump; already terminal
        }
        finishJob(job, QStringLiteral("error"),
                  applied.errorText.isEmpty() ? QStringLiteral("Applying the synthesized voice to the project failed; audio kept at %1.")
                                                    .arg(job->plan.outputPath)
                                              : applied.errorText);
        return;
    }
    if (job->plan.destination == QLatin1String("bin") && job->clipLoading) {
        job->plan.warnings.append(QStringLiteral("Bin clip still loading; poll bin_list for status \"ready\" before inserting it."));
    }
    finishJob(job, QStringLiteral("done"));
}

// ---------------------------------------------------------------- actions

ToolResult startJob(const QJsonObject &args)
{
    return runMutation(QStringLiteral("ai_voice"), args, [args](bool dryRun) -> ToolResult {
        Plan plan;
        ToolResult error;
        if (!resolvePlan(args, plan, error)) {
            // Dry run plans even with no backend installed (contract):
            // validation errors still teach, availability does not block.
            if (dryRun && error.structured.value(QStringLiteral("code")).toString() == QLatin1String("no_backend")) {
                QJsonObject planObj;
                planObj.insert(QStringLiteral("tool"), QStringLiteral("ai_voice"));
                planObj.insert(QStringLiteral("action"), QStringLiteral("start"));
                const QString wanted = args.value(QStringLiteral("backend")).toString().trimmed();
                planObj.insert(QStringLiteral("backend"), wanted.isEmpty() ? QStringLiteral("autodetect-local") : wanted);
                planObj.insert(QStringLiteral("backend_available"), false);
                QJsonObject out;
                out.insert(QStringLiteral("action"), QStringLiteral("start"));
                out.insert(QStringLiteral("dry_run"), true);
                out.insert(QStringLiteral("plan"), planObj);
                out.insert(QStringLiteral("backends"), error.structured.value(QStringLiteral("backends")));
                out.insert(QStringLiteral("note"),
                           QStringLiteral("Dry run: no voice backend is installed, so a real start would fail with no_backend; "
                                          "nothing synthesized, no file written, no job created."));
                return ToolResult::ok(out);
            }
            return error;
        }
        if (dryRun) {
            QJsonObject out = planJson(plan);
            QJsonObject planObj;
            planObj.insert(QStringLiteral("tool"), QStringLiteral("ai_voice"));
            planObj.insert(QStringLiteral("action"), QStringLiteral("start"));
            planObj.insert(QStringLiteral("backend"), plan.backend);
            out.insert(QStringLiteral("plan"), planObj);
            out.insert(QStringLiteral("action"), QStringLiteral("start"));
            out.insert(QStringLiteral("would_synthesize"), true);
            out.insert(QStringLiteral("note"),
                       QStringLiteral("Dry run: nothing synthesized, no file written, no job created. Repeat without dry_run to start."));
            return ToolResult::ok(out);
        }
        const QString parentDir = QFileInfo(plan.outputPath).absolutePath();
        if (!QDir().mkpath(parentDir)) {
            return codedError(QStringLiteral("io_error"),
                              QStringLiteral("Could not create output directory %1 (permissions?). Pick another output_path.").arg(parentDir));
        }
        auto job = std::make_shared<Job>();
        job->plan = plan;
        job->startedMs = QDateTime::currentMSecsSinceEpoch();
        job->tmp = std::make_shared<QTemporaryDir>();
        if (!job->tmp->isValid()) {
            return codedError(QStringLiteral("io_error"), QStringLiteral("Could not create a temporary directory for the voice job."));
        }
        {
            QJsonObject detail;
            detail.insert(QStringLiteral("backend"), plan.backend);
            detail.insert(QStringLiteral("voice"), plan.voice);
            detail.insert(QStringLiteral("destination"), plan.destination);
            detail.insert(QStringLiteral("output_path"), plan.outputPath);
            detail.insert(QStringLiteral("segment_count"), int(plan.segments.size()));
            detail.insert(QStringLiteral("cloning"), plan.cloning);
            detail.insert(QStringLiteral("cloud"), plan.backend == QLatin1String("cloud"));
            std::weak_ptr<Job> weak = job;
            job->id = JobRegistry::instance().create(QStringLiteral("ai_voice"), detail, [weak]() {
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
        JobRegistry::instance().markRunning(job->id, QStringLiteral("synthesizing (%1)").arg(plan.backend));
        // Start after this mutation returns: synthesis completion
        // applies through its own runMutation, which must not nest
        // inside the start call's macro/busy guard.
        QMetaObject::invokeMethod(
            QCoreApplication::instance(), [job]() { runNextPart(job); }, Qt::QueuedConnection);

        QJsonObject out = planJson(plan);
        out.insert(QStringLiteral("action"), QStringLiteral("start"));
        out.insert(QStringLiteral("job_id"), job->id);
        out.insert(QStringLiteral("state"), job->state);
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("Poll ai_voice action \"status\" with this job_id, then action \"result\" for output_path/bin_id/clip_id. "
                                  "The generic jobs tool also lists it (kind ai_voice)."));
        return ToolResult::ok(out);
    });
}

std::shared_ptr<Job> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (the job:<uuid> returned by ai_voice action \"start\")."));
        return nullptr;
    }
    auto it = jobs().find(jobId);
    if (it == jobs().end()) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No ai_voice job \"%1\" in this session (jobs are in-memory and pruned). Start a new one with "
                                          "ai_voice action \"start\".")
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
    out.insert(QStringLiteral("backend"), job.plan.backend);
    out.insert(QStringLiteral("voice"), job.plan.voice);
    out.insert(QStringLiteral("destination"), job.plan.destination);
    out.insert(QStringLiteral("output_path"), job.plan.outputPath);
    out.insert(QStringLiteral("progress"), job.progress);
    out.insert(QStringLiteral("elapsed_seconds"),
               double((job.finishedMs > 0 ? job.finishedMs : QDateTime::currentMSecsSinceEpoch()) - job.startedMs) / 1000.0);
    if (!job.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.binId);
    }
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    return out;
}

ToolResult voicesAction(const QJsonObject &args)
{
    const QString backendFilter = args.value(QStringLiteral("backend")).toString().trimmed();
    const QString languageFilter = args.value(QStringLiteral("language")).toString().trimmed().replace(QLatin1Char('_'), QLatin1Char('-'));
    if (!backendFilter.isEmpty() && backendFilter != QLatin1String("piper") && backendFilter != QLatin1String("coqui")
        && backendFilter != QLatin1String("espeak-ng") && backendFilter != QLatin1String("cloud")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown backend \"%1\". Valid: piper, coqui, espeak-ng, cloud (or omit for all).").arg(backendFilter));
    }
    auto wanted = [&backendFilter](const QString &id) { return backendFilter.isEmpty() || backendFilter == id; };
    QJsonArray voices;
    QStringList notes;

    if (wanted(QStringLiteral("piper"))) {
        for (const PiperVoice &voice : piperVoices()) {
            if (!languageFilter.isEmpty()) {
                const QString prefix = QString(languageFilter).replace(QLatin1Char('-'), QLatin1Char('_'));
                if (!voice.id.startsWith(prefix) && voice.languageCode.compare(prefix, Qt::CaseInsensitive) != 0) {
                    continue;
                }
            }
            QJsonObject entry;
            entry.insert(QStringLiteral("backend"), QStringLiteral("piper"));
            entry.insert(QStringLiteral("voice"), voice.id);
            entry.insert(QStringLiteral("path"), voice.path);
            if (!voice.languageCode.isEmpty()) {
                entry.insert(QStringLiteral("language"), QString(voice.languageCode).replace(QLatin1Char('_'), QLatin1Char('-')));
            }
            if (voice.sampleRate > 0) {
                entry.insert(QStringLiteral("sample_rate"), voice.sampleRate);
            }
            entry.insert(QStringLiteral("num_speakers"), voice.numSpeakers);
            voices.append(entry);
            if (voices.size() >= kMaxVoicesListed) {
                break;
            }
        }
        if (voices.isEmpty() && backendFilter == QLatin1String("piper")) {
            notes.append(QStringLiteral("No Piper voices found in %1. Download a voice .onnx + .onnx.json there, or pass voice as an .onnx path.")
                             .arg(piperVoiceDirs().join(QStringLiteral(", "))));
        }
    }
    if (wanted(QStringLiteral("espeak-ng")) && voices.size() < kMaxVoicesListed) {
        QString program = QStandardPaths::findExecutable(QStringLiteral("espeak-ng"));
        if (program.isEmpty()) {
            program = QStandardPaths::findExecutable(QStringLiteral("espeak"));
        }
        if (program.isEmpty()) {
            if (backendFilter == QLatin1String("espeak-ng")) {
                notes.append(QStringLiteral("espeak-ng is not on PATH; install the espeak-ng package."));
            }
        } else {
            for (const EspeakVoice &voice : espeakVoices(program)) {
                if (!languageFilter.isEmpty()
                    && !voice.id.startsWith(languageFilter.section(QLatin1Char('-'), 0, 0), Qt::CaseInsensitive)) {
                    continue;
                }
                QJsonObject entry;
                entry.insert(QStringLiteral("backend"), QStringLiteral("espeak-ng"));
                entry.insert(QStringLiteral("voice"), voice.id);
                entry.insert(QStringLiteral("name"), voice.name);
                entry.insert(QStringLiteral("language"), voice.id);
                voices.append(entry);
                if (voices.size() >= kMaxVoicesListed) {
                    break;
                }
            }
            const QStringList variants = espeakVariants();
            if (!variants.isEmpty()) {
                notes.append(QStringLiteral("espeak-ng variants can be appended to a voice, e.g. pt-BR+%1 (installed variants: %2).")
                                 .arg(variants.first(), variants.join(QStringLiteral(", "))));
            }
        }
    }
    if (wanted(QStringLiteral("coqui")) && voices.size() < kMaxVoicesListed) {
        for (const CoquiModel &model : coquiModels()) {
            if (!languageFilter.isEmpty() && !model.name.contains(QStringLiteral("/") + languageFilter.section(QLatin1Char('-'), 0, 0).toLower() + QStringLiteral("/"))
                && !model.name.contains(QLatin1String("multilingual"))) {
                continue;
            }
            QJsonObject entry;
            entry.insert(QStringLiteral("backend"), QStringLiteral("coqui"));
            entry.insert(QStringLiteral("voice"), model.name);
            entry.insert(QStringLiteral("kind"), QStringLiteral("model"));
            entry.insert(QStringLiteral("downloaded"), true);
            entry.insert(QStringLiteral("cloning"), model.cloning);
            entry.insert(QStringLiteral("path"), model.path);
            voices.append(entry);
            if (voices.size() >= kMaxVoicesListed) {
                break;
            }
        }
        notes.append(QStringLiteral("Coqui entries are downloaded models; multi-speaker models take voice=<speaker name/id> (speaker_idx), "
                                    "which cannot be enumerated without loading the model. XTTS cloning: reference_audio_path + consent fields."));
    }
    if (wanted(QStringLiteral("cloud"))) {
        const CloudConfig config = cloudConfig();
        notes.append(QStringLiteral("Cloud voices are provider-specific and not listed (no standard endpoint): pass voice/model per call "
                                    "or set MCPLIVE_TTS_CLOUD_VOICE/MODEL. Endpoint %1.")
                         .arg(config.detail));
    }

    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("voices"));
    out.insert(QStringLiteral("voices"), voices);
    out.insert(QStringLiteral("count"), int(voices.size()));
    if (!notes.isEmpty()) {
        out.insert(QStringLiteral("notes"), QJsonArray::fromStringList(notes));
    }
    return ToolResult::ok(out);
}

ToolResult aiVoice(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("backends"), backendsJson(detectBackends()));
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        const QString ffmpeg = ffmpegProgram();
        out.insert(QStringLiteral("ffmpeg"), ffmpeg.isEmpty() ? QJsonValue() : QJsonValue(ffmpeg));
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Autodetect is local-only (piper -> coqui -> espeak-ng). Cloud needs backend=\"cloud\" + allow_cloud=true "
                                  "per call and a user-configured endpoint/key. Cloning needs reference_audio_path + voice_cloning_consent=true "
                                  "+ consent_statement."));
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("voices")) {
        return voicesAction(args);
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
        if (!jobActive(job)) {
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
            QJsonObject extra = jobStatusJson(*job);
            extra.insert(QStringLiteral("result"), resultJson(*job));
            return codedError(QStringLiteral("synthesis_failed"), job->error, extra);
        }
        if (job->state == QLatin1String("cancelled")) {
            return codedError(QStringLiteral("cancelled"),
                              QStringLiteral("Job %1 was cancelled. Start a new synthesis with ai_voice action \"start\".").arg(job->id),
                              jobStatusJson(*job));
        }
        if (job->state != QLatin1String("done")) {
            return codedError(QStringLiteral("not_ready"),
                              QStringLiteral("Job %1 is still %2. Poll ai_voice action \"status\" until state is \"done\", then call \"result\".")
                                  .arg(job->id, job->state),
                              jobStatusJson(*job));
        }
        QJsonObject out = jobStatusJson(*job);
        out.insert(QStringLiteral("action"), action);
        const QJsonObject result = resultJson(*job);
        for (auto it = result.constBegin(); it != result.constEnd(); ++it) {
            out.insert(it.key(), it.value());
        }
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Frames are integer timeline frames at the project fps. Undo removes the bin/clip application in one step; "
                                  "the .wav file itself is not deleted by undo."));
        return ToolResult::ok(out);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_voice action '%1'. Valid actions: backends, voices, start, status, result, cancel.").arg(action));
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

} // namespace

void registerAiVoiceTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("backends: detected TTS backends. voices: installed voices/models (backend/language filter). "
                                             "start: begin async synthesis of text|segments -> job_id. status/result/cancel: by job_id."));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("backends"), QStringLiteral("voices"), QStringLiteral("start"),
                                                     QStringLiteral("status"), QStringLiteral("result"), QStringLiteral("cancel")});
    properties.insert(QStringLiteral("action"), action);
    QJsonObject text = prop(QStringLiteral("string"),
                            QStringLiteral("start: text to speak (plain text, no SSML). Mutually exclusive with segments. Long text is split "
                                           "into back-to-back chunks automatically."));
    text.insert(QStringLiteral("maxLength"), kMaxTextChars);
    properties.insert(QStringLiteral("text"), text);
    QJsonObject segmentItem;
    segmentItem.insert(QStringLiteral("type"), QStringLiteral("object"));
    QJsonObject segmentProps;
    QJsonObject segmentText = prop(QStringLiteral("string"), QStringLiteral("Line to speak."));
    segmentText.insert(QStringLiteral("maxLength"), kMaxSegmentChars);
    segmentProps.insert(QStringLiteral("text"), segmentText);
    QJsonObject segmentFrame = prop(QStringLiteral("integer"),
                                    QStringLiteral("Timeline frame where this line starts (project fps). All-or-none across segments; "
                                                   "omitted everywhere = back-to-back."));
    segmentFrame.insert(QStringLiteral("minimum"), 0);
    segmentProps.insert(QStringLiteral("start_frame"), segmentFrame);
    segmentItem.insert(QStringLiteral("properties"), segmentProps);
    segmentItem.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("text")});
    segmentItem.insert(QStringLiteral("additionalProperties"), false);
    QJsonObject segments = prop(QStringLiteral("array"),
                                QStringLiteral("start: dubbing lines [{text, start_frame?}] in start_frame order. Mutually exclusive with text."));
    segments.insert(QStringLiteral("items"), segmentItem);
    segments.insert(QStringLiteral("minItems"), 1);
    segments.insert(QStringLiteral("maxItems"), kMaxSegments);
    properties.insert(QStringLiteral("segments"), segments);
    QJsonObject backend = prop(QStringLiteral("string"),
                               QStringLiteral("Force a backend; omit to autodetect locally (piper -> coqui -> espeak-ng). \"cloud\" additionally "
                                              "needs allow_cloud=true and a user-configured endpoint/key; autodetect never uses cloud."));
    backend.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("piper"), QStringLiteral("coqui"), QStringLiteral("espeak-ng"),
                                                      QStringLiteral("cloud")});
    properties.insert(QStringLiteral("backend"), backend);
    properties.insert(QStringLiteral("voice"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Piper voice id (pt_BR-faber-medium) or .onnx path; espeak-ng voice/language (pt-BR, pt-BR+f2); "
                                          "Coqui speaker name/id; cloud voice name. See action \"voices\".")));
    properties.insert(QStringLiteral("language"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("BCP-47-ish code (\"pt-BR\", \"pt\", \"en\"). Picks a Piper/espeak voice by language; required for XTTS.")));
    QJsonObject speed = prop(QStringLiteral("number"), QStringLiteral("Speaking speed multiplier, 1 = normal (0.25..4)."));
    speed.insert(QStringLiteral("minimum"), 0.25);
    speed.insert(QStringLiteral("maximum"), 4.0);
    properties.insert(QStringLiteral("speed"), speed);
    QJsonObject speakerId = prop(QStringLiteral("integer"), QStringLiteral("Piper multi-speaker voice speaker index (0-based)."));
    speakerId.insert(QStringLiteral("minimum"), 0);
    speakerId.insert(QStringLiteral("maximum"), 999);
    properties.insert(QStringLiteral("speaker_id"), speakerId);
    properties.insert(QStringLiteral("model"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Coqui model name (tts_models/en/ljspeech/tacotron2-DDC) or cloud model name. Needs explicit backend "
                                          "(except cloning, which defaults to XTTS).")));
    properties.insert(QStringLiteral("reference_audio_path"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Voice cloning sample (wav/mp3/flac/ogg/m4a, inside allowed roots). Local Coqui XTTS only; requires "
                                          "voice_cloning_consent=true + consent_statement. Never uploaded.")));
    properties.insert(QStringLiteral("voice_cloning_consent"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Explicit consent to clone the reference voice. Required true with reference_audio_path.")));
    QJsonObject consentStatement = prop(QStringLiteral("string"),
                                        QStringLiteral("Rights basis for cloning, e.g. \"I am the speaker and consent to cloning my voice for "
                                                       "this video\". Required with reference_audio_path."));
    consentStatement.insert(QStringLiteral("maxLength"), 500);
    properties.insert(QStringLiteral("consent_statement"), consentStatement);
    properties.insert(QStringLiteral("allow_cloud"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Per-call opt-in to send the text to the user-configured cloud endpoint. Only with backend=\"cloud\". "
                                          "Default false.")));
    properties.insert(QStringLiteral("allow_model_download"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Allow Coqui to download the model on first use (network + model license). Default false: "
                                          "downloaded models only.")));
    properties.insert(QStringLiteral("output_path"),
                      prop(QStringLiteral("string"),
                           QStringLiteral(".wav output path inside allowed write roots. Omit for <project>/ai-voice/voice-<timestamp>.wav "
                                          "(destination bin/clip); required for destination=file.")));
    properties.insert(QStringLiteral("overwrite"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Replace an existing output_path. Default false (error if it exists); true is destructive and goes "
                                          "through the confirmation flow.")));
    QJsonObject destination = prop(QStringLiteral("string"),
                                   QStringLiteral("bin (default): import .wav into project bin. clip: bin + insert on audio track. "
                                                  "file: only write the .wav."));
    destination.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("bin"), QStringLiteral("clip"), QStringLiteral("file")});
    properties.insert(QStringLiteral("destination"), destination);
    properties.insert(QStringLiteral("folder_id"),
                      prop(QStringLiteral("string"), QStringLiteral("Bin folder for the imported clip (folder:<id> from bin_list); omit for bin root.")));
    properties.insert(QStringLiteral("sequence_id"),
                      prop(QStringLiteral("string"), QStringLiteral("destination=clip: sequence:<uuid>; omit for the active sequence.")));
    properties.insert(QStringLiteral("track_id"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("destination=clip: audio track track:<id> from timeline_get; omit for first unlocked audio track.")));
    QJsonObject frame = prop(QStringLiteral("integer"),
                             QStringLiteral("destination=clip: start frame on the timeline; omit to append at the end."));
    frame.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("frame"), frame);
    QJsonObject insertMode = prop(QStringLiteral("string"),
                                  QStringLiteral("destination=clip: overwrite (default) or insert (ripple existing clips right)."));
    insertMode.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("overwrite"), QStringLiteral("insert")});
    properties.insert(QStringLiteral("insert_mode"), insertMode);
    properties.insert(QStringLiteral("job_id"),
                      prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from ai_voice start (status/result/cancel).")));

    ToolDef def;
    def.name = QStringLiteral("ai_voice");
    def.title = QStringLiteral("AI voice (TTS / dubbing)");
    def.description = QStringLiteral("Text-to-speech and dubbing as an async job: backends/voices report what is really installed; "
                                     "start {text|segments[{text,start_frame?}], backend?, voice?, language?, speed?, destination?} -> job_id, poll "
                                     "status, fetch result {output_path, duration_frames, bin_id?, clip_id?, start_frame?}. Local Piper/espeak-ng/Coqui "
                                     "autodetect (never cloud automatically); cloud only with backend=cloud + allow_cloud=true + user-configured "
                                     "endpoint/key. Voice cloning (reference_audio_path) is local XTTS only and requires voice_cloning_consent=true + "
                                     "consent_statement. destination bin/clip applies on completion as one undo step; dry_run returns the resolved plan "
                                     "without synthesizing. With no backend installed it errors honestly with install steps.");
    def.inputSchema = mutationArgsSchema(properties, QJsonArray{QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), true);
    def.handler = [](const QJsonObject &args) {
        const QString action = args.value(QStringLiteral("action")).toString();
        if (action == QLatin1String("start")) {
            return aiVoice(args); // runMutation inside: permission + audit + dry_run
        }
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_voice"), args, error)) {
            auditLog(QStringLiteral("ai_voice"), args, false);
            return error;
        }
        ToolResult result = aiVoice(args);
        auditLog(QStringLiteral("ai_voice"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
