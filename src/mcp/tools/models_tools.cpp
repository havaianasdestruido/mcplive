/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/models_tools.h"

#include "kdenlivesettings.h"
#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "onlineresources/mediadownload.hpp"
#include "pythoninterfaces/saminterface.h"
#include "pythoninterfaces/speechtotextvosk.h"
#include "pythoninterfaces/speechtotextwhisper.h"

#include <KConfig>
#include <KConfigGroup>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QTimer>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

namespace Mcp
{
namespace
{


// ------------------------------------------------- error taxonomy (a12)
// Stable codes from dev-docs/mcp/models-download.md §4. Every models
// failure carries {code, hint, retryable}: code for automation, hint
// teaching the fix, retryable = repeating the identical call may
// succeed without the user changing anything first (network blip,
// HTTP 5xx, locked file). Synchronous argument errors keep the
// snake_case codes shared with the other tools (invalid_argument,
// stale_id, ...); job failures use the kebab-case §4 codes.
bool errorRetryable(const QString &code)
{
    static const QStringList retryable = {QStringLiteral("no-network"), QStringLiteral("proxy-or-tls"),
                                          QStringLiteral("http-error"), QStringLiteral("file-locked"),
                                          QStringLiteral("hash-mismatch"), QStringLiteral("pip-failed")};
    return retryable.contains(code);
}

QString errorHint(const QString &code)
{
    if (code == QLatin1String("no-python")) {
        return QStringLiteral("Install Python 3.9-3.14 (Windows: python.org with \"Add to PATH\"; the Microsoft Store stub does not count), then retry.");
    }
    if (code == QLatin1String("python-version")) {
        return QStringLiteral("The Python found is outside the supported 3.9-3.14 range. Install a supported version side by side; the app picks the compatible one.");
    }
    if (code == QLatin1String("venv-create-failed")) {
        return QStringLiteral("Creating the Python venv failed, usually missing ensurepip/python3-venv (Debian/Ubuntu: sudo apt install python3-venv) or a bundled/AppImage launch. Fix that, then retry; models are preserved.");
    }
    if (code == QLatin1String("no-network")) {
        return QStringLiteral("Check the internet connection; retrying resumes from the .part file / pip cache, nothing already downloaded is fetched again.");
    }
    if (code == QLatin1String("proxy-or-tls")) {
        return QStringLiteral("A proxy or TLS interception is blocking the download. Check the system proxy/certificate settings; retrying resumes from the .part file / pip cache.");
    }
    if (code == QLatin1String("no-disk")) {
        return QStringLiteral("Free disk space or remove a model (models remove / models cache cleanup), then retry; the partial download is kept for resume.");
    }
    if (code == QLatin1String("wheel-unavailable")) {
        return QStringLiteral("No prebuilt wheel exists for this Python/platform. Use a supported Python (3.9-3.14) on a mainstream platform; packages are never compiled from source automatically.");
    }
    if (code == QLatin1String("hash-mismatch")) {
        return QStringLiteral("The downloaded file was quarantined as .bad-* and not installed. Retry models download to fetch a clean copy.");
    }
    if (code == QLatin1String("file-locked")) {
        return QStringLiteral("Another process (antivirus, a second editor instance) is holding the file. Close it, wait a moment and retry; do not delete the venv/models by hand.");
    }
    if (code == QLatin1String("deps-broken")) {
        return QStringLiteral("The venv exists but importing the packages fails. Re-run models install_deps for the feature (models are preserved); the job log_tail has the import error.");
    }
    if (code == QLatin1String("model-corrupt")) {
        return QStringLiteral("Remove the model (models remove) and download it again; Python deps do not need reinstalling.");
    }
    if (code == QLatin1String("incomplete-install")) {
        return QStringLiteral("Python scripts/requirements are missing from the app data; reinstall or repair the application.");
    }
    return QStringLiteral("See the job log_tail for the underlying output; retrying resumes from the existing venv/cache/.part.");
}

// Classify a failed subprocess stage from its output. Order matters:
// the most specific signatures first, generic network last.
QString classifyStageFailure(const QString &stageLabel, const QString &logTail)
{
    const QString log = logTail.toLower();
    auto has = [&log](const char *needle) { return log.contains(QLatin1String(needle)); };
    if (has("no module named ensurepip") || has("ensurepip is not available") || has("python3-venv")) {
        return QStringLiteral("venv-create-failed");
    }
    if (stageLabel == QLatin1String("create-venv")) {
        return QStringLiteral("venv-create-failed");
    }
    if (has("requires a different python") || has("requires-python") || has("not supported on this platform")) {
        return QStringLiteral("python-version");
    }
    if (has("no matching distribution") || has("could not find a version that satisfies") || has("no prebuilt wheel")
        || has("failed building wheel")) {
        return QStringLiteral("wheel-unavailable");
    }
    if (has("no space left") || has("not enough space") || has("disk quota")) {
        return QStringLiteral("no-disk");
    }
    if (has("being used by another process") || has("access is denied") || has("permission denied") || has("file is locked")) {
        return QStringLiteral("file-locked");
    }
    if (has("certificate") || has("ssl") || has("tls") || has("proxy")) {
        return QStringLiteral("proxy-or-tls");
    }
    if (stageLabel == QLatin1String("verify-deps") || has("modulenotfounderror") || has("importerror")) {
        return QStringLiteral("deps-broken");
    }
    if (has("connection") || has("timed out") || has("timeout") || has("name resolution") || has("network is unreachable")
        || has("temporary failure")) {
        return QStringLiteral("no-network");
    }
    return QStringLiteral("pip-failed");
}

QString classifyNetworkError(QNetworkReply::NetworkError error, int httpStatus)
{
    switch (error) {
    case QNetworkReply::SslHandshakeFailedError:
    case QNetworkReply::ProxyConnectionRefusedError:
    case QNetworkReply::ProxyConnectionClosedError:
    case QNetworkReply::ProxyNotFoundError:
    case QNetworkReply::ProxyTimeoutError:
    case QNetworkReply::ProxyAuthenticationRequiredError:
        return QStringLiteral("proxy-or-tls");
    case QNetworkReply::HostNotFoundError:
    case QNetworkReply::ConnectionRefusedError:
    case QNetworkReply::RemoteHostClosedError:
    case QNetworkReply::TimeoutError:
    case QNetworkReply::NetworkSessionFailedError:
    case QNetworkReply::TemporaryNetworkFailureError:
        return QStringLiteral("no-network");
    default:
        break;
    }
    if (httpStatus == 429 || httpStatus >= 500) {
        return QStringLiteral("http-error"); // transient server side
    }
    return httpStatus >= 400 ? QStringLiteral("http-error") : QStringLiteral("no-network");
}

ToolResult codedError(const QString &code, const QString &message)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), code);
    structured.insert(QStringLiteral("hint"), message);
    structured.insert(QStringLiteral("retryable"), errorRetryable(code));
    return ToolResult::error(message, structured);
}

QString normalizeFeature(QString feature)
{
    feature = feature.trimmed().toLower();
    if (feature == QLatin1String("speech-whisper") || feature == QLatin1String("speech")) {
        return QStringLiteral("whisper");
    }
    if (feature == QLatin1String("speech-vosk")) {
        return QStringLiteral("vosk");
    }
    if (feature == QLatin1String("object-segmentation") || feature == QLatin1String("sam")) {
        return QStringLiteral("sam2");
    }
    return feature;
}

struct CatalogEntry {
    QString id;      // whisper:turbo, sam2:sam2.1_hiera_tiny, ...
    QString feature; // whisper|vosk|seamless|sam2
    QString name;
    QString fileName;
    QString url;    // empty when not directly downloadable
    QString sha256; // empty = integrity unverified
    QString destPath;
    bool installed = false;
    qint64 sizeBytes = 0;
};

// Catalog file names come from settings/config files, not from the
// caller, but they still must be plain file names: a value like
// "../../x" would turn download/remove into write/delete outside
// the model folder.
QString safeCatalogFileName(const QString &name)
{
    const QString fileName = QFileInfo(name).fileName();
    if (fileName.isEmpty() || fileName == QLatin1String(".") || fileName == QLatin1String("..") || fileName != name) {
        return QString();
    }
    return fileName;
}

QMap<QString, QString> parseSettingsMap(const QStringList &list)
{
    QMap<QString, QString> map;
    for (const QString &item : list) {
        const int ix = item.indexOf(QLatin1Char('='));
        if (ix > 0) {
            map.insert(item.left(ix), item.mid(ix + 1));
        }
    }
    return map;
}

// sec-b1: model files are later torch.load'ed (pickle), so the download
// URL is a code-delivery channel. Catalog/config/script values are not
// trusted as URLs: https only, exact host allowlist, port 443, no
// userinfo, safe file name, sha256 in canonical 64-hex form.
bool isSha256Hex(const QString &value)
{
    if (value.size() != 64) {
        return false;
    }
    for (const QChar c : value) {
        if (!c.isDigit() && !(c >= QLatin1Char('a') && c <= QLatin1Char('f')) && !(c >= QLatin1Char('A') && c <= QLatin1Char('F'))) {
            return false;
        }
    }
    return true;
}

