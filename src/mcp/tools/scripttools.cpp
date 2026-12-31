/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/scripttools.h"

#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QTimer>

#include <cmath>
#ifdef Q_OS_UNIX
#include <csignal>
#include <unistd.h>
#endif
#include <memory>
#include <utility>
#include <vector>

#ifndef Q_OS_WIN
#include <csignal>
#include <unistd.h>
#endif

namespace Mcp
{
namespace
{

constexpr int kDefaultTimeoutSeconds = 300;
constexpr int kMaxTimeoutSeconds = 3600;
constexpr int kMaxTailChars = 8000; // stdout/stderr kept in the job result
constexpr int kMaxCapturedBytes = 1024 * 1024; // per stream, head+tail kept
constexpr qint64 kMaxManifestBytes = 1024 * 1024; // a manifest is metadata, not data
constexpr qint64 kMaxTotalOutputBytes = 16 * 1024 * 1024; // flood guard, both streams

ToolResult codedError(const QString &code, const QString &message, QJsonObject structured = {})
{
    structured.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, structured);
}

// ------------------------------------------------------------------ model

struct ScriptParam {
    QString name;
    QString type; // string|number|integer|boolean|array|object ("" = any)
    QString description;
    bool required = false;
    bool hasDefault = false;
    QJsonValue defaultValue;
    bool hasMinimum = false;
    bool hasMaximum = false;
    double minimum = 0;
    double maximum = 0;
    QJsonArray enumValues;
    QJsonObject items; // element schema for arrays, when declared
};

struct ScriptInfo {
    QString id;
    QString name;
    QString description;
    QString version;
    QString category;
    QString source; // env|user|library
    QString entryPath; // absolute .py file
    QString manifestPath; // empty for a bare .py
    bool hasManifest = false;
    bool destructive = false;
    int timeoutSeconds = kDefaultTimeoutSeconds;
    std::vector<ScriptParam> params;
    QJsonArray examples;
    QString loadError; // manifest present but unusable; listed, not runnable
};

ScriptRunHook &runHook()
{
    static ScriptRunHook hook;
    return hook;
}

bool validScriptId(const QString &id)
{
    static const QRegularExpression pattern(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.-]*$"));
    return pattern.match(id).hasMatch() && !id.contains(QStringLiteral(".."));
}

// ------------------------------------------------------------- discovery

struct SearchDir {
    QString path;
    QString source;
};

std::vector<SearchDir> searchDirs()
{
    std::vector<SearchDir> dirs;
    const QString env = qEnvironmentVariable("MCPLIVE_SCRIPTS_DIRS");
    if (!env.isEmpty()) {
        for (const QString &part : env.split(QDir::listSeparator(), Qt::SkipEmptyParts)) {
            const QString trimmed = part.trimmed();
            if (!trimmed.isEmpty()) {
                dirs.push_back({trimmed, QStringLiteral("env")});
            }
        }
    }
    // User scripts shadow the installed library (same id: first wins).
    for (const QString &path :
         QStandardPaths::locateAll(QStandardPaths::AppDataLocation, QStringLiteral("scripts/user"), QStandardPaths::LocateDirectory)) {
        dirs.push_back({path, QStringLiteral("user")});
    }
    for (const QString &path :
         QStandardPaths::locateAll(QStandardPaths::AppDataLocation, QStringLiteral("scripts/editor"), QStandardPaths::LocateDirectory)) {
        dirs.push_back({path, QStringLiteral("library")});
    }
    return dirs;
}

// The bundled library (a03-a10) and the runner (a01) spell parameter
// types differently from this tool (enum/file/int/float/bool/path,
// min/max, choices). Normalize the known aliases so those parameters
// are actually validated instead of falling into the old
// "unknown type: accept anything" hole; a truly unknown type is a
// manifest error (fail closed), reported via @p error.
QString normalizeParamType(const QString &raw, bool &known)
{
    static const QMap<QString, QString> aliases = {
        {QStringLiteral("string"), QStringLiteral("string")},   {QStringLiteral("enum"), QStringLiteral("string")},
        {QStringLiteral("file"), QStringLiteral("string")},     {QStringLiteral("directory"), QStringLiteral("string")},
        {QStringLiteral("path"), QStringLiteral("string")},     {QStringLiteral("color"), QStringLiteral("string")},
        {QStringLiteral("number"), QStringLiteral("number")},   {QStringLiteral("float"), QStringLiteral("number")},
        {QStringLiteral("integer"), QStringLiteral("integer")}, {QStringLiteral("int"), QStringLiteral("integer")},
        {QStringLiteral("boolean"), QStringLiteral("boolean")}, {QStringLiteral("bool"), QStringLiteral("boolean")},
        {QStringLiteral("array"), QStringLiteral("array")},     {QStringLiteral("object"), QStringLiteral("object")},
        {QStringLiteral("rect"), QStringLiteral("object")},     {QStringLiteral("json"), QStringLiteral("object")},
    };
    const QString type = raw.trimmed().toLower();
    known = type.isEmpty() || aliases.contains(type);
    return aliases.value(type, type);
}

ScriptParam parseParam(const QString &name, const QJsonObject &obj, QString &error)
{
    ScriptParam param;
    param.name = name;
    bool knownType = true;
    param.type = normalizeParamType(obj.value(QStringLiteral("type")).toString(), knownType);
    if (!knownType && error.isEmpty()) {
        error = QStringLiteral("parameter '%1' has unknown type '%2'").arg(name, obj.value(QStringLiteral("type")).toString());
    }
    param.description = obj.value(QStringLiteral("description")).toString();
    if (obj.contains(QStringLiteral("required")) && !obj.value(QStringLiteral("required")).isBool() && error.isEmpty()) {
        // "required":"true" used to coerce to false.
        error = QStringLiteral("parameter '%1': 'required' must be a boolean").arg(name);
    }
    param.required = obj.value(QStringLiteral("required")).toBool(false);
    if (obj.contains(QStringLiteral("default")) && !obj.value(QStringLiteral("default")).isNull()) {
        // Library manifests use "default": null for "no default".
        param.hasDefault = true;
        param.defaultValue = obj.value(QStringLiteral("default"));
        param.required = false; // a defaulted parameter is never required
    }
    const QJsonValue minimum = obj.contains(QStringLiteral("minimum")) ? obj.value(QStringLiteral("minimum")) : obj.value(QStringLiteral("min"));
    const QJsonValue maximum = obj.contains(QStringLiteral("maximum")) ? obj.value(QStringLiteral("maximum")) : obj.value(QStringLiteral("max"));
    if (minimum.isDouble() && std::isfinite(minimum.toDouble())) {
        param.hasMinimum = true;
        param.minimum = minimum.toDouble();
    }
    if (maximum.isDouble() && std::isfinite(maximum.toDouble())) {
        param.hasMaximum = true;
        param.maximum = maximum.toDouble();
    }
    if (obj.value(QStringLiteral("enum")).isArray()) {
        param.enumValues = obj.value(QStringLiteral("enum")).toArray();
    } else if (obj.value(QStringLiteral("choices")).isArray()) {
        param.enumValues = obj.value(QStringLiteral("choices")).toArray();
    }
    if (obj.value(QStringLiteral("items")).isObject()) {
        param.items = obj.value(QStringLiteral("items")).toObject();
    }
    return param;
}

// Returns an error string for a manifest that must not run
// (duplicate parameter names used to shadow each other in the schema
// while both were validated; unknown types accepted any value).
QString parseParameters(ScriptInfo &info, const QJsonValue &value)
{
    QString error;
    const auto add = [&info, &error](const QString &name, const QJsonObject &obj) {
        for (const ScriptParam &existing : info.params) {
            if (existing.name == name) {
                if (error.isEmpty()) {
                    error = QStringLiteral("duplicate parameter '%1'").arg(name);
                }
                return;
            }
        }
        info.params.push_back(parseParam(name, obj, error));
    };
    if (value.isArray()) {
        if (value.toArray().size() > 256) {
            return QStringLiteral("manifest declares more than 256 parameters");
        }
        for (const QJsonValue &entry : value.toArray()) {
            if (!entry.isObject()) {
                continue;
            }
            const QJsonObject obj = entry.toObject();
            const QString name = obj.value(QStringLiteral("name")).toString().trimmed();
            if (!name.isEmpty()) {
                add(name, obj);
            }
        }
    } else if (value.isObject()) {
        const QJsonObject map = value.toObject();
        if (map.size() > 256) {
            return QStringLiteral("manifest declares more than 256 parameters");
        }
        QStringList names = map.keys();
        names.sort();
        for (const QString &name : names) {
            if (map.value(name).isObject()) {
                add(name, map.value(name).toObject());
            }
        }
    }
    return error;
}

// Entry must stay inside the script's own directory: a manifest is
// documentation plus parameters, not a pointer at arbitrary code.
QString resolveEntry(const QString &baseDir, const QString &entry, QString &error)
{
    if (entry.isEmpty()) {
        error = QStringLiteral("manifest does not name an entry file");
        return {};
    }
    const QFileInfo info(QDir(baseDir).absoluteFilePath(entry));
    if (info.suffix().compare(QLatin1String("py"), Qt::CaseInsensitive) != 0) {
        error = QStringLiteral("entry '%1' is not a .py file").arg(entry);
        return {};
    }
    const QString canonicalBase = QFileInfo(baseDir).canonicalFilePath();
    const QString canonicalEntry = info.canonicalFilePath();
    if (canonicalEntry.isEmpty()) {
        error = QStringLiteral("entry '%1' does not exist").arg(entry);
        return {};
    }
    if (!canonicalBase.isEmpty() && canonicalEntry != canonicalBase
        && !canonicalEntry.startsWith(canonicalBase + QLatin1Char('/'))) {
        error = QStringLiteral("entry '%1' escapes the script directory").arg(entry);
        return {};
    }
    return canonicalEntry;
}

void applyManifest(ScriptInfo &info, const QString &manifestPath, const QString &baseDir, const QString &defaultEntry)
{
    info.hasManifest = true;
    info.manifestPath = manifestPath;
    QFile file(manifestPath);
    // Discovery runs on every list/describe/run call: an unbounded
    // readAll() here lets one huge (or still-growing) manifest OOM
    // or stall the editor just by listing scripts. The pre-open size
    // check alone does not bound a file growing after the stat.
    if (file.size() > kMaxManifestBytes) {
        info.loadError = QStringLiteral("manifest %1 exceeds the %2-byte cap").arg(manifestPath).arg(kMaxManifestBytes);
        return;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        info.loadError = QStringLiteral("cannot read manifest %1").arg(manifestPath);
        return;
    }
    const QByteArray manifestBytes = file.read(kMaxManifestBytes + 1);
    if (manifestBytes.size() > kMaxManifestBytes) {
        info.loadError = QStringLiteral("manifest %1 exceeds the %2-byte cap").arg(manifestPath).arg(kMaxManifestBytes);
        return;
    }
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(manifestBytes, &parseError);
    if (!doc.isObject()) {
        info.loadError = QStringLiteral("manifest %1 is not a JSON object (%2 at offset %3)")
                             .arg(manifestPath, parseError.errorString())
                             .arg(parseError.offset);
        return;
    }
    const QJsonObject manifest = doc.object();
    const QString manifestId = manifest.value(QStringLiteral("id")).toString().trimmed();
    if (!manifestId.isEmpty() && manifestId != info.id) {
        // The file layout is the identity clients see in "list"; a
        // manifest claiming another id is an authoring bug, surface it
        // instead of silently renaming the script.
        info.loadError = QStringLiteral("manifest id '%1' does not match script id '%2'").arg(manifestId, info.id);
        return;
    }
    info.name = manifest.value(QStringLiteral("name")).toString().trimmed();
    if (info.name.isEmpty()) {
        info.name = manifest.value(QStringLiteral("title")).toString().trimmed();
    }
    if (info.name.isEmpty()) {
        info.name = info.id;
    }
    info.description = manifest.value(QStringLiteral("description")).toString();
    info.version = manifest.value(QStringLiteral("version")).toString();
    info.category = manifest.value(QStringLiteral("category")).toString();
    if (manifest.contains(QStringLiteral("destructive")) && !manifest.value(QStringLiteral("destructive")).isBool()) {
        // Fail closed: "destructive":"true" (or 1) used to coerce to
        // false and skip the confirm_token gate entirely.
        info.loadError = QStringLiteral("manifest 'destructive' must be a boolean");
        return;
    }
    info.destructive = manifest.value(QStringLiteral("destructive")).toBool(false);
    if (manifest.contains(QStringLiteral("timeout_seconds"))) {
        const QJsonValue timeout = manifest.value(QStringLiteral("timeout_seconds"));
        if (!timeout.isDouble() || !std::isfinite(timeout.toDouble())) {
            info.loadError = QStringLiteral("manifest 'timeout_seconds' must be a finite number");
            return;
        }
        // Clamp in the double domain: toInt() of 1e20 gave 0 and the
        // manifest timeout silently became the 300s default.
        info.timeoutSeconds = static_cast<int>(qBound(1.0, timeout.toDouble(), double(kMaxTimeoutSeconds)));
    }
    if (manifest.value(QStringLiteral("examples")).isArray()) {
        info.examples = manifest.value(QStringLiteral("examples")).toArray();
    }
    const QString paramError = parseParameters(info, manifest.value(QStringLiteral("parameters")));
    if (!paramError.isEmpty()) {
        info.loadError = paramError;
        return;
    }

    QString entry = manifest.value(QStringLiteral("entry")).toString().trimmed();
    if (entry.isEmpty()) {
        entry = manifest.value(QStringLiteral("script")).toString().trimmed();
    }
    if (entry.isEmpty()) {
        entry = manifest.value(QStringLiteral("file")).toString().trimmed();
    }
    if (entry.isEmpty()) {
        entry = defaultEntry;
    }
    QString error;
    info.entryPath = resolveEntry(baseDir, entry, error);
    if (info.entryPath.isEmpty()) {
        info.loadError = error;
    }
}

void discoverInDir(const SearchDir &search, std::vector<ScriptInfo> &out)
{
    const QDir dir(search.path);
    if (!dir.exists()) {
        return;
    }
    const auto alreadyKnown = [&out](const QString &id) {
        for (const ScriptInfo &info : out) {
            if (info.id == id) {
                return true;
            }
        }
        return false;
    };
    const QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &entry : entries) {
        if (entry.isDir()) {
            // Folder layout: <id>/manifest.json (or <id>/<id>.json).
            const QString id = entry.fileName();
            if (!validScriptId(id) || alreadyKnown(id)) {
                continue;
            }
            QString manifestPath = QDir(entry.absoluteFilePath()).absoluteFilePath(QStringLiteral("manifest.json"));
            if (!QFileInfo::exists(manifestPath)) {
                manifestPath = QDir(entry.absoluteFilePath()).absoluteFilePath(id + QStringLiteral(".json"));
            }
            if (!QFileInfo::exists(manifestPath)) {
                continue; // a plain subdirectory is not a script
            }
            ScriptInfo info;
            info.id = id;
            info.name = id;
            info.source = search.source;
            // Default entry candidates, in order.
            QString defaultEntry;
            const QStringList candidates{QStringLiteral("script.py"), id + QStringLiteral(".py"), QStringLiteral("main.py")};
            for (const QString &candidate : candidates) {
                if (QFileInfo::exists(QDir(entry.absoluteFilePath()).absoluteFilePath(candidate))) {
                    defaultEntry = candidate;
                    break;
                }
            }
            applyManifest(info, manifestPath, entry.absoluteFilePath(), defaultEntry);
            out.push_back(std::move(info));
        } else if (entry.suffix().compare(QLatin1String("py"), Qt::CaseInsensitive) == 0) {
            // Flat layout: <id>.py with optional <id>.json manifest.
            const QString id = entry.completeBaseName();
            if (!validScriptId(id) || alreadyKnown(id)) {
                continue;
            }
            ScriptInfo info;
            info.id = id;
            info.name = id;
            info.source = search.source;
            // sec-a3: a flat <id>.py symlink must not pull the entry
            // point outside the scripts folder (folder layout already
            // requires containment via resolveEntry).
            const QString canonicalEntry = entry.canonicalFilePath();
            const QString canonicalDir = QFileInfo(dir.absolutePath()).canonicalFilePath();
            if (canonicalEntry.isEmpty() || canonicalDir.isEmpty()
                || !canonicalEntry.startsWith(canonicalDir + QLatin1Char('/'))) {
                continue;
            }
            info.entryPath = canonicalEntry;
            const QString manifestPath = dir.absoluteFilePath(id + QStringLiteral(".json"));
            if (QFileInfo::exists(manifestPath)) {
                applyManifest(info, manifestPath, dir.absolutePath(), entry.fileName());
            }
            // Flat layout: the manifest's base dir is the whole search
            // root, so without this check a flat manifest could name
            // a sibling script's .py and run it under its own id --
            // bypassing that script's destructive gate -- and a
            // symlinked .py could point anywhere on disk.
            const QString canonicalRoot = QFileInfo(dir.absolutePath()).canonicalFilePath();
            if (info.loadError.isEmpty()
                && (info.entryPath != entry.canonicalFilePath()
                    || (!canonicalRoot.isEmpty() && !info.entryPath.startsWith(canonicalRoot + QLatin1Char('/'))))) {
                info.loadError = QStringLiteral("flat script entry must be its own .py file inside the scripts directory");
            }
            out.push_back(std::move(info));
        }
    }
}

