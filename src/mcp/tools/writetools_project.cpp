/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/writetools_project.h"
#include "mcp/tools/readtools_project.h"

#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "project/projectmanager.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QUuid>
#include <QUrl>

#include <memory>
#include <utility>

namespace Mcp {
namespace {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

QString uuidString(const QUuid &uuid)
{
    return uuid.toString(QUuid::WithoutBraces).toLower();
}

KdenliveDoc *currentDoc()
{
    return pCore ? pCore->currentDoc() : nullptr;
}

ProjectManager *projectManager()
{
    return pCore ? pCore->projectManager() : nullptr;
}

QJsonObject projectSummary(KdenliveDoc *doc)
{
    QJsonObject summary;
    if (doc == nullptr) {
        summary.insert(QStringLiteral("open"), false);
        return summary;
    }
    summary.insert(QStringLiteral("open"), true);
    summary.insert(QStringLiteral("id"), QString(QLatin1String("project:") + uuidString(doc->uuid())));
    summary.insert(QStringLiteral("name"), doc->projectName());
    summary.insert(QStringLiteral("path"), doc->url().toLocalFile());
    summary.insert(QStringLiteral("modified"), doc->isModified());
    summary.insert(QStringLiteral("active_sequence_id"),
                   doc->activeUuid.isNull() ? QJsonValue() : QJsonValue(QString(QLatin1String("sequence:") + uuidString(doc->activeUuid))));
    return summary;
}

// Missing media is reported, never a dialog (non-interactive policy).
QJsonObject missingMediaReport()
{
    QJsonArray names;
    int count = 0;
    if (pCore && pCore->projectItemModel() && pCore->projectItemModel()->getRootFolder()) {
        const QList<std::shared_ptr<ProjectClip>> clips = pCore->projectItemModel()->getRootFolder()->childClips();
        for (const std::shared_ptr<ProjectClip> &clip : clips) {
            if (clip && clip->clipStatus() == FileStatus::StatusMissing) {
                count++;
                if (names.size() < 20) {
                    names.append(clip->clipName());
                }
            }
        }
    }
    QJsonObject report;
    report.insert(QStringLiteral("missing_clips"), count);
    if (count > 0) {
        report.insert(QStringLiteral("missing_clip_names"), names);
        report.insert(QStringLiteral("hint"),
                      QStringLiteral("Clips with missing media stay in the project as placeholders; relink or remove them before rendering."));
    }
    return report;
}

bool hasConfirmToken(const QJsonObject &args)
{
    return !args.value(QStringLiteral("confirm_token")).toString().isEmpty() || elicitationConfirmedForCurrentCall();
}

// Destructive gate: first call (no token) returns an error carrying a
// fresh confirm_token plus a human summary; the caller repeats the
// exact call with the token to proceed. Token validation itself is
// the permission gate's job (permissions.h, run inside runMutation).
ToolResult confirmRequired(const QString &tool, const QString &summaryText, QJsonObject summary)
{
    summary.insert(QStringLiteral("requires_confirmation"), true);
    summary.insert(QStringLiteral("confirm_token"), issueConfirmToken(tool, summary));
    summary.insert(QStringLiteral("summary"), summaryText);
    return ToolResult::error(summaryText + QStringLiteral(" Repeat the same call with the returned confirm_token to proceed."), summary);
}

ToolResult pathNotAllowed(const QString &path, bool write)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("path"), path);
    return ToolResult::error(QStringLiteral("Path is outside the allowed roots for %1: %2. Use a path under an allowed root "
                                            "(MCPLIVE_MCP_ROOTS) and retry.")
                                 .arg(write ? QStringLiteral("writing") : QStringLiteral("reading"), path),
                             structured);
}

QString absolutePath(const QString &path)
{
    return QFileInfo(path).absoluteFilePath();
}

// Close the open document if any. Returns an error result when the
// document has unsaved changes and the caller has not confirmed
// discarding them; otherwise closes (discarding) and returns ok.
ToolResult closeOpenDocument(const QString &tool, const QJsonObject &args, bool dryRun, bool *closedSomething)
{
    *closedSomething = false;
    KdenliveDoc *doc = currentDoc();
    if (doc == nullptr) {
        return ToolResult::ok({});
    }
    if (doc->isModified() && !hasConfirmToken(args)) {
        QJsonObject summary = projectSummary(doc);
        summary.insert(QStringLiteral("action"), QStringLiteral("discard_unsaved_changes"));
        return confirmRequired(tool,
                               QStringLiteral("The open project \"%1\" has unsaved changes that would be discarded.").arg(doc->projectName()),
                               summary);
    }
    if (dryRun) {
        *closedSomething = true;
        return ToolResult::ok({});
    }
    if (!projectManager()->closeCurrentDocument(false)) {
        return ToolResult::error(QStringLiteral("Could not close the current project. Save it first, then retry."));
    }
    *closedSomething = true;
    return ToolResult::ok({});
}

