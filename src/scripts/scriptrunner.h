/*
    SPDX-FileCopyrightText: 2026 mcplive contributors

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

/**
 * @brief Core runner for user/library Python scripts (Fase 18).
 *
 * This is the non-UI heart of "scripts inside the editor": it discovers
 * scripts from manifest files, validates caller-supplied parameters
 * against the manifest schema, and runs the script entry point in a
 * child `python3` process (QProcess) with a timeout, captured output
 * and a parsed Python traceback on failure. The GUI, the MCP tools and
 * the bundled script library are expected to sit on top of this class
 * and share exactly the same manifests and parameters.
 *
 * A script is a directory containing a `manifest.json` plus the Python
 * entry file named by the manifest, e.g.:
 *
 * @code
 *   cut-silence/
 *     manifest.json
 *     cut_silence.py
 * @endcode
 *
 * A loose `<something>.json` manifest directly inside a search root is
 * also accepted (entry resolved relative to that root), which keeps
 * single-file user scripts simple.
 *
 * Manifest schema (JSON object):
 * @code
 * {
 *   "id": "cut-silence",              // required, [a-z0-9][a-z0-9_-]*
 *   "name": "Cut silences",           // required, human readable
 *   "version": "1.0.0",               // optional
 *   "description": "What it does…",   // optional, shown in the UI
 *   "author": "…",                    // optional
 *   "entry": "cut_silence.py",        // required, relative to manifest dir
 *   "timeout_seconds": 300,           // optional, clamped to [1, 86400]
 *   "permissions": ["timeline.write"],// optional, declared, not enforced here
 *   "documentation": "Long docs…",    // optional inline docs (markdown)
 *   "parameters": [                   // optional, may be empty
 *     {
 *       "name": "threshold_db",       // required, [A-Za-z_][A-Za-z0-9_]*
 *       "type": "number",             // boolean|integer|number|string|
 *                                     // enum|file|directory
 *       "label": "Threshold (dB)",    // optional, defaults to name
 *       "description": "…",           // optional, per-parameter docs
 *       "default": -40,               // optional; must match type/range
 *       "required": false,            // optional; required + default is
 *                                     // contradictory and rejected
 *       "min": -90, "max": 0,         // integer/number only
 *       "choices": ["a", "b"],        // enum only, non-empty strings
 *       "max_length": 200,            // string/file/directory only
 *       "pattern": "^[a-z]+$"         // string only, QRegularExpression
 *     }
 *   ]
 * }
 * @endcode
 *
 * Run protocol: the child is `python3 -u <entry>` (no shell). One JSON
 * object is written to its stdin and stdin is then closed:
 * @code
 * {"script_id": "cut-silence", "params": {…effective params…},
 *  "context": {…caller-supplied, opaque to the runner…}}
 * @endcode
 * `params` always contains every declared parameter that has a value
 * (caller value or manifest default), already type-checked/coerced.
 * The working directory is the manifest directory. The environment
 * inherits the parent's, plus PYTHONUNBUFFERED=1 and
 * KDENLIVE_SCRIPT_ID=<id>.
 *
 * Script output protocol (stdout, line based):
 *  - `MCPLIVE_PROGRESS {"percent": 42, "message": "…"}` → progress()
 *  - `MCPLIVE_RESULT {…any JSON object…}` → ScriptRunResult::result
 *    (last such line wins)
 *  - every other stdout line, and every stderr line, is forwarded via
 *    outputLine() and accumulated (capped) in the final result.
 * Exit code 0 means success; anything else is a failure and the last
 * Python traceback block found on stderr is extracted verbatim into
 * ScriptRunResult::traceback so the UI can show it without the editor
 * ever crashing because a script did.
 */

class QProcess;
class QTimer;

