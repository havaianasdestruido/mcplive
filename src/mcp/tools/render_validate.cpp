/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "render_validate.h"

#include "core.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "profiles/profilemodel.hpp"
#include "renderpresets/renderpresetmodel.hpp"
#include "renderpresets/renderpresetrepository.hpp"

#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QProcess>
#include <QRegularExpression>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <tuple>

namespace Mcp {
namespace {

constexpr int kProbeTimeoutMs = 60000;

ToolResult codedError(const QString &code, const QString &message)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, structured);
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

struct Fps {
    int num = 25;
    int den = 1;
    double value() const { return den > 0 ? double(num) / double(den) : 25.0; }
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

// ------------------------------------------------------------ validation

QJsonObject issue(const QString &kind, const QString &severity, const QString &message)
{
    QJsonObject entry;
    entry.insert(QStringLiteral("kind"), kind);
    entry.insert(QStringLiteral("severity"), severity);
    entry.insert(QStringLiteral("message"), message);
    return entry;
}

ToolResult renderValidate(const QJsonObject &args)
{
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    if (path.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("render_validate needs \"path\": the rendered file to verify (inside the allowed roots)."));
    }
    if (!pathAllowed(path, false)) {
        QJsonObject structured;
        structured.insert(QStringLiteral("code"), QStringLiteral("path_not_allowed"));
        structured.insert(QStringLiteral("path"), path);
        return ToolResult::error(QStringLiteral("Path '%1' is outside the allowed roots for reading. Validate a file under an allowed root "
                                                "(MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.")
                                     .arg(path),
                                 structured);
    }
    const QFileInfo info(path);
    QJsonArray issues;
    if (!info.exists()) {
        issues.append(issue(QStringLiteral("missing_file"), QStringLiteral("error"),
                            QStringLiteral("Rendered file does not exist: %1. The render did not produce output there; check the job status "
                                           "(render action \"status\") and the output path, then re-render.")
                                .arg(path)));
        QJsonObject out;
        out.insert(QStringLiteral("ok"), false);
        out.insert(QStringLiteral("path"), path);
        out.insert(QStringLiteral("issues"), issues);
        return ToolResult::ok(out);
    }
    if (info.size() == 0) {
        issues.append(issue(QStringLiteral("empty_file"), QStringLiteral("error"),
                            QStringLiteral("Rendered file is 0 bytes: %1. The encoder wrote nothing; check the render job log and free disk space, "
                                           "then re-render.")
                                .arg(path)));
    }

    QProcess probe;
    probe.start(QStringLiteral("ffprobe"),
                {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-show_format"), QStringLiteral("-show_streams"),
                 QStringLiteral("-of"), QStringLiteral("json"), path});
    if (!probe.waitForStarted(5000)) {
        return codedError(QStringLiteral("ffprobe_missing"),
                          QStringLiteral("ffprobe was not found on PATH; render_validate needs ffprobe (ships with ffmpeg). Install ffmpeg and retry — "
                                         "do not trust an unverified render."));
    }
    // Drain stdout while waiting: waitForFinished without reading
    // deadlocks when ffprobe JSON (many streams/metadata) fills the
    // pipe buffer; cap what we keep.
    QByteArray probeOut;
    {
        QElapsedTimer deadline;
        deadline.start();
        while (!probe.waitForFinished(100)) {
            probeOut.append(probe.readAllStandardOutput());
            if (probeOut.size() > 4 * 1024 * 1024) {
                probe.kill();
                probe.waitForFinished(5000);
                return codedError(QStringLiteral("unprobeable"),
                                  QStringLiteral("ffprobe output for %1 exceeded 4 MiB (absurd stream/metadata count); refusing to parse it.").arg(path));
            }
            if (deadline.elapsed() > kProbeTimeoutMs) {
                probe.kill();
                probe.waitForFinished(5000);
                return codedError(QStringLiteral("timeout"),
                                  QStringLiteral("ffprobe timed out after %1s on %2. The file may be truncated or on a slow mount; check it manually.")
                                      .arg(kProbeTimeoutMs / 1000)
                                      .arg(path));
            }
        }
        probeOut.append(probe.readAllStandardOutput());
    }
    const QJsonDocument doc = QJsonDocument::fromJson(probeOut);
    if (!doc.isObject()) {
        issues.append(issue(QStringLiteral("unprobeable"), QStringLiteral("error"),
                            QStringLiteral("ffprobe could not parse %1 as media. It is likely truncated/corrupt; re-render and validate again.").arg(path)));
        QJsonObject out;
        out.insert(QStringLiteral("ok"), false);
        out.insert(QStringLiteral("path"), path);
        out.insert(QStringLiteral("size_bytes"), double(info.size()));
        out.insert(QStringLiteral("issues"), issues);
        return ToolResult::ok(out);
    }
    const QJsonObject root = doc.object();
    const QJsonObject format = root.value(QStringLiteral("format")).toObject();
    const QJsonArray rawStreams = root.value(QStringLiteral("streams")).toArray();

