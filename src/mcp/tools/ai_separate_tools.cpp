/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_separate_tools.h"

#include "mcp/tools/ai_contract.h"

#include "bin/abstractprojectitem.h"
#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/docundostack.hpp"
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
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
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

#include <cmath>
#include <functional>
#include <utility>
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

constexpr int kExtractTimeoutMs = 300000;     // ffmpeg audio extraction
constexpr int kSeparateTimeoutMs = 7200000;   // separator ceiling: 2 h
constexpr int kImportWaitMs = 60000;          // bin clip loading before placement
constexpr int kMaxJobsKept = 32;

/** Concurrent separations allowed (demucs/UVR are CPU/GPU-heavy).
 *  Env override for farms, shared with transcribe/denoise. */
int maxConcurrentSeparations()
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

bool validToken(const QString &value, const QString &pattern)
{
    return QRegularExpression(pattern).match(value).hasMatch();
}

// Strict integer argument: QJsonValue::toInt() silently truncates
// 1.9 to 1 and maps out-of-range doubles (frame=1e20) to the default
// value, which placed stems at frame 0 instead of erroring (onda 3
// a07). Range-check the double before casting.
bool intArg(const QJsonObject &args, const QString &key, int minValue, int maxValue, int &out, ToolResult &error)
{
    const QJsonValue value = args.value(key);
    if (!value.isDouble() || !std::isfinite(value.toDouble()) || std::floor(value.toDouble()) != value.toDouble()
        || value.toDouble() < minValue || value.toDouble() > maxValue) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be an integer within [%2, %3], got %4.")
                               .arg(key)
                               .arg(minValue)
                               .arg(maxValue)
                               .arg(value.toDouble()));
        return false;
    }
    out = int(value.toDouble());
    return true;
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
                                  QStringLiteral("Pass either \"bin_id\" or \"path\" for ai_separate start, not both."));
        return source;
    }
    if (binId.isEmpty() && path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("ai_separate start needs \"bin_id\" (bin:<uuid> from bin_list) or \"path\" (media file inside the allowed roots)."));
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
                                  QStringLiteral("Bin clip %1 source file is missing on disk (%2). Relink it first (media_relink), then separate.")
                                      .arg(source.binId, source.path));
        return source;
    }
    source.ok = true;
    return source;
}

// --------------------------------------------------------------- backends
//
// Real detection only: an executable that exists (PATH lookup, or the
// MCPLIVE_* override naming one). Nothing is executed for detection
// (importing torch/tensorflow just to probe would take seconds and
// can download models); a broken install therefore surfaces as a job
// failure with the CLI log tail, never as fabricated stems. The UVR
// GUI ships no CLI, so "uvr" means the audio-separator CLI, which
// runs the UVR (MDX-Net / VR Arch) models.

struct Backend {
    QString id; // demucs | spleeter | uvr
    bool available = false;
    QString detail; // why available / what is missing
    QString program;
    QStringList models; // known model names (downloaded on first use)
    QStringList defaultStems;
};

Backend detectOne(const QString &id, const QString &envVar, const QString &exeName, const QString &installHint)
{
    Backend b;
    b.id = id;
    const QString override = QString::fromUtf8(qgetenv(envVar.toUtf8().constData())).trimmed();
    if (!override.isEmpty()) {
        const QFileInfo info(override);
        if (info.isFile() && info.isExecutable()) {
            b.program = info.absoluteFilePath();
            b.available = true;
            b.detail = QStringLiteral("%1 (from %2)").arg(b.program, envVar);
        } else {
            b.detail = QStringLiteral("%1 is set to '%2', which is not an executable file. Fix it or unset it to fall back to PATH lookup.")
                           .arg(envVar, override);
        }
        return b;
    }
    b.program = QStandardPaths::findExecutable(exeName);
    b.available = !b.program.isEmpty();
    b.detail = b.available ? b.program
                           : QStringLiteral("'%1' not on PATH (%2), or set %3 to its executable path").arg(exeName, installHint, envVar);
    return b;
}

std::vector<Backend> detectBackends()
{
    std::vector<Backend> out;
    {
        Backend b = detectOne(QStringLiteral("demucs"), QStringLiteral("MCPLIVE_DEMUCS"), QStringLiteral("demucs"),
                              QStringLiteral("pip install demucs"));
        b.models = {QStringLiteral("htdemucs"), QStringLiteral("htdemucs_ft"), QStringLiteral("htdemucs_6s"), QStringLiteral("hdemucs_mmi"),
                    QStringLiteral("mdx"), QStringLiteral("mdx_extra"), QStringLiteral("mdx_q"), QStringLiteral("mdx_extra_q")};
        b.defaultStems = {QStringLiteral("vocals"), QStringLiteral("drums"), QStringLiteral("bass"), QStringLiteral("other")};
        out.push_back(b);
    }
    {
        Backend b = detectOne(QStringLiteral("spleeter"), QStringLiteral("MCPLIVE_SPLEETER"), QStringLiteral("spleeter"),
                              QStringLiteral("pip install spleeter"));
        b.models = {QStringLiteral("2stems"), QStringLiteral("4stems"), QStringLiteral("5stems"),
                    QStringLiteral("2stems-16kHz"), QStringLiteral("4stems-16kHz"), QStringLiteral("5stems-16kHz")};
        b.defaultStems = {QStringLiteral("vocals"), QStringLiteral("drums"), QStringLiteral("bass"), QStringLiteral("other")};
        out.push_back(b);
    }
    {
        Backend b = detectOne(QStringLiteral("uvr"), QStringLiteral("MCPLIVE_UVR"), QStringLiteral("audio-separator"),
                              QStringLiteral("pip install \"audio-separator[cpu]\" for the UVR models; the UVR GUI itself has no CLI"));
        b.models = {QStringLiteral("UVR-MDX-NET-Inst_HQ_3.onnx"), QStringLiteral("UVR-MDX-NET-Voc_FT.onnx"),
                    QStringLiteral("UVR_MDXNET_KARA_2.onnx"), QStringLiteral("2_HP-UVR.pth")};
        b.defaultStems = {QStringLiteral("vocals"), QStringLiteral("instrumental")};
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
        entry.insert(QStringLiteral("models"), QJsonArray::fromStringList(b.models));
        entry.insert(QStringLiteral("default_stems"), QJsonArray::fromStringList(b.defaultStems));
        if (b.id == QLatin1String("demucs")) {
            entry.insert(QStringLiteral("stems_note"),
                         QStringLiteral("htdemucs_6s adds guitar+piano; stems [vocals,instrumental] (or either alone) use --two-stems=vocals."));
        } else if (b.id == QLatin1String("spleeter")) {
            entry.insert(QStringLiteral("stems_note"),
                         QStringLiteral("2stems = vocals+instrumental (accompaniment), 4stems = vocals/drums/bass/other, 5stems adds piano."));
        } else {
            entry.insert(QStringLiteral("stems_note"),
                         QStringLiteral("UVR models via audio-separator; this tool maps vocals/instrumental only (other UVR stem models are not mapped)."));
        }
        array.append(entry);
    }
    return array;
}

QString noBackendMessage()
{
    return QStringLiteral("No stem-separation backend is installed, so nothing was separated. Options: (1) pip install demucs (best quality; "
                          "htdemucs 4 stems, htdemucs_6s adds guitar/piano); (2) pip install spleeter (2/4/5 stems, CPU-friendly); "
                          "(3) pip install \"audio-separator[cpu]\" for UVR vocals/instrumental models (the UVR GUI has no CLI). "
                          "Or set MCPLIVE_DEMUCS / MCPLIVE_SPLEETER / MCPLIVE_UVR to an existing executable. "
                          "Call ai_separate action \"backends\" to see what was detected. First run may download the model.");
}

// ------------------------------------------------------------ stems/model
//
// Canonical stems: vocals, drums, bass, other, piano, guitar,
// instrumental. Aliases accompaniment / no_vocals -> instrumental
// (Spleeter / Demucs naming for the same complement stem).

QString canonicalStem(const QString &raw)
{
    const QString stem = raw.trimmed().toLower();
    if (stem == QLatin1String("accompaniment") || stem == QLatin1String("no_vocals") || stem == QLatin1String("instrumental")) {
        return QStringLiteral("instrumental");
    }
    static const QStringList known = {QStringLiteral("vocals"), QStringLiteral("drums"), QStringLiteral("bass"),
                                      QStringLiteral("other"), QStringLiteral("piano"), QStringLiteral("guitar")};
    return known.contains(stem) ? stem : QString();
}

/** Filename tokens a backend may use for a canonical stem (lowercase). */
QStringList stemFileTokens(const QString &stem)
{
    if (stem == QLatin1String("instrumental")) {
        return {QStringLiteral("no_vocals"), QStringLiteral("accompaniment"), QStringLiteral("instrumental")};
    }
    return {stem};
}

