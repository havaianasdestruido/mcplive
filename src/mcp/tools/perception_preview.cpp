/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "perception_preview.h"

#include "core.h"
#include "doc/kdenlivedoc.h"
#include "doc/kthumb.h"
#include "mcp/ids.h"
#include "mcp/tools/toolregistry.h"
#include "profiles/profilemodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QBuffer>
#include <QByteArray>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QSize>
#include <QVector>
#include <QString>
#include <QUuid>

#include <mlt++/MltProducer.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QUuid uuid;
    QString error;
};

/** Same read-only resolution as readtools_timeline/writetools_audio:
 *  getTimeline(uuid, allowEmpty=true) never loads or mutates. */
ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore->currentDoc();
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (project tool, action=open, or pass a .kdenlive file to `kdenlive --mcp <project>`), then retry.");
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
            out.error = QStringLiteral("sequence_id '%1' is not valid. Use sequence:<uuid> as returned by the sequences tool, or omit it for the active sequence.").arg(sequenceId);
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

// ------------------------------------------------------------ frame cache

/** Encoded-result LRU for preview_frame. Agents routinely re-ask for the
 *  same frame (tool call, then kdenlive://frame resource, then again
 *  after reading another tool's output); each miss is an MLT seek +
 *  decode + effect chain + PNG/JPEG encode + base64. The key carries
 *  currentRevision() (bumps on every undo-stack change and on document
 *  switch, see mcp/ids.h), so any edit invalidates every entry without
 *  explicit eviction. GUI-thread only, like the handlers. Bounded by
 *  entry count and by total base64 size so a few 4K PNGs cannot pin
 *  hundreds of MB. */
struct CachedPreview {
    QString key;
    QJsonObject result; // includes image_base64; QJsonObject copies share it
    qsizetype base64Chars = 0; // tracked so eviction never re-materializes the string
};

QVector<CachedPreview> &previewCache()
{
    static QVector<CachedPreview> cache;
    return cache;
}

QString previewCacheKey(const QUuid &uuid, int frame, int targetWidth, int targetHeight, const QSize &native, const QString &format, int quality)
{
    return QStringLiteral("%1|%2|%3|%4x%5|%6x%7|%8|%9")
        .arg(currentRevision())
        .arg(uuid.toString(QUuid::WithoutBraces))
        .arg(frame)
        .arg(targetWidth)
        .arg(targetHeight)
        .arg(native.width())
        .arg(native.height())
        .arg(format)
        .arg(format == QLatin1String("jpeg") ? quality : 0);
}

bool previewCacheLookup(const QString &key, QJsonObject &result)
{
    QVector<CachedPreview> &cache = previewCache();
    for (int i = 0; i < cache.size(); ++i) {
        if (cache.at(i).key == key) {
            CachedPreview hit = cache.at(i);
            cache.removeAt(i);
            cache.append(hit); // most-recently-used at the back
            result = hit.result;
            return true;
        }
    }
    return false;
}

void previewCacheStore(const QString &key, const QJsonObject &result)
{
    constexpr int kMaxEntries = 8;
    constexpr qsizetype kMaxBase64Chars = 24 * 1024 * 1024;
    QVector<CachedPreview> &cache = previewCache();
    // QJsonValue::toString() on a multi-MB base64 value allocates a fresh
    // UTF-16 copy; doing that for every entry on every store made cache
    // accounting cost more than the lookup it protects. Measure once.
    cache.append({key, result, result.value(QStringLiteral("image_base64")).toString().size()});
    qsizetype total = 0;
    for (const CachedPreview &entry : cache) {
        total += entry.base64Chars;
    }
    while (cache.size() > 1 && (cache.size() > kMaxEntries || total > kMaxBase64Chars)) {
        total -= cache.first().base64Chars;
        cache.removeFirst();
    }
}

// ---------------------------------------------------------------- handler