// Fresh scan on every call: scripts are files the user may add while
// the editor runs, and the directories are small. No cache to stale.
std::vector<ScriptInfo> discoverScripts()
{
    std::vector<ScriptInfo> scripts;
    for (const SearchDir &dir : searchDirs()) {
        discoverInDir(dir, scripts);
    }
    return scripts;
}

const ScriptInfo *findScript(const std::vector<ScriptInfo> &scripts, const QString &id)
{
    for (const ScriptInfo &info : scripts) {
        if (info.id == id) {
            return &info;
        }
    }
    return nullptr;
}

QStringList scriptIds(const std::vector<ScriptInfo> &scripts)
{
    QStringList ids;
    for (const ScriptInfo &info : scripts) {
        ids.append(info.id);
    }
    return ids;
}

// ------------------------------------------------------------ describing

QJsonObject paramSchema(const ScriptParam &param)
{
    QJsonObject schema;
    if (!param.type.isEmpty()) {
        schema.insert(QStringLiteral("type"), param.type);
    }
    if (!param.description.isEmpty()) {
        schema.insert(QStringLiteral("description"), param.description);
    }
    if (param.hasDefault) {
        schema.insert(QStringLiteral("default"), param.defaultValue);
    }
    if (param.hasMinimum) {
        schema.insert(QStringLiteral("minimum"), param.minimum);
    }
    if (param.hasMaximum) {
        schema.insert(QStringLiteral("maximum"), param.maximum);
    }
    if (!param.enumValues.isEmpty()) {
        schema.insert(QStringLiteral("enum"), param.enumValues);
    }
    if (!param.items.isEmpty()) {
        schema.insert(QStringLiteral("items"), param.items);
    }
    return schema;
}

