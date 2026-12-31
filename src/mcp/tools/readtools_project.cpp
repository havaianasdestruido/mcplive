/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/readtools_project.h"

#include "bin/abstractprojectitem.h"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "bin/projectsubclip.h"
#include "bin/sequenceclip.h"
#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "profiles/profilemodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>
#include <QUuid>
#include <QUrl>

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

QString uuidString(const QUuid &uuid)
{
    // QUuid::toString() wraps in braces; the wire format is bare lowercase.
    return uuid.toString(QUuid::WithoutBraces).toLower();
}

QString normalizeUuidString(QString value)
{
    value = value.trimmed();
    if (value.startsWith(QLatin1Char('{')) && value.endsWith(QLatin1Char('}'))) {
        value = value.mid(1, value.size() - 2);
    }
    return value.toLower();
}

// Strip a "kind:" prefix if present so callers may pass either the prefixed
// id we emitted or the bare uuid/bin id.
QString stripKindPrefix(const QString &id, const QString &kind)
{
    // No prefix QString allocation per call.
    if (id.size() > kind.size() && id.startsWith(kind) && id.at(kind.size()) == QLatin1Char(':')) {
        return id.mid(kind.size() + 1);
    }
    return id;
}

QJsonObject fpsObject(int num, int den)
{
    QJsonObject fps;
    fps.insert(QStringLiteral("num"), num);
    fps.insert(QStringLiteral("den"), den);
    return fps;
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

QJsonObject objectSchema(const QJsonObject &properties, const QStringList &required = {})
{
    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    if (!required.isEmpty()) {
        QJsonArray req;
        for (const QString &name : required) {
            req.append(name);
        }
        schema.insert(QStringLiteral("required"), req);
    }
    schema.insert(QStringLiteral("additionalProperties"), false);
    return schema;
}

QJsonObject stringProp(const QString &description, int maxLength = 0)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    if (maxLength > 0) {
        prop.insert(QStringLiteral("maxLength"), maxLength);
    }
    return prop;
}

QJsonObject enumProp(const QString &description, const QStringList &values)
{
    QJsonObject prop = stringProp(description);
    QJsonArray allowed;
    for (const QString &value : values) {
        allowed.append(value);
    }
    prop.insert(QStringLiteral("enum"), allowed);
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

KdenliveDoc *currentDoc()
{
    return pCore ? pCore->currentDoc() : nullptr;
}

ToolResult noProjectError(const QString &what)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("open"), false);
    return ToolResult::error(
        QStringLiteral("No project is open, so %1 cannot be read. Open a project first (pass a .kdenlive file to `kdenlive --mcp <project>`, or open one in the GUI) and retry.")
            .arg(what),
        structured);
}

// ---------------------------------------------------------------------------
// project
// ---------------------------------------------------------------------------

QJsonObject projectInfo(KdenliveDoc *doc)
{
    QJsonObject info;
    const QString docUuid = uuidString(doc->uuid());
    info.insert(QStringLiteral("open"), true);
    info.insert(QStringLiteral("id"), QString(QLatin1String("project:") + docUuid));
    info.insert(QStringLiteral("name"), doc->projectName());
    const QUrl url = doc->url();
    info.insert(QStringLiteral("path"), url.toLocalFile());
    info.insert(QStringLiteral("url"), url.toString());
    info.insert(QStringLiteral("modified"), doc->isModified());
    info.insert(QStringLiteral("document_version"), doc->getDocumentVersion());
    info.insert(QStringLiteral("width"), doc->width());
    info.insert(QStringLiteral("height"), doc->height());
    const std::pair<int, int> fps = pCore->getProjectFpsInfo();
    info.insert(QStringLiteral("fps"), fpsObject(fps.first, fps.second));
    info.insert(QStringLiteral("main_sequence_id"), QString(QLatin1String("sequence:") + docUuid));
    info.insert(QStringLiteral("active_sequence_id"),
                doc->activeUuid.isNull() ? QJsonValue() : QJsonValue(QString(QLatin1String("sequence:") + uuidString(doc->activeUuid))));
    info.insert(QStringLiteral("sequence_count"), int(doc->getTimelinesUuids().size()));
    info.insert(QStringLiteral("has_subtitles"), doc->hasSubtitles());
    return info;
}

