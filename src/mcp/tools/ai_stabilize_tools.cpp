/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_stabilize_tools.h"

#include "mcp/tools/ai_contract.h"

#include "bin/abstractprojectitem.h"
#include "bin/bin.h"
#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "effects/effectsrepository.hpp"
#include "effects/effectstack/model/effectitemmodel.hpp"
#include "effects/effectstack/model/effectstackmodel.hpp"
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
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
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
#include <QThread>
#include <QTimer>
#include <QUuid>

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

constexpr int kJobTimeoutMs = 3600000; // analysis+transform: 1 h ceiling
constexpr int kProbeTimeoutMs = 5000;  // ffmpeg -filters/-encoders probe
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

/** Integer argument with range check; absent -> fallback. */
bool intArg(const QJsonObject &args, const QString &name, int fallback, int min, int max, int &out, ToolResult &error)
{
    out = fallback;
    if (!args.contains(name)) {
        return true;
    }
    const QJsonValue value = args.value(name);
    if (!value.isDouble() || std::floor(value.toDouble()) != value.toDouble()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" must be an integer between %2 and %3 (got %4). Retry with an integer in that range, or omit it for the default %5.")
                               .arg(name)
                               .arg(min)
                               .arg(max)
                               .arg(value.toVariant().toString())
                               .arg(fallback));
        return false;
    }
    if (!std::isfinite(value.toDouble()) || value.toDouble() < -1000000000.0 || value.toDouble() > 1000000000.0) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" is out of range (got %2). Retry inside the documented range.").arg(name).arg(value.toDouble()));
        return false;
    }
    out = int(value.toDouble());
    if (out < min || out > max) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("\"%1\" %2 is out of range: it must be between %3 and %4 (default %5). Retry inside the range.")
                               .arg(name)
                               .arg(out)
                               .arg(min)
                               .arg(max)
                               .arg(fallback));
        return false;
    }
    return true;
}

/** First non-existing variant of @p path: path, base-1.ext, base-2.ext... */
QString uniquifyPath(const QString &path)
{
    if (!QFileInfo::exists(path)) {
        return path;
    }
    const QFileInfo info(path);
    const QString dir = info.absolutePath();
    const QString base = info.completeBaseName();
    const QString suffix = info.suffix();
    for (int count = 1; count < 1000; ++count) {
        const QString candidate = QDir(dir).absoluteFilePath(suffix.isEmpty() ? QStringLiteral("%1-%2").arg(base).arg(count)
                                                                               : QStringLiteral("%1-%2.%3").arg(base).arg(count).arg(suffix));
        if (!QFileInfo::exists(candidate)) {
            return candidate;
        }
    }
    return path;
}

// ----------------------------------------------------------------- source

struct Source {
    QString path;
    QString binId;      // bin:<uuid> display id, empty for path sources
    QString binClipId;  // internal bin id (folder/source lookups)
    QString folderId;   // parent folder of the bin clip, "-1" = root
    QString clipId;     // timeline clip:<uuid> as passed, when clip_id
    QString sequenceId; // sequence:<uuid> the clip was resolved in
    int inFrame = -1;   // integer frames, -1 = whole file
    int outFrame = -1;
    int durationFrames = -1; // whole-file length when known (bin clip)
    QStringList enforcedParams; // MLT producer params (bin clip), melt only
    ToolResult error;
    bool ok = false;
};