// ---------------------------------------------------------------------------
// project
// ---------------------------------------------------------------------------

ToolResult projectNew(const QJsonObject &args, bool dryRun)
{
    const QString profile = args.value(QStringLiteral("profile")).toString();
    const int videoTracks = args.value(QStringLiteral("video_tracks")).toInt(-1);
    const int audioTracks = args.value(QStringLiteral("audio_tracks")).toInt(-1);
    bool closed = false;
    ToolResult gate = closeOpenDocument(QStringLiteral("project"), args, dryRun, &closed);
    if (gate.isError) {
        return gate;
    }
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("new"));
    result.insert(QStringLiteral("profile"), profile.isEmpty() ? QStringLiteral("(default)") : profile);
    if (dryRun) {
        result.insert(QStringLiteral("would_close_current"), closed);
        return ToolResult::ok(result);
    }
    QString error;
    if (!projectManager()->newHeadless(profile, videoTracks, audioTracks, &error)) {
        return ToolResult::error(error.isEmpty() ? QStringLiteral("Could not create a new project.") : error);
    }
    result.insert(QStringLiteral("project"), projectSummary(currentDoc()));
    return ToolResult::ok(result);
}

ToolResult projectOpen(const QJsonObject &args, bool dryRun)
{
    const QString path = absolutePath(args.value(QStringLiteral("path")).toString());
    if (!pathAllowed(path, false)) {
        return pathNotAllowed(path, false);
    }
    if (!QFileInfo::exists(path)) {
        QJsonObject structured;
        structured.insert(QStringLiteral("path"), path);
        return ToolResult::error(QStringLiteral("Project file does not exist: %1. Check the path and retry.").arg(path), structured);
    }
    bool closed = false;
    ToolResult gate = closeOpenDocument(QStringLiteral("project"), args, dryRun, &closed);
    if (gate.isError) {
        return gate;
    }
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("open"));
    result.insert(QStringLiteral("path"), path);
    if (dryRun) {
        result.insert(QStringLiteral("would_close_current"), closed);
        result.insert(QStringLiteral("note"), QStringLiteral("Lock and format are only verified on the real open."));
        return ToolResult::ok(result);
    }
    QString error;
    if (!projectManager()->openHeadless(QUrl::fromLocalFile(path), &error)) {
        QJsonObject structured;
        structured.insert(QStringLiteral("path"), path);
        return ToolResult::error(error.isEmpty() ? QStringLiteral("Could not open project: %1").arg(path) : error, structured);
    }
    result.insert(QStringLiteral("project"), projectSummary(currentDoc()));
    const QJsonObject missing = missingMediaReport();
    for (auto it = missing.begin(); it != missing.end(); ++it) {
        result.insert(it.key(), it.value());
    }
    return ToolResult::ok(result);
}