/** Stems a backend+model can produce in one run (canonical). */
QStringList producibleStems(const QString &backendId, const QString &model)
{
    if (backendId == QLatin1String("demucs")) {
        QStringList stems = {QStringLiteral("vocals"), QStringLiteral("drums"), QStringLiteral("bass"),
                             QStringLiteral("other"), QStringLiteral("instrumental")};
        if (model == QLatin1String("htdemucs_6s")) {
            stems << QStringLiteral("guitar") << QStringLiteral("piano");
        }
        return stems;
    }
    if (backendId == QLatin1String("spleeter")) {
        if (model.startsWith(QLatin1String("2stems"))) {
            return {QStringLiteral("vocals"), QStringLiteral("instrumental")};
        }
        QStringList stems = {QStringLiteral("vocals"), QStringLiteral("drums"), QStringLiteral("bass"), QStringLiteral("other")};
        if (model.startsWith(QLatin1String("5stems"))) {
            stems << QStringLiteral("piano");
        }
        return stems;
    }
    return {QStringLiteral("vocals"), QStringLiteral("instrumental")}; // uvr
}

struct Plan {
    Source source;
    Backend backend;
    QString model;
    QStringList stems; // canonical, requested order, deduplicated
    QString format = QStringLiteral("wav");
    QString device;
    QString outputDir;
    QStringList existingTargets; // stem files that would be overwritten
    int inFrame = -1;
    int outFrame = -1;
    Fps fps;
    bool addToBin = true;
    QString folderId = QStringLiteral("-1");
    bool placeOnTimeline = false;
    QUuid sequenceUuid;
    int firstTrackId = -1; // session id, -1 = first unlocked audio tracks
    int frame = 0;
    int timeoutMs = kSeparateTimeoutMs;
    QStringList notes;
};

QString stemTargetPath(const Plan &plan, const QString &stem)
{
    const QString base = QFileInfo(plan.source.path).completeBaseName();
    return QDir(plan.outputDir).absoluteFilePath(QStringLiteral("%1-%2.%3").arg(base, stem, plan.format));
}

// --------------------------------------------------------------- timeline

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QUuid uuid;
    QString error;
};

// Same sequence resolution as writetools_clips/audio (sequence_id
// optional, defaults to the active sequence), never loading anything.
ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore ? pCore->currentDoc() : nullptr;
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (project tool, action=open), then retry.");
        return out;
    }
    const QString sequenceId = args.value(QStringLiteral("sequence_id")).toString().trimmed();
    if (!sequenceId.isEmpty()) {
        QString uuidText = sequenceId;
        if (uuidText.startsWith(QLatin1String("sequence:"))) {
            uuidText = uuidText.mid(9);
        }
        out.uuid = QUuid(uuidText);
        if (out.uuid.isNull()) {
            out.error = QStringLiteral("sequence_id '%1' is not a valid sequence id. Use sequence:<uuid> as returned by the sequences tool.").arg(sequenceId);
            return out;
        }
    } else {
        out.uuid = out.doc->activeUuid;
        if (out.uuid.isNull() && !out.doc->getTimelinesUuids().isEmpty()) {
            out.uuid = out.doc->getTimelinesUuids().first();
        }
    }
    if (out.uuid.isNull()) {
        out.error = QStringLiteral("The open project has no sequence yet. Create one with the sequences tool, then retry.");
        return out;
    }
    out.model = out.doc->getTimeline(out.uuid, true);
    if (!out.model) {
        out.error = QStringLiteral("Sequence %1 is not loaded in the open project. List sequences with the sequences tool and pass a loaded sequence_id, or omit it for the active sequence.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces));
    }
    return out;
}

/** Successive unlocked audio tracks for @p count stems, starting at
 *  @p firstTrackId (session id) or at the first unlocked audio track.
 *  Order is TimelineModel::getTracksIds(true) order. */
bool selectAudioTracks(const std::shared_ptr<TimelineItemModel> &model, int firstTrackId, int count, QList<int> &tracks, QString &error)
{
    const QList<int> audio = model->getTracksIds(true);
    int startIndex = 0;
    if (firstTrackId >= 0) {
        startIndex = int(audio.indexOf(firstTrackId));
        if (startIndex < 0) {
            error = QStringLiteral("track_id does not name an audio track on this sequence. Re-list with timeline_get and pick an audio track.");
            return false;
        }
        if (model->trackIsLocked(firstTrackId)) {
            error = QStringLiteral("The chosen audio track is locked. Unlock it first (track_edit) or choose another track_id.");
            return false;
        }
    }
    tracks.clear();
    for (int i = startIndex; i < audio.size() && int(tracks.size()) < count; ++i) {
        if (!model->trackIsLocked(audio.at(i))) {
            tracks.append(audio.at(i));
        }
    }
    if (int(tracks.size()) < count) {
        error = QStringLiteral("Placing %1 stems needs %1 unlocked audio tracks from the chosen start track, but only %2 are available. "
                               "Add audio tracks (track_edit) or unlock existing ones, or place fewer stems / set place_on_timeline=false to import to the bin only.")
                    .arg(count)
                    .arg(int(tracks.size()));
        return false;
    }
    return true;
}

// ------------------------------------------------------------------- plan

