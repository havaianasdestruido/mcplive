/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mediacache.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUrl>

#include <algorithm>
#include <vector>

namespace MediaCache {

namespace {

constexpr qint64 kMaxSearchBytes = 2 * 1024 * 1024;
constexpr qint64 kMaxThumbnailBytes = 5 * 1024 * 1024;

QString hashOf(const QString &material)
{
    return QString::fromLatin1(QCryptographicHash::hash(material.toUtf8(), QCryptographicHash::Sha256).toHex());
}

// providerId becomes a path component; refuse anything that could escape
// the cache root (clearProvider() already validates this way).
bool isSafeProviderId(const QString &providerId)
{
    return !providerId.isEmpty() && !providerId.contains(QLatin1Char('/')) && !providerId.contains(QLatin1Char('\\')) &&
           !providerId.contains(QStringLiteral(".."));
}

QString searchFilePath(const QString &providerId, const QString &keyMaterial)
{
    if (!isSafeProviderId(providerId)) {
        return {};
    }
    // Layout kept from a02: onlineresources/<provider>/<sha256>.json
    return rootDir() + QLatin1Char('/') + providerId + QLatin1Char('/') + hashOf(keyMaterial) + QStringLiteral(".json");
}

QString thumbnailFilePath(const QString &providerId, const QString &url)
{
    if (!isSafeProviderId(providerId)) {
        return {};
    }
    return rootDir() + QStringLiteral("/thumbs/") + providerId + QLatin1Char('/') + hashOf(url) + QStringLiteral(".img");
}

std::optional<QByteArray> readEntry(const QString &path, int ttlSeconds, qint64 maxBytes, const QDateTime &now)
{
    if (!enabled() || ttlSeconds <= 0 || path.isEmpty()) {
        return std::nullopt;
    }
    const QFileInfo info(path);
    if (!info.isFile() || info.isSymLink() || info.size() <= 0 || info.size() > maxBytes) {
        return std::nullopt;
    }
    const QDateTime reference = now.isValid() ? now : QDateTime::currentDateTime();
    if (reference.secsTo(info.lastModified()) > 60) {
        return std::nullopt; // future-dated entry would outlive its TTL
    }
    if (info.lastModified().secsTo(reference) > ttlSeconds) {
        return std::nullopt; // expired: caller refetches; prune() reclaims the bytes
    }
    QFile file(path);
    if (!file.open(QFile::ReadOnly)) {
        return std::nullopt;
    }
    const QByteArray data = file.read(maxBytes + 1); // size may grow after the stat
    if (data.size() > maxBytes) {
        return std::nullopt;
    }
    return data;
}

// Running cache-size total (perf a23). The budget check used to
// call stats() after EVERY write: a full recursive scan + stat of
// every cached search/thumbnail, so caching one page of 30 thumbs
// cost 31 scans of a cache that can hold thousands of files.
// Instead the total is scanned once, then maintained by the exact
// delta of each write. It resyncs with a real scan at most once a
// minute (another process may share the cache dir), after
// clear/prune, or if the cache root moved; prune() itself still
// scans for real before deleting anything.
struct TotalTracker
{
    QMutex mutex;
    qint64 total = -1; // -1: unknown, resync on next write
    QString root;
    QElapsedTimer sinceSync;
};

TotalTracker &totalTracker()
{
    static TotalTracker tracker;
    return tracker;
}

void invalidateTrackedTotal()
{
    TotalTracker &tracker = totalTracker();
    QMutexLocker lock(&tracker.mutex);
    tracker.total = -1;
}

// Total after a committed write that replaced @p replacedBytes
// with @p writtenBytes.
qint64 trackedTotalAfterWrite(qint64 replacedBytes, qint64 writtenBytes)
{
    TotalTracker &tracker = totalTracker();
    QMutexLocker lock(&tracker.mutex);
    const QString root = rootDir();
    if (tracker.total < 0 || tracker.root != root || !tracker.sinceSync.isValid() || tracker.sinceSync.elapsed() > 60 * 1000) {
        tracker.total = stats().totalBytes(); // includes the write just committed
        tracker.root = root;
        tracker.sinceSync.restart();
    } else {
        tracker.total += writtenBytes - replacedBytes;
    }
    return tracker.total;
}

bool writeEntry(const QString &path, const QByteArray &data, qint64 maxBytes)
{
    if (!enabled() || path.isEmpty() || data.isEmpty() || data.size() > maxBytes) {
        return false;
    }
    const QFileInfo info(path);
    if (info.isSymLink()) {
        return false; // never write through a planted symlink
    }
    const qint64 replacedBytes = info.isFile() ? info.size() : 0;
    if (!QDir().mkpath(info.absolutePath())) {
        return false;
    }
    QSaveFile file(path);
    if (!file.open(QFile::WriteOnly)) {
        return false;
    }
    file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    if (file.write(data) != data.size() || !file.commit()) {
        return false;
    }
    if (trackedTotalAfterWrite(replacedBytes, data.size()) > maxTotalBytes()) {
        prune(maxTotalBytes());
    }
    return true;
}

bool isCacheFile(const QFileInfo &info)
{
    return info.isFile() && !info.isSymLink()
        && (info.suffix() == QStringLiteral("json") || info.suffix() == QStringLiteral("img"));
}

} // namespace

ProviderPolicy policyFor(const QString &providerId)
{
    const QString id = providerId.trimmed().toLower();
    ProviderPolicy policy;
    if (id == QStringLiteral("pixabay")) {
        // API terms: cache responses 24 h, no permanent hotlink.
        policy.cacheSearch = true;
        policy.searchTtlSeconds = 24 * 60 * 60;
        policy.cacheThumbnails = true;
        policy.thumbnailTtlSeconds = 24 * 60 * 60;
    } else if (id == QStringLiteral("pexels") || id == QStringLiteral("openverse")) {
        policy.cacheSearch = true;
        policy.searchTtlSeconds = 60 * 60;
        policy.cacheThumbnails = true;
        policy.thumbnailTtlSeconds = 7 * 24 * 60 * 60;
    }
    // shutterstock (watermark/license state), google/bing/yahoo
    // (no license, storage forbidden) and unknown providers keep
    // the default: no cache at all.
    return policy;
}

bool enabled()
{
    const QString value = qEnvironmentVariable("MCPLIVE_ONLINE_CACHE").trimmed().toLower();
    return value != QStringLiteral("0") && value != QStringLiteral("false") && value != QStringLiteral("off");
}

QString rootDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/onlineresources");
}