ToolResult previewFrame(const QJsonObject &args)
{
    const ResolvedTimeline resolved = resolveTimeline(args);
    if (!resolved.error.isEmpty()) {
        return ToolResult::error(resolved.error);
    }
    TimelineItemModel &model = *resolved.model;

    std::shared_ptr<Mlt::Producer> producer = model.producer();
    if (!producer || !producer->is_valid()) {
        return ToolResult::error(QStringLiteral("The sequence has no valid MLT producer yet (project still loading?). Wait for the project to finish loading, check timeline_get, then retry preview_frame."));
    }

    const int duration = model.duration();
    const int playhead = producer->position();
    int frame = playhead;
    if (args.contains(QStringLiteral("frame"))) {
        frame = args.value(QStringLiteral("frame")).toInt(-1);
    }
    if (duration <= 0) {
        return ToolResult::error(QStringLiteral("Sequence %1 is empty (duration 0 frames), so there is no frame to preview. Insert a clip first (bin_import + clip_insert), then retry.")
                                     .arg(QLatin1String("sequence:") + resolved.uuid.toString(QUuid::WithoutBraces)));
    }
    if (frame < 0 || frame >= duration) {
        QJsonObject detail;
        detail.insert(QStringLiteral("frame"), frame);
        detail.insert(QStringLiteral("duration_frames"), duration);
        detail.insert(QStringLiteral("valid_frame_min"), 0);
        detail.insert(QStringLiteral("valid_frame_max"), duration - 1);
        return ToolResult::error(QStringLiteral("frame %1 is outside the sequence: valid frames are 0..%2 (duration %3 frames at the project fps). Retry with a frame in that range, or omit frame to preview the playhead (currently %4).")
                                     .arg(frame)
                                     .arg(duration - 1)
                                     .arg(duration)
                                     .arg(playhead),
                                 detail);
    }

    // Native size from the project profile; never frameDuration() or
    // QFontMetrics here (headless lessons, Phase 4).
    QSize native = pCore->getCurrentFrameSize();
    if (native.width() <= 0 || native.height() <= 0) {
        const std::unique_ptr<ProfileModel> &profile = pCore->getCurrentProfile();
        if (profile) {
            native = QSize(profile->width(), profile->height());
        }
    }
    if (native.width() <= 0 || native.height() <= 0) {
        return ToolResult::error(QStringLiteral("Could not determine the project frame size from the profile. Check the project profile (project tool, action=info) and retry."));
    }

    // Target size: scale and/or max_width/max_height, aspect preserved,
    // never upscale past native, capped so base64 stays reasonable.
    const int kMaxDimension = 3840;
    double factor = 1.0;
    if (args.contains(QStringLiteral("scale"))) {
        factor = args.value(QStringLiteral("scale")).toDouble(1.0);
        if (!(factor > 0.0) || factor > 1.0) {
            return ToolResult::error(QStringLiteral("scale %1 is invalid: pass a number in (0, 1] (1 = native %2x%3, 0.5 = half size), or use max_width/max_height instead.")
                                         .arg(factor)
                                         .arg(native.width())
                                         .arg(native.height()));
        }
    }
    int targetWidth = std::max(2, int(std::lround(native.width() * factor)));
    int targetHeight = std::max(2, int(std::lround(native.height() * factor)));
    const int maxWidth = args.contains(QStringLiteral("max_width")) ? args.value(QStringLiteral("max_width")).toInt(0) : 0;
    const int maxHeight = args.contains(QStringLiteral("max_height")) ? args.value(QStringLiteral("max_height")).toInt(0) : 0;
    if ((args.contains(QStringLiteral("max_width")) && maxWidth < 2) || (args.contains(QStringLiteral("max_height")) && maxHeight < 2)) {
        return ToolResult::error(QStringLiteral("max_width/max_height must be at least 2 pixels (native frame is %1x%2). Omit them for native size, or pass e.g. max_width=960.")
                                     .arg(native.width())
                                     .arg(native.height()));
    }
    if (maxWidth > 0 && targetWidth > maxWidth) {
        targetHeight = std::max(2, int(std::lround(double(targetHeight) * maxWidth / targetWidth)));
        targetWidth = maxWidth;
    }
    if (maxHeight > 0 && targetHeight > maxHeight) {
        targetWidth = std::max(2, int(std::lround(double(targetWidth) * maxHeight / targetHeight)));
        targetHeight = maxHeight;
    }
    targetWidth = std::min(targetWidth, kMaxDimension);
    targetHeight = std::min(targetHeight, kMaxDimension);
    // Cap total pixels too: 3840x3840 PNG/base64 is ~4x a 4K frame.
    constexpr qint64 kMaxPixels = qint64(3840) * 2160;
    if (qint64(targetWidth) * targetHeight > kMaxPixels) {
        const double shrink = std::sqrt(double(kMaxPixels) / double(qint64(targetWidth) * targetHeight));
        targetWidth = std::max(2, int(targetWidth * shrink));
        targetHeight = std::max(2, int(targetHeight * shrink));
    }
    // MLT/swscale prefers even dimensions (MonitorProxy does the same);
    // round down at the cap instead of exceeding it.
    if (targetWidth % 2 == 1) {
        targetWidth += targetWidth < kMaxDimension ? 1 : -1;
    }
    if (targetHeight % 2 == 1) {
        targetHeight += targetHeight < kMaxDimension ? 1 : -1;
    }

    QString format = args.value(QStringLiteral("format")).toString(QStringLiteral("png")).trimmed().toLower();
    if (format == QLatin1String("jpg")) {
        format = QStringLiteral("jpeg");
    }
    if (format != QLatin1String("png") && format != QLatin1String("jpeg")) {
        return ToolResult::error(QStringLiteral("format '%1' is not supported: pass \"png\" (lossless, default) or \"jpeg\" (smaller, uses quality).").arg(format));
    }
    int quality = args.contains(QStringLiteral("quality")) ? args.value(QStringLiteral("quality")).toInt(85) : 85;
    if (quality < 1 || quality > 100) {
        return ToolResult::error(QStringLiteral("quality %1 is out of range: pass 1..100 for jpeg (default 85; ignored for png).").arg(quality));
    }

    const QString cacheKey = previewCacheKey(resolved.uuid, frame, targetWidth, targetHeight, native, format, quality);
    QJsonObject cached;
    if (previewCacheLookup(cacheKey, cached)) {
        cached.insert(QStringLiteral("cache_hit"), true);
        return ToolResult::ok(cached);
    }

    // Render via MLT: KThumb::getFrame seeks the producer, so restore
    // the playhead afterwards — preview must not move the human's cursor
    // or mark anything modified.
    // Ask MLT for the target size directly (width/height go to
    // mlt_frame_get_image, which scales in swscale during conversion).
    // The old call passed native size + displayWidth=targetWidth, and
    // KThumb::getFrame(frame,...) then does scaled(displayWidth, height)
    // with height still native: a 960x1080 intermediate for a 960x540
    // preview, followed by a second Qt SmoothTransformation scale here.
    // Direct sizing removes the full-height RGBA conversion and both
    // Qt scales; the mismatch fallback below covers MLT services that
    // ignore the requested size.
    QImage image = KThumb::getFrameRgb32(producer.get(), frame, targetWidth, targetHeight);
    producer->seek(playhead);
    if (image.isNull()) {
        return ToolResult::error(QStringLiteral("MLT returned no image for frame %1 (media offline or still loading?). Check qc_report/timeline_get for missing media, then retry; a black frame is returned as an image, this is a render failure.")
                                     .arg(frame));
    }
    if (image.width() != targetWidth || image.height() != targetHeight) {
        image = image.scaled(targetWidth, targetHeight, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    // getFrameRgb32 already dropped the (constant) alpha plane in the
    // same conversion that copied out of MLT's buffer; the scaled()
    // fallback above preserves Format_RGB32.

    QByteArray bytes;
    // Reserve a plausible encoded size up front: QBuffer otherwise
    // reallocates+copies the growing PNG several times per frame.
    bytes.reserve(format == QLatin1String("png") ? qsizetype(image.width()) * image.height() / 2 : qsizetype(image.width()) * image.height() / 8);
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    // Qt PNG "quality" is inverted vs jpeg: low = max zlib compression.
    // 10 (near-max compression) was the previous setting; interleaved
    // A/B on photographic frames (960x540..1920x1080) measured quality
    // 50 at 2-5.6x faster for +0.7..2.6% bytes. The base64 rides a local
    // MCP transport and vision cost is dimension-based, so encode time
    // on the GUI thread is the scarce resource, not the last percent.
    const bool saved = (format == QLatin1String("png")) ? image.save(&buffer, "PNG", 50) : image.save(&buffer, "JPEG", quality);
    buffer.close();
    if (!saved || bytes.isEmpty()) {
        return ToolResult::error(QStringLiteral("Encoding the preview frame as %1 failed. Retry with format=\"png\", or a smaller max_width.").arg(format));
    }

    QJsonObject result;
    result.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + resolved.uuid.toString(QUuid::WithoutBraces)));
    result.insert(QStringLiteral("frame"), frame);
    result.insert(QStringLiteral("duration_frames"), duration);
    result.insert(QStringLiteral("width"), image.width());
    result.insert(QStringLiteral("height"), image.height());
    result.insert(QStringLiteral("native_width"), native.width());
    result.insert(QStringLiteral("native_height"), native.height());
    result.insert(QStringLiteral("format"), format);
    result.insert(QStringLiteral("mime_type"), format == QLatin1String("png") ? QStringLiteral("image/png") : QStringLiteral("image/jpeg"));
    result.insert(QStringLiteral("byte_size"), int(bytes.size()));
    // Image payload: ToolResult has no non-text content channel yet, so
    // the base64 rides in structuredContent until the minimal extension
    // in REPORT.md lands (ToolResult::imageBase64 + toolCallResultJson
    // emitting {type:"image", data, mimeType}); then this field can be
    // dropped and only the MCP image content block remains.
    result.insert(QStringLiteral("image_base64"), QString::fromLatin1(bytes.toBase64()));
    result.insert(QStringLiteral("cache_hit"), false);
    previewCacheStore(cacheKey, result);
    return ToolResult::ok(result);
}

} // namespace