bool resolvePlan(const QJsonObject &args, Plan &plan, ToolResult &error)
{
    plan.source = resolveSource(args);
    if (!plan.source.ok) {
        error = plan.source.error;
        return false;
    }
    plan.fps = projectFps();

    // Requested stems (canonical, deduplicated, order preserved).
    const QJsonArray rawStems = args.value(QStringLiteral("stems")).toArray();
    for (const QJsonValue &value : rawStems) {
        const QString stem = canonicalStem(value.toString());
        if (stem.isEmpty()) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("Unknown stem \"%1\". Valid stems: vocals, drums, bass, other, piano, guitar, instrumental "
                                              "(aliases: accompaniment, no_vocals). Omit \"stems\" for the backend default set.")
                                   .arg(value.toString()));
            return false;
        }
        if (!plan.stems.contains(stem)) {
            plan.stems.append(stem);
        }
    }

    // Backend choice: explicit, else first available in demucs >
    // spleeter > uvr order, skipping backends that cannot produce the
    // requested stems when the caller did not force one.
    const std::vector<Backend> backends = detectBackends();
    const QString wantedBackend = args.value(QStringLiteral("backend")).toString().trimmed().toLower();
    QString model = args.value(QStringLiteral("model")).toString().trimmed();
    const Backend *chosen = nullptr;
    if (!wantedBackend.isEmpty() && wantedBackend != QLatin1String("auto")) {
        for (const Backend &b : backends) {
            if (b.id == wantedBackend) {
                chosen = &b;
                break;
            }
        }
        if (!chosen) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("Unknown backend \"%1\". Valid: demucs, spleeter, uvr (or omit/\"auto\" to autodetect).").arg(wantedBackend));
            return false;
        }
        if (!chosen->available) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            error = codedError(QStringLiteral("no_backend"),
                               QStringLiteral("Backend \"%1\" is not available: %2. %3").arg(chosen->id, chosen->detail, noBackendMessage()), extra);
            return false;
        }
    } else {
        // An explicit model (or device, Demucs-only) names its backend
        // family: honor it instead of feeding e.g. "2stems" to Demucs.
        QString hint;
        const QString modelLower = model.toLower();
        if (!args.value(QStringLiteral("device")).toString().trimmed().isEmpty()
            || modelLower.startsWith(QLatin1String("htdemucs")) || modelLower.startsWith(QLatin1String("hdemucs"))
            || modelLower.startsWith(QLatin1String("mdx"))) {
            hint = QStringLiteral("demucs");
        } else if (modelLower.startsWith(QLatin1String("spleeter:")) || modelLower.startsWith(QLatin1String("2stems"))
                   || modelLower.startsWith(QLatin1String("4stems")) || modelLower.startsWith(QLatin1String("5stems"))) {
            hint = QStringLiteral("spleeter");
        } else if (modelLower.endsWith(QLatin1String(".onnx")) || modelLower.endsWith(QLatin1String(".pth"))
                   || modelLower.endsWith(QLatin1String(".ckpt"))) {
            hint = QStringLiteral("uvr");
        }
        if (!hint.isEmpty()) {
            for (const Backend &b : backends) {
                if (b.id == hint) {
                    chosen = &b;
                    break;
                }
            }
            if (chosen && !chosen->available) {
                QJsonObject extra;
                extra.insert(QStringLiteral("backends"), backendsJson(backends));
                error = codedError(QStringLiteral("no_backend"),
                                   QStringLiteral("The requested model/device needs backend \"%1\", which is not available: %2. %3")
                                       .arg(chosen->id, chosen->detail, noBackendMessage()),
                                   extra);
                return false;
            }
        }
        for (const Backend &b : backends) {
            if (chosen || !b.available) {
                continue;
            }
            // A backend counts as fitting when some model of it can
            // produce every requested stem in one run.
            bool fits = plan.stems.isEmpty();
            if (!fits && !(plan.stems.contains(QStringLiteral("instrumental")) && plan.stems.size() > 2)) {
                const QStringList probeModels = b.id == QLatin1String("demucs")
                    ? QStringList{QStringLiteral("htdemucs"), QStringLiteral("htdemucs_6s")}
                    : b.id == QLatin1String("spleeter")
                    ? QStringList{QStringLiteral("2stems"), QStringLiteral("4stems"), QStringLiteral("5stems")}
                    : QStringList{QString()};
                for (const QString &probeModel : probeModels) {
                    const QStringList producible = producibleStems(b.id, probeModel);
                    bool all = true;
                    for (const QString &stem : plan.stems) {
                        if (!producible.contains(stem)) {
                            all = false;
                            break;
                        }
                    }
                    if (all) {
                        fits = true;
                        break;
                    }
                }
            }
            if (fits) {
                chosen = &b;
                break;
            }
        }
        if (!chosen) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            const bool anyAvailable = backends.at(0).available || backends.at(1).available || backends.at(2).available;
            error = codedError(anyAvailable ? QStringLiteral("invalid_argument") : QStringLiteral("no_backend"),
                               anyAvailable ? QStringLiteral("No installed backend can produce stems [%1] in one run (instrumental only pairs with vocals; "
                                                             "guitar needs demucs htdemucs_6s; piano needs demucs htdemucs_6s or spleeter 5stems). "
                                                             "Adjust \"stems\" or install another backend. Call ai_separate action \"backends\" for the matrix.")
                                                  .arg(plan.stems.join(QStringLiteral(", ")))
                                            : noBackendMessage(),
                               extra);
            return false;
        }
    }
    plan.backend = *chosen;

    // Model: explicit (validated per backend) or derived from stems.
    if (plan.backend.id == QLatin1String("demucs")) {
        model = model.toLower(); // Demucs model names are lowercase
        if (!model.isEmpty() && !validToken(model, QStringLiteral(R"(^[A-Za-z0-9][A-Za-z0-9._\-]{0,63}$)"))) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("\"model\" must be a Demucs model name like htdemucs, htdemucs_ft or htdemucs_6s (got \"%1\").").arg(model));
            return false;
        }
        if (model.isEmpty()) {
            model = (plan.stems.contains(QStringLiteral("guitar")) || plan.stems.contains(QStringLiteral("piano")))
                ? QStringLiteral("htdemucs_6s")
                : QStringLiteral("htdemucs");
        }
    } else if (plan.backend.id == QLatin1String("spleeter")) {
        if (model.startsWith(QLatin1String("spleeter:"))) {
            model = model.mid(9);
        }
        for (const QString &known : plan.backend.models) {
            if (known.compare(model, Qt::CaseInsensitive) == 0) {
                model = known; // canonical casing, e.g. 4stems-16kHz
                break;
            }
        }
        if (!model.isEmpty() && !plan.backend.models.contains(model)) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("\"model\" must be a Spleeter model: %1 (got \"%2\"). Custom JSON configs are not supported here.")
                                   .arg(plan.backend.models.join(QStringLiteral(", ")), model));
            return false;
        }
        if (model.isEmpty()) {
            model = plan.stems.contains(QStringLiteral("instrumental")) ? QStringLiteral("2stems")
                : plan.stems.contains(QStringLiteral("piano"))          ? QStringLiteral("5stems")
                                                                        : QStringLiteral("4stems");
        }
    } else { // uvr
        if (!model.isEmpty()
            && (!validToken(model, QStringLiteral(R"(^[A-Za-z0-9][A-Za-z0-9._\-]{0,127}$)"))
                || !(model.endsWith(QLatin1String(".onnx")) || model.endsWith(QLatin1String(".pth")) || model.endsWith(QLatin1String(".ckpt"))))) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("\"model\" must be a UVR model filename like UVR-MDX-NET-Inst_HQ_3.onnx or 2_HP-UVR.pth (got \"%1\"). "
                                              "Omit it for the audio-separator default.")
                                   .arg(model));
            return false;
        }
        if (model.isEmpty()) {
            model = QStringLiteral("UVR-MDX-NET-Inst_HQ_3.onnx");
        }
    }
    plan.model = model;

    // Stems vs backend+model.
    if (plan.stems.isEmpty()) {
        if (plan.backend.id == QLatin1String("uvr")
            || (plan.backend.id == QLatin1String("spleeter") && model.startsWith(QLatin1String("2stems")))) {
            plan.stems = {QStringLiteral("vocals"), QStringLiteral("instrumental")};
        } else {
            plan.stems = producibleStems(plan.backend.id, model);
            plan.stems.removeAll(QStringLiteral("instrumental")); // full set, not the complement
        }
    } else {
        const QStringList producible = producibleStems(plan.backend.id, model);
        for (const QString &stem : plan.stems) {
            if (!producible.contains(stem)) {
                error = codedError(QStringLiteral("invalid_argument"),
                                   QStringLiteral("Backend \"%1\" with model \"%2\" cannot produce stem \"%3\" (it produces: %4). "
                                                  "Pick another model/backend (guitar: demucs htdemucs_6s; piano: demucs htdemucs_6s or spleeter 5stems; "
                                                  "instrumental: demucs/spleeter 2stems/uvr) or drop that stem.")
                                       .arg(plan.backend.id, model, stem, producible.join(QStringLiteral(", "))));
                return false;
            }
        }
        if (plan.stems.contains(QStringLiteral("instrumental")) && plan.stems.size() > 2) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("\"instrumental\" is the complement of vocals and only pairs with \"vocals\" in one run; "
                                              "it cannot combine with drums/bass/other/piano/guitar. Run once for [vocals, instrumental] and once for the full stem set."));
            return false;
        }
        if (plan.backend.id == QLatin1String("spleeter") && plan.stems.contains(QStringLiteral("instrumental"))
            && !model.startsWith(QLatin1String("2stems"))) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("Spleeter model \"%1\" has no instrumental stem; use model \"2stems\" for vocals+instrumental.").arg(model));
            return false;
        }
    }

    // Format / device / timeout.
    plan.format = args.value(QStringLiteral("format")).toString(QStringLiteral("wav")).trimmed().toLower();
    if (plan.format != QLatin1String("wav") && plan.format != QLatin1String("flac") && plan.format != QLatin1String("mp3")) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"format\" must be wav, flac or mp3 (got \"%1\").").arg(plan.format));
        return false;
    }
    plan.device = args.value(QStringLiteral("device")).toString().trimmed().toLower();
    if (!plan.device.isEmpty()) {
        if (plan.backend.id != QLatin1String("demucs")) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("\"device\" is only supported by the demucs backend (got backend \"%1\"). Omit it, or force backend \"demucs\".")
                                   .arg(plan.backend.id));
            return false;
        }
        if (!validToken(plan.device, QStringLiteral(R"(^(cpu|cuda|mps)(:\d{1,2})?$)"))) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("\"device\" must be cpu, cuda, cuda:<n> or mps (got \"%1\"). Omit it to let Demucs choose.").arg(plan.device));
            return false;
        }
    }
    if (args.contains(QStringLiteral("timeout_seconds"))) {
        int seconds = 0;
        if (!intArg(args, QStringLiteral("timeout_seconds"), 60, 86400, seconds, error)) {
            return false;
        }
        plan.timeoutMs = seconds * 1000;
    }

    // Optional integer-frame source range (inclusive, like clip in/out).
    const bool hasIn = args.contains(QStringLiteral("in_frame"));
    const bool hasOut = args.contains(QStringLiteral("out_frame"));
    if (hasIn != hasOut) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("in_frame/out_frame must be given together (integer frames at the project fps, out_frame inclusive), or both omitted for the whole file."));
        return false;
    }
    if (hasIn) {
        if (!intArg(args, QStringLiteral("in_frame"), 0, 100000000, plan.inFrame, error)
            || !intArg(args, QStringLiteral("out_frame"), 0, 100000000, plan.outFrame, error)) {
            return false;
        }
        if (plan.outFrame < plan.inFrame) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("Source range must satisfy 0 <= in_frame <= out_frame (got in=%1 out=%2).").arg(plan.inFrame).arg(plan.outFrame));
            return false;
        }
    }

    // Output directory: explicit (allowed roots, write) or
    // <source dir>/<source base>-stems beside the source.
    QString outputDir = args.value(QStringLiteral("output_dir")).toString().trimmed();
    if (outputDir.isEmpty()) {
        const QFileInfo sourceInfo(plan.source.path);
        outputDir = QDir(sourceInfo.absolutePath()).absoluteFilePath(sourceInfo.completeBaseName() + QStringLiteral("-stems"));
    }
    if (!pathAllowed(outputDir, true)) {
        QJsonObject extra;
        extra.insert(QStringLiteral("output_dir"), outputDir);
        error = codedError(QStringLiteral("path_not_allowed"),
                           QStringLiteral("Output directory '%1' is outside the allowed roots for writing. Pass \"output_dir\" under an allowed root "
                                          "(MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.")
                               .arg(outputDir),
                           extra);
        return false;
    }
    const QFileInfo outputInfo(outputDir);
    if (outputInfo.exists() && !outputInfo.isDir()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("output_dir '%1' exists and is not a directory. Pass a directory path.").arg(outputDir));
        return false;
    }
    plan.outputDir = outputInfo.absoluteFilePath();
    for (const QString &stem : plan.stems) {
        const QString target = stemTargetPath(plan, stem);
        if (QFileInfo::exists(target)) {
            plan.existingTargets.append(target);
        }
    }

    // Bin import / timeline placement.
    plan.addToBin = args.value(QStringLiteral("add_to_bin")).toBool(true);
    plan.placeOnTimeline = args.value(QStringLiteral("place_on_timeline")).toBool(false);
    if (plan.placeOnTimeline && !plan.addToBin) {
        plan.addToBin = true;
        plan.notes.append(QStringLiteral("place_on_timeline implies add_to_bin (timeline clips come from the bin); add_to_bin was forced true."));
    }
    if (plan.addToBin && (!pCore || !pCore->projectItemModel() || !pCore->currentDoc())) {
        error = codedError(QStringLiteral("no_project"),
                           QStringLiteral("add_to_bin needs an open project. Open one first (project tool action \"open\"/\"new\"), "
                                          "or pass add_to_bin=false to only write stem files."));
        return false;
    }
    const QString folderRaw = args.value(QStringLiteral("folder_id")).toString().trimmed();
    if (!folderRaw.isEmpty() && folderRaw != QLatin1String("folder:root") && folderRaw != QLatin1String("-1")) {
        if (!plan.addToBin) {
            error = codedError(QStringLiteral("invalid_argument"),
                               QStringLiteral("\"folder_id\" only applies with add_to_bin=true. Drop it or enable add_to_bin."));
            return false;
        }
        const QString bare = folderRaw.startsWith(QLatin1String("folder:")) ? folderRaw.mid(7) : folderRaw;
        auto folder = pCore->projectItemModel()->getFolderByBinId(bare);
        if (!folder) {
            error = codedError(QStringLiteral("stale_id"),
                               QStringLiteral("No bin folder with id '%1' exists. Call bin_list to discover folder ids, or omit folder_id for the bin root.")
                                   .arg(folderRaw));
            return false;
        }
        plan.folderId = folder->clipId();
    }
    if (plan.placeOnTimeline) {
        if (args.contains(QStringLiteral("frame"))
            && !intArg(args, QStringLiteral("frame"), 0, 100000000, plan.frame, error)) {
            return false;
        }
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            error = codedError(QStringLiteral("no_project"), timeline.error);
            return false;
        }
        plan.sequenceUuid = timeline.uuid;
        const QString trackText = args.value(QStringLiteral("track_id")).toString().trimmed();
        if (!trackText.isEmpty()) {
            const auto resolved = resolveId(trackText);
            if (!resolved.has_value() || resolved->kind != QLatin1String("track") || resolved->sessionId < 0
                || !timeline.model->isTrack(resolved->sessionId)) {
                error = codedError(QStringLiteral("stale_id"),
                                   QStringLiteral("track_id '%1' does not name a track on this sequence. Re-list with timeline_get and retry.").arg(trackText));
                return false;
            }
            plan.firstTrackId = resolved->sessionId;
        }
        QList<int> tracks;
        QString trackError;
        if (!selectAudioTracks(timeline.model, plan.firstTrackId, int(plan.stems.size()), tracks, trackError)) {
            error = codedError(QStringLiteral("invalid_argument"), trackError);
            return false;
        }
    } else if (args.contains(QStringLiteral("track_id")) || args.contains(QStringLiteral("frame"))) {
        plan.notes.append(QStringLiteral("track_id/frame are ignored without place_on_timeline=true."));
    }

    if (ffmpegProgram().isEmpty()) {
        error = codedError(QStringLiteral("no_ffmpeg"),
                           QStringLiteral("ffmpeg was not found (Kdenlive ffmpegpath setting / PATH); ai_separate needs it to extract audio from the source. "
                                          "Install ffmpeg or fix the setting, then retry."));
        return false;
    }
    return true;
}

