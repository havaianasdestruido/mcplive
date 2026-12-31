/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "perception_contact.h"

#include "core.h"
#include "doc/kdenlivedoc.h"
#include "doc/kthumb.h"
#include "mcp/ids.h"
#include "mcp/tools/toolregistry.h"
#include "profiles/profilemodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QBuffer>
#include <QByteArray>
#include <QColor>
#include <QElapsedTimer>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QPainter>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QUuid>

#include <mlt++/MltFrame.h>
#include <mlt++/MltProducer.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QUuid uuid;
    QString error;
};

ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore->currentDoc();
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
            out.error = QStringLiteral("sequence_id '%1' is not valid. Use sequence:<uuid> as returned by the sequences tool.").arg(sequenceId);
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
        out.error = QStringLiteral("Sequence %1 is not loaded. List sequences with the sequences tool and pass a loaded sequence_id, or omit it.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces));
    }
    return out;
}

bool resolveClip(const TimelineItemModel &model, const QJsonObject &args, int &clipId, ToolResult &error)
{
    const QString text = args.value(QStringLiteral("clip_id")).toString().trimmed();
    const auto resolved = resolveId(text);
    if (!resolved.has_value() || resolved->kind != QLatin1String("clip") || resolved->sessionId < 0 || !model.isClip(resolved->sessionId)) {
        error = ToolResult::error(
            QStringLiteral("stale_id: clip_id '%1' does not name a clip in this sequence. Re-list with timeline_get and retry, or omit clip_id for the whole sequence.").arg(text));
        return false;
    }
    clipId = resolved->sessionId;
    return true;
}

QJsonObject fpsJson()
{
    const std::unique_ptr<ProfileModel> &profile = pCore->getCurrentProfile();
    QJsonObject fps;
    if (profile) {
        fps.insert(QStringLiteral("num"), profile->frame_rate_num());
        fps.insert(QStringLiteral("den"), profile->frame_rate_den());
    }
    return fps;
}

QJsonObject baseResult(const ResolvedTimeline &timeline, const QString &tool)
{
    QJsonObject out;
    out.insert(QStringLiteral("tool"), tool);
    out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + timeline.uuid.toString(QUuid::WithoutBraces)));
    out.insert(QStringLiteral("fps"), fpsJson());
    return out;
}

/** Integer arg with teaching range error. Returns false on error.
 *  Strict type check: toInt(fallback) silently maps strings/booleans
 *  to the fallback (buckets:"many" scanned 200 buckets) and truncates
 *  fractions (buckets:2.5 -> 2). */
bool intArg(const QJsonObject &args, const QString &key, int fallback, int min, int max, int &value, ToolResult &error)
{
    value = fallback;
    if (!args.contains(key)) {
        return true;
    }
    const QJsonValue raw = args.value(key);
    if (!raw.isDouble() || !std::isfinite(raw.toDouble()) || std::floor(raw.toDouble()) != raw.toDouble()) {
        error = ToolResult::error(QStringLiteral("%1 must be an integer %2..%3. Retry with a whole number.").arg(key).arg(min).arg(max));
        return false;
    }
    if (raw.toDouble() < min || raw.toDouble() > max) {
        error = ToolResult::error(QStringLiteral("%1 %2 is out of range: must be %3..%4. Retry inside that range.").arg(key).arg(raw.toDouble()).arg(min).arg(max));
        return false;
    }
    value = int(raw.toDouble());
    return true;
}

/** Image -> MCP image shape. Until toolCallResultJson lifts
 *  structuredContent.image into a content[] image block, the base64
 *  still travels here so clients can decode it. PNG uses Qt quality
 *  50: interleaved A/B on photographic sheets measured 2-5.6x faster
 *  than quality 10 (near-max zlib) for +0.7..2.6% bytes, and encode
 *  time blocks the GUI thread while the base64 rides a local
 *  transport. The output buffer is reserved so QBuffer does not
 *  realloc-copy while encoding. */