QJsonObject parameterSchema(const ScriptInfo &info)
{
    QJsonObject properties;
    QJsonArray required;
    for (const ScriptParam &param : info.params) {
        properties.insert(param.name, paramSchema(param));
        if (param.required) {
            required.append(param.name);
        }
    }
    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), required);
    // Bare scripts declare nothing and accept anything; manifested
    // scripts reject unknown parameters so typos fail loudly.
    schema.insert(QStringLiteral("additionalProperties"), !info.hasManifest);
    return schema;
}

QJsonObject scriptSummary(const ScriptInfo &info)
{
    QJsonObject out;
    out.insert(QStringLiteral("id"), info.id);
    out.insert(QStringLiteral("name"), info.name);
    out.insert(QStringLiteral("description"), info.description);
    out.insert(QStringLiteral("category"), info.category);
    out.insert(QStringLiteral("version"), info.version);
    out.insert(QStringLiteral("source"), info.source);
    out.insert(QStringLiteral("has_manifest"), info.hasManifest);
    out.insert(QStringLiteral("parameter_count"), int(info.params.size()));
    out.insert(QStringLiteral("destructive"), info.destructive);
    if (!info.loadError.isEmpty()) {
        out.insert(QStringLiteral("load_error"), info.loadError);
    }
    return out;
}

