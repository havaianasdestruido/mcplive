/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "yahooprovider.hpp"

#include <QUrlQuery>

namespace YahooProvider {

QUrl manualSearchUrl(Kind kind, const QString &query)
{
    const QString q = query.trimmed().left(500);
    if (q.isEmpty()) {
        return QUrl();
    }
    QUrl url(kind == Kind::Image ? QStringLiteral("https://images.search.yahoo.com/search/images")
                                 : QStringLiteral("https://video.search.yahoo.com/search/video"));
    QUrlQuery params;
    params.addQueryItem(QStringLiteral("p"), q);
    url.setQuery(params);
    return url;
}

bool isAllowedDownloadUrl(const QUrl &url)
{
    Q_UNUSED(url)
    return false;
}

namespace {
bool isHttps(const QString &url)
{
    const QUrl parsed(url);
    return parsed.scheme() == QStringLiteral("https") && !parsed.host().isEmpty() && parsed.userInfo().isEmpty();
}
} // namespace

std::optional<QJsonObject> verifiedCreditJson(const QString &title, const QString &author, const QString &authorUrl, const QString &sourceUrl,
                                              const QString &kind, const QString &verifiedLicenseName, const QString &verifiedLicenseUrl,
                                              const QString &attributionStrength)
{
    const QString strength = attributionStrength.trimmed().toLower();
    if (verifiedLicenseName.trimmed().isEmpty() || !isHttps(sourceUrl)) {
        return std::nullopt;
    }
    if (strength != QStringLiteral("required") && strength != QStringLiteral("appreciated") && strength != QStringLiteral("not_required")) {
        return std::nullopt;
    }
    if (!verifiedLicenseUrl.isEmpty() && !isHttps(verifiedLicenseUrl)) {
        return std::nullopt;
    }
    if (!authorUrl.isEmpty() && !isHttps(authorUrl)) {
        return std::nullopt;
    }
    QJsonObject obj;
    obj.insert(QStringLiteral("v"), 1);
    obj.insert(QStringLiteral("provider"), providerId());
    obj.insert(QStringLiteral("provider_id"), sourceUrl); // no Yahoo asset id exists
    obj.insert(QStringLiteral("title"), title);
    obj.insert(QStringLiteral("author"), author);
    obj.insert(QStringLiteral("author_url"), authorUrl);
    obj.insert(QStringLiteral("source_url"), sourceUrl);
    obj.insert(QStringLiteral("license"), verifiedLicenseName.trimmed());
    obj.insert(QStringLiteral("license_url"), verifiedLicenseUrl);
    obj.insert(QStringLiteral("kind"), kind);
    obj.insert(QStringLiteral("attribution"), strength);
    return obj;
}

} // namespace YahooProvider