namespace ScriptRunnerNS
{

/** One configurable parameter declared by a manifest. */
struct ScriptParameter
{
    QString name;
    QString type; ///< boolean|integer|number|string|enum|file|directory
    QString label;
    QString description;
    bool required = false;
    bool hasDefault = false;
    QJsonValue defaultValue;
    bool hasMin = false;
    bool hasMax = false;
    double minValue = 0;
    double maxValue = 0;
    QStringList choices; ///< enum only
    int maxLength = -1;  ///< string/file/directory only, -1 = unbounded
    QString pattern;     ///< string only, empty = none

    /** Manifest-shaped JSON for this parameter (UI/MCP schema building). */
    QJsonObject toJson() const;
};

/** A discovered, validated script manifest. */
struct ScriptManifest
{
    QString id;
    QString name;
    QString version;
    QString description;
    QString author;
    QString documentation;
    QStringList permissions; ///< declared only; enforcement is caller's job
    int timeoutSeconds = 300;
    QVector<ScriptParameter> parameters;

    QString manifestPath; ///< absolute path of manifest.json
    QString directory;    ///< absolute dir containing the manifest
    QString entryPath;    ///< absolute path of the Python entry file
    QString sourceRoot;   ///< search root this script was found in

    const ScriptParameter *parameter(const QString &name) const;
    /** Manifest-shaped JSON (round-trips the schema documented above). */
    QJsonObject toJson() const;
};

/** A manifest that was found but rejected, or shadowed by a duplicate id. */
struct ScriptDiscoveryError
{
    QString path;    ///< manifest file concerned
    QString message; ///< human-readable reason(s)
};

enum class ScriptRunStatus {
    Success,       ///< exit code 0
    Failed,        ///< non-zero exit code or crash
    Timeout,       ///< killed after timeoutSeconds (or caller override)
    Cancelled,     ///< cancel() was called
    FailedToStart, ///< python3 missing / not executable
    InvalidParams, ///< parameters failed validation; nothing was run
    NotFound,      ///< unknown script id; nothing was run
};

struct ScriptRunResult
{
    QString runId;
    QString scriptId;
    ScriptRunStatus status = ScriptRunStatus::Failed;
    int exitCode = -1;
    QJsonObject effectiveParams; ///< params actually handed to the script
    QJsonObject result;          ///< last MCPLIVE_RESULT payload, if any
    QString stdOut;              ///< capped, see kMaxCapturedOutputBytes
    QString stdErr;              ///< capped
    bool outputTruncated = false;
    QString traceback;    ///< last Python traceback block from stderr
    QString errorMessage; ///< short summary (exception line, timeout, …)
    QStringList validationErrors; ///< InvalidParams details
    qint64 durationMs = 0;

    bool succeeded() const { return status == ScriptRunStatus::Success; }
    /** Stable string form of status, for MCP/JSON consumers. */
    QString statusString() const;
    QJsonObject toJson() const;
};

/** Per-run options; see ScriptRunner::run(). */
struct ScriptRunOptions
{
    QJsonObject context;    ///< opaque, forwarded to the script stdin
    int timeoutSeconds = 0; ///< 0 = manifest timeout
};

/** Hard cap per stream kept in memory; excess is dropped, flag is set. */
inline constexpr int kMaxCapturedOutputBytes = 1024 * 1024;
/** Grace between terminate() and kill() on timeout/cancel. */
inline constexpr int kKillGraceMs = 2000;
inline constexpr int kDefaultTimeoutSeconds = 300;
inline constexpr int kMaxTimeoutSeconds = 86400;

} // namespace ScriptRunnerNS

class ScriptRunner : public QObject
{
    Q_OBJECT
public:
    explicit ScriptRunner(QObject *parent = nullptr);
    ~ScriptRunner() override;

    /**
     * Default search roots, highest priority first:
     *  1. each entry of $KDENLIVE_SCRIPT_PATH (path-list separated)
     *  2. <AppDataLocation>/user-scripts   (the user's own scripts)
     *  3. every AppDataLocation "scripts" dir (bundled library; the
     *     pre-existing whisper/vosk/automask helper dirs live there too
     *     and are ignored because they carry no manifest)
     * On duplicate ids the first root wins and the shadowed manifest is
     * reported through discoveryErrors().
     */
    static QStringList defaultSearchPaths();
    /** Writable directory for the user's own scripts (not created here). */
    static QString userScriptsDirectory();