bool isAllowedModelUrl(const QUrl &url)
{
    static const QStringList hosts = {QStringLiteral("openaipublic.azureedge.net"), QStringLiteral("dl.fbaipublicfiles.com")};
    return MediaDownload::isAllowedUrl(url, hosts, MediaDownload::HostPolicy::AllowlistOnly);
}

bool isSafeModelFileName(const QString &fileName)
{
    return !fileName.isEmpty() && QFileInfo(fileName).fileName() == fileName && !fileName.contains(QLatin1Char('/'))
           && !fileName.contains(QLatin1Char('\\')) && !fileName.startsWith(QLatin1Char('.'));
}

std::vector<CatalogEntry> buildCatalog()
{
    std::vector<CatalogEntry> out;
    {
        SpeechToTextWhisper whisper;
        const QString folder = whisper.modelFolder(true, false);
        const QMap<QString, QString> hashes = parseSettingsMap(KdenliveSettings::whisperAvailableModelsHash());
        const QMap<QString, QString> models = parseSettingsMap(KdenliveSettings::whisperAvailableModels());
        for (auto it = models.constBegin(); it != models.constEnd(); ++it) {
            CatalogEntry entry;
            entry.feature = QStringLiteral("whisper");
            entry.name = it.key();
            entry.id = QStringLiteral("whisper:") + entry.name;
            entry.fileName = it.value();
            entry.sha256 = hashes.value(entry.fileName).trimmed().toLower();
            if (!isSafeModelFileName(entry.fileName)) {
                entry.fileName.clear();
                entry.sha256.clear();
            }
            if (!isSha256Hex(entry.sha256)) {
                entry.sha256.clear(); // malformed pin = no pin, never a URL path segment
            }
            if (!entry.sha256.isEmpty()) {
                entry.url = QStringLiteral("https://openaipublic.azureedge.net/whisper/models/%1/%2").arg(entry.sha256, entry.fileName);
            }
            if (!folder.isEmpty()) {
                entry.destPath = QDir(folder).absoluteFilePath(entry.fileName);
                const QFileInfo info(entry.destPath);
                entry.installed = info.exists() && info.size() > 0;
                entry.sizeBytes = entry.installed ? info.size() : 0;
            }
            out.push_back(entry);
        }
        CatalogEntry seamless;
        seamless.feature = QStringLiteral("seamless");
        seamless.name = QStringLiteral("seamless-m4t-v2-large");
        seamless.id = QStringLiteral("seamless:") + seamless.name;
        seamless.destPath = whisper.modelFolder(false, false);
        seamless.installed = !seamless.destPath.isEmpty();
        out.push_back(seamless);
    }
    {
        SpeechToTextVosk vosk;
        const QString folder = vosk.modelFolder(true, false);
        for (const QString &name : vosk.getInstalledModels()) {
            CatalogEntry entry;
            entry.feature = QStringLiteral("vosk");
            entry.name = name;
            entry.id = QStringLiteral("vosk:") + name;
            entry.destPath = (folder.isEmpty() || safeCatalogFileName(name).isEmpty()) ? QString() : QDir(folder).absoluteFilePath(name);
            entry.installed = true;
            out.push_back(entry);
        }
    }
    {
        SamInterface sam;
        const QString folder = sam.modelFolder(true);
        KConfig conf(QStringLiteral("sammodelsinfo.rc"), KConfig::CascadeConfig, QStandardPaths::AppDataLocation);
        const QMap<QString, QString> values = KConfigGroup(&conf, QStringLiteral("models")).entryMap();
        for (auto it = values.constBegin(); it != values.constEnd(); ++it) {
            CatalogEntry entry;
            entry.feature = QStringLiteral("sam2");
            entry.url = it.value();
            if (!isAllowedModelUrl(QUrl(entry.url))) {
                entry.url.clear(); // config may not point the .pt download elsewhere
            }
            entry.fileName = QUrl(entry.url).fileName();
            if (!isSafeModelFileName(entry.fileName)) {
                entry.url.clear();
                entry.fileName.clear();
            }
            entry.name = QFileInfo(entry.fileName).completeBaseName();
            entry.id = QStringLiteral("sam2:") + entry.name;
            if (!folder.isEmpty()) {
                entry.destPath = QDir(folder).absoluteFilePath(entry.fileName);
                const QFileInfo info(entry.destPath);
                entry.installed = info.exists() && info.size() > 0;
                entry.sizeBytes = entry.installed ? info.size() : 0;
            }
            out.push_back(entry);
        }
    }
    return out;
}

bool findEntry(const QString &modelId, CatalogEntry &out)
{
    for (const CatalogEntry &entry : buildCatalog()) {
        if (entry.id == modelId) {
            out = entry;
            return true;
        }
    }
    return false;
}

// Active download/deps jobs by model id / feature, for idempotency.
QMap<QString, QString> &activeJobs()
{
    static QMap<QString, QString> map;
    return map;
}

QJsonObject entryJson(const CatalogEntry &entry)
{
    QJsonObject json;
    json.insert(QStringLiteral("model_id"), entry.id);
    json.insert(QStringLiteral("feature"), entry.feature);
    json.insert(QStringLiteral("name"), entry.name);
    const QString jobId = activeJobs().value(entry.id);
    const QFileInfo partInfo(entry.destPath.isEmpty() ? QString() : entry.destPath + QStringLiteral(".part"));
    const qint64 partialBytes = partInfo.exists() ? partInfo.size() : 0;
    json.insert(QStringLiteral("state"), !jobId.isEmpty() ? QStringLiteral("downloading")
                                                          : (entry.installed ? QStringLiteral("installed")
                                                                             : (partialBytes > 0 ? QStringLiteral("partial")
                                                                                                 : QStringLiteral("not_installed"))));
    if (partialBytes > 0) {
        json.insert(QStringLiteral("partial_bytes"), partialBytes); // resumable; download continues from here
    }
    if (!jobId.isEmpty()) {
        json.insert(QStringLiteral("job_id"), jobId);
    }
    if (entry.installed) {
        json.insert(QStringLiteral("installed_path"), entry.destPath);
        if (entry.sizeBytes > 0) {
            json.insert(QStringLiteral("size_bytes"), entry.sizeBytes);
        }
    }
    json.insert(QStringLiteral("integrity"), entry.sha256.isEmpty() ? QStringLiteral("unverified") : QStringLiteral("sha256"));
    if (!entry.sha256.isEmpty()) {
        json.insert(QStringLiteral("sha256"), entry.sha256);
    }
    return json;
}

QString venvPythonPath(const QString &feature)
{
    const QString venv = feature == QLatin1String("sam2") ? QStringLiteral("venv-sam") : QStringLiteral("venv");
#ifdef Q_OS_WIN
    const QString relative = venv + QStringLiteral("/Scripts/python.exe");
#else
    const QString relative = venv + QStringLiteral("/bin/python3");
#endif
    return QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)).absoluteFilePath(relative);
}

bool useSystemPython(const QString &feature)
{
    return feature == QLatin1String("sam2") ? KdenliveSettings::sam_system_python() : KdenliveSettings::speech_system_python();
}

QString featurePython(const QString &feature)
{
    if (useSystemPython(feature)) {
        const QString configured = feature == QLatin1String("sam2") ? KdenliveSettings::sam_system_python_path()
                                                                    : KdenliveSettings::speech_system_python_path();
        if (!configured.isEmpty() && QFileInfo::exists(configured)) {
            return configured;
        }
#ifdef Q_OS_WIN
        return QStandardPaths::findExecutable(QStringLiteral("python"));
#else
        return QStandardPaths::findExecutable(QStringLiteral("python3"));
#endif
    }
    const QString venv = venvPythonPath(feature);
    return QFileInfo::exists(venv) ? venv : QString();
}

QJsonArray pythonDepsJson()
{
    QJsonArray array;
    for (const QString &feature : {QStringLiteral("whisper"), QStringLiteral("vosk"), QStringLiteral("seamless"), QStringLiteral("sam2")}) {
        const QString python = featurePython(feature);
        QJsonObject json;
        json.insert(QStringLiteral("feature"), feature);
        json.insert(QStringLiteral("state"), python.isEmpty() ? QStringLiteral("not_installed") : QStringLiteral("venv_present"));
        json.insert(QStringLiteral("detail"),
                    python.isEmpty() ? QStringLiteral("Python venv not set up; models install_deps {feature:\"%1\"} creates it and installs packages.").arg(feature)
                                     : QStringLiteral("venv python: %1 (package presence is verified by install_deps, not probed here)").arg(python));
        const QString jobId = activeJobs().value(QStringLiteral("deps:") + feature);
        if (!jobId.isEmpty()) {
            json.insert(QStringLiteral("job_id"), jobId);
            json.insert(QStringLiteral("state"), QStringLiteral("installing"));
        }
        array.append(json);
    }
    return array;
}

// ---------------------------------------------------------- job engine

struct Stage {
    QString label;
    QString program;
    QStringList args;
    double progress = 0.0; // reported while this stage runs
};