QJsonObject imageJson(const QImage &image, const QString &format = QStringLiteral("png"), int quality = 82)
{
    QByteArray bytes;
    bytes.reserve(format == QLatin1String("png") ? qsizetype(image.width()) * image.height() / 2 : qsizetype(image.width()) * image.height() / 8);
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    if (format == QLatin1String("jpeg")) {
        image.save(&buffer, "JPEG", quality);
    } else {
        image.save(&buffer, "PNG", 50);
    }
    buffer.close();
    QJsonObject out;
    out.insert(QStringLiteral("type"), QStringLiteral("image"));
    out.insert(QStringLiteral("mimeType"), format == QLatin1String("jpeg") ? QStringLiteral("image/jpeg") : QStringLiteral("image/png"));
    out.insert(QStringLiteral("data"), QString::fromLatin1(bytes.toBase64()));
    out.insert(QStringLiteral("width"), image.width());
    out.insert(QStringLiteral("height"), image.height());
    out.insert(QStringLiteral("byte_size"), int(bytes.size()));
    return out;
}

// ------------------------------------------------------------ frame caches

/** Two revision-keyed LRUs (currentRevision() bumps on every edit and
 *  on document switch, so stale entries simply never match again):
 *  - thumbs: one rendered thumbnail per (sequence, frame, size). This
 *    dedupes repeated frames inside one sheet (count > range length
 *    used to re-render the same frame up to 64 times) and reuses
 *    thumbs across overlapping sheets.
 *  - sheets: the whole encoded contact_sheet result, so an identical
 *    repeat call skips rendering, compositing and PNG+base64.
 *  GUI-thread only, like the handlers. */
struct CachedThumb {
    QString key;
    QImage image; // implicitly shared; copies are cheap
};
struct CachedSheet {
    QString key;
    QJsonObject result;
};

QVector<CachedThumb> &thumbCache()
{
    static QVector<CachedThumb> cache;
    return cache;
}
QVector<CachedSheet> &sheetCache()
{
    static QVector<CachedSheet> cache;
    return cache;
}

bool thumbCacheLookup(const QString &key, QImage &image)
{
    QVector<CachedThumb> &cache = thumbCache();
    for (int i = 0; i < cache.size(); ++i) {
        if (cache.at(i).key == key) {
            CachedThumb hit = cache.at(i);
            cache.removeAt(i);
            cache.append(hit);
            image = hit.image;
            return true;
        }
    }
    return false;
}

void thumbCacheStore(const QString &key, const QImage &image)
{
    constexpr int kMaxEntries = 96; // 96 x 320x180x4B ~= 22 MB worst case
    QVector<CachedThumb> &cache = thumbCache();
    cache.append({key, image});
    while (cache.size() > kMaxEntries) {
        cache.removeFirst();
    }
}

bool sheetCacheLookup(const QString &key, QJsonObject &result)
{
    QVector<CachedSheet> &cache = sheetCache();
    for (int i = 0; i < cache.size(); ++i) {
        if (cache.at(i).key == key) {
            CachedSheet hit = cache.at(i);
            cache.removeAt(i);
            cache.append(hit);
            result = hit.result;
            return true;
        }
    }
    return false;
}

void sheetCacheStore(const QString &key, const QJsonObject &result)
{
    constexpr int kMaxEntries = 4;
    QVector<CachedSheet> &cache = sheetCache();
    cache.append({key, result});
    while (cache.size() > kMaxEntries) {
        cache.removeFirst();
    }
}

/** Resolve [from,to) frame range: explicit args, else clip span, else
 *  whole sequence. Validates against sequence duration, teaching range. */