std::shared_ptr<ProjectClip> findBinClip(const QString &binId)
{
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    if (!model) {
        return nullptr;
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
    return clip;
}

void fillFromBinClip(Source &source, const std::shared_ptr<ProjectClip> &clip)
{
    source.path = clip->url();
    source.binClipId = clip->clipId();
    const QString controlUuid = normalizeUuidString(clip->getControlUuid());
    source.binId = QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
    source.folderId = clip->parent() ? clip->parent()->clipId() : QStringLiteral("-1");
    source.enforcedParams = clip->enforcedParams();
    const int frames = clip->duration().frames(projectFps().value());
    source.durationFrames = frames > 0 ? frames : -1;
}

/** Active (or named) sequence timeline, same resolution as effect_edit. */
std::shared_ptr<TimelineItemModel> resolveTimeline(const QJsonObject &args, QUuid &uuid, QString &error)
{
    KdenliveDoc *doc = pCore ? pCore->currentDoc() : nullptr;
    if (doc == nullptr) {
        error = QStringLiteral("No project is open. Open a project first (project tool action \"open\"/\"new\"), then retry.");
        return nullptr;
    }
    const QString sequenceId = args.value(QStringLiteral("sequence_id")).toString().trimmed();
    if (!sequenceId.isEmpty()) {
        QString uuidText = sequenceId;
        if (uuidText.startsWith(QLatin1String("sequence:"))) {
            uuidText = uuidText.mid(9);
        }
        uuid = QUuid(uuidText);
        if (uuid.isNull()) {
            error = QStringLiteral("sequence_id '%1' is not a valid sequence id. Use the form sequence:<uuid> as returned by the sequences tool.").arg(sequenceId);
            return nullptr;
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
        error = QStringLiteral("The open project has no sequence/timeline yet. Create a sequence first (sequences tool), then retry.");
        return nullptr;
    }
    auto model = doc->getTimeline(uuid, true);
    if (!model) {
        error = QStringLiteral("Sequence %1 is not loaded in the open project. Omit sequence_id for the active sequence, or pass a sequence:<uuid> from the sequences tool.")
                    .arg(uuid.toString(QUuid::WithoutBraces));
    }
    return model;
}

// Exactly one of bin_id / path / clip_id. clip_id also fixes the frame
// range to the clip's in/out (overridable) and is the only source that
// can take output_mode=effect. path respects allowed roots for reading.
Source resolveSource(const QJsonObject &args)
{
    Source source;
    source.folderId = QStringLiteral("-1");
    const QString binId = args.value(QStringLiteral("bin_id")).toString().trimmed();
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    const QString clipId = args.value(QStringLiteral("clip_id")).toString().trimmed();
    const int given = int(!binId.isEmpty()) + int(!path.isEmpty()) + int(!clipId.isEmpty());
    if (given != 1) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("ai_stabilize start needs exactly one source: \"clip_id\" (timeline clip:<uuid> from timeline_get; required for output_mode=effect), "
                                                 "\"bin_id\" (bin:<uuid> from bin_list) or \"path\" (media file inside the allowed roots)."));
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
    if (!binId.isEmpty()) {
        if (!pCore || !pCore->projectItemModel()) {
            source.error = codedError(QStringLiteral("no_project"),
                                      QStringLiteral("No project is open, so bin_id cannot resolve. Open a project first (project tool action \"open\"/\"new\"), "
                                                     "or pass \"path\" instead."));
            return source;
        }
        auto clip = findBinClip(binId);
        if (!clip) {
            source.error = codedError(QStringLiteral("stale_id"),
                                      QStringLiteral("No bin clip with id '%1' exists in the open project. Call bin_list to get current bin:<uuid> ids; ids from "
                                                     "another project do not carry over.")
                                          .arg(binId));
            return source;
        }
        fillFromBinClip(source, clip);
    } else {
        QUuid uuid;
        QString error;
        auto model = resolveTimeline(args, uuid, error);
        if (!model) {
            source.error = codedError(QStringLiteral("no_project"), error);
            return source;
        }
        const std::optional<ResolvedId> resolved = resolveId(clipId);
        if (!resolved.has_value() || resolved->kind != QLatin1String("clip") || resolved->sessionId < 0 || !model->isClip(resolved->sessionId)) {
            source.error = codedError(QStringLiteral("stale_id"),
                                      QStringLiteral("clip_id '%1' does not name a clip in this sequence. Call timeline_get for current clip:<uuid> ids and retry.").arg(clipId));
            return source;
        }
        const QString binClipId = model->getClipBinId(resolved->sessionId);
        auto clip = pCore->projectItemModel() ? pCore->projectItemModel()->getClipByBinID(binClipId) : nullptr;
        if (!clip) {
            source.error = codedError(QStringLiteral("stale_id"),
                                      QStringLiteral("Timeline clip '%1' has no bin clip behind it (title/sequence clip?). Stabilize its source via bin_id/path instead, "
                                                     "or pick a regular media clip from timeline_get.")
                                          .arg(clipId));
            return source;
        }
        fillFromBinClip(source, clip);
        source.clipId = clipId;
        source.sequenceId = QString(QLatin1String("sequence:") + uuid.toString(QUuid::WithoutBraces));
        const std::pair<int, int> inOut = model->getClipInOut(resolved->sessionId);
        source.inFrame = inOut.first;
        source.outFrame = inOut.second;
    }
    if (source.path.isEmpty() || !QFileInfo::exists(source.path)) {
        source.error = codedError(QStringLiteral("missing_media"),
                                  QStringLiteral("Source clip %1 file is missing on disk (%2). Relink it first (media_relink), then stabilize.")
                                      .arg(source.binId, source.path));
        return source;
    }
    source.ok = true;
    return source;
}

// ------------------------------------------------------------- backends
//
// Audit of what already exists (see REPORT.md): MLT vidstab + the GUI
// Stabilize job (src/jobs/stabilizetask.cpp, data/effects/vidstab.xml,
// hidden effect), frei0r.bigsh0t_stabilize_360 (360 only, two-phase),
// ffmpeg vidstab/deshake (deshake is even in data/excluded_effects.txt,
// so it is NOT in the effect catalog -- only reachable via ffmpeg).
// No AI/ML stabilizer exists in-tree; Gyroflow is detected on PATH but
// deliberately not wired (its CLI/project format is not verified here),
// so it reports available=false rather than pretending.

struct Backend {
    QString id; // mlt-vidstab | ffmpeg-vidstab | ffmpeg-deshake | frei0r-bigsh0t-360 | gyroflow
    bool available = false;
    QString detail;
    QString program; // melt / ffmpeg / gyroflow path when found
    bool effectOutput = false;
    bool rollingShutter = false;
    bool cropModes = false;
    bool shakinessAccuracy = false;
};

QString meltProgram()
{
    const QString configured = KdenliveSettings::meltpath();
    if (!configured.isEmpty() && QFileInfo::exists(configured)) {
        return configured;
    }
    return QStandardPaths::findExecutable(QStringLiteral("melt"));
}

QString ffmpegProgram()
{
    const QString configured = KdenliveSettings::ffmpegpath();
    if (!configured.isEmpty() && QFileInfo::exists(configured)) {
        return configured;
    }
    return QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
}

struct FfmpegProbe {
    bool probed = false;
    bool vidstab = false;
    bool deshake = false;
    bool libx264 = false;
};

// One synchronous probe, cached for the session: claiming ffmpeg-vidstab
// without libvidstab in the build would be a fabricated backend. The
// probe is bounded (5 s) and only runs when ffmpeg exists at all.
FfmpegProbe probeFfmpeg(const QString &ffmpeg)
{
    static FfmpegProbe cache;
    static QString cacheProgram;
    if (cache.probed && cacheProgram == ffmpeg) {
        return cache;
    }
    cache = FfmpegProbe();
    cacheProgram = ffmpeg;
    cache.probed = true;
    if (ffmpeg.isEmpty()) {
        return cache;
    }
    const auto run = [&ffmpeg](const QStringList &arguments) {
        QProcess process;
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.setProcessEnvironment(scrubbedChildEnvironment());
        process.start(ffmpeg, arguments);
        process.closeWriteChannel();
        if (!process.waitForFinished(kProbeTimeoutMs)) {
            process.kill();
            process.waitForFinished(1000);
            return QString();
        }
        return QString::fromUtf8(process.readAllStandardOutput());
    };
    const QString filters = run({QStringLiteral("-hide_banner"), QStringLiteral("-filters")});
    cache.vidstab = filters.contains(QLatin1String(" vidstabdetect ")) && filters.contains(QLatin1String(" vidstabtransform "));
    cache.deshake = filters.contains(QLatin1String(" deshake "));
    const QString encoders = run({QStringLiteral("-hide_banner"), QStringLiteral("-encoders")});
    cache.libx264 = encoders.contains(QLatin1String(" libx264 "));
    return cache;
}

std::vector<Backend> detectBackends()
{
    std::vector<Backend> out;
    const QString melt = meltProgram();
    const QString ffmpeg = ffmpegProgram();
    auto &repo = EffectsRepository::get();
    {
        Backend b;
        b.id = QStringLiteral("mlt-vidstab");
        b.program = melt;
        b.effectOutput = true;
        b.cropModes = true;
        b.shakinessAccuracy = true;
        const bool catalog = repo && repo->exists(QStringLiteral("vidstab"));
        if (!catalog) {
            b.detail = QStringLiteral("MLT vidstab filter not in the effects catalog (MLT built without vid.stab support); the GUI Stabilize job is unavailable too");
        } else if (melt.isEmpty()) {
            b.detail = QStringLiteral("vidstab is in the catalog but melt was not found (Kdenlive meltpath setting / PATH), so the analysis pass cannot run");
        } else {
            b.available = true;
            b.detail = QStringLiteral("MLT vidstab via %1 (same analysis pass as the GUI Stabilize clip job; new_clip is a .mlt wrapper + .trf, effect applies vidstab to a timeline clip)")
                           .arg(melt);
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("frei0r-bigsh0t-360");
        b.program = melt;
        b.effectOutput = true;
        const bool catalog = repo && repo->exists(QStringLiteral("frei0r.bigsh0t_stabilize_360"));
        if (!catalog) {
            b.detail = QStringLiteral("frei0r.bigsh0t_stabilize_360 not in the effects catalog (frei0r bigsh0t plugin not installed)");
        } else if (melt.isEmpty()) {
            b.detail = QStringLiteral("bigsh0t stabilize is in the catalog but melt was not found (Kdenlive meltpath setting / PATH)");
        } else {
            b.available = true;
            b.detail = QStringLiteral("frei0r VR360 Stabilize via %1; 360/equirectangular footage only, explicit backend choice only (never auto), effect output only")
                           .arg(melt);
        }
        out.push_back(b);
    }
    const FfmpegProbe probe = probeFfmpeg(ffmpeg);
    {
        Backend b;
        b.id = QStringLiteral("ffmpeg-vidstab");
        b.program = ffmpeg;
        b.cropModes = true;
        b.shakinessAccuracy = true;
        if (ffmpeg.isEmpty()) {
            b.detail = QStringLiteral("ffmpeg not found (Kdenlive ffmpegpath setting / PATH)");
        } else if (!probe.vidstab) {
            b.detail = QStringLiteral("%1 was built without libvidstab (no vidstabdetect/vidstabtransform filters)").arg(ffmpeg);
        } else if (!probe.libx264) {
            b.detail = QStringLiteral("%1 has vidstab filters but no libx264 encoder for the rendered output").arg(ffmpeg);
        } else {
            b.available = true;
            b.detail = QStringLiteral("ffmpeg vidstabdetect+vidstabtransform via %1 (renders a new media file, libx264)").arg(ffmpeg);
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("ffmpeg-deshake");
        b.program = ffmpeg;
        b.cropModes = true;
        b.rollingShutter = true;
        if (ffmpeg.isEmpty()) {
            b.detail = QStringLiteral("ffmpeg not found (Kdenlive ffmpegpath setting / PATH)");
        } else if (!probe.deshake) {
            b.detail = QStringLiteral("%1 has no deshake filter").arg(ffmpeg);
        } else if (!probe.libx264) {
            b.detail = QStringLiteral("%1 has deshake but no libx264 encoder for the rendered output").arg(ffmpeg);
        } else {
            b.available = true;
            b.detail = QStringLiteral("ffmpeg deshake via %1 (block-motion compensation; the only backend here that mitigates rolling-shutter/jello, not gyro-based correction)")
                           .arg(ffmpeg);
        }
        out.push_back(b);
    }
    {
        Backend b;
        b.id = QStringLiteral("gyroflow");
        b.program = QStandardPaths::findExecutable(QStringLiteral("gyroflow"));
        b.available = false; // detected, deliberately not wired (see header)
        b.detail = b.program.isEmpty()
            ? QStringLiteral("Gyroflow not on PATH; no AI/gyro stabilization backend is bundled with mcplive")
            : QStringLiteral("Gyroflow found at %1 but not wired into ai_stabilize yet (needs gyro data in the footage and a verified CLI contract); use mlt-vidstab/ffmpeg-vidstab meanwhile")
                  .arg(b.program);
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
        QJsonObject caps;
        caps.insert(QStringLiteral("effect_output"), b.effectOutput);
        caps.insert(QStringLiteral("rolling_shutter"), b.rollingShutter);
        caps.insert(QStringLiteral("crop_modes"), b.cropModes);
        caps.insert(QStringLiteral("shakiness_accuracy"), b.shakinessAccuracy);
        entry.insert(QStringLiteral("capabilities"), caps);
        array.append(entry);
    }
    return array;
}

QString noBackendMessage()
{
    return QStringLiteral("No stabilization backend is available, so nothing was stabilized. Options: (1) MLT built with vid.stab support plus melt on PATH / in "
                          "Kdenlive settings (enables mlt-vidstab, the GUI Stabilize job); (2) an ffmpeg built with libvidstab + libx264 on PATH / in Kdenlive "
                          "settings (ffmpeg-vidstab, and deshake for rolling shutter); (3) the frei0r bigsh0t plugin for 360 footage. Call ai_stabilize action "
                          "\"backends\" to see what was detected.");
}

// --------------------------------------------------------------- params

struct Params {
    QString backend;   // requested, empty = auto
    QString output;    // new_clip | effect | file
    int smoothness = 50; // 0..100
    QString cropMode;  // zoom | black | keep
    bool cropModeGiven = false;
    bool rollingShutter = false;
    int shakiness = 4; // vidstab XML default, 1..10
    int accuracy = 8;  // vidstab XML default, 1..10
    bool shakinessGiven = false;
    bool accuracyGiven = false;

    int smoothingFrames() const { return int(std::llround(smoothness * 30.0 / 100.0)); } // 50 -> 15 (ffmpeg default)
    int deshakeRadius() const { return 4 + int(std::llround(smoothness * 28.0 / 100.0)); }
    int vidstabCrop() const { return cropMode == QLatin1String("black") ? 1 : 0; }
    int vidstabOptzoom() const { return cropMode == QLatin1String("zoom") ? 1 : 0; }
    QJsonObject json() const
    {
        QJsonObject out;
        out.insert(QStringLiteral("smoothness"), smoothness);
        out.insert(QStringLiteral("crop_mode"), cropMode);
        out.insert(QStringLiteral("rolling_shutter"), rollingShutter);
        out.insert(QStringLiteral("shakiness"), shakiness);
        out.insert(QStringLiteral("accuracy"), accuracy);
        return out;
    }
};

/** Why @p backend cannot honor @p params/output, or empty when it can. */
QString incompatibility(const Backend &backend, const Params &params)
{
    if (params.output == QLatin1String("effect") && !backend.effectOutput) {
        return QStringLiteral("backend \"%1\" renders a file and cannot apply an effect; output_mode=effect needs mlt-vidstab (or frei0r-bigsh0t-360 for 360 footage), "
                              "or use output_mode=new_clip/file with this backend")
            .arg(backend.id);
    }
    if (params.rollingShutter && !backend.rollingShutter) {
        return QStringLiteral("rolling_shutter=true needs ffmpeg-deshake (block-motion compensation); backend \"%1\" does global camera-path smoothing only and "
                              "cannot correct rolling-shutter/jello. Drop rolling_shutter or pick backend=ffmpeg-deshake (output_mode=new_clip/file)")
            .arg(backend.id);
    }
    if (params.cropModeGiven && !backend.cropModes) {
        return QStringLiteral("backend \"%1\" has no crop_mode (360 stabilization reprojects the sphere); drop crop_mode or pick a vidstab/deshake backend")
            .arg(backend.id);
    }
    if ((params.shakinessGiven || params.accuracyGiven) && !backend.shakinessAccuracy) {
        return QStringLiteral("shakiness/accuracy are vidstab detection parameters; backend \"%1\" does not take them. Drop them or pick mlt-vidstab/ffmpeg-vidstab")
            .arg(backend.id);
    }
    return QString();
}

// ------------------------------------------------------------------ job

struct Job {
    QString id;
    QString state = QStringLiteral("queued"); // queued|analyzing|transforming|done|error|cancelled
    QString backend;
    Params params;
    Source source;
    QString output; // new_clip | effect | file
    QString outputPath;
    QString analysisPath; // .trf / .bigsh0t360motion, when the backend writes one
    Fps fps;
    double progress = -1; // 0..1, -1 unknown
    double lastMirroredProgress = -2;
    double progressBase = 0;  // two-pass weighting: analyzing 0..0.5, transforming 0.5..1
    double progressSpan = 1;
    QString error;
    QString logTail;
    QString newBinId;   // output_mode=new_clip: bin:<uuid> of the added clip
    QString effectId;   // output_mode=effect: effect:<uuid>
    int effectIndex = -1;
    bool undoable = false;
    QProcess *process = nullptr;
    QTimer *timer = nullptr;
    qint64 startedMs = 0;
    qint64 finishedMs = 0;

    int rangeFrames() const
    {
        if (source.inFrame >= 0 && source.outFrame >= source.inFrame) {
            return source.outFrame - source.inFrame + 1;
        }
        return source.durationFrames;
    }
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
    // melt: "percentage: 42"; ffmpeg -progress: "out_time_us=1234567".
    static const QRegularExpression meltPercent(QStringLiteral("percentage:\\s*(\\d{1,3})"));
    auto it = meltPercent.globalMatch(chunk);
    while (it.hasNext()) {
        const int value = it.next().captured(1).toInt();
        if (value >= 0 && value <= 100) {
            job.progress = job.progressBase + job.progressSpan * (value / 100.0);
        }
    }
    const int frames = job.rangeFrames();
    if (frames > 0) {
        static const QRegularExpression outTime(QStringLiteral("out_time_us=(\\d+)"));
        auto timeIt = outTime.globalMatch(chunk);
        while (timeIt.hasNext()) {
            const double seconds = timeIt.next().captured(1).toDouble() / 1000000.0;
            const double total = frames / job.fps.value();
            if (total > 0) {
                job.progress = job.progressBase + job.progressSpan * qBound(0.0, seconds / total, 1.0);
            }
        }
    }
}

// ------------------------------------------------------- JobRegistry mirror
// Same contract as transcribe/render: the generic registry mints the
// job_id, local state stays authoritative for result, progress/state
// sync into JobRegistry, and `jobs cancel` kills the real process via
// the registry cancel callback (marshalled to the GUI thread).

void mirrorProgress(const std::shared_ptr<Job> &job)
{
    if (job->progress < 0 || job->progress == job->lastMirroredProgress) {
        return;
    }
    job->lastMirroredProgress = job->progress;
    JobRegistry::instance().updateProgress(job->id, job->progress,
                                           QStringLiteral("stabilizing (%1, %2)").arg(job->backend, job->state));
}

QJsonObject jobResultJson(const Job &job)
{
    QJsonObject out;
    out.insert(QStringLiteral("backend"), job.backend);
    out.insert(QStringLiteral("output_mode"), job.output);
    out.insert(QStringLiteral("params"), job.params.json());
    out.insert(QStringLiteral("source"), job.source.path);
    if (!job.source.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), job.source.binId);
    }
    if (!job.source.clipId.isEmpty()) {
        out.insert(QStringLiteral("clip_id"), job.source.clipId);
    }
    out.insert(QStringLiteral("in_frame"), job.source.inFrame >= 0 ? QJsonValue(job.source.inFrame) : QJsonValue());
    out.insert(QStringLiteral("out_frame"), job.source.outFrame >= 0 ? QJsonValue(job.source.outFrame) : QJsonValue());
    out.insert(QStringLiteral("fps"), job.fps.json());
    if (!job.outputPath.isEmpty()) {
        out.insert(QStringLiteral("output_path"), job.outputPath);
    }
    if (!job.analysisPath.isEmpty()) {
        out.insert(QStringLiteral("analysis_path"), job.analysisPath);
    }
    if (!job.newBinId.isEmpty()) {
        out.insert(QStringLiteral("new_bin_id"), job.newBinId);
    }
    if (!job.effectId.isEmpty()) {
        out.insert(QStringLiteral("effect_id"), job.effectId);
        out.insert(QStringLiteral("effect_index"), job.effectIndex);
    }
    out.insert(QStringLiteral("undoable"), job.undoable);
    return out;
}

void requestCancel(const std::shared_ptr<Job> &job);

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
        QJsonObject result = jobResultJson(*job);
        result.insert(QStringLiteral("hint"), QStringLiteral("Full result via ai_stabilize action \"result\" with this job_id."));
        registry.complete(job->id, result, QStringLiteral("stabilization done"));
    } else if (state == QLatin1String("error")) {
        registry.fail(job->id, error, jobResultJson(*job));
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
    // Remove the partial output we created (start refused to overwrite
    // anything, so this file is ours); keep the analysis file, it is
    // small and reusable for a retry.
    if (!job->outputPath.isEmpty() && job->output != QLatin1String("effect")) {
        QFile::remove(job->outputPath);
    }
    finishJob(job, QStringLiteral("cancelled"));
}