struct JobState {
    QString jobId;
    QString activeKey; // activeJobs() key, cleared on finish
    CatalogEntry entry;
    bool downloadModel = false; // after stages: HTTP download (whisper/sam2)
    bool seamlessDownload = false;
    std::vector<Stage> stages;
    size_t stageIx = 0;
    QProcess *process = nullptr;
    QNetworkAccessManager *nam = nullptr;
    QNetworkReply *reply = nullptr;
    QFile partFile;
    qint64 resumeOffset = 0;
    qint64 bytesTotal = -1;
    qint64 maxTransferBytes = -1; // absolute .part size bound (announced length, else free disk)
    bool headerChecked = false;
    int redirects = 0;
    bool downloadFailed = false;
    bool stageTimedOut = false;
    QString logTail;
    QElapsedTimer timer;
    std::atomic<bool> cancelled{false};
};

void finishJob(const std::shared_ptr<JobState> &state, bool ok, const QString &message, const QJsonObject &result = {})
{
    activeJobs().remove(state->activeKey);
    if (state->cancelled.load()) {
        return; // JobRegistry already marked it cancelled
    }
    if (ok) {
        JobRegistry::instance().complete(state->jobId, result, message);
    } else {
        JobRegistry::instance().fail(state->jobId, message, result);
    }
}

// Fail a job with the §4 taxonomy: result always carries
// code + hint + retryable next to whatever context the caller adds.
void failJob(const std::shared_ptr<JobState> &state, const QString &code, const QString &message, QJsonObject result = {})
{
    result.insert(QStringLiteral("code"), code);
    result.insert(QStringLiteral("hint"), errorHint(code));
    result.insert(QStringLiteral("retryable"), errorRetryable(code));
    finishJob(state, false, message, result);
}

// download/install_deps promise a job (header contract): when setup
// fails synchronously (missing scripts, deps not installed) the job
// already exists and is terminal-failed, so report it as a job the
// caller can poll instead of a bare synchronous error with no job_id.
ToolResult jobFailedResult(const QString &action, const std::shared_ptr<JobState> &state, const QString &code,
                           const QString &message)
{
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("job_id"), state->jobId);
    out.insert(QStringLiteral("state"), QStringLiteral("error"));
    out.insert(QStringLiteral("code"), code);
    out.insert(QStringLiteral("hint"), message);
    out.insert(QStringLiteral("retryable"), errorRetryable(code));
    if (!state->entry.id.isEmpty()) {
        out.insert(QStringLiteral("model_id"), state->entry.id);
    }
    if (!state->entry.feature.isEmpty()) {
        out.insert(QStringLiteral("feature"), state->entry.feature);
    }
    return ToolResult::ok(out);
}

QString sha256OfFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return QString();
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(&file);
    return QString::fromLatin1(hash.result().toHex());
}

void startHttpDownload(const std::shared_ptr<JobState> &state);
void runNextStage(const std::shared_ptr<JobState> &state);

void verifyAndInstall(const std::shared_ptr<JobState> &state)
{
    const QString partPath = state->entry.destPath + QStringLiteral(".part");
    JobRegistry::instance().updateProgress(state->jobId, 0.98, QStringLiteral("verifying"));
    (void)QtConcurrent::run([state, partPath]() {
        const QString actual = state->entry.sha256.isEmpty() ? QString() : sha256OfFile(partPath);
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [state, partPath, actual]() {
                if (state->cancelled.load()) {
                    activeJobs().remove(state->activeKey);
                    return;
                }
                if (!state->entry.sha256.isEmpty() && actual.compare(state->entry.sha256, Qt::CaseInsensitive) != 0) {
                    // Unique suffix: a same-second or pre-planted .bad-* must
                    // not make rename() fail and leave the poisoned .part
                    // in place to be resumed by the next download.
                    const QString badPath = state->entry.destPath + QStringLiteral(".bad-") +
                                            QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMddHHmmss")) +
                                            QLatin1Char('-') + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
                    const bool quarantined = QFile::rename(partPath, badPath);
                    QJsonObject result;
                    result.insert(QStringLiteral("quarantined_path"), quarantined ? badPath : partPath);
                    failJob(state, QStringLiteral("hash-mismatch"),
                              QStringLiteral("Downloaded model failed SHA-256 verification and was quarantined as %1. "
                                             "Retry models download to fetch a clean copy.")
                                  .arg(quarantined ? badPath : partPath),
                              result);
                    return;
                }
                // Never delete the installed model before the new one
                // is in place: park it, rename, then drop the backup
                // (restore it if the rename fails).
                const QString backupPath = state->entry.destPath + QStringLiteral(".old-") +
                                           QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
                const bool hadPrevious = QFileInfo::exists(state->entry.destPath) && QFile::rename(state->entry.destPath, backupPath);
                if (!QFile::rename(partPath, state->entry.destPath)) {
                    if (hadPrevious) {
                        QFile::rename(backupPath, state->entry.destPath);
                    }
                    failJob(state, QStringLiteral("file-locked"),
                            QStringLiteral("Could not move downloaded model into place at %1 (file locked or permission denied?). "
                                           "The verified download is kept as %2; close other processes using it and retry.")
                                .arg(state->entry.destPath, partPath));
                    return;
                }
                if (hadPrevious) {
                    QFile::remove(backupPath);
                }
                QJsonObject result;
                result.insert(QStringLiteral("model_id"), state->entry.id);
                result.insert(QStringLiteral("installed_path"), state->entry.destPath);
                result.insert(QStringLiteral("size_bytes"), QFileInfo(state->entry.destPath).size());
                result.insert(QStringLiteral("sha256_ok"), !state->entry.sha256.isEmpty());
                result.insert(QStringLiteral("integrity"), state->entry.sha256.isEmpty() ? QStringLiteral("unverified") : QStringLiteral("sha256"));
                finishJob(state, true, QStringLiteral("installed"), result);
            },
            Qt::QueuedConnection);
    });
}