bool resolveRange(const ResolvedTimeline &timeline, const QJsonObject &args, int &from, int &to, ToolResult &error)
{
    const int duration = timeline.model->duration();
    if (duration <= 0) {
        error = ToolResult::error(QStringLiteral("The sequence is empty (duration 0 frames). Insert a clip first (clip_insert), then retry."));
        return false;
    }
    from = 0;
    to = duration;
    if (!args.value(QStringLiteral("clip_id")).toString().trimmed().isEmpty()) {
        int clipId = -1;
        if (!resolveClip(*timeline.model, args, clipId, error)) {
            return false;
        }
        // intArg below only range-checks explicit args; a corrupt or
        // partially loaded clip can report a span outside the
        // sequence, which would seek the producer out of range.
        from = std::clamp(timeline.model->getItemPosition(clipId), 0, duration - 1);
        to = std::clamp(timeline.model->getItemEnd(clipId), 1, duration);
    }
    if (!intArg(args, QStringLiteral("from_frame"), from, 0, duration - 1, from, error)) {
        return false;
    }
    if (!intArg(args, QStringLiteral("to_frame"), to, 1, duration, to, error)) {
        return false;
    }
    if (to <= from) {
        error = ToolResult::error(
            QStringLiteral("Empty range: from_frame %1 must be < to_frame %2 (sequence duration is %3 frames, valid frames 0..%4). Retry with from_frame < to_frame.")
                .arg(from)
                .arg(to)
                .arg(duration)
                .arg(duration - 1));
        return false;
    }
    return true;
}

// ------------------------------------------------------------ contact_sheet