    QJsonArray streams;
    bool hasVideo = false;
    bool hasAlpha = false;
    bool hasAudio = false;
    QString audioCodec;
    int audioSampleRate = 0;
    int audioChannels = 0;
    int width = 0;
    int height = 0;
    double streamFps = 0;
    for (const QJsonValue &value : rawStreams) {
        const QJsonObject stream = value.toObject();
        const QString type = stream.value(QStringLiteral("codec_type")).toString();
        QJsonObject entry;
        entry.insert(QStringLiteral("index"), stream.value(QStringLiteral("index")).toInt());
        entry.insert(QStringLiteral("type"), type);
        entry.insert(QStringLiteral("codec"), stream.value(QStringLiteral("codec_name")).toString());
        if (type == QLatin1String("video")) {
            hasVideo = true;
            width = stream.value(QStringLiteral("width")).toInt();
            height = stream.value(QStringLiteral("height")).toInt();
            const QString pixFmt = stream.value(QStringLiteral("pix_fmt")).toString();
            entry.insert(QStringLiteral("pix_fmt"), pixFmt);
            const bool streamAlpha = pixFmt.startsWith(QLatin1String("yuva")) || pixFmt == QLatin1String("argb")
                || pixFmt == QLatin1String("bgra") || pixFmt == QLatin1String("rgba")
                || stream.value(QStringLiteral("tags")).toObject().value(QStringLiteral("alpha_mode")).toString() == QLatin1String("1");
            hasAlpha = hasAlpha || streamAlpha;
            entry.insert(QStringLiteral("has_alpha"), streamAlpha);
            entry.insert(QStringLiteral("width"), width);
            entry.insert(QStringLiteral("height"), height);
            const QString rate = stream.value(QStringLiteral("avg_frame_rate")).toString();
            const QStringList parts = rate.split(QLatin1Char('/'));
            if (parts.size() == 2 && parts.at(1).toDouble() > 0) {
                const double parsed = parts.at(0).toDouble() / parts.at(1).toDouble();
                if (std::isfinite(parsed) && parsed > 0 && parsed <= 1000) {
                    streamFps = parsed;
                }
            }
            if (streamFps > 0) {
                entry.insert(QStringLiteral("fps"), streamFps);
            }
        } else if (type == QLatin1String("audio")) {
            hasAudio = true;
            entry.insert(QStringLiteral("sample_rate"), stream.value(QStringLiteral("sample_rate")).toString().toInt());
            entry.insert(QStringLiteral("channels"), stream.value(QStringLiteral("channels")).toInt());
            if (stream.contains(QStringLiteral("channel_layout"))) {
                entry.insert(QStringLiteral("channel_layout"), stream.value(QStringLiteral("channel_layout")).toString());
            }
            if (stream.contains(QStringLiteral("bit_rate"))) {
                entry.insert(QStringLiteral("bit_rate"), stream.value(QStringLiteral("bit_rate")).toString().toLongLong());
            }
            if (audioCodec.isEmpty()) {
                audioCodec = stream.value(QStringLiteral("codec_name")).toString();
                audioSampleRate = stream.value(QStringLiteral("sample_rate")).toString().toInt();
                audioChannels = stream.value(QStringLiteral("channels")).toInt();
            }
        }
        streams.append(entry);
    }
    if (streams.isEmpty()) {
        issues.append(issue(QStringLiteral("no_streams"), QStringLiteral("error"),
                            QStringLiteral("%1 has no media streams. The render produced a container without content; check preset/codecs and re-render.")
                                .arg(path)));
    }

