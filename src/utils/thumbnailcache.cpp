/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "thumbnailcache.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "project/projectmanager.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QMutexLocker>
#include <QSaveFile>
#include <QStringBuilder>
#include <list>

namespace {
// Write a thumbnail atomically: QSaveFile writes to a temporary file in the
// same directory and only renames over the target on commit(). A crash or a
// full disk mid-write therefore leaves the previous entry (or nothing)
// instead of a truncated JPEG that exists() checks would trust forever.
bool saveImageAtomically(const QImage &img, const QString &path)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    // Format comes from the file name suffix, same as QImage::save(path).
    if (!img.save(&file, QFileInfo(path).suffix().toUtf8().constData())) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

// A cache file that does not decode is poison: every exists() check keeps
// reporting a hit, so the thumbnail is never regenerated. Drop it so the
// next request regenerates it.
QImage loadCachedImage(const QString &path)
{
    QImage img(path);
    if (img.isNull()) {
        QFile::remove(path);
    }
    return img;
}
} // namespace

std::unique_ptr<ThumbnailCache> ThumbnailCache::instance;
std::once_flag ThumbnailCache::m_onceFlag;

class ThumbnailCache::Cache_t
{
    using DataList = std::list<std::pair<QString, std::pair<QImage, int>>>;

public:
    Cache_t(int maxCost)
        : m_maxCost(maxCost)
    {
    }

    bool contains(const QString &key) const { return m_cache.find(key) != m_cache.end(); }

    // Returns true if an entry was removed. Single hash lookup (a08).
    bool remove(const QString &key)
    {
        auto found = m_cache.find(key);
        if (found == m_cache.end()) {
            return false;
        }
        remove(found->second);
        return true;
    }

    void insert(const QString &key, const QImage &img, qint64 cost64)
    {
        // sizeInBytes() is qsizetype: casting >2GiB to int wraps negative,
        // which defeats eviction entirely. Reject non-positive/oversized.
        if (cost64 <= 0 || cost64 > m_maxCost) {
            return;
        }
        const int cost = int(cost64);
        // Re-inserting an existing key must replace it. Pushing a second
        // entry would orphan the old one in m_data (m_cache points at the
        // new iterator), double-count its cost and break checkIntegrity().
        remove(key);
        m_data.push_front({key, {img, cost}});
        m_cache[key] = m_data.begin();
        m_currentCost += cost;
        while (m_currentCost > m_maxCost && !m_data.empty()) {
            remove(std::prev(m_data.end()));
        }
    }

    // Single hash lookup + list splice (no node allocation). The old
    // get() swapped the payload out, erased the node and emplaced a
    // new one -- an allocation/free pair on every thumbnail hit, on
    // top of the extra contains() lookup callers did first. Splice
    // keeps iterators (including the one in m_cache) valid. (a08)
    bool get(const QString &key, QImage &result)
    {
        auto found = m_cache.find(key);
        if (found == m_cache.end()) {
            return false;
        }
        m_data.splice(m_data.begin(), m_data, found->second);
        result = found->second->second.first;
        return true;
    }

    QImage get(const QString &key)
    {
        QImage result;
        get(key, result);
        return result;
    }

private:
    void remove(DataList::iterator it)
    {
        m_currentCost -= it->second.second;
        // Erase the index entry before the node it points to (BUG 463764).
        m_cache.erase(it->first);
        m_data.erase(it);
    }

public:
    void clear()
    {
        m_data.clear();
        m_cache.clear();
        m_currentCost = 0;
    }
    bool checkIntegrity() const
    {
        if (m_data.size() != m_cache.size()) {
            // Cache is corrupted
            return false;
        }
        for (const auto &d : m_data) {
            if (!contains(d.first)) {
                return false;
            }
        }
        return true;
    }

protected:
    int m_maxCost;
    int m_currentCost{0};