QJsonObject planJson(const Plan &plan)
{
    QJsonObject out;
    out.insert(QStringLiteral("backend"), plan.backend.id);
    out.insert(QStringLiteral("model"), plan.model);
    out.insert(QStringLiteral("stems"), QJsonArray::fromStringList(plan.stems));
    out.insert(QStringLiteral("format"), plan.format);
    if (!plan.device.isEmpty()) {
        out.insert(QStringLiteral("device"), plan.device);
    }
    out.insert(QStringLiteral("source"), plan.source.path);
    if (!plan.source.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), plan.source.binId);
    }
    if (plan.inFrame >= 0) {
        out.insert(QStringLiteral("in_frame"), plan.inFrame);
        out.insert(QStringLiteral("out_frame"), plan.outFrame);
        out.insert(QStringLiteral("fps"), plan.fps.json());
    }
    out.insert(QStringLiteral("output_dir"), plan.outputDir);
    QJsonArray targets;
    for (const QString &stem : plan.stems) {
        targets.append(stemTargetPath(plan, stem));
    }
    out.insert(QStringLiteral("stem_files"), targets);
    out.insert(QStringLiteral("add_to_bin"), plan.addToBin);
    out.insert(QStringLiteral("place_on_timeline"), plan.placeOnTimeline);
    if (plan.placeOnTimeline) {
        out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + plan.sequenceUuid.toString(QUuid::WithoutBraces)));
        out.insert(QStringLiteral("start_frame"), plan.frame);
        if (plan.firstTrackId >= 0) {
            out.insert(QStringLiteral("first_track_id"), QString(QLatin1String("track:") + QString::number(plan.firstTrackId)));
        }
    }
    if (!plan.notes.isEmpty()) {
        out.insert(QStringLiteral("notes"), QJsonArray::fromStringList(plan.notes));
    }
    return out;
}

// -------------------------------------------------------------------- job

struct StemResult {
    QString stem;
    QString path;
    QString binId; // internal bin session id once imported/reused
    bool reusedBinClip = false;
    int timelineClipId = -1;
    int trackId = -1;
    int startFrame = -1;
    int durationFrames = -1;
};

struct Job {
    QString id;
    // queued|extracting|running|importing|done|error|cancelled
    QString state = QStringLiteral("queued");
    Plan plan;
    double progress = -1; // 0..1, -1 unknown
    double lastMirroredProgress = -2;
    QString error;
    QString logTail;
    QStringList warnings;
    std::vector<StemResult> results;
    std::shared_ptr<QTemporaryDir> tmp;
    QProcess *process = nullptr;
    QTimer *timer = nullptr;     // process timeout
    QTimer *pollTimer = nullptr; // bin loading wait before placement
    qint64 startedMs = 0;
    qint64 finishedMs = 0;
    qint64 importDeadlineMs = 0;
    bool overwriteConfirmed = false;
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
    // Demucs/audio-separator print tqdm percentages; surface the latest
    // one, scaled into 0.05..0.95 (extraction/import bracket the run).
    static const QRegularExpression percent(QStringLiteral("(\\d{1,3})%"));
    auto it = percent.globalMatch(chunk);
    while (it.hasNext()) {
        const int value = it.next().captured(1).toInt();
        if (value >= 0 && value <= 100 && job.state == QLatin1String("running")) {
            job.progress = 0.05 + 0.90 * (value / 100.0);
        }
    }
}

// ------------------------------------------------------- JobRegistry mirror
// Same contract as transcribe/render: the generic registry mints the
// job_id, local state stays authoritative for stems/result, and
// `jobs cancel` kills the real process via the registry cancel
// callback (marshalled to the GUI thread, which owns QProcess/QTimer).

void mirrorProgress(const std::shared_ptr<Job> &job)
{
    if (job->progress < 0 || job->progress == job->lastMirroredProgress) {
        return;
    }
    job->lastMirroredProgress = job->progress;
    JobRegistry::instance().updateProgress(job->id, job->progress,
                                           QStringLiteral("separating (%1, %2)").arg(job->plan.backend.id, job->state));
}