// ------------------------------------------------------------ validation

bool valueMatchesType(const QString &type, const QJsonValue &value)
{
    if (type.isEmpty()) {
        return true;
    }
    if (type == QLatin1String("string")) {
        return value.isString();
    }
    if (type == QLatin1String("boolean")) {
        return value.isBool();
    }
    if (type == QLatin1String("array")) {
        return value.isArray();
    }
    if (type == QLatin1String("object")) {
        return value.isObject();
    }
    if (type == QLatin1String("number")) {
        return value.isDouble();
    }
    if (type == QLatin1String("integer")) {
        if (!value.isDouble()) {
            return false;
        }
        const double d = value.toDouble();
        return std::isfinite(d) && std::floor(d) == d && d >= -9223372036854775808.0 && d < 9223372036854775808.0;
    }
    return true; // unknown manifest type: do not reject on an authoring bug
}

QString jsonTypeName(const QJsonValue &value)
{
    switch (value.type()) {
    case QJsonValue::Bool:
        return QStringLiteral("boolean");
    case QJsonValue::Double:
        return valueMatchesType(QStringLiteral("integer"), value) ? QStringLiteral("integer") : QStringLiteral("number");
    case QJsonValue::String:
        return QStringLiteral("string");
    case QJsonValue::Array:
        return QStringLiteral("array");
    case QJsonValue::Object:
        return QStringLiteral("object");
    case QJsonValue::Null:
        return QStringLiteral("null");
    default:
        return QStringLiteral("undefined");
    }
}

// Validate caller params, apply defaults. On failure returns false and
// fills @p problems with one actionable line per problem.
bool effectiveParams(const ScriptInfo &info, const QJsonObject &params, QJsonObject &effective, QStringList &problems)
{
    effective = params;
    if (!info.hasManifest) {
        return true; // bare script: nothing declared, pass through
    }
    QStringList declared;
    for (const ScriptParam &param : info.params) {
        declared.append(param.name);
        if (!params.contains(param.name)) {
            if (param.hasDefault) {
                effective.insert(param.name, param.defaultValue);
            } else if (param.required) {
                problems.append(QStringLiteral("missing required parameter \"%1\"%2")
                                    .arg(param.name,
                                         param.description.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(param.description)));
            }
            continue;
        }
        const QJsonValue value = params.value(param.name);
        if (!valueMatchesType(param.type, value)) {
            problems.append(QStringLiteral("parameter \"%1\" must be %2, got %3").arg(param.name, param.type, jsonTypeName(value)));
            continue;
        }
        if (value.isDouble()) {
            if (param.hasMinimum && value.toDouble() < param.minimum) {
                problems.append(QStringLiteral("parameter \"%1\" must be >= %2, got %3")
                                    .arg(param.name)
                                    .arg(param.minimum, 0, 'g', 15)
                                    .arg(value.toDouble(), 0, 'g', 15));
            }
            if (param.hasMaximum && value.toDouble() > param.maximum) {
                problems.append(QStringLiteral("parameter \"%1\" must be <= %2, got %3")
                                    .arg(param.name)
                                    .arg(param.maximum, 0, 'g', 15)
                                    .arg(value.toDouble(), 0, 'g', 15));
            }
        }
        if (!param.enumValues.isEmpty() && !param.enumValues.contains(value)) {
            problems.append(QStringLiteral("parameter \"%1\" must be one of the enum values in scripts describe").arg(param.name));
        }
    }
    for (const QString &key : params.keys()) {
        if (!declared.contains(key)) {
            problems.append(QStringLiteral("unknown parameter \"%1\" (declared: %2)")
                                .arg(key, declared.isEmpty() ? QStringLiteral("none") : declared.join(QStringLiteral(", "))));
        }
    }
    return problems.isEmpty();
}

// ------------------------------------------------------------- execution

struct RunState {
    QString jobId;
    QString scriptId;
    QProcess *process = nullptr; // GUI thread
    QByteArray stdoutData;
    QByteArray stderrData;
    qint64 totalOutputBytes = 0;
    bool outputLimitExceeded = false;
    bool settled = false;    // terminal state already mirrored
    bool cancelRequested = false;
    bool timedOut = false;
    int timeoutSeconds = kDefaultTimeoutSeconds;
};

void appendCapped(QByteArray &buffer, QByteArray chunk)
{
    if (chunk.size() > kMaxCapturedBytes) {
        const int half = kMaxCapturedBytes / 2;
        chunk = chunk.left(half) + QByteArrayLiteral("\n...[truncated]...\n") + chunk.right(half);
    }
    buffer.append(chunk);
    // Hysteresis (a17): only compact past 2x the cap. The old code
    // re-copied ~1MB (left()+right()) on EVERY readyRead chunk once
    // past the cap, on the GUI thread -- a chatty script cost
    // O(output^2 / chunk). Compaction is one memmove (remove the
    // middle, keep head+tail); retained bytes stay bounded by 2x
    // cap per stream, tailText() still caps the result.
    if (buffer.size() > 2 * kMaxCapturedBytes) {
        const int half = kMaxCapturedBytes / 2;
        buffer.remove(half, buffer.size() - kMaxCapturedBytes);
        buffer.insert(half, QByteArrayLiteral("\n...[truncated]...\n"));
    }
}

QString tailText(const QByteArray &data)
{
    QString text = QString::fromUtf8(data);
    if (text.size() > kMaxTailChars) {
        text = QStringLiteral("...") + text.right(kMaxTailChars);
    }
    return text;
}

