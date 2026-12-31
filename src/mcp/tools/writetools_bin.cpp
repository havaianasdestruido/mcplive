/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/writetools_bin.h"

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
#include "mcp/permissions.h"
#include "mcp/transaction.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"
#include "undohelper.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QSet>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// ---------------------------------------------------------------------------
// Small helpers (mirrors readtools_project.cpp conventions)
// ---------------------------------------------------------------------------

QString uuidString(const QUuid &uuid)
{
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

QString stripKindPrefix(const QString &id, const QString &kind)
{
    const QString prefix = kind + QLatin1Char(':');
    if (id.startsWith(prefix)) {
        return id.mid(prefix.size());
    }
    return id;
}

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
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

QJsonObject boolProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject writeAnnotations(bool destructive)
{
    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false);
    annotations.insert(QStringLiteral("destructiveHint"), destructive);
    annotations.insert(QStringLiteral("idempotentHint"), false);
    annotations.insert(QStringLiteral("openWorldHint"), false);
    return annotations;
}

KdenliveDoc *currentDoc()
{
    return pCore ? pCore->currentDoc() : nullptr;
}

ToolResult noProjectError(const QString &what)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("open"), false);
    structured.insert(QStringLiteral("code"), QStringLiteral("no_project"));
    return ToolResult::error(
        QStringLiteral("No project is open, so %1 cannot run. Open a project first (pass a .kdenlive file to `kdenlive --mcp <project>`, or use the project tool) and retry.")
            .arg(what),
        structured);
}

ToolResult codedError(const QString &code, const QString &message)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, structured);
}

// Confirmation gate for destructive actions. Returns true (and fills
// `result`) when the call must stop: either it is a dry run describing
// the deletion, or no confirm_token was supplied and we issue one.
bool confirmationGate(const QString &tool, const QJsonObject &args, bool dryRun, const QJsonObject &summary, ToolResult &result)
{
    if (!args.value(QStringLiteral("confirm_token")).toString().isEmpty() && !dryRun) {
        return false; // token supplied: framework validates it, proceed
    }
    QJsonObject out = summary;
    out.insert(QStringLiteral("confirmation_required"), true);
    out.insert(QStringLiteral("confirm_token"), issueBoundConfirmToken(tool, args, summary));
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Nothing was changed. Repeat the exact same call with this confirm_token to perform the deletion."));
    result = ToolResult::ok(out);
    return true;
}

// ---------------------------------------------------------------------------
// Sequence helpers
// ---------------------------------------------------------------------------

QString sequenceName(KdenliveDoc *doc, const QUuid &uuid)
{
    const std::shared_ptr<TimelineItemModel> model = doc->getTimeline(uuid, true);
    if (model && model->tractor()) {
        const char *rawName = model->tractor()->get("kdenlive:clipname");
        const QString name = rawName ? QString::fromUtf8(rawName) : QString();
        if (!name.isEmpty()) {
            return name;
        }
    }
    if (auto clip = pCore->projectItemModel()->getSequenceClip(uuid)) {
        return clip->name();
    }
    return QString();
}

QJsonObject sequenceObject(KdenliveDoc *doc, const QUuid &uuid, bool detailed)
{
    QJsonObject seq;
    seq.insert(QStringLiteral("id"), QString(QLatin1String("sequence:") + uuidString(uuid)));
    seq.insert(QStringLiteral("uuid"), uuidString(uuid));
    seq.insert(QStringLiteral("name"), sequenceName(doc, uuid));
    seq.insert(QStringLiteral("active"), uuid == doc->activeUuid);
    seq.insert(QStringLiteral("main"), uuid == doc->uuid());
    const std::shared_ptr<TimelineItemModel> model = doc->getTimeline(uuid, true);
    seq.insert(QStringLiteral("loaded"), model != nullptr);
    if (model) {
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
        const std::pair<int, int> fps = pCore->getProjectFpsInfo();
        QJsonObject fpsObject;
        fpsObject.insert(QStringLiteral("num"), fps.first);
        fpsObject.insert(QStringLiteral("den"), fps.second);
        seq.insert(QStringLiteral("fps"), fpsObject);
        seq.insert(QStringLiteral("width"), doc->width());
        seq.insert(QStringLiteral("height"), doc->height());
    }
    return seq;
}

// Resolve a sequence id argument ("sequence:<uuid>", bare uuid, or a
// persistent id known to the IdRegistry) to a uuid present in the doc.
bool resolveSequence(KdenliveDoc *doc, const QString &rawId, QUuid &uuid)
{
    if (const auto resolved = resolveId(rawId); resolved && resolved->kind == QLatin1String("sequence") && !resolved->uuid.isEmpty()) {
        uuid = QUuid(resolved->uuid);
    } else {
        uuid = QUuid(stripKindPrefix(rawId, QStringLiteral("sequence")));
    }
    return !uuid.isNull() && doc->getTimelinesUuids().contains(uuid);
}

ToolResult sequenceNotFound(const QString &rawId)
{
    return codedError(QStringLiteral("stale_id"),
                      QStringLiteral("No sequence with id '%1' exists in the open project. Call sequences action \"list\" to get current ids; ids from another project do not carry over.")
                          .arg(rawId));
}

QString uniqueSequenceName(KdenliveDoc *doc, const QString &wanted)
{
    const QStringList existing = doc->getSequenceNames();
    if (!wanted.isEmpty() && !existing.contains(wanted)) {
        return wanted;
    }
    const QString base = wanted.isEmpty() ? QStringLiteral("Sequence") : wanted;
    for (int n = 2;; ++n) {
        const QString candidate = QStringLiteral("%1 %2").arg(base).arg(n);
        if (!existing.contains(candidate)) {
            return candidate;
        }
    }
}

ToolResult sequencesList(KdenliveDoc *doc)
{
    QList<QUuid> uuids = doc->getTimelinesUuids();
    std::sort(uuids.begin(), uuids.end(), [doc](const QUuid &a, const QUuid &b) {
        if ((a == doc->uuid()) != (b == doc->uuid())) {
            return a == doc->uuid();
        }
        return uuidString(a) < uuidString(b);
    });
    QJsonArray sequences;
    for (const QUuid &uuid : uuids) {
        sequences.append(sequenceObject(doc, uuid, false));
    }
    QJsonObject result;
    result.insert(QStringLiteral("sequences"), sequences);
    result.insert(QStringLiteral("count"), int(sequences.size()));
    result.insert(QStringLiteral("active_sequence_id"),
                  doc->activeUuid.isNull() ? QJsonValue() : QJsonValue(QString(QLatin1String("sequence:") + uuidString(doc->activeUuid))));
    return ToolResult::ok(result);
}