QJsonObject projectSettings(KdenliveDoc *doc)
{
    QJsonObject settings;
    settings.insert(QStringLiteral("id"), QString(QLatin1String("project:") + uuidString(doc->uuid())));
    settings.insert(QStringLiteral("audio_channels"), doc->audioChannels());

    QJsonObject profile;
    const std::unique_ptr<ProfileModel> &model = pCore->getCurrentProfile();
    if (model) {
        profile.insert(QStringLiteral("path"), model->path());
        profile.insert(QStringLiteral("description"), model->description());
        profile.insert(QStringLiteral("width"), model->width());
        profile.insert(QStringLiteral("height"), model->height());
        profile.insert(QStringLiteral("fps"), fpsObject(model->frame_rate_num(), model->frame_rate_den()));
        profile.insert(QStringLiteral("progressive"), model->progressive());
        QJsonObject sar;
        sar.insert(QStringLiteral("num"), model->sample_aspect_num());
        sar.insert(QStringLiteral("den"), model->sample_aspect_den());
        profile.insert(QStringLiteral("sample_aspect_ratio"), sar);
        QJsonObject dar;
        dar.insert(QStringLiteral("num"), model->display_aspect_num());
        dar.insert(QStringLiteral("den"), model->display_aspect_den());
        profile.insert(QStringLiteral("display_aspect_ratio"), dar);
        profile.insert(QStringLiteral("colorspace"), model->colorspace());
    }
    settings.insert(QStringLiteral("profile"), profile);

    // Curated document properties. Deliberately NOT doc->documentProperties():
    // that getter rewrites the property map (version/session/profile) and
    // touches the media browser, so it is not a pure read.
    QJsonObject properties;
    static const QStringList keys = {QStringLiteral("profile"),
                                     QStringLiteral("enableproxy"),
                                     QStringLiteral("proxyextension"),
                                     QStringLiteral("generateproxy"),
                                     QStringLiteral("enableexternalproxy"),
                                     QStringLiteral("externalproxyparams"),
                                     QStringLiteral("previewextension"),
                                     QStringLiteral("enableTimelineZone"),
                                     QStringLiteral("storagefolder")};
    for (const QString &key : keys) {
        if (doc->hasDocumentProperty(key)) {
            properties.insert(key, doc->getDocumentProperty(key));
        }
    }
    settings.insert(QStringLiteral("properties"), properties);
    return settings;
}

ToolResult projectTool(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString(QStringLiteral("info"));
    KdenliveDoc *doc = currentDoc();
    if (!doc) {
        if (action == QLatin1String("info")) {
            // Info is a state query: "nothing open" is a valid answer
            // (also what the mcplive://project/info resource returns).
            QJsonObject info;
            info.insert(QStringLiteral("open"), false);
            info.insert(QStringLiteral("hint"),
                        QStringLiteral("No project is open. Pass a .kdenlive file to `kdenlive --mcp <project>` or open one in the GUI."));
            return ToolResult::ok(info);
        }
        return noProjectError(QStringLiteral("project settings"));
    }
    if (action == QLatin1String("info")) {
        return ToolResult::ok(projectInfo(doc));
    }
    if (action == QLatin1String("settings")) {
        return ToolResult::ok(projectSettings(doc));
    }
    return ToolResult::error(QStringLiteral("Unknown project action '%1'. Use action \"info\" or \"settings\".").arg(action));
}

// ---------------------------------------------------------------------------
// sequences
// ---------------------------------------------------------------------------

QString sequenceName(const std::shared_ptr<TimelineItemModel> &model)
{
    if (model && model->tractor()) {
        // Same source KdenliveDoc::getSequenceNames() uses.
        const char *rawName = model->tractor()->get("kdenlive:clipname");
        const QString name = rawName ? QString::fromUtf8(rawName) : QString();
        if (!name.isEmpty()) {
            return name;
        }
    }
    return QString();
}