    // The data is stored as (key,(image, cost)) in a std::list that serves as a
    // FIFO queue. If m_maxCost is exceeded, elements are removed from the
    // end of the list until the sum of the costs in the list is less than m_maxCost.
    DataList m_data;
    // m_cache keeps a mapping from the key to an iterator that represents the
    // item's location in m_data, like a pointer.
    std::unordered_map<QString, DataList::iterator> m_cache;
};

ThumbnailCache::ThumbnailCache()
    : m_volatileCache(new Cache_t(10000000))
{
}

std::unique_ptr<ThumbnailCache> &ThumbnailCache::get()
{
    std::call_once(m_onceFlag, [] { instance.reset(new ThumbnailCache()); });
    return instance;
}

bool ThumbnailCache::hasThumbnail(const QString &binId, int pos, bool volatileOnly) const
{
    QMutexLocker locker(&m_mutex);
    bool ok = false;
    QString key;
    if (pos < 0) {
        // getAudioKey() returns an empty list for an unknown clip; calling
        // constFirst() on it is undefined behaviour (asserts in debug).
        const QStringList audioKeys = getAudioKey(binId, &ok);
        if (!ok || audioKeys.isEmpty()) {
            return false;
        }
        key = audioKeys.constFirst();
    } else {
        key = getKey(binId, pos, &ok);
        if (!ok) {
            return false;
        }
    }
    if (m_volatileCache->contains(key)) {
        return true;
    }
    if (volatileOnly) {
        return false;
    }
    locker.unlock();
    QDir thumbFolder = getDir(pos < 0, &ok);
    // A zero-byte or corrupt file is not a thumbnail: reporting a hit
    // here would stop CacheTask from ever regenerating it.
    if (!ok || QFileInfo(thumbFolder.absoluteFilePath(key)).size() == 0) {
        return false;
    }
    QImageReader reader(thumbFolder.absoluteFilePath(key));
    return reader.canRead();
}

QImage ThumbnailCache::getAudioThumbnail(const QString &binId, bool volatileOnly) const
{
    QMutexLocker locker(&m_mutex);
    bool ok = false;
    const QStringList audioKeys = getAudioKey(binId, &ok);
    if (!ok || audioKeys.isEmpty()) {
        return QImage();
    }
    const QString key = audioKeys.constFirst();
    QImage cached;
    if (m_volatileCache->get(key, cached)) {
        return cached;
    }
    if (volatileOnly) {
        return QImage();
    }
    QDir thumbFolder = getDir(true, &ok);
    if (ok && thumbFolder.exists(key)) {
        // Record the on-disk entry once (the previous condition was
        // inverted: it appended a duplicate -1 on every call after the
        // first and never recorded the first one).
        auto &positions = m_storedOnDisk[binId];
        if (std::find(positions.begin(), positions.end(), -1) == positions.end()) {
            positions.push_back(-1);
        }
        locker.unlock();
        return loadCachedImage(thumbFolder.absoluteFilePath(key));
    }
    return QImage();
}

const QList<QUrl> ThumbnailCache::getAudioThumbPath(const QString &binId) const
{
    bool ok = false;
    auto key = getAudioKey(binId, &ok);
    QDir thumbFolder = getDir(true, &ok);
    QList<QUrl> pathList;
    if (ok) {
        for (const QString &p : std::as_const(key)) {
            if (QFileInfo(thumbFolder.absoluteFilePath(p)).size() > 0) {
                pathList << QUrl::fromLocalFile(thumbFolder.absoluteFilePath(p));
            }
        }
    }
    return pathList;
}

