/*
    SPDX-FileCopyrightText: 2026 mcplive contributors

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "scriptrunner.h"

#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>
#include <QUuid>

#include <cmath>
#include <limits>
#ifdef Q_OS_UNIX
#include <csignal>
#include <unistd.h>
#endif

using namespace ScriptRunnerNS;

namespace
{

const QStringList &knownTypes()
{
    static const QStringList types = {QStringLiteral("boolean"), QStringLiteral("integer"), QStringLiteral("number"), QStringLiteral("string"),
                                      QStringLiteral("enum"),    QStringLiteral("file"),    QStringLiteral("directory")};
    return types;
}

bool isNumericType(const QString &type)
{
    return type == QLatin1String("integer") || type == QLatin1String("number");
}

bool isStringType(const QString &type)
{
    return type == QLatin1String("string") || type == QLatin1String("enum") || type == QLatin1String("file") || type == QLatin1String("directory");
}

/** Anchored so authors write the interesting part only ("[a-z]+"). */
QRegularExpression anchoredPattern(const QString &pattern)
{
    return QRegularExpression(QStringLiteral("^(?:%1)$").arg(pattern));
}

/**
 * Check one value against one parameter declaration. On success
 * @p coerced holds the value to hand to the script (integers are
 * normalised so 5.0 arrives as 5).
 */
bool validateValue(const ScriptParameter &param, const QJsonValue &value, QJsonValue *coerced, QString *error)
{
    const auto fail = [error, &param](const QString &message) {
        if (error) {
            *error = QStringLiteral("parameter '%1': %2").arg(param.name, message);
        }
        return false;
    };

    if (param.type == QLatin1String("boolean")) {
        if (!value.isBool()) {
            return fail(QStringLiteral("expected boolean"));
        }
        *coerced = value;
        return true;
    }
    if (isNumericType(param.type)) {
        if (!value.isDouble() || !std::isfinite(value.toDouble())) {
            return fail(QStringLiteral("expected %1").arg(param.type));
        }
        const double number = value.toDouble();
        if (param.type == QLatin1String("integer")) {
            if (std::floor(number) != number) {
                return fail(QStringLiteral("expected integer, got %1").arg(number));
            }
            // Casting an out-of-range double to qint64 is UB and in
            // practice silently yields qint64 min (1e30 -> -2^63).
            if (number < -9223372036854775808.0 || number >= 9223372036854775808.0) {
                return fail(QStringLiteral("integer %1 is outside the 64-bit range").arg(number));
            }
            *coerced = QJsonValue(static_cast<qint64>(number));
        } else {
            *coerced = value;
        }
        if (param.hasMin && number < param.minValue) {
            return fail(QStringLiteral("%1 is below minimum %2").arg(number).arg(param.minValue));
        }
        if (param.hasMax && number > param.maxValue) {
            return fail(QStringLiteral("%1 is above maximum %2").arg(number).arg(param.maxValue));
        }
        return true;
    }
    // string-like types
    if (!value.isString()) {
        return fail(QStringLiteral("expected string"));
    }
    const QString text = value.toString();
    if (param.maxLength >= 0 && text.size() > param.maxLength) {
        return fail(QStringLiteral("longer than max_length %1").arg(param.maxLength));
    }
    if (param.type == QLatin1String("enum") && !param.choices.contains(text)) {
        return fail(QStringLiteral("'%1' is not one of: %2").arg(text, param.choices.join(QStringLiteral(", "))));
    }
    if (!param.pattern.isEmpty() && !anchoredPattern(param.pattern).match(text).hasMatch()) {
        return fail(QStringLiteral("'%1' does not match pattern %2").arg(text, param.pattern));
    }
    *coerced = value;
    return true;
}

/**
 * Signal the script's whole process group (Unix). Scripts routinely
 * spawn ffmpeg/children; terminating only the python child left
 * grandchildren running past timeout/cancel, still writing files.
 * The child is put in its own session in run() so -pid is its group.
 * Falls back to QProcess terminate/kill when no group is available
 * (Windows, or the process already exited).
 */
void signalProcessTree(QProcess *process, bool force)
{
#ifdef Q_OS_UNIX
    const qint64 pid = process->processId();
    if (pid > 1 && ::kill(-static_cast<pid_t>(pid), force ? SIGKILL : SIGTERM) == 0) {
        return;
    }
#endif
    if (force) {
        process->kill();
    } else {
        process->terminate();
    }
}

QString lastNonEmptyLine(const QString &text)
{
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (int i = lines.size() - 1; i >= 0; --i) {
        const QString line = lines.at(i).trimmed();
        if (!line.isEmpty()) {
            return line;
        }
    }
    return {};
}

} // namespace