// ------------------------------------------------------- applying output
// Runs on the GUI thread when the process chain succeeds. Both project
// mutations are single undo steps: addProjectClipInFolder pushes its
// own "Add clip" undo (jobId "" = NoAction, so the GUI job-completion
// setting can never turn this into replace-original), and the effect
// application is wrapped in one undo macro like runMutation does.

bool applyNewClip(const std::shared_ptr<Job> &job, QString &error)
{
    if (!pCore || !pCore->currentDoc() || !pCore->projectItemModel()) {
        error = QStringLiteral("Stabilized file was written to %1 but no project/bin is open to add it to. Open the project and import it (bin_import), "
                               "or re-run with output_mode=file.")
                    .arg(job->outputPath);
        return false;
    }
    // pCore->bin() is the GUI Bin widget: null headless, where the
    // project model exists without it. Use the headless-safe creator
    // (same path as bin_import) when there is no widget.
    bool added = false;
    if (pCore->bin()) {
        added = pCore->bin()->addProjectClipInFolder(job->outputPath, job->source.binClipId, job->source.folderId, QString());
    } else {
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        const QString folder = job->source.folderId.isEmpty() ? pCore->projectItemModel()->getRootFolder()->clipId() : job->source.folderId;
        const QString binId = ClipCreator::createClipFromFile(job->outputPath, folder, pCore->projectItemModel(), undo, redo);
        added = !binId.isEmpty() && binId != QLatin1String("-1");
        if (added) {
            pCore->pushUndo(undo, redo, QStringLiteral("Add stabilized clip"));
        }
    }
    if (!added) {
        error = QStringLiteral("Stabilized file was written to %1 but adding it to the bin failed. Import it manually (bin_import path=%1).").arg(job->outputPath);
        return false;
    }
    job->undoable = true;
    const QStringList ids = pCore->projectItemModel()->getClipByUrl(QFileInfo(job->outputPath));
    if (!ids.isEmpty()) {
        auto clip = pCore->projectItemModel()->getClipByBinID(ids.first());
        if (clip) {
            const QString controlUuid = normalizeUuidString(clip->getControlUuid());
            job->newBinId = QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
        }
    }
    return true;
}

