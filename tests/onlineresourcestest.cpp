/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

// Fase 17 (a14-tests): contract tests for the pure online-media cores
// delivered by slices a01-a09 and a16. No network, no real API key, no
// GUI: every case runs on synthetic fixtures and pins the safety rules
// the GUI (a11) and MCP tool (a10) layers must not weaken:
//   - BYOK: no embedded key, env wins, secrets never in messages;
//   - search engines (Google/Bing/Yahoo) license nothing by themselves;
//   - license policy decides allow/confirm/deny before any download;
//   - download validate() refuses before network/disk on bad license,
//     missing credit, SSRF host, escaping destination or bad extension;
//   - credits round-trip through the kdenlive:credit property shape.

#include "catch.hpp"

#include "onlineresources/bingprovider.hpp"
#include "onlineresources/credits.hpp"
#include "onlineresources/licensepolicy.hpp"
#include "onlineresources/mediadownload.hpp"
#include "onlineresources/openverseprovider.hpp"
#include "onlineresources/pexelsprovider.hpp"
#include "onlineresources/pixabayprovider.hpp"
#include "onlineresources/providerkeys.hpp"
#include "onlineresources/shutterstockprovider.hpp"
#include "onlineresources/yahooprovider.hpp"

#include <QDir>
#include <QJsonDocument>
#include <QTemporaryDir>

namespace {

ResourceItemInfo sampleItem()
{
    ResourceItemInfo item;
    item.id = QStringLiteral("1234");
    item.name = QStringLiteral("Praia ao entardecer");
    item.infoUrl = QStringLiteral("https://www.pexels.com/photo/1234/");
    item.author = QStringLiteral("Ana Fotografa");
    item.authorUrl = QStringLiteral("https://www.pexels.com/@ana");
    item.width = 1920;
    item.height = 1080;
    item.duration = 0;
    return item;
}

QJsonObject sampleCredit()
{
    return PexelsProvider::creditJson(sampleItem(), QStringLiteral("image"));
}

MediaDownload::Request validRequest(const QString &root)
{
    MediaDownload::Request req;
    req.url = QUrl(QStringLiteral("https://images.pexels.com/photos/1234/praia.jpg"));
    req.providerId = QStringLiteral("pexels");
    req.kind = QStringLiteral("image");
    req.destDir = root;
    req.suggestedFileName = QStringLiteral("praia.jpg");
    req.allowedRoots = {root};
    req.allowedHosts = {QStringLiteral("images.pexels.com")};
    req.license = MediaDownload::LicenseState::VerifiedFree;
    req.credit = sampleCredit();
    return req;
}

} // namespace

TEST_CASE("Fase17 BYOK provider keys", "[OnlineResources][BYOK]")
{
    const QJsonObject doc{{QStringLiteral("byok"),
                           QJsonObject{{QStringLiteral("id"), QStringLiteral("pexels")},
                                       {QStringLiteral("env"), QStringLiteral("MCPLIVE_TEST_PEXELS_KEY")},
                                       {QStringLiteral("configKey"), QStringLiteral("pexels_api_key")},
                                       {QStringLiteral("required"), true},
                                       {QStringLiteral("signupUrl"), QStringLiteral("https://www.pexels.com/api/")}}}};
    const ProviderKeys::ByokSpec spec = ProviderKeys::fromJson(doc);
    REQUIRE(spec.isByok());
    REQUIRE(spec.required);
    REQUIRE(spec.envVar == QStringLiteral("MCPLIVE_TEST_PEXELS_KEY"));

    // No byok object => not BYOK (upstream providers keep old behaviour).
    REQUIRE_FALSE(ProviderKeys::fromJson(QJsonObject{}).isByok());

    // Env var is the preferred source and is returned verbatim.
    qputenv("MCPLIVE_TEST_PEXELS_KEY", "test-key-not-real");
    REQUIRE(ProviderKeys::resolve(spec) == QStringLiteral("test-key-not-real"));
    qunsetenv("MCPLIVE_TEST_PEXELS_KEY");

    // Missing-key message is actionable and secret-free.
    const QString msg = ProviderKeys::missingKeyMessage(QStringLiteral("Pexels"), spec);
    REQUIRE(msg.contains(QStringLiteral("MCPLIVE_TEST_PEXELS_KEY")));
    REQUIRE_FALSE(msg.contains(QStringLiteral("test-key-not-real")));

    // redact() removes every occurrence, leaves other text intact.
    const QString redacted = ProviderKeys::redact(QStringLiteral("key=abc123&again=abc123"), QStringLiteral("abc123"));
    REQUIRE_FALSE(redacted.contains(QStringLiteral("abc123")));
    REQUIRE(ProviderKeys::redact(QStringLiteral("sem segredo"), QString()) == QStringLiteral("sem segredo"));
}