QJsonObject ScriptParameter::toJson() const
{
    QJsonObject obj;
    obj.insert(QStringLiteral("name"), name);
    obj.insert(QStringLiteral("type"), type);
    obj.insert(QStringLiteral("label"), label);
    if (!description.isEmpty()) {
        obj.insert(QStringLiteral("description"), description);
    }
    obj.insert(QStringLiteral("required"), required);
    if (hasDefault) {
        obj.insert(QStringLiteral("default"), defaultValue);
    }
    if (hasMin) {
        obj.insert(QStringLiteral("min"), minValue);
    }
    if (hasMax) {
        obj.insert(QStringLiteral("max"), maxValue);
    }
    if (!choices.isEmpty()) {
        QJsonArray array;
        for (const QString &choice : choices) {
            array.append(choice);
        }
        obj.insert(QStringLiteral("choices"), array);
    }
    if (maxLength >= 0) {
        obj.insert(QStringLiteral("max_length"), maxLength);
    }
    if (!pattern.isEmpty()) {
        obj.insert(QStringLiteral("pattern"), pattern);
    }
    return obj;
}

const ScriptParameter *ScriptManifest::parameter(const QString &name) const
{
    for (const ScriptParameter &param : parameters) {
        if (param.name == name) {
            return &param;
        }
    }
    return nullptr;
}

QJsonObject ScriptManifest::toJson() const
{
    QJsonObject obj;
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("name"), name);
    if (!version.isEmpty()) {
        obj.insert(QStringLiteral("version"), version);
    }
    if (!description.isEmpty()) {
        obj.insert(QStringLiteral("description"), description);
    }
    if (!author.isEmpty()) {
        obj.insert(QStringLiteral("author"), author);
    }
    if (!documentation.isEmpty()) {
        obj.insert(QStringLiteral("documentation"), documentation);
    }
    obj.insert(QStringLiteral("entry"), QFileInfo(entryPath).fileName());
    obj.insert(QStringLiteral("timeout_seconds"), timeoutSeconds);
    if (!permissions.isEmpty()) {
        QJsonArray array;
        for (const QString &permission : permissions) {
            array.append(permission);
        }
        obj.insert(QStringLiteral("permissions"), array);
    }
    QJsonArray params;
    for (const ScriptParameter &param : parameters) {
        params.append(param.toJson());
    }
    obj.insert(QStringLiteral("parameters"), params);
    return obj;
}

QString ScriptRunResult::statusString() const
{
    switch (status) {
    case ScriptRunStatus::Success:
        return QStringLiteral("success");
    case ScriptRunStatus::Failed:
        return QStringLiteral("failed");
    case ScriptRunStatus::Timeout:
        return QStringLiteral("timeout");
    case ScriptRunStatus::Cancelled:
        return QStringLiteral("cancelled");
    case ScriptRunStatus::FailedToStart:
        return QStringLiteral("failed_to_start");
    case ScriptRunStatus::InvalidParams:
        return QStringLiteral("invalid_params");
    case ScriptRunStatus::NotFound:
        return QStringLiteral("not_found");
    }
    return QStringLiteral("failed");
}

QJsonObject ScriptRunResult::toJson() const
{
    QJsonObject obj;
    obj.insert(QStringLiteral("run_id"), runId);
    obj.insert(QStringLiteral("script_id"), scriptId);
    obj.insert(QStringLiteral("status"), statusString());
    obj.insert(QStringLiteral("exit_code"), exitCode);
    obj.insert(QStringLiteral("params"), effectiveParams);
    obj.insert(QStringLiteral("result"), result);
    obj.insert(QStringLiteral("stdout"), stdOut);
    obj.insert(QStringLiteral("stderr"), stdErr);
    obj.insert(QStringLiteral("output_truncated"), outputTruncated);
    obj.insert(QStringLiteral("traceback"), traceback);
    obj.insert(QStringLiteral("error"), errorMessage);
    if (!validationErrors.isEmpty()) {
        QJsonArray array;
        for (const QString &error : validationErrors) {
            array.append(error);
        }
        obj.insert(QStringLiteral("validation_errors"), array);
    }
    obj.insert(QStringLiteral("duration_ms"), static_cast<double>(durationMs));
    return obj;
}

// ---------------------------------------------------------------------------