ToolResult projectSave(const QJsonObject &args, bool dryRun, bool saveAs)
{
    KdenliveDoc *doc = currentDoc();
    if (doc == nullptr) {
        return ToolResult::error(QStringLiteral("No project is open, so there is nothing to save. Open or create a project first."));
    }
    QString path = args.value(QStringLiteral("path")).toString();
    const QString currentPath = doc->url().toLocalFile();
    if (path.isEmpty()) {
        if (saveAs) {
            return ToolResult::error(QStringLiteral("save_as needs a \"path\". Pass the destination .kdenlive path."));
        }
        path = currentPath;
    }
    if (path.isEmpty()) {
        return ToolResult::error(
            QStringLiteral("This project has never been saved, so it has no path yet. Use action \"save_as\" with a \"path\"."));
    }
    path = absolutePath(path);
    if (!pathAllowed(path, true)) {
        return pathNotAllowed(path, true);
    }
    const QFileInfo info(path);
    if (!info.absoluteDir().exists()) {
        return ToolResult::error(QStringLiteral("Destination folder does not exist: %1. Create it first or pick another path.")
                                     .arg(info.absoluteDir().absolutePath()));
    }
    const bool overwritesOther = info.exists() && QFileInfo(currentPath).absoluteFilePath() != path;
    if (overwritesOther && !hasConfirmToken(args)) {
        QJsonObject summary;
        summary.insert(QStringLiteral("action"), QStringLiteral("overwrite_file"));
        summary.insert(QStringLiteral("path"), path);
        summary.insert(QStringLiteral("existing_size_bytes"), double(info.size()));
        summary.insert(QStringLiteral("existing_modified"), info.lastModified().toString(Qt::ISODate));
        return confirmRequired(QStringLiteral("project"),
                               QStringLiteral("Saving would overwrite the existing file %1.").arg(path), summary);
    }
    QJsonObject result;
    result.insert(QStringLiteral("action"), saveAs ? QStringLiteral("save_as") : QStringLiteral("save"));
    result.insert(QStringLiteral("path"), path);
    result.insert(QStringLiteral("overwrites_existing"), info.exists());
    if (dryRun) {
        return ToolResult::ok(result);
    }
    QString error;
    if (!projectManager()->saveHeadless(path, true, false, &error)) {
        return ToolResult::error(error.isEmpty() ? QStringLiteral("Saving failed: %1").arg(path) : error, result);
    }
    result.insert(QStringLiteral("project"), projectSummary(currentDoc()));
    result.insert(QStringLiteral("size_bytes"), double(QFileInfo(path).size()));
    return ToolResult::ok(result);
}

ToolResult projectClose(const QJsonObject &args, bool dryRun)
{
    KdenliveDoc *doc = currentDoc();
    if (doc == nullptr) {
        QJsonObject result;
        result.insert(QStringLiteral("action"), QStringLiteral("close"));
        result.insert(QStringLiteral("open"), false);
        result.insert(QStringLiteral("note"), QStringLiteral("No project was open; nothing to close."));
        return ToolResult::ok(result);
    }
    const bool saveFirst = args.value(QStringLiteral("save")).toBool(false);
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("close"));
    result.insert(QStringLiteral("project"), projectSummary(doc));
    if (dryRun) {
        result.insert(QStringLiteral("would_save_first"), saveFirst && doc->isModified());
        result.insert(QStringLiteral("would_discard_changes"), !saveFirst && doc->isModified());
        return ToolResult::ok(result);
    }
    if (saveFirst && doc->isModified()) {
        ToolResult saved = projectSave(args, false, false);
        if (saved.isError) {
            return saved;
        }
        result.insert(QStringLiteral("saved"), true);
    }
    bool closed = false;
    ToolResult gate = closeOpenDocument(QStringLiteral("project"), args, false, &closed);
    if (gate.isError) {
        return gate;
    }
    result.insert(QStringLiteral("closed"), closed);
    result.insert(QStringLiteral("projectOpen"), currentDoc() != nullptr);
    return ToolResult::ok(result);
}

ToolResult projectWriteTool(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString(QStringLiteral("info"));
    if (action == QLatin1String("info") || action == QLatin1String("settings")) {
        return projectReadTool(args); // Phase 1 read actions, pure reads
    }
    return runMutation(QStringLiteral("project"), args, [args, action](bool dryRun) -> ToolResult {
        if (action == QLatin1String("new")) {
            return projectNew(args, dryRun);
        }
        if (action == QLatin1String("open")) {
            return projectOpen(args, dryRun);
        }
        if (action == QLatin1String("save")) {
            return projectSave(args, dryRun, false);
        }
        if (action == QLatin1String("save_as")) {
            return projectSave(args, dryRun, true);
        }
        if (action == QLatin1String("close")) {
            return projectClose(args, dryRun);
        }
        return ToolResult::error(QStringLiteral("Unknown action \"%1\". Use info, settings, new, open, save, save_as or close.").arg(action));
    });
}

// ---------------------------------------------------------------------------
// snapshot
// ---------------------------------------------------------------------------

// Snapshots live next to the project file so they travel with it;
// untitled projects snapshot into the app data folder.
QDir snapshotDir(KdenliveDoc *doc)
{
    const QString projectPath = doc ? doc->url().toLocalFile() : QString();
    if (!projectPath.isEmpty()) {
        return QDir(QFileInfo(projectPath).absoluteDir().absoluteFilePath(QStringLiteral(".mcplive-snapshots")));
    }
    return QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/mcplive-snapshots"));
}

