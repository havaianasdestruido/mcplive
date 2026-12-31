/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "analyze_tools.h"

#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "profiles/profilemodel.hpp"

#include <QDateTime>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QProcess>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers

constexpr int kFfmpegTimeoutMs = 120000;
// Hard caps on what one synchronous analysis may buffer in RAM.
// QProcess drains its pipes into memory while waitForFinished blocks
// the GUI thread, so without a cap a tiny compressed file with a huge
// duration (e.g. hours of FLAC silence) expands unboundedly: beats
// PCM is 16 KiB/s, i.e. ~1.4 GiB for 24 h, well inside the timeout.
// 128 MiB of PCM is ~2.2 h of audio; 16 MiB of log is >100k
// scene/silence lines, far past the 5000-item result limit.
constexpr qsizetype kMaxStdoutBytes = 128 * 1024 * 1024;
constexpr qsizetype kMaxStderrBytes = 16 * 1024 * 1024;
constexpr int kDefaultLimit = 500;
constexpr int kMaxLimit = 5000;

ToolResult codedError(const QString &code, const QString &message)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, structured);
}

QString normalizeUuidString(QString value)
{
    value = value.trimmed();
    if (value.startsWith(QLatin1Char('{')) && value.endsWith(QLatin1Char('}'))) {
        value = value.mid(1, value.size() - 2);
    }
    return value.toLower();
}

