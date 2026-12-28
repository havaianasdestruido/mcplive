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
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QPainter>
#include <QSize>
#include <QString>
#include <QStringList>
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

/** Integer arg with teaching range error. Returns false on error. */
bool intArg(const QJsonObject &args, const QString &key, int fallback, int min, int max, int &value, ToolResult &error)
{
    value = fallback;
    if (!args.contains(key)) {
        return true;
    }
    value = args.value(key).toInt(fallback);
    if (value < min || value > max) {
        error = ToolResult::error(QStringLiteral("%1 %2 is out of range: must be %3..%4. Retry inside that range.").arg(key).arg(value).arg(min).arg(max));
        return false;
    }
    return true;
}

/** PNG -> MCP image shape. Until toolCallResultJson lifts
 *  structuredContent.image into a content[] image block, the base64
 *  still travels here so clients can decode it. */
QJsonObject imageJson(const QImage &image)
{
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    buffer.close();
    QJsonObject out;
    out.insert(QStringLiteral("type"), QStringLiteral("image"));
    out.insert(QStringLiteral("mimeType"), QStringLiteral("image/png"));
    out.insert(QStringLiteral("data"), QString::fromLatin1(bytes.toBase64()));
    out.insert(QStringLiteral("width"), image.width());
    out.insert(QStringLiteral("height"), image.height());
    return out;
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
        from = timeline.model->getItemPosition(clipId);
        to = timeline.model->getItemEnd(clipId);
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

    const QSize frameSize = pCore->getCurrentFrameSize();
    const int srcW = frameSize.width() > 0 ? frameSize.width() : 1920;
    const int srcH = frameSize.height() > 0 ? frameSize.height() : 1080;
    const int thumbHeight = std::max(16, int(std::lround(double(thumbWidth) * srcH / srcW)));
    constexpr int pad = 4;
    const int sheetW = cols * thumbWidth + (cols + 1) * pad;
    const int sheetH = rows * thumbHeight + (rows + 1) * pad;

    std::shared_ptr<Mlt::Producer> producer = timeline.model->producer();
    if (!producer || !producer->is_valid()) {
        return ToolResult::error(QStringLiteral("The sequence producer is not available (project still loading?). Wait for load to finish and retry."));
    }

    // QPainter on QImage works headless/offscreen; never QFontMetrics.
    QImage sheet(sheetW, sheetH, QImage::Format_RGB32);
    sheet.fill(QColor(24, 24, 24));
    QPainter painter(&sheet);
    QJsonArray sampled;
    for (int i = 0; i < count; ++i) {
        // Evenly spaced, endpoints included when count > 1.
        const int frame = count == 1 ? from : from + int(std::lround(double(i) * (to - 1 - from) / (count - 1)));
        QImage thumb = KThumb::getFrame(producer.get(), frame, srcW, srcH, thumbWidth);
        if (thumb.isNull()) {
            thumb = QImage(thumbWidth, thumbHeight, QImage::Format_RGB32);
            thumb.fill(QColor(0, 0, 0));
        } else if (thumb.size() != QSize(thumbWidth, thumbHeight)) {
            thumb = thumb.scaled(thumbWidth, thumbHeight, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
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

    QJsonObject out = baseResult(timeline, QStringLiteral("contact_sheet"));
    out.insert(QStringLiteral("from_frame"), from);
    out.insert(QStringLiteral("to_frame"), to);
    out.insert(QStringLiteral("count"), count);
    out.insert(QStringLiteral("cols"), cols);
    out.insert(QStringLiteral("rows"), rows);
    out.insert(QStringLiteral("thumb_width"), thumbWidth);
    out.insert(QStringLiteral("thumb_height"), thumbHeight);
    out.insert(QStringLiteral("frames"), sampled);
    out.insert(QStringLiteral("image"), imageJson(sheet));
    return ToolResult::ok(out);
}

// ---------------------------------------------------------------- waveform

struct Bucket {
    double min = 0.0;
    double max = 0.0;
    double sumSquares = 0.0;
    qint64 samples = 0;
};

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
        const int yTop = int((1.0 - buckets[i].max) * height / 2.0);
        const int yBottom = int((1.0 - buckets[i].min) * height / 2.0);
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
    const bool wantImage = args.value(QStringLiteral("image")).toBool(false);

    std::shared_ptr<Mlt::Producer> producer = timeline.model->producer();
    if (!producer || !producer->is_valid()) {
        return ToolResult::error(QStringLiteral("The sequence producer is not available (project still loading?). Wait for load to finish and retry."));
    }

    // Scan frame by frame (stride-capped) pulling s16 audio, same shape
    // as jobs/audiolevels. Buckets map linearly over [from,to).
    const int span = to - from;
    const int stride = std::max(1, span / 20000);
    std::vector<Bucket> buckets{std::vector<Bucket>(size_t(bucketCount))};
    int sampleRate = 44100;
    int channels = 2;
    double peak = 0.0;
    for (int frame = from; frame < to; frame += stride) {
        producer->seek(frame);
        std::unique_ptr<Mlt::Frame> mltFrame(producer->get_frame());
        if (!mltFrame || !mltFrame->is_valid()) {
            continue;
        }
        mlt_audio_format format = mlt_audio_s16;
        int samples = 0;
        const auto *buf = static_cast<const qint16 *>(mltFrame->get_audio(format, sampleRate, channels, samples));
        if (buf == nullptr || samples <= 0 || channels <= 0) {
            continue;
        }
        Bucket &bucket = buckets[size_t(std::min(bucketCount - 1, int(qint64(frame - from) * bucketCount / span)))];
        for (int s = 0; s < samples; ++s) {
            // Mix down: average channels of this sample frame.
            double v = 0.0;
            for (int c = 0; c < channels; ++c) {
                v += double(buf[s * channels + c]) / 32768.0;
            }
            v /= channels;
            bucket.min = std::min(bucket.min, v);
            bucket.max = std::max(bucket.max, v);
            bucket.sumSquares += v * v;
            ++bucket.samples;
            peak = std::max(peak, std::abs(v));
        }
    }

    QJsonArray peaks;
    for (int i = 0; i < bucketCount; ++i) {
        const Bucket &b = buckets[size_t(i)];
        QJsonObject entry;
        entry.insert(QStringLiteral("frame"), from + int(qint64(i) * span / bucketCount));
        entry.insert(QStringLiteral("min"), b.min);
        entry.insert(QStringLiteral("max"), b.max);
        entry.insert(QStringLiteral("rms"), b.samples > 0 ? std::sqrt(b.sumSquares / double(b.samples)) : 0.0);
        peaks.append(entry);
    }

    QJsonObject out = baseResult(timeline, QStringLiteral("waveform"));
    out.insert(QStringLiteral("from_frame"), from);
    out.insert(QStringLiteral("to_frame"), to);
    out.insert(QStringLiteral("buckets"), bucketCount);
    out.insert(QStringLiteral("sample_rate"), sampleRate);
    out.insert(QStringLiteral("channels"), channels);
    out.insert(QStringLiteral("peak"), peak);
    out.insert(QStringLiteral("peaks"), peaks);
    if (peak <= 0.0) {
        out.insert(QStringLiteral("note"),
                   QStringLiteral("All peaks are zero: the range is silent or has no audio track content. Check audio tracks in timeline_get, or widen from_frame/to_frame."));
    }
    if (wantImage) {
        out.insert(QStringLiteral("image"), imageJson(waveformImage(buckets)));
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
            "Sample N frames evenly from a sequence range (or one clip's span) and compose them into one grid PNG image (base64 in structuredContent.image), "
            "with the sampled frame numbers in structuredContent.frames. Read-only; use it to see a whole scene/sequence at a glance instead of previewing frame by frame.");
        QJsonObject properties;
        addRangeProps(properties);
        properties.insert(QStringLiteral("count"), intProp(QStringLiteral("Frames to sample, 1..64 (default 12)."), 1, 64));
        properties.insert(QStringLiteral("cols"), intProp(QStringLiteral("Grid columns, 1..16 (default 4)."), 1, 16));
        properties.insert(QStringLiteral("thumb_width"), intProp(QStringLiteral("Thumbnail width in pixels, 64..960 (default 320)."), 64, 960));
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
