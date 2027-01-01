/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "permissions.h"

#include "ids.h"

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
#include <QRegularExpression>
#include <QStringList>

#include <KConfigGroup>
#include <KSharedConfig>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <system_error>

namespace
{

QMutex &stateMutex()
{
    static QMutex mutex;
    return mutex;
}

// Audit file I/O and the canonical-roots cache get their own mutexes:
// a slow audit disk must not block confirm-token mint/consume, which
// is all stateMutex() guards now (the mode override is atomic).
QMutex &auditMutex()
{
    static QMutex mutex;
    return mutex;
}

QMutex &rootsMutex()
{
    static QMutex mutex;
    return mutex;
}

struct ConfirmToken {
    QString tool;
    // Document revision at mint time (sec-b4): consent was given for
    // the document as summarized then. Any intervening edit, undo,
    // document switch or id mint invalidates the token, so it cannot
    // be replayed against a changed project (or a different project
    // where a session id like clip:123 now names another clip).
    quint64 revision = 0;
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
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(tool.toUtf8());
    hash.addData(QByteArray(1, '\0'));
    // confirm_token is the credential itself; dry_run is stripped so a
    // token issued from a dry-run plan can execute the identical real
    // call (and only that call). Everything else, expected_revision
    // included, is bound exactly.
    QJsonObject bound = args;
    bound.remove(QStringLiteral("confirm_token"));
    bound.remove(QStringLiteral("dry_run"));
    hash.addData(QJsonDocument(bound).toJson(QJsonDocument::Compact));
    return hash.result();
}

// Token most recently consumed by checkPermission on this thread, so
// a handler with its own consumeBoundConfirmToken call (media_download)
// does not double-consume the token the central gate already took.
thread_local QString g_centrallyConsumedToken;
thread_local QString g_centrallyConsumedTool;

QString mintToken(const QString &tool, const QByteArray &argsHash, const QJsonObject &summary, int ttlSeconds = 0)
{
    // Env lookup before the lock; callers that already resolved the
    // TTL (for the refusal payload) pass it in.
    const qint64 ttlMs = static_cast<qint64>(ttlSeconds > 0 ? ttlSeconds : confirmTtlSeconds()) * 1000;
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
        // Evict the earliest-expiring token, not an arbitrary QHash
        // entry: flooding mints must not preferentially kill a token
        // the user is about to confirm with.
        auto oldest = tokens.begin();
        for (auto it = tokens.begin(); it != tokens.end(); ++it) {
            if (it.value().expiresAtMs < oldest.value().expiresAtMs) {
                oldest = it;
            }
        }
        tokens.erase(oldest);
    }
    QString token;
    do {
        token = QStringLiteral("confirm-")
            + QString::number(QRandomGenerator::system()->generate64(), 16).rightJustified(16, QLatin1Char('0'))
            + QString::number(QRandomGenerator::system()->generate64(), 16).rightJustified(16, QLatin1Char('0'));
    } while (tokens.contains(token));
    ConfirmToken record;
    record.tool = tool;
    record.revision = Mcp::currentRevision();
    record.argsHash = argsHash;
    record.summary = summary;
    record.expiresAtMs = now + ttlMs;
    tokens.insert(token, record);
    return token;
}

// Consume a token: single-use even when validation fails, so a leaked
// or guessed token cannot be probed repeatedly.
bool consumeToken(const QString &token, const QString &tool, const QJsonObject &args, QString &reason)
{
    ConfirmToken record;
    {
        QMutexLocker locker(&stateMutex());
        QHash<QString, ConfirmToken> &tokens = confirmTokens();
        const auto it = tokens.find(token);
        if (it == tokens.end()) {
            reason = QStringLiteral("unknown or already used");
            return false;
        }
        record = it.value();
        // Erase before validating (single-use even on failure), then
        // validate outside the lock: the binding hash serializes the
        // whole argument object and must not block other tokens.
        tokens.erase(it);
    }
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
    if (record.revision != Mcp::currentRevision()) {
        reason = QStringLiteral("the document changed since confirmation was given");
        return false;
    }
    return true;
}