// A script reports its result as a JSON object on stdout (the whole
// output, or the last non-empty line when it also logs). Anything else
// is wrapped so the job result shape never changes.
QJsonObject parseScriptOutput(const QByteArray &stdoutData)
{
    const QString text = QString::fromUtf8(stdoutData).trimmed();
    if (text.isEmpty()) {
        return {};
    }
    QJsonDocument doc = QJsonDocument::fromJson(text.toUtf8());
    if (!doc.isObject()) {
        const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        if (!lines.isEmpty()) {
            doc = QJsonDocument::fromJson(lines.last().trimmed().toUtf8());
        }
    }
    if (doc.isObject()) {
        return doc.object();
    }
    QJsonObject wrapped;
    wrapped.insert(QStringLiteral("text"), tailText(stdoutData));
    return wrapped;
}

QJsonObject runResult(const std::shared_ptr<RunState> &state, int exitCode)
{
    QJsonObject result;
    result.insert(QStringLiteral("script_id"), state->scriptId);
    result.insert(QStringLiteral("exit_code"), exitCode);
    result.insert(QStringLiteral("output"), parseScriptOutput(state->stdoutData));
    result.insert(QStringLiteral("stdout_tail"), tailText(state->stdoutData));
    result.insert(QStringLiteral("stderr_tail"), tailText(state->stderrData));
    return result;
}

void settleRun(const std::shared_ptr<RunState> &state, int exitCode, QProcess::ExitStatus exitStatus)
{
    if (state->settled) {
        return;
    }
    state->settled = true;
    auto &registry = JobRegistry::instance();
    if (state->cancelRequested) {
        QString ignored;
        registry.cancel(state->jobId, ignored); // no-op if jobs-cancel landed first
        return;
    }
    if (state->outputLimitExceeded) {
        registry.fail(state->jobId,
                      QStringLiteral("Script '%1' was killed after producing more than %2 bytes of output. "
                                     "Print a single JSON result object instead of streaming logs to stdout/stderr.")
                          .arg(state->scriptId)
                          .arg(kMaxTotalOutputBytes),
                      runResult(state, exitCode));
        return;
    }
    if (state->timedOut) {
        registry.fail(state->jobId,
                      QStringLiteral("Script '%1' timed out after %2s and was killed. Raise timeout_seconds "
                                     "(manifest cap permitting) or make the script faster.")
                          .arg(state->scriptId)
                          .arg(state->timeoutSeconds),
                      runResult(state, exitCode));
        return;
    }
    if (exitStatus != QProcess::NormalExit || exitCode != 0) {
        const QString detail = tailText(state->stderrData).trimmed();
        registry.fail(state->jobId,
                      QStringLiteral("Script '%1' exited with code %2.%3")
                          .arg(state->scriptId)
                          .arg(exitCode)
                          .arg(detail.isEmpty() ? QString() : QStringLiteral(" stderr tail: %1").arg(detail.right(1000))),
                      runResult(state, exitCode));
        return;
    }
    registry.complete(state->jobId, runResult(state, exitCode),
                      QStringLiteral("script '%1' finished").arg(state->scriptId));
}

// Kill the whole process tree, not just the interpreter: a script
// that spawned children (ffmpeg, a daemon, a sleep loop) must not
// outlive its timeout/cancel. Unix: the child is put in its own
// session at spawn (see startSubprocessRun), so killpg reaches
// every descendant that did not setsid itself. Windows has no
// equivalent without a Job Object; QProcess::kill is the fallback.
void killRunProcess(const std::shared_ptr<RunState> &state)
{
    QProcess *process = state->process;
    if (!process) {
        return;
    }
#ifndef Q_OS_WIN
    const qint64 pid = process->processId();
    if (pid > 1) {
        ::killpg(static_cast<pid_t>(pid), SIGKILL);
    }
#endif
    process->kill();
}

void accountOutput(const std::shared_ptr<RunState> &state, const QByteArray &chunk, QByteArray &buffer)
{
    state->totalOutputBytes += chunk.size();
    appendCapped(buffer, chunk);
    if (state->totalOutputBytes > kMaxTotalOutputBytes && !state->outputLimitExceeded) {
        // appendCapped bounds memory, but a flooding script still
        // pins the GUI thread in readyRead handlers forever.
        state->outputLimitExceeded = true;
        killRunProcess(state);
    }
}

void requestCancelRun(const std::shared_ptr<RunState> &state)
{
    if (state->settled) {
        return;
    }
    state->cancelRequested = true;
    if (state->process) {
        killRunProcess(state); // finished handler settles as cancelled
    } else {
        settleRun(state, -1, QProcess::CrashExit);
    }
}

QString pythonExecutable()
{
    // PATH scan cached per override value (a17): findExecutable stats
    // every PATH directory on every script run. Keyed by the env
    // override so changing it still takes effect; installing Python
    // mid-session needs a restart or the override.
    static QMutex mutex;
    static QString cachedOverride;
    static QString cached;
    static bool haveCached = false;
    const QString override = qEnvironmentVariable("MCPLIVE_SCRIPTS_PYTHON");
    QMutexLocker locker(&mutex);
    if (haveCached && override == cachedOverride) {
        return cached;
    }
    QString python;
    if (!override.isEmpty()) {
        const QFileInfo info(override);
        python = (info.isFile() && info.isExecutable()) ? info.canonicalFilePath() : QStandardPaths::findExecutable(override);
    } else {
        python = QStandardPaths::findExecutable(QStringLiteral("python3"));
        if (python.isEmpty()) {
            python = QStandardPaths::findExecutable(QStringLiteral("python"));
        }
    }
    cachedOverride = override;
    cached = python;
    haveCached = true;
    return python;
}

