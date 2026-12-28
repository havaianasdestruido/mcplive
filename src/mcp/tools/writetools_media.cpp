/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/writetools_media.h"

#include "bin/abstractprojectitem.h"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "mcp/permissions.h"
#include "mcp/transaction.h"
#include "undohelper.hpp"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <memory>

namespace Mcp {
namespace {

// ---------------------------------------------------------------------------
// Small helpers (mirrors writetools_bin.cpp conventions)
// ---------------------------------------------------------------------------

QString normalizeUuidString(QString value)
{
    value = value.trimmed();
    if (value.startsWith(QLatin1Char('{')) && value.endsWith(QLatin1Char('}'))) {
        value = value.mid(1, value.size() - 2);
    }
    return value.toLower();
}

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject boolProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

KdenliveDoc *currentDoc()
{
    return pCore ? pCore->currentDoc() : nullptr;
}

ToolResult codedError(const QString &code, const QString &message)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, structured);
}

ToolResult noProjectError(const QString &what)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("open"), false);
    structured.insert(QStringLiteral("code"), QStringLiteral("no_project"));
    return ToolResult::error(
        QStringLiteral("No project is open, so %1 cannot run. Open a project first (project tool action \"open\"/\"new\") and retry.").arg(what), structured);
}

QString binClipWireId(const std::shared_ptr<ProjectClip> &clip)
{
    const QString controlUuid = normalizeUuidString(clip->getControlUuid());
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

// Resolve "bin:<control_uuid>", "bin:<session id>" or a bare session id.
std::shared_ptr<ProjectClip> resolveBinClip(const QString &rawId)
{
    auto model = pCore ? pCore->projectItemModel() : nullptr;
    if (!model || rawId.isEmpty()) {
        return nullptr;
    }
    const QString bare = rawId.startsWith(QLatin1String("bin:")) ? rawId.mid(4) : rawId;
    if (auto clip = model->getClipByBinID(bare)) {
        return clip;
    }
    const QString wanted = normalizeUuidString(bare);
    for (const QString &binId : model->getAllClipIds()) {
        if (auto clip = model->getClipByBinID(binId)) {
            if (normalizeUuidString(clip->getControlUuid()) == wanted) {
                return clip;
            }
        }
    }
    return nullptr;
}

ToolResult staleBinId(const QString &rawId)
{
    return codedError(QStringLiteral("stale_id"),
                      QStringLiteral("No bin clip with id '%1' exists in the open project. Call bin_list to get current bin:<uuid> ids; ids from another "
                                     "project do not carry over.")
                          .arg(rawId));
}

// Allowed-roots gate with a teaching message. Returns empty when allowed.
ToolResult checkPathAllowed(const QString &path, const QString &argName)
{
    if (pathAllowed(path, false)) {
        return ToolResult::ok({});
    }
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), QStringLiteral("path_not_allowed"));
    structured.insert(QStringLiteral("path"), path);
    return ToolResult::error(QStringLiteral("Path '%1' (argument \"%2\") is outside the allowed roots for reading. Use a path under an allowed root "
                                            "(MCPLIVE_MCP_ROOTS; default: working directory + home) and retry.")
                                 .arg(path, argName),
                             structured);
}

// Apply property changes as one undoable step without the Bin widget
// (headless has none): same setProperties() path EditClipCommand uses.
void pushPropertyEdit(const std::shared_ptr<ProjectClip> &clip, const QMap<QString, QString> &oldProps, const QMap<QString, QString> &newProps,
                      const QString &label)
{
    Fun redo = [clip, newProps]() {
        clip->setProperties(newProps);
        return true;
    };
    Fun undo = [clip, oldProps]() {
        clip->setProperties(oldProps);
        return true;
    };
    pCore->undoStack()->push(new FunctionalUndoCommand(undo, redo, label));
}

// ---------------------------------------------------------------------------
// media_relink
// ---------------------------------------------------------------------------