std::shared_ptr<EffectItemModel> effectAt(const std::shared_ptr<EffectStackModel> &stack, int row)
{
    if (!stack || row < 0 || row >= stack->rowCount()) {
        return nullptr;
    }
    return std::dynamic_pointer_cast<EffectItemModel>(stack->getEffectStackRow(row));
}

bool applyEffect(const std::shared_ptr<Job> &job, QString &error)
{
    QJsonObject timelineArgs;
    if (!job->source.sequenceId.isEmpty()) {
        timelineArgs.insert(QStringLiteral("sequence_id"), job->source.sequenceId);
    }
    QUuid uuid;
    auto model = resolveTimeline(timelineArgs, uuid, error);
    if (!model) {
        error = QStringLiteral("Analysis finished (%1) but the effect could not be applied: %2 Re-run ai_stabilize start, or apply the effect manually.")
                    .arg(job->analysisPath, error);
        return false;
    }
    const std::optional<ResolvedId> resolved = resolveId(job->source.clipId);
    if (!resolved.has_value() || resolved->kind != QLatin1String("clip") || resolved->sessionId < 0 || !model->isClip(resolved->sessionId)) {
        error = QStringLiteral("Analysis finished (%1) but clip %2 no longer exists in the sequence, so no effect was applied. Re-run ai_stabilize start on a "
                               "current clip_id from timeline_get.")
                    .arg(job->analysisPath, job->source.clipId);
        return false;
    }
    const bool bigsh0t = job->backend == QLatin1String("frei0r-bigsh0t-360");
    const QString catalogId = bigsh0t ? QStringLiteral("frei0r.bigsh0t_stabilize_360") : QStringLiteral("vidstab");
    auto stack = model->getClipEffectStackModel(resolved->sessionId);
    if (!stack) {
        error = QStringLiteral("Clip %1 has no effect stack, so the stabilized effect cannot be applied. Use output_mode=new_clip instead.").arg(job->source.clipId);
        return false;
    }
    const int before = stack->rowCount();
    std::shared_ptr<DocUndoStack> undoStack = pCore ? pCore->undoStack() : nullptr;
    if (undoStack) {
        undoStack->beginMacro(QStringLiteral("ai_stabilize effect"));
    }
    const bool added = !model->addClipEffect(resolved->sessionId, catalogId, false).isEmpty();
    const int row = stack->rowCount() - 1;
    auto item = added && row >= before ? effectAt(stack, row) : nullptr;
    if (!item) {
        if (undoStack) {
            undoStack->endMacro();
        }
        error = QStringLiteral("The editor refused to add the '%1' effect to clip %2 (audio-only clip, or the effect is unavailable). The analysis file %3 was "
                               "kept; use output_mode=new_clip for a stabilized clip instead.")
                    .arg(catalogId, job->source.clipId, job->analysisPath);
        return false;
    }
    // Parameters as one more undo entry inside the same macro (same
    // pattern as effect_edit applyParams); filename/analysisFile also
    // go straight onto the MLT filter, vidstab's filename is not an
    // XML parameter of data/effects/vidstab.xml.
    std::vector<std::pair<QString, QString>> params;
    if (bigsh0t) {
        const QString smooth = QString::number(qBound(1, job->params.smoothness, 100));
        params = {{QStringLiteral("analyze"), QStringLiteral("0")},
                  {QStringLiteral("analysisFile"), job->analysisPath},
                  {QStringLiteral("stabilizeYaw"), QStringLiteral("100")},
                  {QStringLiteral("stabilizePitch"), QStringLiteral("100")},
                  {QStringLiteral("stabilizeRoll"), QStringLiteral("100")},
                  {QStringLiteral("smoothYaw"), smooth},
                  {QStringLiteral("smoothPitch"), smooth},
                  {QStringLiteral("smoothRoll"), smooth}};
        item->filter().set("analysisFile", job->analysisPath.toUtf8().constData());
    } else {
        params = {{QStringLiteral("filename"), job->analysisPath},
                  {QStringLiteral("smoothing"), QString::number(job->params.smoothingFrames())},
                  {QStringLiteral("crop"), QString::number(job->params.vidstabCrop())},
                  {QStringLiteral("optzoom"), QString::number(job->params.vidstabOptzoom())},
                  {QStringLiteral("shakiness"), QString::number(job->params.shakiness)},
                  {QStringLiteral("accuracy"), QString::number(job->params.accuracy)},
                  {QStringLiteral("analyse"), QStringLiteral("0")},
                  {QStringLiteral("reload"), QStringLiteral("1")}};
        item->filter().set("filename", job->analysisPath.toUtf8().constData());
    }
    std::vector<std::pair<QString, QString>> beforeParams;
    for (const auto &pair : params) {
        beforeParams.emplace_back(pair.first, item->getParam(pair.first));
        item->setParameter(pair.first, pair.second);
    }
    Fun undo = [item, beforeParams]() {
        for (const auto &pair : beforeParams) {
            item->setParameter(pair.first, pair.second);
        }
        return true;
    };
    Fun redo = [item, params]() {
        for (const auto &pair : params) {
            item->setParameter(pair.first, pair.second);
        }
        return true;
    };
    pCore->pushUndo(new FunctionalUndoCommand(undo, redo, QStringLiteral("Set stabilization parameters")));
    const QString effectUuid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    item->filter().set("kdenlive:mcp_id", effectUuid.toUtf8().constData());
    if (undoStack) {
        undoStack->endMacro();
    }
    job->effectId = QString(QLatin1String("effect:") + effectUuid);
    job->effectIndex = row;
    job->undoable = true;
    return true;
}

void completeJob(const std::shared_ptr<Job> &job)
{
    QString error;
    bool ok = true;
    if (job->output == QLatin1String("new_clip")) {
        ok = applyNewClip(job, error);
    } else if (job->output == QLatin1String("effect")) {
        ok = applyEffect(job, error);
    }
    if (!ok) {
        finishJob(job, QStringLiteral("error"), error);
        return;
    }
    finishJob(job, QStringLiteral("done"));
}

// ------------------------------------------------------------ job chain

void startProcess(const std::shared_ptr<Job> &job, const QString &program, const QStringList &arguments, const QString &workingDirectory,
                  const std::function<void(int, QProcess::ExitStatus)> &onFinished)
{
    auto *process = new QProcess();
    job->process = process;
    process->setProcessChannelMode(QProcess::MergedChannels);
    if (!workingDirectory.isEmpty()) {
        process->setWorkingDirectory(workingDirectory);
    }
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [job, process]() {
        appendLog(*job, QString::fromUtf8(process->readAllStandardOutput()));
        mirrorProgress(job);
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [job, onFinished](int exitCode, QProcess::ExitStatus status) {
                         if (job->state == QLatin1String("cancelled") || job->state == QLatin1String("error")
                             || job->state == QLatin1String("done")) {
                             return; // timeout/cancel already finished the job
                         }
                         if (job->timer) {
                             job->timer->stop();
                         }
                         onFinished(exitCode, status);
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [job](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && job->state != QLatin1String("cancelled")) {
            finishJob(job, QStringLiteral("error"),
                      QStringLiteral("Failed to start stabilization process (%1). Check the backend install (ai_stabilize action \"backends\"). Log: %2")
                          .arg(job->backend, job->logTail.right(500)));
        }
    });
    if (job->timer) {
        job->timer->deleteLater();
    }
    auto *timer = new QTimer();
    job->timer = timer;
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [job, process]() {
        process->kill();
        finishJob(job, QStringLiteral("error"),
                  QStringLiteral("Stabilization timed out after 1 h and was killed. Try a shorter range (in_frame/out_frame) or a lower accuracy. Log tail: %1")
                      .arg(job->logTail.right(500)));
    });
    timer->start(kJobTimeoutMs);
    process->setProcessEnvironment(scrubbedChildEnvironment());
    process->start(program, arguments);
    process->closeWriteChannel();
}

void setStage(const std::shared_ptr<Job> &job, const QString &state, double base, double span, const QString &message)
{
    job->state = state;
    job->progressBase = base;
    job->progressSpan = span;
    if (job->progress < base) {
        job->progress = base;
    }
    JobRegistry::instance().updateProgress(job->id, job->progress, message);
}