QString frameResourceUriTemplate()
{
    return QStringLiteral("kdenlive://frame/{sequence}/{frame}");
}

QJsonObject frameResourceTemplateDefinition()
{
    QJsonObject def;
    def.insert(QStringLiteral("uriTemplate"), frameResourceUriTemplate());
    def.insert(QStringLiteral("name"), QStringLiteral("frame"));
    def.insert(QStringLiteral("title"), QStringLiteral("Timeline frame image"));
    def.insert(QStringLiteral("description"),
               QStringLiteral("One rendered frame of a sequence as an image. {sequence} is a sequence UUID (see the sequences tool; \"active\" for the active sequence), "
                              "{frame} an integer timeline frame. Optional query: max_width, max_height, format=png|jpeg, quality. Read-only; same renderer as preview_frame."));
    def.insert(QStringLiteral("mimeType"), QStringLiteral("image/png"));
    return def;
}

bool isFrameResourceUri(const QString &uri)
{
    return uri.startsWith(QLatin1String("kdenlive://frame/"));
}

ToolResult readFrameResource(const QString &uri)
{
    const QString shape = QStringLiteral("kdenlive://frame/{sequence}/{frame} (e.g. kdenlive://frame/active/0 or kdenlive://frame/<sequence-uuid>/120, "
                                         "optional ?max_width=960&format=jpeg)");
    if (!isFrameResourceUri(uri)) {
        return ToolResult::error(QStringLiteral("Not a frame resource URI: %1. Expected %2.").arg(uri, shape));
    }
    QString rest = uri.mid(QStringLiteral("kdenlive://frame/").size());
    QString query;
    const int qmark = rest.indexOf(QLatin1Char('?'));
    if (qmark >= 0) {
        query = rest.mid(qmark + 1);
        rest = rest.left(qmark);
    }
    const QStringList parts = rest.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.size() != 2) {
        return ToolResult::error(QStringLiteral("Malformed frame resource URI: %1. Expected %2.").arg(uri, shape));
    }
    bool frameOk = false;
    const int frame = parts.at(1).toInt(&frameOk);
    if (!frameOk || frame < 0) {
        return ToolResult::error(QStringLiteral("Frame '%1' in %2 is not a non-negative integer timeline frame. Expected %3.").arg(parts.at(1), uri, shape));
    }
    QJsonObject args;
    args.insert(QStringLiteral("frame"), frame);
    if (parts.at(0) != QLatin1String("active")) {
        args.insert(QStringLiteral("sequence_id"), parts.at(0));
    }
    for (const QString &pair : query.split(QLatin1Char('&'), Qt::SkipEmptyParts)) {
        const int eq = pair.indexOf(QLatin1Char('='));
        if (eq <= 0) {
            return ToolResult::error(QStringLiteral("Malformed query '%1' in %2. Expected %3.").arg(pair, uri, shape));
        }
        const QString key = pair.left(eq);
        const QString value = pair.mid(eq + 1);
        if (key == QLatin1String("max_width") || key == QLatin1String("max_height") || key == QLatin1String("quality")) {
            bool ok = false;
            const int number = value.toInt(&ok);
            if (!ok) {
                return ToolResult::error(QStringLiteral("Query %1=%2 in %3 is not an integer. Expected %4.").arg(key, value, uri, shape));
            }
            args.insert(key, number);
        } else if (key == QLatin1String("format")) {
            args.insert(key, value);
        } else {
            return ToolResult::error(QStringLiteral("Unknown query key '%1' in %2. Supported: max_width, max_height, format, quality.").arg(key, uri));
        }
    }
    ToolResult rendered = previewFrame(args);
    if (rendered.isError) {
        return rendered; // already teaches valid range / sequence
    }
    QJsonObject content;
    content.insert(QStringLiteral("uri"), uri);
    content.insert(QStringLiteral("mimeType"), rendered.structured.value(QStringLiteral("mime_type")).toString(QStringLiteral("image/png")));
    content.insert(QStringLiteral("blob"), rendered.structured.value(QStringLiteral("image_base64")).toString());
    content.insert(QStringLiteral("sequence_id"), rendered.structured.value(QStringLiteral("sequence_id")));
    content.insert(QStringLiteral("frame"), rendered.structured.value(QStringLiteral("frame")));
    content.insert(QStringLiteral("duration_frames"), rendered.structured.value(QStringLiteral("duration_frames")));
    content.insert(QStringLiteral("width"), rendered.structured.value(QStringLiteral("width")));
    content.insert(QStringLiteral("height"), rendered.structured.value(QStringLiteral("height")));
    return ToolResult::ok(content);
}