struct RelinkPlan {
    std::shared_ptr<ProjectClip> clip;
    QString oldPath;
    QString newPath;
    QString warning;
};

QJsonObject relinkEntry(const RelinkPlan &plan, bool applied)
{
    QJsonObject entry;
    entry.insert(QStringLiteral("bin_id"), binClipWireId(plan.clip));
    entry.insert(QStringLiteral("name"), plan.clip->name());
    entry.insert(QStringLiteral("old_path"), plan.oldPath);
    entry.insert(QStringLiteral("new_path"), plan.newPath);
    entry.insert(QStringLiteral("applied"), applied);
    if (!plan.warning.isEmpty()) {
        entry.insert(QStringLiteral("warning"), plan.warning);
    }
    return entry;
}

// Find files named @p fileName under @p folder. Exact name match only:
// relinking to a differently-named file is the explicit path form.
QStringList findByFileName(const QString &folder, const QString &fileName, bool recursive)
{
    QStringList matches;
    const QDirIterator::IteratorFlags flags = recursive ? QDirIterator::Subdirectories : QDirIterator::NoIteratorFlags;
    QDirIterator it(folder, QDir::Files | QDir::Readable, flags);
    while (it.hasNext()) {
        const QString candidate = it.next();
        if (QFileInfo(candidate).fileName() == fileName) {
            matches.append(QDir::cleanPath(candidate));
        }
    }
    matches.sort();
    return matches;
}