QJsonObject sequenceObject(KdenliveDoc *doc, const QUuid &uuid, bool detailed)
{
    QJsonObject seq;
    const QString uuidStr = uuidString(uuid);
    seq.insert(QStringLiteral("id"), QString(QLatin1String("sequence:") + uuidStr));
    seq.insert(QStringLiteral("uuid"), uuidStr);
    seq.insert(QStringLiteral("active"), uuid == doc->activeUuid);
    seq.insert(QStringLiteral("main"), uuid == doc->uuid());

    // allowEmpty=true: the default asserts on unknown uuids; we only ever
    // pass uuids from getTimelinesUuids(), but a null model must stay a
    // readable state, not a crash.
    const std::shared_ptr<TimelineItemModel> model = doc->getTimeline(uuid, true);
    seq.insert(QStringLiteral("loaded"), model != nullptr);
    if (model) {
        seq.insert(QStringLiteral("name"), sequenceName(model));
        seq.insert(QStringLiteral("duration_frames"), model->duration());
        const QPair<int, int> avTracks = model->getAVtracksCount();
        seq.insert(QStringLiteral("video_tracks"), avTracks.first);
        seq.insert(QStringLiteral("audio_tracks"), avTracks.second);
        seq.insert(QStringLiteral("clip_count"), model->getClipsCount());
        seq.insert(QStringLiteral("composition_count"), model->getCompositionsCount());
    }
    if (detailed) {
        const QPoint zone = doc->zone(uuid);
        QJsonObject zoneObject;
        zoneObject.insert(QStringLiteral("in_frames"), zone.x());
        zoneObject.insert(QStringLiteral("out_frames"), zone.y());
        seq.insert(QStringLiteral("zone"), zoneObject);
        const QPair<int, int> targets = doc->targetTracks(uuid);
        QJsonObject targetObject;
        targetObject.insert(QStringLiteral("video_track"), targets.first);
        targetObject.insert(QStringLiteral("audio_track"), targets.second);
        seq.insert(QStringLiteral("target_tracks"), targetObject);
        const std::pair<int, int> fps = pCore->getProjectFpsInfo();
        seq.insert(QStringLiteral("fps"), fpsObject(fps.first, fps.second));
        seq.insert(QStringLiteral("width"), doc->width());
        seq.insert(QStringLiteral("height"), doc->height());
    }
    return seq;
}

QJsonObject sequencesList(KdenliveDoc *doc, int limit = 1000, int offset = 0)
{
    // Deterministic order: main sequence first, then by uuid. The underlying
    // QMap iteration order is not a contract clients should rely on.
    // Decorate-sort-undecorate: uuidString() allocates twice per call and
    // must not run inside the comparator O(n log n) times.
    const QUuid mainUuid = doc->uuid();
    std::vector<std::pair<QString, QUuid>> decorated;
    const QList<QUuid> uuids = doc->getTimelinesUuids();
    decorated.reserve(size_t(uuids.size()));
    for (const QUuid &uuid : uuids) {
        decorated.emplace_back(uuidString(uuid), uuid);
    }
    std::sort(decorated.begin(), decorated.end(), [mainUuid](const auto &a, const auto &b) {
        if ((a.second == mainUuid) != (b.second == mainUuid)) {
            return a.second == mainUuid;
        }
        return a.first < b.first;
    });
    // Serialize only the requested page: a project with thousands of
    // sequences used to build (and ship) every sequenceObject per call,
    // including via the mcplive://sequences resource.
    const int total = int(decorated.size());
    const int begin = std::clamp(offset, 0, total);
    const int end = std::min(begin + std::clamp(limit, 1, 1000), total);
    QJsonArray sequences;
    for (int i = begin; i < end; ++i) {
        sequences.append(sequenceObject(doc, decorated[size_t(i)].second, false));
    }
    QJsonObject result;
    result.insert(QStringLiteral("sequences"), sequences);
    result.insert(QStringLiteral("count"), int(sequences.size()));
    result.insert(QStringLiteral("total"), total);
    result.insert(QStringLiteral("next_cursor"), end < total ? QJsonValue(QString::number(end)) : QJsonValue());
    result.insert(QStringLiteral("active_sequence_id"),
                  doc->activeUuid.isNull() ? QJsonValue() : QJsonValue(QString(QLatin1String("sequence:") + uuidString(doc->activeUuid))));
    return result;
}

