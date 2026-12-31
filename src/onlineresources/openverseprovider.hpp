/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "providermodel.hpp"

#include <QByteArray>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QUrl>

#include <optional>

/** Openverse provider specifics (mcplive Fase 17, slice a04).
 *
 *  Openverse (WordPress project) indexes openly licensed images and
 *  audio -- no video -- from sources such as Wikimedia Commons and
 *  Flickr. Every result carries its own Creative Commons license,
 *  creator and a ready-made attribution string; Openverse itself
 *  does not verify licensing, so the landing page stays one click
 *  away and the credit record keeps the per-item license.
 *
 *  The provider JSONs default to license=cc0,pdm,by,by-sa (commercial
 *  use and modification both allowed) and mature=false. Anonymous
 *  search works with tight rate limits; the user's own registered
 *  app (client_id/client_secret, BYOK) raises them via the OAuth2
 *  client-credentials flow built here. No credential is embedded.
 */
namespace OpenverseProvider {

inline const QString &providerId()
{
    static const QString id = QStringLiteral("openverse");
    return id;
}

/** "by"+"4.0" -> "CC BY 4.0"; "cc0" -> "CC0"; "pdm" -> "Public
 *  Domain Mark"; unknown slugs pass through upper-cased so nothing
 *  is silently relabelled. */
QString licenseNameFor(const QString &slug, const QString &version);

/** a16 attribution strength for a license slug: cc0/pdm need no
 *  credit, every other CC license requires it, anything else is
 *  "unknown" (shown with a warning, never dropped). */
QString attributionFor(const QString &slug);

/** Download URLs point at the original source host (Wikimedia,
 *  Flickr, ...), so there is no fixed allowlist: https only, and
 *  literal localhost/private/link-local hosts are refused. The
 *  download slice (a08/a13) still applies size/type caps and
 *  redirect checks. */
bool isAllowedDownloadUrl(const QUrl &url);

struct TokenRequest
{
    QUrl url;                       ///< POST https://api.openverse.org/v1/auth_tokens/token/
    QMap<QString, QString> form;    ///< grant_type/client_id/client_secret (user's own)
};

/** Build the client-credentials token request from the user's own
 *  registered-app credentials. nullopt when either is empty:
 *  anonymous search is the fallback, never a shared credential. */
std::optional<TokenRequest> buildTokenRequest(const QString &clientId, const QString &clientSecret);

struct TokenResult
{
    QString accessToken; ///< short-lived; keep in memory only
    int expiresInSeconds = 0;
};

std::optional<TokenResult> parseTokenResponse(const QByteArray &data);

/** Credit record for one result, in the a16 kdenlive:credit shape.
 *  licenseSlug/licenseVersion come from the API item; kind is
 *  "image" or "audio". */
QJsonObject creditJson(const ResourceItemInfo &item, const QString &kind, const QString &licenseSlug, const QString &licenseVersion);

} // namespace OpenverseProvider