ToolResult mediaRelink(const QJsonObject &args)
{
    return runMutation(QStringLiteral("media_relink"), args, [&args](bool dryRun) -> ToolResult {
        if (!currentDoc()) {
            return noProjectError(QStringLiteral("media_relink"));
        }
        const QString binId = args.value(QStringLiteral("bin_id")).toString().trimmed();
        const QString path = args.value(QStringLiteral("path")).toString().trimmed();
        const QString searchFolder = args.value(QStringLiteral("search_folder")).toString().trimmed();
        const bool allMissing = args.value(QStringLiteral("all_missing")).toBool(false);
        const bool recursive = args.value(QStringLiteral("recursive")).toBool(true);

        if (allMissing && !binId.isEmpty()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Pass either bin_id (one clip) or all_missing=true (every missing clip), not both."));
        }
        if (!path.isEmpty() && !searchFolder.isEmpty()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Pass either path (exact new file for bin_id) or search_folder (find by file name), not both."));
        }
        if (binId.isEmpty() && !allMissing) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Nothing to relink: pass bin_id with path or search_folder for one clip, or all_missing=true with "
                                             "search_folder for every missing clip. Call bin_list to see clip ids and which are missing."));
        }
        if (allMissing && searchFolder.isEmpty()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("all_missing=true needs search_folder: the folder to search (by file name) for the missing files."));
        }
        if (!binId.isEmpty() && path.isEmpty() && searchFolder.isEmpty()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("bin_id needs a target: pass path (exact new file) or search_folder (folder searched by file name)."));
        }

        // Collect target clips.
        QList<std::shared_ptr<ProjectClip>> targets;
        if (!binId.isEmpty()) {
            auto clip = resolveBinClip(binId);
            if (!clip) {
                return staleBinId(binId);
            }
            targets.append(clip);
        } else {
            auto model = pCore->projectItemModel();
            for (const QString &id : model->getAllClipIds()) {
                if (auto clip = model->getClipByBinID(id)) {
                    const auto status = clip->clipStatus();
                    if (status == FileStatus::StatusMissing || status == FileStatus::StatusProxyOnly) {
                        targets.append(clip);
                    }
                }
            }
        }

        // Validate paths against allowed roots before touching anything.
        if (!path.isEmpty()) {
            if (ToolResult denied = checkPathAllowed(path, QStringLiteral("path")); denied.isError) {
                return denied;
            }
        }
        QString cleanFolder;
        if (!searchFolder.isEmpty()) {
            cleanFolder = QDir::cleanPath(QFileInfo(searchFolder).absoluteFilePath());
            if (!QFileInfo(cleanFolder).isDir()) {
                return codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("search_folder '%1' is not an existing folder. Pass the folder that now contains the media files.")
                                      .arg(searchFolder));
            }
            if (ToolResult denied = checkPathAllowed(cleanFolder, QStringLiteral("search_folder")); denied.isError) {
                return denied;
            }
        }

        QJsonArray relinked;
        QJsonArray unresolved;
        for (const auto &clip : targets) {
            const QString oldPath = clip->url();
            QString newPath;
            if (!path.isEmpty()) {
                newPath = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
                if (!QFileInfo(newPath).isFile()) {
                    return codedError(QStringLiteral("invalid_argument"),
                                      QStringLiteral("path '%1' is not an existing file. Pass the exact new location of '%2', or use search_folder to find "
                                                     "it by name.")
                                          .arg(path, QFileInfo(oldPath).fileName()));
                }
            } else {
                const QString fileName = QFileInfo(oldPath).fileName();
                const QStringList matches = findByFileName(cleanFolder, fileName, recursive);
                if (matches.isEmpty()) {
                    QJsonObject entry;
                    entry.insert(QStringLiteral("bin_id"), binClipWireId(clip));
                    entry.insert(QStringLiteral("name"), clip->name());
                    entry.insert(QStringLiteral("old_path"), oldPath);
                    entry.insert(QStringLiteral("reason"),
                                 QStringLiteral("no file named '%1' found under %2%3").arg(fileName, cleanFolder, recursive ? QStringLiteral(" (recursive)") : QString()));
                    unresolved.append(entry);
                    continue;
                }
                if (matches.size() > 1) {
                    QJsonObject entry;
                    entry.insert(QStringLiteral("bin_id"), binClipWireId(clip));
                    entry.insert(QStringLiteral("name"), clip->name());
                    entry.insert(QStringLiteral("old_path"), oldPath);
                    entry.insert(QStringLiteral("reason"), QStringLiteral("ambiguous: %1 files named '%2'; relink this clip explicitly with bin_id + path")
                                                               .arg(matches.size())
                                                               .arg(fileName));
                    QJsonArray candidates;
                    for (const QString &match : matches) {
                        candidates.append(match);
                    }
                    entry.insert(QStringLiteral("candidates"), candidates);
                    unresolved.append(entry);
                    continue;
                }
                newPath = matches.first();
            }
            if (newPath == QDir::cleanPath(oldPath)) {
                QJsonObject entry;
                entry.insert(QStringLiteral("bin_id"), binClipWireId(clip));
                entry.insert(QStringLiteral("name"), clip->name());
                entry.insert(QStringLiteral("old_path"), oldPath);
                entry.insert(QStringLiteral("reason"), QStringLiteral("already pointing at this file; nothing to relink"));
                unresolved.append(entry);
                continue;
            }

            RelinkPlan plan{clip, oldPath, newPath, QString()};
            // Same guard the GUI dialog applies, as a warning instead:
            // a shorter replacement can break timeline instances.
            if (clip->isIncludedInTimeline()) {
                std::unique_ptr<Mlt::Producer> replacement(new Mlt::Producer(pCore->getProjectProfile(), newPath.toUtf8().constData()));
                if (replacement->is_valid() && replacement->get_length() > 0 &&
                    replacement->get_length() < static_cast<int>(clip->frameDuration())) {
                    plan.warning = QStringLiteral("replacement is %1 frames shorter than the original (%2); timeline instances beyond its end may break")
                                       .arg(static_cast<int>(clip->frameDuration()) - replacement->get_length())
                                       .arg(static_cast<int>(clip->frameDuration()));
                }
            }

            if (!dryRun) {
                // Mirror Bin::replaceSingleClip property sets exactly.
                QMap<QString, QString> oldProps;
                oldProps.insert(QStringLiteral("resource"), oldPath);
                oldProps.insert(QStringLiteral("kdenlive:originalurl"), oldPath);
                oldProps.insert(QStringLiteral("kdenlive:clipname"), clip->clipName());
                oldProps.insert(QStringLiteral("kdenlive:proxy"), clip->getProducerProperty(QStringLiteral("kdenlive:proxy")));
                oldProps.insert(QStringLiteral("_fullreload"), QStringLiteral("1"));
                QMap<QString, QString> newProps;
                newProps.insert(QStringLiteral("resource"), newPath);
                newProps.insert(QStringLiteral("kdenlive:originalurl"), newPath);
                newProps.insert(QStringLiteral("kdenlive:clipname"), QFileInfo(newPath).fileName());
                newProps.insert(QStringLiteral("kdenlive:proxy"), QStringLiteral("-"));
                newProps.insert(QStringLiteral("_fullreload"), QStringLiteral("1"));
                pushPropertyEdit(clip, oldProps, newProps, QStringLiteral("Relink Clip"));
            }
            relinked.append(relinkEntry(plan, !dryRun));
        }

        QJsonObject out;
        out.insert(QStringLiteral("relinked"), relinked);
        out.insert(QStringLiteral("relinked_count"), relinked.size());
        out.insert(QStringLiteral("unresolved"), unresolved);
        out.insert(QStringLiteral("unresolved_count"), unresolved.size());
        if (targets.isEmpty()) {
            out.insert(QStringLiteral("note"), QStringLiteral("No missing clips in the project; nothing to relink."));
        }
        return ToolResult::ok(out);
    });
}