    double durationSeconds = format.value(QStringLiteral("duration")).toString().toDouble();
    if (!std::isfinite(durationSeconds) || durationSeconds < 0) {
        durationSeconds = 0;
    }
    const Fps fps = projectFps();
    const double fpsForFrames = streamFps > 0 ? streamFps : fps.value();
    const double framesExact = durationSeconds * fpsForFrames;
    const int durationFrames = framesExact > 2147483647.0 ? 2147483647 : int(std::llround(framesExact));
    if (durationSeconds <= 0 && !streams.isEmpty()) {
        issues.append(issue(QStringLiteral("no_duration"), QStringLiteral("error"),
                            QStringLiteral("%1 reports zero duration. It is likely truncated; re-render and validate again.").arg(path)));
    }

    const QJsonObject expected = args.value(QStringLiteral("expected")).toObject();
    if (!expected.isEmpty()) {
        if (expected.contains(QStringLiteral("duration_frames"))) {
            const int want = qMax(0, expected.value(QStringLiteral("duration_frames")).toInt());
            const int tolerance = std::max(2, want / 100);
            if (std::abs(durationFrames - want) > tolerance) {
                issues.append(issue(QStringLiteral("duration_mismatch"), QStringLiteral("error"),
                                    QStringLiteral("Duration is %1 frames (%2s) but %3 frames were expected. The render may be truncated or the range "
                                                   "was wrong; compare with timeline_get duration_frames and re-render the full range.")
                                        .arg(durationFrames)
                                        .arg(durationSeconds, 0, 'f', 2)
                                        .arg(want)));
            }
        }
        if (expected.contains(QStringLiteral("width")) && expected.value(QStringLiteral("width")).toInt() != width) {
            issues.append(issue(QStringLiteral("width_mismatch"), QStringLiteral("error"),
                                QStringLiteral("Width is %1 but %2 was expected. Check the preset/profile scaling and re-render.")
                                    .arg(width)
                                    .arg(expected.value(QStringLiteral("width")).toInt())));
        }
        if (expected.contains(QStringLiteral("height")) && expected.value(QStringLiteral("height")).toInt() != height) {
            issues.append(issue(QStringLiteral("height_mismatch"), QStringLiteral("error"),
                                QStringLiteral("Height is %1 but %2 was expected. Check the preset/profile scaling and re-render.")
                                    .arg(height)
                                    .arg(expected.value(QStringLiteral("height")).toInt())));
        }
        if (expected.value(QStringLiteral("has_audio")).toBool(false) && !hasAudio) {
            issues.append(issue(QStringLiteral("missing_audio"), QStringLiteral("error"),
                                QStringLiteral("Expected an audio stream but %1 has none. Check the preset has an audio codec (acodec) and the "
                                               "timeline audio is not muted, then re-render.")
                                    .arg(path)));
        }
        if (expected.contains(QStringLiteral("has_alpha")) && expected.value(QStringLiteral("has_alpha")).toBool() != hasAlpha) {
            issues.append(issue(QStringLiteral("alpha_mismatch"), QStringLiteral("error"),
                                expected.value(QStringLiteral("has_alpha")).toBool()
                                    ? QStringLiteral("Expected an alpha channel but %1 has none (transparency flattened). Re-render with export.alpha=true and an alpha codec (libvpx-vp9 WebM / prores_ks 4444), not yuv420p.").arg(path)
                                    : QStringLiteral("Expected no alpha channel but %1 has one. Re-render without export.alpha.").arg(path)));
        }
        // Audio shape expectations: a render that silently resampled
        // (opus 44100 -> 48000), downmixed (5.1 -> stereo) or swapped
        // codec used to validate ok as long as some audio existed.
        // Encoder names normalize to ffprobe codec_name (libopus ->
        // opus, libmp3lame -> mp3, libvorbis/vorbis -> vorbis).
        if (expected.contains(QStringLiteral("audio_codec"))) {
            QString want = expected.value(QStringLiteral("audio_codec")).toString().trimmed().toLower();
            static const QMap<QString, QString> encoderToCodec = {
                {QStringLiteral("libopus"), QStringLiteral("opus")},
                {QStringLiteral("libmp3lame"), QStringLiteral("mp3")},
                {QStringLiteral("libvorbis"), QStringLiteral("vorbis")},
                {QStringLiteral("libfaac"), QStringLiteral("aac")},
            };
            want = encoderToCodec.value(want, want);
            if (want.isEmpty() || want != audioCodec) {
                issues.append(issue(QStringLiteral("audio_codec_mismatch"), QStringLiteral("error"),
                                    QStringLiteral("Audio codec is '%1' but '%2' was expected. Check export.audio_codec / the preset acodec and re-render.")
                                        .arg(audioCodec.isEmpty() ? QStringLiteral("(none)") : audioCodec, want)));
            }
        }
        for (const auto &[field, actual, unit] :
             {std::tuple{QStringLiteral("sample_rate"), audioSampleRate, QStringLiteral("Hz")},
              std::tuple{QStringLiteral("channels"), audioChannels, QStringLiteral("channel(s)")}}) {
            if (!expected.contains(field)) {
                continue;
            }
            const QJsonValue raw = expected.value(field);
            if (!raw.isDouble() || raw.toDouble() != std::floor(raw.toDouble()) || raw.toInt() <= 0) {
                issues.append(issue(QStringLiteral("invalid_expected"), QStringLiteral("error"),
                                    QStringLiteral("expected.%1 must be a positive integer; got %2.")
                                        .arg(field, QString::fromUtf8(QJsonDocument(QJsonArray{raw}).toJson(QJsonDocument::Compact)))));
            } else if (raw.toInt() != actual) {
                issues.append(issue(field + QStringLiteral("_mismatch"), QStringLiteral("error"),
                                    QStringLiteral("Audio %1 is %2 %3 but %4 was expected. The encoder resampled/downmixed or the export shape was not honored; check export.sample_rate/channels against the codec limits and re-render.")
                                        .arg(field).arg(actual).arg(unit).arg(raw.toInt())));
            }
        }
        if (expected.value(QStringLiteral("has_video")).toBool(false) && !hasVideo) {
            issues.append(issue(QStringLiteral("missing_video"), QStringLiteral("error"),
                                QStringLiteral("Expected a video stream but %1 has none. Check the preset has a video codec (vcodec), then re-render.")
                                    .arg(path)));
        }
    }

