/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "providerkeys.hpp"
#include "providermodel.hpp"

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QUrl>

#include <optional>

/** Bing / Microsoft Web IQ specifics (mcplive Fase 17, slice a06).
 *
 *  The classic Bing Search APIs (v7) were retired on 11/08/2025 and
 *  existing instances decommissioned; there is no key to sign up for.
 *  Microsoft's current official route is Web IQ
 *  (POST https://api.microsoft.ai/v3/search/{images,videos}, the
 *  user's own paid Azure subscription + AppID, API key in the
 *  "x-apikey" header or an Entra ID bearer token, US$ 7 per 1k
 *  calls). Scraping bing.com results is never an option.
 *
 *  Web IQ is a grounding/discovery API, NOT a stock library:
 *   - image results carry no license and no author field, and there
 *     is no license filter parameter; video results point at the
 *     watch page, not at a downloadable file;
 *   - its Terms of Use forbid caching/storing the returned content
 *     (outside chat-history / internal-work-product / transient
 *     processing exceptions) and forbid using the actual images or
 *     videos from results in output or derivatives.
 *
 *  So this provider is reference-only by design: results are shown
 *  transiently with their source page, downloadUrl is always empty,
 *  isAllowedDownloadUrl() always refuses, and nothing is cached.
 *  A clip only enters the project after the user opens the source
 *  page, verifies the license there and imports a file they have
 *  the right to use; verifiedCreditJson() then stamps the a16
 *  kdenlive:credit record from that verified license -- never from
 *  the search result itself, which licenses nothing.
 *
 *  This unit is pure: it builds the request body and parses the
 *  response. It holds no credential and performs no network I/O;
 *  the caller (GUI a11 / MCP a10) resolves the BYOK key through
 *  ProviderKeys and must not log it or the request headers.
 */
namespace BingProvider {

inline const QString &providerId()
{
    static const QString id = QStringLiteral("bing");
    return id;
}

/** BYOK spec for the user's own Web IQ API key (paid Azure
 *  subscription required; free/student/credit subscriptions do not
 *  work). Required: without the user's key, no request is made. */
ProviderKeys::ByokSpec byokSpec();

enum class Kind { Image, Video };

/** Official Web IQ endpoint for the kind. The only host this
 *  provider may ever talk to. */
QUrl searchEndpoint(Kind kind);

struct SearchRequest
{
    QUrl url;           ///< POST target on api.microsoft.ai
    QJsonObject body;   ///< JSON body; never contains the key
    QString apiKeyHeader = QStringLiteral("x-apikey"); ///< header NAME only
};

/** Build a Web IQ search request. safeSearch is forced to "strict"
 *  and maxResults clamped to the API range 1..30. Query is capped
 *  at the API limit of 1000 characters. nullopt on empty query.
 *  There is deliberately no license parameter: the API has none,
 *  which is exactly why results cannot be downloaded as stock. */
std::optional<SearchRequest> buildSearchRequest(Kind kind, const QString &query, int maxResults = 15, const QString &language = QStringLiteral("pt"),
                                                const QString &region = QStringLiteral("BR"));

/** Parse a Web IQ images/videos response defensively into
 *  reference-only items: infoUrl = source/host page, imageUrl =
 *  thumbnail, downloadUrl/downloadUrls always empty, license empty,
 *  attribution "unknown", adult-flagged items dropped, non-https
 *  source pages dropped, at most 30 items. Results must be treated
 *  as transient (Terms of Use: no caching/storing of content). */
QList<ResourceItemInfo> parseSearchResponse(Kind kind, const QByteArray &data);

/** Always false. A Bing/Web IQ result is not a licensed file, and
 *  the Web IQ terms forbid using the actual media from results.
 *  The download slice (a08) must refuse every URL from here. */
bool isAllowedDownloadUrl(const QUrl &url);

/** Credit record for a file the user obtained from the source page
 *  after verifying its license there. Requires the verified
 *  license name and an attribution strength other than "unknown"
 *  (required|appreciated|not_required); otherwise nullopt, so an
 *  unverified search result can never acquire a clean credit.
 *  Shape is the a16 kdenlive:credit JSON. */
std::optional<QJsonObject> verifiedCreditJson(const ResourceItemInfo &item, const QString &kind, const QString &verifiedLicenseName,
                                              const QString &verifiedLicenseUrl, const QString &attributionStrength);

} // namespace BingProvider