QString stageFailure(const std::shared_ptr<Job> &job, const QString &what, int exitCode)
{
    return QStringLiteral("%1 failed (exit %2, backend %3). Log tail: %4").arg(what).arg(exitCode).arg(job->backend, job->logTail.right(800));
}

/** Escape a path for an ffmpeg filtergraph option value. */
QString ffmpegFilterEscape(const QString &path)
{
    QString out = path;
    out.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    out.replace(QLatin1Char(':'), QStringLiteral("\\:"));
    out.replace(QLatin1Char('\''), QStringLiteral("\\'"));
    out.replace(QLatin1Char(','), QStringLiteral("\\,"));
    out.replace(QLatin1Char(';'), QStringLiteral("\\;"));
    out.replace(QLatin1Char('['), QStringLiteral("\\["));
    out.replace(QLatin1Char(']'), QStringLiteral("\\]"));
    return out;
}

QString ffmpegTrimVideo(const Job &job)
{
    if (job.source.inFrame < 0 || job.source.outFrame < job.source.inFrame) {
        return QString();
    }
    return QStringLiteral("trim=start_frame=%1:end_frame=%2,setpts=PTS-STARTPTS,").arg(job.source.inFrame).arg(job.source.outFrame + 1);
}

QStringList ffmpegOutputArgs(const Job &job, const QString &videoFilter)
{
    QStringList arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-progress"), QStringLiteral("pipe:1"),
                             QStringLiteral("-y"), QStringLiteral("-i"), job.source.path,
                             QStringLiteral("-vf"), videoFilter,
                             QStringLiteral("-map"), QStringLiteral("0:v:0"), QStringLiteral("-map"), QStringLiteral("0:a?")};
    if (job.source.inFrame >= 0 && job.source.outFrame >= job.source.inFrame) {
        const double start = job.source.inFrame / job.fps.value();
        const double end = (job.source.outFrame + 1) / job.fps.value();
        arguments << QStringLiteral("-af") << QStringLiteral("atrim=start=%1:end=%2,asetpts=PTS-STARTPTS").arg(start, 0, 'f', 6).arg(end, 0, 'f', 6);
    }
    arguments << QStringLiteral("-c:v") << QStringLiteral("libx264") << QStringLiteral("-crf") << QStringLiteral("18") << QStringLiteral("-preset")
              << QStringLiteral("medium") << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p") << QStringLiteral("-c:a") << QStringLiteral("aac")
              << QStringLiteral("-b:a") << QStringLiteral("192k");
    const QString suffix = QFileInfo(job.outputPath).suffix().toLower();
    if (suffix == QLatin1String("mp4") || suffix == QLatin1String("mov")) {
        arguments << QStringLiteral("-movflags") << QStringLiteral("+faststart");
    }
    arguments << job.outputPath;
    return arguments;
}

void runFfmpegVidstabTransform(const std::shared_ptr<Job> &job, const QString &ffmpeg)
{
    setStage(job, QStringLiteral("transforming"), 0.5, 0.5, QStringLiteral("stabilizing (ffmpeg vidstabtransform)"));
    const QString filter = ffmpegTrimVideo(*job)
        + QStringLiteral("vidstabtransform=input=%1:smoothing=%2:crop=%3:optzoom=%4:zoom=0")
              .arg(ffmpegFilterEscape(job->analysisPath))
              .arg(job->params.smoothingFrames())
              .arg(job->params.cropMode == QLatin1String("black") ? QStringLiteral("black") : QStringLiteral("keep"))
              .arg(job->params.vidstabOptzoom());
    startProcess(job, ffmpeg, ffmpegOutputArgs(*job, filter), QString(), [job](int exitCode, QProcess::ExitStatus status) {
        if (status == QProcess::CrashExit || exitCode != 0 || !QFileInfo::exists(job->outputPath)) {
            QFile::remove(job->outputPath);
            finishJob(job, QStringLiteral("error"), stageFailure(job, QStringLiteral("ffmpeg vidstabtransform"), exitCode));
            return;
        }
        completeJob(job);
    });
}

