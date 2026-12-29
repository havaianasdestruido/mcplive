/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "permissions.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QMutex>
#include <QMutexLocker>
#include <QRandomGenerator>
#include <QStringList>

#include <KConfigGroup>
#include <KSharedConfig>

namespace
{

QMutex &stateMutex()
{
    static QMutex mutex;
    return mutex;
}

struct ConfirmToken {
    QString tool;
    // Hash of the canonical arguments the token was issued for; empty
    // for tokens issued via issueConfirmToken() against a tool summary
    // (bound to the tool only).
    QByteArray argsHash;
    QJsonObject summary;
    qint64 expiresAtMs = 0;
};

QHash<QString, ConfirmToken> &confirmTokens()
{
    static QHash<QString, ConfirmToken> tokens;
    return tokens;
}

int confirmTtlSeconds()
{
    bool ok = false;
    const int ttl = qEnvironmentVariableIntValue("MCPLIVE_MCP_CONFIRM_TTL_SECONDS", &ok);
    if (!ok || ttl <= 0) {
        return 300;
    }
    return qBound(10, ttl, 3600);
}

// Canonical JSON for hashing/binding: QJsonDocument::Compact on an
// object is deterministic for equal objects (keys are stored sorted by
// Qt's JSON implementation), which is all the binding needs.
QByteArray argsBindingHash(const QString &tool, const QJsonObject &args)
{
    QJsonObject bound = args;
    bound.remove(QStringLiteral("confirm_token"));
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(tool.toUtf8());
    hash.addData(QJsonDocument(bound).toJson(QJsonDocument::Compact));
    return hash.result();
}

QString mintToken(const QString &tool, const QByteArray &argsHash, const QJsonObject &summary)
{
    QMutexLocker locker(&stateMutex());
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Purge expired tokens and bound the table: a client minting tokens
    // in a loop must not grow memory without limit.
    QHash<QString, ConfirmToken> &tokens = confirmTokens();
    for (auto it = tokens.begin(); it != tokens.end();) {
        if (it.value().expiresAtMs <= now) {
            it = tokens.erase(it);
        } else {
            ++it;
        }
    }
    while (tokens.size() >= 256) {
        tokens.erase(tokens.begin());
    }
    QString token;
    do {
        token = QStringLiteral("confirm-")
            + QString::number(QRandomGenerator::system()->generate64(), 16).rightJustified(16, QLatin1Char('0'))
            + QString::number(QRandomGenerator::system()->generate64(), 16).rightJustified(16, QLatin1Char('0'));
    } while (tokens.contains(token));
    ConfirmToken record;
    record.tool = tool;
    record.argsHash = argsHash;
    record.summary = summary;
    record.expiresAtMs = now + static_cast<qint64>(confirmTtlSeconds()) * 1000;
    tokens.insert(token, record);
    return token;
}

// Consume a token: single-use even when validation fails, so a leaked
// or guessed token cannot be probed repeatedly.
bool consumeToken(const QString &token, const QString &tool, const QJsonObject &args, QString &reason)
{
    QMutexLocker locker(&stateMutex());
    QHash<QString, ConfirmToken> &tokens = confirmTokens();
    const auto it = tokens.find(token);
    if (it == tokens.end()) {
        reason = QStringLiteral("unknown or already used");
        return false;
    }
    const ConfirmToken record = it.value();
    tokens.erase(it);
    if (record.expiresAtMs <= QDateTime::currentMSecsSinceEpoch()) {
        reason = QStringLiteral("expired");
        return false;
    }
    if (record.tool != tool) {
        reason = QStringLiteral("issued for a different tool");
        return false;
    }
    if (!record.argsHash.isEmpty() && record.argsHash != argsBindingHash(tool, args)) {
        reason = QStringLiteral("arguments differ from the confirmed call");
        return false;
    }
    return true;
}

// --- Tool classification -------------------------------------------------
// The gate must classify without a registry of annotations (the
// transaction framework calls it with just name+args), so it keys off
// the Phase 1/2 tool and action vocabulary. Unknown tools fail closed
// in ReadOnly; in Edit/Full they are allowed unless they look
// destructive, because new write tools should not need a permissions
// edit to work -- but a new *destructive* action name must be added
// here (or carry a confirm_token flow of its own).

bool isReadAction(const QString &action)
{
    static const QStringList readActions = {
        QStringLiteral("info"),    QStringLiteral("settings"), QStringLiteral("list"),
        QStringLiteral("get"),     QStringLiteral("presets"),  QStringLiteral("status"),
        QStringLiteral("probe"),   QStringLiteral("find"),     QStringLiteral("preview"),
        QStringLiteral("qc"),      QStringLiteral("validate"), QStringLiteral("preset_list"),
        QStringLiteral("loudness_measure"), QStringLiteral("backends"), QStringLiteral("result"), QStringLiteral("set_playhead"), QStringLiteral("set_selection"), QStringLiteral("play"), QStringLiteral("pause"),
    };
    return readActions.contains(action);
}

bool isDestructiveAction(const QString &action)
{
    if (action.startsWith(QLatin1String("remove")) || action == QLatin1String("extract_audio")) {
        return true;
    }
    static const QStringList destructiveActions = {
        QStringLiteral("delete"),  QStringLiteral("remove"),   QStringLiteral("close"),
        QStringLiteral("restore"), QStringLiteral("overwrite"), QStringLiteral("purge"),
        QStringLiteral("clear"),   QStringLiteral("extract"),  QStringLiteral("lift"),
    };
    return destructiveActions.contains(action);
}

bool isReadTool(const QString &tool, const QString &action)
{
    static const QStringList pureReadTools = {
        QStringLiteral("app_status"),      QStringLiteral("bin_list"),   QStringLiteral("media_probe"),
        QStringLiteral("timeline_get"),    QStringLiteral("clip_get"),   QStringLiteral("timeline_find"),
        QStringLiteral("effects_catalog"), QStringLiteral("preview_frame"), QStringLiteral("contact_sheet"),
        QStringLiteral("waveform"), QStringLiteral("qc_report"), QStringLiteral("media_analyze"), QStringLiteral("render_validate"), QStringLiteral("render_presets"),
    };
    if (pureReadTools.contains(tool)) {
        return true;
    }
    // Compound tools: read only for their read actions. An absent
    // action on a compound tool is treated as a mutation (fail closed
    // in ReadOnly); the tool's own validation will reject it anyway.
    static const QStringList compoundTools = {
        QStringLiteral("project"), QStringLiteral("sequences"), QStringLiteral("render"),
        QStringLiteral("history"), QStringLiteral("snapshot"),  QStringLiteral("guides"),
        QStringLiteral("jobs"),    QStringLiteral("effect_edit"), QStringLiteral("transition_edit"),
        QStringLiteral("keyframes"), QStringLiteral("title_edit"), QStringLiteral("subtitles"),
        QStringLiteral("audio_edit"), QStringLiteral("media_proxy"), QStringLiteral("monitor"), QStringLiteral("edit_workflow"), QStringLiteral("interchange"), QStringLiteral("transcribe"),
    };
    if (compoundTools.contains(tool)) {
        return isReadAction(action);
    }
    return false;
}

bool isDestructive(const QString &tool, const QString &action, const QJsonObject &args)
{
    if (isDestructiveAction(action)) {
        // Closing is only destructive when unsaved changes would be
        // lost; the caller says so explicitly. Without the flag, be
        // conservative and still confirm.
        if (action == QStringLiteral("close") && args.value(QStringLiteral("discard_changes")).toBool(false) == false
            && args.contains(QStringLiteral("discard_changes"))) {
            return false;
        }
        return true;
    }
    // Whole-tool destructive shapes without an action discriminator.
    static const QStringList destructiveTools = {
        QStringLiteral("clip_remove"), QStringLiteral("bin_remove"), QStringLiteral("sequence_delete"),
    };
    if (destructiveTools.contains(tool)) {
        return true;
    }
    // Overwriting an existing file via render/interchange is destructive
    // and goes through the real confirm_token/elicitation flow (Phase 7
    // security audit: presence of any token string used to suffice).
    if ((tool == QLatin1String("render") && action == QLatin1String("start")) ||
        (tool == QLatin1String("interchange") && action == QLatin1String("export_otio"))) {
        if (!args.value(QStringLiteral("overwrite")).toBool(false)) {
            return false;
        }
        const QString target = args.value(QStringLiteral("output_path")).toString();
        return !target.isEmpty() && QFileInfo::exists(target);
    }
    return false;
}

// --- Allowed roots -------------------------------------------------------

QStringList configuredRoots(bool write)
{
    const char *specific = write ? "MCPLIVE_MCP_WRITE_ROOTS" : "MCPLIVE_MCP_READ_ROOTS";
    QString value = qEnvironmentVariable(specific);
    if (value.isEmpty()) {
        value = qEnvironmentVariable("MCPLIVE_MCP_ROOTS");
    }
    QStringList roots;
    if (!value.isEmpty()) {
        const QStringList parts = value.split(QDir::listSeparator(), Qt::SkipEmptyParts);
        for (const QString &part : parts) {
            const QString trimmed = part.trimmed();
            if (!trimmed.isEmpty()) {
                roots.append(trimmed);
            }
        }
    }
    if (roots.isEmpty()) {
        // Documented default (see header): working directory + home.
        roots.append(QDir::currentPath());
        roots.append(QDir::homePath());
    }
    return roots;
}

// Canonical form for comparison: absolute, "." / ".." collapsed, and
// symlinks resolved for the deepest existing ancestor (the tail of a
// not-yet-created save target cannot be resolved, but its parent can,
// which is what stops a symlinked directory escaping the roots).
QString canonicalForComparison(const QString &path)
{
    QString absolute = QFileInfo(path).isAbsolute() ? QDir::cleanPath(path)
                                                    : QDir::cleanPath(QDir::current().absoluteFilePath(path));
    QString tail;
    QString probe = absolute;
    while (true) {
        const QFileInfo info(probe);
        if (info.exists()) {
            const QString canonical = info.canonicalFilePath();
            if (!canonical.isEmpty()) {
                return tail.isEmpty() ? canonical : QDir::cleanPath(canonical + QLatin1Char('/') + tail);
            }
            break;
        }
        const int slash = probe.lastIndexOf(QLatin1Char('/'));
        if (slash <= 0) {
            break;
        }
        tail = tail.isEmpty() ? probe.mid(slash + 1) : probe.mid(slash + 1) + QLatin1Char('/') + tail;
        probe = probe.left(slash);
    }
    return absolute;
}

bool isInsideRoot(const QString &canonicalPath, const QString &canonicalRoot)
{
    if (canonicalPath == canonicalRoot) {
        return true;
    }
    QString root = canonicalRoot;
    if (!root.endsWith(QLatin1Char('/'))) {
        root += QLatin1Char('/');
    }
    return canonicalPath.startsWith(root);
}

// Path-looking arguments, checked centrally. Values that are not
// strings (ids, frames) are ignored; arrays of strings are checked
// element-wise (bin_import paths).
struct PathArg {
    QString key;
    QString path;
};

QList<PathArg> pathArguments(const QJsonObject &args)
{
    static const QStringList pathKeys = {
        QStringLiteral("path"),       QStringLiteral("file"),        QStringLiteral("file_path"),
        QStringLiteral("filepath"),   QStringLiteral("output_path"), QStringLiteral("output"),
        QStringLiteral("destination"), QStringLiteral("source"),     QStringLiteral("source_path"),
        QStringLiteral("directory"),  QStringLiteral("folder_path"), QStringLiteral("archive_path"),
    };
    static const QStringList pathListKeys = {
        QStringLiteral("paths"), QStringLiteral("files"), QStringLiteral("sources"),
    };
    QList<PathArg> found;
    for (const QString &key : pathKeys) {
        const QJsonValue value = args.value(key);
        if (value.isString() && !value.toString().isEmpty()) {
            found.append({key, value.toString()});
        }
    }
    for (const QString &key : pathListKeys) {
        const QJsonValue value = args.value(key);
        if (value.isArray()) {
            for (const QJsonValue &entry : value.toArray()) {
                if (entry.isString() && !entry.toString().isEmpty()) {
                    found.append({key, entry.toString()});
                }
            }
        }
    }
    return found;
}

bool writesPaths(const QString &tool, const QString &action)
{
    // Reads that take a path: opening/probing/importing reads the file
    // (import copies nothing until a save). Everything else that takes
    // a path is assumed to write it.
    if (tool == QStringLiteral("media_probe") || tool == QStringLiteral("bin_import")) {
        return false;
    }
    static const QStringList readPathActions = {
        QStringLiteral("open"), QStringLiteral("import"), QStringLiteral("probe"), QStringLiteral("load"),
    };
    return !readPathActions.contains(action) && !isReadAction(action);
}

// --- Audit ---------------------------------------------------------------

QJsonValue summarizeValue(const QString &key, const QJsonValue &value, int depth)
{
    const QString lowerKey = key.toLower();
    if (lowerKey.contains(QStringLiteral("token")) || lowerKey.contains(QStringLiteral("password"))
        || lowerKey.contains(QStringLiteral("secret")) || lowerKey.contains(QStringLiteral("authorization"))) {
        return QStringLiteral("<redacted>");
    }
    if (value.isString()) {
        QString text = value.toString();
        if (text.size() > 200) {
            text = text.left(200) + QStringLiteral("...");
        }
        return text;
    }
    if (value.isObject() && depth < 3) {
        QJsonObject summarized;
        const QJsonObject object = value.toObject();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            summarized.insert(it.key(), summarizeValue(it.key(), it.value(), depth + 1));
        }
        return summarized;
    }
    if (value.isArray() && depth < 3) {
        QJsonArray summarized;
        const QJsonArray array = value.toArray();
        const int limit = qMin(array.size(), 20);
        for (int i = 0; i < limit; ++i) {
            summarized.append(summarizeValue(key, array.at(i), depth + 1));
        }
        if (array.size() > limit) {
            summarized.append(QStringLiteral("... (%1 more)").arg(array.size() - limit));
        }
        return summarized;
    }
    if (value.isObject() || value.isArray()) {
        return QStringLiteral("<nested>");
    }
    return value;
}