struct ScriptRunner::ActiveRun
{
    ScriptRunResult result;
    QProcess *process = nullptr;
    QTimer *timeoutTimer = nullptr;
    QTimer *killTimer = nullptr;
    QElapsedTimer elapsed;
    QByteArray partialOut;
    QByteArray partialErr;
    bool timedOut = false;
    bool cancelled = false;
    bool failedToStart = false;
    bool done = false;
};

ScriptRunner::ScriptRunner(QObject *parent)
    : QObject(parent)
    , m_searchPaths(defaultSearchPaths())
{
}

ScriptRunner::~ScriptRunner()
{
    // Never leave orphaned python children behind, and never emit
    // finished() from the destructor: receivers may already be gone.
    const QMap<QString, ActiveRun *> active = m_active;
    m_active.clear();
    for (ActiveRun *run : active) {
        // waitForFinished() can deliver finished() synchronously; with
        // the connections cut it cannot re-enter finishRun() and delete
        // the run out from under this loop.
        run->process->disconnect(this);
        run->timeoutTimer->disconnect(this);
        run->killTimer->disconnect(this);
        if (run->process->state() != QProcess::NotRunning) {
            signalProcessTree(run->process, true);
            run->process->waitForFinished(1000);
        }
        delete run;
    }
}

QString ScriptRunner::userScriptsDirectory()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/user-scripts");
}

QStringList ScriptRunner::defaultSearchPaths()
{
    QStringList paths;
    const QString env = qEnvironmentVariable("KDENLIVE_SCRIPT_PATH");
    if (!env.isEmpty()) {
        paths += env.split(QDir::listSeparator(), Qt::SkipEmptyParts);
    }
    paths.append(userScriptsDirectory());
    paths += QStandardPaths::locateAll(QStandardPaths::AppDataLocation, QStringLiteral("scripts"), QStandardPaths::LocateDirectory);
    paths.removeDuplicates();
    return paths;
}

void ScriptRunner::setSearchPaths(const QStringList &paths)
{
    m_searchPaths = paths;
}

const ScriptManifest *ScriptRunner::script(const QString &id) const
{
    for (const ScriptManifest &manifest : m_scripts) {
        if (manifest.id == id) {
            return &manifest;
        }
    }
    return nullptr;
}

int ScriptRunner::discover()
{
    m_scripts.clear();
    m_discoveryErrors.clear();
    QStringList seenManifests; // canonical paths, roots may overlap

    const auto consider = [this, &seenManifests](const QString &manifestPath, const QString &root) {
        const QString canonical = QFileInfo(manifestPath).canonicalFilePath();
        if (!canonical.isEmpty() && seenManifests.contains(canonical)) {
            return;
        }
        seenManifests.append(canonical.isEmpty() ? manifestPath : canonical);

        ScriptManifest manifest;
        QStringList errors;
        if (!loadManifest(manifestPath, &manifest, &errors)) {
            m_discoveryErrors.append({manifestPath, errors.join(QStringLiteral("; "))});
            return;
        }
        if (const ScriptManifest *existing = script(manifest.id)) {
            m_discoveryErrors.append({manifestPath, QStringLiteral("duplicate id '%1', shadowed by %2").arg(manifest.id, existing->manifestPath)});
            return;
        }
        manifest.sourceRoot = root;
        m_scripts.append(manifest);
    };

    for (const QString &root : m_searchPaths) {
        const QDir dir(root);
        if (!dir.exists()) {
            continue;
        }
        // One subdirectory per script, each with its own manifest.json.
        const QFileInfoList subdirs = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo &subdir : subdirs) {
            const QString manifestPath = subdir.absoluteFilePath() + QStringLiteral("/manifest.json");
            if (QFileInfo::exists(manifestPath)) {
                consider(manifestPath, root);
            }
        }
        // Loose manifests directly in the root (single-file scripts,
        // or the root itself being one script's directory).
        const QFileInfoList loose = dir.entryInfoList({QStringLiteral("*.json")}, QDir::Files, QDir::Name);
        for (const QFileInfo &file : loose) {
            consider(file.absoluteFilePath(), root);
        }
    }
    return m_scripts.size();
}

