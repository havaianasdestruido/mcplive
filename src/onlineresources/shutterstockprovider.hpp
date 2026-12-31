/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "providermodel.hpp"

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QUrl>

#include <optional>

/** Shutterstock provider specifics (mcplive Fase 17, slice a03).
 *
 *  Unlike Pexels/Pixabay this is paid stock: searching only yields
 *  watermarked previews. Nothing may be downloaded or inserted
 *  into a timeline until the asset is licensed against the user's
 *  own Shutterstock API subscription. The provider JSON therefore
 *  deliberately has NO downloadUrl: the preview URL is for display
 *  only. Licensing is a two-step official-API flow the download
 *  slice (a08) executes with the user's OAuth token:
 *
 *    POST /v2/{images,videos}/licenses            -> license id
 *    POST /v2/{images,videos}/licenses/{id}/downloads -> file URL
 *
 *  This unit is pure: it builds those requests and parses the
 *  responses, and it is the gate that refuses unlicensed downloads.
 *  It never buys anything by itself and holds no credentials.
 */
namespace ShutterstockProvider {

inline const QString &providerId()
{
    static const QString id = QStringLiteral("shutterstock");
    return id;
}

inline const QString &licenseUrl()
{
    static const QString url = QStringLiteral("https://www.shutterstock.com/license");
    return url;
}

enum class LicenseState {
    Unlicensed, ///< search result / watermarked preview only
    Licensed,   ///< licensed on the user's subscription, file URL issued
};

struct LicenseRequest
{
    QUrl url;         ///< POST target on api.shutterstock.com
    QJsonObject body; ///< JSON body; subscription_id is the user's own
};

/** Build the licensing request. kind is "image" or "video"; size is
 *  the API size token the user picked (e.g. "huge", "hd"). searchId
 *  is carried from the search response when available (Shutterstock
 *  asks clients to forward it). Returns nullopt on empty inputs --
 *  licensing must never fire with guessed parameters. */
std::optional<LicenseRequest> buildLicenseRequest(const QString &kind, const QString &assetId, const QString &subscriptionId, const QString &size,
                                                  const QString &searchId = QString());

/** Build the download-URL request for an already-issued license. */
std::optional<QUrl> buildDownloadRequestUrl(const QString &kind, const QString &licenseId);

struct LicenseResult
{
    QString licenseId;
    QUrl downloadUrl; ///< may be empty until the downloads step runs
};

/** Parse a licenses/downloads response defensively. nullopt when no
 *  license id is present (treat as "not licensed", never guess). */
std::optional<LicenseResult> parseLicenseResponse(const QByteArray &data);

/** The download gate: only a licensed asset with an https URL on a
 *  shutterstock.com host may be fetched. Watermarked preview URLs
 *  from search results always fail this check by state. */
bool canDownload(LicenseState state, const QUrl &url);

/** Contributor page for the contributor id in search results
 *  (search responses carry no author name). */
QString contributorUrl(const QString &contributorId);

/** Credit record after licensing, in the a16 kdenlive:credit shape.
 *  Attribution stays "unknown" on purpose: standard vs editorial
 *  terms differ, so the user must confirm credit duties for the
 *  license they actually bought. */
QJsonObject creditJson(const ResourceItemInfo &item, const QString &kind, const QString &licenseId);

} // namespace ShutterstockProvider