ToolResult sequencesTool(const QJsonObject &args)
{
    KdenliveDoc *doc = currentDoc();
    if (!doc) {
        return noProjectError(QStringLiteral("sequences"));
    }
    const QString action = args.value(QStringLiteral("action")).toString(QStringLiteral("list"));
    if (action == QLatin1String("list")) {
        int offset = 0;
        const QString cursor = args.value(QStringLiteral("cursor")).toString().trimmed();
        if (!cursor.isEmpty()) {
            bool ok = false;
            offset = cursor.toInt(&ok);
            if (!ok || offset < 0 || cursor.size() > 10) {
                return ToolResult::error(QStringLiteral("Invalid sequences cursor. Pass the \"next_cursor\" value from a previous "
                                                        "sequences response unchanged, or omit \"cursor\" for the first page."));
            }
        }
        return ToolResult::ok(sequencesList(doc, args.value(QStringLiteral("limit")).toInt(1000), offset));
    }
    if (action == QLatin1String("get")) {
        const QString rawId = args.value(QStringLiteral("id")).toString();
        if (rawId.isEmpty()) {
            return ToolResult::error(
                QStringLiteral("sequences action \"get\" needs an \"id\" (e.g. \"sequence:<uuid>\" from action \"list\"). Call action \"list\" first to discover sequence ids."));
        }
        const QUuid uuid(stripKindPrefix(rawId, QStringLiteral("sequence")));
        if (uuid.isNull() || !doc->getTimelinesUuids().contains(uuid)) {
            return ToolResult::error(
                QStringLiteral("No sequence with id '%1' exists in the open project. Call sequences action \"list\" to get current ids; ids from another project or session do not carry over.")
                    .arg(rawId));
        }
        return ToolResult::ok(sequenceObject(doc, uuid, true));
    }
    return ToolResult::error(QStringLiteral("Unknown sequences action '%1'. Use action \"list\" or \"get\".").arg(action));
}

// ---------------------------------------------------------------------------
// bin_list
// ---------------------------------------------------------------------------

QString clipTypeName(ClipType::ProducerType type)
{
    switch (type) {
    case ClipType::Audio:
        return QStringLiteral("audio");
    case ClipType::Video:
        return QStringLiteral("video");
    case ClipType::AV:
        return QStringLiteral("av");
    case ClipType::Color:
        return QStringLiteral("color");
    case ClipType::Image:
        return QStringLiteral("image");
    case ClipType::Text:
        return QStringLiteral("text");
    case ClipType::SlideShow:
        return QStringLiteral("slideshow");
    case ClipType::Virtual:
        return QStringLiteral("virtual");
    case ClipType::Playlist:
        return QStringLiteral("playlist");
    case ClipType::WebVfx:
        return QStringLiteral("webvfx");
    case ClipType::TextTemplate:
        return QStringLiteral("text_template");
    case ClipType::QText:
        return QStringLiteral("qtext");
    case ClipType::Composition:
        return QStringLiteral("composition");
    case ClipType::Track:
        return QStringLiteral("track");
    case ClipType::Unknown:
    default:
        return QStringLiteral("unknown");
    }
}

QString clipStatusName(FileStatus::ClipStatus status)
{
    switch (status) {
    case FileStatus::StatusReady:
        return QStringLiteral("ready");
    case FileStatus::StatusProxy:
        return QStringLiteral("proxy");
    case FileStatus::StatusMissing:
        return QStringLiteral("missing");
    case FileStatus::StatusWaiting:
        return QStringLiteral("waiting");
    case FileStatus::StatusDeleting:
        return QStringLiteral("deleting");
    case FileStatus::StatusProxyOnly:
        return QStringLiteral("proxy_only");
    default:
        return QStringLiteral("unknown");
    }
}

// Lightweight bin entry: filtering/pagination run over these, and the
// full JSON object is built only for the delivered page. Building a
// QJsonObject (description/tags/url/...) for every item in a giant bin
// and discarding all but <=500 was the dominant bin_list cost.
struct BinEntry {
    std::shared_ptr<AbstractProjectItem> item;
    // folder | clip | subclip | sequence; empty until binKind() resolves
    // it (a05: resolving "sequence" costs a dynamic_cast per item, and
    // most bin_list calls filter on neither clip nor sequence).
    QString kind;
    QString name;
    QString path;
    QString sessionId;
    // Ancestor folder session ids: subtree membership by identity, not
    // by path prefix (a folder/clip name containing '/' used to make
    // the prefix test match unrelated entries).
    QStringList ancestorFolderIds;
};

constexpr int kMaxBinDepth = 64;
constexpr std::size_t kMaxBinEntries = 200000;

