/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QString>

#include <optional>

/** General online-media cache (mcplive Fase 17, slice a12).
 *
 *  One cache for provider search responses and result thumbnails,
 *  under CacheLocation/onlineresources/. It replaces the Pixabay-
 *  only search cache from slice a02 (same directory layout and key
 *  material, so existing Pixabay entries keep hitting) and adds
 *  thumbnails, TTL policy per provider, a size budget with
 *  oldest-first pruning, stats and clearing.
 *
 *  Policy is the point, not just storage:
 *   - Pixabay: search + thumbnails 24 h. Its API terms REQUIRE
 *     caching responses for 24 hours and forbid permanent
 *     hotlinking; serving older than that, or keeping thumbnails
 *     longer, would break the terms the other way.
 *   - Pexels/Openverse: search 1 h, thumbnails 7 days (rate-limit
 *     courtesy; licenses are per-asset and re-checked at download).
 *   - Shutterstock: no cache. Previews are watermarked and license
 *     state changes; a cached preview must never look licensed.
 *   - Google/Bing/Yahoo: no cache, ever. Search-engine results
 *     license nothing and Web IQ terms forbid storing content
 *     (a05-a07). Unknown/legacy providers: no cache either.
 *
 *  Secrets never enter the cache: key material is provider, name,
 *  query, page, page size and non-secret search overrides (e.g.
 *  the Openverse license filter) -- never the API key, which some
 *  providers carry in the request URL. Thumbnail entries are keyed
 *  by the SHA-256 of the URL; the URL itself is not stored.
 *
 *  Files are written atomically (QSaveFile) with owner-only
 *  permissions, symlinked entries are refused, and reads enforce
 *  TTL + size caps. MCPLIVE_ONLINE_CACHE=0 disables everything;
 *  MCPLIVE_ONLINE_CACHE_MAX_MB sets the total budget (default
 *  256 MB, clamped 16 MB..4 GB). This cache holds previews and
 *  search JSON only -- downloaded assets are real files in the
 *  user's chosen folder (a08), never cache entries.
 */
namespace MediaCache {

struct ProviderPolicy
{
    bool cacheSearch = false;
    int searchTtlSeconds = 0;
    bool cacheThumbnails = false;
    int thumbnailTtlSeconds = 0;
};

/** TTL policy for a Fase 17 provider id (see header). */
ProviderPolicy policyFor(const QString &providerId);

bool enabled();
QString rootDir();
qint64 maxTotalBytes();

/** Cache key material for one search. With empty @p extra this is
 *  length-prefixed so distinct searches cannot collide (pre-a15
 *  entries miss once). @p extra carries non-secret overrides only. */
QString searchKeyMaterial(const QString &providerId, const QString &providerName, const QString &query, int page, int perPage,
                          const QString &extra = QString());

/** Cached search response, or nullopt when disabled, policy says
 *  no, entry missing/expired/oversized/symlinked. @p ttlSeconds
 *  may shorten the policy TTL; it is clamped to the policy
 *  ceiling here and never resurrects a no-cache provider. */
std::optional<QByteArray> readSearch(const QString &providerId, const QString &keyMaterial, int ttlSeconds,
                                     const QDateTime &now = QDateTime());
bool writeSearch(const QString &providerId, const QString &keyMaterial, const QByteArray &data);

std::optional<QByteArray> readThumbnail(const QString &providerId, const QString &url, const QDateTime &now = QDateTime());
bool writeThumbnail(const QString &providerId, const QString &url, const QByteArray &data);

struct Stats
{
    qint64 searchBytes = 0;
    qint64 thumbnailBytes = 0;
    int searchFiles = 0;
    int thumbnailFiles = 0;
    qint64 totalBytes() const
    {
        return searchBytes + thumbnailBytes;
    }
};
Stats stats();

/** Delete cache files (directories stay). False when the cache
 *  root does not look like ours -- never delete outside it. */
bool clearAll();
bool clearProvider(const QString &providerId);

/** Oldest-first eviction until the total fits @p budgetBytes.
 *  Only regular cache files under rootDir() are candidates. */
void prune(qint64 budgetBytes);

} // namespace MediaCache