// ---------------------------------------------------------------------------
// media_proxy
// ---------------------------------------------------------------------------

QJsonObject proxyEntry(const std::shared_ptr<ProjectClip> &clip)
{
    QJsonObject entry;
    entry.insert(QStringLiteral("bin_id"), binClipWireId(clip));
    entry.insert(QStringLiteral("name"), clip->name());
    entry.insert(QStringLiteral("status"), clipStatusName(clip->clipStatus()));
    entry.insert(QStringLiteral("supports_proxy"), clip->supportsProxy());
    entry.insert(QStringLiteral("has_proxy"), clip->hasProxy());
    const QString proxyPath = clip->getProducerProperty(QStringLiteral("kdenlive:proxy"));
    entry.insert(QStringLiteral("proxy_path"), (proxyPath.isEmpty() || proxyPath == QLatin1String("-")) ? QString() : proxyPath);
    entry.insert(QStringLiteral("proxy_file_exists"), !proxyPath.isEmpty() && proxyPath != QLatin1String("-") && QFileInfo::exists(proxyPath));
    return entry;
}

ToolResult mediaProxy(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString(QStringLiteral("status")).trimmed().toLower();
    if (action == QLatin1String("status")) {
        // Read-only: still permission-gated by runMutation in read-only
        // mode? No — status must work read-only, so bypass runMutation
        // but keep the no-project check. checkPermission treats unknown
        // tools as mutations; status is handled before that gate here
        // and mutates nothing.
        if (!currentDoc()) {
            return noProjectError(QStringLiteral("media_proxy"));
        }
        const QString binId = args.value(QStringLiteral("bin_id")).toString().trimmed();
        QJsonArray clips;
        if (!binId.isEmpty()) {
            auto clip = resolveBinClip(binId);
            if (!clip) {
                return staleBinId(binId);
            }
            clips.append(proxyEntry(clip));
        } else {
            auto model = pCore->projectItemModel();
            for (const QString &id : model->getAllClipIds()) {
                if (auto clip = model->getClipByBinID(id)) {
                    clips.append(proxyEntry(clip));
                }
            }
        }
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("status"));
        out.insert(QStringLiteral("project_proxy_enabled"), currentDoc()->useProxy());
        out.insert(QStringLiteral("clips"), clips);
        return ToolResult::ok(out);
    }
    if (action != QLatin1String("enable") && action != QLatin1String("disable")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown media_proxy action '%1'. Use status, enable or disable.").arg(action));
    }
    return runMutation(QStringLiteral("media_proxy"), args, [&args, action](bool dryRun) -> ToolResult {
        KdenliveDoc *doc = currentDoc();
        if (!doc) {
            return noProjectError(QStringLiteral("media_proxy"));
        }
        const QString binId = args.value(QStringLiteral("bin_id")).toString().trimmed();
        const bool all = args.value(QStringLiteral("all")).toBool(false);
        if (binId.isEmpty() && !all) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("media_proxy %1 needs a target: pass bin_id for one clip or all=true for every proxy-capable clip. "
                                             "Call media_proxy action \"status\" to see clips and their proxy state.")
                                  .arg(action));
        }
        QList<std::shared_ptr<ProjectClip>> targets;
        if (!binId.isEmpty()) {
            auto clip = resolveBinClip(binId);
            if (!clip) {
                return staleBinId(binId);
            }
            targets.append(clip);
        } else {
            auto model = pCore->projectItemModel();
            for (const QString &id : model->getAllClipIds()) {
                if (auto clip = model->getClipByBinID(id)) {
                    targets.append(clip);
                }
            }
        }

        const bool enable = action == QLatin1String("enable");
        QJsonArray changed;
        QJsonArray skipped;
        for (const auto &clip : targets) {
            auto skip = [&skipped, &clip](const QString &reason) {
                QJsonObject entry;
                entry.insert(QStringLiteral("bin_id"), binClipWireId(clip));
                entry.insert(QStringLiteral("name"), clip->name());
                entry.insert(QStringLiteral("reason"), reason);
                skipped.append(entry);
            };
            if (enable) {
                if (!clip->supportsProxy()) {
                    skip(QStringLiteral("clip type does not support proxies"));
                    continue;
                }
                if (!clip->statusReady()) {
                    skip(QStringLiteral("clip is %1, not ready; relink or wait for loading first").arg(clipStatusName(clip->clipStatus())));
                    continue;
                }
                if (clip->hasProxy()) {
                    skip(QStringLiteral("proxy already enabled"));
                    continue;
                }
                // Same target path the GUI computes: cache dir + hash +
                // configured extension (doc property, .mp4 fallback
                // matching the default proxy profile family).
                bool ok = false;
                const QDir cacheDir = doc->getCacheDir(CacheProxy, &ok);
                if (!ok) {
                    return codedError(QStringLiteral("proxy_unavailable"),
                                      QStringLiteral("Proxy cache folder is unavailable for this project, so no proxy can be generated. Save the project "
                                                     "first, then retry."));
                }
                QString extension = doc->getDocumentProperty(QStringLiteral("proxyextension"));
                if (extension.isEmpty()) {
                    extension = QStringLiteral("mp4");
                }
                const QString proxyPath = QDir::cleanPath(cacheDir.absoluteFilePath(clip->hash() + QLatin1Char('.') + extension));
                if (!dryRun) {
                    QMap<QString, QString> oldProps;
                    oldProps.insert(QStringLiteral("kdenlive:proxy"), QStringLiteral("-"));
                    QMap<QString, QString> newProps;
                    newProps.insert(QStringLiteral("kdenlive:proxy"), proxyPath);
                    pushPropertyEdit(clip, oldProps, newProps, QStringLiteral("Add Proxy Clip"));
                }
                QJsonObject entry = proxyEntry(clip);
                entry.insert(QStringLiteral("proxy_path"), proxyPath);
                entry.insert(QStringLiteral("generation"), dryRun ? QStringLiteral("would_start") : QStringLiteral("started"));
                changed.append(entry);
            } else {
                if (!clip->hasProxy()) {
                    skip(QStringLiteral("proxy not enabled on this clip"));
                    continue;
                }
                if (!dryRun) {
                    QMap<QString, QString> oldProps;
                    oldProps.insert(QStringLiteral("kdenlive:proxy"), clip->getProducerProperty(QStringLiteral("kdenlive:proxy")));
                    QMap<QString, QString> newProps;
                    newProps.insert(QStringLiteral("kdenlive:proxy"), QStringLiteral("-"));
                    newProps.insert(QStringLiteral("resource"), clip->url());
                    pushPropertyEdit(clip, oldProps, newProps, QStringLiteral("Remove Proxy Clip"));
                }
                QJsonObject entry = proxyEntry(clip);
                entry.insert(QStringLiteral("note"), QStringLiteral("proxy detached; the generated file stays in the cache"));
                changed.append(entry);
            }
        }
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("changed"), changed);
        out.insert(QStringLiteral("changed_count"), changed.size());
        out.insert(QStringLiteral("skipped"), skipped);
        out.insert(QStringLiteral("skipped_count"), skipped.size());
        if (enable && !doc->useProxy()) {
            out.insert(QStringLiteral("note"),
                       QStringLiteral("Project proxy mode is off (enableproxy); proxies generate but the timeline keeps using originals until it is "
                                      "enabled in project settings."));
        }
        return ToolResult::ok(out);
    });
}

} // namespace