    bool ok = true;
    for (const QJsonValue &value : issues) {
        if (value.toObject().value(QStringLiteral("severity")).toString() == QLatin1String("error")) {
            ok = false;
        }
    }
    QJsonObject out;
    out.insert(QStringLiteral("ok"), ok);
    out.insert(QStringLiteral("path"), path);
    out.insert(QStringLiteral("size_bytes"), double(info.size()));
    out.insert(QStringLiteral("format"), format.value(QStringLiteral("format_name")).toString());
    out.insert(QStringLiteral("duration_seconds"), durationSeconds);
    out.insert(QStringLiteral("duration_frames"), durationFrames);
    out.insert(QStringLiteral("width"), width);
    out.insert(QStringLiteral("height"), height);
    if (streamFps > 0) {
        out.insert(QStringLiteral("fps"), streamFps);
    }
    out.insert(QStringLiteral("has_video"), hasVideo);
    out.insert(QStringLiteral("has_alpha"), hasAlpha);
    out.insert(QStringLiteral("has_audio"), hasAudio);
    out.insert(QStringLiteral("streams"), streams);
    out.insert(QStringLiteral("issues"), issues);
    if (ok) {
        out.insert(QStringLiteral("hint"), QStringLiteral("Verified: streams, duration and size look sane. Safe to deliver."));
    }
    return ToolResult::ok(out);
}

// -------------------------------------------------------------- presets

QJsonObject sanitizedParams(const RenderPresetModel &preset, bool &valid, QJsonArray &presetIssues)
{
    const RenderPresetParams params = preset.params();
    QMap<QString, QString> asMap;
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        asMap.insert(it.key(), it.value());
    }
    QString error;
    valid = validatePresetParams(asMap, error);
    QJsonObject clean;
    const QStringList forbidden = forbiddenPresetKeys();
    for (auto it = asMap.constBegin(); it != asMap.constEnd(); ++it) {
        if (forbidden.contains(it.key().toLower())) {
            presetIssues.append(issue(QStringLiteral("forbidden_param"), QStringLiteral("error"),
                                      QStringLiteral("Preset parameter '%1' can redirect render output and is refused. Remove it from the preset; "
                                                     "the output path comes from the render tool's \"path\" argument only.")
                                          .arg(it.key())));
            continue;
        }
        clean.insert(it.key(), it.value());
    }
    if (!valid && presetIssues.isEmpty()) {
        presetIssues.append(issue(QStringLiteral("unsafe_param"), QStringLiteral("error"), error));
    }
    return clean;
}