bool ScriptRunner::loadManifest(const QString &manifestPath, ScriptManifest *out, QStringList *errors)
{
    QStringList problems;
    const auto problem = [&problems](const QString &message) { problems.append(message); };

    QFile file(manifestPath);
    // A manifest is documentation + a parameter list; cap it so a
    // multi-GB "manifest" cannot be slurped into memory on discovery
    // (which runs on the GUI thread / every MCP list call).
    if (QFileInfo(manifestPath).size() > 1024 * 1024) {
        problem(QStringLiteral("manifest is larger than 1 MiB"));
        if (errors) {
            *errors = problems;
        }
        return false;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        problem(QStringLiteral("cannot read manifest: %1").arg(file.errorString()));
        if (errors) {
            *errors = problems;
        }
        return false;
    }
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (!doc.isObject()) {
        problem(QStringLiteral("manifest is not a JSON object (%1 at offset %2)").arg(parseError.errorString()).arg(parseError.offset));
        if (errors) {
            *errors = problems;
        }
        return false;
    }
    const QJsonObject root = doc.object();
    ScriptManifest manifest;
    manifest.manifestPath = QFileInfo(manifestPath).absoluteFilePath();
    manifest.directory = QFileInfo(manifestPath).absolutePath();

    static const QRegularExpression idPattern(QStringLiteral("^[a-z0-9][a-z0-9_-]*$"));
    manifest.id = root.value(QStringLiteral("id")).toString();
    if (!idPattern.match(manifest.id).hasMatch()) {
        problem(QStringLiteral("'id' is required and must match [a-z0-9][a-z0-9_-]*"));
    }
    manifest.name = root.value(QStringLiteral("name")).toString();
    if (manifest.name.isEmpty()) {
        problem(QStringLiteral("'name' is required"));
    }
    manifest.version = root.value(QStringLiteral("version")).toString();
    manifest.description = root.value(QStringLiteral("description")).toString();
    manifest.author = root.value(QStringLiteral("author")).toString();
    manifest.documentation = root.value(QStringLiteral("documentation")).toString();

    // Entry: relative .py file that stays inside the manifest directory,
    // so a manifest cannot point the runner at arbitrary files elsewhere.
    const QString entry = root.value(QStringLiteral("entry")).toString();
    if (entry.isEmpty() || QFileInfo(entry).isAbsolute() || !entry.endsWith(QLatin1String(".py"))) {
        problem(QStringLiteral("'entry' is required and must be a relative .py path"));
    } else {
        const QString resolved = QDir::cleanPath(manifest.directory + QLatin1Char('/') + entry);
        // Canonicalize both sides: a lexical check lets a symlinked
        // entry (or symlinked subdir) point anywhere on disk, which
        // breaks the "manifest is not a pointer at arbitrary code"
        // contract the MCP tool already enforces.
        const QString canonicalDir = QFileInfo(manifest.directory).canonicalFilePath();
        const QString canonicalEntry = QFileInfo(resolved).canonicalFilePath();
        if (!resolved.startsWith(manifest.directory + QLatin1Char('/')) || canonicalEntry.isEmpty()
            || (!canonicalDir.isEmpty() && !canonicalEntry.startsWith(canonicalDir + QLatin1Char('/')))) {
            problem(QStringLiteral("'entry' escapes the script directory"));
        } else if (!QFileInfo(canonicalEntry).isFile()) {
            problem(QStringLiteral("entry is not a regular file: %1").arg(entry));
        } else {
            manifest.entryPath = canonicalEntry;
        }
    }

    if (root.contains(QStringLiteral("timeout_seconds"))) {
        const QJsonValue value = root.value(QStringLiteral("timeout_seconds"));
        if (!value.isDouble() || !std::isfinite(value.toDouble())) {
            problem(QStringLiteral("'timeout_seconds' must be a finite number"));
        } else {
            // Clamp before casting: static_cast<int>(1e20) is UB and
            // produced 1s instead of the documented maximum.
            manifest.timeoutSeconds = static_cast<int>(qBound(1.0, value.toDouble(), double(kMaxTimeoutSeconds)));
        }
    }

    if (root.contains(QStringLiteral("permissions"))) {
        const QJsonValue value = root.value(QStringLiteral("permissions"));
        if (!value.isArray()) {
            problem(QStringLiteral("'permissions' must be an array of strings"));
        } else {
            if (value.toArray().size() > 64) {
                problem(QStringLiteral("'permissions' has more than 64 entries"));
            }
            for (const QJsonValue &permission : value.toArray()) {
                if (permission.isString() && !permission.toString().isEmpty()) {
                    manifest.permissions.append(permission.toString());
                } else {
                    problem(QStringLiteral("'permissions' must be an array of strings"));
                    break;
                }
            }
        }
    }

    if (root.contains(QStringLiteral("parameters"))) {
        const QJsonValue value = root.value(QStringLiteral("parameters"));
        if (!value.isArray()) {
            problem(QStringLiteral("'parameters' must be an array"));
        } else {
            if (value.toArray().size() > 256) {
                problem(QStringLiteral("'parameters' has more than 256 entries"));
            }
            static const QRegularExpression namePattern(QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*$"));
            QStringList seenNames;
            for (const QJsonValue &item : value.toArray()) {
                if (!item.isObject()) {
                    problem(QStringLiteral("each parameter must be an object"));
                    continue;
                }
                const QJsonObject obj = item.toObject();
                ScriptParameter param;
                param.name = obj.value(QStringLiteral("name")).toString();
                param.type = obj.value(QStringLiteral("type")).toString();
                param.label = obj.value(QStringLiteral("label")).toString(param.name);
                param.description = obj.value(QStringLiteral("description")).toString();
                // Fail closed on type-confused fields: "required":"true"
                // used to coerce to false, silently making a required
                // parameter optional (same class as destructive gates).
                if (obj.contains(QStringLiteral("required")) && !obj.value(QStringLiteral("required")).isBool()) {
                    problem(QStringLiteral("parameter '%1': 'required' must be a boolean").arg(param.name));
                }
                if ((obj.contains(QStringLiteral("label")) && !obj.value(QStringLiteral("label")).isString())
                    || (obj.contains(QStringLiteral("description")) && !obj.value(QStringLiteral("description")).isString())) {
                    problem(QStringLiteral("parameter '%1': 'label'/'description' must be strings").arg(param.name));
                }
                param.required = obj.value(QStringLiteral("required")).toBool(false);

                if (!namePattern.match(param.name).hasMatch()) {
                    problem(QStringLiteral("parameter name '%1' must match [A-Za-z_][A-Za-z0-9_]*").arg(param.name));
                    continue;
                }
                if (seenNames.contains(param.name)) {
                    problem(QStringLiteral("duplicate parameter '%1'").arg(param.name));
                    continue;
                }
                seenNames.append(param.name);
                if (!knownTypes().contains(param.type)) {
                    problem(QStringLiteral("parameter '%1': unknown type '%2' (expected one of: %3)")
                                .arg(param.name, param.type, knownTypes().join(QStringLiteral(", "))));
                    continue;
                }
                if (obj.contains(QStringLiteral("min")) || obj.contains(QStringLiteral("max"))) {
                    if (!isNumericType(param.type)) {
                        problem(QStringLiteral("parameter '%1': min/max only apply to integer/number").arg(param.name));
                    } else {
                        // "min":"5" used to become min=0 silently.
                        const QJsonValue minV = obj.value(QStringLiteral("min"));
                        const QJsonValue maxV = obj.value(QStringLiteral("max"));
                        if ((obj.contains(QStringLiteral("min")) && (!minV.isDouble() || !std::isfinite(minV.toDouble())))
                            || (obj.contains(QStringLiteral("max")) && (!maxV.isDouble() || !std::isfinite(maxV.toDouble())))) {
                            problem(QStringLiteral("parameter '%1': min/max must be finite numbers").arg(param.name));
                        }
                        param.hasMin = obj.contains(QStringLiteral("min")) && minV.isDouble();
                        param.hasMax = obj.contains(QStringLiteral("max")) && maxV.isDouble();
                        param.minValue = minV.toDouble();
                        param.maxValue = maxV.toDouble();
                        if (param.hasMin && param.hasMax && param.minValue > param.maxValue) {
                            problem(QStringLiteral("parameter '%1': min is greater than max").arg(param.name));
                        }
                    }
                }
                if (param.type == QLatin1String("enum")) {
                    const QJsonValue choices = obj.value(QStringLiteral("choices"));
                    if (!choices.isArray() || choices.toArray().isEmpty() || choices.toArray().size() > 1024) {
                        problem(QStringLiteral("parameter '%1': enum needs a non-empty 'choices' array").arg(param.name));
                    } else {
                        for (const QJsonValue &choice : choices.toArray()) {
                            if (!choice.isString() || choice.toString().isEmpty() || param.choices.contains(choice.toString())) {
                                problem(QStringLiteral("parameter '%1': choices must be unique non-empty strings").arg(param.name));
                                break;
                            }
                            param.choices.append(choice.toString());
                        }
                    }
                } else if (obj.contains(QStringLiteral("choices"))) {
                    problem(QStringLiteral("parameter '%1': 'choices' only applies to enum").arg(param.name));
                }
                if (obj.contains(QStringLiteral("max_length"))) {
                    const QJsonValue maxLength = obj.value(QStringLiteral("max_length"));
                    if (!isStringType(param.type) || !maxLength.isDouble() || !std::isfinite(maxLength.toDouble()) || maxLength.toDouble() < 1) {
                        problem(QStringLiteral("parameter '%1': 'max_length' must be a positive number on a string-like type").arg(param.name));
                    } else {
                        // static_cast<int>(1e20) is UB and yielded a
                        // negative maxLength, i.e. no limit at all.
                        param.maxLength = static_cast<int>(qMin(maxLength.toDouble(), double(std::numeric_limits<int>::max())));
                    }
                }
                if (obj.contains(QStringLiteral("pattern"))) {
                    if (param.type != QLatin1String("string")) {
                        problem(QStringLiteral("parameter '%1': 'pattern' only applies to string").arg(param.name));
                    } else if (!obj.value(QStringLiteral("pattern")).isString() || obj.value(QStringLiteral("pattern")).toString().isEmpty()
                               || obj.value(QStringLiteral("pattern")).toString().size() > 512) {
                        problem(QStringLiteral("parameter '%1': 'pattern' must be a non-empty string of at most 512 characters").arg(param.name));
                    } else {
                        param.pattern = obj.value(QStringLiteral("pattern")).toString();
                        if (!anchoredPattern(param.pattern).isValid()) {
                            problem(QStringLiteral("parameter '%1': invalid pattern").arg(param.name));
                            param.pattern.clear();
                        }
                    }
                }
                if (obj.contains(QStringLiteral("default"))) {
                    if (param.required) {
                        problem(QStringLiteral("parameter '%1': 'required' and 'default' contradict each other").arg(param.name));
                    }
                    QJsonValue coerced;
                    QString error;
                    if (validateValue(param, obj.value(QStringLiteral("default")), &coerced, &error)) {
                        param.hasDefault = true;
                        param.defaultValue = coerced;
                    } else {
                        problem(QStringLiteral("invalid default: %1").arg(error));
                    }
                }
                manifest.parameters.append(param);
            }
        }
    }

    if (!problems.isEmpty()) {
        if (errors) {
            *errors = problems;
        }
        return false;
    }
    if (out) {
        *out = manifest;
    }
    return true;
}

bool ScriptRunner::validateParams(const ScriptManifest &manifest, const QJsonObject &params, QJsonObject *effectiveParams, QStringList *errors)
{
    QStringList problems;
    QJsonObject effective;

    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        if (!manifest.parameter(it.key())) {
            problems.append(QStringLiteral("unknown parameter '%1'").arg(it.key()));
        }
    }
    for (const ScriptParameter &param : manifest.parameters) {
        if (params.contains(param.name)) {
            QJsonValue coerced;
            QString error;
            if (validateValue(param, params.value(param.name), &coerced, &error)) {
                effective.insert(param.name, coerced);
            } else {
                problems.append(error);
            }
        } else if (param.hasDefault) {
            effective.insert(param.name, param.defaultValue);
        } else if (param.required) {
            problems.append(QStringLiteral("missing required parameter '%1'").arg(param.name));
        }
        // Optional without default: simply absent from effective params.
    }

    if (!problems.isEmpty()) {
        if (errors) {
            *errors = problems;
        }
        return false;
    }
    if (effectiveParams) {
        *effectiveParams = effective;
    }
    return true;
}