QImage ThumbnailCache::getThumbnail(QString hash, const QString &binId, int pos, bool volatileOnly) const
{
    if (hash.isEmpty()) {
        return QImage();
    }
    hash = hash % QLatin1Char('#') % QString::number(pos) % QStringLiteral(".jpg");
    QMutexLocker locker(&m_mutex);
    QImage cached;
    if (m_volatileCache->get(hash, cached)) {
        return cached;
    }
    if (volatileOnly) {
        return QImage();
    }
    bool ok = false;
    QDir thumbFolder = getDir(false, &ok);
    if (ok && thumbFolder.exists(hash)) {
        if (m_storedOnDisk.find(binId) == m_storedOnDisk.end() ||
            std::find(m_storedOnDisk[binId].begin(), m_storedOnDisk[binId].end(), pos) == m_storedOnDisk[binId].end()) {
            m_storedOnDisk[binId].push_back(pos);
        }
        locker.unlock();
        const QImage img = loadCachedImage(thumbFolder.absoluteFilePath(hash));
        if (img.isNull()) {
            // Corrupt entry was removed by loadCachedImage(); forget the
            // on-disk marker too, or saveCachedThumbs() would skip
            // re-saving a regenerated thumbnail for this position.
            QMutexLocker relock(&m_mutex);
            auto &positions = m_storedOnDisk[binId];
            positions.erase(std::remove(positions.begin(), positions.end(), pos), positions.end());
            return img;
        }
        promoteToVolatile(binId, pos, hash, img);
        return img;
    }
    locker.unlock();
    return QImage();
}

QImage ThumbnailCache::getThumbnail(const QString &binId, int pos, bool volatileOnly) const
{
    QMutexLocker locker(&m_mutex);
    bool ok = false;
    auto key = getKey(binId, pos, &ok);
    QImage cached;
    if (ok && m_volatileCache->get(key, cached)) {
        return cached;
    }
    if (!ok || volatileOnly) {
        return QImage();
    }
    QDir thumbFolder = getDir(false, &ok);
    if (ok && thumbFolder.exists(key)) {
        if (m_storedOnDisk.find(binId) == m_storedOnDisk.end() ||
            std::find(m_storedOnDisk[binId].begin(), m_storedOnDisk[binId].end(), pos) == m_storedOnDisk[binId].end()) {
            m_storedOnDisk[binId].push_back(pos);
        }
        locker.unlock();
        const QImage img = loadCachedImage(thumbFolder.absoluteFilePath(key));
        if (img.isNull()) {
            QMutexLocker relock(&m_mutex);
            auto &positions = m_storedOnDisk[binId];
            positions.erase(std::remove(positions.begin(), positions.end(), pos), positions.end());
            return img;
        }
        promoteToVolatile(binId, pos, key, img);
        return img;
    }
    return QImage();
}

void ThumbnailCache::promoteToVolatile(const QString &binId, int pos, const QString &key, const QImage &img) const
{
    if (img.isNull() || pCore->projectItemModel()->closing) {
        return;
    }
    QMutexLocker locker(&m_mutex);
    if (m_volatileCache->contains(key)) {
        return;
    }
    auto &positions = m_storedVolatile[binId];
    if (std::find(positions.begin(), positions.end(), pos) == positions.end()) {
        positions.push_back(pos);
    }
    // Cache_t::insert() is a no-op when the image alone exceeds the volatile
    // budget, and evicts least-recently-used entries to make room otherwise.
    m_volatileCache->insert(key, img, img.sizeInBytes());
}

void ThumbnailCache::storeThumbnail(const QString &binId, int pos, const QImage &img, bool persistent)
{
    if (img.isNull() || pCore->projectItemModel()->closing) {
        return;
    }
    QMutexLocker locker(&m_mutex);
    bool ok = false;
    const QString key = getKey(binId, pos, &ok);
    if (!ok) {
        return;
    }
    // if volatile cache also contains this entry, update it
    m_volatileCache->remove(key);
    auto &volatilePositions = m_storedVolatile[binId];
    if (std::find(volatilePositions.begin(), volatilePositions.end(), pos) == volatilePositions.end()) {
        volatilePositions.push_back(pos);
    }
    m_volatileCache->insert(key, img, img.sizeInBytes());
    if (persistent) {
        QDir thumbFolder = getDir(false, &ok);
        if (ok) {
            const QString path = thumbFolder.absoluteFilePath(key);
            locker.unlock();
            if (saveImageAtomically(img, path)) {
                // Only mark as stored once the file is really on disk. On
                // failure (e.g. full disk) the marker would make
                // saveCachedThumbs() skip this position for the whole
                // session and the thumbnail would never be retried.
                QMutexLocker relock(&m_mutex);
                auto &diskPositions = m_storedOnDisk[binId];
                if (std::find(diskPositions.begin(), diskPositions.end(), pos) == diskPositions.end()) {
                    diskPositions.push_back(pos);
                }
            } else {
                qWarning() << "Error saving thumbnail to" << path;
            }
        }
    }
}