ToolResult sequencesCreate(const QJsonObject &args)
{
    return runMutation(QStringLiteral("sequences create"), args, [args](bool dryRun) -> ToolResult {
        KdenliveDoc *doc = currentDoc();
        if (!doc) {
            return noProjectError(QStringLiteral("sequences create"));
        }
        const int videoTracks = args.value(QStringLiteral("video_tracks")).toInt(KdenliveSettings::videotracks());
        const int audioTracks = args.value(QStringLiteral("audio_tracks")).toInt(KdenliveSettings::audiotracks());
        const QString name = uniqueSequenceName(doc, args.value(QStringLiteral("name")).toString().trimmed());
        const bool activate = args.value(QStringLiteral("activate")).toBool(true);
        if (dryRun) {
            QJsonObject plan;
            plan.insert(QStringLiteral("action"), QStringLiteral("create"));
            plan.insert(QStringLiteral("name"), name);
            plan.insert(QStringLiteral("video_tracks"), videoTracks);
            plan.insert(QStringLiteral("audio_tracks"), audioTracks);
            plan.insert(QStringLiteral("activate"), activate);
            return ToolResult::ok(plan);
        }
        // Sequences live in the default Sequences folder when there is one
        // (same choice Bin::buildSequenceClip makes, minus the dialog).
        auto model = pCore->projectItemModel();
        QString parentFolder = QStringLiteral("-1");
        if (model->defaultSequencesFolder() > -1) {
            parentFolder = QString::number(model->defaultSequencesFolder());
        }
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        const QString binId = ClipCreator::createPlaylistClipWithUndo(name, {audioTracks, videoTracks}, parentFolder, model, undo, redo);
        if (binId.isEmpty() || binId == QLatin1String("-1")) {
            return codedError(QStringLiteral("create_failed"),
                              QStringLiteral("Creating sequence '%1' failed in the bin model. Check that the project finished loading and retry.").arg(name));
        }
        pCore->pushUndo(undo, redo, QStringLiteral("Create sequence"));
        auto clip = model->getClipByBinID(binId);
        const QUuid uuid = clip ? clip->getSequenceUuid() : QUuid();
        if (activate && !uuid.isNull()) {
            pCore->projectManager()->setActiveTimeline(uuid);
        }
        QJsonObject result;
        result.insert(QStringLiteral("action"), QStringLiteral("create"));
        if (!uuid.isNull()) {
            result.insert(QStringLiteral("sequence"), sequenceObject(doc, uuid, true));
            result.insert(QStringLiteral("id"), QString(QLatin1String("sequence:") + uuidString(uuid)));
        }
        result.insert(QStringLiteral("bin_session_id"), binId);
        result.insert(QStringLiteral("name"), name);
        return ToolResult::ok(result);
    });
}

ToolResult sequencesRename(const QJsonObject &args)
{
    return runMutation(QStringLiteral("sequences rename"), args, [args](bool dryRun) -> ToolResult {
        KdenliveDoc *doc = currentDoc();
        if (!doc) {
            return noProjectError(QStringLiteral("sequences rename"));
        }
        const QString rawId = args.value(QStringLiteral("id")).toString();
        QUuid uuid;
        if (!resolveSequence(doc, rawId, uuid)) {
            return sequenceNotFound(rawId);
        }
        const QString newName = args.value(QStringLiteral("name")).toString().trimmed();
        if (newName.isEmpty()) {
            return codedError(QStringLiteral("invalid_argument"), QStringLiteral("sequences rename needs a non-empty \"name\"."));
        }
        const QString oldName = sequenceName(doc, uuid);
        if (dryRun) {
            QJsonObject plan;
            plan.insert(QStringLiteral("action"), QStringLiteral("rename"));
            plan.insert(QStringLiteral("id"), QString(QLatin1String("sequence:") + uuidString(uuid)));
            plan.insert(QStringLiteral("old_name"), oldName);
            plan.insert(QStringLiteral("new_name"), newName);
            return ToolResult::ok(plan);
        }
        auto clip = pCore->projectItemModel()->getSequenceClip(uuid);
        if (!clip) {
            return codedError(QStringLiteral("stale_id"),
                              QStringLiteral("Sequence '%1' has no bin clip to rename (project may still be loading). Call sequences action \"list\" and retry.").arg(rawId));
        }
        // Model-level rename: ProjectClip::rename() goes through the Bin
        // widget (null headless); setProperties updates name + producer.
        auto apply = [clip](const QString &name) {
            QMap<QString, QString> props;
            props.insert(QStringLiteral("kdenlive:clipname"), name);
            clip->setProperties(props);
            return true;
        };
        apply(newName);
        Fun undo = [apply, oldName]() { return apply(oldName); };
        Fun redo = [apply, newName]() { return apply(newName); };
        pCore->pushUndo(undo, redo, QStringLiteral("Rename sequence"));
        doc->setModified(true);
        QJsonObject result;
        result.insert(QStringLiteral("action"), QStringLiteral("rename"));
        result.insert(QStringLiteral("sequence"), sequenceObject(doc, uuid, false));
        return ToolResult::ok(result);
    });
}

