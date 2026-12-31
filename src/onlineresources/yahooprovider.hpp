/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "providermodel.hpp"

#include <QJsonObject>
#include <QString>
#include <QUrl>

#include <optional>

/** Yahoo specifics (mcplive Fase 17, slice a07).
 *
 *  There is no official Yahoo search API to integrate: Yahoo
 *  discontinued its BOSS search APIs (JSON Search, Hosted Search,
 *  Placefinder, Placespotter) on 31/03/2016 and never shipped a
 *  public replacement -- its developer catalogue lists no search
 *  product. Yahoo's web/image/video results themselves come from
 *  Microsoft Bing's index under the Microsoft-Yahoo Search
 *  Alliance, so even a hypothetical Yahoo endpoint would add no
 *  index of its own. Everything sold today as a "Yahoo Search API"
 *  is a third-party SERP service reading Yahoo's public results
 *  pages; embedding or recommending that would be scraping by
 *  proxy, which this phase forbids (same reasoning as a05/a06).
 *
 *  What remains legitimate is human-in-the-loop: the user searches
 *  Yahoo Images/Videos in their own browser, opens the source
 *  page, verifies the license there and imports a file they have
 *  the right to use. This unit supports exactly that and nothing
 *  more: it builds the browser URL for a query the user typed
 *  (for QDesktopServices::openUrl after an explicit click -- the
 *  app must never fetch that URL itself), refuses every download,
 *  and stamps the a16 kdenlive:credit record only from a license
 *  the user verified at the source. A Yahoo result licenses
 *  nothing, and any license filter in Yahoo's UI is a search
 *  filter based on what pages declare, not a grant.
 */
namespace YahooProvider {

inline const QString &providerId()
{
    static const QString id = QStringLiteral("yahoo");
    return id;
}

/** False since 31/03/2016. GUI/MCP must not offer a Yahoo search
 *  provider, a Yahoo API key field, or a SERP-service substitute. */
inline bool isOfficialApiAvailable()
{
    return false;
}

enum class Kind { Image, Video };

/** Browser URL for a manual Yahoo search by the user. Returns an
 *  empty QUrl for an empty query. The caller opens it in the
 *  user's browser on explicit user action only; fetching it from
 *  the app (or parsing what comes back) is scraping and forbidden. */
QUrl manualSearchUrl(Kind kind, const QString &query);

/** Always false: Yahoo serves no licensed file to this app, and a
 *  result thumbnail/page URL is not a download source. The
 *  download slice (a08) must refuse every Yahoo URL. */
bool isAllowedDownloadUrl(const QUrl &url);

/** Credit record for a file the user obtained from the source page
 *  after verifying its license there. Same gate as a06: verified
 *  license name required, attribution must be
 *  required|appreciated|not_required (never "unknown"), source
 *  page must be https. Shape is the a16 kdenlive:credit JSON. */
std::optional<QJsonObject> verifiedCreditJson(const QString &title, const QString &author, const QString &authorUrl, const QString &sourceUrl,
                                              const QString &kind, const QString &verifiedLicenseName, const QString &verifiedLicenseUrl,
                                              const QString &attributionStrength);

} // namespace YahooProvider