bool ThumbnailCache::checkIntegrity() const
{
    QMutexLocker locker(&m_mutex);
    return m_volatileCache->checkIntegrity();
}

void ThumbnailCache::saveCachedThumbs(const std::unordered_map<QString, std::vector<int>> &keys)
{
    bool ok;
    QDir thumbFolder = getDir(false, &ok);
    if (!ok) {
        return;
    }
    // Collect what needs writing under the lock, then do the disk IO
    // without it: holding m_mutex across img.save() blocks every other
    // thumbnail lookup for the duration of the writes.
    struct Pending {
        QString binId;
        int pos;
        QString path;
        QImage img;
    };
    std::vector<Pending> pending;
    {
        QMutexLocker locker(&m_mutex);
        for (const auto &key : keys) {
            for (const int pos : key.second) {
                const auto stored = m_storedOnDisk.find(key.first);
                if (stored != m_storedOnDisk.end() &&
                    std::find(stored->second.begin(), stored->second.end(), pos) != stored->second.end()) {
                    continue;
                }
                bool keyOk = false;
                const QString thumbKey = getKey(key.first, pos, &keyOk);
                if (!keyOk || QFileInfo(thumbFolder.absoluteFilePath(thumbKey)).size() > 0) {
                    continue;
                }
                if (m_volatileCache->contains(thumbKey)) {
                    pending.push_back({key.first, pos, thumbFolder.absoluteFilePath(thumbKey), m_volatileCache->get(thumbKey)});
                }
            }
        }
    }
    for (const Pending &item : pending) {
        if (!saveImageAtomically(item.img, item.path)) {
            // Most likely a full disk: stop instead of hammering it with
            // the remaining thumbnails, and leave the positions unmarked
            // so a later save retries them.
            qWarning() << "Error writing thumbnails to" << thumbFolder.absolutePath();
            break;
        }
        QMutexLocker locker(&m_mutex);
        auto &positions = m_storedOnDisk[item.binId];
        if (std::find(positions.begin(), positions.end(), item.pos) == positions.end()) {
            positions.push_back(item.pos);
        }
    }
}

void ThumbnailCache::invalidateThumbsForClip(const QString &binId, std::set<int> frames)
{
    QMutexLocker locker(&m_mutex);
    bool ok = false;
    if (m_storedVolatile.find(binId) != m_storedVolatile.end()) {
        if (frames.size() > 0) {
            // Remove only specified frames
            auto cachedFrames = m_storedVolatile.at(binId);
            for (auto &f : frames) {
                auto it = std::find(cachedFrames.begin(), cachedFrames.end(), f);
                if (it != cachedFrames.end()) {
                    auto key = getKey(binId, f, &ok);
                    if (ok) {
                        m_volatileCache->remove(key);
                        cachedFrames.erase(it);
                    }
                }
            }
            m_storedVolatile[binId] = cachedFrames;
        } else {
            // Remove all thumbs
            for (int pos : m_storedVolatile.at(binId)) {
                auto key = getKey(binId, pos, &ok);
                if (ok) {
                    m_volatileCache->remove(key);
                }
            }
            m_storedVolatile.erase(binId);
        }
    }
    // Video thumbs
    QStringList files;
    if (m_storedOnDisk.find(binId) != m_storedOnDisk.end()) {
        // Remove persistent cache
        if (frames.size() > 0) {
            // Remove only specified frames
            auto cachedFrames = m_storedOnDisk.at(binId);
            for (auto &f : frames) {
                auto it = std::find(cachedFrames.begin(), cachedFrames.end(), f);
                if (it != cachedFrames.end()) {
                    auto key = getKey(binId, f, &ok);
                    if (ok) {
                        files << key;
                        cachedFrames.erase(it);
                    }
                }
                m_storedOnDisk[binId] = cachedFrames;
            }
        } else {
            // Remove all thumbs
            for (const auto &pos : m_storedOnDisk.at(binId)) {
                if (pos >= 0) {
                    auto key = getKey(binId, pos, &ok);
                    if (ok) {
                        files << key;
                    }
                }
            }
            m_storedOnDisk.erase(binId);
        }
    }
    // Release mutex before deleting files
    locker.unlock();
    if (!files.isEmpty()) {
        QDir thumbFolder = getDir(false, &ok);
        if (ok) {
            while (!files.isEmpty()) {
                thumbFolder.remove(files.takeFirst());
            }
        }
    }
}