ToolResult startSubprocessRun(const ScriptInfo &info, const QJsonObject &effective, int timeoutSeconds)
{
    const QString python = pythonExecutable();
    if (python.isEmpty()) {
        return codedError(QStringLiteral("python_not_found"),
                          QStringLiteral("No python3 executable found on PATH, so script '%1' cannot run. Install "
                                         "Python 3 or set MCPLIVE_SCRIPTS_PYTHON to its path.")
                              .arg(info.id));
    }

    auto state = std::make_shared<RunState>();
    state->scriptId = info.id;
    state->timeoutSeconds = timeoutSeconds;
    {
        QJsonObject detail;
        detail.insert(QStringLiteral("script_id"), info.id);
        detail.insert(QStringLiteral("entry_path"), info.entryPath);
        detail.insert(QStringLiteral("params"), effective);
        detail.insert(QStringLiteral("timeout_seconds"), timeoutSeconds);
        std::weak_ptr<RunState> weak = state;
        state->jobId = JobRegistry::instance().create(QStringLiteral("script"), detail, [weak]() {
            // May run on any thread; QProcess is GUI-owned.
            auto locked = weak.lock();
            if (!locked) {
                return;
            }
            if (QCoreApplication::instance() && QThread::currentThread() != QCoreApplication::instance()->thread()) {
                QMetaObject::invokeMethod(
                    QCoreApplication::instance(), [locked]() { requestCancelRun(locked); }, Qt::QueuedConnection);
            } else {
                requestCancelRun(locked);
            }
        });
    }

    auto *process = new QProcess();
    state->process = process;
    process->setProgram(python);
    process->setArguments({QStringLiteral("-E"), QStringLiteral("-s"), info.entryPath}); // sec-b2: ignore PYTHON* env/user site
#ifndef Q_OS_WIN
    // Own session/process group so timeout/cancel can kill the
    // whole tree (killRunProcess), not just the interpreter.
    // Without this, killpg(pid) targets a group that does not exist.
    process->setChildProcessModifier([]() { ::setsid(); });
#endif
    process->setWorkingDirectory(QFileInfo(info.entryPath).absolutePath());
    // sec-a3: do not hand scripts the editor's whole environment
    // (API keys and other secrets live there), and do not let inherited
    // PYTHONPATH/PYTHONSTARTUP redirect imports. Keep only what a
    // desktop Python needs to start.
    QProcessEnvironment env;
    const QProcessEnvironment system = QProcessEnvironment::systemEnvironment();
    for (const char *key : {"PATH", "HOME", "USER", "LOGNAME", "LANG", "LC_ALL", "LC_CTYPE", "TERM",
                            "TMPDIR", "TEMP", "TMP", "SystemRoot", "WINDIR", "USERPROFILE", "APPDATA", "LOCALAPPDATA"}) {
        const QString value = system.value(QLatin1String(key));
        if (!value.isEmpty()) {
            env.insert(QLatin1String(key), value);
        }
    }
    env.insert(QStringLiteral("PYTHONNOUSERSITE"), QStringLiteral("1"));
    env.insert(QStringLiteral("MCPLIVE_SCRIPT_ID"), info.id);
    env.insert(QStringLiteral("PYTHONUNBUFFERED"), QStringLiteral("1"));
    // No __pycache__ writes for imported modules: avoids disk
    // writes/lock contention per run and read-only install failures.
    env.insert(QStringLiteral("PYTHONDONTWRITEBYTECODE"), QStringLiteral("1"));
    process->setProcessEnvironment(env);

    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [state, process]() {
        accountOutput(state, process->readAllStandardOutput(), state->stdoutData);
    });
    QObject::connect(process, &QProcess::readyReadStandardError, process, [state, process]() {
        accountOutput(state, process->readAllStandardError(), state->stderrData);
    });
    QObject::connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), process,
                     [state, process](int exitCode, QProcess::ExitStatus exitStatus) {
                         accountOutput(state, process->readAllStandardOutput(), state->stdoutData);
                         accountOutput(state, process->readAllStandardError(), state->stderrData);
                         state->process = nullptr;
                         settleRun(state, exitCode, exitStatus);
                         process->deleteLater();
                     });
    QObject::connect(process, &QProcess::errorOccurred, process, [state, process](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && !state->settled) {
            appendCapped(state->stderrData, process->errorString().toUtf8());
            state->process = nullptr;
            settleRun(state, -1, QProcess::CrashExit);
            process->deleteLater();
        }
    });
    QTimer::singleShot(timeoutSeconds * 1000, process, [state, process]() {
        if (!state->settled && state->process == process) {
            state->timedOut = true;
            killRunProcess(state); // finished handler settles as timed out
        }
    });

    if (state->settled) {
        // Cancelled via the registry before the process existed.
        state->process = nullptr;
        process->deleteLater();
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("run"));
        out.insert(QStringLiteral("script_id"), info.id);
        out.insert(QStringLiteral("job_id"), state->jobId);
        out.insert(QStringLiteral("state"), QStringLiteral("cancelled"));
        return ToolResult::ok(out);
    }
    JobRegistry::instance().markRunning(state->jobId, QStringLiteral("running script '%1'").arg(info.id));
#ifdef Q_OS_UNIX
    process->setChildProcessModifier([]() { ::setsid(); });
#endif
    process->start();
    // Input document, then close stdin so scripts reading to EOF proceed.
    QJsonObject input;
    input.insert(QStringLiteral("script_id"), info.id);
    input.insert(QStringLiteral("params"), effective);
    input.insert(QStringLiteral("dry_run"), false);
    QJsonObject context;
    context.insert(QStringLiteral("source"), QStringLiteral("mcp"));
    input.insert(QStringLiteral("context"), context);
    process->write(QJsonDocument(input).toJson(QJsonDocument::Compact));
    process->closeWriteChannel();

    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("run"));
    out.insert(QStringLiteral("script_id"), info.id);
    out.insert(QStringLiteral("job_id"), state->jobId);
    out.insert(QStringLiteral("kind"), QStringLiteral("script"));
    out.insert(QStringLiteral("state"), QStringLiteral("running"));
    out.insert(QStringLiteral("dry_run"), false);
    out.insert(QStringLiteral("effective_params"), effective);
    out.insert(QStringLiteral("timeout_seconds"), timeoutSeconds);
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Script is running as a job. Poll jobs action \"status\" with this job_id; the "
                              "result carries exit_code, the parsed JSON output and stdout/stderr tails. "
                              "jobs action \"cancel\" kills it."));
    return ToolResult::ok(out);
}

// -------------------------------------------------------------- handlers

ToolResult scriptsList(const QJsonObject &args)
{
    const QString query = args.value(QStringLiteral("query")).toString().trimmed().toLower();
    const QString category = args.value(QStringLiteral("category")).toString().trimmed().toLower();
    const std::vector<ScriptInfo> scripts = discoverScripts();

    QJsonArray listed;
    for (const ScriptInfo &info : scripts) {
        if (!category.isEmpty() && info.category.toLower() != category) {
            continue;
        }
        if (!query.isEmpty()) {
            const QString haystack = (info.id + QLatin1Char(' ') + info.name + QLatin1Char(' ') + info.description
                                      + QLatin1Char(' ') + info.category)
                                         .toLower();
            if (!haystack.contains(query)) {
                continue;
            }
        }
        listed.append(scriptSummary(info));
    }

    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("list"));
    out.insert(QStringLiteral("scripts"), listed);
    out.insert(QStringLiteral("count"), int(listed.size()));
    if (listed.isEmpty()) {
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("No scripts discovered. Installed scripts live in the AppData "
                                  "scripts/editor directory, user scripts in scripts/user (a .py file, "
                                  "optionally with a sibling .json manifest, or a folder with "
                                  "manifest.json); MCPLIVE_SCRIPTS_DIRS adds operator directories. "
                                  "Clear query/category filters if you set them."));
    } else {
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("Call scripts action \"describe\" with a script_id for its parameters "
                                  "and documentation before \"run\"."));
    }
    return ToolResult::ok(out);
}