ToolResult contactSheet(const QJsonObject &args)
{
    const ResolvedTimeline timeline = resolveTimeline(args);
    if (!timeline.error.isEmpty()) {
        return ToolResult::error(timeline.error);
    }
    int from = 0;
    int to = 0;
    ToolResult error;
    if (!resolveRange(timeline, args, from, to, error)) {
        return error;
    }
    int count = 12;
    int cols = 4;
    int thumbWidth = 320;
    if (!intArg(args, QStringLiteral("count"), count, 1, 64, count, error) || !intArg(args, QStringLiteral("cols"), cols, 1, 16, cols, error) ||
        !intArg(args, QStringLiteral("thumb_width"), thumbWidth, 64, 960, thumbWidth, error)) {
        return error;
    }
    cols = std::min(cols, count);
    const int rows = (count + cols - 1) / cols;
    QString format = args.value(QStringLiteral("format")).toString(QStringLiteral("png")).trimmed().toLower();
    if (format == QLatin1String("jpg")) {
        format = QStringLiteral("jpeg");
    }
    if (format != QLatin1String("png") && format != QLatin1String("jpeg")) {
        return ToolResult::error(QStringLiteral("format '%1' is not supported: pass \"png\" (lossless, default) or \"jpeg\" (much smaller base64, uses quality).").arg(format));
    }
    int quality = 82;
    if (!intArg(args, QStringLiteral("quality"), quality, 1, 100, quality, error)) {
        return error;
    }
    const QSize frameSize = pCore->getCurrentFrameSize();
    const int srcW = frameSize.width() > 0 ? frameSize.width() : 1920;
    const int srcH = frameSize.height() > 0 ? frameSize.height() : 1080;
    const int thumbHeight = std::max(16, int(std::lround(double(thumbWidth) * srcH / srcW)));
    constexpr int pad = 4;
    const int sheetW = cols * thumbWidth + (cols + 1) * pad;
    const int sheetH = rows * thumbHeight + (rows + 1) * pad;
    // Extreme aspect profiles (e.g. 2x10000) make thumbHeight/sheetH
    // explode: QImage allocation failure or OOM. Bound total pixels.
    if (thumbHeight > 4096 || qint64(sheetW) * sheetH > qint64(8192) * 8192) {
        return ToolResult::error(QStringLiteral("Contact sheet would be %1x%2 px (thumb %3x%4), too large to render safely. Reduce count/cols/thumb_width, or fix the project profile aspect.")
                                     .arg(sheetW).arg(sheetH).arg(thumbWidth).arg(thumbHeight));
    }

    const QString sheetKey = QStringLiteral("%1|%2|%3-%4|%5|%6|%7x%8|%9|%10")
                                 .arg(currentRevision())
                                 .arg(timeline.uuid.toString(QUuid::WithoutBraces))
                                 .arg(from)
                                 .arg(to)
                                 .arg(count)
                                 .arg(cols)
                                 .arg(thumbWidth)
                                 .arg(thumbHeight)
                                 .arg(format)
                                 .arg(format == QLatin1String("jpeg") ? quality : 0);
    QJsonObject cachedSheet;
    if (sheetCacheLookup(sheetKey, cachedSheet)) {
        cachedSheet.insert(QStringLiteral("cache_hit"), true);
        return ToolResult::ok(cachedSheet);
    }


    std::shared_ptr<Mlt::Producer> producer = timeline.model->producer();
    if (!producer || !producer->is_valid()) {
        return ToolResult::error(QStringLiteral("The sequence producer is not available (project still loading?). Wait for load to finish and retry."));
    }

    // QPainter on QImage works headless/offscreen; never QFontMetrics.
    QImage sheet(sheetW, sheetH, QImage::Format_RGB32);
    sheet.fill(QColor(24, 24, 24));
    // Rendering seeks the producer; restore the playhead at the end so
    // a read-only sheet does not move the human's cursor (preview_frame
    // already did this; contact_sheet/waveform did not).
    const int playhead = producer->position();
    const quint64 revision = currentRevision();
    QPainter painter(&sheet);
    QJsonArray sampled;
    for (int i = 0; i < count; ++i) {
        // Evenly spaced, endpoints included when count > 1.
        const int frame = count == 1 ? from : from + int(std::lround(double(i) * (to - 1 - from) / (count - 1)));
        const QString thumbKey = QStringLiteral("%1|%2|%3|%4x%5")
                                     .arg(revision)
                                     .arg(timeline.uuid.toString(QUuid::WithoutBraces))
                                     .arg(frame)
                                     .arg(thumbWidth)
                                     .arg(thumbHeight);
        QImage thumb;
        if (!thumbCacheLookup(thumbKey, thumb)) {
            // Ask MLT for thumb size directly. The old call passed the
            // native size + displayWidth=thumbWidth, and KThumb then
            // scaled to (thumbWidth, nativeHeight) — e.g. 320x1080 —
            // before this loop Smooth-scaled again to 320x180: two Qt
            // scales and a full-height RGBA intermediate per thumb.
            thumb = KThumb::getFrameRgb32(producer.get(), frame, thumbWidth, thumbHeight);
            if (thumb.isNull()) {
                thumb = QImage(thumbWidth, thumbHeight, QImage::Format_RGB32);
                thumb.fill(QColor(0, 0, 0));
            } else if (thumb.size() != QSize(thumbWidth, thumbHeight)) {
                thumb = thumb.scaled(thumbWidth, thumbHeight, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            }
            // getFrameRgb32/scaled() already yield Format_RGB32.
            thumbCacheStore(thumbKey, thumb);
        }
        const int x = pad + (i % cols) * (thumbWidth + pad);
        const int y = pad + (i / cols) * (thumbHeight + pad);
        painter.drawImage(x, y, thumb);
        QJsonObject cell;
        cell.insert(QStringLiteral("index"), i);
        cell.insert(QStringLiteral("frame"), frame);
        cell.insert(QStringLiteral("col"), i % cols);
        cell.insert(QStringLiteral("row"), i / cols);
        sampled.append(cell);
    }
    painter.end();
    producer->seek(playhead);

    QJsonObject out = baseResult(timeline, QStringLiteral("contact_sheet"));
    out.insert(QStringLiteral("from_frame"), from);
    out.insert(QStringLiteral("to_frame"), to);
    out.insert(QStringLiteral("count"), count);
    out.insert(QStringLiteral("cols"), cols);
    out.insert(QStringLiteral("rows"), rows);
    out.insert(QStringLiteral("thumb_width"), thumbWidth);
    out.insert(QStringLiteral("thumb_height"), thumbHeight);
    out.insert(QStringLiteral("frames"), sampled);
    out.insert(QStringLiteral("format"), format);
    out.insert(QStringLiteral("image"), imageJson(sheet, format, quality));
    out.insert(QStringLiteral("cache_hit"), false);
    sheetCacheStore(sheetKey, out);
    return ToolResult::ok(out);
}

// ---------------------------------------------------------------- waveform

// Integer domain: min/max/sumSquares over raw s16 mono samples,
// normalized once per bucket when reporting. The old loop did two
// double divisions per sample per channel.
struct Bucket {
    int min = 0;
    int max = 0;
    double sumSquares = 0.0;
    qint64 samples = 0;
    double minNorm() const { return min / 32768.0; }
    double maxNorm() const { return max / 32768.0; }
    double rmsNorm() const { return samples > 0 ? std::sqrt(sumSquares / double(samples)) / 32768.0 : 0.0; }
};

// Waveform scans are pure reads of (sequence, range, buckets) at a
// document revision: any edit/undo/document switch bumps the revision
// (ids.h), so a revision-keyed cache can never serve stale peaks.
// Agents routinely re-ask the same range (verify after qc, image=true
// after numeric), and each uncached scan seeks/decodes up to 20k
// frames. Bounded: 8 entries, GUI thread only.
struct WaveformCacheEntry {
    QString key;
    std::vector<Bucket> buckets;
    QJsonArray peaks; // built once; QJsonArray copies share the data
    QJsonObject image; // encoded waveform PNG, filled on first image=true
    bool hasImage = false;
    int sampleRate = 44100;
    int channels = 1;
    int framesScanned = 0;
    int stride = 1;
    double peak = 0.0;
};
std::vector<WaveformCacheEntry> &waveformCache()
{
    static std::vector<WaveformCacheEntry> cache;
    return cache;
}

QImage waveformImage(const std::vector<Bucket> &buckets)
{
    const int width = std::max(64, int(buckets.size()) * 4);
    const int height = 240;
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(QColor(16, 16, 20));
    QPainter painter(&image);
    painter.setPen(QColor(70, 70, 80));
    painter.drawLine(0, height / 2, width, height / 2);
    painter.setPen(QColor(80, 200, 120));
    const double bucketW = double(width) / double(buckets.size());
    for (size_t i = 0; i < buckets.size(); ++i) {
        const int x = int(i * bucketW);
        const int yTop = int((1.0 - buckets[i].maxNorm()) * height / 2.0);
        const int yBottom = int((1.0 - buckets[i].minNorm()) * height / 2.0);
        painter.drawLine(x, yTop, x, std::max(yTop, yBottom));
    }
    painter.end();
    return image;
}

ToolResult waveform(const QJsonObject &args)
{
    const ResolvedTimeline timeline = resolveTimeline(args);
    if (!timeline.error.isEmpty()) {
        return ToolResult::error(timeline.error);
    }
    int from = 0;
    int to = 0;
    ToolResult error;
    if (!resolveRange(timeline, args, from, to, error)) {
        return error;
    }
    int bucketCount = 200;
    if (!intArg(args, QStringLiteral("buckets"), bucketCount, 1, 2000, bucketCount, error)) {
        return error;
    }
    if (args.contains(QStringLiteral("image")) && !args.value(QStringLiteral("image")).isBool()) {
        return ToolResult::error(QStringLiteral("image must be true or false (JSON boolean)."));
    }
    const bool wantImage = args.value(QStringLiteral("image")).toBool(false);

    const int span = to - from;
    const QString cacheKey = timeline.uuid.toString(QUuid::WithoutBraces) + QLatin1Char('|') + QString::number(currentRevision()) + QLatin1Char('|') +
                             QString::number(from) + QLatin1Char('|') + QString::number(to) + QLatin1Char('|') + QString::number(bucketCount);
    auto &cache = waveformCache();
    WaveformCacheEntry entry;
    bool cached = false;
    for (auto it = cache.begin(); it != cache.end(); ++it) {
        if (it->key == cacheKey) {
            entry = *it;
            cached = true;
            std::rotate(it, it + 1, cache.end());
            break;
        }
    }
    if (!cached) {
        std::shared_ptr<Mlt::Producer> producer = timeline.model->producer();
        if (!producer || !producer->is_valid()) {
            return ToolResult::error(QStringLiteral("The sequence producer is not available (project still loading?). Wait for load to finish and retry."));
        }
        // Downsample by buckets, not by a flat 20k frames: 200 buckets
        // never need 20k seeks. Cap scanned frames at 32 per bucket
        // (min 2000, max the old 20000); spans under the cap scan every
        // frame exactly as before. Peaks beyond the cap were already
        // sampled, just denser than the output resolution.
        const int maxScanned = std::clamp(bucketCount * 32, 2000, 20000);
        const int stride = std::max(1, (span + maxScanned - 1) / maxScanned);
        entry.key = cacheKey;
        entry.buckets.assign(size_t(bucketCount), Bucket{});
        entry.stride = stride;
        // Stereo s16, peaks over every channel: a mono mixdown cancels
        // anti-phase stereo to silence and understates a single loud
        // channel, hiding clipping (a17-waveform).
        int sampleRate = 44100;
        int channels = 2;
        const float producerFps = float(producer->get_fps());
        int peakRaw = 0;
        // Sequential get_frame() advances the producer (jobs/audiolevels
        // pattern); only seek when striding far. Small strides step
        // through unsampled frames without pulling their audio, which
        // avoids a tractor seek+flush per sampled frame.
        const int savedPosition = producer->position();
        // The scan is synchronous on the GUI thread and each sampled
        // frame can be a seek+decode (up to 20000 of them): bound the
        // wall time and fail with a teaching error instead of freezing
        // the UI indefinitely on slow/offline media or returning
        // partial peaks that look complete.
        constexpr qint64 kWaveformBudgetMs = 30000;
        QElapsedTimer scanTimer;
        scanTimer.start();
        producer->seek(from);
        bool seekEach = stride > 4;
        bool timedOut = false;
        for (int frame = from; frame < to; frame += stride) {
            if ((entry.framesScanned & 0x3F) == 0 && scanTimer.elapsed() > kWaveformBudgetMs) {
                timedOut = true;
                break;
            }
            if (seekEach && frame > from) {
                producer->seek(frame);
            }
            std::unique_ptr<Mlt::Frame> mltFrame(producer->get_frame());
            if (mltFrame && mltFrame->is_valid()) {
                ++entry.framesScanned;
                mlt_audio_format format = mlt_audio_s16;
                // get_audio's samples is in/out: requesting 0 returns an
                // empty buffer (waveform always reported silence). Ask
                // for this frame's worth, like jobs/audiolevels does.
                int samples = producerFps > 0 ? mlt_audio_calculate_frame_samples(producerFps, sampleRate, frame) : 0;
                const auto *buf = static_cast<const qint16 *>(mltFrame->get_audio(format, sampleRate, channels, samples));
                // MLT-reported shape is trusted input: bound it before
                // buf[i * channels + c] indexing (overflow/OOB otherwise).
                if (buf != nullptr && samples > 0 && samples <= 1048576 && channels > 0 && channels <= 64) {
                    Bucket &bucket = entry.buckets[size_t(std::min(bucketCount - 1, int(qint64(frame - from) * bucketCount / span)))];
                    // Accumulate in locals, merge once per frame (a16):
                    // per-frame sum of squares is exact in int64.
                    int frameMin = bucket.min;
                    int frameMax = bucket.max;
                    qint64 frameSumSquares = 0;
                    const qint64 totalSamples = qint64(samples) * channels;
                    for (qint64 i = 0; i < totalSamples; ++i) {
                        const int v = buf[i];
                        frameMin = std::min(frameMin, v);
                        frameMax = std::max(frameMax, v);
                        frameSumSquares += qint64(v) * v;
                    }
                    bucket.min = frameMin;
                    bucket.max = frameMax;
                    bucket.sumSquares += double(frameSumSquares);
                    bucket.samples += totalSamples;
                    peakRaw = std::max({peakRaw, frameMax, -frameMin});
                }
            }
            if (!seekEach && frame == from && frame + stride < to && producer->position() <= frame) {
                seekEach = true; // producer did not advance: fall back to seek-per-frame
            }
            if (!seekEach && stride > 1 && stride <= 4) {
                // Step over unsampled frames sequentially (no seek,
                // no audio pull) so the next sampled frame is next.
                for (int k = 1; k < stride && frame + k < to; ++k) {
                    std::unique_ptr<Mlt::Frame> skipped(producer->get_frame());
                }
            }
        }
        producer->seek(std::max(0, savedPosition));
        if (timedOut) {
            return ToolResult::error(QStringLiteral("waveform scan of frames %1..%2 exceeded the %3s budget after %4 sampled frames (slow or offline media?). "
                                                    "Retry with a narrower from_frame/to_frame range or fewer buckets.")
                                         .arg(from)
                                         .arg(to)
                                         .arg(kWaveformBudgetMs / 1000)
                                         .arg(entry.framesScanned));
        }
        entry.sampleRate = sampleRate > 0 ? sampleRate : 44100;
        entry.channels = channels;
        entry.peak = peakRaw / 32768.0;
        if (cache.size() >= 8) {
            cache.erase(cache.begin());
        }
        cache.push_back(entry);
    }
    const std::vector<Bucket> &buckets = entry.buckets;
    const double peak = entry.peak;

    // A cache hit used to rebuild up to 2000 peak objects on every
    // repeat call (the common verify-after-qc loop). Build once,
    // store back (a07; image caching below already did this).
    QJsonArray peaks = entry.peaks;
    if (peaks.isEmpty()) {
        for (int i = 0; i < bucketCount; ++i) {
            const Bucket &b = buckets[size_t(i)];
            QJsonObject peakEntry;
            peakEntry.insert(QStringLiteral("frame"), from + int(qint64(i) * span / bucketCount));
            peakEntry.insert(QStringLiteral("min"), b.minNorm());
            peakEntry.insert(QStringLiteral("max"), b.maxNorm());
            peakEntry.insert(QStringLiteral("rms"), b.rmsNorm());
            // samples==0 marks a bucket no sampled frame landed in
            // (buckets > span, or stride skipping): its min/max/rms are
            // zero like digital silence, so say which it is.
            peakEntry.insert(QStringLiteral("samples"), double(b.samples));
            peaks.append(peakEntry);
        }
        for (auto &cachedEntry : cache) {
            if (cachedEntry.key == cacheKey) {
                cachedEntry.peaks = peaks;
                break;
            }
        }
    }

    QJsonObject out = baseResult(timeline, QStringLiteral("waveform"));
    out.insert(QStringLiteral("from_frame"), from);
    out.insert(QStringLiteral("to_frame"), to);
    out.insert(QStringLiteral("buckets"), bucketCount);
    out.insert(QStringLiteral("sample_rate"), entry.sampleRate);
    out.insert(QStringLiteral("channels"), entry.channels);
    out.insert(QStringLiteral("peak"), peak);
    out.insert(QStringLiteral("frames_scanned"), entry.framesScanned);
    out.insert(QStringLiteral("stride"), entry.stride);
    out.insert(QStringLiteral("cached"), cached);
    out.insert(QStringLiteral("peaks"), peaks);
    if (peak <= 0.0) {
        out.insert(QStringLiteral("note"),
                   QStringLiteral("All peaks are zero: the range is silent or has no audio track content. Check audio tracks in timeline_get, or widen from_frame/to_frame."));
    }
    if (wantImage) {
        QJsonObject image = entry.image;
        if (!entry.hasImage) {
            image = imageJson(waveformImage(buckets));
            for (auto &cachedEntry : cache) {
                if (cachedEntry.key == cacheKey) {
                    cachedEntry.image = image;
                    cachedEntry.hasImage = true;
                    break;
                }
            }
        }
        out.insert(QStringLiteral("image"), image);
    }
    return ToolResult::ok(out);
}

// ------------------------------------------------------------------ schema

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject intProp(const QString &description, int minimum, int maximum)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("integer"));
    prop.insert(QStringLiteral("description"), description);
    prop.insert(QStringLiteral("minimum"), minimum);
    prop.insert(QStringLiteral("maximum"), maximum);
    return prop;
}