QString snapshotBaseName(KdenliveDoc *doc)
{
    QString base = doc ? QFileInfo(doc->url().toLocalFile()).completeBaseName() : QString();
    if (base.isEmpty()) {
        base = QStringLiteral("untitled");
    }
    return base;
}

QJsonObject snapshotEntry(const QFileInfo &info)
{
    QJsonObject entry;
    entry.insert(QStringLiteral("id"), QString(QLatin1String("snapshot:") + info.fileName()));
    entry.insert(QStringLiteral("name"), info.fileName());
    entry.insert(QStringLiteral("path"), info.absoluteFilePath());
    entry.insert(QStringLiteral("size_bytes"), double(info.size()));
    entry.insert(QStringLiteral("created"), info.lastModified().toString(Qt::ISODate));
    return entry;
}

QFileInfoList snapshotFiles(KdenliveDoc *doc)
{
    QDir dir = snapshotDir(doc);
    return dir.entryInfoList({snapshotBaseName(doc) + QStringLiteral("-*.kdenlive")}, QDir::Files, QDir::Time);
}

ToolResult snapshotCreate(const QJsonObject &args, bool dryRun)
{
    KdenliveDoc *doc = currentDoc();
    if (doc == nullptr) {
        return ToolResult::error(QStringLiteral("No project is open, so there is nothing to snapshot. Open or create a project first."));
    }
    QString label = args.value(QStringLiteral("label")).toString().trimmed();
    label.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]+")), QStringLiteral("-"));
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    QString fileName = snapshotBaseName(doc) + QLatin1Char('-') + stamp;
    if (!label.isEmpty()) {
        fileName += QLatin1Char('-') + label;
    }
    fileName += QStringLiteral(".kdenlive");
    QDir dir = snapshotDir(doc);
    const QString path = dir.absoluteFilePath(fileName);
    if (!pathAllowed(path, true)) {
        return pathNotAllowed(path, true);
    }
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("create"));
    result.insert(QStringLiteral("snapshot"), snapshotEntry(QFileInfo(path)));
    result.insert(QStringLiteral("note"),
                  QStringLiteral("Snapshot is a copy; the open project keeps its path and modified state."));
    if (dryRun) {
        return ToolResult::ok(result);
    }
    if (!dir.mkpath(QStringLiteral("."))) {
        return ToolResult::error(QStringLiteral("Could not create the snapshot folder: %1").arg(dir.absolutePath()));
    }
    QString error;
    // saveACopy=true: document URL/modified state stay untouched.
    if (!projectManager()->saveHeadless(path, false, true, &error)) {
        return ToolResult::error(error.isEmpty() ? QStringLiteral("Snapshot failed: %1").arg(path) : error, result);
    }
    result.insert(QStringLiteral("snapshot"), snapshotEntry(QFileInfo(path)));
    return ToolResult::ok(result);
}

ToolResult snapshotList(const QJsonObject &args, bool dryRun)
{
    Q_UNUSED(args);
    Q_UNUSED(dryRun);
    KdenliveDoc *doc = currentDoc();
    if (doc == nullptr) {
        return ToolResult::error(QStringLiteral("No project is open, so its snapshots cannot be listed. Open the project first."));
    }
    QJsonArray entries;
    const QFileInfoList files = snapshotFiles(doc);
    for (const QFileInfo &info : files) {
        entries.append(snapshotEntry(info));
    }
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("list"));
    result.insert(QStringLiteral("snapshots"), entries);
    result.insert(QStringLiteral("total"), int(files.size()));
    result.insert(QStringLiteral("folder"), snapshotDir(doc).absolutePath());
    return ToolResult::ok(result);
}

// Resolve a snapshot id/name to a file inside the snapshot folder.
// Anything escaping the folder is refused.
QString resolveSnapshotPath(KdenliveDoc *doc, const QString &idOrName)
{
    QString name = idOrName.trimmed();
    if (name.startsWith(QLatin1String("snapshot:"))) {
        name = name.mid(9);
    }
    name = QFileInfo(name).fileName();
    if (name.isEmpty() || !name.endsWith(QLatin1String(".kdenlive"))) {
        return QString();
    }
    const QString path = snapshotDir(doc).absoluteFilePath(name);
    return QFileInfo::exists(path) ? path : QString();
}