void runJob(const std::shared_ptr<Job> &job, const Backend &backend)
{
    if (backend.id == QLatin1String("ffmpeg-vidstab")) {
        setStage(job, QStringLiteral("analyzing"), 0, 0.5, QStringLiteral("analyzing motion (ffmpeg vidstabdetect)"));
        const QString filter = ffmpegTrimVideo(*job)
            + QStringLiteral("vidstabdetect=result=%1:shakiness=%2:accuracy=%3:stepsize=6:mincontrast=0.3")
                  .arg(ffmpegFilterEscape(job->analysisPath))
                  .arg(job->params.shakiness)
                  .arg(job->params.accuracy);
        const QStringList arguments = {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-progress"), QStringLiteral("pipe:1"),
                                       QStringLiteral("-y"), QStringLiteral("-i"), job->source.path, QStringLiteral("-vf"), filter,
                                       QStringLiteral("-an"), QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")};
        const QString ffmpeg = backend.program;
        startProcess(job, ffmpeg, arguments, QString(), [job, ffmpeg](int exitCode, QProcess::ExitStatus status) {
            if (status == QProcess::CrashExit || exitCode != 0 || !QFileInfo::exists(job->analysisPath)) {
                finishJob(job, QStringLiteral("error"),
                          stageFailure(job, QStringLiteral("ffmpeg vidstabdetect (no .trf written)"), exitCode));
                return;
            }
            runFfmpegVidstabTransform(job, ffmpeg);
        });
        return;
    }
    if (backend.id == QLatin1String("ffmpeg-deshake")) {
        setStage(job, QStringLiteral("transforming"), 0, 1, QStringLiteral("stabilizing (ffmpeg deshake)"));
        const QString edge = job->params.cropMode == QLatin1String("black") ? QStringLiteral("blank")
            : job->params.cropMode == QLatin1String("keep")                ? QStringLiteral("original")
                                                                            : QStringLiteral("mirror");
        QString filter = ffmpegTrimVideo(*job)
            + QStringLiteral("deshake=rx=%1:ry=%1:edge=%2:blocksize=8").arg(job->params.deshakeRadius()).arg(edge);
        if (job->params.cropMode == QLatin1String("zoom")) {
            filter += QStringLiteral(",crop=trunc(iw/1.08/2)*2:trunc(ih/1.08/2)*2,scale=trunc(iw*1.08/2)*2:trunc(ih*1.08/2)*2");
        }
        startProcess(job, backend.program, ffmpegOutputArgs(*job, filter), QString(), [job](int exitCode, QProcess::ExitStatus status) {
            if (status == QProcess::CrashExit || exitCode != 0 || !QFileInfo::exists(job->outputPath)) {
                QFile::remove(job->outputPath);
                finishJob(job, QStringLiteral("error"), stageFailure(job, QStringLiteral("ffmpeg deshake"), exitCode));
                return;
            }
            completeJob(job);
        });
        return;
    }
    // melt backends: mlt-vidstab / frei0r-bigsh0t-360. Same producer
    // shape as StabilizeTask::run (profile, enforced params, in/out).
    const bool bigsh0t = backend.id == QLatin1String("frei0r-bigsh0t-360");
    setStage(job, QStringLiteral("analyzing"), 0, 1,
             bigsh0t ? QStringLiteral("analyzing 360 motion (melt bigsh0t)") : QStringLiteral("analyzing motion (melt vidstab)"));
    QStringList arguments = {QStringLiteral("-loglevel"), QStringLiteral("error"), QStringLiteral("progress=1"), QStringLiteral("-profile"),
                             pCore ? pCore->getCurrentProfilePath() : QString(), job->source.path};
    for (const QString &param : job->source.enforcedParams) {
        if (!param.startsWith(QLatin1Char('-'))) {
            arguments << param;
        }
    }
    if (job->source.inFrame >= 0) {
        arguments << QStringLiteral("in=%1").arg(job->source.inFrame);
    }
    if (job->source.outFrame >= 0) {
        arguments << QStringLiteral("out=%1").arg(job->source.outFrame);
    }
    if (bigsh0t) {
        // frei0r parameters are normalized 0..1 at the MLT service level
        // (the XML factor converts for the GUI widgets).
        const double smooth = qBound(0.01, job->params.smoothness / 100.0, 1.0);
        arguments << QStringLiteral("-attach") << QStringLiteral("frei0r.bigsh0t_stabilize_360") << QStringLiteral("analyze=1")
                  << QStringLiteral("analysisFile=%1").arg(job->analysisPath) << QStringLiteral("stabilizeYaw=1")
                  << QStringLiteral("stabilizePitch=1") << QStringLiteral("stabilizeRoll=1")
                  << QStringLiteral("smoothYaw=%1").arg(smooth, 0, 'f', 3) << QStringLiteral("smoothPitch=%1").arg(smooth, 0, 'f', 3)
                  << QStringLiteral("smoothRoll=%1").arg(smooth, 0, 'f', 3);
    } else {
        arguments << QStringLiteral("-attach") << QStringLiteral("vidstab")
                  << QStringLiteral("shakiness=%1").arg(job->params.shakiness) << QStringLiteral("accuracy=%1").arg(job->params.accuracy)
                  << QStringLiteral("smoothing=%1").arg(job->params.smoothingFrames()) << QStringLiteral("crop=%1").arg(job->params.vidstabCrop())
                  << QStringLiteral("optzoom=%1").arg(job->params.vidstabOptzoom()) << QStringLiteral("filename=%1").arg(job->analysisPath);
    }
    QString workingDirectory;
    if (job->output == QLatin1String("effect")) {
        // Analysis only; the effect is applied to the clip afterwards.
        arguments << QStringLiteral("-consumer") << QStringLiteral("null") << QStringLiteral("all=1") << QStringLiteral("terminate_on_pause=1");
        workingDirectory = QFileInfo(job->analysisPath).absolutePath();
    } else {
        const QDir outputDir = QFileInfo(job->outputPath).absoluteDir();
        workingDirectory = outputDir.absolutePath();
        arguments << QStringLiteral("-consumer") << QStringLiteral("xml:%1").arg(job->outputPath) << QStringLiteral("all=1")
                  << QStringLiteral("terminate_on_pause=1") << QStringLiteral("root=%1").arg(outputDir.absolutePath()) << QStringLiteral("no_root=1");
    }
    startProcess(job, backend.program, arguments, workingDirectory, [job](int exitCode, QProcess::ExitStatus status) {
        const bool analysisOk = QFileInfo::exists(job->analysisPath);
        const bool outputOk = job->output == QLatin1String("effect") || QFileInfo::exists(job->outputPath);
        if (status == QProcess::CrashExit || exitCode != 0 || !analysisOk || !outputOk) {
            if (job->output != QLatin1String("effect")) {
                QFile::remove(job->outputPath);
            }
            finishJob(job, QStringLiteral("error"),
                      stageFailure(job,
                                   !analysisOk ? QStringLiteral("melt stabilization analysis (no analysis file written)")
                                               : QStringLiteral("melt stabilization"),
                                   exitCode));
            return;
        }
        completeJob(job);
    });
}

// ---------------------------------------------------------------- actions

ToolResult startJob(const QJsonObject &args, bool dryRun)
{
    Source source = resolveSource(args);
    if (!source.ok) {
        return source.error;
    }
    Params params;
    params.backend = args.value(QStringLiteral("backend")).toString().trimmed();
    if (AiContract::wantsCloud(args)) {
        return AiContract::allowCloud(args) ? AiContract::cloudUnavailable(QStringLiteral("ai_stabilize"))
                                            : AiContract::cloudRefusal(QStringLiteral("ai_stabilize"));
    }
    if (params.backend == QLatin1String("auto")) {
        params.backend.clear();
    }
    params.output = args.value(QStringLiteral("output_mode")).toString().trimmed();
    if (params.output.isEmpty()) {
        params.output = QStringLiteral("new_clip");
    }
    if (params.output != QLatin1String("new_clip") && params.output != QLatin1String("effect") && params.output != QLatin1String("file")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"output_mode\" must be \"new_clip\" (stabilized clip added to the bin), \"effect\" (apply to the timeline clip, clip_id only) "
                                         "or \"file\" (write the file only); got \"%1\".")
                              .arg(params.output));
    }
    if (params.output == QLatin1String("effect") && source.clipId.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("output_mode=effect needs \"clip_id\" (the timeline clip the effect is applied to). Pass clip_id from timeline_get, or use "
                                         "output_mode=new_clip/file with bin_id/path."));
    }
    if (params.output == QLatin1String("new_clip") && (!pCore || !pCore->currentDoc() || !pCore->projectItemModel())) {
        return codedError(QStringLiteral("no_project"),
                          QStringLiteral("output_mode=new_clip adds the stabilized clip to the project bin, but no project/bin is open. Open a project first, or use "
                                         "output_mode=file to just write the stabilized file."));
    }
    ToolResult error;
    if (!intArg(args, QStringLiteral("smoothness"), 50, 0, 100, params.smoothness, error)
        || !intArg(args, QStringLiteral("shakiness"), 4, 1, 10, params.shakiness, error)
        || !intArg(args, QStringLiteral("accuracy"), 8, 1, 10, params.accuracy, error)) {
        return error;
    }
    params.shakinessGiven = args.contains(QStringLiteral("shakiness"));
    params.accuracyGiven = args.contains(QStringLiteral("accuracy"));
    params.cropMode = args.value(QStringLiteral("crop_mode")).toString().trimmed();
    params.cropModeGiven = !params.cropMode.isEmpty();
    if (params.cropMode.isEmpty()) {
        params.cropMode = QStringLiteral("zoom");
    }
    if (params.cropMode != QLatin1String("zoom") && params.cropMode != QLatin1String("black") && params.cropMode != QLatin1String("keep")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("\"crop_mode\" must be \"zoom\" (optimal zoom hides the borders), \"black\" (black borders) or \"keep\" (keep the border "
                                         "area); got \"%1\".")
                              .arg(params.cropMode));
    }
    params.rollingShutter = args.value(QStringLiteral("rolling_shutter")).toBool(false);

    // Frame range: integer frames only. clip_id defaults to the clip's
    // in/out; bin_id/path need both ends or neither (whole file).
    int inFrame = source.inFrame;
    int outFrame = source.outFrame;
    if (!intArg(args, QStringLiteral("in_frame"), inFrame, -1, 100000000, inFrame, error)
        || !intArg(args, QStringLiteral("out_frame"), outFrame, -1, 100000000, outFrame, error)) {
        return error;
    }
    if ((inFrame < 0) != (outFrame < 0)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Pass both \"in_frame\" and \"out_frame\" (integer frames, inclusive) or neither for the whole clip/file."));
    }
    if (inFrame >= 0 && outFrame < inFrame) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("out_frame %1 is before in_frame %2. Pass an inclusive integer frame range with out_frame >= in_frame.")
                              .arg(outFrame)
                              .arg(inFrame));
    }
    source.inFrame = inFrame;
    source.outFrame = outFrame;

    const QString outputPathArg = args.value(QStringLiteral("output_path")).toString().trimmed();
    const QString analysisPathArg = args.value(QStringLiteral("analysis_path")).toString().trimmed();
    if (params.output == QLatin1String("effect") && !outputPathArg.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("output_mode=effect writes no media file, so \"output_path\" does not apply; use \"analysis_path\" for the .trf/.bigsh0t360motion "
                                         "file, or output_mode=new_clip/file for a file."));
    }

    // Backend selection.
    const std::vector<Backend> backends = detectBackends();
    const Backend *chosen = nullptr;
    if (!params.backend.isEmpty()) {
        for (const Backend &b : backends) {
            if (b.id == params.backend) {
                chosen = &b;
                break;
            }
        }
        if (!chosen) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Unknown backend \"%1\". Valid: mlt-vidstab, ffmpeg-vidstab, ffmpeg-deshake, frei0r-bigsh0t-360, gyroflow, or omit "
                                             "for auto.")
                                  .arg(params.backend));
        }
        if (!chosen->available) {
            if (dryRun) {
                return AiContract::dryPlan(QStringLiteral("ai_stabilize"), chosen->id, false, backendsJson(backends));
            }
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            return codedError(QStringLiteral("no_backend"),
                              QStringLiteral("Backend \"%1\" is not available: %2. %3").arg(chosen->id, chosen->detail, noBackendMessage()), extra);
        }
        const QString reason = incompatibility(*chosen, params);
        if (!reason.isEmpty()) {
            return codedError(QStringLiteral("unsupported_parameter"), reason);
        }
    } else {
        QStringList preference;
        const QString outputSuffix = QFileInfo(outputPathArg).suffix().toLower();
        if (params.output == QLatin1String("effect")) {
            preference = {QStringLiteral("mlt-vidstab")}; // bigsh0t is 360-only: never auto
        } else if (params.rollingShutter) {
            preference = {QStringLiteral("ffmpeg-deshake")};
        } else if (outputSuffix == QLatin1String("mp4") || outputSuffix == QLatin1String("mkv") || outputSuffix == QLatin1String("mov")) {
            preference = {QStringLiteral("ffmpeg-vidstab"), QStringLiteral("ffmpeg-deshake")};
        } else if (outputSuffix == QLatin1String("mlt")) {
            preference = {QStringLiteral("mlt-vidstab")};
        } else {
            preference = {QStringLiteral("mlt-vidstab"), QStringLiteral("ffmpeg-vidstab"), QStringLiteral("ffmpeg-deshake")};
        }
        QStringList incompatibleReasons;
        bool anyAvailable = false;
        for (const QString &id : preference) {
            for (const Backend &b : backends) {
                if (b.id != id || !b.available) {
                    continue;
                }
                anyAvailable = true;
                const QString reason = incompatibility(b, params);
                if (reason.isEmpty()) {
                    chosen = &b;
                    break;
                }
                incompatibleReasons.append(reason);
            }
            if (chosen) {
                break;
            }
        }
        if (!chosen) {
            QJsonObject extra;
            extra.insert(QStringLiteral("backends"), backendsJson(backends));
            if (anyAvailable && !incompatibleReasons.isEmpty()) {
                return codedError(QStringLiteral("unsupported_parameter"), incompatibleReasons.join(QStringLiteral(" ")), extra);
            }
            if (dryRun) {
                return AiContract::dryPlan(QStringLiteral("ai_stabilize"), QString(), false, backendsJson(backends));
            }
            return codedError(QStringLiteral("no_backend"), noBackendMessage(), extra);
        }
    }

    const bool meltChosen = chosen->id == QLatin1String("mlt-vidstab") || chosen->id == QLatin1String("frei0r-bigsh0t-360");
    if (meltChosen && (!pCore || pCore->getCurrentProfilePath().isEmpty())) {
        return codedError(QStringLiteral("no_project"),
                          QStringLiteral("Backend \"%1\" runs melt with the project profile, but no project profile is loaded. Open a project first, or use "
                                         "backend=ffmpeg-vidstab with output_mode=file for a project-less render.")
                              .arg(chosen->id));
    }

    // Output / analysis paths. Nothing is ever overwritten: explicit
    // paths that exist are refused, default paths are uniquified.
    const bool meltBackend = chosen->id == QLatin1String("mlt-vidstab") || chosen->id == QLatin1String("frei0r-bigsh0t-360");
    const QFileInfo sourceInfo(source.path);
    QString outputPath;
    QString analysisPath;
    if (params.output != QLatin1String("effect")) {
        if (!outputPathArg.isEmpty()) {
            outputPath = outputPathArg;
            const QString suffix = QFileInfo(outputPath).suffix().toLower();
            if (meltBackend && suffix != QLatin1String("mlt")) {
                return codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("Backend \"%1\" writes a .mlt wrapper clip (like the GUI Stabilize job), so output_path must end in .mlt (got \"%2\"). "
                                                 "For a rendered .mp4/.mkv/.mov use backend=ffmpeg-vidstab.")
                                      .arg(chosen->id, outputPath));
            }
            if (!meltBackend && suffix != QLatin1String("mp4") && suffix != QLatin1String("mkv") && suffix != QLatin1String("mov")) {
                return codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("Backend \"%1\" renders media with libx264, so output_path must end in .mp4, .mkv or .mov (got \"%2\").")
                                      .arg(chosen->id, outputPath));
            }
            if (QFileInfo::exists(outputPath)) {
                return codedError(QStringLiteral("already_exists"),
                                  QStringLiteral("output_path \"%1\" already exists and ai_stabilize never overwrites. Pick a new output_path or omit it for a "
                                                 "uniquified default next to the source.")
                                      .arg(outputPath));
            }
        } else {
            const QString extension = meltBackend ? QStringLiteral("mlt") : QStringLiteral("mp4");
            outputPath = uniquifyPath(sourceInfo.absoluteDir().absoluteFilePath(
                QStringLiteral("%1-stabilized.%2").arg(sourceInfo.completeBaseName(), extension)));
        }
        if (!pathAllowed(outputPath, true)) {
            return codedError(QStringLiteral("path_not_allowed"),
                              QStringLiteral("Output path '%1' is outside the allowed roots for writing. Use a path under an allowed root (MCPLIVE_MCP_ROOTS; "
                                             "default: working directory + home) and retry.")
                                  .arg(outputPath));
        }
        if (!QFileInfo(outputPath).absoluteDir().exists()) {
            return codedError(QStringLiteral("io_error"),
                              QStringLiteral("Output directory %1 does not exist. Create it first or pick an output_path in an existing directory.")
                                  .arg(QFileInfo(outputPath).absolutePath()));
        }
    }
    if (chosen->id != QLatin1String("ffmpeg-deshake")) {
        const QString analysisSuffix = chosen->id == QLatin1String("frei0r-bigsh0t-360") ? QStringLiteral("bigsh0t360motion") : QStringLiteral("trf");
        if (!analysisPathArg.isEmpty()) {
            analysisPath = analysisPathArg;
            if (QFileInfo(analysisPath).suffix().toLower() != analysisSuffix) {
                return codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("analysis_path for backend \"%1\" must end in .%2 (got \"%3\").").arg(chosen->id, analysisSuffix, analysisPath));
            }
            if (QFileInfo::exists(analysisPath)) {
                return codedError(QStringLiteral("already_exists"),
                                  QStringLiteral("analysis_path \"%1\" already exists and ai_stabilize never overwrites (a stale analysis file would silently "
                                                 "transform with old data). Pick a new analysis_path or omit it.")
                                      .arg(analysisPath));
            }
        } else if (params.output == QLatin1String("effect")) {
            analysisPath = uniquifyPath(sourceInfo.absoluteDir().absoluteFilePath(
                QStringLiteral("%1-stabilized.%2").arg(sourceInfo.completeBaseName(), analysisSuffix)));
        } else {
            analysisPath = uniquifyPath(outputPath + QStringLiteral(".") + analysisSuffix);
        }
        if (!pathAllowed(analysisPath, true)) {
            return codedError(QStringLiteral("path_not_allowed"),
                              QStringLiteral("Analysis path '%1' is outside the allowed roots for writing. Use a path under an allowed root (MCPLIVE_MCP_ROOTS) "
                                             "and retry.")
                                  .arg(analysisPath));
        }
        if (!QFileInfo(analysisPath).absoluteDir().exists()) {
            return codedError(QStringLiteral("io_error"),
                              QStringLiteral("Analysis directory %1 does not exist. Create it first or pick an analysis_path in an existing directory.")
                                  .arg(QFileInfo(analysisPath).absolutePath()));
        }
    } else if (!analysisPathArg.isEmpty()) {
        return codedError(QStringLiteral("unsupported_parameter"),
                          QStringLiteral("Backend \"ffmpeg-deshake\" is single-pass and writes no analysis file, so \"analysis_path\" does not apply. Drop it, or use "
                                         "a vidstab backend."));
    }

    auto job = std::make_shared<Job>();
    job->backend = chosen->id;
    job->params = params;
    job->source = source;
    job->output = params.output;
    job->outputPath = outputPath;
    job->analysisPath = analysisPath;
    job->fps = projectFps();
    job->startedMs = QDateTime::currentMSecsSinceEpoch();

    if (dryRun) {
        QJsonObject out = jobResultJson(*job);
        out.insert(QStringLiteral("action"), QStringLiteral("start"));
        out.insert(QStringLiteral("would_start"), true);
        QJsonObject plan;
        plan.insert(QStringLiteral("tool"), QStringLiteral("ai_stabilize"));
        plan.insert(QStringLiteral("action"), QStringLiteral("start"));
        plan.insert(QStringLiteral("backend"), chosen->id);
        out.insert(QStringLiteral("plan"), plan);
        out.insert(QStringLiteral("note"), QStringLiteral("dry_run: nothing was started, written or mutated. Repeat without dry_run to run."));
        return ToolResult::ok(out);
    }

    {
        QJsonObject detail = jobResultJson(*job);
        std::weak_ptr<Job> weak = job;
        job->id = JobRegistry::instance().create(QStringLiteral("stabilization"), detail, [weak]() {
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
    JobRegistry::instance().markRunning(job->id, QStringLiteral("stabilizing (%1)").arg(job->backend));
    const Backend backendCopy = *chosen;
    runJob(job, backendCopy);

    QJsonObject out = jobResultJson(*job);
    out.insert(QStringLiteral("action"), QStringLiteral("start"));
    out.insert(QStringLiteral("job_id"), job->id);
    out.insert(QStringLiteral("state"), job->state);
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Poll ai_stabilize action \"status\" with this job_id, then action \"result\". The job also appears in the generic jobs tool "
                              "(kind \"stabilization\")."));
    return ToolResult::ok(out);
}