QJsonArray stemsJson(const Job &job, bool mintClipIds);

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
        QJsonObject result;
        result.insert(QStringLiteral("backend"), job->plan.backend.id);
        result.insert(QStringLiteral("model"), job->plan.model);
        result.insert(QStringLiteral("output_dir"), job->plan.outputDir);
        result.insert(QStringLiteral("stems"), stemsJson(*job, true));
        if (!job->warnings.isEmpty()) {
            result.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(job->warnings));
        }
        result.insert(QStringLiteral("hint"), QStringLiteral("Full stem detail via ai_separate action \"result\" with this job_id."));
        registry.complete(job->id, result, QStringLiteral("separation done"));
    } else if (state == QLatin1String("error")) {
        QJsonObject result;
        result.insert(QStringLiteral("backend"), job->plan.backend.id);
        result.insert(QStringLiteral("source"), job->plan.source.path);
        registry.fail(job->id, error, result);
    } else if (state == QLatin1String("cancelled")) {
        QString ignored;
        registry.cancel(job->id, ignored); // no-op if jobs-cancel got here first
    }
}

void requestCancel(const std::shared_ptr<Job> &job)
{
    if (job->state == QLatin1String("done") || job->state == QLatin1String("error") || job->state == QLatin1String("cancelled")) {
        return;
    }
    if (job->state == QLatin1String("importing")) {
        // Stem files (and any bin import already pushed) stay; only the
        // pending timeline placement is abandoned.
        job->warnings.append(QStringLiteral("Cancelled while waiting to place stems: stem files and bin clips were kept, timeline placement was skipped."));
    }
    if (job->process) {
        job->process->kill();
    }
    finishJob(job, QStringLiteral("cancelled"));
}

// ------------------------------------------------------------ job chain

void startProcess(const std::shared_ptr<Job> &job, const QString &program, const QStringList &arguments, int timeoutMs,
                  const std::function<void(int, QProcess::ExitStatus)> &onFinished)
{
    // Retire the previous stage first: its timeout timer must not stay
    // armed into this stage (the 5 min extract timer used to fire
    // during separation and fail/kill a healthy job), and neither
    // object may leak by pointer overwrite.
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
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [job, process]() {
        if (job->process != process) {
            return;
        }
        appendLog(*job, QString::fromUtf8(process->readAllStandardOutput()));
        mirrorProgress(job);
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [job, process, onFinished](int exitCode, QProcess::ExitStatus status) {
                         // Terminal already (cancel, or the timeout timer
                         // killed the process and failed the job): a late
                         // finished() must not resurrect the chain.
                         if (job->process != process || job->state == QLatin1String("cancelled")
                             || job->state == QLatin1String("error") || job->state == QLatin1String("done")) {
                             return;
                         }
                         if (job->timer) {
                             job->timer->stop();
                         }
                         onFinished(exitCode, status);
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job, process](QProcess::ProcessError error) {
        if (job->process == process && error == QProcess::FailedToStart && job->state != QLatin1String("cancelled")
            && job->state != QLatin1String("error") && job->state != QLatin1String("done")) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Failed to start the separator process. Check the backend install (ai_separate action \"backends\"). Log: %1")
                          .arg(job->logTail.right(500)));
        }
    });
    auto *timer = new QTimer();
    job->timer = timer;
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [job, process]() {
        if (job->process != process) {
            return;
        }
        process->kill();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Separation timed out and was killed. Try a shorter range (in_frame/out_frame), a smaller model, device=cuda if available, "
                                 "or a larger timeout_seconds. Log tail: %1")
                      .arg(job->logTail.right(500)));
    });
    timer->start(timeoutMs);
    process->setProcessEnvironment(scrubbedChildEnvironment());
    process->start(program, arguments);
    process->closeWriteChannel();
}

/** Find the file a backend produced for one canonical stem under the
 *  staging dir. Demucs: <stage>/<model>/<base>/vocals.wav (or
 *  no_vocals.wav); Spleeter: <stage>/<base>/vocals.wav (accompaniment);
 *  audio-separator: <stage>/<base>_(Vocals)_<model>.wav. Matching is
 *  on the lowercase file base name: exact token, or token delimited by
 *  non-letters (so "vocals" never matches inside another word). */
QString findProducedStem(const QString &stageDir, const QString &stem, const QString &format)
{
    const QStringList tokens = stemFileTokens(stem);
    QDirIterator it(stageDir, QDir::Files, QDirIterator::Subdirectories);
    QStringList candidates;
    while (it.hasNext()) {
        const QString candidate = it.next();
        if (QFileInfo(candidate).suffix().toLower() == format) {
            candidates.append(candidate);
        }
    }
    for (const QString &token : tokens) {
        for (const QString &candidate : candidates) {
            if (QFileInfo(candidate).completeBaseName().toLower() == token) {
                return candidate;
            }
        }
    }
    for (const QString &token : tokens) {
        const QRegularExpression delimited(QStringLiteral("(^|[^a-z])%1([^a-z]|$)").arg(QRegularExpression::escape(token)));
        for (const QString &candidate : candidates) {
            if (delimited.match(QFileInfo(candidate).completeBaseName().toLower()).hasMatch()) {
                return candidate;
            }
        }
    }
    return QString();
}

bool moveFile(const QString &from, const QString &to)
{
    // Fast path: same-filesystem rename, replacing a confirmed target.
    // Only remove the target once the replacement is known-good:
    // the old order (remove, then copy) destroyed the original stem
    // when a cross-device copy failed midway (onda 3 a07).
    if (!QFileInfo::exists(to) && QFile::rename(from, to)) {
        return true;
    }
    const QString staging = to + QStringLiteral(".tmp-") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    if (!QFile::copy(from, staging)) {
        QFile::remove(staging);
        return false;
    }
    if (QFileInfo::exists(to) && !QFile::remove(to)) {
        QFile::remove(staging);
        return false;
    }
    if (!QFile::rename(staging, to)) {
        QFile::remove(staging);
        return false;
    }
    QFile::remove(from);
    return true;
}

/** Move requested stems from staging to their target paths. Unrequested
 *  stems the backend also produced stay in the temp dir and are
 *  discarded with it. Returns false + teaching error when a requested
 *  stem is missing or a target appeared without overwrite confirmation. */
bool collectStems(const std::shared_ptr<Job> &job, const QString &stageDir, QString &error)
{
    if (!QDir().mkpath(job->plan.outputDir)) {
        error = QStringLiteral("Could not create output directory %1. Check it is writable, then retry.").arg(job->plan.outputDir);
        return false;
    }
    // Pass 1: resolve and validate everything before moving any stem,
    // so a missing/conflicting stem leaves targets untouched.
    QMap<QString, QString> producedByStem;
    for (const QString &stem : job->plan.stems) {
        const QString produced = findProducedStem(stageDir, stem, job->plan.format);
        if (produced.isEmpty()) {
            error = QStringLiteral("Backend \"%1\" finished but produced no \"%2\" stem file under %3 (model \"%4\" may not emit it, or the CLI changed its "
                                   "output layout). Log tail: %5")
                        .arg(job->plan.backend.id, stem, stageDir, job->plan.model, job->logTail.right(800));
            return false;
        }
        const QString target = stemTargetPath(job->plan, stem);
        if (QFileInfo::exists(target) && !job->overwriteConfirmed) {
            error = QStringLiteral("Stem file %1 appeared while the job ran and overwrite was not confirmed, so it was not replaced. "
                                   "Re-run ai_separate start (it will ask for confirm_token) or pick another output_dir. Produced stems remain under %2 until the session ends.")
                        .arg(target, stageDir);
            return false;
        }
        producedByStem.insert(stem, produced);
    }
    // Pass 2: move. Not atomic across stems: if a later stem fails,
    // earlier ones are already in place, so name them in the error
    // instead of implying nothing changed.
    QStringList moved;
    for (const QString &stem : job->plan.stems) {
        const QString produced = producedByStem.value(stem);
        const QString target = stemTargetPath(job->plan, stem);
        if (!moveFile(produced, target)) {
            error = QStringLiteral("Could not move stem \"%1\" to %2 (disk full or not writable?). %3 Produced stems remain under %4 until the session ends.")
                        .arg(stem, target,
                             moved.isEmpty() ? QStringLiteral("No stem was moved.")
                                             : QStringLiteral("Already moved (not rolled back): %1.").arg(moved.join(QStringLiteral(", "))),
                             stageDir);
            return false;
        }
        moved.append(stem);
        StemResult result;
        result.stem = stem;
        result.path = target;
        job->results.push_back(result);
    }
    return true;
}

// ------------------------------------------------------ bin import / place

QString existingBinIdForPath(const QString &path)
{
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    if (!model) {
        return QString();
    }
    const QString canonical = QFileInfo(path).canonicalFilePath();
    for (const QString &id : model->getAllClipIds()) {
        auto clip = model->getClipByBinID(id);
        if (clip && QFileInfo(clip->url()).canonicalFilePath() == canonical && !canonical.isEmpty()) {
            return id;
        }
    }
    return QString();
}

void placeStems(const std::shared_ptr<Job> &job);