QJsonObject presetJson(RenderPresetModel &preset, bool withParams)
{
    QJsonObject entry;
    entry.insert(QStringLiteral("name"), preset.name());
    entry.insert(QStringLiteral("group"), preset.groupId());
    entry.insert(QStringLiteral("extension"), preset.extension());
    entry.insert(QStringLiteral("renderer"), preset.renderer());
    entry.insert(QStringLiteral("editable"), preset.editable());
    if (!preset.note().isEmpty()) {
        entry.insert(QStringLiteral("note"), preset.note());
    }
    if (!preset.error().isEmpty()) {
        entry.insert(QStringLiteral("error"), preset.error());
    }
    bool valid = true;
    QJsonArray presetIssues;
    const QJsonObject clean = sanitizedParams(preset, valid, presetIssues);
    entry.insert(QStringLiteral("valid"), valid && preset.error().isEmpty());
    if (!presetIssues.isEmpty()) {
        entry.insert(QStringLiteral("issues"), presetIssues);
    }
    if (withParams) {
        entry.insert(QStringLiteral("params"), clean);
    }
    return entry;
}

ToolResult renderPresets(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    auto &repo = RenderPresetRepository::get();
    if (!repo) {
        return codedError(QStringLiteral("no_presets"),
                          QStringLiteral("Render preset repository is unavailable in this session. Restart the editor/server and retry."));
    }
    if (action == QLatin1String("list")) {
        const QString filter = args.value(QStringLiteral("filter")).toString().trimmed().toLower();
        int limit = args.value(QStringLiteral("limit")).toInt(200);
        limit = std::clamp(limit, 1, 2000);
        QJsonArray presets;
        int total = 0;
        for (const QString &name : repo->getAllPresets()) {
            if (!filter.isEmpty() && !name.toLower().contains(filter)) {
                continue;
            }
            ++total;
            if (presets.size() >= limit) {
                continue;
            }
            std::unique_ptr<RenderPresetModel> &preset = repo->getPreset(name);
            if (preset) {
                presets.append(presetJson(*preset, false));
            }
        }
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("count"), total);
        out.insert(QStringLiteral("returned"), presets.size());
        out.insert(QStringLiteral("truncated"), total > presets.size());
        out.insert(QStringLiteral("presets"), presets);
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("Pick a preset with valid=true, inspect it with action \"get\", then render with that name. Presets with "
                                  "valid=false carry output-redirecting parameters and are refused."));
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("get")) {
        const QString name = args.value(QStringLiteral("name")).toString().trimmed();
        if (name.isEmpty()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("render_presets get needs \"name\" (exact preset name from action \"list\")."));
        }
        if (!repo->presetExists(name)) {
            return codedError(QStringLiteral("stale_id"),
                              QStringLiteral("No render preset named '%1'. Call render_presets action \"list\" (optionally with \"filter\") to get "
                                             "current names; names are case-sensitive.")
                                  .arg(name));
        }
        std::unique_ptr<RenderPresetModel> &preset = repo->getPreset(name);
        if (!preset) {
            return codedError(QStringLiteral("stale_id"),
                              QStringLiteral("Preset '%1' exists but could not be loaded. Call render_presets action \"list\" and pick another.").arg(name));
        }
        QJsonObject out = presetJson(*preset, true);
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("render_presets action must be \"list\" or \"get\", got '%1'.").arg(action));
}

ToolDef makeDef(const QString &name, const QString &title, const QString &description, const QJsonObject &schema,
                std::function<ToolResult(const QJsonObject &)> handler)
{
    ToolDef def;
    def.name = name;
    def.title = title;
    def.description = description;
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), true);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), true);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = handler;
    return def;
}