void collectBinEntries(const std::shared_ptr<AbstractProjectItem> &item, const QString &parentPath,
                       const QStringList &ancestorFolderIds, int depth, std::vector<BinEntry> &out, bool &truncated)
{
    if (depth > kMaxBinDepth) {
        truncated = true; // pathological nesting must not overflow the stack
        return;
    }
    const int rows = item->childCount();
    for (int row = 0; row < rows; ++row) {
        if (out.size() >= kMaxBinEntries) {
            truncated = true;
            return;
        }
        const std::shared_ptr<AbstractProjectItem> child = std::dynamic_pointer_cast<AbstractProjectItem>(item->child(row));
        if (!child) {
            continue;
        }
        const QString name = child->name();
        const QString path = parentPath.isEmpty() ? name : parentPath + QLatin1Char('/') + name;
        // a05 rejected hunk, adapted: collect refs only. Kind (RTTI for
        // sequence) and url are resolved lazily by the filter/serializer,
        // not for every entry up front.
        const bool isFolder = child->itemType() == AbstractProjectItem::FolderItem;
        out.push_back({child, isFolder ? QStringLiteral("folder") : QString(), name, path, child->clipId(), ancestorFolderIds});
        if (child->childCount() > 0) {
            QStringList childAncestors = ancestorFolderIds;
            if (isFolder) {
                childAncestors.append(child->clipId());
            }
            collectBinEntries(child, path, childAncestors, depth + 1, out, truncated);
        }
    }
}

// Wire kind of a bin item. SequenceClip shares ClipItem with plain
// clips, so "sequence" needs the dynamic cast; callers that do not
// filter on clip-vs-sequence pass resolveSequence=false and pay no
// RTTI per item. Definitive results are cached in the entry.
QString binKind(BinEntry &entry, bool resolveSequence)
{
    if (!entry.kind.isEmpty()) {
        return entry.kind;
    }
    switch (entry.item->itemType()) {
    case AbstractProjectItem::FolderItem:
        entry.kind = QStringLiteral("folder");
        break;
    case AbstractProjectItem::ClipItem:
        if (!resolveSequence) {
            return QStringLiteral("clip"); // tentative, not cached
        }
        entry.kind = std::dynamic_pointer_cast<SequenceClip>(entry.item) ? QStringLiteral("sequence") : QStringLiteral("clip");
        break;
    default:
        entry.kind = QStringLiteral("subclip");
        break;
    }
    return entry.kind;
}

// Source url for the query filter, fetched only when a query is
// present and the name already missed.
QString binUrl(const BinEntry &entry)
{
    if (const std::shared_ptr<ProjectClip> clip = std::dynamic_pointer_cast<ProjectClip>(entry.item)) {
        return clip->hasUrl() ? clip->url() : QString();
    }
    if (const std::shared_ptr<ProjectSubClip> subClip = std::dynamic_pointer_cast<ProjectSubClip>(entry.item)) {
        if (const std::shared_ptr<ProjectClip> master = subClip->getMasterClip(); master && master->hasUrl()) {
            return master->url();
        }
    }
    return QString();
}