QJsonObject boolProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject inputSchema(const QJsonObject &properties)
{
    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("additionalProperties"), false);
    return schema;
}

QJsonObject outputSchema()
{
    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("additionalProperties"), true);
    return schema;
}

QJsonObject readOnlyAnnotations()
{
    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), true);
    annotations.insert(QStringLiteral("destructiveHint"), false);
    annotations.insert(QStringLiteral("idempotentHint"), true);
    annotations.insert(QStringLiteral("openWorldHint"), false);
    return annotations;
}

void addRangeProps(QJsonObject &properties)
{
    properties.insert(QStringLiteral("sequence_id"),
                      stringProp(QStringLiteral("Sequence to read, as sequence:<uuid> (see the sequences tool). Omit for the active sequence.")));
    properties.insert(QStringLiteral("clip_id"),
                      stringProp(QStringLiteral("Limit the range to this clip's timeline span (clip:<uuid> from timeline_get). Omit for the whole sequence.")));
    properties.insert(QStringLiteral("from_frame"), intProp(QStringLiteral("Range start frame, inclusive. Default: clip start or 0."), 0, 2000000000));
    properties.insert(QStringLiteral("to_frame"), intProp(QStringLiteral("Range end frame, exclusive. Default: clip end or sequence duration."), 1, 2000000000));
}

} // namespace