qint64 maxTotalBytes()
{
    bool ok = false;
    const int megabytes = qEnvironmentVariableIntValue("MCPLIVE_ONLINE_CACHE_MAX_MB", &ok);
    const int clamped = ok ? qBound(16, megabytes, 4096) : 256;
    return qint64(clamped) * 1024 * 1024;
}

QString searchKeyMaterial(const QString &providerId, const QString &providerName, const QString &query, int page, int perPage,
                          const QString &extra)
{
    // Length-prefixed fields: plain '|' joining let different
    // searches collide (query "x|1",page 2,perPage 3 == query "x",
    // page 1, perPage 2, extra "3"), serving one query's cached
    // response (and license evidence) for another. This changes
    // the a02 material, so pre-existing entries simply miss once.
    auto field = [](const QString &value) { return QString::number(value.size()) + QLatin1Char(':') + value + QLatin1Char('|'); };
    return field(providerId.trimmed().toLower()) + field(providerName) + field(query.trimmed().toLower())
        + field(QString::number(page)) + field(QString::number(perPage)) + field(extra);
}

std::optional<QByteArray> readSearch(const QString &providerId, const QString &keyMaterial, int ttlSeconds, const QDateTime &now)
{
    const ProviderPolicy policy = policyFor(providerId);
    if (!policy.cacheSearch) {
        return std::nullopt;
    }
    // The policy TTL is a ceiling (Pixabay terms: 24 h), not a
    // default a caller can raise: clamp here, not only in
    // ProviderModel::effectiveCacheTtlSeconds().
    const int effectiveTtl = qMin(ttlSeconds, policy.searchTtlSeconds);
    return readEntry(searchFilePath(providerId.trimmed().toLower(), keyMaterial), effectiveTtl, kMaxSearchBytes, now);
}