void registerMediaWriteTools(ToolRegistry &registry)
{
    {
        QJsonObject properties;
        properties.insert(QStringLiteral("bin_id"), stringProp(QStringLiteral("Bin clip id (bin:<uuid> from bin_list) to relink. Omit with all_missing.")));
        properties.insert(QStringLiteral("path"), stringProp(QStringLiteral("Exact new file path for bin_id. Mutually exclusive with search_folder.")));
        properties.insert(QStringLiteral("search_folder"),
                          stringProp(QStringLiteral("Folder searched by exact file name (for bin_id, or for every missing clip with all_missing).")));
        properties.insert(QStringLiteral("all_missing"), boolProp(QStringLiteral("Relink every missing/proxy-only clip by file name under search_folder.")));
        properties.insert(QStringLiteral("recursive"), boolProp(QStringLiteral("Search subfolders too (default true).")));
        ToolDef def;
        def.name = QStringLiteral("media_relink");
        def.title = QStringLiteral("Relink media");
        def.description = QStringLiteral("Point bin clips at their new file locations: one clip via bin_id + path, one clip found by name via bin_id + "
                                         "search_folder, or all missing clips via all_missing + search_folder. Ambiguous name matches are reported with "
                                         "candidates, never guessed. One undo step; dry_run previews the plan.");
        def.inputSchema = mutationArgsSchema(properties, {});
        def.annotations.insert(QStringLiteral("readOnlyHint"), false);
        def.annotations.insert(QStringLiteral("destructiveHint"), false);
        def.handler = [](const QJsonObject &args) { return mediaRelink(args); };
        registry.addTool(def);
    }
    {
        QJsonObject properties;
        QJsonObject actionProp = stringProp(QStringLiteral("status: report proxy state. enable: generate+attach proxies. disable: detach proxies."));
        QJsonArray actions;
        actions.append(QStringLiteral("status"));
        actions.append(QStringLiteral("enable"));
        actions.append(QStringLiteral("disable"));
        actionProp.insert(QStringLiteral("enum"), actions);
        properties.insert(QStringLiteral("action"), actionProp);
        properties.insert(QStringLiteral("bin_id"), stringProp(QStringLiteral("Bin clip id (bin:<uuid>). Omit for status of all clips, or with all=true.")));
        properties.insert(QStringLiteral("all"), boolProp(QStringLiteral("Apply enable/disable to every proxy-capable clip.")));
        ToolDef def;
        def.name = QStringLiteral("media_proxy");
        def.title = QStringLiteral("Proxy media");
        def.description = QStringLiteral("Inspect, enable or disable proxy clips. Enable starts upstream proxy generation into the project cache; "
                                         "disable detaches the proxy (file stays cached). Status works read-only; enable/disable are one undo step.");
        def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
        def.annotations.insert(QStringLiteral("readOnlyHint"), false);
        def.annotations.insert(QStringLiteral("destructiveHint"), false);
        def.handler = [](const QJsonObject &args) { return mediaProxy(args); };
        registry.addTool(def);
    }
}

} // namespace Mcp