QJsonObject buildBinEntryJson(BinEntry &binEntry)
{
    const QString kind = binKind(binEntry, true);
    const std::shared_ptr<AbstractProjectItem> &child = binEntry.item;
    const QString &name = binEntry.name;
    const QString &path = binEntry.path;
    const int childCount = child->childCount();
    QJsonObject entry;
    entry.insert(QStringLiteral("name"), name);
    entry.insert(QStringLiteral("path"), path);
    entry.insert(QStringLiteral("bin_session_id"), child->clipId());
    const QString description = child->description();
    if (!description.isEmpty()) {
        entry.insert(QStringLiteral("description"), description);
    }

    if (child->itemType() == AbstractProjectItem::FolderItem) {

        // Folders have no persistent uuid; their bin id is the handle.
        entry.insert(QStringLiteral("id"), QString(QLatin1String("folder:") + child->clipId()));
        entry.insert(QStringLiteral("child_count"), childCount);
    } else {
        const std::shared_ptr<ProjectClip> clip = std::dynamic_pointer_cast<ProjectClip>(child);
        const bool isSequence = kind == QLatin1String("sequence");
        if (clip) {
            const QString controlUuid = normalizeUuidString(clip->getControlUuid());
            // bin:<uuid> is the persistent identity (kdenlive:control_uuid);
            // fall back to the session bin id if a clip somehow lacks one.
            entry.insert(QStringLiteral("id"),
                         QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? child->clipId() : controlUuid)));
            if (!controlUuid.isEmpty()) {
                entry.insert(QStringLiteral("uuid"), controlUuid);
            }
            if (isSequence && !controlUuid.isEmpty()) {
                entry.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + controlUuid));
            }
            entry.insert(QStringLiteral("clip_type"), clipTypeName(clip->clipType()));
            entry.insert(QStringLiteral("status"), clipStatusName(clip->clipStatus()));
            entry.insert(QStringLiteral("duration_frames"), qint64(clip->frameDuration()));
            const QSize frameSize = clip->frameSize();
            if (frameSize.isValid() && !frameSize.isEmpty()) {
                entry.insert(QStringLiteral("width"), frameSize.width());
                entry.insert(QStringLiteral("height"), frameSize.height());
            }
            const std::pair<int, int> fps = clip->fpsInfo();
            if (fps.first > 0 && fps.second > 0) {
                entry.insert(QStringLiteral("fps"), fpsObject(fps.first, fps.second));
            }
            if (clip->hasUrl()) {
                entry.insert(QStringLiteral("url"), clip->url());
            }
            entry.insert(QStringLiteral("usage_count"), qint64(clip->refCount()));
            if (clip->rating() > 0) {
                entry.insert(QStringLiteral("rating"), qint64(clip->rating()));
            }
            const QString tags = clip->tags();
            if (!tags.isEmpty()) {
                entry.insert(QStringLiteral("tags"), tags);
            }
            const QPoint zone = clip->zone();
            if (kind == QLatin1String("subclip")) {
                QJsonObject zoneObject;
                zoneObject.insert(QStringLiteral("in_frames"), zone.x());
                zoneObject.insert(QStringLiteral("out_frames"), zone.y());
                entry.insert(QStringLiteral("zone"), zoneObject);
            }
        } else if (const std::shared_ptr<ProjectSubClip> subClip = std::dynamic_pointer_cast<ProjectSubClip>(child)) {
            // Subclips are not ProjectClips and have no control uuid of
            // their own; identity is parent clip + zone.
            entry.insert(QStringLiteral("id"), QString(QLatin1String("bin:") + child->clipId()));
            entry.insert(QStringLiteral("clip_type"), clipTypeName(subClip->clipType()));
            entry.insert(QStringLiteral("status"), clipStatusName(subClip->clipStatus()));
            const QPoint zone = subClip->zone();
            QJsonObject zoneObject;
            zoneObject.insert(QStringLiteral("in_frames"), zone.x());
            zoneObject.insert(QStringLiteral("out_frames"), zone.y());
            entry.insert(QStringLiteral("zone"), zoneObject);
            entry.insert(QStringLiteral("duration_frames"), qint64(std::max(0, zone.y() - zone.x() + 1)));
            if (const std::shared_ptr<ProjectClip> master = subClip->getMasterClip()) {
                const QString masterUuid = normalizeUuidString(master->getControlUuid());
                if (!masterUuid.isEmpty()) {
                    entry.insert(QStringLiteral("parent_id"), QString(QLatin1String("bin:") + masterUuid));
                }
                if (master->hasUrl()) {
                    entry.insert(QStringLiteral("url"), master->url());
                }
            }
        } else {
            entry.insert(QStringLiteral("id"), QString(QLatin1String("bin:") + child->clipId()));
        }
    }
    entry.insert(QStringLiteral("kind"), kind);
    return entry;
}

QString encodeCursor(int offset)
{
    return QString::fromLatin1(QByteArray::number(offset).toBase64());
}