void registerContactWaveTools(ToolRegistry &registry)
{
    {
        ToolDef def;
        def.name = QStringLiteral("contact_sheet");
        def.title = QStringLiteral("Contact sheet");
        def.description = QStringLiteral(
            "Sample N frames evenly from a sequence range (or one clip's span) and compose them into one grid image (PNG by default, format=jpeg for much smaller base64; image in structuredContent.image), "
            "with the sampled frame numbers in structuredContent.frames. Read-only; use it to see a whole scene/sequence at a glance instead of previewing frame by frame.");
        QJsonObject properties;
        addRangeProps(properties);
        properties.insert(QStringLiteral("count"), intProp(QStringLiteral("Frames to sample, 1..64 (default 12)."), 1, 64));
        properties.insert(QStringLiteral("cols"), intProp(QStringLiteral("Grid columns, 1..16 (default 4)."), 1, 16));
        properties.insert(QStringLiteral("thumb_width"), intProp(QStringLiteral("Thumbnail width in pixels, 64..960 (default 320)."), 64, 960));
        QJsonObject formatProp = stringProp(QStringLiteral("Image format: png (default, lossless) or jpeg (much smaller base64 for photographic sheets)."));
        formatProp.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("png"), QStringLiteral("jpeg")});
        properties.insert(QStringLiteral("format"), formatProp);
        properties.insert(QStringLiteral("quality"), intProp(QStringLiteral("JPEG quality 1..100 (default 82; ignored for png)."), 1, 100));
        def.inputSchema = inputSchema(properties);
        def.outputSchema = outputSchema();
        def.annotations = readOnlyAnnotations();
        def.handler = [](const QJsonObject &args) { return contactSheet(args); };
        registry.addTool(std::move(def));
    }
    {
        ToolDef def;
        def.name = QStringLiteral("waveform");
        def.title = QStringLiteral("Waveform peaks");
        def.description = QStringLiteral(
            "Bucketed audio peaks (min/max/rms, normalized -1..1) over a sequence range or one clip's span, as numeric structuredContent.peaks. "
            "Set image=true to also get a PNG rendering (base64 in structuredContent.image). Read-only; use it to find silence, clipping and loud sections without listening.");
        QJsonObject properties;
        addRangeProps(properties);
        properties.insert(QStringLiteral("buckets"), intProp(QStringLiteral("Peak buckets across the range, 1..2000 (default 200)."), 1, 2000));
        properties.insert(QStringLiteral("image"), boolProp(QStringLiteral("Also render the waveform as a PNG image (default false).")));
        def.inputSchema = inputSchema(properties);
        def.outputSchema = outputSchema();
        def.annotations = readOnlyAnnotations();
        def.handler = [](const QJsonObject &args) { return waveform(args); };
        registry.addTool(std::move(def));
    }
}

} // namespace Mcp