void importStems(const std::shared_ptr<Job> &job)
{
    if (!job->plan.addToBin) {
        finishJob(job, QStringLiteral("done"));
        return;
    }
    job->state = QStringLiteral("importing");
    job->progress = 0.95;
    mirrorProgress(job);
    JobRegistry::instance().updateProgress(job->id, 0.95, QStringLiteral("importing stems into the bin"));

    auto model = pCore ? pCore->projectItemModel() : nullptr;
    if (!model || !pCore->currentDoc()) {
        job->warnings.append(QStringLiteral("Project was closed while separating: stem files were written but not imported into a bin."));
        finishJob(job, QStringLiteral("done"));
        return;
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    bool importedAny = false;
    for (StemResult &result : job->results) {
        const QString existing = existingBinIdForPath(result.path);
        if (!existing.isEmpty()) {
            result.binId = existing;
            result.reusedBinClip = true;
            continue;
        }
        // createClipFromFile is headless-safe (same call as bin_import).
        const QString binId = ClipCreator::createClipFromFile(result.path, job->plan.folderId, model, undo, redo);
        if (binId.isEmpty() || binId == QLatin1String("-1")) {
            job->warnings.append(QStringLiteral("Stem \"%1\" (%2) could not be imported into the bin (unsupported or unreadable media?). "
                                                "Import it manually with bin_import.")
                                     .arg(result.stem, result.path));
        } else {
            result.binId = binId;
            importedAny = true;
        }
    }
    if (importedAny) {
        pCore->pushUndo(undo, redo, QStringLiteral("AI separate: import stems"));
    }
    if (!job->plan.placeOnTimeline) {
        finishJob(job, QStringLiteral("done"));
        return;
    }
    // Wait (without blocking the GUI) for the new bin clips to finish
    // loading before inserting them, like bin_import's settle wait.
    job->importDeadlineMs = QDateTime::currentMSecsSinceEpoch() + kImportWaitMs;
    auto *poll = new QTimer();
    job->pollTimer = poll;
    poll->setInterval(250);
    QObject::connect(poll, &QTimer::timeout, poll, [job]() {
        if (job->state != QLatin1String("importing")) {
            return;
        }
        auto model = pCore ? pCore->projectItemModel() : nullptr;
        bool settled = model != nullptr;
        if (model) {
            for (const StemResult &result : job->results) {
                if (result.binId.isEmpty()) {
                    continue;
                }
                auto clip = model->getClipByBinID(result.binId);
                if (clip && clip->clipStatus() == FileStatus::StatusWaiting) {
                    settled = false;
                    break;
                }
            }
        }
        if (settled || QDateTime::currentMSecsSinceEpoch() > job->importDeadlineMs) {
            if (!settled) {
                job->warnings.append(QStringLiteral("Bin clips were still loading after %1 s; placement was attempted anyway and may have failed per stem.")
                                         .arg(kImportWaitMs / 1000));
            }
            if (job->pollTimer) {
                job->pollTimer->stop();
                job->pollTimer->deleteLater();
                job->pollTimer = nullptr;
            }
            placeStems(job);
        }
    });
    poll->start();
}

void placeStems(const std::shared_ptr<Job> &job)
{
    QJsonObject args;
    args.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + job->plan.sequenceUuid.toString(QUuid::WithoutBraces)));
    const ResolvedTimeline timeline = resolveTimeline(args);
    if (!timeline.error.isEmpty()) {
        job->warnings.append(QStringLiteral("Timeline placement skipped: %1 Stem bin clips were kept.").arg(timeline.error));
        finishJob(job, QStringLiteral("done"));
        return;
    }
    QList<int> tracks;
    QString trackError;
    if (!selectAudioTracks(timeline.model, job->plan.firstTrackId, int(job->results.size()), tracks, trackError)) {
        job->warnings.append(QStringLiteral("Timeline placement skipped: %1 Stem bin clips were kept.").arg(trackError));
        finishJob(job, QStringLiteral("done"));
        return;
    }
    // One undo step for the whole placement; normal edit mode, so an
    // occupied span fails that stem instead of overwriting clips.
    auto stack = pCore->undoStack();
    if (stack) {
        stack->beginMacro(QStringLiteral("AI separate: place stems"));
    }
    const TimelineMode::EditMode previousMode = timeline.model->editMode();
    timeline.model->setEditMode(TimelineMode::NormalEdit);
    for (int i = 0; i < int(job->results.size()); ++i) {
        StemResult &result = job->results.at(i);
        if (result.binId.isEmpty()) {
            continue; // import already warned
        }
        int newId = -1;
        const bool ok = timeline.model->requestClipInsertion(result.binId, tracks.at(i), job->plan.frame, newId, true, false, false);
        if (!ok || newId < 0) {
            job->warnings.append(QStringLiteral("Stem \"%1\" could not be placed at frame %2 on its track (occupied span, or no audio stream). "
                                                "Its bin clip was kept; place it manually with clip_edit insert.")
                                     .arg(result.stem)
                                     .arg(job->plan.frame));
            continue;
        }
        result.timelineClipId = newId;
        result.trackId = tracks.at(i);
        result.startFrame = timeline.model->getClipPosition(newId);
        result.durationFrames = timeline.model->getClipPlaytime(newId);
    }
    timeline.model->setEditMode(previousMode);
    if (stack) {
        stack->endMacro();
    }
    finishJob(job, QStringLiteral("done"));
}

void runSeparator(const std::shared_ptr<Job> &job, const QString &wavPath)
{
    job->state = QStringLiteral("running");
    JobRegistry::instance().updateProgress(job->id, 0.05,
                                           QStringLiteral("separating (%1, model %2)").arg(job->plan.backend.id, job->plan.model));
    const QString stageDir = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("stage"));
    QDir().mkpath(stageDir);
    const Plan &plan = job->plan;
    QString program = plan.backend.program;
    QStringList arguments;
    if (plan.backend.id == QLatin1String("demucs")) {
        arguments = {QStringLiteral("-n"), plan.model, QStringLiteral("-o"), stageDir};
        if (plan.format == QLatin1String("flac")) {
            arguments << QStringLiteral("--flac");
        } else if (plan.format == QLatin1String("mp3")) {
            arguments << QStringLiteral("--mp3");
        }
        if (!plan.device.isEmpty()) {
            arguments << QStringLiteral("-d") << plan.device;
        }
        if (plan.stems.contains(QStringLiteral("instrumental"))
            || (plan.stems.size() == 1 && plan.stems.first() == QLatin1String("vocals"))) {
            arguments << QStringLiteral("--two-stems=vocals");
        }
        arguments << wavPath;
    } else if (plan.backend.id == QLatin1String("spleeter")) {
        arguments = {QStringLiteral("separate"), QStringLiteral("-p"), QString(QLatin1String("spleeter:") + plan.model),
                     QStringLiteral("-o"), stageDir, QStringLiteral("-c"), plan.format, wavPath};
    } else { // uvr via audio-separator
        arguments = {wavPath, QStringLiteral("-m"), plan.model, QStringLiteral("--output_dir"), stageDir,
                     QStringLiteral("--output_format"), plan.format.toUpper()};
        // No --single_stem: its accepted casing varies by version, and
        // collectStems keeps only the requested stem anyway.
    }
    startProcess(job, program, arguments, plan.timeoutMs, [job, stageDir](int exitCode, QProcess::ExitStatus status) {
        if (status == QProcess::CrashExit || exitCode != 0) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Stem separation failed (backend \"%1\", exit %2; a first run may need network to download model \"%3\", "
                                     "and Demucs needs a working torch install). Log tail: %4")
                          .arg(job->plan.backend.id)
                          .arg(exitCode)
                          .arg(job->plan.model, job->logTail.right(800)));
            return;
        }
        QString error;
        if (!collectStems(job, stageDir, error)) {
            finishJob(job, QStringLiteral("error"), error);
            return;
        }
        importStems(job);
    });
}

// ---------------------------------------------------------------- actions

QString binIdJson(const QString &internalBinId)
{
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    if (model) {
        if (auto clip = model->getClipByBinID(internalBinId)) {
            const QString controlUuid = normalizeUuidString(clip->getControlUuid());
            if (!controlUuid.isEmpty()) {
                return QString(QLatin1String("bin:") + controlUuid);
            }
        }
    }
    return QString(QLatin1String("bin:") + internalBinId);
}