// Rational project fps; frames are the truth, seconds are derived.
struct Fps {
    int num = 25;
    int den = 1;
    double value() const { return den > 0 ? double(num) / double(den) : 25.0; }
    int frames(double seconds) const
    {
        // Timestamps come from the media file and can be absurd
        // (crafted start offsets); llround + int cast of an
        // out-of-range double is undefined behaviour.
        if (!std::isfinite(seconds)) {
            return 0;
        }
        const double frame = std::clamp(seconds * value(), -2147483648.0, 2147483647.0);
        return int(std::llround(frame));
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

struct Source {
    QString path;
    QString binId; // wire id when resolved from the bin, empty for path
    ToolResult error;
    bool ok = false;
};

// Exactly one of bin_id / path. Paths respect the allowed roots for
// reading (same gate as writetools_media); bin clips resolve through
// the project model and their source file must exist on disk.
Source resolveSource(const QJsonObject &args, const QString &action)
{
    Source source;
    const QString binId = args.value(QStringLiteral("bin_id")).toString().trimmed();
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    if (!binId.isEmpty() && !path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("Pass either \"bin_id\" or \"path\" for media_analyze %1, not both.").arg(action));
        return source;
    }
    if (binId.isEmpty() && path.isEmpty()) {
        source.error = codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("media_analyze %1 needs \"bin_id\" (bin:<uuid> from bin_list) or \"path\" (media file inside the allowed roots).")
                                      .arg(action));
        return source;
    }
    if (!path.isEmpty()) {
        if (!pathAllowed(path, false)) {
            QJsonObject structured;
            structured.insert(QStringLiteral("code"), QStringLiteral("path_not_allowed"));
            structured.insert(QStringLiteral("path"), path);
            source.error = ToolResult::error(QStringLiteral("Path '%1' (argument \"path\") is outside the allowed roots for reading. Use a path under an "
                                                            "allowed root (MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.")
                                                 .arg(path),
                                             structured);
            return source;
        }
        const QFileInfo pathInfo(path);
        if (!pathInfo.exists()) {
            source.error = codedError(QStringLiteral("not_found"),
                                      QStringLiteral("Media file not found: %1. Check the path (media_probe can verify a file) and retry.").arg(path));
            return source;
        }
        if (!pathInfo.isFile()) {
            // A directory/FIFO/device would make ffmpeg fail obscurely
            // or block reading until the 120 s timeout on the GUI thread.
            source.error = codedError(QStringLiteral("not_a_file"),
                                      QStringLiteral("Path is not a regular media file: %1. Pass a media file (media_probe can verify it) and retry.").arg(path));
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
    if (source.path.isEmpty() || !QFileInfo(source.path).isFile()) {
        source.error = codedError(QStringLiteral("missing_media"),
                                  QStringLiteral("Bin clip %1 source file is missing on disk (%2). Relink it first (media_relink), then analyze.")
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

int limitFrom(const QJsonObject &args)
{
    return std::clamp(args.value(QStringLiteral("limit")).toInt(kDefaultLimit), 1, kMaxLimit);
}

// Repeated analysis of the same file is the common agent loop (tune a
// threshold, re-run qc, beats then silence), and every run re-decodes
// the whole file in a fresh ffmpeg. Cache the raw ffmpeg output keyed
// by file identity (path+size+mtime) plus the parameters that change
// the decode/filter; parameters applied after decoding (beats
// sensitivity) are deliberately not in the key, so retuning them is
// free. Bounded LRU: at most 8 entries / 64 MiB, GUI thread only
// (handlers are documented GUI-thread), so no locking.
struct FfmpegCacheEntry {
    QString key;
    QString stderrText;
    QByteArray stdoutBytes;
    qsizetype bytes = 0;
};
constexpr qsizetype kFfmpegCacheMaxBytes = 64 * 1024 * 1024;
constexpr size_t kFfmpegCacheMaxEntries = 8;

std::vector<FfmpegCacheEntry> &ffmpegCache()
{
    static std::vector<FfmpegCacheEntry> cache;
    return cache;
}

QString ffmpegCacheKey(const QString &path, const QString &decodeKey)
{
    const QFileInfo info(path);
    return path + QLatin1Char('|') + QString::number(info.size()) + QLatin1Char('|') +
           QString::number(info.lastModified().toMSecsSinceEpoch()) + QLatin1Char('|') + decodeKey;
}

// Run ffmpeg like audio_edit loudness does. On success @p stderrText
// holds the filter log (scenes/silence parse it) and @p stdoutBytes the
// raw stdout (beats decode PCM into it). Teaching error otherwise.
// @p decodeKey identifies the decode/filter parameters for the cache
// above; @p cached reports whether ffmpeg actually ran.
bool runFfmpeg(const QStringList &ffmpegArgs, const QString &what, const QString &path, const QString &decodeKey, QString &stderrText,
               QByteArray &stdoutBytes, bool &cached, int &exitCode, ToolResult &error)
{
    cached = false;
    exitCode = 0;
    const QString key = ffmpegCacheKey(path, decodeKey);
    auto &cache = ffmpegCache();
    for (auto it = cache.begin(); it != cache.end(); ++it) {
        if (it->key == key) {
            stderrText = it->stderrText;
            stdoutBytes = it->stdoutBytes;
            cached = true;
            std::rotate(it, it + 1, cache.end()); // LRU: hit becomes newest (back), eviction takes the front
            return true;
        }
    }
    QProcess ffmpeg;
    ffmpeg.start(QStringLiteral("ffmpeg"), ffmpegArgs);
    if (!ffmpeg.waitForStarted(5000)) {
        error = ToolResult::error(QStringLiteral("ffmpeg was not found on PATH; media_analyze %1 needs ffmpeg. Install ffmpeg and retry.").arg(what));
        return false;
    }
    // Still synchronous on the GUI thread (handlers are sync), but
    // poll in slices so buffered output can be capped instead of
    // growing until RAM or the 120 s timeout gives out.
    QElapsedTimer elapsed;
    elapsed.start();
    while (!ffmpeg.waitForFinished(100)) {
        const qint64 bufferedStdout = ffmpeg.bytesAvailable();
        ffmpeg.setReadChannel(QProcess::StandardError);
        const qint64 stderrBytes = ffmpeg.bytesAvailable();
        ffmpeg.setReadChannel(QProcess::StandardOutput);
        if (bufferedStdout > kMaxStdoutBytes || stderrBytes > kMaxStderrBytes) {
            ffmpeg.kill();
            ffmpeg.waitForFinished(5000);
            error = codedError(QStringLiteral("output_too_large"),
                               QStringLiteral("ffmpeg %1 analysis of %2 produced more output than the safety cap (%3 MiB): the file is too long for "
                                              "synchronous analysis. Analyze a trimmed copy, or raise the cap in analyze_tools.cpp.")
                                   .arg(what, path)
                                   .arg(kMaxStdoutBytes / (1024 * 1024)));
            return false;
        }
        if (elapsed.elapsed() >= kFfmpegTimeoutMs) {
            ffmpeg.kill();
            ffmpeg.waitForFinished(5000);
            error = ToolResult::error(QStringLiteral("ffmpeg %1 analysis timed out after %2s for %3. Try a shorter file, or analyze a trimmed copy.")
                                          .arg(what)
                                          .arg(kFfmpegTimeoutMs / 1000)
                                          .arg(path));
            return false;
        }
    }
    exitCode = ffmpeg.exitStatus() == QProcess::NormalExit ? ffmpeg.exitCode() : -1;
    stderrText = QString::fromUtf8(ffmpeg.readAllStandardError());
    stdoutBytes = ffmpeg.readAllStandardOutput();
    if (exitCode != 0) {
        // Do not cache failures: the caller turns this into a
        // no-stream or ffmpeg_failed error from the log. Previously
        // the exit code was ignored and a corrupt file reported
        // success with zero ranges/cuts (and that was cached).
        return true;
    }
    const qsizetype bytes = qsizetype(stderrText.size()) * 2 + stdoutBytes.size();
    if (bytes <= kFfmpegCacheMaxBytes) {
        qsizetype total = bytes;
        for (const auto &entry : cache) {
            total += entry.bytes;
        }
        while (!cache.empty() && (total > kFfmpegCacheMaxBytes || cache.size() >= kFfmpegCacheMaxEntries)) {
            total -= cache.front().bytes;
            cache.erase(cache.begin());
        }
        cache.push_back(FfmpegCacheEntry{key, stderrText, stdoutBytes, bytes});
    }
    return true;
}

// Parse the first number after @p marker in @p line without regex or
// line copies: ffmpeg logs are split into QStringViews and only lines
// carrying a marker are touched at all.
bool numberAfter(QStringView line, QLatin1String marker, double &value)
{
    const qsizetype at = line.indexOf(marker);
    if (at < 0) {
        return false;
    }
    const QStringView rest = line.mid(at + marker.size()).trimmed();
    if (rest.isEmpty()) {
        return false;
    }
    bool ok = false;
    value = rest.split(QLatin1Char(' ')).first().toDouble(&ok);
    return ok;
}

QJsonObject baseResult(const QString &action, const Source &source, const Fps &fps)
{
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("path"), source.path);
    if (!source.binId.isEmpty()) {
        out.insert(QStringLiteral("bin_id"), source.binId);
    }
    out.insert(QStringLiteral("fps"), fps.json());
    out.insert(QStringLiteral("note"), QStringLiteral("Analyzed the whole source file; clip in/out trimming is not applied. Frames are at the project fps."));
    return out;
}

// ----------------------------------------------------------------- scenes

ToolResult analyzeScenes(const QJsonObject &args, const Source &source, const Fps &fps)
{
    double threshold = 0.4;
    ToolResult error;
    if (!numberArg(args, QStringLiteral("threshold"), 0.4, 0.01, 1.0, threshold, error)) {
        return error;
    }
    // Decode once at the lowest valid threshold and post-filter by
    // score below: threshold is a pure function of the logged scores,
    // so putting it in the filter (and cache key) made every retune
    // re-decode the whole file. Scores at/below 0.01 can never pass a
    // valid threshold (>= 0.01, strict >), and on real footage those
    // are nearly all frames, so the cached log stays small. Measured
    // on 20 s of 720p: first-call decode time unchanged within noise,
    // retune drops from a full re-decode to parsing the cached log.
    const QString filter = QStringLiteral("select='gt(scene,0.01)',metadata=print");
    QString log;
    QByteArray ignored;
    bool cached = false;
    int exitCode = 0;
    // NOTE: no scale= downsample before select: measured on 60 s of
    // 1080p, decoding dominates and scale only adds CPU (scene scores
    // would also shift). The cache above is what makes repeats cheap.
    if (!runFfmpeg({QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-nostdin"), QStringLiteral("-i"), source.path,
                    QStringLiteral("-an"), QStringLiteral("-vf"), filter, QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")},
                   QStringLiteral("scenes"), source.path, QStringLiteral("scenes:gt0.01"), log, ignored, cached, exitCode, error)) {
        return error;
    }
    QJsonArray cuts;
    const int limit = limitFrom(args);
    double pendingPts = -1;
    int total = 0;
    for (const QStringView line : QStringView(log).split(QLatin1Char('\n'))) {
        double value = 0;
        if (numberAfter(line, QLatin1String("pts_time:"), value)) {
            pendingPts = std::isfinite(value) && value >= 0 ? value : -1;
            continue;
        }
        if (pendingPts >= 0 && numberAfter(line, QLatin1String("lavfi.scene_score="), value) && std::isfinite(value)) {
            if (value <= threshold) { // post-filter; decode kept > 0.01 (a07)
                pendingPts = -1;
                continue;
            }
            ++total;
            if (cuts.size() < limit) {
                QJsonObject cut;
                cut.insert(QStringLiteral("frame"), fps.frames(pendingPts));
                cut.insert(QStringLiteral("seconds"), pendingPts);
                cut.insert(QStringLiteral("score"), value);
                cuts.append(cut);
            }
            pendingPts = -1;
        }
    }
    if (exitCode != 0 && total == 0 && !(log.contains(QLatin1String("Stream #")) && !log.contains(QLatin1String("Video:")))) {
        return codedError(QStringLiteral("ffmpeg_failed"),
                          QStringLiteral("ffmpeg scenes analysis failed for %1 (exit %2; corrupt or unsupported file?). Check it with media_probe and retry. Log tail: %3")
                              .arg(source.path)
                              .arg(exitCode)
                              .arg(log.right(300).trimmed()));
    }
    if (total == 0 && log.contains(QLatin1String("Stream #")) && !log.contains(QLatin1String("Video:"))) {
        return codedError(QStringLiteral("no_video_stream"),
                          QStringLiteral("No video stream found in %1, so scenes cannot be detected. Check the file with media_probe, or use silence/beats for "
                                         "audio-only media.")
                              .arg(source.path));
    }
    QJsonObject out = baseResult(QStringLiteral("scenes"), source, fps);
    out.insert(QStringLiteral("threshold"), threshold);
    out.insert(QStringLiteral("cached"), cached);
    out.insert(QStringLiteral("cuts"), cuts);
    out.insert(QStringLiteral("count"), total);
    out.insert(QStringLiteral("truncated"), total > cuts.size());
    if (total == 0) {
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("No scene cuts above threshold %1. Lower \"threshold\" (e.g. 0.2) for gradual transitions, or the file may be a single shot.")
                       .arg(threshold));
    }
    return ToolResult::ok(out);
}

// ---------------------------------------------------------------- silence

ToolResult analyzeSilence(const QJsonObject &args, const Source &source, const Fps &fps)
{
    double noiseDb = -50;
    double minDuration = 0.5;
    ToolResult error;
    if (!numberArg(args, QStringLiteral("noise_db"), -50, -120, 0, noiseDb, error) ||
        !numberArg(args, QStringLiteral("min_duration"), 0.5, 0.01, 3600, minDuration, error)) {
        return error;
    }
    const QString filter = QStringLiteral("silencedetect=noise=%1dB:d=%2").arg(noiseDb, 0, 'f', 1).arg(minDuration, 0, 'f', 3);
    QString log;
    QByteArray ignored;
    bool cached = false;
    int exitCode = 0;
    if (!runFfmpeg({QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-nostdin"), QStringLiteral("-i"), source.path,
                    QStringLiteral("-vn"), QStringLiteral("-af"), filter, QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")},
                   QStringLiteral("silence"), source.path, QStringLiteral("silence:") + filter, log, ignored, cached, exitCode, error)) {
        return error;
    }
    QJsonArray ranges;
    const int limit = limitFrom(args);
    double pendingStart = -1;
    int total = 0;
    double totalSeconds = 0;
    for (const QStringView line : QStringView(log).split(QLatin1Char('\n'))) {
        double value = 0;
        if (numberAfter(line, QLatin1String("silence_start:"), value)) {
            pendingStart = std::isfinite(value) ? std::max(0.0, value) : -1;
            continue;
        }
        double duration = 0;
        if (numberAfter(line, QLatin1String("silence_end:"), value) && numberAfter(line, QLatin1String("silence_duration:"), duration) &&
            std::isfinite(value) && std::isfinite(duration) && duration >= 0) {
            const double end = std::max(0.0, value);
            const double start = std::min(pendingStart >= 0 ? pendingStart : std::max(0.0, end - duration), end);
            ++total;
            totalSeconds += duration;
            if (ranges.size() < limit) {
                QJsonObject range;
                range.insert(QStringLiteral("start_frame"), fps.frames(start));
                range.insert(QStringLiteral("end_frame"), fps.frames(end));
                range.insert(QStringLiteral("start_seconds"), start);
                range.insert(QStringLiteral("end_seconds"), end);
                range.insert(QStringLiteral("duration_seconds"), duration);
                ranges.append(range);
            }
            pendingStart = -1;
        }
    }
    if (exitCode != 0 && total == 0 && !(log.contains(QLatin1String("Stream #")) && !log.contains(QLatin1String("Audio:")))) {
        return codedError(QStringLiteral("ffmpeg_failed"),
                          QStringLiteral("ffmpeg silence analysis failed for %1 (exit %2; corrupt or unsupported file?). Check it with media_probe and retry. Log tail: %3")
                              .arg(source.path)
                              .arg(exitCode)
                              .arg(log.right(300).trimmed()));
    }
    if (total == 0 && log.contains(QLatin1String("Stream #")) && !log.contains(QLatin1String("Audio:"))) {
        return codedError(QStringLiteral("no_audio_stream"),
                          QStringLiteral("No audio stream found in %1, so silence cannot be detected. Check the file with media_probe, or use scenes for "
                                         "video-only media.")
                              .arg(source.path));
    }
    QJsonObject out = baseResult(QStringLiteral("silence"), source, fps);
    out.insert(QStringLiteral("noise_db"), noiseDb);
    out.insert(QStringLiteral("cached"), cached);
    out.insert(QStringLiteral("min_duration"), minDuration);
    out.insert(QStringLiteral("ranges"), ranges);
    out.insert(QStringLiteral("count"), total);
    out.insert(QStringLiteral("total_silence_seconds"), totalSeconds);
    out.insert(QStringLiteral("truncated"), total > ranges.size());
    if (total == 0) {
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("No silence at noise_db %1 for at least %2s. Raise \"noise_db\" (e.g. -35) or lower \"min_duration\" to catch shorter/quieter "
                                  "pauses.")
                       .arg(noiseDb)
                       .arg(minDuration));
    }
    return ToolResult::ok(out);
}

// ------------------------------------------------------------------ beats

// Simple energy onsets: decode mono 8 kHz s16le, RMS per 10 ms window,
// an onset is a window whose RMS jumps by >= sensitivity x over the
// previous window and clears an absolute floor, >= 150 ms apart. This
// finds percussive hits, not a musical beat grid -- say so in output.
ToolResult analyzeBeats(const QJsonObject &args, const Source &source, const Fps &fps)
{
    double sensitivity = 2.0;
    ToolResult error;
    if (!numberArg(args, QStringLiteral("sensitivity"), 2.0, 1.1, 10.0, sensitivity, error)) {
        return error;
    }
    QString log;
    QByteArray pcm;
    bool cached = false;
    int exitCode = 0;
    // Decode key excludes sensitivity: the 8 kHz mono PCM is cached, so
    // retuning sensitivity never re-decodes the file.
    if (!runFfmpeg({QStringLiteral("-hide_banner"), QStringLiteral("-nostats"), QStringLiteral("-nostdin"), QStringLiteral("-v"), QStringLiteral("error"),
                    QStringLiteral("-i"), source.path, QStringLiteral("-vn"), QStringLiteral("-ac"), QStringLiteral("1"), QStringLiteral("-ar"),
                    QStringLiteral("8000"), QStringLiteral("-f"), QStringLiteral("s16le"), QStringLiteral("-")},
                   QStringLiteral("beats"), source.path, QStringLiteral("beats-decode:8k-mono"), log, pcm, cached, exitCode, error)) {
        return error;
    }
    if (exitCode != 0 && pcm.size() < 160) {
        return codedError(QStringLiteral("ffmpeg_failed"),
                          QStringLiteral("ffmpeg beats analysis failed for %1 (exit %2; corrupt file or no audio stream?). Check it with media_probe and retry. Log tail: %3")
                              .arg(source.path)
                              .arg(exitCode)
                              .arg(log.right(300).trimmed()));
    }
    if (pcm.size() < 160) { // < 10 ms of samples
        return codedError(QStringLiteral("no_audio_stream"),
                          QStringLiteral("No decodable audio in %1, so beats cannot be detected. Check the file with media_probe (audio stream present?).")
                              .arg(source.path));
    }
    constexpr int kSampleRate = 8000;
    constexpr int kWindowSamples = kSampleRate / 100; // 10 ms
    const qsizetype sampleCount = pcm.size() / 2;
    const qsizetype windowCount = sampleCount / kWindowSamples;
    // Integer energy per window, streamed: onset detection only needs
    // the previous window, so no RMS vector and no per-sample double
    // division (80 * 32768^2 fits int64 with huge headroom).
    const auto *samples = reinterpret_cast<const int16_t *>(pcm.constData());
    auto windowRms = [&samples](qsizetype w) {
        qint64 sumSquares = 0;
        const int16_t *window = samples + w * kWindowSamples;
        for (int i = 0; i < kWindowSamples; ++i) {
            sumSquares += qint64(window[i]) * window[i];
        }
        return std::sqrt(double(sumSquares) / (kWindowSamples * 32768.0 * 32768.0));
    };
    QJsonArray beats;
    const int limit = limitFrom(args);
    int total = 0;
    qsizetype lastOnsetWindow = -100;
    double prevRms = windowCount > 0 ? windowRms(0) : 0.0;
    for (qsizetype w = 1; w < windowCount; ++w) {
        const double rms = windowRms(w);
        const double prev = std::max(prevRms, 1e-4);
        prevRms = rms;
        const bool onset = rms > 0.02 && rms / prev >= sensitivity && w - lastOnsetWindow >= 15;
        if (!onset) {
            continue;
        }
        lastOnsetWindow = w;
        ++total;
        if (beats.size() < limit) {
            const double seconds = double(w) * 0.01;
            QJsonObject beat;
            beat.insert(QStringLiteral("frame"), fps.frames(seconds));
            beat.insert(QStringLiteral("seconds"), seconds);
            beat.insert(QStringLiteral("strength"), rms / prev);
            beats.append(beat);
        }
    }
    QJsonObject out = baseResult(QStringLiteral("beats"), source, fps);
    out.insert(QStringLiteral("sensitivity"), sensitivity);
    out.insert(QStringLiteral("cached"), cached);
    out.insert(QStringLiteral("beats"), beats);
    out.insert(QStringLiteral("count"), total);
    out.insert(QStringLiteral("duration_seconds"), double(sampleCount) / kSampleRate);
    out.insert(QStringLiteral("truncated"), total > beats.size());
    out.insert(QStringLiteral("precision"),
               QStringLiteral("Energy onsets at 10 ms resolution (percussive hits), not a tempo/beat grid; expect false positives on speech and misses on soft "
                              "or legato material. Lower \"sensitivity\" (toward 1.1) for more, raise it for fewer."));
    if (total == 0) {
        out.insert(QStringLiteral("hint"), QStringLiteral("No onsets found. Lower \"sensitivity\" (e.g. 1.4), or the audio may be speech/ambient without percussive hits."));
    }
    return ToolResult::ok(out);
}

// -------------------------------------------------------------------- tool

ToolResult mediaAnalyze(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("transcription")) {
        return ToolResult::error(QStringLiteral("transcription is not available yet: speech-to-text is a Phase 6 job in PLAN.md (same gate as subtitles "
                                                "from_transcription). For now import an SRT/WebVTT (subtitles action import) or analyze scenes/silence/beats."));
    }
    if (action != QLatin1String("scenes") && action != QLatin1String("silence") && action != QLatin1String("beats")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown media_analyze action '%1'. Valid actions: scenes, silence, beats, transcription (Phase 6).").arg(action));
    }
    const Source source = resolveSource(args, action);
    if (!source.ok) {
        return source.error;
    }
    const Fps fps = projectFps();
    if (action == QLatin1String("scenes")) {
        return analyzeScenes(args, source, fps);
    }
    if (action == QLatin1String("silence")) {
        return analyzeSilence(args, source, fps);
    }
    if (action == QLatin1String("beats")) {
        return analyzeBeats(args, source, fps);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown media_analyze action '%1'. Valid actions: scenes, silence, beats, transcription (Phase 6).").arg(action));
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

} // namespace

void registerAnalyzeTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("scenes: scene cuts via ffmpeg scene score (threshold 0.01..1, default 0.4). silence: silent ranges via ffmpeg "
                                             "silencedetect (noise_db default -50, min_duration seconds default 0.5). beats: energy onsets (sensitivity default 2). "
                                             "transcription: Phase 6, errors clearly. Source: exactly one of bin_id or path."));
    action.insert(QStringLiteral("enum"),
                  QJsonArray{QStringLiteral("scenes"), QStringLiteral("silence"), QStringLiteral("beats"), QStringLiteral("transcription")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("bin_id"), prop(QStringLiteral("string"), QStringLiteral("bin:<uuid> from bin_list. Mutually exclusive with path.")));
    properties.insert(QStringLiteral("path"),
                      prop(QStringLiteral("string"), QStringLiteral("Media file to analyze (inside allowed roots). Mutually exclusive with bin_id.")));
    properties.insert(QStringLiteral("threshold"), ranged(QStringLiteral("Scene-cut score threshold for scenes (lower = more cuts)."), 0.01, 1.0));
    properties.insert(QStringLiteral("noise_db"), ranged(QStringLiteral("Silence noise floor in dB for silence (higher, e.g. -35, = more silence)."), -120, 0));
    properties.insert(QStringLiteral("min_duration"), ranged(QStringLiteral("Minimum silence length in seconds for silence."), 0.01, 3600));
    properties.insert(QStringLiteral("sensitivity"), ranged(QStringLiteral("Onset energy-jump factor for beats (lower = more beats)."), 1.1, 10.0));
    QJsonObject limit = prop(QStringLiteral("integer"), QStringLiteral("Maximum items to return (default 500); count/truncated report the rest."));
    limit.insert(QStringLiteral("minimum"), 1);
    limit.insert(QStringLiteral("maximum"), kMaxLimit);
    properties.insert(QStringLiteral("limit"), limit);

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    schema.insert(QStringLiteral("additionalProperties"), false);

    ToolDef def;
    def.name = QStringLiteral("media_analyze");
    def.title = QStringLiteral("Analyze media");
    def.description = QStringLiteral("Read-only media analysis via ffmpeg: scene cuts, silence ranges and energy-onset beats of a bin clip or file, in integer "
                                     "frames at the project fps plus seconds. Whole source file (trimming not applied). Transcription is a Phase 6 job and errors "
                                     "clearly. Feed silence ranges to edit_workflow remove_silences, scene cuts to rough cuts.");
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), true);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), true);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) { return mediaAnalyze(args); };
    registry.addTool(def);
}

} // namespace Mcp