QJsonObject summarizeArgs(const QJsonObject &args)
{
    QJsonObject summarized;
    for (auto it = args.constBegin(); it != args.constEnd(); ++it) {
        summarized.insert(it.key(), summarizeValue(it.key(), it.value(), 0));
    }
    return summarized;
}

} // namespace

namespace Mcp
{

namespace
{

std::optional<PermissionMode> &modeOverride()
{
    static std::optional<PermissionMode> overrideMode;
    return overrideMode;
}

// Parse a mode string from env/setting. Empty means "not configured"
// (nullopt); a non-empty unrecognized value fails closed to ReadOnly.
std::optional<PermissionMode> parsePermissionMode(const QString &rawValue, const char *source)
{
    const QString value = rawValue.trimmed().toLower();
    if (value.isEmpty()) {
        return std::nullopt;
    }
    if (value == QStringLiteral("edit")) {
        return PermissionMode::Edit;
    }
    if (value == QStringLiteral("read-only") || value == QStringLiteral("readonly")
        || value == QStringLiteral("read_only")) {
        return PermissionMode::ReadOnly;
    }
    if (value == QStringLiteral("full")) {
        return PermissionMode::Full;
    }
    // Fail closed: a typo in the mode must never widen access.
    static QString lastWarned;
    const QString warningKey = QString::fromLatin1(source) + QLatin1Char(':') + value;
    if (lastWarned != warningKey) {
        lastWarned = warningKey;
        qWarning("mcplive MCP: unknown permission mode '%s' from %s; falling back to read-only",
                 qPrintable(value), source);
    }
    return PermissionMode::ReadOnly;
}

} // namespace

namespace
{
thread_local bool g_elicitationConfirmed = false;
} // namespace

bool elicitationConfirmedForCurrentCall()
{
    return g_elicitationConfirmed;
}

void setElicitationConfirmedForCurrentCall(bool confirmed)
{
    g_elicitationConfirmed = confirmed;
}

void setPermissionModeOverride(std::optional<PermissionMode> mode)
{
    QMutexLocker locker(&stateMutex());
    modeOverride() = mode;
}

PermissionMode permissionMode()
{
    // 1. Environment (headless/CI) always wins.
    if (const auto fromEnv = parsePermissionMode(qEnvironmentVariable("MCPLIVE_MCP_PERMISSIONS"),
                                                 "MCPLIVE_MCP_PERMISSIONS")) {
        return *fromEnv;
    }
    // 2. In-process override (GUI menu toggle).
    {
        QMutexLocker locker(&stateMutex());
        if (modeOverride().has_value()) {
            return *modeOverride();
        }
    }
    // 3. Persisted GUI setting: KConfig group "mcp", entry
    //    "mcpPermissionMode" (A3 defines the kcfg entry / writes it).
    const KConfigGroup group(KSharedConfig::openConfig(), QStringLiteral("mcp"));
    if (const auto fromSetting = parsePermissionMode(group.readEntry(QStringLiteral("mcpPermissionMode"), QString()),
                                                     "the mcpPermissionMode setting")) {
        return *fromSetting;
    }
    // 4. Headless default.
    return PermissionMode::Edit;
}

QString permissionModeName(PermissionMode mode)
{
    switch (mode) {
    case PermissionMode::ReadOnly:
        return QStringLiteral("read-only");
    case PermissionMode::Edit:
        return QStringLiteral("edit");
    case PermissionMode::Full:
        return QStringLiteral("full");
    }
    return QStringLiteral("read-only");
}

bool pathAllowed(const QString &path, bool write)
{
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    // No URL/protocol paths: tools take local files only. A Windows
    // drive letter ("C:/...") is the one colon form that is a path.
    const int schemeEnd = trimmed.indexOf(QStringLiteral("://"));
    if (schemeEnd > 0) {
        return false;
    }
    if (permissionMode() == PermissionMode::Full) {
        return true;
    }
    const QString canonical = canonicalForComparison(trimmed);
    const QStringList roots = configuredRoots(write);
    for (const QString &root : roots) {
        if (isInsideRoot(canonical, canonicalForComparison(root))) {
            return true;
        }
    }
    return false;
}

QString issueConfirmToken(const QString &tool, const QJsonObject &summary)
{
    return mintToken(tool, QByteArray(), summary);
}

namespace
{
ConfirmationHook &confirmationHook()
{
    static ConfirmationHook hook;
    return hook;
}
} // namespace

void setConfirmationHook(ConfirmationHook hook)
{
    confirmationHook() = std::move(hook);
}

bool confirmationWouldBeRequired(const QString &tool, const QJsonObject &args)
{
    if (permissionMode() == PermissionMode::ReadOnly) {
        return false; // refused as permission_denied; never elicit for it
    }
    const QString action = args.value(QStringLiteral("action")).toString();
    if (isReadTool(tool, action) || !isDestructive(tool, action, args)) {
        return false;
    }
    if (args.value(QStringLiteral("dry_run")).toBool(false)) {
        return false; // a dry run mutates nothing; never ask the user
    }
    return args.value(QStringLiteral("confirm_token")).toString().isEmpty();
}

QJsonObject confirmationSummary(const QJsonObject &args)
{
    return summarizeArgs(args);
}

bool checkPermission(const QString &tool, const QJsonObject &args, ToolResult &error)
{
    const PermissionMode mode = permissionMode();
    const QString action = args.value(QStringLiteral("action")).toString();
    const bool readOnlyCall = isReadTool(tool, action);
    const bool destructive = !readOnlyCall && isDestructive(tool, action, args);

    auto refuse = [&error, &tool, mode](const QString &code, const QString &message, QJsonObject structured) {
        structured.insert(QStringLiteral("code"), code);
        structured.insert(QStringLiteral("tool"), tool);
        structured.insert(QStringLiteral("permission_mode"), permissionModeName(mode));
        error = ToolResult::error(message, structured);
        return false;
    };

    if (!readOnlyCall && mode == PermissionMode::ReadOnly) {
        return refuse(QStringLiteral("permission_denied"),
                      QStringLiteral("Permission denied: this MCP session is read-only (MCPLIVE_MCP_PERMISSIONS), "
                                     "so '%1' cannot mutate the project. Restart the server with "
                                     "MCPLIVE_MCP_PERMISSIONS=edit to allow edits.")
                          .arg(tool),
                      QJsonObject());
    }

    // Filesystem reach, checked centrally for every path argument.
    const bool write = !readOnlyCall && writesPaths(tool, action);
    for (const PathArg &pathArg : pathArguments(args)) {
        if (!pathAllowed(pathArg.path, write)) {
            QJsonObject structured;
            structured.insert(QStringLiteral("argument"), pathArg.key);
            structured.insert(QStringLiteral("path"), pathArg.path);
            QJsonArray roots;
            for (const QString &root : configuredRoots(write)) {
                roots.append(root);
            }
            structured.insert(QStringLiteral("allowed_roots"), roots);
            return refuse(QStringLiteral("outside_allowed_roots"),
                          QStringLiteral("Path '%1' is outside the allowed roots for %2. Use a path inside one of "
                                         "the allowed roots, or restart the server with MCPLIVE_MCP_ROOTS "
                                         "covering it (or MCPLIVE_MCP_PERMISSIONS=full).")
                              .arg(pathArg.path, write ? QStringLiteral("writing") : QStringLiteral("reading")),
                          structured);
        }
    }

    if (destructive) {
        const QString presented = args.value(QStringLiteral("confirm_token")).toString();
        if (presented.isEmpty() && confirmationHook() && !args.value(QStringLiteral("dry_run")).toBool(false)) {
            const QJsonObject summary = summarizeArgs(args);
            const ConfirmationOutcome outcome = confirmationHook()(tool, args, summary);
            if (outcome == ConfirmationOutcome::Confirmed) {
                setElicitationConfirmedForCurrentCall(true);
                return true;
            }
            if (outcome == ConfirmationOutcome::Declined) {
                QJsonObject structured;
                structured.insert(QStringLiteral("confirmation_declined"), true);
                structured.insert(QStringLiteral("summary"), summary);
                return refuse(QStringLiteral("confirmation_declined"),
                              QStringLiteral("Confirmation declined: the user did not approve the destructive "
                                             "'%1' operation, so nothing was changed. Do not retry without "
                                             "the user asking for it again.")
                                  .arg(tool),
                              structured);
            }
            // Unavailable: fall through to the confirm_token flow below.
        }
        if (presented.isEmpty()) {
            // First call: issue the token plus the summary to show the
            // user. Nothing has been mutated.
            QJsonObject summary = summarizeArgs(args);
            const QString token = mintToken(tool, argsBindingHash(tool, args), summary);
            QJsonObject structured;
            structured.insert(QStringLiteral("confirmation_required"), true);
            structured.insert(QStringLiteral("confirm_token"), token);
            structured.insert(QStringLiteral("summary"), summary);
            structured.insert(QStringLiteral("expires_in_seconds"), confirmTtlSeconds());
            return refuse(QStringLiteral("confirmation_required"),
                          QStringLiteral("Confirmation required: '%1' is destructive. Show the summary to the "
                                         "user, then repeat the identical call with confirm_token set to the "
                                         "issued token (single-use, expires in %2 seconds). Changing any "
                                         "argument invalidates it.")
                              .arg(tool)
                              .arg(confirmTtlSeconds()),
                          structured);
        }
        QString reason;
        if (!consumeToken(presented, tool, args, reason)) {
            QJsonObject structured;
            structured.insert(QStringLiteral("reason"), reason);
            return refuse(QStringLiteral("confirmation_required"),
                          QStringLiteral("Confirmation token rejected (%1). Call '%2' again without "
                                         "confirm_token to get a fresh token and summary.")
                              .arg(reason, tool),
                          structured);
        }
    }
    return true;
}

void auditLog(const QString &tool, const QJsonObject &args, bool ok)
{
    QJsonObject record;
    record.insert(QStringLiteral("ts"), QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    record.insert(QStringLiteral("tool"), tool);
    record.insert(QStringLiteral("ok"), ok);
    record.insert(QStringLiteral("permission_mode"), permissionModeName(permissionMode()));
    record.insert(QStringLiteral("args"), summarizeArgs(args));
    const QByteArray line = QJsonDocument(record).toJson(QJsonDocument::Compact);

    // stderr always: in stdio mode stdout is the protocol channel, and
    // the log redirect already points Qt logging at stderr.
    qInfo("mcplive MCP audit: %s", line.constData());

    const QString auditPath = qEnvironmentVariable("MCPLIVE_MCP_AUDIT_LOG").trimmed();
    if (!auditPath.isEmpty()) {
        QMutexLocker locker(&stateMutex());
        QFile file(auditPath);
        if (file.open(QIODevice::Append | QIODevice::Text)) {
            file.write(line);
            file.write("\n");
        } else {
            static QString lastWarnedPath;
            if (lastWarnedPath != auditPath) {
                lastWarnedPath = auditPath;
                qWarning("mcplive MCP: cannot append to audit log '%s': %s", qPrintable(auditPath),
                         qPrintable(file.errorString()));
            }
        }
    }
}

} // namespace Mcp