QJsonObject schemaOf(const QJsonObject &properties, const QJsonArray &required)
{
    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), required);
    schema.insert(QStringLiteral("additionalProperties"), false);
    return schema;
}

} // namespace

QStringList forbiddenPresetKeys()
{
    // Anything that names an output, an input, or the consumer itself:
    // the render tool owns the output path, never the preset.
    return {QStringLiteral("target"),  QStringLiteral("output"),   QStringLiteral("out"),      QStringLiteral("file"),
            QStringLiteral("filename"), QStringLiteral("url"),     QStringLiteral("path"),     QStringLiteral("resource"),
            QStringLiteral("consumer"), QStringLiteral("mlt_service"), QStringLiteral("service"), QStringLiteral("producer"),
            QStringLiteral("profile"),  QStringLiteral("root"),    QStringLiteral("directory"), QStringLiteral("dir")};
}

bool validatePresetParams(const QMap<QString, QString> &params, QString &error)
{
    const QStringList forbidden = forbiddenPresetKeys();
    static const QRegularExpression scheme(QStringLiteral("^[a-zA-Z][a-zA-Z0-9+.-]*://"));
    static const QRegularExpression drive(QStringLiteral("^[a-zA-Z]:[\\\\/]"));
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        const QString key = it.key().trimmed().toLower();
        const QString value = it.value().trimmed();
        if (key.isEmpty()) {
            error = QStringLiteral("Preset has a parameter with an empty name. Remove it and retry.");
            return false;
        }
        if (forbidden.contains(key)) {
            error = QStringLiteral("Preset parameter '%1=%2' can redirect render output and is refused. Remove '%1' from the preset; the output "
                                   "path comes from the render tool's \"path\" argument only.")
                        .arg(it.key(), value);
            return false;
        }
        // Dotted keys (consumer.target) and UNC/file: values bypassed
        // the plain forbidden-key and scheme:// checks.
        const QString lastKeyPart = key.section(QLatin1Char('.'), -1);
        if (forbidden.contains(lastKeyPart) || key.contains(QLatin1Char(' '))) {
            error = QStringLiteral("Preset parameter '%1=%2' can redirect render output and is refused.").arg(it.key(), value);
            return false;
        }
        if (value.startsWith(QLatin1Char('/')) || value.startsWith(QLatin1Char('~')) || value.startsWith(QLatin1Char('\\')) ||
            value.contains(QStringLiteral("../")) || value.contains(QStringLiteral("..\\")) || scheme.match(value).hasMatch() ||
            drive.match(value).hasMatch() || value.startsWith(QLatin1String("file:"), Qt::CaseInsensitive)) {
            error = QStringLiteral("Preset parameter '%1' embeds a path or URL ('%2'), which can redirect output. Remove it or replace it with a "
                                   "plain codec/quality value; paths come from the render tool only.")
                        .arg(it.key(), value);
            return false;
        }
        if (value.contains(QLatin1Char(';')) || value.contains(QLatin1Char('|')) || value.contains(QLatin1Char('&')) ||
            value.contains(QLatin1Char('$')) || value.contains(QLatin1Char('`')) || value.contains(QLatin1Char('\n')) ||
            value.contains(QLatin1Char('\r')) || value.contains(QLatin1Char('<')) || value.contains(QLatin1Char('>')) ||
            value.contains(QLatin1Char('\"')) || value.contains(QLatin1Char('\''))) {
            error = QStringLiteral("Preset parameter '%1' contains shell metacharacters ('%2') and is refused. Use a plain value (codec, bitrate, "
                                   "quality) without ; | & $ ` or newlines.")
                        .arg(it.key(), value);
            return false;
        }
    }
    error.clear();
    return true;
}

bool validatePresetParams(const QString &params, QString &error)
{
    RenderPresetParams parsed;
    parsed.insertFromString(params, true);
    QMap<QString, QString> asMap;
    for (auto it = parsed.constBegin(); it != parsed.constEnd(); ++it) {
        asMap.insert(it.key(), it.value());
    }
    // insertFromString silently drops tokens without '='; a bare token
    // could be a smuggled path, so refuse it explicitly.
    static const QRegularExpression split(QStringLiteral("\\s+(?=\\S*=)"));
    for (const QString &token : params.split(split, Qt::SkipEmptyParts)) {
        if (!token.contains(QLatin1Char('='))) {
            error = QStringLiteral("Preset token '%1' is not key=value and is refused. Presets are space-separated key=value pairs only.").arg(token);
            return false;
        }
    }
    return validatePresetParams(asMap, error);
}