void startHttpDownload(const std::shared_ptr<JobState> &state)
{
    // sec-b1: hard cap regardless of Content-Length/chunked/gzip. The
    // largest catalog model is ~3 GB; 16 GiB leaves generous headroom
    // while still bounding a hostile or broken endpoint's disk fill.
    constexpr qint64 kMaxModelBytes = 16LL * 1024 * 1024 * 1024;
    constexpr int kMaxRedirects = 5;
    const QString destDir = QFileInfo(state->entry.destPath).absolutePath();
    QDir().mkpath(destDir);
    const QString partPath = state->entry.destPath + QStringLiteral(".part");
    if (QFileInfo(destDir).isSymLink() || QFileInfo(partPath).isSymLink() || QFileInfo(state->entry.destPath).isSymLink()) {
        failJob(state, QStringLiteral("file-locked"),
                QStringLiteral("Refusing to download through a symlinked model path (%1). Remove the symlink and retry.").arg(partPath));
        return;
    }
    if (!isAllowedModelUrl(QUrl(state->entry.url))) {
        failJob(state, QStringLiteral("http-error"),
                QStringLiteral("Model download URL is not an allowed https catalog URL; refusing to fetch it."));
        return;
    }
    // Resume is only trustworthy when a pinned sha256 will verify the
    // spliced result. Without a pin (SAM2 today) a pre-planted or
    // error-page-poisoned .part would be installed as-is, so restart.
    state->resumeOffset = (!state->entry.sha256.isEmpty() && QFileInfo::exists(partPath)) ? QFileInfo(partPath).size() : 0;
    state->partFile.setFileName(partPath);
    if (!state->partFile.open(QIODevice::Append)) {
        failJob(state, QStringLiteral("no-disk"),
                QStringLiteral("Cannot write to %1. Check folder permissions and free disk space.").arg(partPath));
        return;
    }
    if (state->resumeOffset == 0) {
        state->partFile.resize(0);
        state->partFile.seek(0);
    }
    // Free-disk bound until a Content-Length announces a tighter one:
    // a chunked/lying endpoint must not fill the disk (the 16 GiB
    // sec-b1 cap alone is far above any catalog model).
    const qint64 availableBytes = QStorageInfo(destDir).bytesAvailable();
    state->maxTransferBytes = availableBytes > 0 ? state->resumeOffset + availableBytes : -1;
    state->nam = new QNetworkAccessManager(QCoreApplication::instance());
    state->timer.start();
    JobRegistry::instance().updateProgress(state->jobId, 0.05,
                                           state->resumeOffset > 0 ? QStringLiteral("downloading (resuming at %1 bytes)").arg(state->resumeOffset)
                                                                   : QStringLiteral("downloading"));

    // Manual redirects: NoLessSafeRedirectPolicy followed https to ANY
    // host (private IP, metadata endpoint, non-standard port). Every
    // hop is revalidated against the same allowlist as the first URL.
    auto send = std::make_shared<std::function<void(const QUrl &)>>();
    *send = [state, send, partPath](const QUrl &url) {
        QNetworkRequest request(url);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        request.setTransferTimeout(60 * 1000); // inactivity bound; was unbounded
        if (state->resumeOffset > 0) {
            request.setRawHeader("Range", QByteArray("bytes=") + QByteArray::number(state->resumeOffset) + "-");
        }
        state->headerChecked = false;
        state->reply = state->nam->get(request);
        QNetworkReply *reply = state->reply;
        QObject::connect(reply, &QNetworkReply::downloadProgress, QCoreApplication::instance(), [state](qint64 received, qint64 total) {
            if (total > 0) {
                state->bytesTotal = state->resumeOffset + total;
            }
            const qint64 done = state->resumeOffset + received;
            const double fraction = state->bytesTotal > 0 ? double(done) / double(state->bytesTotal) : 0.05;
            QString message = QStringLiteral("downloading %1/%2 bytes").arg(done).arg(state->bytesTotal > 0 ? QString::number(state->bytesTotal) : QStringLiteral("?"));
            const qint64 elapsed = state->timer.elapsed();
            if (elapsed > 2000 && received > 0 && state->bytesTotal > done) {
                const double rate = double(received) / (double(elapsed) / 1000.0);
                message += QStringLiteral(", eta %1s").arg(qint64(double(state->bytesTotal - done) / rate));
            }
            JobRegistry::instance().updateProgress(state->jobId, qBound(0.05, fraction * 0.95, 0.97), message);
        });
        QObject::connect(reply, &QNetworkReply::readyRead, QCoreApplication::instance(), [state, reply]() {
            if (state->downloadFailed) {
                reply->readAll();
                return;
            }
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (!state->headerChecked) {
                state->headerChecked = true;
                if (state->resumeOffset > 0 && status == 200) {
                    // Server ignored Range: restart the .part from zero.
                    state->partFile.resize(0);
                    state->partFile.seek(0);
                    state->resumeOffset = 0;
                }
                if (status == 206 && state->resumeOffset > 0) {
                    // The spliced prefix is only valid if the server
                    // really continued at our offset.
                    const QString range = QString::fromLatin1(reply->rawHeader("Content-Range"));
                    bool ok = false;
                    const qint64 start = range.section(QLatin1Char(' '), 1).section(QLatin1Char('-'), 0, 0).toLongLong(&ok);
                    if (!ok || start != state->resumeOffset) {
                        state->downloadFailed = true;
                        reply->abort();
                        failJob(state, QStringLiteral("http-error"),
                                QStringLiteral("Server resumed at the wrong offset (%1); partial data kept, retry to resume cleanly.").arg(range));
                        return;
                    }
                }
                const qint64 contentLength = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
                if (contentLength > 0) {
                    const qint64 available = QStorageInfo(QFileInfo(state->entry.destPath).absolutePath()).bytesAvailable();
                    if (available > 0 && contentLength > available) {
                        state->downloadFailed = true;
                        reply->abort();
                        failJob(state, QStringLiteral("no-disk"),
                                QStringLiteral("Not enough free disk space: download needs %1 bytes, %2 available. Free space or remove a model (models remove), then retry; the partial download is kept for resume.")
                                    .arg(contentLength)
                                    .arg(available));
                        return;
                    }
                    // Stop at the announced length: a body that keeps
                    // coming past it is not the catalog file. Skipped
                    // for content-encoded bodies, whose decoded size
                    // legitimately exceeds Content-Length.
                    const QByteArray encoding = reply->rawHeader("Content-Encoding").trimmed().toLower();
                    if ((status == 200 || status == 206) && (encoding.isEmpty() || encoding == "identity")) {
                        state->maxTransferBytes = state->partFile.size() + contentLength;
                    }
                }
            }
            const QByteArray chunk = reply->readAll();
            if (status != 200 && status != 206) {
                return; // redirect/error bodies never enter the .part
            }
            if (state->maxTransferBytes >= 0 && state->partFile.size() + chunk.size() > state->maxTransferBytes) {
                state->downloadFailed = true;
                reply->abort();
                failJob(state, QStringLiteral("no-disk"),
                        QStringLiteral("Download exceeded its announced size / available disk space and was stopped. The partial file is kept; "
                                       "free space or clear it with models cache cleanup, then retry."));
                return;
            }
            if (state->partFile.size() + chunk.size() > kMaxModelBytes) {
                state->downloadFailed = true;
                reply->abort();
                failJob(state, QStringLiteral("no-disk"),
                        QStringLiteral("Model download exceeded the 16 GiB safety cap and was stopped; the partial file is kept for inspection."));
                return;
            }
            if (state->partFile.write(chunk) != chunk.size()) {
                state->downloadFailed = true;
                reply->abort();
                failJob(state, QStringLiteral("no-disk"),
                        QStringLiteral("Could not write the model download (disk full or not writable); partial data is kept for resume."));
            }
        });
        QObject::connect(reply, &QNetworkReply::finished, QCoreApplication::instance(), [state, reply, send, url, partPath]() {
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if ((status == 200 || status == 206) && !state->downloadFailed) {
                const QByteArray rest = reply->readAll();
                // Only a 2xx body belongs in .part, and a failed or
                // over-cap final write must fail the job: installing
                // the truncated remainder is worse than retrying.
                if (state->partFile.size() + rest.size() > kMaxModelBytes ||
                    (state->maxTransferBytes >= 0 && state->partFile.size() + rest.size() > state->maxTransferBytes) ||
                    state->partFile.write(rest) != rest.size()) {
                    state->downloadFailed = true;
                    failJob(state, QStringLiteral("no-disk"),
                            QStringLiteral("Writing the partial download failed (disk full, not writable, or larger than announced). "
                                           "Free space and retry; resume continues from the bytes that did land."));
                }
            } else {
                reply->readAll();
            }
            const QUrl redirectTarget = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
            const QNetworkReply::NetworkError error = reply->error();
            const QString errorString = reply->errorString();
            reply->deleteLater();
            state->reply = nullptr;
            if (state->downloadFailed) {
                state->partFile.close();
                if (state->nam != nullptr) {
                    state->nam->deleteLater();
                    state->nam = nullptr;
                }
                return;
            }
            if (state->cancelled.load()) {
                state->partFile.close();
                if (state->nam != nullptr) {
                    state->nam->deleteLater();
                    state->nam = nullptr;
                }
                activeJobs().remove(state->activeKey); // .part kept for resume
                return;
            }
            if (status >= 300 && status < 400 && !redirectTarget.isEmpty()) {
                const QUrl target = url.resolved(redirectTarget);
                if (state->redirects >= kMaxRedirects || !isAllowedModelUrl(target)) {
                    state->partFile.close();
                    if (state->nam != nullptr) {
                        state->nam->deleteLater();
                        state->nam = nullptr;
                    }
                    failJob(state, QStringLiteral("http-error"),
                            QStringLiteral("Model download redirect to %1 was refused (not an allowed catalog host, or too many redirects). Partial data is kept; retrying resumes.")
                                .arg(target.host()));
                    return;
                }
                ++state->redirects;
                (*send)(target);
                return;
            }
            state->partFile.close();
            if (state->nam != nullptr) {
                state->nam->deleteLater();
                state->nam = nullptr;
            }
            if (status == 416 && state->resumeOffset > 0 && !state->entry.sha256.isEmpty()) {
                verifyAndInstall(state); // .part already holds the whole file; sha decides
                return;
            }
            if (error != QNetworkReply::NoError || (status != 200 && status != 206)) {
                QJsonObject result;
                result.insert(QStringLiteral("http_status"), status);
                failJob(state, classifyNetworkError(error, status),
                        QStringLiteral("Download failed (%1, HTTP %2). Partial data is kept in %3; retrying resumes where it stopped. "
                                       "Check internet connection/proxy and free disk space.")
                            .arg(errorString)
                            .arg(status)
                            .arg(partPath),
                        result);
                return;
            }
            verifyAndInstall(state);
        });
    };
    (*send)(QUrl(state->entry.url));
}