QString ScriptRunner::pythonExecutable() const
{
    if (!m_pythonExecutable.isEmpty()) {
        return m_pythonExecutable;
    }
    QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
    if (python.isEmpty()) {
        python = QStandardPaths::findExecutable(QStringLiteral("python"));
    }
    return python;
}

QString ScriptRunner::run(const QString &scriptId, const QJsonObject &params, const RunOptions &options, ScriptRunResult *immediateResult)
{
    ScriptRunResult result;
    result.runId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    result.scriptId = scriptId;

    const ScriptManifest *manifest = script(scriptId);
    QStringList validationErrors;
    if (!manifest) {
        result.status = ScriptRunStatus::NotFound;
        result.errorMessage = QStringLiteral("unknown script '%1' (discover() found %2 scripts)").arg(scriptId).arg(m_scripts.size());
    } else if (!validateParams(*manifest, params, &result.effectiveParams, &validationErrors)) {
        result.status = ScriptRunStatus::InvalidParams;
        result.validationErrors = validationErrors;
        result.errorMessage = validationErrors.join(QStringLiteral("; "));
    }
    if (!manifest || result.status == ScriptRunStatus::InvalidParams) {
        if (immediateResult) {
            *immediateResult = result;
        }
        // Same finished() path as a real run, but queued so callers can
        // connect after run() returns and still not miss it.
        QMetaObject::invokeMethod(
            this, [this, result]() { Q_EMIT finished(result.runId, result); }, Qt::QueuedConnection);
        return {};
    }

    auto *run = new ActiveRun;
    run->result = result;
    run->elapsed.start();

    auto *process = new QProcess(this);
    run->process = process;
    process->setProgram(pythonExecutable());
    process->setArguments({QStringLiteral("-u"), manifest->entryPath});
    process->setWorkingDirectory(manifest->directory);
    process->setProcessChannelMode(QProcess::SeparateChannels);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("PYTHONUNBUFFERED"), QStringLiteral("1"));
    env.insert(QStringLiteral("KDENLIVE_SCRIPT_ID"), scriptId);
    process->setProcessEnvironment(env);

    const int timeoutSeconds = options.timeoutSeconds > 0 ? qBound(1, options.timeoutSeconds, kMaxTimeoutSeconds) : manifest->timeoutSeconds;
    auto *timeoutTimer = new QTimer(this);
    run->timeoutTimer = timeoutTimer;
    timeoutTimer->setSingleShot(true);
    timeoutTimer->setInterval(timeoutSeconds * 1000);
    auto *killTimer = new QTimer(this);
    run->killTimer = killTimer;
    killTimer->setSingleShot(true);
    killTimer->setInterval(kKillGraceMs);

    const QString runId = result.runId;
    m_active.insert(runId, run);

    connect(process, &QProcess::readyReadStandardOutput, this, [this, run]() { appendOutput(run, false, run->process->readAllStandardOutput()); });
    connect(process, &QProcess::readyReadStandardError, this, [this, run]() { appendOutput(run, true, run->process->readAllStandardError()); });
    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, [this, run](int exitCode, QProcess::ExitStatus exitStatus) {
        run->result.exitCode = exitCode;
        if (exitStatus == QProcess::CrashExit && !run->timedOut && !run->cancelled) {
            run->result.errorMessage = QStringLiteral("script crashed (exit code %1)").arg(exitCode);
        }
        finishRun(run);
    });
    connect(process, &QProcess::errorOccurred, this, [this, run](QProcess::ProcessError error) {
        // Only FailedToStart has no matching finished() signal; crashes
        // are reported through finished() with CrashExit.
        if (error == QProcess::FailedToStart) {
            run->failedToStart = true;
            run->result.errorMessage = QStringLiteral("could not start python interpreter '%1': %2")
                                           .arg(run->process->program(), run->process->errorString());
            finishRun(run);
        }
    });
    connect(timeoutTimer, &QTimer::timeout, this, [run]() {
        run->timedOut = true;
        signalProcessTree(run->process, false);
        run->killTimer->start();
    });
    connect(killTimer, &QTimer::timeout, this, [run]() {
        if (run->process->state() != QProcess::NotRunning) {
            signalProcessTree(run->process, true);
        }
    });

    QJsonObject request;
    request.insert(QStringLiteral("script_id"), scriptId);
    request.insert(QStringLiteral("params"), result.effectiveParams);
    request.insert(QStringLiteral("context"), options.context);