ToolResult snapshotRestore(const QJsonObject &args, bool dryRun)
{
    KdenliveDoc *doc = currentDoc();
    if (doc == nullptr) {
        return ToolResult::error(QStringLiteral("No project is open, so no snapshot can be restored. Open the project first."));
    }
    const QString snapshotPath = resolveSnapshotPath(doc, args.value(QStringLiteral("id")).toString());
    if (snapshotPath.isEmpty()) {
        return ToolResult::error(QStringLiteral("Snapshot not found: %1. Use snapshot action \"list\" to see available ids.")
                                     .arg(args.value(QStringLiteral("id")).toString()));
    }
    const QString projectPath = doc->url().toLocalFile();
    if (projectPath.isEmpty()) {
        return ToolResult::error(QStringLiteral("This project has no file yet, so a snapshot cannot be restored over it. "
                                                "Save it first, or open the snapshot file directly with project open."));
    }
    if (!hasConfirmToken(args)) {
        QJsonObject summary;
        summary.insert(QStringLiteral("action"), QStringLiteral("restore_snapshot"));
        summary.insert(QStringLiteral("snapshot"), snapshotEntry(QFileInfo(snapshotPath)));
        summary.insert(QStringLiteral("project"), projectSummary(doc));
        return confirmRequired(QStringLiteral("snapshot"),
                               QStringLiteral("Restoring %1 replaces the current project file %2 and discards unsaved changes.")
                                   .arg(QFileInfo(snapshotPath).fileName(), projectPath),
                               summary);
    }
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("restore"));
    result.insert(QStringLiteral("snapshot"), snapshotEntry(QFileInfo(snapshotPath)));
    result.insert(QStringLiteral("path"), projectPath);
    if (dryRun) {
        return ToolResult::ok(result);
    }
    if (!projectManager()->closeCurrentDocument(false)) {
        return ToolResult::error(QStringLiteral("Could not close the current project before restoring. Save it first, then retry."));
    }
    // Replace the project file with the snapshot, then reopen it.
    QFile::remove(projectPath + QStringLiteral(".pre-restore"));
    QFile::copy(projectPath, projectPath + QStringLiteral(".pre-restore"));
    QFile::remove(projectPath);
    if (!QFile::copy(snapshotPath, projectPath)) {
        QFile::copy(projectPath + QStringLiteral(".pre-restore"), projectPath);
        return ToolResult::error(QStringLiteral("Could not copy the snapshot over %1; the previous file was kept.").arg(projectPath), result);
    }
    QString error;
    if (!projectManager()->openHeadless(QUrl::fromLocalFile(projectPath), &error)) {
        return ToolResult::error(error.isEmpty() ? QStringLiteral("Snapshot was copied but reopening failed: %1").arg(projectPath) : error,
                                 result);
    }
    result.insert(QStringLiteral("project"), projectSummary(currentDoc()));
    result.insert(QStringLiteral("previous_file_backup"), QString(projectPath + QStringLiteral(".pre-restore")));
    return ToolResult::ok(result);
}

ToolResult snapshotDelete(const QJsonObject &args, bool dryRun)
{
    KdenliveDoc *doc = currentDoc();
    if (doc == nullptr) {
        return ToolResult::error(QStringLiteral("No project is open, so its snapshots cannot be deleted. Open the project first."));
    }
    const QString snapshotPath = resolveSnapshotPath(doc, args.value(QStringLiteral("id")).toString());
    if (snapshotPath.isEmpty()) {
        return ToolResult::error(QStringLiteral("Snapshot not found: %1. Use snapshot action \"list\" to see available ids.")
                                     .arg(args.value(QStringLiteral("id")).toString()));
    }
    if (!hasConfirmToken(args)) {
        QJsonObject summary;
        summary.insert(QStringLiteral("action"), QStringLiteral("delete_snapshot"));
        summary.insert(QStringLiteral("snapshot"), snapshotEntry(QFileInfo(snapshotPath)));
        return confirmRequired(QStringLiteral("snapshot"),
                               QStringLiteral("Deleting snapshot %1 cannot be undone.").arg(QFileInfo(snapshotPath).fileName()), summary);
    }
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("delete"));
    result.insert(QStringLiteral("snapshot"), snapshotEntry(QFileInfo(snapshotPath)));
    if (dryRun) {
        return ToolResult::ok(result);
    }
    if (!QFile::remove(snapshotPath)) {
        return ToolResult::error(QStringLiteral("Could not delete snapshot file: %1").arg(snapshotPath), result);
    }
    result.insert(QStringLiteral("deleted"), true);
    return ToolResult::ok(result);
}

