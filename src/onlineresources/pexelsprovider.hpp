/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "providermodel.hpp"

#include <QJsonObject>
#include <QString>
#include <QUrl>

/** Pexels provider specifics (mcplive Fase 17, slice a01).
 *
 *  Search itself is declarative (data/resourceproviders/
 *  pexels_photo.json + pexels_video.json, official API only, user's
 *  own key in the Authorization header). This unit holds the pure,
 *  testable rules around it: license/attribution constants, the
 *  download-host allowlist (SSRF guard for the download slice) and
 *  the credit record stamped on import (contract of slice a16:
 *  producer property "kdenlive:credit").
 */
namespace PexelsProvider {

inline const QString &providerId()
{
    static const QString id = QStringLiteral("pexels");
    return id;
}

inline const QString &licenseName()
{
    static const QString name = QStringLiteral("Pexels License");
    return name;
}

inline const QString &licenseUrl()
{
    static const QString url = QStringLiteral("https://www.pexels.com/license/");
    return url;
}

/** Attribution is not required by the Pexels License, but the API
 *  guidelines ask apps to credit photographers and link to Pexels
 *  whenever possible: "appreciated" in the a16 vocabulary. */
inline const QString &attributionStrength()
{
    static const QString strength = QStringLiteral("appreciated");
    return strength;
}

/** Only https URLs on Pexels' own media hosts may be downloaded.
 *  Search responses are remote input; anything else is refused
 *  before the download job (slice a08/a13) ever sees it. */
bool isAllowedDownloadUrl(const QUrl &url);

/** Credit record for one search result, in the a16 kdenlive:credit
 *  JSON shape. kind is "image" or "video". */
QJsonObject creditJson(const ResourceItemInfo &item, const QString &kind);

} // namespace PexelsProvider