#ifdef Q_OS_UNIX
    // Own session/process group so timeout/cancel can signal the
    // whole tree (see signalProcessTree), not just the python child.
    process->setChildProcessModifier([]() { ::setsid(); });
#endif
    process->start();
    // QProcess buffers stdin writes made before the child is up.
    process->write(QJsonDocument(request).toJson(QJsonDocument::Compact));
    process->closeWriteChannel();
    timeoutTimer->start();
    return runId;
}

ScriptRunResult ScriptRunner::runBlocking(const QString &scriptId, const QJsonObject &params, const RunOptions &options)
{
    ScriptRunResult immediate;
    const QString runId = run(scriptId, params, options, &immediate);
    if (runId.isEmpty()) {
        return immediate;
    }
    ScriptRunResult finalResult;
    QEventLoop loop;
    const QMetaObject::Connection connection = connect(this, &ScriptRunner::finished, &loop,
                                                       [runId, &finalResult, &loop](const QString &finishedRunId, const ScriptRunResult &result) {
                                                           if (finishedRunId == runId) {
                                                               finalResult = result;
                                                               loop.quit();
                                                           }
                                                       });
    loop.exec();
    disconnect(connection);
    return finalResult;
}

bool ScriptRunner::cancel(const QString &runId)
{
    ActiveRun *run = m_active.value(runId, nullptr);
    if (!run || run->done) {
        return false;
    }
    run->cancelled = true;
    signalProcessTree(run->process, false);
    run->killTimer->start();
    return true;
}