QJsonArray stemsJson(const Job &job, bool mintClipIds)
{
    QJsonArray array;
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    for (const StemResult &result : job.results) {
        QJsonObject entry;
        entry.insert(QStringLiteral("stem"), result.stem);
        entry.insert(QStringLiteral("path"), result.path);
        entry.insert(QStringLiteral("size_bytes"), double(QFileInfo(result.path).size()));
        if (!result.binId.isEmpty()) {
            entry.insert(QStringLiteral("bin_id"), binIdJson(result.binId));
            entry.insert(QStringLiteral("reused_bin_clip"), result.reusedBinClip);
        }
        int durationFrames = result.durationFrames;
        if (durationFrames < 0 && model && !result.binId.isEmpty()) {
            if (auto clip = model->getClipByBinID(result.binId)) {
                const int frames = clip->duration().frames(job.plan.fps.value());
                if (frames > 0) {
                    durationFrames = frames;
                }
            }
        }
        entry.insert(QStringLiteral("duration_frames"), durationFrames >= 0 ? QJsonValue(durationFrames) : QJsonValue());
        if (result.timelineClipId >= 0) {
            QString clipId;
            if (mintClipIds) {
                const QString persistent = persistentIdFor(QStringLiteral("clip"), result.timelineClipId);
                if (!persistent.isEmpty()) {
                    clipId = persistent.startsWith(QLatin1String("clip:")) ? persistent
                                                                            : QString(QLatin1String("clip:") + persistent);
                }
            }
            if (clipId.isEmpty()) {
                clipId = QString(QLatin1String("clip:") + QString::number(result.timelineClipId));
            }
            entry.insert(QStringLiteral("timeline_clip_id"), clipId);
            entry.insert(QStringLiteral("track_id"), QString(QLatin1String("track:") + QString::number(result.trackId)));
            entry.insert(QStringLiteral("start_frame"), result.startFrame);
        }
        array.append(entry);
    }
    return array;
}

QJsonObject jobStatusJson(const Job &job)
{
    QJsonObject out;
    out.insert(QStringLiteral("job_id"), job.id);
    out.insert(QStringLiteral("state"), job.state);
    out.insert(QStringLiteral("backend"), job.plan.backend.id);
    out.insert(QStringLiteral("model"), job.plan.model);
    out.insert(QStringLiteral("stems_requested"), QJsonArray::fromStringList(job.plan.stems));
    out.insert(QStringLiteral("source"), job.plan.source.path);
    if (!job.plan.source.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.plan.source.binId);
    }
    out.insert(QStringLiteral("output_dir"), job.plan.outputDir);
    out.insert(QStringLiteral("progress"), job.progress < 0 ? QJsonValue() : QJsonValue(job.progress));
    out.insert(QStringLiteral("elapsed_seconds"),
               double((job.finishedMs > 0 ? job.finishedMs : QDateTime::currentMSecsSinceEpoch()) - job.startedMs) / 1000.0);
    if (!job.warnings.isEmpty()) {
        out.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(job.warnings));
    }
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    return out;
}

ToolResult startJob(const QJsonObject &args, bool dryRun)
{
    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_separate"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_separate"));
    }
    Plan plan;
    ToolResult error;
    if (!resolvePlan(args, plan, error)) {
        if (dryRun && error.structured.value(QStringLiteral("code")).toString() == QLatin1String("no_backend")) {
            return AiContract::dryPlan(QStringLiteral("ai_separate"),
                                       args.value(QStringLiteral("backend")).toString().trimmed(), false,
                                       error.structured.value(QStringLiteral("backends")).toArray());
        }
        return error;
    }
    QJsonObject out = planJson(plan);
    out.insert(QStringLiteral("action"), QStringLiteral("start"));
    if (!plan.existingTargets.isEmpty()) {
        QJsonArray existing;
        for (const QString &target : plan.existingTargets) {
            existing.append(target);
        }
        out.insert(QStringLiteral("existing_stem_files"), existing);
        // sec-a3: validate the bound token; any non-empty string used
        // to confirm overwriting the existing stems.
        bool overwriteConfirmed = false;
        if (!dryRun) {
            const QString presented = args.value(QStringLiteral("confirm_token")).toString().trimmed();
            if (!presented.isEmpty()) {
                QString reason;
                overwriteConfirmed = consumeBoundConfirmToken(presented, QStringLiteral("ai_separate"), args, reason);
            }
        }
        if (!dryRun && !overwriteConfirmed) {
            out.insert(QStringLiteral("requires_confirmation"), true);
            out.insert(QStringLiteral("confirm_token"), issueBoundConfirmToken(QStringLiteral("ai_separate"), args, out));
            out.insert(QStringLiteral("hint"),
                       QStringLiteral("Stem file(s) already exist and would be overwritten. Re-call with the same arguments plus confirm_token to overwrite, "
                                      "or pass another output_dir. Nothing was started."));
            return ToolResult::ok(out);
        }
    }
    if (dryRun) {
        out.insert(QStringLiteral("would_start"), true);
        QJsonObject planObj;
        planObj.insert(QStringLiteral("tool"), QStringLiteral("ai_separate"));
        planObj.insert(QStringLiteral("action"), QStringLiteral("start"));
        planObj.insert(QStringLiteral("backend"), plan.backend.id);
        out.insert(QStringLiteral("plan"), planObj);
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("Dry run: nothing was separated, imported or placed. Re-call without dry_run to start the job."));
        return ToolResult::ok(out);
    }
    if (!QDir().mkpath(plan.outputDir)) {
        return codedError(QStringLiteral("io_error"),
                          QStringLiteral("Could not create output directory %1. Check it is writable, or pass another \"output_dir\".").arg(plan.outputDir));
    }

    auto job = std::make_shared<Job>();
    job->plan = plan;
    // True only when existing targets were confirmed above (the token
    // is single-use and already consumed) or there was nothing to
    // overwrite; a fabricated token never reaches this point with
    // existing targets because startJob returned requires_confirmation.
    job->overwriteConfirmed = !plan.existingTargets.isEmpty();
    job->startedMs = QDateTime::currentMSecsSinceEpoch();
    job->tmp = std::make_shared<QTemporaryDir>();
    if (!job->tmp->isValid()) {
        return codedError(QStringLiteral("io_error"), QStringLiteral("Could not create a temporary directory for the separation job."));
    }
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("backend"), plan.backend.id);
        detail.insert(QStringLiteral("model"), plan.model);
        detail.insert(QStringLiteral("stems"), QJsonArray::fromStringList(plan.stems));
        detail.insert(QStringLiteral("source"), plan.source.path);
        detail.insert(QStringLiteral("output_dir"), plan.outputDir);
        if (!plan.source.binId.isEmpty()) {
            detail.insert(QStringLiteral("bin_id"), plan.source.binId);
        }
        std::weak_ptr<Job> weak = job;
        QString capError;
        job->id = JobRegistry::instance().createCapped(QStringLiteral("ai_separate"), detail, [weak]() {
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
        }, maxConcurrentSeparations(), capError);
        if (job->id.isEmpty()) {
            return codedError(QStringLiteral("too_many_jobs"), capError);
        }
    }
    jobs().insert(job->id, job);
    pruneJobs();

    // Extract 44.1 kHz stereo WAV first: every backend accepts it,
    // video sources work, and the optional frame range is applied here.
    const QString wavPath = QDir(job->tmp->path()).absoluteFilePath(QStringLiteral("audio.wav"));
    QStringList extractArgs = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-y")};
    if (plan.inFrame >= 0) {
        const double fps = plan.fps.value();
        extractArgs << QStringLiteral("-ss") << QString::number(plan.inFrame / fps, 'f', 3)
                    << QStringLiteral("-t") << QString::number((plan.outFrame - plan.inFrame + 1) / fps, 'f', 3);
    }
    extractArgs << QStringLiteral("-i") << plan.source.path << QStringLiteral("-vn") << QStringLiteral("-ac") << QStringLiteral("2")
                << QStringLiteral("-ar") << QStringLiteral("44100") << wavPath;
    job->state = QStringLiteral("extracting");
    JobRegistry::instance().markRunning(job->id, QStringLiteral("extracting audio (ffmpeg)"));
    startProcess(job, ffmpegProgram(), extractArgs, kExtractTimeoutMs, [job, wavPath](int exitCode, QProcess::ExitStatus status) {
        if (status == QProcess::CrashExit || exitCode != 0 || !QFileInfo::exists(wavPath)) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("ffmpeg could not extract audio from %1 (exit %2; the file may have no audio stream). Log tail: %3")
                          .arg(job->plan.source.path)
                          .arg(exitCode)
                          .arg(job->logTail.right(500)));
            return;
        }
        runSeparator(job, wavPath);
    });

    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("state"), job->state);
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Poll ai_separate action \"status\" with this job_id, then action \"result\" for the stems. "
                              "Cancel via ai_separate action \"cancel\" or the jobs tool. First run of a backend may download its model."));
    return ToolResult::ok(out);
}

std::shared_ptr<Job> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (the job:<uuid> returned by ai_separate action \"start\")."));
        return nullptr;
    }
    auto it = jobs().find(jobId);
    if (it == jobs().end()) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No ai_separate job \"%1\" in this session (jobs are in-memory and pruned). Start a new one with ai_separate action \"start\".")
                               .arg(jobId));
        return nullptr;
    }
    return it.value();
}

