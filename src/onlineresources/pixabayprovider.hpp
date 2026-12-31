/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "providermodel.hpp"

#include <QJsonObject>
#include <QString>
#include <QUrl>

/** Pixabay provider specifics (mcplive Fase 17, slice a02).
 *
 *  Search is declarative (data/resourceproviders/pixabay_*.json,
 *  official API only, user's own key as the "key" query parameter --
 *  Pixabay offers no header auth, so request URLs must never be
 *  logged). Pixabay's API terms require responses to be cached for
 *  24 hours and forbid permanent hotlinking of image URLs: the
 *  provider JSON therefore sets "cacheTtlSeconds": 86400 (honoured
 *  by ProviderModel) and downloads must land in a local file
 *  (slice a08), never stay as a remote URL in the project.
 */
namespace PixabayProvider {

inline const QString &providerId()
{
    static const QString id = QStringLiteral("pixabay");
    return id;
}

inline const QString &licenseName()
{
    static const QString name = QStringLiteral("Pixabay Content License");
    return name;
}

inline const QString &licenseUrl()
{
    static const QString url = QStringLiteral("https://pixabay.com/service/license/");
    return url;
}

/** Attribution is not required by the Pixabay Content License, but
 *  Pixabay asks apps to show where results come from and credit
 *  contributors: "appreciated" in the a16 vocabulary. */
inline const QString &attributionStrength()
{
    static const QString strength = QStringLiteral("appreciated");
    return strength;
}

/** Mandatory response-cache lifetime from the Pixabay API terms. */
inline constexpr int cacheTtlSeconds = 24 * 60 * 60;

/** The API rejects queries longer than 100 characters. */
inline constexpr int maxQueryLength = 100;
QString normalizedQuery(const QString &query);

/** Only https URLs on Pixabay's CDN may be downloaded. */
bool isAllowedDownloadUrl(const QUrl &url);

/** Credit record for one search result, in the a16 kdenlive:credit
 *  JSON shape. kind is "image" or "video". */
QJsonObject creditJson(const ResourceItemInfo &item, const QString &kind);

} // namespace PixabayProvider