// Shared id lookup for describe/run; fills @p error on failure.
const ScriptInfo *requireScript(const std::vector<ScriptInfo> &scripts, const QJsonObject &args, const QString &action,
                                ToolResult &error)
{
    const QString id = args.value(QStringLiteral("script_id")).toString().trimmed();
    if (id.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("scripts action \"%1\" needs \"script_id\" (an id from scripts action "
                                          "\"list\"). Call \"list\" first to discover available scripts.")
                               .arg(action));
        return nullptr;
    }
    const ScriptInfo *info = findScript(scripts, id);
    if (!info) {
        QJsonObject structured;
        structured.insert(QStringLiteral("available_script_ids"), QJsonArray::fromStringList(scriptIds(scripts)));
        error = codedError(QStringLiteral("script_not_found"),
                           QStringLiteral("No script with id '%1'. Available ids: %2. Call scripts action "
                                          "\"list\" to browse with descriptions.")
                               .arg(id, scripts.empty() ? QStringLiteral("(none discovered)")
                                                        : scriptIds(scripts).join(QStringLiteral(", "))),
                           structured);
        return nullptr;
    }
    return info;
}

ToolResult scriptsDescribe(const QJsonObject &args)
{
    const std::vector<ScriptInfo> scripts = discoverScripts();
    ToolResult error;
    const ScriptInfo *info = requireScript(scripts, args, QStringLiteral("describe"), error);
    if (!info) {
        return error;
    }

    QJsonObject out = scriptSummary(*info);
    out.insert(QStringLiteral("action"), QStringLiteral("describe"));
    out.insert(QStringLiteral("script_id"), info->id);
    out.insert(QStringLiteral("entry_path"), info->entryPath);
    out.insert(QStringLiteral("manifest_path"), info->manifestPath);
    out.insert(QStringLiteral("timeout_seconds"), info->timeoutSeconds);
    out.insert(QStringLiteral("parameter_schema"), parameterSchema(*info));
    QJsonArray parameters;
    for (const ScriptParam &param : info->params) {
        QJsonObject entry = paramSchema(param);
        entry.insert(QStringLiteral("name"), param.name);
        entry.insert(QStringLiteral("required"), param.required);
        parameters.append(entry);
    }
    out.insert(QStringLiteral("parameters"), parameters);
    if (!info->examples.isEmpty()) {
        out.insert(QStringLiteral("examples"), info->examples);
    }
    out.insert(QStringLiteral("hint"),
               info->hasManifest
                   ? QStringLiteral("Run with scripts action \"run\" {script_id, params} using "
                                    "parameter_schema; dry_run validates and shows effective params "
                                    "without executing.")
                   : QStringLiteral("This script has no manifest: no parameters are declared, so "
                                    "\"run\" passes params through unchecked. Prefer manifested "
                                    "scripts for documented parameters."));
    return ToolResult::ok(out);
}

ToolResult scriptsRun(const QJsonObject &args)
{
    const std::vector<ScriptInfo> scripts = discoverScripts();
    ToolResult error;
    const ScriptInfo *info = requireScript(scripts, args, QStringLiteral("run"), error);
    if (!info) {
        return error;
    }
    if (!info->loadError.isEmpty() || info->entryPath.isEmpty()) {
        return codedError(QStringLiteral("script_invalid"),
                          QStringLiteral("Script '%1' is discovered but not runnable: %2. Fix its manifest/entry "
                                         "on disk, then call scripts action \"list\" again.")
                              .arg(info->id, info->loadError.isEmpty() ? QStringLiteral("no entry file") : info->loadError));
    }

    QJsonObject params;
    if (args.contains(QStringLiteral("params"))) {
        if (!args.value(QStringLiteral("params")).isObject()) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("\"params\" must be an object keyed by parameter name; see scripts "
                                             "action \"describe\" {script_id: \"%1\"} for the schema.")
                                  .arg(info->id));
        }
        params = args.value(QStringLiteral("params")).toObject();
    }

    QJsonObject effective;
    QStringList problems;
    if (!effectiveParams(*info, params, effective, problems)) {
        QJsonObject structured;
        structured.insert(QStringLiteral("script_id"), info->id);
        structured.insert(QStringLiteral("problems"), QJsonArray::fromStringList(problems));
        structured.insert(QStringLiteral("parameter_schema"), parameterSchema(*info));
        return codedError(QStringLiteral("invalid_params"),
                          QStringLiteral("Invalid params for script '%1': %2. Fix them against parameter_schema "
                                         "(scripts action \"describe\") and retry; nothing ran.")
                              .arg(info->id, problems.join(QStringLiteral("; "))),
                          structured);
    }

    // Caller may shorten the manifest timeout, never extend past it.
    int timeoutSeconds = info->timeoutSeconds;
    if (args.value(QStringLiteral("timeout_seconds")).isDouble() && std::isfinite(args.value(QStringLiteral("timeout_seconds")).toDouble())) {
        timeoutSeconds = static_cast<int>(qBound(1.0, args.value(QStringLiteral("timeout_seconds")).toDouble(), double(info->timeoutSeconds)));
    }

    if (args.value(QStringLiteral("dry_run")).toBool(false)) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("run"));
        out.insert(QStringLiteral("script_id"), info->id);
        out.insert(QStringLiteral("dry_run"), true);
        out.insert(QStringLiteral("effective_params"), effective);
        out.insert(QStringLiteral("timeout_seconds"), timeoutSeconds);
        out.insert(QStringLiteral("destructive"), info->destructive);
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("Dry run: params validated, defaults applied, nothing executed. Repeat "
                                  "without dry_run to run%1.")
                       .arg(info->destructive ? QStringLiteral(" (destructive script: the confirm_token flow applies)")
                                              : QString()));
        return ToolResult::ok(out);
    }

    // sec-a3: scripts run is not classified destructive centrally (the
    // manifest decides), so this handler must validate the token
    // itself; presence of any string used to execute the script.
    const QString presentedToken = args.value(QStringLiteral("confirm_token")).toString();
    bool destructiveConfirmed = elicitationConfirmedForCurrentCall();
    if (info->destructive && !presentedToken.isEmpty()) {
        // A presented token must be valid even when elicitation also
        // confirmed: silently ignoring a forged/mismatched token
        // would mask a client that is not repeating the bound call.
        QString reason;
        if (!consumeBoundConfirmToken(presentedToken, QStringLiteral("scripts"), args, reason)) {
            return codedError(QStringLiteral("confirmation_required"),
                              QStringLiteral("Confirmation token rejected (%1). Call scripts action \"run\" again "
                                             "without confirm_token to get a fresh token and summary. Nothing ran.")
                                  .arg(reason));
        }
        destructiveConfirmed = true;
    }
    if (info->destructive && !destructiveConfirmed) {
        QJsonObject summary;
        summary.insert(QStringLiteral("code"), QStringLiteral("confirmation_required"));
        summary.insert(QStringLiteral("script_id"), info->id);
        summary.insert(QStringLiteral("effective_params"), effective);
        summary.insert(QStringLiteral("summary"),
                       QStringLiteral("Run destructive script '%1' (%2)").arg(info->id, info->name));
        summary.insert(QStringLiteral("confirm_token"), issueBoundConfirmToken(QStringLiteral("scripts"), args, summary));
        return ToolResult::error(
            QStringLiteral("Script '%1' is declared destructive in its manifest. Show the summary to the "
                           "user, then repeat the identical call with the returned confirm_token to run it. "
                           "Nothing ran yet.")
                .arg(info->id),
            summary);
    }

    // In-editor runner (Phase 18, timeline + undo) wins when installed;
    // it receives validated, defaulted parameters either way.
    if (runHook()) {
        ScriptRunRequest request;
        request.scriptId = info->id;
        request.params = effective;
        request.timeoutSeconds = timeoutSeconds;
        if (std::optional<ToolResult> delegated = runHook()(request)) {
            return *delegated;
        }
    }
    return startSubprocessRun(*info, effective, timeoutSeconds);
}