ToolResult aiSeparate(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("backends"), backendsJson(detectBackends()));
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        out.insert(QStringLiteral("ffmpeg"), ffmpegProgram().isEmpty() ? QJsonValue() : QJsonValue(ffmpegProgram()));
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Detection is executable presence on PATH (or MCPLIVE_DEMUCS/MCPLIVE_SPLEETER/MCPLIVE_UVR overrides); "
                                  "backends are not executed to probe, and a first run may download its model."));
        return ToolResult::ok(out);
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
            return codedError(QStringLiteral("separation_failed"), job->error, jobStatusJson(*job));
        }
        if (job->state == QLatin1String("cancelled")) {
            return codedError(QStringLiteral("cancelled"),
                              QStringLiteral("Job %1 was cancelled. Start a new separation with ai_separate action \"start\".").arg(job->id),
                              jobStatusJson(*job));
        }
        if (job->state != QLatin1String("done")) {
            return codedError(QStringLiteral("not_ready"),
                              QStringLiteral("Job %1 is still %2. Poll ai_separate action \"status\" until state is \"done\", then call \"result\".")
                                  .arg(job->id, job->state),
                              jobStatusJson(*job));
        }
        QJsonObject out = jobStatusJson(*job);
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("format"), job->plan.format);
        out.insert(QStringLiteral("fps"), job->plan.fps.json());
        if (job->plan.inFrame >= 0) {
            out.insert(QStringLiteral("in_frame"), job->plan.inFrame);
            out.insert(QStringLiteral("out_frame"), job->plan.outFrame);
        }
        out.insert(QStringLiteral("stems"), stemsJson(*job, true));
        out.insert(QStringLiteral("undo_note"),
                   QStringLiteral("Bin import and timeline placement are separate undo steps in the GUI history "
                                  "(\"AI separate: import stems\" / \"AI separate: place stems\"); stem files on disk are not removed by undo."));
        return ToolResult::ok(out);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_separate action '%1'. Valid actions: backends, start, status, result, cancel.").arg(action));
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

} // namespace

void registerAiSeparateTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("backends: report detected Demucs/Spleeter/UVR (audio-separator) CLIs. "
                                             "start: begin async separation of bin_id|path -> job_id (dry_run validates and plans only). "
                                             "status/result/cancel: by job_id."));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("backends"), QStringLiteral("start"), QStringLiteral("status"),
                                                     QStringLiteral("result"), QStringLiteral("cancel")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("bin_id"), prop(QStringLiteral("string"), QStringLiteral("bin:<uuid> from bin_list. Mutually exclusive with path.")));
    properties.insert(QStringLiteral("path"),
                      prop(QStringLiteral("string"), QStringLiteral("Media file to separate (inside allowed roots). Mutually exclusive with bin_id.")));
    QJsonObject backend = prop(QStringLiteral("string"),
                               QStringLiteral("Force a backend; omit or \"auto\" to autodetect (demucs > spleeter > uvr, skipping backends that cannot produce the requested stems)."));
    backend.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("auto"), QStringLiteral("demucs"), QStringLiteral("spleeter"), QStringLiteral("uvr"), QStringLiteral("cloud")});
    properties.insert(QStringLiteral("backend"), backend);
    properties.insert(QStringLiteral("model"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Model: Demucs name (htdemucs, htdemucs_ft, htdemucs_6s for guitar/piano, mdx_extra...), Spleeter 2stems/4stems/5stems "
                                          "(optionally -16kHz), or UVR model filename (UVR-MDX-NET-Inst_HQ_3.onnx...). Omit to derive from stems/backend default. "
                                          "First use may download the model.")));
    QJsonObject stems = prop(QStringLiteral("array"),
                             QStringLiteral("Stems to keep: vocals, drums, bass, other, piano, guitar, instrumental (aliases accompaniment/no_vocals). "
                                            "instrumental only pairs with vocals. Omit for the backend/model default set."));
    QJsonObject stemItems;
    stemItems.insert(QStringLiteral("type"), QStringLiteral("string"));
    stemItems.insert(QStringLiteral("enum"),
                     QJsonArray{QStringLiteral("vocals"), QStringLiteral("drums"), QStringLiteral("bass"), QStringLiteral("other"),
                                QStringLiteral("piano"), QStringLiteral("guitar"), QStringLiteral("instrumental"),
                                QStringLiteral("accompaniment"), QStringLiteral("no_vocals")});
    stems.insert(QStringLiteral("items"), stemItems);
    properties.insert(QStringLiteral("stems"), stems);
    QJsonObject format = prop(QStringLiteral("string"), QStringLiteral("Stem file format (default wav)."));
    format.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("wav"), QStringLiteral("flac"), QStringLiteral("mp3")});
    properties.insert(QStringLiteral("format"), format);
    properties.insert(QStringLiteral("device"),
                      prop(QStringLiteral("string"), QStringLiteral("Demucs only: cpu, cuda, cuda:<n> or mps. Omit to let Demucs choose.")));
    properties.insert(QStringLiteral("output_dir"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Directory for stem files (<source-base>-<stem>.<format>), inside allowed roots. "
                                          "Default: <source dir>/<source base>-stems. Overwriting existing stem files needs confirm_token.")));
    QJsonObject inFrame = prop(QStringLiteral("integer"),
                               QStringLiteral("Source range start, integer frame at project fps (with out_frame, inclusive). Omit for the whole file."));
    inFrame.insert(QStringLiteral("minimum"), 0);
    inFrame.insert(QStringLiteral("maximum"), 100000000);
    properties.insert(QStringLiteral("in_frame"), inFrame);
    QJsonObject outFrame = prop(QStringLiteral("integer"), QStringLiteral("Source range end frame, inclusive (with in_frame)."));
    outFrame.insert(QStringLiteral("minimum"), 0);
    outFrame.insert(QStringLiteral("maximum"), 100000000);
    properties.insert(QStringLiteral("out_frame"), outFrame);
    properties.insert(QStringLiteral("add_to_bin"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Import stems into the project bin when done (default true, one undo step; existing bin clips for the same file are reused). "
                                          "false writes files only and needs no project.")));
    properties.insert(QStringLiteral("folder_id"),
                      prop(QStringLiteral("string"), QStringLiteral("Bin folder for imported stems (folder:<id> from bin_list); omit for the bin root.")));
    properties.insert(QStringLiteral("place_on_timeline"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Also place stems on successive unlocked audio tracks at frame (default false, one undo step, normal edit mode: "
                                          "occupied spans fail per stem with a warning). Implies add_to_bin.")));
    properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid> for placement; omit for the active sequence.")));
    properties.insert(QStringLiteral("track_id"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("First audio track for placement (track:<id> from timeline_get); stems go on successive unlocked audio tracks from there. "
                                          "Omit for the first unlocked audio tracks.")));
    QJsonObject frame = prop(QStringLiteral("integer"), QStringLiteral("Timeline placement start frame (default 0)."));
    frame.insert(QStringLiteral("minimum"), 0);
    frame.insert(QStringLiteral("maximum"), 100000000);
    properties.insert(QStringLiteral("frame"), frame);
    QJsonObject timeout = prop(QStringLiteral("integer"), QStringLiteral("Separator timeout in seconds, 60..86400 (default 7200)."));
    timeout.insert(QStringLiteral("minimum"), 60);
    timeout.insert(QStringLiteral("maximum"), 86400);
    properties.insert(QStringLiteral("timeout_seconds"), timeout);
    properties.insert(QStringLiteral("allow_cloud"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Explicit opt-in for backend \"cloud\" (no cloud backend is configured for ai_separate; without it cloud is refused).")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from ai_separate start (status/result/cancel).")));

    ToolDef def;
    def.name = QStringLiteral("ai_separate");
    def.title = QStringLiteral("Separate audio stems (AI)");
    def.description = QStringLiteral("AI source separation (vocals/music/stems) as an async job: backends reports detected Demucs/Spleeter/UVR "
                                     "(audio-separator) CLIs; start {bin_id|path, backend?, model?, stems?, format?, output_dir?, in_frame?/out_frame?} -> job_id, "
                                     "poll status, fetch result stems[{stem,path,bin_id,duration_frames,timeline_clip_id?}]. Stems are written as "
                                     "<source-base>-<stem>.<format>, imported to the bin by default (undoable) and optionally placed on successive audio tracks "
                                     "at an integer frame (undoable). With no backend installed it errors honestly (no_backend) with install steps; "
                                     "first run may download the model. dry_run on start validates and plans without running.");
    def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), true); // first run may download a model
    def.handler = [](const QJsonObject &args) {
        const QString action = args.value(QStringLiteral("action")).toString();
        if (action == QLatin1String("start")) {
            // Mutation framework: permission gate, expected_revision,
            // dry_run, audit. The job itself mutates later (bin import /
            // placement push their own undo steps at completion).
            return runMutation(QStringLiteral("ai_separate"), args,
                               [&args](bool dryRun) -> ToolResult { return startJob(args, dryRun); });
        }
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_separate"), args, error)) {
            auditLog(QStringLiteral("ai_separate"), args, false);
            return error;
        }
        ToolResult result = aiSeparate(args);
        auditLog(QStringLiteral("ai_separate"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