bool decodeCursor(const QString &cursor, int &offset)
{
    if (cursor.isEmpty()) {
        offset = 0;
        return true;
    }
    if (cursor.size() > 32) {
        return false;
    }
    const QByteArray decoded = QByteArray::fromBase64(cursor.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    // Strict digits: fromBase64 without Abort + toInt used to accept
    // whitespace/sign-padded fabrications.
    if (decoded.isEmpty() || decoded.size() > 10) {
        return false;
    }
    for (const char c : decoded) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    bool ok = false;
    offset = decoded.toInt(&ok);
    return ok && offset >= 0;
}

ToolResult binListTool(const QJsonObject &args)
{
    KdenliveDoc *doc = currentDoc();
    if (!doc) {
        return noProjectError(QStringLiteral("the project bin"));
    }
    const std::shared_ptr<ProjectItemModel> model = pCore->projectItemModel();
    const std::shared_ptr<ProjectFolder> root = model ? model->getRootFolder() : nullptr;
    if (!root) {
        return ToolResult::error(QStringLiteral("The project bin model is not available yet. Wait for the project to finish loading and retry bin_list."));
    }

    int offset = 0;
    if (!decodeCursor(args.value(QStringLiteral("cursor")).toString(), offset)) {
        return ToolResult::error(
            QStringLiteral("Invalid bin_list cursor. Pass the opaque \"next_cursor\" value from a previous bin_list response unchanged, or omit \"cursor\" to start from the beginning."));
    }
    int limit = args.value(QStringLiteral("limit")).toInt(100);
    limit = std::clamp(limit, 1, 500);
    const QString typeFilter = args.value(QStringLiteral("type")).toString(QStringLiteral("all"));
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    const QString folderId = stripKindPrefix(args.value(QStringLiteral("folder_id")).toString(), QStringLiteral("folder"));

    std::vector<BinEntry> entries;
    bool truncated = false;
    collectBinEntries(root, QString(), QStringList(), 0, entries, truncated);

    // Resolve folder_id against the UNFILTERED list first (a type/query
    // filter may hide the folder entry itself, as before).
    if (!folderId.isEmpty()) {
        bool found = false;
        for (const BinEntry &entry : entries) {
            if (entry.item->itemType() == AbstractProjectItem::FolderItem && entry.sessionId == folderId) {
                found = true;
                break;
            }
        }
        if (!found) {
            return ToolResult::error(
                QStringLiteral("No bin folder with id 'folder:%1' exists. Call bin_list with type \"folder\" to discover folder ids.").arg(folderId.left(128)));
        }
    }

    // One filtering pass over light refs; count every match (exact
    // total) but serialize only [offset, offset+limit). No filtered
    // intermediate vector (a05).
    const bool resolveSequence = typeFilter == QLatin1String("clip") || typeFilter == QLatin1String("sequence");
    QJsonArray items;
    int total = 0;
    for (BinEntry &entry : entries) {
        if (typeFilter != QLatin1String("all") && binKind(entry, resolveSequence) != typeFilter) {
            continue;
        }
        if (!folderId.isEmpty() && entry.sessionId != folderId && !entry.ancestorFolderIds.contains(folderId)) {
            continue;
        }
        if (!query.isEmpty() && !entry.name.contains(query, Qt::CaseInsensitive) && !binUrl(entry).contains(query, Qt::CaseInsensitive)) {
            continue;
        }
        if (total >= offset && total - offset < limit) {
            items.append(buildBinEntryJson(entry));
        }
        ++total;
    }
    const int end = std::min(offset, total) + int(items.size());
    QJsonObject result;
    result.insert(QStringLiteral("items"), items);
    result.insert(QStringLiteral("count"), int(items.size()));
    result.insert(QStringLiteral("total"), total);
    result.insert(QStringLiteral("next_cursor"), end < total ? QJsonValue(encodeCursor(end)) : QJsonValue());
    if (truncated) {
        result.insert(QStringLiteral("truncated"), true);
        result.insert(QStringLiteral("truncation_note"),
                      QStringLiteral("Bin scan stopped at the depth/entry safety cap; narrow the listing with folder_id, type or query."));
    }
    return ToolResult::ok(result);
}

} // namespace

ToolResult projectReadTool(const QJsonObject &args)
{
    return projectTool(args);
}