void runNextStage(const std::shared_ptr<JobState> &state)
{
    if (state->cancelled.load()) {
        activeJobs().remove(state->activeKey);
        return;
    }
    if (state->stageIx >= state->stages.size()) {
        if (state->downloadModel) {
            startHttpDownload(state);
        } else {
            QJsonObject result;
            result.insert(QStringLiteral("feature"), state->entry.feature);
            if (!state->entry.id.isEmpty()) {
                result.insert(QStringLiteral("model_id"), state->entry.id);
            }
            result.insert(QStringLiteral("log_tail"), state->logTail.right(2000));
            finishJob(state, true, QStringLiteral("done"), result);
        }
        return;
    }
    const Stage stage = state->stages[state->stageIx++];
    JobRegistry::instance().updateProgress(state->jobId, stage.progress, stage.label);
    state->process = new QProcess(QCoreApplication::instance());
    QProcess *process = state->process;
    process->setProcessChannelMode(QProcess::MergedChannels);
    QObject::connect(process, &QProcess::readyReadStandardOutput, QCoreApplication::instance(), [state, process, stage]() {
        const QString data = QString::fromUtf8(process->readAllStandardOutput());
        state->logTail = QString(state->logTail + data).right(8000);
        // tqdm-style percentages from pip/HF downloads, clamped.
        for (int ix = data.indexOf(QLatin1Char('%')); ix >= 0; ix = data.indexOf(QLatin1Char('%'), ix + 1)) {
            bool ok = false;
            const int value = data.left(ix).section(QLatin1Char(' '), -1).section(QLatin1Char(':'), -1).simplified().toInt(&ok);
            if (ok) {
                JobRegistry::instance().updateProgress(state->jobId, qBound(0.0, stage.progress + double(qBound(0, value, 100)) / 100.0 * 0.1, 0.97),
                                                       QStringLiteral("%1 %2%").arg(stage.label).arg(qBound(0, value, 100)));
            }
        }
    });
    QObject::connect(process, &QProcess::finished, QCoreApplication::instance(),
                     [state, process, stage](int exitCode, QProcess::ExitStatus exitStatus) {
                         state->logTail = QString(state->logTail + QString::fromUtf8(process->readAllStandardOutput())).right(8000);
                         process->deleteLater();
                         state->process = nullptr;
                         if (state->cancelled.load()) {
                             activeJobs().remove(state->activeKey);
                             return;
                         }
                         if (exitStatus != QProcess::NormalExit || exitCode != 0) {
                             QJsonObject result;
                             result.insert(QStringLiteral("stage"), stage.label);
                             result.insert(QStringLiteral("exit_code"), exitCode);
                             result.insert(QStringLiteral("log_tail"), state->logTail.right(2000));
                             if (state->stageTimedOut) {
                                 failJob(state, QStringLiteral("no-network"),
                                         QStringLiteral("Stage \"%1\" timed out and was killed. Check the internet connection/proxy and retry; "
                                                        "retrying resumes from the existing venv/cache/.part.")
                                             .arg(stage.label),
                                         result);
                                 return;
                             }
                             failJob(state, classifyStageFailure(stage.label, state->logTail),
                                       QStringLiteral("Stage \"%1\" failed (exit %2). Last output:\n%3\n"
                                                      "Check internet connection, free disk space and that a supported Python (3.9-3.14) is installed; retrying resumes from the existing venv/cache.")
                                           .arg(stage.label)
                                           .arg(exitCode)
                                           .arg(state->logTail.right(1000)),
                                       result);
                             return;
                         }
                         if (stage.label == QLatin1String("resolve-catalog") && state->entry.url.isEmpty()) {
                             // whisperquery task=list: "name : url" lines.
                             for (const QString &line : state->logTail.split(QLatin1Char('\n'))) {
                                 const QString name = line.section(QLatin1Char(':'), 0, 0).simplified();
                                 const QString url = line.section(QLatin1Char(':'), 1).simplified();
                                const QString sha = url.section(QLatin1Char('/'), -2, -2).toLower();
                                if (name == state->entry.name && isAllowedModelUrl(QUrl(url)) && isSha256Hex(sha)) {
                                    state->entry.url = url;
                                    state->entry.sha256 = sha;
                                    break;
                                }
                             }
                             if (state->entry.url.isEmpty()) {
                                 failJob(state, QStringLiteral("no-network"),
                                           QStringLiteral("Could not resolve the Whisper catalog URL for %1. Check internet connection, or open Settings > Plugins > Speech to text once, then retry.")
                                               .arg(state->entry.id));
                                 return;
                             }
                         }
                         runNextStage(state);
                     });
    // Inactivity watchdog per stage: pip/venv hanging on a dead network
    // otherwise pins the job + activeJobs key forever. Reset on output.
    // The finished handler reports the timeout (stageTimedOut), so the
    // watchdog only kills -- failing here too would double-report.
    state->stageTimedOut = false;
    auto *stageWatchdog = new QTimer(process);
    stageWatchdog->setSingleShot(true);
    QObject::connect(stageWatchdog, &QTimer::timeout, process, [state, process]() {
        if (state->process == process && process->state() != QProcess::NotRunning) {
            state->stageTimedOut = true;
            process->kill();
        }
    });
    QObject::connect(process, &QProcess::readyReadStandardOutput, process, [stageWatchdog]() { stageWatchdog->start(1800000); });
    stageWatchdog->start(1800000);
    // Absolute stage ceiling as well: output trickling forever must
    // not hold the job (and the feature's activeJobs slot) either.
    QTimer::singleShot(60 * 60 * 1000, process, [state, process]() {
        if (state->process == process && process->state() != QProcess::NotRunning) {
            state->stageTimedOut = true;
            process->kill(); // finished handler reports the timeout
        }
    });
    QObject::connect(process, &QProcess::errorOccurred, QCoreApplication::instance(), [state, process, stage](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || state->cancelled.load()) {
            return;
        }
        // Async instead of waitForStarted(10000), which blocked the
        // GUI thread for up to 10 s per stage and left a half-started
        // process wired to the finished handler after failing.
        if (state->process == process) {
            state->process = nullptr;
        }
        process->deleteLater();
        failJob(state, QStringLiteral("no-python"),
                QStringLiteral("Could not start %1 for stage \"%2\". Is Python installed and on PATH? On Windows install it from python.org with \"Add to PATH\" checked.")
                    .arg(stage.program, stage.label));
    });
    process->start(stage.program, stage.args);
}

QString locateScript(const QString &relative)
{
    return QStandardPaths::locate(QStandardPaths::AppDataLocation, QStringLiteral("scripts/") + relative);
}

// Build venv+pip stages for a feature. Returns empty string on success,
// otherwise an actionable error and sets errorCode (§4 taxonomy).
QString depsStages(const QString &feature, std::vector<Stage> &stages, double baseProgress, QString &errorCode)
{
    errorCode.clear();
    QStringList requirements;
    QString importCheck;
    if (feature == QLatin1String("whisper")) {
        requirements << locateScript(QStringLiteral("whisper/requirements-whisper.txt"));
        importCheck = QStringLiteral("import whisper");
    } else if (feature == QLatin1String("seamless")) {
        requirements << locateScript(QStringLiteral("whisper/requirements-whisper.txt"))
                     << locateScript(QStringLiteral("whisper/requirements-seamless.txt"));
        importCheck = QStringLiteral("import transformers");
    } else if (feature == QLatin1String("sam2")) {
        requirements << locateScript(QStringLiteral("automask/requirements-sam.txt"));
        importCheck = QStringLiteral("import sam2");
    } else if (feature == QLatin1String("vosk")) {
        requirements << QStringLiteral("vosk") << QStringLiteral("srt");
        importCheck = QStringLiteral("import vosk");
    } else {
        errorCode = QStringLiteral("invalid_argument");
        return QStringLiteral("Unknown feature '%1'. Valid features: whisper, vosk, seamless, sam2.").arg(feature);
    }
    const QString checkpackages = locateScript(QStringLiteral("checkpackages.py"));
    if (checkpackages.isEmpty() || requirements.contains(QString())) {
        errorCode = QStringLiteral("incomplete-install");
        return QStringLiteral("Python scripts/requirements not found in app data; the installation is incomplete.");
    }
    QString python = featurePython(feature);
    if (python.isEmpty()) {
#ifdef Q_OS_WIN
        const QString systemPython = QStandardPaths::findExecutable(QStringLiteral("python"));
#else
        const QString systemPython = QStandardPaths::findExecutable(QStringLiteral("python3"));
#endif
        if (systemPython.isEmpty() || systemPython.contains(QStringLiteral("WindowsApps"))) {
            errorCode = QStringLiteral("no-python");
            return QStringLiteral("No usable Python found on PATH (the Microsoft Store stub does not count). Install Python 3.9-3.14 "
                                  "(Windows: python.org, check \"Add to PATH\"; Linux: your package manager, including python3-venv), then retry.");
        }
        const QString venvDir = QFileInfo(venvPythonPath(feature)).absolutePath();
        const QString venvRoot = QFileInfo(venvDir).absolutePath();
        stages.push_back({QStringLiteral("create-venv"), systemPython, {QStringLiteral("-m"), QStringLiteral("venv"), venvRoot}, baseProgress});
        python = venvPythonPath(feature);
    }
    QStringList installArgs = {checkpackages, QStringLiteral("--install")};
    installArgs += requirements;
    stages.push_back({QStringLiteral("installing-deps"), python, installArgs, baseProgress + 0.1});
    stages.push_back({QStringLiteral("verify-deps"), python, {QStringLiteral("-c"), importCheck}, baseProgress + 0.3});
    return QString();
}

std::shared_ptr<JobState> makeJob(const QString &kind, const QString &activeKey, const CatalogEntry &entry)
{
    auto state = std::make_shared<JobState>();
    state->activeKey = activeKey;
    state->entry = entry;
    QJsonObject detail;
    detail.insert(QStringLiteral("model_id"), entry.id);
    detail.insert(QStringLiteral("feature"), entry.feature);
    std::weak_ptr<JobState> weak = state;
    state->jobId = JobRegistry::instance().create(kind, detail, [weak]() {
        if (auto locked = weak.lock()) {
            locked->cancelled.store(true);
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [locked]() {
                    if (locked->reply != nullptr) {
                        locked->reply->abort();
                    }
                    if (locked->process != nullptr) {
                        locked->process->kill();
                    }
                },
                Qt::QueuedConnection);
        }
    });
    activeJobs().insert(activeKey, state->jobId);
    JobRegistry::instance().markRunning(state->jobId, QStringLiteral("starting"));
    return state;
}