ToolResult scriptsHandler(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("list")) {
        return scriptsList(args);
    }
    if (action == QLatin1String("describe")) {
        return scriptsDescribe(args);
    }
    if (action == QLatin1String("run")) {
        return scriptsRun(args);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown scripts action '%1'. Valid actions: \"list\" (discovered scripts), "
                                     "\"describe\" {script_id} (documentation + parameter schema), \"run\" "
                                     "{script_id, params?, dry_run?} (execute as a job).")
                          .arg(action));
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject enumProp(const QStringList &values, const QString &description)
{
    QJsonObject p = prop(QStringLiteral("string"), description);
    p.insert(QStringLiteral("enum"), QJsonArray::fromStringList(values));
    return p;
}

} // namespace

void setScriptRunHook(ScriptRunHook hook)
{
    runHook() = std::move(hook);
}

void registerScriptTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp({QStringLiteral("list"), QStringLiteral("describe"), QStringLiteral("run")},
                               QStringLiteral("list: discovered editor/user Python scripts (optional query/category "
                                              "filters). describe: documentation + parameter schema for one "
                                              "script_id. run: execute one script_id with params as an async job.")));
    properties.insert(QStringLiteral("script_id"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Script id from action \"list\"; required for describe/run. Only "
                                          "discovered ids run — there is no arbitrary path or inline code.")));
    properties.insert(QStringLiteral("query"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("list filter: case-insensitive substring over id/name/description/category.")));
    properties.insert(QStringLiteral("category"),
                      prop(QStringLiteral("string"), QStringLiteral("list filter: exact category (case-insensitive).")));
    QJsonObject paramsProp;
    paramsProp.insert(QStringLiteral("type"), QStringLiteral("object"));
    paramsProp.insert(QStringLiteral("description"),
                      QStringLiteral("run parameters keyed by name, per the script's parameter_schema from "
                                     "\"describe\". Unknown parameters are rejected for manifested scripts; "
                                     "defaults are applied and echoed as effective_params."));
    paramsProp.insert(QStringLiteral("additionalProperties"), true);
    properties.insert(QStringLiteral("params"), paramsProp);
    properties.insert(QStringLiteral("dry_run"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("run only: validate params and return effective_params + plan without "
                                          "executing anything.")));
    QJsonObject timeoutProp = prop(QStringLiteral("integer"),
                                   QStringLiteral("run only: seconds before the script is killed. May only "
                                                  "shorten the manifest timeout (default 300, cap 3600)."));
    timeoutProp.insert(QStringLiteral("minimum"), 1);
    timeoutProp.insert(QStringLiteral("maximum"), kMaxTimeoutSeconds);
    properties.insert(QStringLiteral("timeout_seconds"), timeoutProp);
    properties.insert(QStringLiteral("confirm_token"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("run only: token from a confirmation_required response for a "
                                          "destructive script; repeat the identical call with it added.")));

    QJsonObject inputSchema;
    inputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    inputSchema.insert(QStringLiteral("properties"), properties);
    inputSchema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    inputSchema.insert(QStringLiteral("additionalProperties"), false);

    QJsonObject outputSchema;
    outputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    outputSchema.insert(QStringLiteral("additionalProperties"), true);

    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false); // run executes code
    annotations.insert(QStringLiteral("destructiveHint"), false); // per-manifest, gated in-handler
    annotations.insert(QStringLiteral("idempotentHint"), false);
    annotations.insert(QStringLiteral("openWorldHint"), true); // scripts may touch files/network

    ToolDef def;
    def.name = QStringLiteral("scripts");
    def.title = QStringLiteral("Editor Python scripts");
    def.description = QStringLiteral(
        "The editor's Python script library (Phase 18), same scripts and parameters as the UI. "
        "action \"list\" returns {scripts[{id, name, description, category, version, source, "
        "has_manifest, parameter_count, destructive}], count} (optional query/category filters); "
        "\"describe\" {script_id} returns full documentation with parameter_schema (JSON Schema), "
        "parameters with defaults/ranges and examples — call it before running; \"run\" {script_id, "
        "params?, dry_run?, timeout_seconds?, confirm_token?} validates params (unknown rejected, "
        "defaults applied), dry_run returns effective_params without executing, a real run starts "
        "an async job (kind \"script\") and returns {job_id, effective_params} — poll jobs status "
        "for {exit_code, output, stdout_tail, stderr_tail}. Only discovered script ids run (no "
        "arbitrary paths or inline code); destructive scripts need the confirm_token flow and "
        "read-only permission mode refuses run.");
    def.inputSchema = inputSchema;
    def.outputSchema = outputSchema;
    def.annotations = annotations;
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("scripts"), args, error)) {
            auditLog(QStringLiteral("scripts"), args, false);
            return error;
        }
        ToolResult result = scriptsHandler(args);
        auditLog(QStringLiteral("scripts"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