void registerPreviewTools(ToolRegistry &registry)
{
    ToolDef def;
    def.name = QStringLiteral("preview_frame");
    def.title = QStringLiteral("Preview frame");
    def.description = QStringLiteral("Render one frame of a sequence through MLT and return it as an image (MCP image content; base64 also in structuredContent.image_base64 until the image channel lands). "
                                     "frame is an integer timeline frame (omit for the playhead); sequence_id omit for the active sequence. "
                                     "Size via scale (0,1] and/or max_width/max_height (aspect preserved, never upscaled past native). "
                                     "format png (default, lossless) or jpeg with quality 1..100. Read-only: works in read-only mode, restores the playhead, never modifies the project. "
                                     "Out-of-range frames are refused with the valid 0..duration-1 range. Identical requests at the same document revision are served from a small cache (cache_hit=true).");
    QJsonObject properties;
    properties.insert(QStringLiteral("frame"), intProp(QStringLiteral("Timeline frame to render (integer, 0-based). Omit to preview the current playhead position."), 0, 2000000000));
    properties.insert(QStringLiteral("sequence_id"), stringProp(QStringLiteral("Sequence to preview, as sequence:<uuid> (see the sequences tool). Omit for the active sequence.")));
    properties.insert(QStringLiteral("max_width"), intProp(QStringLiteral("Maximum image width in pixels (aspect preserved). Omit for native width."), 2, 3840));
    properties.insert(QStringLiteral("max_height"), intProp(QStringLiteral("Maximum image height in pixels (aspect preserved). Omit for native height."), 2, 3840));
    QJsonObject scale;
    scale.insert(QStringLiteral("type"), QStringLiteral("number"));
    scale.insert(QStringLiteral("description"), QStringLiteral("Scale factor in (0, 1]: 1 = native size, 0.5 = half. Combined with max_width/max_height if both given."));
    scale.insert(QStringLiteral("exclusiveMinimum"), 0);
    scale.insert(QStringLiteral("maximum"), 1);
    properties.insert(QStringLiteral("scale"), scale);
    QJsonObject format = stringProp(QStringLiteral("Image format: png (default, lossless) or jpeg (smaller)."));
    format.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("png"), QStringLiteral("jpeg")});
    properties.insert(QStringLiteral("format"), format);
    properties.insert(QStringLiteral("quality"), intProp(QStringLiteral("JPEG quality 1..100 (default 85; ignored for png)."), 1, 100));

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("additionalProperties"), false);
    def.inputSchema = schema;

    QJsonObject output;
    output.insert(QStringLiteral("type"), QStringLiteral("object"));
    output.insert(QStringLiteral("additionalProperties"), true);
    def.outputSchema = output;

    def.annotations.insert(QStringLiteral("readOnlyHint"), true);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), true);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) { return previewFrame(args); };
    registry.addTool(std::move(def));
}

} // namespace Mcp