void registerRenderValidateTools(ToolRegistry &registry)
{
    {
        QJsonObject expectedProps;
        expectedProps.insert(QStringLiteral("duration_frames"), prop(QStringLiteral("integer"), QStringLiteral("Expected duration in frames (tolerance 1%, min 2).")));
        expectedProps.insert(QStringLiteral("width"), prop(QStringLiteral("integer"), QStringLiteral("Expected video width in pixels.")));
        expectedProps.insert(QStringLiteral("height"), prop(QStringLiteral("integer"), QStringLiteral("Expected video height in pixels.")));
        expectedProps.insert(QStringLiteral("has_audio"), prop(QStringLiteral("boolean"), QStringLiteral("Require an audio stream.")));
        expectedProps.insert(QStringLiteral("audio_codec"), prop(QStringLiteral("string"), QStringLiteral("Expected audio codec (aac, libopus/opus, libmp3lame/mp3, flac, pcm_s16le, ac3, alac...).")));
        expectedProps.insert(QStringLiteral("sample_rate"), prop(QStringLiteral("integer"), QStringLiteral("Expected audio sample rate Hz (e.g. 48000).")));
        expectedProps.insert(QStringLiteral("channels"), prop(QStringLiteral("integer"), QStringLiteral("Expected audio channel count (2 stereo, 6 for 5.1).")));
        expectedProps.insert(QStringLiteral("has_video"), prop(QStringLiteral("boolean"), QStringLiteral("Require a video stream.")));
        expectedProps.insert(QStringLiteral("has_alpha"), prop(QStringLiteral("boolean"), QStringLiteral("Require (true) or forbid (false) an alpha channel.")));
        QJsonObject properties;
        properties.insert(QStringLiteral("path"), prop(QStringLiteral("string"), QStringLiteral("Rendered file to verify (inside allowed roots).")));
        properties.insert(QStringLiteral("expected"), schemaOf(expectedProps, {}));
        registry.addTool(makeDef(QStringLiteral("render_validate"), QStringLiteral("Validate rendered file"),
                                 QStringLiteral("Post-render verification via ffprobe: streams, codecs, duration (seconds + frames), dimensions, fps, "
                                                "size, and issues that teach the fix. Pass \"expected\" to check duration/dimensions/audio. Always run "
                                                "after a render — rendered without verifying is not a result."),
                                 schemaOf(properties, {QStringLiteral("path")}),
                                 [](const QJsonObject &args) { return renderValidate(args); }));
    }
    {
        QJsonObject action = prop(QStringLiteral("string"), QStringLiteral("list: catalog (filter/limit). get: one preset with sanitized params."));
        action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("list"), QStringLiteral("get")});
        QJsonObject properties;
        properties.insert(QStringLiteral("action"), action);
        properties.insert(QStringLiteral("name"), prop(QStringLiteral("string"), QStringLiteral("Exact preset name for get (from list).")));
        properties.insert(QStringLiteral("filter"), prop(QStringLiteral("string"), QStringLiteral("Case-insensitive substring filter for list.")));
        QJsonObject limit = prop(QStringLiteral("integer"), QStringLiteral("Max presets to return for list (default 200, max 2000)."));
        limit.insert(QStringLiteral("minimum"), 1);
        limit.insert(QStringLiteral("maximum"), 2000);
        properties.insert(QStringLiteral("limit"), limit);
        registry.addTool(makeDef(QStringLiteral("render_presets"), QStringLiteral("Render presets"),
                                 QStringLiteral("Real Kdenlive/MLT render preset catalog with hardened parameters: presets carrying output-redirecting "
                                                "params (target=, embedded paths, shell metacharacters) are flagged valid=false with the offending key "
                                                "named and are refused by render. Read-only."),
                                 schemaOf(properties, {QStringLiteral("action")}),
                                 [](const QJsonObject &args) { return renderPresets(args); }));
    }
}

} // namespace Mcp
