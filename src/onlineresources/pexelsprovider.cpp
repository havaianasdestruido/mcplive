/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "pexelsprovider.hpp"

#include "mediadownload.hpp"

namespace PexelsProvider {

bool isAllowedDownloadUrl(const QUrl &url)
{
    return MediaDownload::isAllowedUrl(url, {QStringLiteral("images.pexels.com"), QStringLiteral("videos.pexels.com")},
                                       MediaDownload::HostPolicy::AllowlistOnly);
}

QJsonObject creditJson(const ResourceItemInfo &item, const QString &kind)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("v"), 1);
    obj.insert(QStringLiteral("provider"), providerId());
    obj.insert(QStringLiteral("provider_id"), item.id);
    obj.insert(QStringLiteral("title"), item.name);
    obj.insert(QStringLiteral("author"), item.author);
    obj.insert(QStringLiteral("author_url"), item.authorUrl);
    obj.insert(QStringLiteral("source_url"), item.infoUrl);
    obj.insert(QStringLiteral("license"), licenseName());
    obj.insert(QStringLiteral("license_url"), licenseUrl());
    obj.insert(QStringLiteral("kind"), kind);
    obj.insert(QStringLiteral("attribution"), attributionStrength());
    return obj;
}

} // namespace PexelsProvider
