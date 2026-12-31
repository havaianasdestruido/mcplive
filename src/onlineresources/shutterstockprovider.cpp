/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "shutterstockprovider.hpp"

#include <QJsonArray>
#include <QJsonDocument>

namespace ShutterstockProvider {

namespace {
QString collectionForKind(const QString &kind)
{
    if (kind == QStringLiteral("image")) {
        return QStringLiteral("images");
    }
    if (kind == QStringLiteral("video")) {
        return QStringLiteral("videos");
    }
    return QString();
}
} // namespace

std::optional<LicenseRequest> buildLicenseRequest(const QString &kind, const QString &assetId, const QString &subscriptionId, const QString &size,
                                                  const QString &searchId)
{
    const QString collection = collectionForKind(kind);
    if (collection.isEmpty() || assetId.isEmpty() || subscriptionId.isEmpty() || size.isEmpty()) {
        return std::nullopt;
    }
    QJsonObject item;
    item.insert(kind == QStringLiteral("image") ? QStringLiteral("image_id") : QStringLiteral("video_id"), assetId);
    item.insert(QStringLiteral("size"), size);
    if (!searchId.isEmpty()) {
        item.insert(QStringLiteral("search_id"), searchId);
    }
    QJsonObject body;
    body.insert(collection, QJsonArray{item});
    body.insert(QStringLiteral("subscription_id"), subscriptionId);
    LicenseRequest request;
    request.url = QUrl(QStringLiteral("https://api.shutterstock.com/v2/") + collection + QStringLiteral("/licenses"));
    request.body = body;
    return request;
}

std::optional<QUrl> buildDownloadRequestUrl(const QString &kind, const QString &licenseId)
{
    const QString collection = collectionForKind(kind);
    if (collection.isEmpty() || licenseId.isEmpty()) {
        return std::nullopt;
    }
    // licenseId comes from the API response: encode it as one path
    // segment so "../" cannot steer the token-bearing POST elsewhere.
    return QUrl(QStringLiteral("https://api.shutterstock.com/v2/") + collection + QStringLiteral("/licenses/")
                + QString::fromLatin1(QUrl::toPercentEncoding(licenseId)) + QStringLiteral("/downloads"));
}

std::optional<LicenseResult> parseLicenseResponse(const QByteArray &data)
{
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) {
        return std::nullopt;
    }
    const QJsonArray items = doc.object().value(QStringLiteral("data")).toArray();
    if (items.isEmpty()) {
        return std::nullopt;
    }
    const QJsonObject first = items.first().toObject();
    LicenseResult result;
    result.licenseId = first.value(QStringLiteral("license_id")).toString();
    if (result.licenseId.isEmpty()) {
        result.licenseId = first.value(QStringLiteral("id")).toString();
    }
    QString url = first.value(QStringLiteral("download")).toObject().value(QStringLiteral("url")).toString();
    if (url.isEmpty()) {
        url = first.value(QStringLiteral("url")).toString();
    }
    result.downloadUrl = QUrl(url);
    if (result.licenseId.isEmpty()) {
        return std::nullopt;
    }
    return result;
}

bool canDownload(LicenseState state, const QUrl &url)
{
    if (state != LicenseState::Licensed || url.scheme() != QStringLiteral("https")) {
        return false;
    }
    const QString host = url.host().toLower();
    return host == QStringLiteral("shutterstock.com") || host.endsWith(QStringLiteral(".shutterstock.com"));
}

QString contributorUrl(const QString &contributorId)
{
    if (contributorId.isEmpty()) {
        return QString();
    }
    return QStringLiteral("https://www.shutterstock.com/g/") + contributorId;
}

QJsonObject creditJson(const ResourceItemInfo &item, const QString &kind, const QString &licenseId)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("v"), 1);
    obj.insert(QStringLiteral("provider"), providerId());
    obj.insert(QStringLiteral("provider_id"), item.id);
    obj.insert(QStringLiteral("title"), item.name);
    obj.insert(QStringLiteral("author"), item.author);
    obj.insert(QStringLiteral("author_url"), item.authorUrl);
    obj.insert(QStringLiteral("source_url"), item.infoUrl);
    obj.insert(QStringLiteral("license"),
               licenseId.isEmpty() ? QStringLiteral("Shutterstock (not licensed)") : QStringLiteral("Shutterstock License ") + licenseId);
    obj.insert(QStringLiteral("license_url"), licenseUrl());
    obj.insert(QStringLiteral("kind"), kind);
    obj.insert(QStringLiteral("attribution"), QStringLiteral("unknown"));
    return obj;
}

} // namespace ShutterstockProvider