    void setSearchPaths(const QStringList &paths);
    QStringList searchPaths() const { return m_searchPaths; }

    /**
     * (Re)scan the search roots. Invalid manifests never abort the scan:
     * they are skipped and reported in discoveryErrors(). Returns the
     * number of usable scripts found.
     */
    int discover();
    QVector<ScriptRunnerNS::ScriptManifest> scripts() const { return m_scripts; }
    const ScriptRunnerNS::ScriptManifest *script(const QString &id) const;
    QVector<ScriptRunnerNS::ScriptDiscoveryError> discoveryErrors() const { return m_discoveryErrors; }

    /**
     * Parse + validate one manifest file. On failure returns false and
     * fills @p errors with every problem found (not just the first).
     * Exposed for tests and for "install script" flows that want to
     * check a manifest before copying it into the user scripts dir.
     */
    static bool loadManifest(const QString &manifestPath, ScriptRunnerNS::ScriptManifest *out, QStringList *errors);

    /**
     * Validate @p params against @p manifest, filling defaults into
     * @p effectiveParams. Strict on purpose, because the same values
     * come from the UI and from MCP callers: unknown keys, missing
     * required values, wrong JSON types (a boolean is not a number,
     * 0/1 is not a boolean), out-of-range numbers, enum values outside
     * choices, over-long strings and pattern mismatches are all errors.
     * The one leniency: an integral JSON number (5.0) is accepted for
     * an integer parameter, since JSON producers often emit those.
     */
    static bool validateParams(const ScriptRunnerNS::ScriptManifest &manifest, const QJsonObject &params, QJsonObject *effectiveParams,
                               QStringList *errors);

    /** Python interpreter override (venv from Fase 14, tests, …).
     *  Empty (default) = find "python3", then "python", in PATH. */
    void setPythonExecutable(const QString &path) { m_pythonExecutable = path; }
    QString pythonExecutable() const;

    using RunOptions = ScriptRunnerNS::ScriptRunOptions;

    /**
     * Start a script asynchronously. Returns the run id (also carried
     * by every signal), or an empty string if validation failed — in
     * that case finished() is still emitted (queued) with the
     * InvalidParams/NotFound result so callers have one code path,
     * and @p immediateResult, if given, receives it synchronously too.
     * Must be called from the thread that owns this object (GUI thread
     * in the editor); QProcess/QTimer live there.
     */
    QString run(const QString &scriptId, const QJsonObject &params, const RunOptions &options = {},
                ScriptRunnerNS::ScriptRunResult *immediateResult = nullptr);

    /**
     * Blocking convenience for headless/MCP handlers. Pumps a local
     * event loop until the run finishes; do not use from the GUI
     * thread for long scripts — use run() + finished() there.
     */
    ScriptRunnerNS::ScriptRunResult runBlocking(const QString &scriptId, const QJsonObject &params, const RunOptions &options = {});

    /** Ask a running script to stop (terminate, then kill after grace). */
    bool cancel(const QString &runId);
    bool isRunning(const QString &runId) const;
    QStringList activeRunIds() const;

Q_SIGNALS:
    void outputLine(const QString &runId, bool isStderr, const QString &line);
    void progress(const QString &runId, int percent, const QString &message);
    void finished(const QString &runId, const ScriptRunnerNS::ScriptRunResult &result);

private:
    struct ActiveRun;
    void finishRun(ActiveRun *run);
    void appendOutput(ActiveRun *run, bool isStderr, const QByteArray &chunk);

    QStringList m_searchPaths;
    QString m_pythonExecutable;
    QVector<ScriptRunnerNS::ScriptManifest> m_scripts;
    QVector<ScriptRunnerNS::ScriptDiscoveryError> m_discoveryErrors;
    QMap<QString, ActiveRun *> m_active;
};