ToolResult sequencesActivate(const QJsonObject &args)
{
    return runMutation(QStringLiteral("sequences activate"), args, [args](bool dryRun) -> ToolResult {
        KdenliveDoc *doc = currentDoc();
        if (!doc) {
            return noProjectError(QStringLiteral("sequences activate"));
        }
        const QString rawId = args.value(QStringLiteral("id")).toString();
        QUuid uuid;
        if (!resolveSequence(doc, rawId, uuid)) {
            return sequenceNotFound(rawId);
        }
        if (dryRun) {
            QJsonObject plan;
            plan.insert(QStringLiteral("action"), QStringLiteral("activate"));
            plan.insert(QStringLiteral("id"), QString(QLatin1String("sequence:") + uuidString(uuid)));
            plan.insert(QStringLiteral("name"), sequenceName(doc, uuid));
            return ToolResult::ok(plan);
        }
        if (!doc->getTimeline(uuid, true)) {
            // Not loaded yet: open it first (setActiveTimeline asserts on
            // unknown/unloaded timelines via getTimeline without allowEmpty).
            const QString binId = pCore->projectItemModel()->getSequenceId(uuid);
            if (binId.isEmpty() || !pCore->projectManager()->openTimeline(binId, -1, uuid)) {
                return codedError(QStringLiteral("open_failed"),
                                  QStringLiteral("Sequence '%1' could not be opened for activation. Call sequences action \"list\" to check its state and retry.").arg(rawId));
            }
        }
        const QUuid previous = doc->activeUuid;
        pCore->projectManager()->setActiveTimeline(uuid);
        bumpDocumentRevision(); // no undo push: revision must still move
        // Activation is view state, not a document edit: no undo step of
        // its own beyond the (empty) transaction macro.
        QJsonObject result;
        result.insert(QStringLiteral("action"), QStringLiteral("activate"));
        result.insert(QStringLiteral("sequence"), sequenceObject(doc, uuid, false));
        result.insert(QStringLiteral("previous_active_sequence_id"),
                      previous.isNull() ? QJsonValue() : QJsonValue(QString(QLatin1String("sequence:") + uuidString(previous))));
        return ToolResult::ok(result);
    });
}

ToolResult sequencesDelete(const QJsonObject &args)
{
    return runMutation(QStringLiteral("sequences delete"), args, [args](bool dryRun) -> ToolResult {
        KdenliveDoc *doc = currentDoc();
        if (!doc) {
            return noProjectError(QStringLiteral("sequences delete"));
        }
        const QString rawId = args.value(QStringLiteral("id")).toString();
        QUuid uuid;
        if (!resolveSequence(doc, rawId, uuid)) {
            return sequenceNotFound(rawId);
        }
        if (uuid == doc->uuid()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("'%1' is the main sequence and cannot be deleted. Delete another sequence, or close the project instead.").arg(rawId));
        }
        if (doc->getTimelinesUuids().size() <= 1) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Cannot delete the only sequence of a project. Create another sequence first."));
        }
        QJsonObject summary;
        summary.insert(QStringLiteral("action"), QStringLiteral("delete"));
        summary.insert(QStringLiteral("id"), QString(QLatin1String("sequence:") + uuidString(uuid)));
        summary.insert(QStringLiteral("name"), sequenceName(doc, uuid));
        summary.insert(QStringLiteral("undoable"), false);
        summary.insert(QStringLiteral("warning"),
                       QStringLiteral("Deleting a sequence cannot be undone (upstream behaviour: the undo stack is cleared because it references the deleted timeline)."));
        ToolResult gated;
        if (confirmationGate(QStringLiteral("sequences"), args, dryRun, summary, gated)) {
            return gated;
        }
        auto model = pCore->projectItemModel();
        auto clip = model->getSequenceClip(uuid);
        const bool wasActive = uuid == doc->activeUuid;
        // Close the timeline first (removes referenced clips, syncs
        // properties), then delete its bin clip. clearUndo=false here:
        // clearing inside the transaction macro would fight the
        // framework; schedule the clear for right after this call.
        if (!pCore->projectManager()->closeTimeline(uuid, true, false, true)) {
            return codedError(QStringLiteral("delete_failed"),
                              QStringLiteral("Sequence '%1' could not be closed for deletion. Call sequences action \"list\" to check its state and retry.").arg(rawId));
        }
        if (clip) {
            Fun undo = []() { return true; };
            Fun redo = []() { return true; };
            model->requestBinClipDeletion(clip, undo, redo); // discarded: not undoable
        }
        QTimer::singleShot(0, []() {
            if (pCore && pCore->undoStack()) {
                pCore->undoStack()->clear();
            }
        });
        if (wasActive) {
            pCore->projectManager()->setActiveTimeline(doc->uuid());
        }
        doc->setModified(true);
        bumpDocumentRevision(); // deletion pushes no undo command
        QJsonObject result = summary;
        result.insert(QStringLiteral("deleted"), true);
        result.insert(QStringLiteral("active_sequence_id"), QString(QLatin1String("sequence:") + uuidString(doc->activeUuid)));
        return ToolResult::ok(result);
    });
}

ToolResult sequencesTool(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString(QStringLiteral("list"));
    if (action == QLatin1String("list") || action == QLatin1String("get")) {
        KdenliveDoc *doc = currentDoc();
        if (!doc) {
            return noProjectError(QStringLiteral("sequences"));
        }
        if (action == QLatin1String("list")) {
            return sequencesList(doc);
        }
        const QString rawId = args.value(QStringLiteral("id")).toString();
        if (rawId.isEmpty()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("sequences action \"get\" needs an \"id\" (e.g. \"sequence:<uuid>\" from action \"list\")."));
        }
        QUuid uuid;
        if (!resolveSequence(doc, rawId, uuid)) {
            return sequenceNotFound(rawId);
        }
        return ToolResult::ok(sequenceObject(doc, uuid, true));
    }
    if (action == QLatin1String("create")) {
        return sequencesCreate(args);
    }
    if (action == QLatin1String("rename")) {
        return sequencesRename(args);
    }
    if (action == QLatin1String("activate") || action == QLatin1String("set_active")) {
        return sequencesActivate(args);
    }
    if (action == QLatin1String("delete")) {
        return sequencesDelete(args);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown sequences action '%1'. Use list, get, create, rename, activate or delete.").arg(action));
}

// ---------------------------------------------------------------------------
// Bin helpers
// ---------------------------------------------------------------------------