bool ScriptRunner::isRunning(const QString &runId) const
{
    return m_active.contains(runId);
}

QStringList ScriptRunner::activeRunIds() const
{
    return m_active.keys();
}

void ScriptRunner::appendOutput(ActiveRun *run, bool isStderr, const QByteArray &chunk)
{
    QByteArray &partial = isStderr ? run->partialErr : run->partialOut;
    partial += chunk;

    int newline = -1;
    while ((newline = partial.indexOf('\n')) >= 0) {
        QByteArray rawLine = partial.left(newline);
        partial.remove(0, newline + 1);
        if (rawLine.endsWith('\r')) {
            rawLine.chop(1);
        }
        const QString line = QString::fromUtf8(rawLine);

        QString &captured = isStderr ? run->result.stdErr : run->result.stdOut;
        const int room = kMaxCapturedOutputBytes - captured.size();
        if (room > 0) {
            // Append at most the remaining room: checking only
            // "size < cap" let one long line blow past the cap.
            captured += QString(line + QLatin1Char('\n')).left(room);
            if (line.size() + 1 > room) {
                run->result.outputTruncated = true;
            }
        } else {
            run->result.outputTruncated = true;
        }

        if (!isStderr && line.startsWith(QLatin1String("MCPLIVE_PROGRESS "))) {
            const QJsonDocument doc = QJsonDocument::fromJson(line.mid(17).toUtf8());
            if (doc.isObject()) {
                const int percent = qBound(0, doc.object().value(QStringLiteral("percent")).toInt(0), 100);
                Q_EMIT progress(run->result.runId, percent, doc.object().value(QStringLiteral("message")).toString());
                continue;
            }
        }
        if (!isStderr && line.startsWith(QLatin1String("MCPLIVE_RESULT "))) {
            const QJsonDocument doc = QJsonDocument::fromJson(line.mid(15).toUtf8());
            if (doc.isObject()) {
                run->result.result = doc.object();
                continue;
            }
        }
        Q_EMIT outputLine(run->result.runId, isStderr, line);
    }
    // A script spewing one endless line must not grow this unbounded.
    if (partial.size() > kMaxCapturedOutputBytes) {
        partial = partial.right(kMaxCapturedOutputBytes);
        run->result.outputTruncated = true;
    }
}