bool writeSearch(const QString &providerId, const QString &keyMaterial, const QByteArray &data)
{
    if (!policyFor(providerId).cacheSearch) {
        return false;
    }
    return writeEntry(searchFilePath(providerId.trimmed().toLower(), keyMaterial), data, kMaxSearchBytes);
}

std::optional<QByteArray> readThumbnail(const QString &providerId, const QString &url, const QDateTime &now)
{
    const ProviderPolicy policy = policyFor(providerId);
    if (!policy.cacheThumbnails || QUrl(url).scheme() != QStringLiteral("https")) {
        return std::nullopt;
    }
    return readEntry(thumbnailFilePath(providerId.trimmed().toLower(), url), policy.thumbnailTtlSeconds, kMaxThumbnailBytes, now);
}

bool writeThumbnail(const QString &providerId, const QString &url, const QByteArray &data)
{
    if (!policyFor(providerId).cacheThumbnails || QUrl(url).scheme() != QStringLiteral("https")) {
        return false;
    }
    return writeEntry(thumbnailFilePath(providerId.trimmed().toLower(), url), data, kMaxThumbnailBytes);
}

Stats stats()
{
    Stats result;
    QDirIterator it(rootDir(), QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QFileInfo info(it.next());
        if (!isCacheFile(info)) {
            continue;
        }
        if (info.suffix() == QStringLiteral("json")) {
            result.searchBytes += info.size();
            ++result.searchFiles;
        } else {
            result.thumbnailBytes += info.size();
            ++result.thumbnailFiles;
        }
    }
    return result;
}

bool clearAll()
{
    const QString root = rootDir();
    if (!root.endsWith(QStringLiteral("/onlineresources"))) {
        return false;
    }
    bool ok = true;
    QDirIterator it(root, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QFileInfo info(it.next());
        if (isCacheFile(info) && !QFile::remove(info.absoluteFilePath())) {
            ok = false;
        }
    }
    invalidateTrackedTotal();
    return ok;
}

bool clearProvider(const QString &providerId)
{
    const QString id = providerId.trimmed().toLower();
    if (id.isEmpty() || id.contains(QLatin1Char('/')) || id.contains(QLatin1Char('\\')) || id.contains(QStringLiteral(".."))) {
        return false;
    }
    bool ok = true;
    for (const QString &dir : {QString(rootDir() + QLatin1Char('/') + id), QString(rootDir() + QStringLiteral("/thumbs/") + id)}) {
        QDirIterator it(dir, QDir::Files);
        while (it.hasNext()) {
            const QFileInfo info(it.next());
            if (isCacheFile(info) && !QFile::remove(info.absoluteFilePath())) {
                ok = false;
            }
        }
    }
    invalidateTrackedTotal();
    return ok;
}

void prune(qint64 budgetBytes)
{
    std::vector<QFileInfo> files;
    qint64 total = 0;
    QDirIterator it(rootDir(), QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QFileInfo info(it.next());
        if (isCacheFile(info)) {
            files.push_back(info);
            total += info.size();
        }
    }
    std::sort(files.begin(), files.end(),
              [](const QFileInfo &a, const QFileInfo &b) { return a.lastModified() < b.lastModified(); });
    for (const QFileInfo &info : files) {
        if (total <= budgetBytes) {
            break;
        }
        if (QFile::remove(info.absoluteFilePath())) {
            total -= info.size();
        }
    }
    TotalTracker &tracker = totalTracker();
    QMutexLocker lock(&tracker.mutex);
    tracker.total = total;
    tracker.root = rootDir();
    tracker.sinceSync.restart();
}

} // namespace MediaCache