QString binClipWireId(const std::shared_ptr<ProjectClip> &clip)
{
    // getControlUuid() is QUuid::toString(): braced, lower-case. Strip the
    // braces with one allocation instead of normalizeUuidString()'s
    // trimmed()+mid()+toLower() chain; fall back for any other shape.
    const QString raw = clip->getControlUuid();
    if (raw.size() > 2 && raw.startsWith(QLatin1Char('{')) && raw.endsWith(QLatin1Char('}'))) {
        return QString(QLatin1String("bin:") + raw.mid(1, raw.size() - 2));
    }
    const QString controlUuid = normalizeUuidString(raw);
    return QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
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
        return QStringLiteral("loading");
    case FileStatus::StatusDeleting:
        return QStringLiteral("deleting");
    case FileStatus::StatusProxyOnly:
        return QStringLiteral("proxy_only");
    }
    return QStringLiteral("unknown");
}

QJsonObject binItemObject(const std::shared_ptr<AbstractProjectItem> &item)
{
    QJsonObject entry;
    entry.insert(QStringLiteral("name"), item->name());
    entry.insert(QStringLiteral("bin_session_id"), item->clipId());
    entry.insert(QStringLiteral("status"), clipStatusName(item->clipStatus()));
    if (auto parent = item->parent()) {
        entry.insert(QStringLiteral("parent_folder_id"), QString(QLatin1String("folder:") + parent->clipId()));
    }
    if (item->itemType() == AbstractProjectItem::FolderItem) {
        entry.insert(QStringLiteral("id"), QString(QLatin1String("folder:") + item->clipId()));
        entry.insert(QStringLiteral("kind"), QStringLiteral("folder"));
        entry.insert(QStringLiteral("child_count"), item->childCount());
    } else if (auto clip = std::dynamic_pointer_cast<ProjectClip>(item)) {
        entry.insert(QStringLiteral("id"), binClipWireId(clip));
        const bool isSequence = clip->clipType() == ClipType::Timeline;
        entry.insert(QStringLiteral("kind"), isSequence ? QStringLiteral("sequence") : QStringLiteral("clip"));
        if (isSequence) {
            entry.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + uuidString(clip->getSequenceUuid())));
        }
        entry.insert(QStringLiteral("used_in_timeline"), clip->isIncludedInTimeline());
    } else {
        entry.insert(QStringLiteral("id"), QString(QLatin1String("bin:") + item->clipId()));
        entry.insert(QStringLiteral("kind"), QStringLiteral("subclip"));
    }
    return entry;
}

// Resolve a bin id argument: "bin:<control_uuid>", "bin:<session id>",
// "folder:<session id>" or a bare session id. Returns nullptr if unknown.
std::shared_ptr<AbstractProjectItem> resolveBinItem(const QString &rawId)
{
    auto model = pCore->projectItemModel();
    if (!model || rawId.isEmpty()) {
        return nullptr;
    }
    if (rawId.startsWith(QLatin1String("folder:"))) {
        return model->getFolderByBinId(stripKindPrefix(rawId, QStringLiteral("folder")));
    }
    const QString bare = stripKindPrefix(rawId, QStringLiteral("bin"));
    // The two id shapes never cross-match: a session id is numeric and a
    // control uuid is not. getItemByBinId()/getFolderByBinId() are linear
    // scans over every bin item, and the uuid scan below is linear over
    // every clip, so only run the scan that can possibly match. (The
    // common case -- bin:<uuid> from bin_list -- used to pay a full
    // getItemByBinId() scan that could never hit, then the uuid scan.)
    if (!QUuid(bare).isNull()) {
        // Persistent form: bin:<control_uuid>. getControlUuid() returns
        // the braced lower-case form, so compare against one pre-built
        // braced string instead of normalizing (3 allocations) per clip.
        const QString wanted = QLatin1Char('{') + normalizeUuidString(bare) + QLatin1Char('}');
        for (const QString &binId : model->getAllClipIds()) {
            if (auto clip = model->getClipByBinID(binId)) {
                if (clip->getControlUuid() == wanted) {
                    return clip;
                }
            }
        }
    } else if (auto item = model->getItemByBinId(bare)) {
        return item;
    }
    if (const auto resolved = resolveId(rawId); resolved && resolved->sessionId >= 0) {
        return model->getItemByBinId(QString::number(resolved->sessionId));
    }
    return nullptr;
}

ToolResult binItemNotFound(const QString &rawId)
{
    return codedError(QStringLiteral("stale_id"),
                      QStringLiteral("No bin item with id '%1' exists in the open project. Call bin_list to get current ids; ids from another project do not carry over.").arg(rawId));
}

// Resolve the target folder argument to a bin folder id ("-1" = root).
bool resolveFolderId(const QJsonObject &args, QString &folderId, ToolResult &error)
{
    const QString raw = args.value(QStringLiteral("folder_id")).toString();
    if (raw.isEmpty() || raw == QLatin1String("folder:root") || raw == QLatin1String("-1")) {
        folderId = QStringLiteral("-1");
        return true;
    }
    auto item = resolveBinItem(raw.startsWith(QLatin1String("folder:")) ? raw : QString(QLatin1String("folder:") + raw));
    if (!item || item->itemType() != AbstractProjectItem::FolderItem) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No bin folder with id '%1' exists. Call bin_list with type \"folder\" to discover folder ids, or omit folder_id for the bin root.").arg(raw));
        return false;
    }
    folderId = item->clipId();
    return true;
}

// ---------------------------------------------------------------------------
// bin_import
// ---------------------------------------------------------------------------

struct ImportFile {
    QString path; // absolute file path to import
    QString folderRel; // relative folder it was found in ("" = target folder)
};

struct ImportPlan {
    std::vector<ImportFile> files;
    QStringList foldersToCreate; // relative folder paths (for directories)
    QJsonArray rejected; // {path, reason}
    QSet<QString> seenFiles; // dedupe within one call (overlapping paths)
    QSet<QString> seenFolders;
    int duplicatesSkipped = 0;
};