void ScriptRunner::finishRun(ActiveRun *run)
{
    if (run->done) {
        return;
    }
    run->done = true;
    run->timeoutTimer->stop();
    run->killTimer->stop();

    // Flush whatever partial last lines remain (no trailing newline).
    if (!run->partialOut.isEmpty()) {
        appendOutput(run, false, QByteArrayLiteral("\n"));
    }
    if (!run->partialErr.isEmpty()) {
        appendOutput(run, true, QByteArrayLiteral("\n"));
    }

    ScriptRunResult &result = run->result;
    result.durationMs = run->elapsed.elapsed();

    const QString marker = QStringLiteral("Traceback (most recent call last):");
    const int tracebackStart = result.stdErr.lastIndexOf(marker);
    if (tracebackStart >= 0) {
        result.traceback = result.stdErr.mid(tracebackStart).trimmed();
    }

    if (run->failedToStart) {
        result.status = ScriptRunStatus::FailedToStart;
    } else if (run->timedOut) {
        result.status = ScriptRunStatus::Timeout;
        result.errorMessage = QStringLiteral("script timed out after %1 s and was killed").arg(run->timeoutTimer->interval() / 1000);
    } else if (run->cancelled) {
        result.status = ScriptRunStatus::Cancelled;
        result.errorMessage = QStringLiteral("script was cancelled");
    } else if (result.exitCode == 0 && result.errorMessage.isEmpty()) {
        result.status = ScriptRunStatus::Success;
    } else {
        result.status = ScriptRunStatus::Failed;
        if (result.errorMessage.isEmpty()) {
            result.errorMessage = !result.traceback.isEmpty() ? lastNonEmptyLine(result.traceback) : lastNonEmptyLine(result.stdErr);
            if (result.errorMessage.isEmpty()) {
                result.errorMessage = QStringLiteral("script exited with code %1").arg(result.exitCode);
            }
        }
    }

    m_active.remove(result.runId);
    const ScriptRunResult finalResult = result;
    // Cut every lambda capturing `run` before deleting it: a late
    // readyRead/errorOccurred must not touch freed memory.
    run->process->disconnect(this);
    run->timeoutTimer->disconnect(this);
    run->killTimer->disconnect(this);
    run->process->deleteLater();
    run->timeoutTimer->deleteLater();
    run->killTimer->deleteLater();
    delete run;
    Q_EMIT finished(finalResult.runId, finalResult);
}