TEST_CASE("Fase17 stock provider allowlists and credits", "[OnlineResources][Providers]")
{
    // Pexels: only its own https media hosts.
    REQUIRE(PexelsProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://images.pexels.com/a.jpg"))));
    REQUIRE(PexelsProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://videos.pexels.com/a.mp4"))));
    REQUIRE_FALSE(PexelsProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("http://images.pexels.com/a.jpg"))));
    REQUIRE_FALSE(PexelsProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://images.pexels.com.evil.example/a.jpg"))));
    REQUIRE_FALSE(PexelsProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://127.0.0.1/a.jpg"))));

    const QJsonObject credit = sampleCredit();
    REQUIRE(credit.value(QStringLiteral("provider")).toString() == QStringLiteral("pexels"));
    REQUIRE(credit.value(QStringLiteral("license")).toString() == PexelsProvider::licenseName());
    REQUIRE(credit.value(QStringLiteral("attribution")).toString() == QStringLiteral("appreciated"));
    REQUIRE(credit.value(QStringLiteral("source_url")).toString() == sampleItem().infoUrl);

    // Pixabay: CDN hosts only; query truncated to the API limit.
    REQUIRE(PixabayProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://cdn.pixabay.com/photo/a.jpg"))));
    REQUIRE_FALSE(PixabayProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://cdn.pixabay.com.evil.example/a.jpg"))));
    REQUIRE(PixabayProvider::normalizedQuery(QString(150, QLatin1Char('a'))).size() <= 100);

    // Openverse: per-item CC license naming/strength, SSRF hosts refused.
    REQUIRE(OpenverseProvider::licenseNameFor(QStringLiteral("by"), QStringLiteral("4.0")) == QStringLiteral("CC BY 4.0"));
    REQUIRE(OpenverseProvider::attributionFor(QStringLiteral("cc0")) == QStringLiteral("not_required"));
    REQUIRE(OpenverseProvider::attributionFor(QStringLiteral("by-sa")) == QStringLiteral("required"));
    REQUIRE(OpenverseProvider::attributionFor(QStringLiteral("desconhecida")) == QStringLiteral("unknown"));
    REQUIRE(OpenverseProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://upload.wikimedia.org/a.jpg"))));
    REQUIRE_FALSE(OpenverseProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://localhost/a.jpg"))));
    REQUIRE_FALSE(OpenverseProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://192.168.0.1/a.jpg"))));
    REQUIRE_FALSE(OpenverseProvider::buildTokenRequest(QString(), QStringLiteral("secret")).has_value());
    REQUIRE_FALSE(OpenverseProvider::parseTokenResponse(QByteArray("{}")).has_value());
}

TEST_CASE("Fase17 Shutterstock licensing gate", "[OnlineResources][Shutterstock]")
{
    using namespace ShutterstockProvider;
    // Licensing never fires with guessed parameters.
    REQUIRE_FALSE(buildLicenseRequest(QStringLiteral("image"), QStringLiteral("42"), QString(), QStringLiteral("huge")).has_value());
    REQUIRE_FALSE(buildLicenseRequest(QStringLiteral("image"), QString(), QStringLiteral("sub"), QStringLiteral("huge")).has_value());
    const auto req = buildLicenseRequest(QStringLiteral("video"), QStringLiteral("42"), QStringLiteral("sub-1"), QStringLiteral("hd"),
                                         QStringLiteral("search-9"));
    REQUIRE(req.has_value());
    REQUIRE(req->url.host() == QStringLiteral("api.shutterstock.com"));
    REQUIRE(req->body.value(QStringLiteral("subscription_id")).toString() == QStringLiteral("sub-1"));

    // No license id in the response => not licensed, never guessed.
    REQUIRE_FALSE(parseLicenseResponse(QByteArray("{}")).has_value());
    REQUIRE_FALSE(parseLicenseResponse(QByteArray("not json")).has_value());

    // Watermarked preview state can never download, even on a real host.
    const QUrl fileUrl(QStringLiteral("https://image.shutterstock.com/a.jpg"));
    REQUIRE_FALSE(canDownload(LicenseState::Unlicensed, fileUrl));
    REQUIRE(canDownload(LicenseState::Licensed, fileUrl));
    REQUIRE_FALSE(canDownload(LicenseState::Licensed, QUrl(QStringLiteral("https://shutterstock.com.evil.example/a.jpg"))));
    REQUIRE_FALSE(canDownload(LicenseState::Licensed, QUrl(QStringLiteral("http://image.shutterstock.com/a.jpg"))));
}

TEST_CASE("Fase17 search engines license nothing", "[OnlineResources][SearchEngines]")
{
    // Bing/Web IQ: reference-only, download always refused, key not in body.
    REQUIRE_FALSE(BingProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://cdn.example/a.jpg"))));
    REQUIRE(BingProvider::byokSpec().required);
    const auto search = BingProvider::buildSearchRequest(BingProvider::Kind::Image, QStringLiteral("praia"), 99);
    REQUIRE(search.has_value());
    REQUIRE(search->url.host() == QStringLiteral("api.microsoft.ai"));
    REQUIRE_FALSE(QJsonDocument(search->body).toJson().contains("MCPLIVE_WEBIQ_API_KEY"));
    REQUIRE_FALSE(BingProvider::buildSearchRequest(BingProvider::Kind::Image, QString()).has_value());

    const QByteArray fixture = QByteArrayLiteral(
        "{\"imageResults\":["
        "{\"title\":\"Praia\",\"hostPageUrl\":\"https://example.com/praia\",\"thumbnailUrl\":\"https://thumb.example/t.jpg\",\"isAdult\":false},"
        "{\"title\":\"Adulto\",\"hostPageUrl\":\"https://example.com/a\",\"isAdult\":true},"
        "{\"title\":\"Http\",\"hostPageUrl\":\"http://example.com/b\",\"isAdult\":false}]}");
    const QList<ResourceItemInfo> items = BingProvider::parseSearchResponse(BingProvider::Kind::Image, fixture);
    REQUIRE(items.size() == 1);
    REQUIRE(items.first().downloadUrl.isEmpty());
    REQUIRE(items.first().attribution == QStringLiteral("unknown"));

    // Credit only from a license verified at the source.
    REQUIRE_FALSE(BingProvider::verifiedCreditJson(items.first(), QStringLiteral("image"), QString(), QString(),
                                                   QStringLiteral("required"))
                      .has_value());
    REQUIRE_FALSE(BingProvider::verifiedCreditJson(items.first(), QStringLiteral("image"), QStringLiteral("CC BY 4.0"), QString(),
                                                   QStringLiteral("unknown"))
                      .has_value());
    REQUIRE(BingProvider::verifiedCreditJson(items.first(), QStringLiteral("image"), QStringLiteral("CC BY 4.0"), QString(),
                                             QStringLiteral("required"))
                .has_value());

    // Yahoo: no official API, manual browser URL only, same credit gate.
    REQUIRE_FALSE(YahooProvider::isOfficialApiAvailable());
    REQUIRE_FALSE(YahooProvider::isAllowedDownloadUrl(QUrl(QStringLiteral("https://s.yimg.com/a.jpg"))));
    REQUIRE(YahooProvider::manualSearchUrl(YahooProvider::Kind::Image, QString()).isEmpty());
    REQUIRE(YahooProvider::manualSearchUrl(YahooProvider::Kind::Video, QStringLiteral("praia mar")).isValid());
    REQUIRE_FALSE(YahooProvider::verifiedCreditJson(QStringLiteral("t"), QStringLiteral("a"), QString(),
                                                    QStringLiteral("http://example.com/x"), QStringLiteral("image"),
                                                    QStringLiteral("CC BY 4.0"), QString(), QStringLiteral("required"))
                      .has_value());
}

TEST_CASE("Fase17 license policy table", "[OnlineResources][License]")
{
    using namespace LicensePolicy;
    const auto assessProvider = [](const QString &provider, const QString &slug = QString(), bool licensed = false,
                                   const QString &type = QString(), const QString &verified = QString()) {
        Evidence ev;
        ev.providerId = provider;
        ev.licenseSlug = slug;
        ev.licensedPaid = licensed;
        ev.licenseType = type;
        ev.userVerifiedLicense = verified;
        if (!verified.isEmpty()) {
            ev.userVerifiedAttribution = QStringLiteral("required");
        }
        return assess(ev);
    };

    REQUIRE(assessProvider(QStringLiteral("pexels")).decision == Decision::Allow);
    REQUIRE(assessProvider(QStringLiteral("pixabay")).attribution == QStringLiteral("appreciated"));
    REQUIRE(assessProvider(QStringLiteral("openverse"), QStringLiteral("cc0")).decision == Decision::Allow);
    REQUIRE(assessProvider(QStringLiteral("openverse"), QStringLiteral("by")).attribution == QStringLiteral("required"));
    REQUIRE(assessProvider(QStringLiteral("openverse"), QStringLiteral("by-nc")).decision == Decision::AllowWithConfirmation);
    REQUIRE(assessProvider(QStringLiteral("openverse"), QStringLiteral("by-nd")).decision == Decision::Deny);
    REQUIRE(assessProvider(QStringLiteral("openverse"), QStringLiteral("by-nc-nd")).decision == Decision::Deny);

    // Paid stock: deny until licensed on the user's account.
    REQUIRE(assessProvider(QStringLiteral("shutterstock")).decision == Decision::Deny);
    REQUIRE(assessProvider(QStringLiteral("shutterstock"), QString(), true, QStringLiteral("standard")).decision == Decision::Allow);
    REQUIRE(assessProvider(QStringLiteral("shutterstock"), QString(), true, QStringLiteral("editorial")).decision ==
            Decision::AllowWithConfirmation);

    // Search engines and unknown providers never allow silently.
    for (const QString &engine : {QStringLiteral("google"), QStringLiteral("bing"), QStringLiteral("yahoo")}) {
        REQUIRE(assessProvider(engine).decision == Decision::Deny);
        REQUIRE(assessProvider(engine, QString(), false, QString(), QStringLiteral("CC BY 4.0")).decision ==
                Decision::AllowWithConfirmation);
    }
    REQUIRE(assessProvider(QStringLiteral("provider-inventado")).decision != Decision::Allow);

    // Confirmation text exists exactly when confirmation is required, and
    // the a08 bridge refuses unconfirmed/denied assessments.
    const Assessment nc = assessProvider(QStringLiteral("openverse"), QStringLiteral("by-nc"));
    REQUIRE_FALSE(nc.confirmationText.isEmpty());
    REQUIRE(toDownloadLicenseState(nc, false) != MediaDownload::LicenseState::VerifiedFree);
    REQUIRE(toDownloadLicenseState(nc, true) == MediaDownload::LicenseState::UnknownUserConfirmed);
    const Assessment nd = assessProvider(QStringLiteral("openverse"), QStringLiteral("by-nd"));
    REQUIRE(toDownloadLicenseState(nd, true) == MediaDownload::LicenseState::Denied);
    REQUIRE_FALSE(creditJson(nd, QStringLiteral("openverse"), QStringLiteral("1"), QStringLiteral("t"), QStringLiteral("a"), QString(),
                             QStringLiteral("https://example.com/x"), QStringLiteral("image"))
                      .has_value());

    // CC slug parsing from slug, name and deed URL; never guessed.
    REQUIRE(ccSlugFrom(QStringLiteral("by-nc-sa")) == QStringLiteral("by-nc-sa"));
    REQUIRE(ccSlugFrom(QStringLiteral("CC BY 4.0")) == QStringLiteral("by"));
    REQUIRE(ccSlugFrom(QStringLiteral("https://creativecommons.org/licenses/by-sa/4.0/")) == QStringLiteral("by-sa"));
    REQUIRE(ccSlugFrom(QStringLiteral("licenca qualquer")).isEmpty());
    // Deed lookalikes on other hosts are not license evidence (a07).
    REQUIRE(ccSlugFrom(QStringLiteral("https://creativecommons.org.evil.example/licenses/by/4.0/")).isEmpty());
    REQUIRE(ccSlugFrom(QStringLiteral("https://evil.example/?x=creativecommons.org/licenses/by/")).isEmpty());
    REQUIRE(ccSlugFrom(QStringLiteral("creativecommons.org.evil.example/licenses/by/4.0/")).isEmpty());
    REQUIRE(ccSlugFrom(QStringLiteral("https://www.creativecommons.org/licenses/by/4.0/")) == QStringLiteral("by"));
}

TEST_CASE("Fase17 download validate gate", "[OnlineResources][Download]")
{
    QTemporaryDir root;
    REQUIRE(root.isValid());

    const MediaDownload::Validation ok = MediaDownload::validate(validRequest(root.path()));
    REQUIRE(ok.plan.has_value());
    REQUIRE(ok.error.isEmpty());
    REQUIRE(ok.plan->partPath == ok.plan->destPath + QStringLiteral(".part"));
    REQUIRE_FALSE(QFile::exists(ok.plan->destPath)); // validate writes nothing

    SECTION("license and credit come first")
    {
        auto req = validRequest(root.path());
        req.license = MediaDownload::LicenseState::Unconfirmed;
        REQUIRE_FALSE(MediaDownload::validate(req).plan.has_value());
        req.license = MediaDownload::LicenseState::Denied;
        REQUIRE_FALSE(MediaDownload::validate(req).plan.has_value());
        req = validRequest(root.path());
        req.credit = QJsonObject{};
        REQUIRE_FALSE(MediaDownload::validate(req).plan.has_value());
    }
    SECTION("SSRF hosts refused")
    {
        for (const QString &url : {QStringLiteral("http://images.pexels.com/a.jpg"),
                                   QStringLiteral("https://user:pass@images.pexels.com/a.jpg"),
                                   QStringLiteral("https://images.pexels.com:8443/a.jpg"),
                                   QStringLiteral("https://evil.example/a.jpg")}) {
            auto req = validRequest(root.path());
            req.url = QUrl(url);
            REQUIRE_FALSE(MediaDownload::validate(req).plan.has_value());
        }
        // AnyPublicHttps still refuses private/encoded-IP/local hosts.
        QString err;
        REQUIRE_FALSE(MediaDownload::isAllowedUrl(QUrl(QStringLiteral("https://2130706433/a.jpg")), {},
                                                  MediaDownload::HostPolicy::AnyPublicHttps, &err));
        REQUIRE_FALSE(MediaDownload::isAllowedUrl(QUrl(QStringLiteral("https://host.local/a.jpg")), {},
                                                  MediaDownload::HostPolicy::AnyPublicHttps, &err));
        REQUIRE(MediaDownload::isAllowedUrl(QUrl(QStringLiteral("https://upload.wikimedia.org/a.jpg")), {},
                                            MediaDownload::HostPolicy::AnyPublicHttps, &err));
        REQUIRE_FALSE(MediaDownload::isPublicAddress(QHostAddress(QStringLiteral("127.0.0.1"))));
        REQUIRE(MediaDownload::isPublicAddress(QHostAddress(QStringLiteral("8.8.8.8"))));
        // a14: QHostAddress::isGlobal() is address scope, not
        // routability -- it returns true for RFC1918/CGNAT, which
        // let an AnyPublicHttps host resolving into the LAN pass the
        // DNS check. The full non-public table is pinned here.
        for (const QString &ip : {QStringLiteral("10.0.0.1"), QStringLiteral("172.16.0.1"), QStringLiteral("172.31.255.1"),
                                  QStringLiteral("192.168.1.1"), QStringLiteral("100.64.0.1"), QStringLiteral("169.254.169.254"),
                                  QStringLiteral("0.0.0.0"), QStringLiteral("198.18.0.1"), QStringLiteral("224.0.0.1"),
                                  QStringLiteral("::1"), QStringLiteral("fe80::1"), QStringLiteral("fd00::1"),
                                  QStringLiteral("2001:db8::1"), QStringLiteral("::ffff:10.0.0.1"),
                                  QStringLiteral("64:ff9b::a9fe:a9fe"), QStringLiteral("2002:7f00:0001::1")}) {
            REQUIRE_FALSE(MediaDownload::isPublicAddress(QHostAddress(ip)));
        }
        REQUIRE(MediaDownload::isPublicAddress(QHostAddress(QStringLiteral("2606:4700:4700::1111"))));
        REQUIRE(MediaDownload::isPublicAddress(QHostAddress(QStringLiteral("::ffff:8.8.8.8"))));
    }
    SECTION("hostile file names")
    {
        // a14: Windows device names with any/dotted extension,
        // trailing dots, bidi-override extension spoofing.
        REQUIRE(MediaDownload::sanitizedFileName(QStringLiteral("con.jpg"), QStringLiteral("image")) == QStringLiteral("download.jpg"));
        REQUIRE(MediaDownload::sanitizedFileName(QStringLiteral("con.foo.jpg"), QStringLiteral("image")) == QStringLiteral("download.jpg"));
        REQUIRE(MediaDownload::sanitizedFileName(QStringLiteral("com1.jpg"), QStringLiteral("image")) == QStringLiteral("download.jpg"));
        REQUIRE(MediaDownload::sanitizedFileName(QStringLiteral("lpt9.png"), QStringLiteral("image")) == QStringLiteral("download.png"));
        REQUIRE(MediaDownload::sanitizedFileName(QStringLiteral("photo...jpg"), QStringLiteral("image")) == QStringLiteral("photo.jpg"));
        REQUIRE_FALSE(MediaDownload::sanitizedFileName(QString::fromUtf8("photo\xe2\x80\xaegnp.jpg"), QStringLiteral("image"))
                          .contains(QChar(0x202e)));
    }
    SECTION("destination, name and caps")
    {
        auto req = validRequest(root.path());
        req.allowedRoots = {};
        REQUIRE_FALSE(MediaDownload::validate(req).plan.has_value());
        req = validRequest(root.path());
        // SVG suggested name is refused as a name; validate falls back
        // to the URL file name, so the plan can never land as .svg.
        REQUIRE(MediaDownload::sanitizedFileName(QStringLiteral("evil.svg"), QStringLiteral("image")).isEmpty());
        req.suggestedFileName = QStringLiteral("evil.svg");
        const auto svgPlan = MediaDownload::validate(req);
        REQUIRE(svgPlan.plan.has_value());
        REQUIRE(svgPlan.plan->destPath.endsWith(QStringLiteral(".jpg")));
        req = validRequest(root.path());
        req.suggestedFileName = QStringLiteral("../../etc/praia.jpg");
        const auto traversal = MediaDownload::validate(req);
        if (traversal.plan.has_value()) {
            REQUIRE(traversal.plan->destPath.startsWith(root.path()));
            REQUIRE_FALSE(traversal.plan->destPath.contains(QStringLiteral("..")));
        }
        REQUIRE(MediaDownload::defaultMaxBytes(QStringLiteral("image")) <= MediaDownload::hardMaxBytes(QStringLiteral("image")));
        REQUIRE_FALSE(MediaDownload::isAllowedContentType(QStringLiteral("image"), QStringLiteral("text/html")));
    }
    SECTION("sniff and redirect rules")
    {
        const QByteArray jpeg = QByteArray::fromHex("ffd8ffe000104a4649460001");
        REQUIRE(MediaDownload::sniffFormat(jpeg) == QStringLiteral("jpeg"));
        REQUIRE(MediaDownload::sniffMatches(jpeg, QStringLiteral("image"), QStringLiteral("a.jpg")));
        REQUIRE_FALSE(MediaDownload::sniffMatches(QByteArrayLiteral("<html>"), QStringLiteral("image"), QStringLiteral("a.jpg")));
        REQUIRE(MediaDownload::shouldStripAuthHeaders(QUrl(QStringLiteral("https://a.example/x")),
                                                      QUrl(QStringLiteral("https://b.example/x"))));
        REQUIRE_FALSE(MediaDownload::shouldStripAuthHeaders(QUrl(QStringLiteral("https://a.example/x")),
                                                           QUrl(QStringLiteral("https://a.example/y"))));
        const auto plan = MediaDownload::validate(validRequest(root.path())).plan;
        REQUIRE(plan.has_value());
        REQUIRE_FALSE(MediaDownload::redirectError(*plan, plan->url, QUrl(QStringLiteral("http://images.pexels.com/a.jpg")), 1)
                          .isEmpty());
    }
}

TEST_CASE("Fase17 credits outputs", "[OnlineResources][Credits]")
{
    Credits::Entry required;
    required.provider = QStringLiteral("openverse");
    required.providerId = QStringLiteral("img-1");
    required.title = QStringLiteral("Farol");
    required.author = QStringLiteral("Beto");
    required.sourceUrl = QStringLiteral("https://example.com/farol");
    required.licenseName = QStringLiteral("CC BY 4.0");
    required.attribution = Credits::Attribution::Required;

    Credits::Entry cc0 = required;
    cc0.providerId = QStringLiteral("img-2");
    cc0.title = QStringLiteral("Textura");
    cc0.licenseName = QStringLiteral("CC0");
    cc0.attribution = Credits::Attribution::NotRequired;

    Credits::Entry unknown = required;
    unknown.providerId = QStringLiteral("img-3");
    unknown.title = QStringLiteral("Achado na busca");
    unknown.licenseName.clear();
    unknown.attribution = Credits::Attribution::Unknown;

    // Property round-trip (what survives save/load of the .kdenlive).
    const auto roundTrip = Credits::Entry::fromProperty(required.toProperty());
    REQUIRE(roundTrip.has_value());
    REQUIRE(roundTrip->providerId == required.providerId);
    REQUIRE(Credits::propertyName() == QStringLiteral("kdenlive:credit"));
    REQUIRE_FALSE(Credits::Entry::fromProperty(QStringLiteral("not json")).has_value());

    // Dedupe: same asset twice collapses to one line.
    REQUIRE(Credits::normalize({required, required}).size() == 1);

    const QVector<Credits::Entry> all{required, cc0, unknown};
    const QString description = Credits::descriptionText(all);
    REQUIRE(description.contains(QStringLiteral("Farol")));
    REQUIRE_FALSE(description.contains(QStringLiteral("Textura"))); // CC0 hidden by default
    REQUIRE(description.contains(QStringLiteral("Achado na busca"))); // unknown never dropped
    REQUIRE_FALSE(Credits::warnings(all).isEmpty());

    const QString file = Credits::creditsFileText(all, QStringLiteral("projeto"), QStringLiteral("2026-12-30T00:00:00Z"));
    REQUIRE(file.contains(QStringLiteral("Textura"))); // provenance lists everything

    const QVector<Credits::EndTitlePage> pages = Credits::endTitlePages(all);
    REQUIRE_FALSE(pages.isEmpty());
    for (const Credits::EndTitlePage &page : pages) {
        REQUIRE(page.text.size() <= 1800);
        REQUIRE_FALSE(page.text.contains(QStringLiteral("http"))); // no URLs on screen
        REQUIRE(page.suggestedSeconds >= 3);
        REQUIRE(page.suggestedSeconds <= 12);
    }

    // Empty in, empty out: no empty credits title/description.
    REQUIRE(Credits::descriptionText({}).isEmpty());
    REQUIRE(Credits::endTitlePages({}).isEmpty());
}