void collectImportPath(const QFileInfo &info, bool recursive, const QString &relativeDir, ImportPlan &plan, int depth = 0)
{
    // sec-a3: the central gate checks only the top-level "paths"
    // entries. Children must be re-checked: a symlinked folder or file
    // inside an allowed folder used to import (and probe) media from
    // outside the roots, and a symlink cycle recursed without bound.
    if (depth > 32 || plan.files.size() >= 10000) {
        return;
    }
    if (info.isSymLink() && !pathAllowed(info.absoluteFilePath(), false)) {
        QJsonObject entry;
        entry.insert(QStringLiteral("path"), info.absoluteFilePath());
        entry.insert(QStringLiteral("reason"), QStringLiteral("symlink target is outside the allowed roots"));
        plan.rejected.append(entry);
        return;
    }
    if (info.isDir()) {
        if (info.isSymLink() && depth > 0) {
            return; // never descend into a symlinked folder (cycle/escape)
        }
        const QString rel = relativeDir.isEmpty() ? info.fileName() : relativeDir + QLatin1Char('/') + info.fileName();
        if (!plan.seenFolders.contains(rel)) {
            plan.seenFolders.insert(rel);
            plan.foldersToCreate.append(rel);
        }
        const QDir dir(info.absoluteFilePath());
        const QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo &entry : entries) {
            if (entry.isDir() && !recursive) {
                continue;
            }
            collectImportPath(entry, recursive, rel, plan, depth + 1);
        }
        return;
    }
    // Overlapping arguments (a folder plus a file inside it, the same
    // folder twice, ...) used to import -- and probe -- the same file
    // once per occurrence. The duplicate check against the bin below
    // only covers top-level file arguments, never folder contents.
    const QString absolute = info.absoluteFilePath();
    if (plan.seenFiles.contains(absolute)) {
        ++plan.duplicatesSkipped;
        return;
    }
    plan.seenFiles.insert(absolute);
    plan.files.push_back({absolute, relativeDir});
}

ToolResult binImportTool(const QJsonObject &args)
{
    return runMutation(QStringLiteral("bin_import"), args, [args](bool dryRun) -> ToolResult {
        KdenliveDoc *doc = currentDoc();
        if (!doc) {
            return noProjectError(QStringLiteral("bin_import"));
        }
        const QJsonArray rawPaths = args.value(QStringLiteral("paths")).toArray();
        if (rawPaths.isEmpty()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("bin_import needs a non-empty \"paths\" array of file or folder paths inside the allowed roots."));
        }
        QString folderId;
        ToolResult folderError;
        if (!resolveFolderId(args, folderId, folderError)) {
            return folderError;
        }
        const bool recursive = args.value(QStringLiteral("recursive")).toBool(true);
        const int waitMs = args.value(QStringLiteral("wait_ms")).toInt(30000);

        ImportPlan plan;
        for (const QJsonValue &value : rawPaths) {
            const QString path = value.toString();
            const QFileInfo info(path);
            auto reject = [&plan, &path](const QString &reason) {
                QJsonObject entry;
                entry.insert(QStringLiteral("path"), path);
                entry.insert(QStringLiteral("reason"), reason);
                plan.rejected.append(entry);
            };
            if (path.isEmpty() || !info.exists()) {
                reject(QStringLiteral("path does not exist"));
                continue;
            }
            // No pathAllowed() re-check here: runMutation's central
            // checkPermission() already canonicalized every "paths"
            // entry against the same read roots before this handler ran
            // (an outside-roots path rejects the whole call there), so
            // repeating it per path only re-paid the realpath of the
            // path and of every configured root.
            if (!info.isDir() && pCore->projectItemModel()->urlExists(info.absoluteFilePath())) {
                reject(QStringLiteral("already in the project bin (duplicate import refused; delete the existing clip first if you really want a second copy)"));
                continue;
            }
            collectImportPath(info, recursive, QString(), plan);
        }
        if (plan.files.empty() && plan.foldersToCreate.isEmpty()) {
            QJsonObject structured;
            structured.insert(QStringLiteral("code"), QStringLiteral("nothing_to_import"));
            structured.insert(QStringLiteral("rejected"), plan.rejected);
            return ToolResult::error(QStringLiteral("Nothing could be imported: every path was rejected. See \"rejected\" for per-path reasons."), structured);
        }
        if (dryRun) {
            QJsonObject result;
            result.insert(QStringLiteral("action"), QStringLiteral("import"));
            QJsonArray files;
            for (const ImportFile &file : plan.files) {
                files.append(file.path);
            }
            result.insert(QStringLiteral("duplicates_skipped"), plan.duplicatesSkipped);
            result.insert(QStringLiteral("files"), files);
            QJsonArray folders;
            for (const QString &folder : plan.foldersToCreate) {
                folders.append(folder);
            }
            result.insert(QStringLiteral("folders_to_create"), folders);
            result.insert(QStringLiteral("rejected"), plan.rejected);
            result.insert(QStringLiteral("target_folder_id"), QString(QLatin1String("folder:") + folderId));
            return ToolResult::ok(result);
        }

        auto model = pCore->projectItemModel();
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };

        // Recreate folder structure for imported directories.
        QMap<QString, QString> folderIds; // relative path -> bin folder id
        for (const QString &rel : plan.foldersToCreate) {
            const int slash = rel.lastIndexOf(QLatin1Char('/'));
            const QString parentRel = slash >= 0 ? rel.left(slash) : QString();
            const QString name = slash >= 0 ? rel.mid(slash + 1) : rel;
            const QString parentId = parentRel.isEmpty() ? folderId : folderIds.value(parentRel, folderId);
            QString newFolderId;
            if (model->requestAddFolder(newFolderId, name, parentId, undo, redo)) {
                folderIds.insert(rel, newFolderId);
            }
        }

        // Each file already knows the relative folder it was collected
        // from, so mapping it to the recreated bin folder is one hash
        // lookup. (This used to scan every recreated folder per file,
        // building a "/<rel>/" marker string and substring-searching the
        // file path for each pair: O(files x folders) allocations, and
        // a same-named suffix elsewhere in the path could win. Phase 21
        // a11; supersedes the a02 precomputed-marker version.)
        QStringList importedBinIds;
        QJsonArray failures = plan.rejected;
        for (const ImportFile &importFile : plan.files) {
            const QString &file = importFile.path;
            const QString targetFolder = importFile.folderRel.isEmpty() ? folderId : folderIds.value(importFile.folderRel, folderId);
            // createClipFromFile with updateShouldCheckProfile=false is
            // headless-safe; createClipsFromList is not (Bin widget +
            // duplicate dialog), so files are imported one by one.
            const QString binId = ClipCreator::createClipFromFile(file, targetFolder, model, undo, redo);
            if (binId.isEmpty() || binId == QLatin1String("-1")) {
                QJsonObject entry;
                entry.insert(QStringLiteral("path"), file);
                entry.insert(QStringLiteral("reason"), QStringLiteral("clip creation failed (unsupported or unreadable media?) — probe it with media_probe"));
                failures.append(entry);
            } else {
                importedBinIds.append(binId);
            }
        }
        if (!importedBinIds.isEmpty() || !folderIds.isEmpty()) {
            pCore->pushUndo(undo, redo, QStringLiteral("Import clips"));
        }
        if (importedBinIds.isEmpty()) {
            QJsonObject structured;
            structured.insert(QStringLiteral("code"), QStringLiteral("import_failed"));
            structured.insert(QStringLiteral("rejected"), failures);
            return ToolResult::error(QStringLiteral("No clip could be imported. See \"rejected\" for per-path reasons."), structured);
        }

        // Wait for loading to settle (probe jobs run on worker threads;
        // pump events so completion callbacks land). Bounded by wait_ms;
        // clips still loading are reported explicitly, never hidden.
        // Resolve the clips once; polling then reads the cached status
        // flag instead of a locked hash lookup + id parse per clip per
        // poll iteration.
        std::vector<std::shared_ptr<ProjectClip>> importedClips;
        importedClips.reserve(size_t(importedBinIds.size()));
        for (const QString &binId : importedBinIds) {
            if (auto clip = model->getClipByBinID(binId)) {
                importedClips.push_back(clip);
            } else {
                // Clip creation returned an id but the clip never appeared
                // in the model (unreadable/corrupt media). Never report
                // this as a silent success with imported=[] rejected=[].
                QJsonObject entry;
                entry.insert(QStringLiteral("bin_id"), binId);
                entry.insert(QStringLiteral("reason"),
                             QStringLiteral("clip creation failed (unsupported or unreadable media?) \u2014 probe it with media_probe"));
                failures.append(entry);
            }
        }
        if (importedClips.empty()) {
            QJsonObject structured;
            structured.insert(QStringLiteral("code"), QStringLiteral("import_failed"));
            structured.insert(QStringLiteral("rejected"), failures);
            return ToolResult::error(QStringLiteral("No clip could be imported. See \"rejected\" for per-path reasons."), structured);
        }
        // Drop settled clips from the pending list so each poll only
        // re-checks what is still loading (same pattern as OTIO
        // import): allSettled() rescanned every imported clip every
        // ~10 ms, so a 1,000-file import settling over seconds paid
        // hundreds of thousands of redundant status checks on the
        // GUI thread, competing with the probe callbacks it pumps.
        std::vector<std::shared_ptr<ProjectClip>> pending = importedClips;
        QElapsedTimer timer;
        timer.start();
        while (!pending.empty() && timer.elapsed() < waitMs) {
            pending.erase(std::remove_if(pending.begin(), pending.end(),
                                         [](const std::shared_ptr<ProjectClip> &clip) {
                                             return clip->clipStatus() != FileStatus::StatusWaiting;
                                         }),
                          pending.end());
            if (pending.empty()) {
                break;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QThread::msleep(10);
        }

        QJsonArray imported;
        int loading = 0;
        for (const auto &clip : importedClips) {
            if (clip->clipStatus() == FileStatus::StatusWaiting) {
                ++loading;
            }
            imported.append(binItemObject(clip));
        }
        QJsonObject result;
        result.insert(QStringLiteral("action"), QStringLiteral("import"));
        result.insert(QStringLiteral("imported"), imported);
        result.insert(QStringLiteral("imported_count"), int(imported.size()));
        result.insert(QStringLiteral("loading_count"), loading);
        result.insert(QStringLiteral("duplicates_skipped"), plan.duplicatesSkipped);
        result.insert(QStringLiteral("rejected"), failures);
        if (loading > 0) {
            result.insert(QStringLiteral("hint"),
                          QStringLiteral("%1 clip(s) still loading after %2 ms. Poll bin_list for status \"ready\" before inserting them, or re-import is not needed.")
                              .arg(loading)
                              .arg(waitMs));
        }
        return ToolResult::ok(result);
    });
}