void registerProjectReadTools(ToolRegistry &registry)
{
    {
        ToolDef def;
        def.name = QStringLiteral("project");
        def.title = QStringLiteral("Project info and settings");
        def.description = QStringLiteral(
            "Read information about the open project. action \"info\": name, path, modified flag, profile size/fps, "
            "main/active sequence ids and sequence count. action \"settings\": profile details (resolution, fps as "
            "rational, aspect ratios, colorspace), audio channels and curated document properties (proxy/preview). "
            "Read-only. Fails with an actionable error when no project is open.");
        QJsonObject properties;
        properties.insert(QStringLiteral("action"),
                          enumProp(QStringLiteral("What to read: \"info\" (default) or \"settings\"."),
                                   {QStringLiteral("info"), QStringLiteral("settings")}));
        def.inputSchema = objectSchema(properties);
        def.annotations = readOnlyAnnotations();
        def.handler = [](const QJsonObject &args) { return projectTool(args); };
        registry.addTool(std::move(def));
    }
    {
        ToolDef def;
        def.name = QStringLiteral("sequences");
        def.title = QStringLiteral("List or inspect sequences");
        def.description = QStringLiteral(
            "action \"list\" (default): all sequences in the open project with id (sequence:<uuid>), name, "
            "active/main flags, duration in frames, video/audio track counts and clip/composition counts. "
            "action \"get\" with \"id\": one sequence in detail, adding zone and target tracks (frames) plus "
            "project fps (rational) and size. Read-only; durations are frames, never seconds.");
        QJsonObject properties;
        properties.insert(QStringLiteral("action"),
                          enumProp(QStringLiteral("What to do: \"list\" (default) or \"get\"."),
                                   {QStringLiteral("list"), QStringLiteral("get")}));
        properties.insert(QStringLiteral("id"),
                          stringProp(QStringLiteral("Sequence id for action \"get\", e.g. \"sequence:<uuid>\" as returned by action \"list\" (bare uuid also accepted)."), 256));
        properties.insert(QStringLiteral("limit"), intProp(QStringLiteral("Maximum sequences to return for action \"list\" (default 1000, max 1000)."), 1, 1000));
        properties.insert(QStringLiteral("cursor"),
                          stringProp(QStringLiteral("Opaque pagination cursor for action \"list\": pass \"next_cursor\" from the previous response unchanged."), 64));
        def.inputSchema = objectSchema(properties);
        def.annotations = readOnlyAnnotations();
        def.handler = [](const QJsonObject &args) { return sequencesTool(args); };
        registry.addTool(std::move(def));
    }
    {
        ToolDef def;
        def.name = QStringLiteral("bin_list");
        def.title = QStringLiteral("List project bin items");
        def.description = QStringLiteral(
            "List project bin contents (folders, clips, subclips and sequences) in tree order, paginated with "
            "limit/cursor. Each clip carries a persistent id bin:<uuid> (kdenlive:control_uuid), name, folder "
            "path, clip_type, status, duration_frames, size/fps when known, source url and timeline usage count. "
            "Optional filters: type, query (name/url substring), folder_id (folder:<id> subtree). Read-only.");
        QJsonObject properties;
        properties.insert(QStringLiteral("limit"), intProp(QStringLiteral("Maximum items to return (default 100, max 500)."), 1, 500));
        properties.insert(QStringLiteral("cursor"),
                          stringProp(QStringLiteral("Opaque pagination cursor: pass \"next_cursor\" from the previous response unchanged. Omit for the first page."), 64));
        properties.insert(QStringLiteral("type"),
                          enumProp(QStringLiteral("Only return this kind of item (default \"all\")."),
                                   {QStringLiteral("all"), QStringLiteral("folder"), QStringLiteral("clip"), QStringLiteral("subclip"),
                                    QStringLiteral("sequence")}));
        properties.insert(QStringLiteral("query"), stringProp(QStringLiteral("Case-insensitive substring matched against item name and source url."), 512));
        properties.insert(QStringLiteral("folder_id"),
                          stringProp(QStringLiteral("Restrict to the subtree of this folder, e.g. \"folder:<id>\" as returned by bin_list type \"folder\"."), 256));
        def.inputSchema = objectSchema(properties);
        def.annotations = readOnlyAnnotations();
        def.handler = [](const QJsonObject &args) { return binListTool(args); };
        registry.addTool(std::move(def));
    }
    {
        ResourceDef def;
        def.uri = QStringLiteral("mcplive://project/info");
        def.name = QStringLiteral("project-info");
        def.title = QStringLiteral("Open project info");
        def.description = QStringLiteral("Same payload as the project tool with action \"info\": open project name, path, modified flag, size/fps and sequence ids.");
        def.mimeType = QStringLiteral("application/json");
        def.read = []() { return projectTool(QJsonObject{{QStringLiteral("action"), QStringLiteral("info")}}); };
        registry.addResource(std::move(def));
    }
    {
        ResourceDef def;
        def.uri = QStringLiteral("mcplive://sequences");
        def.name = QStringLiteral("sequences");
        def.title = QStringLiteral("Project sequences");
        def.description = QStringLiteral("Same payload as the sequences tool with action \"list\": every sequence with id, name, duration in frames and track/clip counts.");
        def.mimeType = QStringLiteral("application/json");
        def.read = []() { return sequencesTool(QJsonObject{{QStringLiteral("action"), QStringLiteral("list")}}); };
        registry.addResource(std::move(def));
    }
}

} // namespace Mcp