// ------------------------------------------------------------- cache (a11)
// On-disk cache accounting + safe cleanup. Only files this tool itself
// creates are ever touched: "<dest>.part" (resumable partial) and
// "<dest>.bad-<ts>" (quarantined hash mismatch) next to a catalog
// model's destPath. Installed models, the shared Hugging Face cache
// (seamless) and anything else in the folders are report-only.
struct CacheFile {
    QString path;
    QString modelId;
    QString kind; // partial|quarantine
    qint64 sizeBytes = 0;
    qint64 ageDays = 0;
};

QList<CacheFile> scanCacheFiles(const std::vector<CatalogEntry> &catalog)
{
    QList<CacheFile> out;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    for (const CatalogEntry &entry : catalog) {
        if (entry.destPath.isEmpty() || entry.feature == QLatin1String("seamless") || entry.feature == QLatin1String("vosk")) {
            continue; // HF cache is shared; Vosk folders are user-managed
        }
        const QFileInfo part(entry.destPath + QStringLiteral(".part"));
        if (part.exists()) {
            out.append({part.absoluteFilePath(), entry.id, QStringLiteral("partial"), part.size(),
                        part.lastModified().toUTC().daysTo(now)});
        }
        const QDir dir = QFileInfo(entry.destPath).absoluteDir();
        const QString prefix = QFileInfo(entry.destPath).fileName() + QStringLiteral(".bad-");
        for (const QFileInfo &info : dir.entryInfoList(QDir::Files)) {
            if (info.fileName().startsWith(prefix)) {
                out.append({info.absoluteFilePath(), entry.id, QStringLiteral("quarantine"), info.size(),
                            info.lastModified().toUTC().daysTo(now)});
            }
        }
    }
    return out;
}

QJsonObject cacheSummaryJson(const std::vector<CatalogEntry> &catalog)
{
    qint64 installedBytes = 0;
    QMap<QString, QJsonObject> folders; // path -> json, deduped
    for (const CatalogEntry &entry : catalog) {
        installedBytes += entry.sizeBytes;
        if (entry.destPath.isEmpty()) {
            continue;
        }
        const QString folder = entry.feature == QLatin1String("seamless") ? entry.destPath : QFileInfo(entry.destPath).absolutePath();
        if (!folders.contains(folder)) {
            QJsonObject json;
            json.insert(QStringLiteral("path"), folder);
            json.insert(QStringLiteral("feature"), entry.feature);
            const qint64 freeBytes = QStorageInfo(folder).bytesAvailable();
            if (freeBytes >= 0) {
                json.insert(QStringLiteral("free_bytes"), freeBytes);
            }
            if (entry.feature == QLatin1String("seamless")) {
                json.insert(QStringLiteral("shared"), true); // HF cache: never cleaned here
            }
            folders.insert(folder, json);
        }
    }
    // Report the intended model folders even before anything is
    // installed (empty HOME / fresh install): destPath is empty then,
    // but the cache report still owes path + free space per feature.
    {
        SpeechToTextWhisper whisper;
        SpeechToTextVosk vosk;
        SamInterface sam;
        const QList<QPair<QString, QString>> intended = {{QStringLiteral("whisper"), whisper.modelFolder(true, false)},
                                                         {QStringLiteral("vosk"), vosk.modelFolder(true, false)},
                                                         {QStringLiteral("sam2"), sam.modelFolder(true)}};
        for (const auto &pair : intended) {
            if (pair.second.isEmpty() || folders.contains(pair.second)) {
                continue;
            }
            QJsonObject json;
            json.insert(QStringLiteral("path"), pair.second);
            json.insert(QStringLiteral("feature"), pair.first);
            QString probe = pair.second;
            while (!probe.isEmpty() && !QFileInfo::exists(probe)) {
                const QString parent = QFileInfo(probe).absolutePath();
                if (parent == probe) {
                    break;
                }
                probe = parent;
            }
            const qint64 freeBytes = QStorageInfo(probe).bytesAvailable();
            if (freeBytes >= 0) {
                json.insert(QStringLiteral("free_bytes"), freeBytes);
            }
            folders.insert(pair.second, json);
        }
    }
    qint64 partialBytes = 0, quarantineBytes = 0, stalePartialBytes = 0;
    int partialCount = 0, quarantineCount = 0;
    for (const CacheFile &file : scanCacheFiles(catalog)) {
        if (file.kind == QLatin1String("partial")) {
            partialBytes += file.sizeBytes;
            ++partialCount;
            if (file.ageDays >= 30) {
                stalePartialBytes += file.sizeBytes;
            }
        } else {
            quarantineBytes += file.sizeBytes;
            ++quarantineCount;
        }
    }
    QJsonArray folderArray;
    for (const QJsonObject &json : folders) {
        folderArray.append(json);
    }
    QJsonObject out;
    out.insert(QStringLiteral("folders"), folderArray);
    out.insert(QStringLiteral("installed_bytes"), installedBytes);
    out.insert(QStringLiteral("partial_bytes"), partialBytes);
    out.insert(QStringLiteral("partial_count"), partialCount);
    out.insert(QStringLiteral("stale_partial_bytes"), stalePartialBytes); // .part untouched >= 30d
    out.insert(QStringLiteral("quarantine_bytes"), quarantineBytes);
    out.insert(QStringLiteral("quarantine_count"), quarantineCount);
    out.insert(QStringLiteral("hint"),
               QStringLiteral("cache {cleanup:\"partials\"|\"quarantine\"|\"all\", older_than_days?} frees .part/.bad-* files "
                              "(destructive, confirm_token; dry_run:true previews). Installed models are removed with remove {model_id}."));
    return out;
}

ToolResult modelsCache(const QJsonObject &args)
{
    const QString cleanup = args.value(QStringLiteral("cleanup")).toString().trimmed().toLower();
    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool(false);
    int olderThanDays = args.value(QStringLiteral("older_than_days")).toInt(30);
    if (olderThanDays < 0) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("older_than_days must be >= 0 (got %1).").arg(olderThanDays));
    }
    const std::vector<CatalogEntry> catalog = buildCatalog();
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("cache"));
    if (cleanup.isEmpty()) {
        out.insert(QStringLiteral("cache"), cacheSummaryJson(catalog));
        return ToolResult::ok(out);
    }
    if (cleanup != QLatin1String("partials") && cleanup != QLatin1String("quarantine") && cleanup != QLatin1String("all")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown cleanup '%1'. Valid: partials, quarantine, all (omit cleanup for a read-only report).").arg(cleanup));
    }
    QJsonArray removed, skipped;
    qint64 bytesFreed = 0;
    for (const CacheFile &file : scanCacheFiles(catalog)) {
        const bool wanted = cleanup == QLatin1String("all") || (cleanup == QLatin1String("partials") && file.kind == QLatin1String("partial"))
                            || (cleanup == QLatin1String("quarantine") && file.kind == QLatin1String("quarantine"));
        if (!wanted || file.ageDays < olderThanDays) {
            continue;
        }
        QJsonObject item;
        item.insert(QStringLiteral("path"), file.path);
        item.insert(QStringLiteral("model_id"), file.modelId);
        item.insert(QStringLiteral("kind"), file.kind);
        item.insert(QStringLiteral("size_bytes"), file.sizeBytes);
        item.insert(QStringLiteral("age_days"), file.ageDays);
        if (!activeJobs().value(file.modelId).isEmpty()) {
            item.insert(QStringLiteral("reason"), QStringLiteral("download in progress; cancel its job first"));
            skipped.append(item);
            continue;
        }
        if (dryRun || QFile::remove(file.path)) {
            removed.append(item);
            bytesFreed += file.sizeBytes;
        } else {
            item.insert(QStringLiteral("reason"), QStringLiteral("could not delete (locked or permission denied)"));
            skipped.append(item);
        }
    }
    out.insert(QStringLiteral("cleanup"), cleanup);
    out.insert(QStringLiteral("older_than_days"), olderThanDays);
    out.insert(QStringLiteral("dry_run"), dryRun);
    out.insert(dryRun ? QStringLiteral("would_remove") : QStringLiteral("removed"), removed);
    out.insert(QStringLiteral("skipped"), skipped);
    out.insert(QStringLiteral("bytes_freed"), dryRun ? qint64(0) : bytesFreed);
    out.insert(QStringLiteral("cache"), cacheSummaryJson(catalog));
    return ToolResult::ok(out);
}

// ------------------------------------------------------------- actions

ToolResult modelsList(const QJsonObject &args)
{
    const QString feature = normalizeFeature(args.value(QStringLiteral("feature")).toString());
    if (!feature.isEmpty() && feature != QLatin1String("whisper") && feature != QLatin1String("vosk") && feature != QLatin1String("seamless") &&
        feature != QLatin1String("sam2")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown feature '%1'. Valid features: whisper, vosk, seamless, sam2.").arg(feature));
    }
    QJsonArray models;
    for (const CatalogEntry &entry : buildCatalog()) {
        if (feature.isEmpty() || entry.feature == feature) {
            models.append(entryJson(entry));
        }
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("list"));
    out.insert(QStringLiteral("models"), models);
    out.insert(QStringLiteral("python_deps"), pythonDepsJson());
    out.insert(QStringLiteral("cache"), cacheSummaryJson(buildCatalog()));
    out.insert(QStringLiteral("hint"),
               QStringLiteral("download {model_id} installs deps + model as one job; poll status {job_id} or jobs list. "
                              "Vosk has no automatic catalog: add archives in Settings > Plugins."));
    return ToolResult::ok(out);
}