// ---------------------------------------------------------------------------
// bin_edit
// ---------------------------------------------------------------------------

ToolResult binEditRename(const QJsonObject &args, bool dryRun)
{
    const QString rawId = args.value(QStringLiteral("id")).toString();
    auto item = resolveBinItem(rawId);
    if (!item) {
        return binItemNotFound(rawId);
    }
    const QString newName = args.value(QStringLiteral("name")).toString().trimmed();
    if (newName.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"), QStringLiteral("bin_edit rename needs a non-empty \"name\"."));
    }
    const QString oldName = item->name();
    if (dryRun) {
        QJsonObject plan;
        plan.insert(QStringLiteral("action"), QStringLiteral("rename"));
        plan.insert(QStringLiteral("item"), binItemObject(item));
        plan.insert(QStringLiteral("old_name"), oldName);
        plan.insert(QStringLiteral("new_name"), newName);
        return ToolResult::ok(plan);
    }
    auto model = pCore->projectItemModel();
    if (item->itemType() == AbstractProjectItem::FolderItem) {
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        if (!model->requestRenameFolder(item, newName, undo, redo)) {
            return codedError(QStringLiteral("rename_failed"), QStringLiteral("Renaming folder '%1' failed. Call bin_list to check its state and retry.").arg(rawId));
        }
        pCore->pushUndo(undo, redo, QStringLiteral("Rename folder"));
    } else if (auto clip = std::dynamic_pointer_cast<ProjectClip>(item)) {
        // ProjectClip::rename() goes through the Bin widget (null
        // headless); setProperties is the model-level equivalent and
        // also syncs sequence tractor names via SequenceClip override.
        auto apply = [clip](const QString &name) {
            QMap<QString, QString> props;
            props.insert(QStringLiteral("kdenlive:clipname"), name);
            clip->setProperties(props);
            return true;
        };
        apply(newName);
        Fun undo = [apply, oldName]() { return apply(oldName); };
        Fun redo = [apply, newName]() { return apply(newName); };
        pCore->pushUndo(undo, redo, QStringLiteral("Rename clip"));
    } else {
        return codedError(QStringLiteral("unsupported"),
                          QStringLiteral("Renaming subclips is not supported yet. Rename the parent clip instead."));
    }
    currentDoc()->setModified(true);
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("rename"));
    result.insert(QStringLiteral("item"), binItemObject(item));
    return ToolResult::ok(result);
}