// Validate a confirm_token presented on a call the classifier does NOT
// mark destructive. Several tools run their own confirmation gate
// (project save_as overwrite, scripts run, ai_upscale/ai_separate
// overwrite, timeline_batch clip_remove) and historically treated any
// non-empty token string as proof, because checkPermission only
// consumed tokens for destructive-classified calls -- so
// confirm_token:"x" bypassed those gates entirely. Now a presented
// token must exist, belong to this tool and (when argument-bound)
// match these arguments; it is consumed here, except a bound token
// for media_download, whose handler consumes it itself after its
// license check. Returns false with @p reason on a forged/stale token.
bool validatePresentedToken(const QString &token, const QString &tool, const QJsonObject &args, QString &reason)
{
    ConfirmToken record;
    {
        QMutexLocker locker(&stateMutex());
        QHash<QString, ConfirmToken> &tokens = confirmTokens();
        const auto it = tokens.find(token);
        if (it == tokens.end()) {
            reason = QStringLiteral("unknown or already used");
            return false;
        }
        record = it.value();
        const bool leaveForHandler = !record.argsHash.isEmpty() && record.tool == tool
            && tool == QLatin1String("media_download")
            && record.argsHash == argsBindingHash(tool, args)
            && record.expiresAtMs > QDateTime::currentMSecsSinceEpoch();
        if (!leaveForHandler) {
            tokens.erase(it); // single-use even on failure
        } else {
            return true;
        }
    }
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
        QStringLiteral("probe"),   QStringLiteral("find"),     QStringLiteral("preview"), QStringLiteral("query"),
        QStringLiteral("qc"),      QStringLiteral("validate"), QStringLiteral("preset_list"),
        QStringLiteral("loudness_measure"), QStringLiteral("backends"), QStringLiteral("result"), QStringLiteral("describe"), QStringLiteral("set_playhead"), QStringLiteral("set_selection"), QStringLiteral("play"), QStringLiteral("pause"),
        QStringLiteral("preset_get"), QStringLiteral("loudness_measure"), QStringLiteral("backends"), QStringLiteral("result"), QStringLiteral("set_playhead"), QStringLiteral("set_selection"), QStringLiteral("play"), QStringLiteral("pause"),
        QStringLiteral("preset_get"), QStringLiteral("loudness_measure"), QStringLiteral("backends"), QStringLiteral("result"), QStringLiteral("verify"), QStringLiteral("set_playhead"), QStringLiteral("set_selection"), QStringLiteral("play"), QStringLiteral("pause"),
        QStringLiteral("loudness_measure"), QStringLiteral("backends"), QStringLiteral("voices"), QStringLiteral("catalog"), QStringLiteral("query"), QStringLiteral("result"), QStringLiteral("set_playhead"), QStringLiteral("set_selection"), QStringLiteral("play"), QStringLiteral("pause"),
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

bool isReadTool(const QString &tool, const QString &action, const QJsonObject &args = QJsonObject())
{
    // ArtCraft proxy (A11): listing apps/tools only spawns the app's MCP
    // server to enumerate it; action=call forwards an arbitrary external
    // tool and is classified destructive below, never read.
    if (tool == QLatin1String("agentic")) {
        return action == QLatin1String("status") || action == QLatin1String("events");
    }
    if (tool == QLatin1String("artcraft")) {
        return action == QLatin1String("apps") || action == QLatin1String("tools");
    }
    // models cache is a read-only report until cleanup is requested;
    // a dry-run cleanup also mutates nothing (Fase 14 a11).
    if (tool == QLatin1String("models") && action == QLatin1String("cache")) {
        return args.value(QStringLiteral("cleanup")).toString().isEmpty() || args.value(QStringLiteral("dry_run")).toBool(false);
    }
    static const QStringList pureReadTools = {
        QStringLiteral("app_status"),      QStringLiteral("bin_list"),   QStringLiteral("media_probe"),
        QStringLiteral("timeline_get"),    QStringLiteral("clip_get"),   QStringLiteral("timeline_find"),
        QStringLiteral("effects_catalog"), QStringLiteral("preview_frame"), QStringLiteral("contact_sheet"),
        QStringLiteral("waveform"), QStringLiteral("qc_report"), QStringLiteral("media_analyze"), QStringLiteral("render_validate"), QStringLiteral("render_presets"),
        // Fase 17: searching mutates no project state (provider cache
        // aside); media_download stays a mutation and fails closed
        // in ReadOnly like every unknown write tool.
        QStringLiteral("media_search"),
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
        QStringLiteral("audio_edit"), QStringLiteral("media_proxy"), QStringLiteral("monitor"), QStringLiteral("edit_workflow"), QStringLiteral("interchange"), QStringLiteral("transcribe"), QStringLiteral("scripts"),
        QStringLiteral("audio_edit"), QStringLiteral("media_proxy"), QStringLiteral("monitor"), QStringLiteral("edit_workflow"), QStringLiteral("interchange"), QStringLiteral("transcribe"), QStringLiteral("models"),
        QStringLiteral("audio_edit"), QStringLiteral("media_proxy"), QStringLiteral("monitor"), QStringLiteral("edit_workflow"), QStringLiteral("interchange"), QStringLiteral("transcribe"),
        QStringLiteral("ai_models"), QStringLiteral("ai_translate"), QStringLiteral("ai_voice"), QStringLiteral("ai_matting"), QStringLiteral("ai_upscale"), QStringLiteral("ai_stabilize"), QStringLiteral("ai_detect"), QStringLiteral("ai_silence"), QStringLiteral("ai_separate"), QStringLiteral("ai_denoise"), QStringLiteral("ai_colorize"), QStringLiteral("ai_interpolate"), QStringLiteral("ai_generate"), QStringLiteral("ai_search"),
    };
    if (compoundTools.contains(tool)) {
        return isReadAction(action);
    }
    return false;
}

bool isDestructive(const QString &tool, const QString &action, const QJsonObject &args)
{
    if (args.value(QStringLiteral("dry_run")).toBool(false)) {
        return false; // a preview mutates nothing (sec-a3)
    }
    // timeline_batch carrying clip_remove is destructive as a whole
    // (mcp a03); without this its confirm gate accepted any token.
    if (tool == QLatin1String("timeline_batch")) {
        for (const QJsonValue &op : args.value(QStringLiteral("operations")).toArray()) {
            if (op.toObject().value(QStringLiteral("op")).toString() == QLatin1String("clip_remove")) {
                return true;
            }
        }
    }
    // ArtCraft proxy call (A11): the forwarded tool is chosen by the
    // caller and runs in another application with our filesystem reach;
    // it can delete/overwrite regardless of its name, and this gate
    // cannot see the app's own annotations. Fail closed: every call
    // needs the confirm_token/elicitation flow, bound to the exact
    // nested arguments. Listing (apps/tools) is read, above.
    if (tool == QLatin1String("artcraft") && action == QLatin1String("call")) {
        return true;
    }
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
    // models cache cleanup deletes files: destructive, confirm_token
    // flow, unless it is a dry-run preview (Fase 14 a11).
    if (tool == QLatin1String("models") && action == QLatin1String("cache")
        && !args.value(QStringLiteral("cleanup")).toString().isEmpty() && !args.value(QStringLiteral("dry_run")).toBool(false)) {
        return true;
    }
    // Whole-tool destructive shapes without an action discriminator.
    static const QStringList destructiveTools = {
        QStringLiteral("clip_remove"), QStringLiteral("bin_remove"), QStringLiteral("sequence_delete"),
    };
    if (destructiveTools.contains(tool)) {
        return true;
    }
    // Deleting a custom render preset, or overwriting one with
    // preset_save replace=true, destroys user data (Phase 13 a02).
    if (tool == QLatin1String("render")
        && (action == QLatin1String("preset_delete")
            || (action == QLatin1String("preset_save") && args.value(QStringLiteral("replace")).toBool(false)))) {
        return true;
    }
    // Generic rule (sec-a1): overwriting an existing file is
    // destructive for EVERY tool, not just render/interchange.
    // The old render/interchange-only check also read only
    // "output_path", while interchange export_otio takes "path",
    // so it never fired there; ai_voice/ai_matting/ai_generate/
    // ai_interpolate/ai_upscale/subtitles overwrite with no
    // confirmation at all. Sidecar targets count too.
    if (args.value(QStringLiteral("overwrite")).toBool(false)) {
        for (const QString &key : {QStringLiteral("output_path"), QStringLiteral("path"),
                                   QStringLiteral("chapters_path")}) {
            const QString target = args.value(key).toString().trimmed();
            if (!target.isEmpty() && QFileInfo::exists(target)) {
                return true;
            }
        }
        // sec-b3: sidecars the caller did not name still overwrite:
        // default chapters path and the two-pass log.
        if (tool == QLatin1String("render") && action == QLatin1String("start")) {
            const QString output = args.value(QStringLiteral("output_path")).toString().trimmed();
            const QString chaptersFormat = args.value(QStringLiteral("chapters_format")).toString().trimmed().toLower();
            if (!output.isEmpty() && args.value(QStringLiteral("chapters_path")).toString().trimmed().isEmpty()
                && (chaptersFormat == QLatin1String("youtube") || chaptersFormat == QLatin1String("ffmpeg")
                    || chaptersFormat == QLatin1String("json"))) {
                const QFileInfo outInfo(output);
                const QString suffix = chaptersFormat == QLatin1String("youtube") ? QStringLiteral(".chapters.txt")
                                       : chaptersFormat == QLatin1String("ffmpeg") ? QStringLiteral(".ffmetadata")
                                                                                   : QStringLiteral(".chapters.json");
                if (QFileInfo::exists(outInfo.absoluteDir().filePath(outInfo.completeBaseName() + suffix))) {
                    return true;
                }
            }
            if (!output.isEmpty()
                && (args.value(QStringLiteral("two_pass")).toBool(false)
                    || args.value(QStringLiteral("export")).toObject().value(QStringLiteral("two_pass")).toBool(false))
                && QFileInfo::exists(QFileInfo(output).absoluteFilePath() + QStringLiteral("_2pass.log"))) {
                return true;
            }
        }
    }
    // project save_as over an existing file destroys that file even
    // without an overwrite flag (the handler only tests token presence).
    if (tool == QLatin1String("project") && action == QLatin1String("save_as")) {
        const QString target = args.value(QStringLiteral("path")).toString();
        return !target.isEmpty() && QFileInfo::exists(target);
    }
    return false;
}

// --- Allowed roots -------------------------------------------------------

QStringList configuredRoots(bool write)
{
    const char *specific = write ? "MCPLIVE_MCP_WRITE_ROOTS" : "MCPLIVE_MCP_READ_ROOTS";
    // Set-but-empty is a deliberate "no roots in this direction"
    // (deny everything), NOT "unconfigured": falling back to
    // cwd+home there silently widened an explicitly empty
    // MCPLIVE_MCP_ROOTS="" / MCPLIVE_MCP_WRITE_ROOTS="" to the
    // widest default (sec-a1).
    const bool specificSet = qEnvironmentVariableIsSet(specific);
    const bool commonSet = qEnvironmentVariableIsSet("MCPLIVE_MCP_ROOTS");
    if (!specificSet && !commonSet) {
        // Documented default (see header): working directory + home.
        return {QDir::currentPath(), QDir::homePath()};
    }
    const QString value = specificSet ? qEnvironmentVariable(specific)
                                      : qEnvironmentVariable("MCPLIVE_MCP_ROOTS");
    QStringList roots;
    const QStringList parts = value.split(QDir::listSeparator(), Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        const QString trimmed = part.trimmed();
        if (!trimmed.isEmpty()) {
            roots.append(trimmed);
        }
    }
    return roots; // may be empty: pathAllowed then denies everything
}

// Canonical form for comparison: absolute, "." / ".." collapsed, and
// symlinks resolved for the deepest existing ancestor (the tail of a
// not-yet-created save target cannot be resolved, but its parent can,
// which is what stops a symlinked directory escaping the roots).
QString canonicalForComparison(const QString &path, int depth = 0)
{
    // Do NOT QDir::cleanPath() first (sec-a1): lexical ".." collapsing
    // disagrees with kernel resolution when a component is a symlink
    // (root/link -> /tmp/x, then root/link/../victim lexically cleans
    // to root/victim but opens /tmp/victim). Probe prefixes of the
    // RAW absolute path instead: canonicalFilePath() on a prefix
    // containing symlink+".." resolves the way open() will.
    QString absolute = QDir::isAbsolutePath(path) ? path
                                                   : QDir::current().absoluteFilePath(path);
#ifdef Q_OS_WIN
    absolute.replace(QLatin1Char('\\'), QLatin1Char('/'));
#endif
    int probeLength = absolute.size();
    while (true) {
        const QString prefix = absolute.left(probeLength);
        const QFileInfo info(prefix);
        const QString canonical = info.canonicalFilePath();
        if (!canonical.isEmpty()) {
            return probeLength == absolute.size() ? canonical
                                                   : QDir::cleanPath(canonical + absolute.mid(probeLength));
        }
        if (info.isSymLink() && depth < 40) {
            // Dangling symlink: canonicalFilePath() is empty, but a
            // write through it CREATES the target. Resolve the link
            // target (plus the unresolved tail) and compare that,
            // instead of treating the link itself as inside the roots.
            QString target = info.symLinkTarget();
            if (!QDir::isAbsolutePath(target)) {
                target = info.absolutePath() + QLatin1Char('/') + target;
            }
            return canonicalForComparison(target + absolute.mid(probeLength), depth + 1);
        }
        const int slash = absolute.lastIndexOf(QLatin1Char('/'), probeLength - 1);
        if (slash <= 0) {
            break;
        }
        probeLength = slash;
    }
    return QDir::cleanPath(absolute);
}

struct CanonicalRoot {
    QString root;
    QString prefix; // root + '/', precomputed for startsWith checks
};

// Canonicalized allowed roots, cached per direction. Roots come from
// the environment (plus cwd/home by default) and practically never
// change mid-process, yet they used to be re-read and re-canonicalized
// (stat + realpath each) for every path argument of every call --
// bin_import paid that per imported file. The cache is keyed by the
// raw env values (and cwd/home when defaulted) and refreshed at most
// once a second, which bounds how long a root retargeted through a
// symlink or created after the first check can stay stale. The
// client-supplied path is still canonicalized fresh on every call.
QList<CanonicalRoot> canonicalRoots(bool write)
{
    struct Entry {
        QByteArray key;
        qint64 refreshedAtMs = 0;
        QList<CanonicalRoot> roots;
    };
    static Entry readEntry;
    static Entry writeEntry;
    const char *specific = write ? "MCPLIVE_MCP_WRITE_ROOTS" : "MCPLIVE_MCP_READ_ROOTS";
    QByteArray key = qgetenv(specific);
    key += '\0';
    key += qgetenv("MCPLIVE_MCP_ROOTS");
    key += qEnvironmentVariableIsSet(specific) ? 'S' : '-';
    key += qEnvironmentVariableIsSet("MCPLIVE_MCP_ROOTS") ? 'C' : '-';
    if (!qEnvironmentVariableIsSet(specific) && !qEnvironmentVariableIsSet("MCPLIVE_MCP_ROOTS")) {
        // both unset: roots default to cwd + home
        key += QDir::currentPath().toUtf8();
        key += '\0';
        key += QDir::homePath().toUtf8();
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QMutexLocker locker(&rootsMutex());
    Entry &entry = write ? writeEntry : readEntry;
    if (entry.key == key && now - entry.refreshedAtMs < 1000) {
        return entry.roots;
    }
    QList<CanonicalRoot> roots;
    for (const QString &root : configuredRoots(write)) {
        const QString canonical = canonicalForComparison(root);
        roots.append({canonical, canonical.endsWith(QLatin1Char('/')) ? canonical : canonical + QLatin1Char('/')});
    }
    entry.key = key;
    entry.refreshedAtMs = now;
    entry.roots = roots;
    return roots;
}


bool writesPaths(const QString &tool, const QString &action)
{
    // Reads that take a path: opening/probing/importing reads the file
    // (import copies nothing until a save). Everything else that takes
    // a path is assumed to write it. (a19: this definition was in the
    // rejected hunk while its call site was integrated.)
    if (tool == QStringLiteral("media_probe") || tool == QStringLiteral("bin_import")) {
        return false;
    }
    static const QStringList readPathActions = {
        QStringLiteral("open"), QStringLiteral("import"), QStringLiteral("probe"), QStringLiteral("load"),
    };
    return !readPathActions.contains(action) && !isReadAction(action);
}

// Direction of one path argument. A call can read one path and write
// another (ai_denoise start: "path" in, "output_path" out), so the
// direction is per argument, never per call: checking the input
// against the write roots both refuses media that only lives under a
// read root and lets a call read from a write-only root the operator
// never opened for reading. Unambiguous key names decide first; the
// ambiguous ones ("path", "file", ...) fall back to the call-level
// guess (nullopt), except for the audio job tools whose "start"
// action takes "path" as its input media (their handlers check it
// with pathAllowed(path, false) themselves; the gate must agree).
std::optional<bool> pathArgWrites(const QString &tool, const QString &action, const QString &key)
{
    static const QStringList writeKeys = {
        QStringLiteral("output_path"), QStringLiteral("output"),   QStringLiteral("output_dir"),
        QStringLiteral("dest_dir"),    QStringLiteral("destination"), QStringLiteral("chapters_path"),
        QStringLiteral("dest_path"),   QStringLiteral("analysis_path"),
    };
    if (writeKeys.contains(key)) {
        return true;
    }
    // Pure path keys that only ever name an input file. "model" is
    // deliberately absent: in most ai_* tools it is a model name OR
    // a checkpoint path, and the handlers root-check it only when
    // it resolves to an existing file -- checking the name here as
    // a relative path would refuse valid starts (the ai_voice
    // "destination" enum bug, one key over). (a21)
    static const QStringList readKeys = {
        QStringLiteral("source"), QStringLiteral("source_path"), QStringLiteral("sources"),
        QStringLiteral("model_path"), QStringLiteral("workflow_path"),
        QStringLiteral("reference_audio_path"), QStringLiteral("search_folder"),
    };
    if (readKeys.contains(key)) {
        return false;
    }
    // ai_search "paths" are media inputs to index/search, read in
    // both actions (its handler checks pathAllowed(path, false));
    // the index job writing its cache does not make them outputs.
    if (tool == QLatin1String("ai_search") && key == QLatin1String("paths")) {
        return false;
    }
    // Neighboring tools with an input "path" outside the start
    // shape: media_relink points a clip at an existing file (no
    // action discriminator), interchange import_otio reads the
    // .otio (export_otio writes it and keeps the call-level guess).
    if (key == QLatin1String("path")
        && (tool == QLatin1String("media_relink")
            || (tool == QLatin1String("interchange") && action == QLatin1String("import_otio")))) {
        return false;
    }
    if (key == QLatin1String("path") && action == QLatin1String("start")) {
        static const QStringList inputPathStartTools = {
            QStringLiteral("transcribe"),    QStringLiteral("ai_silence"),  QStringLiteral("ai_separate"),
            QStringLiteral("ai_denoise"),    QStringLiteral("ai_colorize"), QStringLiteral("ai_detect"),
            QStringLiteral("ai_interpolate"), QStringLiteral("ai_matting"), QStringLiteral("ai_stabilize"),
            QStringLiteral("ai_upscale"),
        };
        if (inputPathStartTools.contains(tool)) {
            return false;
        }
    }
    return std::nullopt;
}

// Path-looking arguments, checked centrally. Values that are not
// strings (ids, frames) are ignored; arrays of strings are checked
// element-wise (bin_import paths).
struct PathArg {
    QString key;
    QString path;
    // Direction override for keys whose read/write nature is known
    // regardless of the tool action; nullopt = call-level heuristic.
    std::optional<bool> write;
};

QList<PathArg> pathArguments(const QString &tool, const QString &action, const QJsonObject &args)
{
    static const QStringList pathKeys = {
        QStringLiteral("path"),       QStringLiteral("file"),        QStringLiteral("file_path"),
        QStringLiteral("filepath"),   QStringLiteral("output_path"), QStringLiteral("output"),
        QStringLiteral("destination"), QStringLiteral("source"),     QStringLiteral("source_path"),
        QStringLiteral("directory"),  QStringLiteral("folder_path"), QStringLiteral("archive_path"), QStringLiteral("dest_dir"),
        // sec-a1: keys real tools take that the central list missed
        // (they were covered only where the tool re-checked itself).
        QStringLiteral("output_dir"), QStringLiteral("model_path"),  QStringLiteral("workflow_path"),
        QStringLiteral("reference_audio_path"), QStringLiteral("analysis_path"),
        QStringLiteral("chapters_path"), QStringLiteral("search_folder"), QStringLiteral("dest_path"),
        QStringLiteral("input_path"), QStringLiteral("target_path"), QStringLiteral("dir"), QStringLiteral("folder"),
    };
    static const QStringList pathListKeys = {
        QStringLiteral("paths"), QStringLiteral("files"), QStringLiteral("sources"), QStringLiteral("inputs"), QStringLiteral("outputs"),
    };
    QList<PathArg> found;
    // Recursive (sec-a1): path keys nested in objects/arrays
    // (operations[], params{}) escaped the central check entirely,
    // contradicting the header's "a tool that forgets still cannot
    // escape". Depth/entry caps bound hostile argument shapes.
    std::function<void(const QJsonObject &, int)> scan = [&](const QJsonObject &object, int depth) {
        if (depth > 4 || found.size() >= 256) {
            return;
        }
        for (const QString &key : pathKeys) {
            // ai_voice "destination" is an enum (bin|clip|file), not a
            // path: checking "bin" as a relative write path refused
            // every ai_voice start whose cwd sat outside the write
            // roots. The real file target is "output_path".
            if (tool == QLatin1String("ai_voice") && key == QLatin1String("destination")) {
                continue;
            }
            const QJsonValue value = object.value(key);
            if (value.isString() && !value.toString().isEmpty()) {
                found.append({key, value.toString(), pathArgWrites(tool, action, key)});
            }
        }
        for (const QString &key : pathListKeys) {
            const QJsonValue value = object.value(key);
            if (value.isArray()) {
                for (const QJsonValue &entry : value.toArray()) {
                    if (entry.isString() && !entry.toString().isEmpty()) {
                        found.append({key, entry.toString(), pathArgWrites(tool, action, key)});
                    }
                }
            }
        }
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            if (it.value().isObject()) {
                scan(it.value().toObject(), depth + 1);
            } else if (it.value().isArray()) {
                for (const QJsonValue &entry : it.value().toArray()) {
                    if (entry.isObject()) {
                        scan(entry.toObject(), depth + 1);
                    }
                }
            }
        }
    };
    scan(args, 0);
    return found;
}

// --- Audit ---------------------------------------------------------------

QJsonValue summarizeValue(const QString &key, const QJsonValue &value, int depth)
{
    const QString lowerKey = key.toLower();
    if (lowerKey.contains(QStringLiteral("token")) || lowerKey.contains(QStringLiteral("password"))
        || lowerKey.contains(QStringLiteral("secret")) || lowerKey.contains(QStringLiteral("authorization"))
        || lowerKey.contains(QStringLiteral("api_key")) || lowerKey.contains(QStringLiteral("apikey"))
        || lowerKey.contains(QStringLiteral("subscription")) || lowerKey.contains(QStringLiteral("credential"))
        || lowerKey.contains(QStringLiteral("private_key")) || lowerKey.contains(QStringLiteral("access_key"))
        // sec-a1: "auth"/"bearer"/"cookie"/"passwd" and *_key slipped through.
        || lowerKey == QStringLiteral("auth") || lowerKey.contains(QStringLiteral("bearer"))
        || lowerKey.contains(QStringLiteral("cookie")) || lowerKey.contains(QStringLiteral("passwd"))
        || lowerKey.endsWith(QStringLiteral("_key")) || lowerKey == QStringLiteral("key")
        || lowerKey.contains(QStringLiteral("signature")) || lowerKey.contains(QStringLiteral("api-key"))
        || lowerKey.startsWith(QStringLiteral("auth_")) || lowerKey.endsWith(QStringLiteral("_auth"))
        || lowerKey.contains(QStringLiteral("_auth_"))) {
        return QStringLiteral("<redacted>");
    }
    if (value.isString()) {
        QString text = value.toString();
        // Signed URLs carry credentials in the query string under an
        // innocuous key ("url"): keep scheme/host/path, drop query.
        if (text.contains(QStringLiteral("://")) && text.contains(QLatin1Char('?'))) {
            text = text.left(text.indexOf(QLatin1Char('?'))) + QStringLiteral("?<redacted>");
        }
        if (text.size() > 200) {
            text = text.left(200) + QStringLiteral("...");
        }
        return text;
    }
    if (value.isObject() && depth < 3) {
        QJsonObject summarized;
        const QJsonObject object = value.toObject();
        // Property-count and key-length caps (sec-b4): arrays were
        // capped at 20 but objects were not, so a 10000-key params
        // object produced a multi-megabyte confirmation summary --
        // the human cannot meaningfully approve what they cannot see,
        // and the elicitation message duplicated it in _meta.
        int shown = 0;
        for (auto it = object.constBegin(); it != object.constEnd() && shown < 50; ++it, ++shown) {
            const QString key = it.key().size() > 128 ? it.key().left(128) + QStringLiteral("...") : it.key();
            summarized.insert(key, summarizeValue(it.key(), it.value(), depth + 1));
        }
        if (object.size() > shown) {
            summarized.insert(QStringLiteral("..."), QStringLiteral("(%1 more properties)").arg(object.size() - shown));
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
    int shown = 0;
    for (auto it = args.constBegin(); it != args.constEnd() && shown < 50; ++it, ++shown) {
        const QString key = it.key().size() > 128 ? it.key().left(128) + QStringLiteral("...") : it.key();
        summarized.insert(key, summarizeValue(it.key(), it.value(), 0));
    }
    if (args.size() > shown) {
        summarized.insert(QStringLiteral("..."), QStringLiteral("(%1 more properties)").arg(args.size() - shown));
    }
    return summarized;
}

} // namespace

namespace Mcp
{

namespace
{

// -1 = no override, otherwise the PermissionMode value. Atomic so
// permissionMode() needs no mutex on the hot path.
std::atomic<int> &modeOverrideStorage()
{
    static std::atomic<int> overrideMode{-1};
    return overrideMode;
}

// Short-lived cache for the KConfig/default mode resolution (see
// permissionMode()): value + timestamp, both atomic, benign races.
std::atomic<int> &modeCacheValue()
{
    static std::atomic<int> value{static_cast<int>(PermissionMode::Edit)};
    return value;
}

std::atomic<qint64> &modeCacheAtMs()
{
    static std::atomic<qint64> atMs{0};
    return atMs;
}

// Parse a mode string from env/setting. Empty means "not configured"
// (nullopt); a non-empty unrecognized value fails closed to ReadOnly.
// Allocation-free: view + case-insensitive compare.
std::optional<PermissionMode> parsePermissionMode(QStringView rawValue, const char *source)
{
    const QStringView value = rawValue.trimmed();
    if (value.isEmpty()) {
        return std::nullopt;
    }
    if (value.compare(QLatin1String("edit"), Qt::CaseInsensitive) == 0) {
        return PermissionMode::Edit;
    }
    if (value.compare(QLatin1String("read-only"), Qt::CaseInsensitive) == 0
        || value.compare(QLatin1String("readonly"), Qt::CaseInsensitive) == 0
        || value.compare(QLatin1String("read_only"), Qt::CaseInsensitive) == 0) {
        return PermissionMode::ReadOnly;
    }
    if (value.compare(QLatin1String("full"), Qt::CaseInsensitive) == 0) {
        return PermissionMode::Full;
    }
    // Fail closed: a typo in the mode must never widen access.
    static QString lastWarned;
    const QString warningKey = QString::fromLatin1(source) + QLatin1Char(':') + value.toString();
    if (lastWarned != warningKey) {
        lastWarned = warningKey;
        qWarning("mcplive MCP: unknown permission mode '%s' from %s; falling back to read-only",
                 qPrintable(value.toString()), source);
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
    modeOverrideStorage().store(mode.has_value() ? static_cast<int>(*mode) : -1);
    modeCacheAtMs().store(0);
}

PermissionMode permissionMode()
{
    // 1. Environment (headless/CI) always wins, resolved fresh.
    if (const auto fromEnv = parsePermissionMode(qEnvironmentVariable("MCPLIVE_MCP_PERMISSIONS"),
                                                 "MCPLIVE_MCP_PERMISSIONS")) {
        return *fromEnv;
    }
    // 2. In-process override (GUI menu toggle).
    if (const int overrideMode = modeOverrideStorage().load(); overrideMode >= 0) {
        return static_cast<PermissionMode>(overrideMode);
    }
    // 3. Persisted GUI setting: KConfig group "mcp", entry
    //    "mcpPermissionMode" (A3 defines the kcfg entry / writes it),
    //    or the headless default. This used to re-open KSharedConfig
    //    on every call -- and permissionMode() runs several times per
    //    tool call (gate, per path argument, audit). Cache the
    //    resolved value for 250 ms: one dispatch sees one mode, and a
    //    GUI toggle takes effect within a quarter second.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - modeCacheAtMs().load() < 250) {
        return static_cast<PermissionMode>(modeCacheValue().load());
    }
    const KConfigGroup group(KSharedConfig::openConfig(), QStringLiteral("mcp"));
    const PermissionMode resolved =
        parsePermissionMode(group.readEntry(QStringLiteral("mcpPermissionMode"), QString()),
                            "the mcpPermissionMode setting")
            .value_or(PermissionMode::Edit);
    modeCacheValue().store(static_cast<int>(resolved));
    modeCacheAtMs().store(now);
    return resolved;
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

namespace
{
// pathAllowed with the mode already resolved: checkPermission checks
// every path argument of a call against one mode resolution.
bool pathAllowedForMode(const QString &path, bool write, PermissionMode mode)
{
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    // No URL/protocol paths: tools take local files only. A Windows
    // drive letter ("C:/...") is the one colon form that is a path.
    // sec-a3: "://" is not the only protocol shape -- lavf/MLT also
    // parse "concat:...", "subfile:...", "pipe:...", "fd:...", "data:..."
    // and "file:..." with a single colon, and UNC "\\\\server\\share"
    // is a network path. Reject any scheme-like prefix and UNC before
    // canonicalization can disguise them as relative local paths.
    if (trimmed.startsWith(QLatin1String("\\\\"))) {
        return false;
    }
    const int colon = trimmed.indexOf(QLatin1Char(':'));
    if (colon > 0) {
        const bool driveLetter = colon == 1 && trimmed.at(0).isLetter()
            && (trimmed.size() == 2 || trimmed.at(2) == QLatin1Char('/') || trimmed.at(2) == QLatin1Char('\\'));
        if (!driveLetter) {
            bool schemeLike = trimmed.at(0).isLetter();
            for (int i = 1; schemeLike && i < colon; ++i) {
                const QChar c = trimmed.at(i);
                schemeLike = c.isLetterOrNumber() || c == QLatin1Char('+') || c == QLatin1Char('-') || c == QLatin1Char('.');
            }
            if (schemeLike) {
                return false;
            }
        }
    }
    if (mode == PermissionMode::Full) {
        return true;
    }
#ifdef Q_OS_WIN
    // Win32 strips trailing dots/spaces per component (".. " opens
    // the parent) and treats the FS case-insensitively; neither is
    // reflected in the canonical string comparison (sec-a1).
    for (const QString &component : trimmed.split(QLatin1Char('/'))) {
        if (component.size() > 1 && (component.endsWith(QLatin1Char('.')) || component.endsWith(QLatin1Char(' ')))
            && component != QStringLiteral("..")) {
            return false;
        }
    }
#endif
    const QString canonical = canonicalForComparison(trimmed);
    for (const CanonicalRoot &root : canonicalRoots(write)) {
#ifdef Q_OS_WIN
        if (canonical.compare(root.root, Qt::CaseInsensitive) == 0
            || canonical.startsWith(root.prefix, Qt::CaseInsensitive)) {
            return true;
        }
#else
        if (canonical == root.root || canonical.startsWith(root.prefix)) {
            return true;
        }
#endif
    }
    return false;
}
} // namespace

bool pathAllowed(const QString &path, bool write)
{
    return pathAllowedForMode(path, write, permissionMode());
}

bool commitTempFile(const QString &tempPath, const QString &destPath, bool overwrite, QString &error)
{
    const QFileInfo dest(destPath);
    // Re-checked at commit time, not just at argument validation: a
    // symlink planted (or a regular file swapped for a FIFO/device)
    // while the caller was producing content must not be followed.
    if (dest.isSymLink() || (dest.exists() && !dest.isFile())) {
        QFile::remove(tempPath);
        error = QStringLiteral("'%1' is a symbolic link or not a regular file; refusing to write through it.").arg(destPath);
        return false;
    }
    if (!overwrite) {
        // Exclusive: a hard link fails with EEXIST if anything (file
        // or dangling symlink) appeared at dest since the exists()
        // check. QFile::link() is NOT link(2): it creates a symbolic
        // link, so the committed "file" was a symlink to the temp
        // sibling -- which the next line then deleted, leaving a
        // dangling symlink as the export result (golden 86: the
        // overwrite step then refused the symlink instead of issuing
        // a confirm_token, and QFileInfo::exists() on it is false).
        std::error_code linkError;
        std::filesystem::create_hard_link(std::filesystem::path(QFile::encodeName(tempPath).toStdString()),
                                          std::filesystem::path(QFile::encodeName(destPath).toStdString()), linkError);
        if (linkError) {
            QFile::remove(tempPath);
            error = QStringLiteral("'%1' already exists; refusing to overwrite it (overwrite=false).").arg(destPath);
            return false;
        }
        QFile::remove(tempPath);
        return true;
    }
    // rename(2) replaces the destination entry itself, never a
    // symlink target; temp and dest share a directory, so this is
    // atomic and cannot cross filesystems.
    if (std::rename(QFile::encodeName(tempPath).constData(), QFile::encodeName(destPath).constData()) != 0) {
        QFile::remove(tempPath);
        error = QStringLiteral("Could not move the finished file onto '%1'. Check the folder is writable and retry.").arg(destPath);
        return false;
    }
    return true;
}

QString issueConfirmToken(const QString &tool, const QJsonObject &summary)
{
    return mintToken(tool, QByteArray(), summary);
}

QString issueBoundConfirmToken(const QString &tool, const QJsonObject &args, const QJsonObject &summary)
{
    return mintToken(tool, argsBindingHash(tool, args), summary);
}

void clearConsumedConfirmTokenForCurrentCall()
{
    g_centrallyConsumedToken.clear();
    g_centrallyConsumedTool.clear();
}

bool consumeBoundConfirmToken(const QString &token, const QString &tool, const QJsonObject &args, QString &reason)
{
    // Tool-name aliases (registry "subtitles" vs runMutation
    // "subtitles_export") must not reject a token already validated
    // and consumed earlier in this same dispatch; the token value
    // itself is the proof, cleared per call by the server.
    if (!token.isEmpty() && token == g_centrallyConsumedToken) {
        g_centrallyConsumedToken.clear();
        g_centrallyConsumedTool.clear();
        return true; // already validated + consumed by checkPermission
    }
    return consumeToken(token, tool, args, reason);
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

ConfirmationHook currentConfirmationHook()
{
    return confirmationHook();
}

void invalidateConfirmTokens()
{
    QMutexLocker locker(&stateMutex());
    confirmTokens().clear();
}

bool confirmationWouldBeRequired(const QString &tool, const QJsonObject &args)
{
    // Cheap predicates first: this runs for every tools/call from a
    // modern elicitation client, reads included, so the common exits
    // (dry run, token already presented, read tool) must not pay a
    // permissionMode() resolution.
    if (args.value(QStringLiteral("dry_run")).toBool(false)
        || !args.value(QStringLiteral("confirm_token")).toString().isEmpty()) {
        return false; // a dry run mutates nothing; a token takes the token path
    }
    const QString action = args.value(QStringLiteral("action")).toString();
    if (isReadTool(tool, action)) {
        return false;
    }
    if (permissionMode() == PermissionMode::ReadOnly) {
        return false; // refused as permission_denied; never elicit for it
    }
    if (isReadTool(tool, action, args) || !isDestructive(tool, action, args)) {
        return false;
    }
    return isDestructive(tool, action, args);
}

QJsonObject confirmationSummary(const QJsonObject &args)
{
    return summarizeArgs(args);
}

bool checkPermission(const QString &tool, const QJsonObject &args, ToolResult &error)
{
    // A previous call's elicitation approval must never leak into this
    // one: tools that gate on elicitationConfirmedForCurrentCall()
    // without going through runMutation (scripts, render, project
    // inner gates) otherwise inherit a stale "user approved".
    setElicitationConfirmedForCurrentCall(false);
    const PermissionMode mode = permissionMode();
    const QString action = args.value(QStringLiteral("action")).toString();
    // A strict dry_run:true preview mutates nothing: it must not need
    // a confirm_token (effect_edit remove dry_run used to be refused
    // with confirmation_required instead of previewing) and a
    // read-only session may preview. Non-boolean dry_run is refused
    // in transaction.cpp before this gate; here it is not a preview.
    // Scoped to the tools whose dry paths were audited for purity
    // (effect_edit/transition_edit, a05; keyframes_set/remove/move,
    // a04 -- prepare=false and return before any mutation); other
    // tools keep the old gate until their dry paths are audited.
    const bool dryRunPreview = (tool == QLatin1String("effect_edit") || tool == QLatin1String("transition_edit") ||
                                tool == QLatin1String("keyframes_set") || tool == QLatin1String("keyframes_remove") ||
                                tool == QLatin1String("keyframes_move")) &&
                               args.value(QStringLiteral("dry_run")).isBool() && args.value(QStringLiteral("dry_run")).toBool();
    const bool readOnlyCall = dryRunPreview || isReadTool(tool, action, args);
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

    // Filesystem reach, checked centrally for every path argument,
    // each against the roots of its own direction (see pathArgWrites).
    const bool write = !readOnlyCall && writesPaths(tool, action);
    for (const PathArg &pathArg : pathArguments(tool, action, args)) {
        const bool argWrite = pathArg.write.value_or(write);
        if (!pathAllowedForMode(pathArg.path, argWrite, mode)) {
            QJsonObject structured;
            structured.insert(QStringLiteral("argument"), pathArg.key);
            structured.insert(QStringLiteral("path"), pathArg.path);
            QJsonArray roots;
            for (const QString &root : configuredRoots(argWrite)) {
                roots.append(root);
            }
            structured.insert(QStringLiteral("allowed_roots"), roots);
            return refuse(QStringLiteral("outside_allowed_roots"),
                          QStringLiteral("Path '%1' is outside the allowed roots for %2. Use a path inside one of "
                                         "the allowed roots, or restart the server with MCPLIVE_MCP_ROOTS "
                                         "covering it (or MCPLIVE_MCP_PERMISSIONS=full).")
                              .arg(pathArg.path, argWrite ? QStringLiteral("writing") : QStringLiteral("reading")),
                          structured);
        }
    }

    // A presented confirm_token is ALWAYS validated and consumed
    // (sec-b4), not only when the classifier calls this call
    // destructive. Several handlers gate destructive work on the mere
    // presence of the token (scripts run, ai_separate overwrite,
    // timeline_batch clip_remove, project save_as/open/close,
    // snapshot restore/delete); previously any non-empty string
    // satisfied them because checkPermission never looked at it.
    // Dry runs neither consume nor validate: planning must not burn
    // the user's confirmation.
    if (!args.value(QStringLiteral("dry_run")).toBool(false)) {
        const QString presentedToken = args.value(QStringLiteral("confirm_token")).toString();
        if (!presentedToken.isEmpty() && presentedToken == g_centrallyConsumedToken) {
            // Already validated+consumed this dispatch (possibly under
            // a tool-name alias, e.g. subtitles vs subtitles_export).
            return true; // same dispatch, second gate: already consumed
        }
        if (!presentedToken.isEmpty()) {
            QString reason;
            if (!consumeToken(presentedToken, tool, args, reason)) {
                QJsonObject structured;
                structured.insert(QStringLiteral("reason"), reason);
                return refuse(QStringLiteral("confirmation_required"),
                              QStringLiteral("Confirmation token rejected (%1). Call '%2' again without "
                                             "confirm_token to get a fresh token and summary.")
                                  .arg(reason, tool),
                              structured);
            }
            g_centrallyConsumedToken = presentedToken;
            g_centrallyConsumedTool = tool;
            return true;
        }
    }

    // sec-a1, the big one: several tools gate destructive work on the
    // mere PRESENCE of confirm_token (project save_as/open discard,
    // interchange export_otio, ai_upscale/ai_separate overwrite,
    // destructive scripts), trusting this gate to validate it -- but
    // validation only ran when isDestructive() classified the call,
    // which for those shapes it does not. confirm_token:"x" therefore
    // overwrote files / discarded unsaved work / ran destructive
    // scripts with no confirmation at all. Validate (and consume) any
    // presented token on a non-dry mutation, whatever the classifier
    // says. media_download is exempt: it consumes its own bound token
    // inside the tool after this gate.
    const QString presentedToken = args.value(QStringLiteral("confirm_token")).toString();
    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool(false);
    if (!destructive && !readOnlyCall && !dryRun && !presentedToken.isEmpty()
        && tool != QStringLiteral("media_download")) {
        QString reason;
        if (!consumeToken(presentedToken, tool, args, reason)) {
            QJsonObject structured;
            structured.insert(QStringLiteral("reason"), reason);
            return refuse(QStringLiteral("confirmation_required"),
                          QStringLiteral("Confirmation token rejected (%1). Call '%2' again without "
                                         "confirm_token to get a fresh token and summary.")
                              .arg(reason, tool),
                          structured);
        }
    }

    if (destructive && !dryRun) {
        const QString presented = presentedToken;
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
        if (presented.isEmpty() && !args.value(QStringLiteral("dry_run")).toBool(false)) {
            // First call: issue the token plus the summary to show the
            // user. Nothing has been mutated.
            QJsonObject summary = summarizeArgs(args);
            const int ttl = confirmTtlSeconds();
            const QString token = mintToken(tool, argsBindingHash(tool, args), summary, ttl);
            QJsonObject structured;
            structured.insert(QStringLiteral("confirmation_required"), true);
            structured.insert(QStringLiteral("confirm_token"), token);
            structured.insert(QStringLiteral("summary"), summary);
            structured.insert(QStringLiteral("expires_in_seconds"), ttl);
            return refuse(QStringLiteral("confirmation_required"),
                          QStringLiteral("Confirmation required: '%1' is destructive. Show the summary to the "
                                         "user, then repeat the identical call with confirm_token set to the "
                                         "issued token (single-use, expires in %2 seconds). Changing any "
                                         "argument invalidates it.")
                              .arg(tool)
                              .arg(ttl),
                          structured);
        }
        // A presented token was consumed by the central gate above
        // (dry runs reach here with the token untouched and mint
        // nothing: planning a destructive call needs no consent).
        if (!presented.isEmpty() || args.value(QStringLiteral("dry_run")).toBool(false)) {
            return true;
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
    if (auditPath.isEmpty()) {
        return;
    }
    // Keep the audit file open across calls (was open/write/close per
    // record, under the token mutex). Reopens when the env value
    // changes; a failed open is retried on the next record, as before,
    // with the warning deduplicated per path. flush() per record
    // keeps the old close-per-record durability (no fsync either way).
    // Note: rotation by rename+create keeps writing to the old inode
    // until the env changes or the process restarts.
    QMutexLocker locker(&auditMutex());
    static QFile file;
    static QString lastWarnedPath;
    if (file.fileName() != auditPath) {
        file.close();
        file.setFileName(auditPath);
    }
    if (!file.isOpen() && file.open(QIODevice::Append | QIODevice::Text)) {
        // The audit record is redacted, not harmless: keep it owner-only
        // regardless of umask (also tightens a pre-existing file).
        file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    }
    if (!file.isOpen()) {
        if (lastWarnedPath != auditPath) {
            lastWarnedPath = auditPath;
            qWarning("mcplive MCP: cannot append to audit log '%s': %s", qPrintable(auditPath),
                     qPrintable(file.errorString()));
        }
        return;
    }
    // Audit lines carry (redacted) tool arguments: owner-only file.
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    file.write(line);
    file.write("\n");
    file.flush();
}

} // namespace Mcp