ToolResult snapshotTool(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    return runMutation(QStringLiteral("snapshot"), args, [args, action](bool dryRun) -> ToolResult {
        if (action == QLatin1String("create")) {
            return snapshotCreate(args, dryRun);
        }
        if (action == QLatin1String("list")) {
            return snapshotList(args, dryRun);
        }
        if (action == QLatin1String("restore")) {
            return snapshotRestore(args, dryRun);
        }
        if (action == QLatin1String("delete")) {
            return snapshotDelete(args, dryRun);
        }
        return ToolResult::error(QStringLiteral("Unknown action \"%1\". Use create, list, restore or delete.").arg(action));
    });
}

// ---------------------------------------------------------------------------
// Schemas
// ---------------------------------------------------------------------------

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

QJsonObject boolProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("boolean"));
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

QJsonObject writeAnnotations(bool destructive)
{
    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false);
    annotations.insert(QStringLiteral("destructiveHint"), destructive);
    annotations.insert(QStringLiteral("idempotentHint"), false);
    annotations.insert(QStringLiteral("openWorldHint"), false);
    return annotations;
}

} // namespace

void registerProjectWriteTools(ToolRegistry &registry)
{
    {
        ToolDef def;
        def.name = QStringLiteral("project");
        def.title = QStringLiteral("Create, open, save and close projects");
        def.description = QStringLiteral(
            "Project lifecycle without dialogs. action \"new\" (optional profile, video_tracks, audio_tracks), "
            "\"open\" (path; reports missing_clips instead of prompting, refuses locked projects), "
            "\"save\" (optional path), \"save_as\" (path required), \"close\" (save:true saves first). "
            "Overwriting another file or discarding unsaved changes first returns a confirm_token; repeat the "
            "call with it to proceed. Supports dry_run and expected_revision.");
        QJsonObject properties;
        properties.insert(QStringLiteral("action"),
                          enumProp(QStringLiteral("What to do."),
                                   {QStringLiteral("info"), QStringLiteral("settings"), QStringLiteral("new"), QStringLiteral("open"),
                                    QStringLiteral("save"), QStringLiteral("save_as"), QStringLiteral("close")}));
        properties.insert(QStringLiteral("path"),
                          stringProp(QStringLiteral("Project file path (.kdenlive). Required for open and save_as; optional for save.")));
        properties.insert(QStringLiteral("profile"),
                          stringProp(QStringLiteral("Profile name/path for new projects; empty uses the configured default.")));
        properties.insert(QStringLiteral("video_tracks"), intProp(QStringLiteral("Video tracks for a new project."), 1, 32));
        properties.insert(QStringLiteral("audio_tracks"), intProp(QStringLiteral("Audio tracks for a new project."), 1, 32));
        properties.insert(QStringLiteral("save"), boolProp(QStringLiteral("For close: save before closing instead of discarding.")));
        def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
        def.annotations = writeAnnotations(true);
        def.handler = [](const QJsonObject &args) { return projectWriteTool(args); };
        registry.addTool(std::move(def));
    }
    {
        ToolDef def;
        def.name = QStringLiteral("snapshot");
        def.title = QStringLiteral("Project snapshots");
        def.description = QStringLiteral(
            "Safety copies of the project file in a .mcplive-snapshots folder next to it. action \"create\" "
            "(optional label; does not change the open project's path or modified state), \"list\", "
            "\"restore\" (id from list; replaces the project file and reopens it, keeping a .pre-restore copy), "
            "\"delete\" (id). Restore and delete first return a confirm_token; repeat the call with it. "
            "Supports dry_run and expected_revision.");
        QJsonObject properties;
        properties.insert(QStringLiteral("action"),
                          enumProp(QStringLiteral("What to do."),
                                   {QStringLiteral("create"), QStringLiteral("list"), QStringLiteral("restore"), QStringLiteral("delete")}));
        properties.insert(QStringLiteral("label"), stringProp(QStringLiteral("Optional label appended to a new snapshot's file name.")));
        properties.insert(QStringLiteral("id"), stringProp(QStringLiteral("Snapshot id from action \"list\" (snapshot:<name>).")));
        def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
        def.annotations = writeAnnotations(true);
        def.handler = [](const QJsonObject &args) { return snapshotTool(args); };
        registry.addTool(std::move(def));
    }
}

} // namespace Mcp