ToolResult binEditMove(const QJsonObject &args, bool dryRun)
{
    const QString rawId = args.value(QStringLiteral("id")).toString();
    auto item = resolveBinItem(rawId);
    if (!item) {
        return binItemNotFound(rawId);
    }
    QString folderId;
    ToolResult folderError;
    if (!resolveFolderId(args, folderId, folderError)) {
        return folderError;
    }
    auto model = pCore->projectItemModel();
    std::shared_ptr<ProjectFolder> newParent = folderId == QLatin1String("-1") ? model->getRootFolder() : model->getFolderByBinId(folderId);
    if (!newParent) {
        return codedError(QStringLiteral("stale_id"), QStringLiteral("Target folder no longer exists. Call bin_list with type \"folder\" and retry."));
    }
    // Refuse moving a folder into itself or a descendant.
    for (auto ancestor = std::static_pointer_cast<AbstractProjectItem>(newParent); ancestor; ancestor = ancestor->parent()) {
        if (ancestor->clipId() == item->clipId()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Cannot move '%1' into itself or one of its subfolders. Pick a folder outside it.").arg(rawId));
        }
    }
    auto oldParent = item->parent();
    if (dryRun) {
        QJsonObject plan;
        plan.insert(QStringLiteral("action"), QStringLiteral("move"));
        plan.insert(QStringLiteral("item"), binItemObject(item));
        plan.insert(QStringLiteral("target_folder_id"), QString(QLatin1String("folder:") + folderId));
        return ToolResult::ok(plan);
    }
    if (oldParent && oldParent->clipId() == newParent->clipId()) {
        QJsonObject result;
        result.insert(QStringLiteral("action"), QStringLiteral("move"));
        result.insert(QStringLiteral("item"), binItemObject(item));
        result.insert(QStringLiteral("hint"), QStringLiteral("Item is already in that folder; nothing changed."));
        return ToolResult::ok(result);
    }
    // Model-level move (Bin::doMoveClips/doMoveFolder without the widget).
    auto apply = [item, model](const QString &parentBinId) {
        std::shared_ptr<ProjectFolder> parent = parentBinId == QLatin1String("-1") ? model->getRootFolder() : model->getFolderByBinId(parentBinId);
        if (!parent) {
            return false;
        }
        if (item->itemType() == AbstractProjectItem::FolderItem) {
            if (auto current = item->parent()) {
                current->removeChild(item);
            }
        }
        return item->changeParent(parent);
    };
    const QString oldParentId = oldParent ? oldParent->clipId() : QStringLiteral("-1");
    if (!apply(folderId)) {
        return codedError(QStringLiteral("move_failed"), QStringLiteral("Moving '%1' failed in the bin model. Call bin_list to check its state and retry.").arg(rawId));
    }
    Fun undo = [apply, oldParentId]() { return apply(oldParentId); };
    Fun redo = [apply, folderId]() { return apply(folderId); };
    pCore->pushUndo(undo, redo, QStringLiteral("Move bin item"));
    currentDoc()->setModified(true);
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("move"));
    result.insert(QStringLiteral("item"), binItemObject(item));
    return ToolResult::ok(result);
}

ToolResult binEditDelete(const QJsonObject &args, bool dryRun)
{
    const QString rawId = args.value(QStringLiteral("id")).toString();
    auto item = resolveBinItem(rawId);
    if (!item) {
        return binItemNotFound(rawId);
    }
    if (auto clip = std::dynamic_pointer_cast<ProjectClip>(item); clip && clip->clipType() == ClipType::Timeline) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("'%1' is a sequence. Delete it with sequences action \"delete\" (id \"%2\"), which closes its timeline safely.")
                              .arg(rawId, QString(QLatin1String("sequence:") + uuidString(clip->getSequenceUuid()))));
    }
    QJsonObject summary;
    summary.insert(QStringLiteral("action"), QStringLiteral("delete"));
    summary.insert(QStringLiteral("item"), binItemObject(item));
    if (item->itemType() == AbstractProjectItem::FolderItem) {
        summary.insert(QStringLiteral("child_count"), item->childCount());
        summary.insert(QStringLiteral("warning"), QStringLiteral("Deleting a folder deletes all its content (clips are also removed from timelines)."));
    } else if (auto clip = std::dynamic_pointer_cast<ProjectClip>(item); clip && clip->isIncludedInTimeline()) {
        summary.insert(QStringLiteral("warning"), QStringLiteral("This clip is used in a timeline; deleting it removes those timeline instances too."));
    }
    ToolResult gated;
    if (confirmationGate(QStringLiteral("bin_edit"), args, dryRun, summary, gated)) {
        return gated;
    }
    auto model = pCore->projectItemModel();
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (!model->requestBinClipDeletion(item, undo, redo)) {
        return codedError(QStringLiteral("delete_failed"), QStringLiteral("Deleting '%1' failed in the bin model. Call bin_list to check its state and retry.").arg(rawId));
    }
    pCore->pushUndo(undo, redo, QStringLiteral("Delete bin item"));
    currentDoc()->setModified(true);
    QJsonObject result = summary;
    result.insert(QStringLiteral("deleted"), true);
    return ToolResult::ok(result);
}

ToolResult binEditCreateFolder(const QJsonObject &args, bool dryRun)
{
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"), QStringLiteral("bin_edit create_folder needs a non-empty \"name\"."));
    }
    QString folderId;
    ToolResult folderError;
    if (!resolveFolderId(args, folderId, folderError)) {
        return folderError;
    }
    if (dryRun) {
        QJsonObject plan;
        plan.insert(QStringLiteral("action"), QStringLiteral("create_folder"));
        plan.insert(QStringLiteral("name"), name);
        plan.insert(QStringLiteral("parent_folder_id"), QString(QLatin1String("folder:") + folderId));
        return ToolResult::ok(plan);
    }
    auto model = pCore->projectItemModel();
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    QString newFolderId;
    if (!model->requestAddFolder(newFolderId, name, folderId, undo, redo)) {
        return codedError(QStringLiteral("create_failed"), QStringLiteral("Creating folder '%1' failed in the bin model. Call bin_list to check state and retry.").arg(name));
    }
    pCore->pushUndo(undo, redo, QStringLiteral("Create folder"));
    currentDoc()->setModified(true);
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("create_folder"));
    if (auto folder = model->getFolderByBinId(newFolderId)) {
        result.insert(QStringLiteral("item"), binItemObject(folder));
    }
    result.insert(QStringLiteral("id"), QString(QLatin1String("folder:") + newFolderId));
    return ToolResult::ok(result);
}

