/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "openverseprovider.hpp"

#include "mediadownload.hpp"
#include <QJsonDocument>

namespace OpenverseProvider {

QString licenseNameFor(const QString &slug, const QString &version)
{
    const QString s = slug.trimmed().toLower();
    QString name;
    if (s == QStringLiteral("cc0")) {
        name = QStringLiteral("CC0");
    } else if (s == QStringLiteral("pdm")) {
        name = QStringLiteral("Public Domain Mark");
    } else if (s.startsWith(QStringLiteral("by"))) {
        name = QStringLiteral("CC ") + s.toUpper();
    } else {
        name = s.toUpper();
    }
    if (!version.trimmed().isEmpty()) {
        name += QLatin1Char(' ') + version.trimmed();
    }
    return name;
}

QString attributionFor(const QString &slug)
{
    const QString s = slug.trimmed().toLower();
    if (s == QStringLiteral("cc0") || s == QStringLiteral("pdm")) {
        return QStringLiteral("not_required");
    }
    if (s.startsWith(QStringLiteral("by"))) {
        return QStringLiteral("required");
    }
    return QStringLiteral("unknown");
}

bool isAllowedDownloadUrl(const QUrl &url)
{
    // Same guard as the download gate (a08): https, no userinfo, no
    // non-standard port, no localhost/.local/.internal, no literal
    // or encoded IP host. A weaker local copy here previously let
    // 2130706433 / foo.localhost / public literal IPs through.
    return MediaDownload::isAllowedUrl(url, {}, MediaDownload::HostPolicy::AnyPublicHttps);
}

std::optional<TokenRequest> buildTokenRequest(const QString &clientId, const QString &clientSecret)
{
    if (clientId.isEmpty() || clientSecret.isEmpty()) {
        return std::nullopt;
    }
    TokenRequest request;
    request.url = QUrl(QStringLiteral("https://api.openverse.org/v1/auth_tokens/token/"));
    request.form.insert(QStringLiteral("grant_type"), QStringLiteral("client_credentials"));
    request.form.insert(QStringLiteral("client_id"), clientId);
    request.form.insert(QStringLiteral("client_secret"), clientSecret);
    return request;
}

std::optional<TokenResult> parseTokenResponse(const QByteArray &data)
{
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) {
        return std::nullopt;
    }
    TokenResult result;
    result.accessToken = doc.object().value(QStringLiteral("access_token")).toString();
    result.expiresInSeconds = doc.object().value(QStringLiteral("expires_in")).toInt();
    if (result.accessToken.isEmpty()) {
        return std::nullopt;
    }
    return result;
}

QJsonObject creditJson(const ResourceItemInfo &item, const QString &kind, const QString &licenseSlug, const QString &licenseVersion)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("v"), 1);
    obj.insert(QStringLiteral("provider"), providerId());
    obj.insert(QStringLiteral("provider_id"), item.id);
    obj.insert(QStringLiteral("title"), item.name);
    obj.insert(QStringLiteral("author"), item.author);
    obj.insert(QStringLiteral("author_url"), item.authorUrl);
    obj.insert(QStringLiteral("source_url"), item.infoUrl);
    obj.insert(QStringLiteral("license"), licenseNameFor(licenseSlug, licenseVersion));
    obj.insert(QStringLiteral("license_url"), item.license);
    obj.insert(QStringLiteral("kind"), kind);
    obj.insert(QStringLiteral("attribution"), attributionFor(licenseSlug));
    return obj;
}

} // namespace OpenverseProvider