std::shared_ptr<Job> findJob(const QJsonObject &args, ToolResult &error)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (jobId.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("This action needs \"job_id\" (the job:<uuid> returned by ai_stabilize action \"start\")."));
        return nullptr;
    }
    auto it = jobs().find(jobId);
    if (it == jobs().end()) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No stabilization job \"%1\" in this session (jobs are in-memory and pruned). Start a new one with ai_stabilize action "
                                          "\"start\"; finished output files stay on disk.")
                               .arg(jobId));
        return nullptr;
    }
    return it.value();
}

QJsonObject jobStatusJson(const Job &job)
{
    QJsonObject out = jobResultJson(job);
    out.insert(QStringLiteral("job_id"), job.id);
    out.insert(QStringLiteral("state"), job.state);
    out.insert(QStringLiteral("progress"), job.progress < 0 ? QJsonValue() : QJsonValue(job.progress));
    out.insert(QStringLiteral("elapsed_seconds"),
               double((job.finishedMs > 0 ? job.finishedMs : QDateTime::currentMSecsSinceEpoch()) - job.startedMs) / 1000.0);
    if (!job.error.isEmpty()) {
        out.insert(QStringLiteral("error"), job.error);
    }
    return out;
}

ToolResult aiStabilize(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("backends")) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("backends"), backendsJson(detectBackends()));
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        out.insert(QStringLiteral("note"),
                   QStringLiteral("No AI/ML stabilization model is bundled: mlt-vidstab/ffmpeg-vidstab are libvidstab camera-path smoothing, ffmpeg-deshake is "
                                  "block-motion compensation, frei0r-bigsh0t-360 is 360-only, and Gyroflow is detected but not wired."));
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
            return codedError(QStringLiteral("stabilization_failed"), job->error, jobStatusJson(*job));
        }
        if (job->state == QLatin1String("cancelled")) {
            return codedError(QStringLiteral("cancelled"),
                              QStringLiteral("Job %1 was cancelled; its partial output was removed (the analysis file, if any, was kept). Start a new job with "
                                             "ai_stabilize action \"start\".")
                                  .arg(job->id),
                              jobStatusJson(*job));
        }
        if (job->state != QLatin1String("done")) {
            return codedError(QStringLiteral("not_ready"),
                              QStringLiteral("Job %1 is still %2. Poll ai_stabilize action \"status\" until state is \"done\", then call \"result\".")
                                  .arg(job->id, job->state),
                              jobStatusJson(*job));
        }
        QJsonObject out = jobStatusJson(*job);
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("note"),
                   job->output == QLatin1String("effect")
                       ? QStringLiteral("Effect applied to the timeline clip as one undo step (history undo removes it). The analysis file must stay next to the "
                                        "project media for the effect to keep working.")
                       : job->output == QLatin1String("new_clip")
                             ? QStringLiteral("Stabilized clip added to the bin as one undo step; the source clip was not replaced. Insert new_bin_id on the "
                                              "timeline to use it.")
                             : QStringLiteral("Stabilized file written; nothing in the project was mutated."));
        return ToolResult::ok(out);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_stabilize action '%1'. Valid actions: start, status, result, cancel, backends.").arg(action));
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