ToolResult modelsStatus(const QJsonObject &args)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (!jobId.isEmpty()) {
        Job job;
        if (!JobRegistry::instance().get(jobId, job)) {
            return codedError(QStringLiteral("stale_id"),
                              QStringLiteral("No job '%1'. Call models list or jobs list for current ids.").arg(jobId));
        }
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("status"));
        out.insert(QStringLiteral("job"), job.toJson());
        return ToolResult::ok(out);
    }
    const QString modelId = args.value(QStringLiteral("model_id")).toString().trimmed();
    CatalogEntry entry;
    if (modelId.isEmpty() || !findEntry(modelId, entry)) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("models status needs model_id from models list (e.g. \"whisper:turbo\") or job_id."));
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("status"));
    out.insert(QStringLiteral("model"), entryJson(entry));
    return ToolResult::ok(out);
}

ToolResult modelsDownload(const QJsonObject &args)
{
    const QString modelId = args.value(QStringLiteral("model_id")).toString().trimmed();
    CatalogEntry entry;
    if (!findEntry(modelId, entry)) {
        if (modelId.startsWith(QLatin1String("vosk:"))) {
            // Vosk has no automatic catalog, installed or not: teach
            // the Settings route instead of "unknown model_id".
            return codedError(QStringLiteral("unsupported"),
                              QStringLiteral("Vosk models have no automatic catalog. Download an archive from alphacephei.com/vosk/models and add it in "
                                             "Settings > Plugins > Speech to text; models list then shows it as vosk:<name>."));
        }
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown model_id '%1'. Call models list for catalog ids (model_id is a catalog key, not a URL or path).").arg(modelId));
    }
    if (entry.installed) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("download"));
        out.insert(QStringLiteral("already_installed"), true);
        out.insert(QStringLiteral("model"), entryJson(entry));
        return ToolResult::ok(out);
    }
    const QString existing = activeJobs().value(entry.id);
    if (!existing.isEmpty()) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("download"));
        out.insert(QStringLiteral("job_id"), existing);
        out.insert(QStringLiteral("already_downloading"), true);
        return ToolResult::ok(out);
    }
    if (entry.feature == QLatin1String("vosk")) {
        return codedError(QStringLiteral("unsupported"),
                          QStringLiteral("Vosk models have no automatic catalog. Download an archive from alphacephei.com/vosk/models and add it in "
                                         "Settings > Plugins > Speech to text; models list then shows it as vosk:<name>."));
    }
    if (entry.destPath.isEmpty() && entry.feature != QLatin1String("seamless")) {
        QString folder;
        if (entry.feature == QLatin1String("whisper")) {
            SpeechToTextWhisper whisper;
            folder = whisper.modelFolder(true, true);
        } else if (entry.feature == QLatin1String("sam2")) {
            SamInterface sam;
            folder = sam.modelFolder(true);
        }
        if (!folder.isEmpty() && !entry.fileName.isEmpty()) {
            entry.destPath = QDir(folder).absoluteFilePath(entry.fileName);
        }
    }
    if (entry.destPath.isEmpty() && entry.feature != QLatin1String("seamless")) {
        return codedError(QStringLiteral("no_model_folder"),
                          QStringLiteral("Cannot determine the model folder for %1. Check Settings > Plugins folder configuration and permissions.").arg(modelId));
    }
    const bool includeDeps = args.value(QStringLiteral("include_deps")).toBool(true);
    auto state = makeJob(QStringLiteral("model-download"), entry.id, entry);
    if (includeDeps) {
        QString errorCode;
        const QString error = depsStages(entry.feature, state->stages, 0.05, errorCode);
        if (!error.isEmpty()) {
            failJob(state, errorCode, error);
            return jobFailedResult(QStringLiteral("download"), state, errorCode, error);
        }
    }
    if (entry.feature == QLatin1String("seamless")) {
        QString python = featurePython(entry.feature);
        if (python.isEmpty() && includeDeps) {
            python = venvPythonPath(entry.feature); // created by the deps stages above
        }
        const QString script = locateScript(QStringLiteral("whisper/seamlessquery.py"));
        if (python.isEmpty() || script.isEmpty()) {
            const QString error = QStringLiteral("Seamless deps are not installed. Call models download with include_deps:true (default) or models install_deps {feature:\"seamless\"} first.");
            failJob(state, QStringLiteral("deps-missing"), error);
            return jobFailedResult(QStringLiteral("download"), state, QStringLiteral("deps_missing"), error);
        }
        state->stages.push_back({QStringLiteral("downloading"), python, {script, QStringLiteral("task=download")}, 0.5});
    } else {
        if (entry.url.isEmpty()) {
            // Whisper hash/URL not learned yet (dialog never opened):
            // resolve via whisperquery task=list as a job stage.
            const QString python = featurePython(entry.feature);
            const QString script = locateScript(QStringLiteral("whisper/whisperquery.py"));
            if (python.isEmpty() && !includeDeps) {
                const QString error = QStringLiteral("Whisper catalog URL unknown and deps not installed. Retry with include_deps:true so the catalog can be resolved, or open Settings > Plugins once.");
                failJob(state, QStringLiteral("deps-missing"), error);
                return jobFailedResult(QStringLiteral("download"), state, QStringLiteral("deps_missing"), error);
            }
            const QString stagePython = python.isEmpty() ? venvPythonPath(entry.feature) : python;
            state->stages.push_back({QStringLiteral("resolve-catalog"), stagePython, {script, QStringLiteral("task=list")}, 0.45});
        }
        state->downloadModel = true;
    }
    runNextStage(state);
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("download"));
    out.insert(QStringLiteral("job_id"), state->jobId);
    out.insert(QStringLiteral("model_id"), entry.id);
    out.insert(QStringLiteral("hint"), QStringLiteral("Poll models status {job_id}; cancel keeps the .part file and retrying resumes."));
    return ToolResult::ok(out);
}

ToolResult modelsInstallDeps(const QJsonObject &args)
{
    const QString feature = normalizeFeature(args.value(QStringLiteral("feature")).toString());
    if (feature != QLatin1String("whisper") && feature != QLatin1String("vosk") && feature != QLatin1String("seamless")
        && feature != QLatin1String("sam2")) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Unknown feature '%1'. Valid features: whisper, vosk, seamless, sam2.").arg(feature));
    }
    const QString existing = activeJobs().value(QStringLiteral("deps:") + feature);
    if (!existing.isEmpty()) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("install_deps"));
        out.insert(QStringLiteral("job_id"), existing);
        out.insert(QStringLiteral("already_installing"), true);
        return ToolResult::ok(out);
    }
    CatalogEntry entry;
    entry.feature = feature;
    auto state = makeJob(QStringLiteral("python-deps"), QStringLiteral("deps:") + feature, entry);
    QString errorCode;
    const QString error = depsStages(feature, state->stages, 0.05, errorCode);
    if (!error.isEmpty()) {
        failJob(state, errorCode, error);
        return jobFailedResult(QStringLiteral("install_deps"), state, errorCode, error);
    }
    runNextStage(state);
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("install_deps"));
    out.insert(QStringLiteral("job_id"), state->jobId);
    out.insert(QStringLiteral("feature"), feature);
    return ToolResult::ok(out);
}

ToolResult modelsCancel(const QJsonObject &args)
{
    const QString jobId = args.value(QStringLiteral("job_id")).toString().trimmed();
    QString error;
    if (jobId.isEmpty() || !JobRegistry::instance().cancel(jobId, error)) {
        return codedError(QStringLiteral("not_cancellable"),
                          error.isEmpty() ? QStringLiteral("models cancel needs job_id from models download/install_deps.") : error);
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("cancel"));
    out.insert(QStringLiteral("job_id"), jobId);
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Cancelled job %1; partial .part data is kept and retrying the download resumes.").arg(jobId));
    return ToolResult::ok(out);
}