void ThumbnailCache::clearCache()
{
    QMutexLocker locker(&m_mutex);
    m_volatileCache->clear();
    m_storedVolatile.clear();
    m_storedOnDisk.clear();
}

// static
QString ThumbnailCache::getKey(const QString &binId, int pos, bool *ok)
{
    if (binId.isEmpty()) {
        *ok = false;
        return QString();
    }
    auto binClip = pCore->projectItemModel()->getClipByBinID(binId);
    *ok = binClip != nullptr && binClip->statusReady();
    if (!*ok) {
        return QString();
    }
    const QString hash = binClip->hashForThumbs();
    if (hash.isEmpty()) {
        // No file hash yet (e.g. just after a resource change cleared it):
        // the key would degrade to "#<pos>.jpg", shared by every clip in
        // that state, so thumbnails would collide across clips.
        *ok = false;
        return QString();
    }
    // QStringBuilder: one allocation for the whole key (a08).
    return hash % QLatin1Char('#') % QString::number(pos) % QStringLiteral(".jpg");
}

// static
QStringList ThumbnailCache::getAudioKey(const QString &binId, bool *ok)
{
    auto binClip = pCore->projectItemModel()->getClipByBinID(binId);
    if (binClip == nullptr) {
        *ok = false;
        qWarning() << "[BUG] Could not find binClip for binId" << binId;
        return {};
    } else {
        const QString hash = binClip->hash();
        if (hash.isEmpty()) {
            // Same collision as in getKey(): ".png" / "_<n>.png" would be
            // shared by every clip without a hash yet.
            *ok = false;
            return {};
        }
        *ok = true;
        QString streams = binClip->getProducerProperty(QStringLiteral("kdenlive:active_streams"));
        if (streams == QString::number(INT_MAX)) {
            // activate all audio streams
            QList<int> streamIxes = binClip->audioStreams().keys();
            if (streamIxes.size() > 1) {
                QStringList streamsList;
                for (const int st : std::as_const(streamIxes)) {
                    streamsList << QStringLiteral("%1_%2.png").arg(hash).arg(st);
                }
                return streamsList;
            }
        }
        if (streams.size() < 2) {
            int audio = binClip->getProducerIntProperty(QStringLiteral("audio_index"));
            if (audio > -1) {
                return {QStringLiteral("%1_%2.png").arg(hash).arg(audio)};
            }
            return {hash + QStringLiteral(".png")};
        }
        QStringList streamsList;
        QStringList streamIndexes = streams.split(QLatin1Char(';'));
        for (const QString &st : std::as_const(streamIndexes)) {
            // The stream list comes from a producer property, i.e. from the
            // project file: only accept plain indexes so a crafted value
            // ("../../x") cannot turn the cache key into a path outside
            // the thumbnail folder.
            bool streamOk = false;
            const int streamIndex = st.toInt(&streamOk);
            if (streamOk && streamIndex >= 0) {
                streamsList << QStringLiteral("%1_%2.png").arg(hash).arg(streamIndex);
            }
        }
        if (streamsList.isEmpty()) {
            *ok = false;
        }
        return streamsList;
    }
}

// static
const QDir ThumbnailCache::getDir(bool audio, bool *ok)
{
    return pCore->projectManager()->cacheDir(audio, ok);
}