ToolResult binEditTool(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    return runMutation(QStringLiteral("bin_edit ") + action, args, [args, action](bool dryRun) -> ToolResult {
        if (!currentDoc()) {
            return noProjectError(QStringLiteral("bin_edit"));
        }
        if (action == QLatin1String("rename")) {
            return binEditRename(args, dryRun);
        }
        if (action == QLatin1String("move")) {
            return binEditMove(args, dryRun);
        }
        if (action == QLatin1String("delete")) {
            return binEditDelete(args, dryRun);
        }
        if (action == QLatin1String("create_folder")) {
            return binEditCreateFolder(args, dryRun);
        }
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown bin_edit action '%1'. Use rename, move, delete or create_folder.").arg(action));
    });
}

} // namespace

void registerBinWriteTools(ToolRegistry &registry)
{
    {
        ToolDef def;
        def.name = QStringLiteral("sequences");
        def.title = QStringLiteral("List, inspect and edit sequences");
        def.description = QStringLiteral(
            "Sequences of the open project. action list|get reads; create (name?, video_tracks?, audio_tracks?, activate?) makes a new sequence; "
            "rename (id, name); activate/set_active (id); delete (id, destructive, confirm_token flow, NOT undoable). "
            "Mutations accept dry_run and expected_revision and return the new revision.");
        QJsonObject properties;
        properties.insert(QStringLiteral("action"),
                          enumProp(QStringLiteral("What to do."), {QStringLiteral("list"), QStringLiteral("get"), QStringLiteral("create"), QStringLiteral("rename"),
                                                                    QStringLiteral("activate"), QStringLiteral("set_active"), QStringLiteral("delete")}));
        properties.insert(QStringLiteral("id"), stringProp(QStringLiteral("Sequence id \"sequence:<uuid>\" from action list (get/rename/activate/delete).")));
        properties.insert(QStringLiteral("name"), stringProp(QStringLiteral("Name for create (auto-uniquified) or rename.")));
        properties.insert(QStringLiteral("video_tracks"), intProp(QStringLiteral("Video tracks for create (default: user setting)."), 0, 32));
        properties.insert(QStringLiteral("audio_tracks"), intProp(QStringLiteral("Audio tracks for create (default: user setting)."), 0, 32));
        properties.insert(QStringLiteral("activate"), boolProp(QStringLiteral("Activate the new sequence after create (default true).")));
        def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
        def.annotations = writeAnnotations(true);
        def.handler = [](const QJsonObject &args) { return sequencesTool(args); };
        registry.addTool(std::move(def));
    }
    {
        ToolDef def;
        def.name = QStringLiteral("bin_import");
        def.title = QStringLiteral("Import media into the project bin");
        def.description = QStringLiteral(
            "Import files and/or folders into the bin. Paths must be inside the allowed roots; duplicates already in the bin are refused per path. "
            "Folders recreate their structure (recursive by default). Waits up to wait_ms for clips to finish loading and reports any still loading. "
            "Accepts dry_run (plan only) and expected_revision.");
        QJsonObject properties;
        QJsonObject pathsProp;
        pathsProp.insert(QStringLiteral("type"), QStringLiteral("array"));
        QJsonObject items;
        items.insert(QStringLiteral("type"), QStringLiteral("string"));
        pathsProp.insert(QStringLiteral("items"), items);
        pathsProp.insert(QStringLiteral("minItems"), 1);
        pathsProp.insert(QStringLiteral("description"), QStringLiteral("Absolute file or folder paths to import."));
        properties.insert(QStringLiteral("paths"), pathsProp);
        properties.insert(QStringLiteral("folder_id"), stringProp(QStringLiteral("Target bin folder \"folder:<id>\" from bin_list; omit for bin root.")));
        properties.insert(QStringLiteral("recursive"), boolProp(QStringLiteral("Recurse into subfolders when importing a folder (default true).")));
        properties.insert(QStringLiteral("wait_ms"), intProp(QStringLiteral("Max milliseconds to wait for clips to finish loading (default 30000)."), 0, 300000));
        def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("paths")});
        def.annotations = writeAnnotations(false);
        def.handler = [](const QJsonObject &args) { return binImportTool(args); };
        registry.addTool(std::move(def));
    }
    {
        ToolDef def;
        def.name = QStringLiteral("bin_edit");
        def.title = QStringLiteral("Rename, move, delete bin items; create folders");
        def.description = QStringLiteral(
            "Edit the project bin. action rename (id, name), move (id, folder_id; omit folder_id for root), "
            "delete (id, destructive, confirm_token flow; sequence clips must go through sequences delete), create_folder (name, folder_id?). "
            "Ids are \"bin:<uuid>\"/\"folder:<id>\" from bin_list. Mutations accept dry_run and expected_revision.");
        QJsonObject properties;
        properties.insert(QStringLiteral("action"),
                          enumProp(QStringLiteral("What to do."),
                                   {QStringLiteral("rename"), QStringLiteral("move"), QStringLiteral("delete"), QStringLiteral("create_folder")}));
        properties.insert(QStringLiteral("id"), stringProp(QStringLiteral("Bin item id from bin_list (rename/move/delete).")));
        properties.insert(QStringLiteral("name"), stringProp(QStringLiteral("New name (rename) or folder name (create_folder).")));
        properties.insert(QStringLiteral("folder_id"), stringProp(QStringLiteral("Target/parent folder \"folder:<id>\"; omit for bin root.")));
        def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
        def.annotations = writeAnnotations(true);
        def.handler = [](const QJsonObject &args) { return binEditTool(args); };
        registry.addTool(std::move(def));
    }
}

} // namespace Mcp