QJsonObject intProp(const QString &description, int min, int max)
{
    QJsonObject p = prop(QStringLiteral("integer"), description);
    p.insert(QStringLiteral("minimum"), min);
    p.insert(QStringLiteral("maximum"), max);
    return p;
}

} // namespace

void registerAiStabilizeTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp({QStringLiteral("start"), QStringLiteral("status"), QStringLiteral("result"), QStringLiteral("cancel"),
                                QStringLiteral("backends")},
                               QStringLiteral("start: begin async stabilization of clip_id|bin_id|path -> job_id. status/result/cancel: by job_id. backends: "
                                              "report detected stabilization backends.")));
    properties.insert(QStringLiteral("clip_id"),
                      prop(QStringLiteral("string"),
                          QStringLiteral("Timeline clip:<uuid> from timeline_get. Defaults the range to the clip in/out; required for output_mode=effect.")));
    properties.insert(QStringLiteral("bin_id"), prop(QStringLiteral("string"), QStringLiteral("bin:<uuid> from bin_list. Mutually exclusive with clip_id/path.")));
    properties.insert(QStringLiteral("path"),
                      prop(QStringLiteral("string"), QStringLiteral("Media file to stabilize (inside allowed roots). Mutually exclusive with clip_id/bin_id.")));
    properties.insert(QStringLiteral("sequence_id"),
                      prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid> for clip_id; omit for the active sequence.")));
    properties.insert(QStringLiteral("backend"),
                      enumProp({QStringLiteral("auto"), QStringLiteral("mlt-vidstab"), QStringLiteral("ffmpeg-vidstab"), QStringLiteral("ffmpeg-deshake"),
                                QStringLiteral("frei0r-bigsh0t-360"), QStringLiteral("gyroflow"), QStringLiteral("cloud")},
                               QStringLiteral("Force a backend; omit/auto picks mlt-vidstab, then ffmpeg-vidstab, then ffmpeg-deshake (effect output: mlt-vidstab; "
                                              "rolling_shutter: ffmpeg-deshake; .mp4 output_path: ffmpeg-vidstab). frei0r-bigsh0t-360 is 360-only and never auto.")));
    properties.insert(QStringLiteral("output_mode"),
                      enumProp({QStringLiteral("new_clip"), QStringLiteral("effect"), QStringLiteral("file")},
                               QStringLiteral("new_clip (default): stabilized clip added to the bin, source never replaced. effect: apply vidstab/bigsh0t effect to "
                                              "clip_id as one undo step. file: write the file only, no project mutation.")));
    properties.insert(QStringLiteral("smoothness"),
                      intProp(QStringLiteral("Smoothness 0..100 (default 50). Maps to vidstab smoothing frames 0..30 (50 -> 15), deshake search radius, and "
                                             "bigsh0t smoothing frames."),
                              0, 100));
    properties.insert(QStringLiteral("crop_mode"),
                      enumProp({QStringLiteral("zoom"), QStringLiteral("black"), QStringLiteral("keep")},
                               QStringLiteral("Border handling: zoom (default, optimal zoom hides borders), black (black borders), keep (keep border area).")));
    properties.insert(QStringLiteral("rolling_shutter"),
                      prop(QStringLiteral("boolean"),
                          QStringLiteral("Mitigate rolling-shutter/jello via ffmpeg-deshake block-motion compensation (output_mode=new_clip/file). Vidstab backends "
                                         "cannot do this and will error instead of pretending.")));
    properties.insert(QStringLiteral("shakiness"),
                      intProp(QStringLiteral("vidstab detection: how shaky the video is, 1..10 (default 4, the GUI Stabilize default)."), 1, 10));
    properties.insert(QStringLiteral("accuracy"),
                      intProp(QStringLiteral("vidstab detection accuracy 1..10 (default 8, the GUI Stabilize default)."), 1, 10));
    properties.insert(QStringLiteral("in_frame"),
                      intProp(QStringLiteral("Range start, integer frame inclusive. With out_frame; defaults to the clip in-point for clip_id, whole file otherwise."),
                              0, 100000000));
    properties.insert(QStringLiteral("out_frame"),
                      intProp(QStringLiteral("Range end, integer frame inclusive. With in_frame; defaults to the clip out-point for clip_id, whole file otherwise."),
                              0, 100000000));
    properties.insert(QStringLiteral("output_path"),
                      prop(QStringLiteral("string"),
                          QStringLiteral("Output file (inside allowed write roots, never overwritten). .mlt for mlt-vidstab, .mp4/.mkv/.mov for ffmpeg backends. "
                                         "Omit for a uniquified <source>-stabilized.* next to the source. Not for output_mode=effect.")));
    properties.insert(QStringLiteral("analysis_path"),
                      prop(QStringLiteral("string"),
                          QStringLiteral("Analysis file (.trf for vidstab, .bigsh0t360motion for bigsh0t; inside allowed write roots, never overwritten). Omit for "
                                         "the default next to the output/source.")));
    properties.insert(QStringLiteral("allow_cloud"),
                      prop(QStringLiteral("boolean"), QStringLiteral("Explicit opt-in for backend \"cloud\" (no cloud stabilize backend is configured; without it cloud is refused).")));
    properties.insert(QStringLiteral("job_id"), prop(QStringLiteral("string"), QStringLiteral("job:<uuid> from ai_stabilize start (status/result/cancel).")));

    ToolDef def;
    def.name = QStringLiteral("ai_stabilize");
    def.title = QStringLiteral("Stabilize video");
    def.description = QStringLiteral("Video stabilization as an async job: start {clip_id|bin_id|path, backend?, output_mode? (new_clip|effect|file), smoothness? 0..100, "
                                     "crop_mode? (zoom|black|keep), rolling_shutter?, in_frame?/out_frame?} -> job_id, poll status, fetch result. Uses the existing "
                                     "MLT vidstab (GUI Stabilize job), ffmpeg vidstab/deshake, or frei0r bigsh0t for 360 footage; no AI model is bundled and with no "
                                     "backend installed it errors honestly (no_backend) with install steps. output_mode=effect applies one undoable effect to the clip; "
                                     "new_clip adds a bin clip without replacing the source.");
    def.inputSchema = mutationArgsSchema(properties, QJsonArray{QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) {
        const QString action = args.value(QStringLiteral("action")).toString();
        if (action == QLatin1String("start")) {
            // Mutation framework: permission gate, expected_revision,
            // dry_run validation, audit. The async completion applies
            // its own single undo step (see applyNewClip/applyEffect).
            return runMutation(QStringLiteral("ai_stabilize"), args, [&args](bool dryRun) { return startJob(args, dryRun); });
        }
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_stabilize"), args, error)) {
            auditLog(QStringLiteral("ai_stabilize"), args, false);
            return error;
        }
        ToolResult result = aiStabilize(args);
        auditLog(QStringLiteral("ai_stabilize"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
