/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "bingprovider.hpp"

#include <QJsonArray>
#include <QJsonDocument>

namespace BingProvider {

ProviderKeys::ByokSpec byokSpec()
{
    ProviderKeys::ByokSpec spec;
    spec.id = providerId();
    spec.envVar = QStringLiteral("MCPLIVE_WEBIQ_API_KEY");
    spec.configKey = QStringLiteral("webiq_api_key");
    spec.signupUrl = QStringLiteral("https://webiq.microsoft.ai");
    spec.required = true;
    return spec;
}

QUrl searchEndpoint(Kind kind)
{
    return QUrl(kind == Kind::Image ? QStringLiteral("https://api.microsoft.ai/v3/search/images")
                                    : QStringLiteral("https://api.microsoft.ai/v3/search/videos"));
}

std::optional<SearchRequest> buildSearchRequest(Kind kind, const QString &query, int maxResults, const QString &language, const QString &region)
{
    const QString q = query.trimmed().left(1000);
    if (q.isEmpty()) {
        return std::nullopt;
    }
    SearchRequest request;
    request.url = searchEndpoint(kind);
    request.body.insert(QStringLiteral("query"), q);
    request.body.insert(QStringLiteral("maxResults"), qBound(1, maxResults, 30));
    request.body.insert(QStringLiteral("language"), language.isEmpty() ? QStringLiteral("pt") : language.left(2).toLower());
    request.body.insert(QStringLiteral("region"), region.isEmpty() ? QStringLiteral("BR") : region.left(2).toUpper());
    // Never "off": this is a media picker inside an editor, and the
    // user did not ask to disable the filter.
    request.body.insert(QStringLiteral("safeSearch"), QStringLiteral("strict"));
    if (kind == Kind::Image) {
        // Watermarked previews are a licensing signal, not a defect
        // to filter away in search of a clean copy to reuse.
        request.body.insert(QStringLiteral("watermarkFree"), false);
    }
    return request;
}

namespace {

bool isHttps(const QString &url)
{
    const QUrl parsed(url);
    return parsed.scheme() == QStringLiteral("https") && !parsed.host().isEmpty() && parsed.userInfo().isEmpty();
}

int parseDurationSeconds(const QString &length)
{
    // Web IQ video "length" is HH:MM:SS.
    const QStringList parts = length.split(QLatin1Char(':'));
    if (parts.size() != 3) {
        return 0;
    }
    bool okH = false;
    bool okM = false;
    bool okS = false;
    const int h = parts.at(0).toInt(&okH);
    const int m = parts.at(1).toInt(&okM);
    const int s = parts.at(2).toInt(&okS);
    if (!okH || !okM || !okS || h < 0 || m < 0 || m > 59 || s < 0 || s > 59) {
        return 0;
    }
    return h * 3600 + m * 60 + s;
}

ResourceItemInfo baseItem(Kind kind)
{
    ResourceItemInfo item;
    item.width = 0;
    item.height = 0;
    item.duration = 0;
    item.providerId = providerId();
    item.licenseName.clear(); // search grants no license
    item.attribution = QStringLiteral("unknown");
    item.fileType = kind == Kind::Image ? QStringLiteral("image") : QStringLiteral("video");
    // downloadUrl/downloadUrls stay empty on purpose (see header).
    return item;
}

} // namespace

QList<ResourceItemInfo> parseSearchResponse(Kind kind, const QByteArray &data)
{
    QList<ResourceItemInfo> items;
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) {
        return items;
    }
    const QString listKey = kind == Kind::Image ? QStringLiteral("imageResults") : QStringLiteral("videoResults");
    const QJsonArray results = doc.object().value(listKey).toArray();
    for (const QJsonValue &value : results) {
        if (items.size() >= 30 || !value.isObject()) {
            break;
        }
        const QJsonObject obj = value.toObject();
        if (obj.value(QStringLiteral("isAdult")).toBool(false)) {
            continue;
        }
        // The source page is the only actionable link: it is where
        // the user verifies the license. No source page, no item.
        const QString sourcePage = kind == Kind::Image ? obj.value(QStringLiteral("hostPageUrl")).toString()
                                                       : obj.value(QStringLiteral("url")).toString();
        if (!isHttps(sourcePage)) {
            continue;
        }
        ResourceItemInfo item = baseItem(kind);
        item.name = obj.value(QStringLiteral("title")).toString();
        item.infoUrl = sourcePage;
        item.id = sourcePage; // Web IQ results have no asset id
        const QString thumbnail = obj.value(QStringLiteral("thumbnailUrl")).toString();
        item.imageUrl = isHttps(thumbnail) ? thumbnail : QString();
        item.previewUrl = item.imageUrl;
        item.width = obj.value(QStringLiteral("width")).toInt();
        item.height = obj.value(QStringLiteral("height")).toInt();
        if (kind == Kind::Image) {
            item.description = obj.value(QStringLiteral("caption")).toString();
            // obj["url"] (direct image file) is deliberately NOT
            // mapped to downloadUrl: see header comment.
        } else {
            item.description = obj.value(QStringLiteral("description")).toString();
            item.author = obj.value(QStringLiteral("publishedBy")).toString();
            item.duration = parseDurationSeconds(obj.value(QStringLiteral("length")).toString());
            // embeddingUrl is for embedding players, not a file;
            // it is deliberately not mapped anywhere downloadable.
        }
        items.append(item);
    }
    return items;
}

bool isAllowedDownloadUrl(const QUrl &url)
{
    Q_UNUSED(url)
    return false;
}

std::optional<QJsonObject> verifiedCreditJson(const ResourceItemInfo &item, const QString &kind, const QString &verifiedLicenseName,
                                              const QString &verifiedLicenseUrl, const QString &attributionStrength)
{
    const QString strength = attributionStrength.trimmed().toLower();
    if (verifiedLicenseName.trimmed().isEmpty() || item.infoUrl.isEmpty()) {
        return std::nullopt;
    }
    if (strength != QStringLiteral("required") && strength != QStringLiteral("appreciated") && strength != QStringLiteral("not_required")) {
        return std::nullopt;
    }
    if (!verifiedLicenseUrl.isEmpty() && !isHttps(verifiedLicenseUrl)) {
        return std::nullopt;
    }
    QJsonObject obj;
    obj.insert(QStringLiteral("v"), 1);
    obj.insert(QStringLiteral("provider"), providerId());
    obj.insert(QStringLiteral("provider_id"), item.id);
    obj.insert(QStringLiteral("title"), item.name);
    obj.insert(QStringLiteral("author"), item.author);
    obj.insert(QStringLiteral("author_url"), item.authorUrl);
    obj.insert(QStringLiteral("source_url"), item.infoUrl);
    obj.insert(QStringLiteral("license"), verifiedLicenseName.trimmed());
    obj.insert(QStringLiteral("license_url"), verifiedLicenseUrl);
    obj.insert(QStringLiteral("kind"), kind);
    obj.insert(QStringLiteral("attribution"), strength);
    return obj;
}

} // namespace BingProvider