ToolResult modelsRemove(const QJsonObject &args)
{
    const QString modelId = args.value(QStringLiteral("model_id")).toString().trimmed();
    CatalogEntry entry;
    if (!findEntry(modelId, entry)) {
        return codedError(QStringLiteral("invalid_argument"), QStringLiteral("Unknown model_id '%1'. Call models list first.").arg(modelId));
    }
    if (!activeJobs().value(entry.id).isEmpty()) {
        return codedError(QStringLiteral("busy"), QStringLiteral("Model %1 is downloading; cancel its job before removing.").arg(modelId));
    }
    if (!entry.installed) {
        return codedError(QStringLiteral("not_installed"), QStringLiteral("Model %1 is not installed; nothing to remove.").arg(modelId));
    }
    if (entry.feature == QLatin1String("seamless")) {
        return codedError(QStringLiteral("unsupported"),
                          QStringLiteral("Seamless lives in the shared Hugging Face cache (%1); remove it manually so other tools' cache is not deleted.")
                              .arg(entry.destPath));
    }
    qint64 freed = 0;
    bool removed = false;
    if (entry.feature == QLatin1String("vosk")) {
        SpeechToTextVosk vosk;
        const QString base = QFileInfo(vosk.modelFolder(true, false)).canonicalFilePath();
        const QString target = QFileInfo(entry.destPath).canonicalFilePath();
        if (base.isEmpty() || !target.startsWith(base + QLatin1Char('/'))) {
            return codedError(QStringLiteral("path_not_allowed"), QStringLiteral("Refusing to delete a folder outside the Vosk models folder."));
        }
        removed = QDir(target).removeRecursively();
    } else {
        freed = QFileInfo(entry.destPath).size();
        removed = QFile::remove(entry.destPath);
        QFile::remove(entry.destPath + QStringLiteral(".part"));
    }
    if (!removed) {
        return codedError(QStringLiteral("remove_failed"),
                          QStringLiteral("Could not remove %1 (file locked or permission denied?). Close processes using it and retry.").arg(entry.destPath));
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("remove"));
    out.insert(QStringLiteral("model_id"), entry.id);
    out.insert(QStringLiteral("removed_path"), entry.destPath);
    out.insert(QStringLiteral("bytes_freed"), freed);
    return ToolResult::ok(out);
}

ToolResult modelsVerify(const QJsonObject &args)
{
    const QString modelId = args.value(QStringLiteral("model_id")).toString().trimmed();
    CatalogEntry entry;
    if (!findEntry(modelId, entry)) {
        return codedError(QStringLiteral("invalid_argument"), QStringLiteral("Unknown model_id '%1'. Call models list first.").arg(modelId));
    }
    if (!entry.installed || entry.feature == QLatin1String("vosk") || entry.feature == QLatin1String("seamless")) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("verify"));
        out.insert(QStringLiteral("model"), entryJson(entry));
        out.insert(QStringLiteral("integrity"), QStringLiteral("unverified"));
        out.insert(QStringLiteral("hint"),
                   entry.installed ? QStringLiteral("No catalog hash for this model; presence/structure is the only check available.")
                                   : QStringLiteral("Model is not installed; download it first."));
        return ToolResult::ok(out);
    }
    auto state = makeJob(QStringLiteral("model-verify"), QStringLiteral("verify:") + entry.id, entry);
    JobRegistry::instance().updateProgress(state->jobId, 0.5, QStringLiteral("verifying"));
    (void)QtConcurrent::run([state]() {
        const QString actual = sha256OfFile(state->entry.destPath);
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [state, actual]() {
                QJsonObject result;
                result.insert(QStringLiteral("model_id"), state->entry.id);
                result.insert(QStringLiteral("size_bytes"), QFileInfo(state->entry.destPath).size());
                result.insert(QStringLiteral("sha256"), actual);
                if (state->entry.sha256.isEmpty()) {
                    result.insert(QStringLiteral("integrity"), QStringLiteral("unverified"));
                    finishJob(state, true, QStringLiteral("verified (no catalog hash)"), result);
                } else if (actual == state->entry.sha256) {
                    result.insert(QStringLiteral("sha256_ok"), true);
                    finishJob(state, true, QStringLiteral("sha256 ok"), result);
                } else {
                    result.insert(QStringLiteral("sha256_ok"), false);
                    failJob(state, QStringLiteral("model-corrupt"),
                              QStringLiteral("Model %1 is corrupt (SHA-256 mismatch). Remove it (models remove) and download again; deps do not need reinstalling.")
                                  .arg(state->entry.id),
                              result);
                }
            },
            Qt::QueuedConnection);
    });
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("verify"));
    out.insert(QStringLiteral("job_id"), state->jobId);
    out.insert(QStringLiteral("model_id"), entry.id);
    return ToolResult::ok(out);
}

ToolResult modelsHandler(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("list")) {
        return modelsList(args);
    }
    if (action == QLatin1String("status")) {
        return modelsStatus(args);
    }
    if (action == QLatin1String("download")) {
        return modelsDownload(args);
    }
    if (action == QLatin1String("install_deps")) {
        return modelsInstallDeps(args);
    }
    if (action == QLatin1String("cancel")) {
        return modelsCancel(args);
    }
    if (action == QLatin1String("remove")) {
        return modelsRemove(args);
    }
    if (action == QLatin1String("verify")) {
        return modelsVerify(args);
    }
    if (action == QLatin1String("cache")) {
        return modelsCache(args);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown models action '%1'. Valid: list, status, download, install_deps, cancel, remove, verify, cache.").arg(action));
}

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

} // namespace

void registerModelsTools(ToolRegistry &registry)
{
    QJsonObject properties;
    QJsonObject actionProp;
    actionProp.insert(QStringLiteral("type"), QStringLiteral("string"));
    actionProp.insert(QStringLiteral("enum"),
                      QJsonArray{QStringLiteral("list"), QStringLiteral("status"), QStringLiteral("download"), QStringLiteral("install_deps"),
                                 QStringLiteral("cancel"), QStringLiteral("remove"), QStringLiteral("verify"), QStringLiteral("cache")});
    actionProp.insert(QStringLiteral("description"),
                      QStringLiteral("list: catalog + state (optional feature filter). status: {model_id|job_id}. download: {model_id, include_deps?} -> job. "
                                     "install_deps: {feature} -> job. cancel: {job_id}. remove: {model_id} (destructive, confirm_token). verify: {model_id} -> job. "
                                     "cache: {} read-only disk report; cache {cleanup, older_than_days?, dry_run?} frees stale .part/.bad-* (destructive)."));
    properties.insert(QStringLiteral("action"), actionProp);
    properties.insert(QStringLiteral("model_id"),
                      stringProp(QStringLiteral("Catalog id from models list, e.g. \"whisper:turbo\", \"sam2:sam2.1_hiera_tiny\". Never a URL or path.")));
    properties.insert(QStringLiteral("job_id"), stringProp(QStringLiteral("\"job:<uuid>\" from models download/install_deps/verify or jobs list.")));
    properties.insert(QStringLiteral("feature"), stringProp(QStringLiteral("whisper | vosk | seamless | sam2 (list filter / install_deps).")));
    QJsonObject includeDeps;
    includeDeps.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    includeDeps.insert(QStringLiteral("description"), QStringLiteral("download only: install Python deps first as stages of the same job (default true)."));
    properties.insert(QStringLiteral("include_deps"), includeDeps);
    properties.insert(QStringLiteral("confirm_token"), stringProp(QStringLiteral("Confirmation token for remove/cache cleanup, from the confirmation_required error.")));
    QJsonObject cleanupProp;
    cleanupProp.insert(QStringLiteral("type"), QStringLiteral("string"));
    cleanupProp.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("partials"), QStringLiteral("quarantine"), QStringLiteral("all")});
    cleanupProp.insert(QStringLiteral("description"),
                       QStringLiteral("cache only: delete stale .part partials and/or .bad-* quarantined files (never installed models, never the shared HF cache)."));
    properties.insert(QStringLiteral("cleanup"), cleanupProp);
    QJsonObject olderProp;
    olderProp.insert(QStringLiteral("type"), QStringLiteral("integer"));
    olderProp.insert(QStringLiteral("minimum"), 0);
    olderProp.insert(QStringLiteral("description"), QStringLiteral("cache cleanup only: only files untouched for at least this many days (default 30; 0 = all)."));
    properties.insert(QStringLiteral("older_than_days"), olderProp);
    QJsonObject dryRunProp;
    dryRunProp.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    dryRunProp.insert(QStringLiteral("description"), QStringLiteral("cache cleanup only: preview would_remove without deleting (no confirmation needed)."));
    properties.insert(QStringLiteral("dry_run"), dryRunProp);

    QJsonObject inputSchema;
    inputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    inputSchema.insert(QStringLiteral("properties"), properties);
    inputSchema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    inputSchema.insert(QStringLiteral("additionalProperties"), false);

    QJsonObject outputSchema;
    outputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    outputSchema.insert(QStringLiteral("additionalProperties"), true);

    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false); // download/install_deps/remove mutate
    annotations.insert(QStringLiteral("destructiveHint"), true);
    annotations.insert(QStringLiteral("idempotentHint"), true);
    annotations.insert(QStringLiteral("openWorldHint"), true); // network downloads

    ToolDef def;
    def.name = QStringLiteral("models");
    def.title = QStringLiteral("AI models and Python dependencies");
    def.description = QStringLiteral("List, download, verify and remove AI models (Whisper, SeamlessM4T, SAM2, installed Vosk) and install their Python "
                                     "dependencies, as async jobs (poll status {job_id} / jobs list). Downloads are resumable (.part + Range), SHA-256 "
                                     "verified when the catalog knows the hash, and land in the app model folders; model_id is a catalog key, never a URL/path. "
                                     "list/status/verify are read-only; download/install_deps need Edit+ and network; remove is destructive (confirm_token). "
                                     "Works headless: no Settings dialog needed before transcribe.");
    def.inputSchema = inputSchema;
    def.outputSchema = outputSchema;
    def.annotations = annotations;
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("models"), args, error)) {
            auditLog(QStringLiteral("models"), args, false);
            return error;
        }
        ToolResult result = modelsHandler(args);
        auditLog(QStringLiteral("models"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
