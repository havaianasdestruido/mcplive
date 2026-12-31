/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/media_online_tools.h"

#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "onlineresources/licensepolicy.hpp"
#include "onlineresources/mediadownload.hpp"
#include "onlineresources/providerkeys.hpp"
#include "onlineresources/providersrepository.hpp"
#include "onlineresources/shutterstockprovider.hpp"
#include "onlineresources/yahooprovider.hpp"
#include "undohelper.hpp"

#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QObject>
#include <QCoreApplication>
#include <QPointer>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QUuid>

#include <memory>
#include <optional>
#include <utility>

namespace Mcp {
namespace {

// ---------------------------------------------------------------------------
// Small helpers (mirrors writetools_bin.cpp conventions)
// ---------------------------------------------------------------------------

ToolResult codedError(const QString &code, const QString &message, QJsonObject structured = {})
{
    structured.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, structured);
}

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject enumProp(const QString &description, const QStringList &values)
{
    QJsonObject prop = stringProp(description);
    QJsonArray allowed;
    for (const QString &value : values) {
        allowed.append(value);
    }
    prop.insert(QStringLiteral("enum"), allowed);
    return prop;
}

QJsonObject intProp(const QString &description, int minimum, int maximum)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("integer"));
    prop.insert(QStringLiteral("description"), description);
    prop.insert(QStringLiteral("minimum"), minimum);
    prop.insert(QStringLiteral("maximum"), maximum);
    return prop;
}

QJsonObject boolProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject annotations(bool readOnly, bool destructive)
{
    QJsonObject out;
    out.insert(QStringLiteral("readOnlyHint"), readOnly);
    out.insert(QStringLiteral("destructiveHint"), destructive);
    out.insert(QStringLiteral("openWorldHint"), true); // talks to provider APIs
    return out;
}

QString kindName(ProviderModel::SERVICETYPE type)
{
    switch (type) {
    case ProviderModel::VIDEO:
        return QStringLiteral("video");
    case ProviderModel::IMAGE:
        return QStringLiteral("image");
    case ProviderModel::AUDIO:
        return QStringLiteral("audio");
    default:
        return QString();
    }
}

// ---------------------------------------------------------------------------
// Search-result registry: the anti-forgery core. media_download only
// accepts a result_id minted here, never a URL or license from the
// client, so the a09 assessment and the a08 host allowlist always
// describe the asset that was actually searched.
// ---------------------------------------------------------------------------

struct SearchResult {
    ResourceItemInfo item;
    QString providerId;
    QString kind; // image|video|audio
    LicensePolicy::Assessment assessment;
    qint64 expiresAtMs = 0;
};

constexpr qint64 kResultTtlMs = 30 * 60 * 1000;
constexpr int kMaxResults = 500;

QMap<QString, SearchResult> &resultRegistry()
{
    static QMap<QString, SearchResult> registry;
    return registry;
}

void pruneResults()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    auto &registry = resultRegistry();
    for (auto it = registry.begin(); it != registry.end();) {
        if (it->expiresAtMs < now) {
            it = registry.erase(it);
        } else {
            ++it;
        }
    }
    while (registry.size() > kMaxResults) {
        registry.erase(registry.begin()); // oldest-ish; ids are uuids, bound is what matters
    }
}

LicensePolicy::Evidence evidenceFor(const ResourceItemInfo &item, const QString &providerId)
{
    LicensePolicy::Evidence evidence;
    evidence.providerId = providerId;
    evidence.licenseUrl = item.license;
    // Per-item CC evidence arrives as a deed URL (Openverse) and/or a
    // license name; ccSlugFrom() parses either, never guesses.
    evidence.licenseSlug = LicensePolicy::ccSlugFrom(item.license);
    if (evidence.licenseSlug.isEmpty()) {
        evidence.licenseSlug = LicensePolicy::ccSlugFrom(item.licenseName);
    }
    return evidence;
}

QString decisionName(LicensePolicy::Decision decision)
{
    switch (decision) {
    case LicensePolicy::Decision::Allow:
        return QStringLiteral("allow");
    case LicensePolicy::Decision::AllowWithConfirmation:
        return QStringLiteral("allow_with_confirmation");
    case LicensePolicy::Decision::Deny:
        return QStringLiteral("deny");
    }
    return QStringLiteral("deny");
}

QJsonObject assessmentJson(const LicensePolicy::Assessment &assessment)
{
    QJsonObject out;
    out.insert(QStringLiteral("decision"), decisionName(assessment.decision));
    out.insert(QStringLiteral("license"), assessment.licenseName);
    out.insert(QStringLiteral("license_url"), assessment.licenseUrl);
    out.insert(QStringLiteral("attribution"), assessment.attribution);
    out.insert(QStringLiteral("commercial_use"), assessment.commercialUse);
    out.insert(QStringLiteral("modification"), assessment.modification);
    QJsonArray warnings;
    for (const QString &warning : assessment.warnings) {
        warnings.append(warning);
    }
    out.insert(QStringLiteral("warnings"), warnings);
    if (!assessment.confirmationText.isEmpty()) {
        out.insert(QStringLiteral("confirmation_text"), assessment.confirmationText);
    }
    return out;
}

// Find the declarative provider model for providerId+kind. The
// repository owns the models (shared with the GUI); never delete.
ProviderModel *findProvider(const QString &providerId, const QString &kind, QStringList &availableKinds)
{
    ProviderModel *match = nullptr;
    for (const QPair<QString, QString> &entry : ProvidersRepository::get()->getAllProviers()) {
        ProviderModel *model = ProvidersRepository::get()->getProvider(entry.second).get();
        if (!model || model->providerId() != providerId) {
            continue;
        }
        const QString modelKind = kindName(model->type());
        if (!modelKind.isEmpty() && !availableKinds.contains(modelKind)) {
            availableKinds.append(modelKind);
        }
        if (kind.isEmpty() || modelKind == kind) {
            match = model;
        }
    }
    return match;
}

// ---------------------------------------------------------------------------
// media_search
// ---------------------------------------------------------------------------

ToolResult searchEngineRefusal(const QString &provider, const QString &kind, const QString &query)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("provider"), provider);
    if (provider == QLatin1String("yahoo")) {
        const YahooProvider::Kind yahooKind = kind == QLatin1String("video") ? YahooProvider::Kind::Video : YahooProvider::Kind::Image;
        structured.insert(QStringLiteral("manual_search_url"), YahooProvider::manualSearchUrl(yahooKind, query).toString());
        return codedError(QStringLiteral("provider_unavailable"),
                          QStringLiteral("Yahoo has no official search API (BOSS discontinued in 2016) and scraping its results is not "
                                         "supported. Open manual_search_url in your own browser, verify the license at the source page, "
                                         "download the file yourself and import it with bin_import."),
                          structured);
    }
    if (provider == QLatin1String("bing")) {
        return codedError(QStringLiteral("provider_unavailable"),
                          QStringLiteral("Bing Search APIs were retired in 2025 and Microsoft Web IQ is a paid discovery API whose terms "
                                         "forbid using result media in output; it licenses nothing. Search Pexels, Pixabay, Openverse or "
                                         "Shutterstock instead, or verify a license at a source page and import the file with bin_import."),
                          structured);
    }
    return codedError(QStringLiteral("provider_unavailable"),
                      QStringLiteral("Google Custom Search closed to new clients and shuts down 2027-01-01, there is no video searchType, "
                                     "and scraping Google results is prohibited. Search Pexels, Pixabay, Openverse or Shutterstock "
                                     "instead, or verify a license at a source page and import the file with bin_import."),
                      structured);
}

ToolResult mediaSearchTool(const QJsonObject &args)
{
    const QString provider = args.value(QStringLiteral("provider")).toString().trimmed().toLower();
    const QString kind = args.value(QStringLiteral("kind")).toString().trimmed().toLower();
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    const int page = qBound(1, args.value(QStringLiteral("page")).toInt(1), 1000);
    if (query.isEmpty()) {
        return codedError(QStringLiteral("invalid_argument"), QStringLiteral("media_search needs a non-empty \"query\"."));
    }
    if (query.size() > 500) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("media_search \"query\" is %1 characters; keep it under 500 (a few search words, not a document).")
                              .arg(query.size()));
    }
    if (provider == QLatin1String("google") || provider == QLatin1String("bing") || provider == QLatin1String("yahoo")) {
        return searchEngineRefusal(provider, kind, query);
    }

    QStringList availableKinds;
    ProviderModel *model = findProvider(provider, kind, availableKinds);
    if (availableKinds.isEmpty()) {
        return codedError(QStringLiteral("provider_unavailable"),
                          QStringLiteral("Provider \"%1\" is not installed. Use pexels, pixabay, openverse or shutterstock.").arg(provider));
    }
    if (kind.isEmpty() && availableKinds.size() > 1) {
        QJsonObject structured;
        QJsonArray kinds;
        for (const QString &available : availableKinds) {
            kinds.append(available);
        }
        structured.insert(QStringLiteral("available_kinds"), kinds);
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Provider \"%1\" offers several kinds; repeat media_search with \"kind\" set to one of "
                                         "available_kinds.")
                              .arg(provider),
                          structured);
    }
    if (!model) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Provider \"%1\" has no \"%2\" search (available: %3). Openverse has no video; use pexels, "
                                         "pixabay or shutterstock for clips.")
                              .arg(provider, kind, availableKinds.join(QStringLiteral(", "))));
    }
    const QString effectiveKind = kindName(model->type());

    // ProviderModel search is async (signal). Wait with a bounded
    // local event loop, like bin_import's clip-loading wait. The
    // model is shared with the GUI: a simultaneous GUI search on the
    // same provider can interleave signals; results are still
    // provider-true, and the registry binds whatever arrived.
    QList<ResourceItemInfo> items;
    int pageCount = 0;
    QString searchError;
    bool finished = false;
    QEventLoop loop;
    const QMetaObject::Connection doneConn = QObject::connect(model, &ProviderModel::searchDone, &loop,
                                                     [&](QList<ResourceItemInfo> &list, int pages) {
                                                         items = list;
                                                         pageCount = pages;
                                                         finished = true;
                                                         loop.quit();
                                                     });
    const QMetaObject::Connection errorConn = QObject::connect(model, &ProviderModel::searchError, &loop, [&](const QString &message) {
        searchError = message;
        finished = true;
        loop.quit();
    });
    QTimer::singleShot(30000, &loop, &QEventLoop::quit);
    model->slotStartSearch(query, page);
    if (!finished) {
        loop.exec();
    }
    QObject::disconnect(doneConn);
    QObject::disconnect(errorConn);
    if (!finished) {
        return codedError(QStringLiteral("provider_timeout"),
                          QStringLiteral("%1 did not answer within 30 s. Retry the search; nothing was downloaded.").arg(model->name()));
    }
    if (!searchError.isEmpty()) {
        // ProviderModel messages are secret-free by construction
        // (missing/rejected key, rate limit); request URLs are
        // never included because some providers key via query.
        return codedError(QStringLiteral("provider_error"), searchError);
    }

    pruneResults();
    QJsonArray results;
    if (items.size() > 100) {
        items = items.mid(0, 100); // provider page is untrusted size
    }
    for (const ResourceItemInfo &item : items) {
        SearchResult stored;
        stored.item = item;
        stored.providerId = provider;
        stored.kind = effectiveKind;
        stored.assessment = LicensePolicy::assess(evidenceFor(item, provider));
        stored.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + kResultTtlMs;
        const QString resultId = QStringLiteral("media:") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        resultRegistry().insert(resultId, stored);

        QJsonObject out;
        out.insert(QStringLiteral("result_id"), resultId);
        out.insert(QStringLiteral("provider"), provider);
        out.insert(QStringLiteral("provider_asset_id"), item.id);
        out.insert(QStringLiteral("kind"), effectiveKind);
        out.insert(QStringLiteral("title"), item.name);
        out.insert(QStringLiteral("description"), item.description);
        out.insert(QStringLiteral("author"), item.author);
        out.insert(QStringLiteral("author_url"), item.authorUrl);
        out.insert(QStringLiteral("source_url"), item.infoUrl);
        out.insert(QStringLiteral("thumbnail_url"), item.imageUrl);
        out.insert(QStringLiteral("preview_url"), item.previewUrl);
        out.insert(QStringLiteral("width"), item.width);
        out.insert(QStringLiteral("height"), item.height);
        out.insert(QStringLiteral("duration_seconds"), item.duration);
        out.insert(QStringLiteral("license_assessment"), assessmentJson(stored.assessment));
        QJsonArray variants;
        for (int i = 0; i < item.downloadLabels.size(); ++i) {
            QJsonObject variant;
            variant.insert(QStringLiteral("variant_index"), i);
            variant.insert(QStringLiteral("label"), item.downloadLabels.at(i));
            variants.append(variant);
        }
        out.insert(QStringLiteral("variants"), variants);
        out.insert(QStringLiteral("downloadable"), stored.assessment.decision != LicensePolicy::Decision::Deny || provider == QLatin1String("shutterstock"));
        results.append(out);
    }

    pruneResults();
    QJsonObject result;
    result.insert(QStringLiteral("provider"), provider);
    result.insert(QStringLiteral("provider_name"), model->name());
    result.insert(QStringLiteral("kind"), effectiveKind);
    result.insert(QStringLiteral("query"), query);
    result.insert(QStringLiteral("page"), page);
    result.insert(QStringLiteral("page_count"), pageCount);
    result.insert(QStringLiteral("results"), results);
    result.insert(QStringLiteral("result_count"), int(results.size()));
    result.insert(QStringLiteral("result_ttl_seconds"), int(kResultTtlMs / 1000));
    result.insert(QStringLiteral("hint"),
                  QStringLiteral("Pass a result_id to media_download with a dest_dir inside the allowed roots. Deny items cannot be "
                                 "downloaded; shutterstock items license against your own subscription first (confirmation required)."));
    return ToolResult::ok(result);
}

// ---------------------------------------------------------------------------
// media_download
// ---------------------------------------------------------------------------

struct DownloadContext {
    QString jobId;
    QJsonObject args; // original call, for audit/import mutation
    SearchResult stored;
    QJsonObject credit;
    std::unique_ptr<MediaDownload::Downloader> downloader;
    std::unique_ptr<QNetworkAccessManager> licenseManager;
    bool terminal = false;
    bool cancelled = false; // jobs-cancel, incl. during Shutterstock licensing
    QPointer<QNetworkReply> licenseReply;
};

QMap<QString, std::shared_ptr<DownloadContext>> &downloadContexts()
{
    static QMap<QString, std::shared_ptr<DownloadContext>> contexts;
    return contexts;
}

void finishContext(const std::shared_ptr<DownloadContext> &ctx)
{
    ctx->terminal = true;
    downloadContexts().remove(ctx->jobId);
}

// Import the downloaded file and stamp the a16 credit. Runs as its
// own undo step through runMutation so permission/revision/audit
// gates apply exactly like bin_import.
QJsonObject importDownloaded(const std::shared_ptr<DownloadContext> &ctx, const QString &filePath)
{
    QJsonObject out;
    out.insert(QStringLiteral("file_path"), filePath);
    out.insert(QStringLiteral("credit"), ctx->credit);
    if (!pCore || !pCore->currentDoc()) {
        out.insert(QStringLiteral("imported"), false);
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("No project is open, so the file was downloaded but not imported. Open a project and bin_import "
                                  "file_path; the credit record above is what media_download would have stamped."));
        return out;
    }
    QJsonObject mutationArgs;
    mutationArgs.insert(QStringLiteral("result_id"), ctx->args.value(QStringLiteral("result_id")));
    mutationArgs.insert(QStringLiteral("dest_dir"), ctx->args.value(QStringLiteral("dest_dir")));
    const QJsonObject credit = ctx->credit;
    ToolResult imported = runMutation(QStringLiteral("media_download import"), mutationArgs, [filePath, credit](bool dryRun) -> ToolResult {
        auto model = pCore->projectItemModel();
        QString binId;
        const QStringList existing = model->getClipByUrl(QFileInfo(filePath));
        if (!existing.isEmpty()) {
            binId = existing.first();
        } else {
            if (dryRun) {
                return ToolResult::ok(QJsonObject{{QStringLiteral("file_path"), filePath}});
            }
            Fun undo = []() { return true; };
            Fun redo = []() { return true; };
            binId = ClipCreator::createClipFromFile(filePath, QStringLiteral("-1"), model, undo, redo);
            if (binId.isEmpty() || binId == QLatin1String("-1")) {
                return codedError(QStringLiteral("import_failed"),
                                  QStringLiteral("Downloaded file could not be imported into the bin (unsupported media?). The file "
                                                 "remains at file_path."));
            }
            pCore->pushUndo(undo, redo, QStringLiteral("Import online media"));
        }
        if (auto clip = model->getClipByBinID(binId)) {
            clip->setProducerProperty(QStringLiteral("kdenlive:credit"),
                                      QString::fromUtf8(QJsonDocument(credit).toJson(QJsonDocument::Compact)));
        }
        QJsonObject result;
        result.insert(QStringLiteral("bin_id"), binId);
        result.insert(QStringLiteral("file_path"), filePath);
        result.insert(QStringLiteral("credit"), credit);
        return ToolResult::ok(result);
    });
    if (imported.isError) {
        out.insert(QStringLiteral("imported"), false);
        out.insert(QStringLiteral("import_error"), imported.errorText);
        return out;
    }
    out = imported.structured;
    out.insert(QStringLiteral("imported"), true);
    return out;
}

void startDownloader(const std::shared_ptr<DownloadContext> &ctx, const MediaDownload::Plan &plan,
                     const QMap<QString, QString> &headers = {})
{
    if (ctx->cancelled) {
        // Cancelled while licensing: never start the transfer (the
        // license may already be consumed; importing anyway would
        // also resurrect a job the user explicitly stopped).
        finishContext(ctx);
        return;
    }
    ctx->downloader = std::make_unique<MediaDownload::Downloader>();
    MediaDownload::Downloader *downloader = ctx->downloader.get();
    QObject::connect(downloader, &MediaDownload::Downloader::progress, downloader, [ctx](qint64 received, qint64 total) {
        const double fraction = total > 0 ? double(received) / double(total) : 0.0;
        JobRegistry::instance().updateProgress(ctx->jobId, fraction,
                                               total > 0 ? QStringLiteral("Downloading %1 of %2 bytes").arg(received).arg(total)
                                                         : QStringLiteral("Downloading %1 bytes").arg(received));
    });
    QObject::connect(downloader, &MediaDownload::Downloader::finished, downloader,
            [ctx](const QString &filePath, const QJsonObject &credit) {
                if (ctx->cancelled) { // never import after cancel
                    finishContext(ctx);
                    return;
                }
                ctx->credit = credit;
                QJsonObject result = importDownloaded(ctx, filePath);
                JobRegistry::instance().complete(ctx->jobId, result,
                                                 result.value(QStringLiteral("imported")).toBool()
                                                     ? QStringLiteral("Downloaded and imported into the bin with credit stamped")
                                                     : QStringLiteral("Downloaded (not imported; see result)"));
                finishContext(ctx);
            });
    QObject::connect(downloader, &MediaDownload::Downloader::failed, downloader, [ctx](const QString &error) {
        JobRegistry::instance().fail(ctx->jobId, error);
        finishContext(ctx);
    });
    JobRegistry::instance().markRunning(ctx->jobId, QStringLiteral("Downloading from %1").arg(ctx->stored.providerId));
    if (!downloader->start(plan, headers)) {
        JobRegistry::instance().fail(ctx->jobId, QStringLiteral("Download could not be started (partial file not writable?)."));
        finishContext(ctx);
    }
}

MediaDownload::Request baseRequest(const SearchResult &stored, const QJsonObject &args, const QJsonObject &credit,
                                   LicensePolicy::Assessment assessment, bool confirmed)
{
    MediaDownload::Request request;
    request.providerId = stored.providerId;
    request.kind = stored.kind;
    request.destDir = args.value(QStringLiteral("dest_dir")).toString();
    request.suggestedFileName = args.value(QStringLiteral("file_name")).toString();
    if (request.suggestedFileName.isEmpty()) {
        request.suggestedFileName = stored.providerId + QLatin1Char('-') + stored.item.id;
    }
    // pathAllowed(dest_dir, write) in checkPermission is the real
    // roots gate; validate() re-checks canonical containment, with
    // the (already allowed) destination as its root so a symlinked
    // dest_dir escaping the roots is still refused there.
    request.allowedRoots = {request.destDir};
    request.license = LicensePolicy::toDownloadLicenseState(assessment, confirmed);
    request.credit = credit;
    if (stored.providerId == QLatin1String("pexels")) {
        request.allowedHosts = {QStringLiteral("images.pexels.com"), QStringLiteral("videos.pexels.com")};
    } else if (stored.providerId == QLatin1String("pixabay")) {
        request.allowedHosts = {QStringLiteral("cdn.pixabay.com"), QStringLiteral("pixabay.com")};
    } else if (stored.providerId == QLatin1String("openverse")) {
        request.hostPolicy = MediaDownload::HostPolicy::AnyPublicHttps; // source-host files, SSRF-guarded in a08
    }
    return request;
}

// Shutterstock: license on the user's subscription, then download.
// Both POSTs carry the user's OAuth token from ProviderKeys; the
// token is never logged or returned.
void startShutterstockLicense(const std::shared_ptr<DownloadContext> &ctx, const QString &subscriptionId, const QString &size,
                              const QString &licenseType)
{
    QStringList kinds;
    ProviderModel *model = findProvider(QStringLiteral("shutterstock"), ctx->stored.kind, kinds);
    const QString token = model ? ProviderKeys::resolve(model->byokSpec()) : QString();
    if (token.isEmpty()) {
        JobRegistry::instance().fail(ctx->jobId,
                                     QStringLiteral("Shutterstock token is not configured. Set MCPLIVE_SHUTTERSTOCK_TOKEN or store the "
                                                    "token in the GUI; no built-in token exists."));
        finishContext(ctx);
        return;
    }
    const auto licenseRequest = ShutterstockProvider::buildLicenseRequest(ctx->stored.kind, ctx->stored.item.id, subscriptionId, size);
    if (!licenseRequest) {
        JobRegistry::instance().fail(ctx->jobId, QStringLiteral("Shutterstock licensing needs a subscription id and a size."));
        finishContext(ctx);
        return;
    }
    ctx->licenseManager = std::make_unique<QNetworkAccessManager>();
    QNetworkAccessManager *manager = ctx->licenseManager.get();
    JobRegistry::instance().markRunning(ctx->jobId, QStringLiteral("Licensing on your Shutterstock subscription"));

    auto postJson = [manager, token](const QUrl &url, const QJsonObject &body) {
        QNetworkRequest request(url);
        QSslConfiguration ssl = QSslConfiguration::defaultConfiguration();
        ssl.setPeerVerifyMode(QSslSocket::VerifyPeer); // a13: token only over verified TLS
        request.setSslConfiguration(ssl);
        request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        request.setRawHeader("Authorization", QStringLiteral("Bearer %1").arg(token).toUtf8());
        // sec-b1: the API host is fixed; a redirect must never carry the
        // bearer token to another host (Qt default policy was implicit),
        // and a stalled/oversized JSON reply must not hang or OOM the job.
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        request.setTransferTimeout(30 * 1000);
        QNetworkReply *reply = manager->post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
        QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply]() {
            if (reply->bytesAvailable() > 1024 * 1024) {
                reply->abort();
            }
        });
        return reply;
    };

    QNetworkReply *licenseReply = postJson(licenseRequest->url, licenseRequest->body);
    ctx->licenseReply = licenseReply;
    QTimer::singleShot(60000, licenseReply, [licenseReply]() { licenseReply->abort(); });
    QObject::connect(licenseReply, &QNetworkReply::finished, manager, [ctx, licenseReply, postJson, licenseType]() {
        const QByteArray data = licenseReply->readAll().left(1048576);
        const int status = licenseReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QNetworkReply::NetworkError replyError = licenseReply->error();
        licenseReply->deleteLater();
        if (ctx->cancelled) {
            // The user cancelled while licensing. If the POST landed,
            // the subscription may already be consumed -- say so in
            // the job result instead of downloading/importing anyway.
            JobRegistry::instance().fail(ctx->jobId,
                                         QStringLiteral("Cancelled while licensing on Shutterstock. If the license request reached "
                                                        "Shutterstock, the subscription may already have been consumed; check your "
                                                        "Shutterstock account. Nothing was downloaded or imported."));
            finishContext(ctx); // do not proceed to download/import after cancel
            return;
        }
        const auto licensed = ShutterstockProvider::parseLicenseResponse(data);
        if (replyError != QNetworkReply::NoError || !licensed) {
            JobRegistry::instance().fail(ctx->jobId,
                                         QStringLiteral("Shutterstock licensing failed (HTTP %1). Nothing was downloaded; check your "
                                                        "subscription id, size and token.")
                                             .arg(status));
            finishContext(ctx);
            return;
        }
        auto beginDownload = [ctx, licensed, licenseType](const QUrl &downloadUrl) {
            if (!ShutterstockProvider::canDownload(ShutterstockProvider::LicenseState::Licensed, downloadUrl)) {
                JobRegistry::instance().fail(ctx->jobId,
                                             QStringLiteral("Shutterstock returned a download URL that failed the licensed-host check; "
                                                            "refusing to fetch it."));
                finishContext(ctx);
                return;
            }
            LicensePolicy::Evidence evidence;
            evidence.providerId = QStringLiteral("shutterstock");
            evidence.licensedPaid = true;
            evidence.licenseType = licenseType;
            const LicensePolicy::Assessment assessment = LicensePolicy::assess(evidence);
            QJsonObject credit = ShutterstockProvider::creditJson(ctx->stored.item, ctx->stored.kind, licensed->licenseId);
            credit.insert(QStringLiteral("license"), assessment.licenseName);
            credit.insert(QStringLiteral("attribution"), assessment.attribution);
            MediaDownload::Request request = baseRequest(ctx->stored, ctx->args, credit, assessment, true);
            request.url = downloadUrl;
            request.allowedHosts = {downloadUrl.host()}; // exact licensed host, already canDownload()-checked
            const MediaDownload::Validation validation = MediaDownload::validate(request);
            if (!validation.plan) {
                JobRegistry::instance().fail(ctx->jobId, validation.error);
                finishContext(ctx);
                return;
            }
            ctx->credit = credit;
            startDownloader(ctx, *validation.plan);
        };
        if (!licensed->downloadUrl.isEmpty()) {
            beginDownload(licensed->downloadUrl);
            return;
        }
        const auto downloadsUrl = ShutterstockProvider::buildDownloadRequestUrl(ctx->stored.kind, licensed->licenseId);
        if (!downloadsUrl) {
            JobRegistry::instance().fail(ctx->jobId, QStringLiteral("Shutterstock license response carried no license id."));
            finishContext(ctx);
            return;
        }
        QNetworkReply *downloadReply = postJson(*downloadsUrl, QJsonObject());
        ctx->licenseReply = downloadReply;
        QTimer::singleShot(60000, downloadReply, [downloadReply]() { downloadReply->abort(); });
        QObject::connect(downloadReply, &QNetworkReply::finished, downloadReply, [ctx, downloadReply, beginDownload]() {
            const QByteArray downloadData = downloadReply->readAll().left(1048576);
            const int downloadStatus = downloadReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QNetworkReply::NetworkError downloadError = downloadReply->error();
            downloadReply->deleteLater();
            if (ctx->cancelled) {
                JobRegistry::instance().fail(ctx->jobId,
                                             QStringLiteral("Cancelled after licensing on Shutterstock; the license may already be consumed. "
                                                            "Nothing was downloaded or imported."));
                finishContext(ctx);
                return;
            }
            const auto withUrl = ShutterstockProvider::parseLicenseResponse(downloadData);
            if (downloadError != QNetworkReply::NoError || !withUrl || withUrl->downloadUrl.isEmpty()) {
                JobRegistry::instance().fail(ctx->jobId,
                                             QStringLiteral("Shutterstock licensed the asset but issued no download URL (HTTP %1). "
                                                            "Check the license in your Shutterstock account before retrying, so you "
                                                            "do not license twice.")
                                                 .arg(downloadStatus));
                finishContext(ctx);
                return;
            }
            beginDownload(withUrl->downloadUrl);
        });
    });
}

ToolResult mediaDownloadTool(const QJsonObject &args)
{
    // Permission gate first (read-only mode, dest_dir inside write
    // roots). Confirmation for unknown/paid licenses is our own
    // bound-token flow below, not the destructive classifier:
    // an Allow download must not need confirmation.
    ToolResult permissionError;
    if (!checkPermission(QStringLiteral("media_download"), args, permissionError)) {
        auditLog(QStringLiteral("media_download"), args, false);
        return permissionError;
    }
    pruneResults();
    const QString resultId = args.value(QStringLiteral("result_id")).toString().trimmed();
    const auto found = resultRegistry().constFind(resultId);
    if (found == resultRegistry().constEnd()) {
        return codedError(QStringLiteral("stale_id"),
                          QStringLiteral("No search result \"%1\" exists (result ids expire after 30 minutes and die with the server). "
                                         "Run media_search again and use a fresh result_id.")
                              .arg(resultId));
    }
    const SearchResult stored = found.value();
    const QString destDir = args.value(QStringLiteral("dest_dir")).toString().trimmed();
    if (destDir.isEmpty() || !QFileInfo(destDir).isDir()) {
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("media_download needs \"dest_dir\": an existing directory inside the write allowed roots "
                                         "(MCPLIVE_MCP_ROOTS). Create it first or pick another."));
    }
    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool(false);
    const bool isShutterstock = stored.providerId == QLatin1String("shutterstock");
    if (isShutterstock && !dryRun
        && (args.value(QStringLiteral("shutterstock_subscription_id")).toString().trimmed().isEmpty()
            || args.value(QStringLiteral("shutterstock_size")).toString().trimmed().isEmpty())) {
        // Before any confirm token is minted/consumed: a malformed
        // call must not burn the user's confirmation.
        return codedError(QStringLiteral("invalid_argument"),
                          QStringLiteral("Shutterstock download needs \"shutterstock_subscription_id\" (your API subscription) and "
                                         "\"shutterstock_size\" (the API size token, e.g. \"huge\" or \"hd\"). Nothing was licensed."));
    }

    // Confirmation gate: AllowWithConfirmation always; Shutterstock
    // always (licensing consumes the user's subscription, even when
    // the eventual license type would assess Allow). Deny (except
    // not-yet-licensed Shutterstock) never downloads.
    QString confirmationText = stored.assessment.confirmationText;
    if (isShutterstock) {
        confirmationText = QStringLiteral("License Shutterstock %1 \"%2\" (asset %3) against your own Shutterstock API subscription "
                                          "at size \"%4\"? This consumes your subscription and cannot be undone by mcplive.")
                               .arg(stored.kind, stored.item.name, stored.item.id,
                                    args.value(QStringLiteral("shutterstock_size")).toString());
    }
    const bool needsConfirmation = isShutterstock || stored.assessment.decision == LicensePolicy::Decision::AllowWithConfirmation;
    bool confirmed = false;
    if (!isShutterstock && stored.assessment.decision == LicensePolicy::Decision::Deny) {
        QJsonObject structured;
        structured.insert(QStringLiteral("license_assessment"), assessmentJson(stored.assessment));
        return codedError(QStringLiteral("license_denied"),
                          QStringLiteral("License policy refuses this download: %1")
                              .arg(stored.assessment.warnings.value(0, QStringLiteral("no usable license"))),
                          structured);
    }
    if (needsConfirmation && !dryRun) {
        const QString presented = args.value(QStringLiteral("confirm_token")).toString();
        if (presented.isEmpty()) {
            QJsonObject summary;
            summary.insert(QStringLiteral("provider"), stored.providerId);
            summary.insert(QStringLiteral("title"), stored.item.name);
            summary.insert(QStringLiteral("source_url"), stored.item.infoUrl);
            summary.insert(QStringLiteral("dest_dir"), destDir);
            summary.insert(QStringLiteral("confirmation_text"), confirmationText);
            summary.insert(QStringLiteral("license_assessment"), assessmentJson(stored.assessment));
            QJsonObject structured;
            structured.insert(QStringLiteral("confirmation_required"), true);
            structured.insert(QStringLiteral("confirm_token"), issueBoundConfirmToken(QStringLiteral("media_download"), args, summary));
            structured.insert(QStringLiteral("summary"), summary);
            return codedError(QStringLiteral("confirmation_required"),
                              QStringLiteral("Confirmation required. Show summary.confirmation_text to the user verbatim, then repeat "
                                             "the identical call with confirm_token set to the issued token (single-use; changing any "
                                             "argument invalidates it). Nothing was downloaded or licensed."),
                              structured);
        }
        QString reason;
        if (!consumeBoundConfirmToken(presented, QStringLiteral("media_download"), args, reason)) {
            return codedError(QStringLiteral("confirmation_required"),
                              QStringLiteral("Confirmation token rejected (%1). Call media_download again without confirm_token to get "
                                             "a fresh token and summary.")
                                  .arg(reason));
        }
        confirmed = true;
    }

    // Resolve the exact file URL server-side from the stored result.
    QUrl downloadUrl;
    if (!isShutterstock) {
        const int variantIndex = args.value(QStringLiteral("variant_index")).toInt(0);
        if (!stored.item.downloadUrls.isEmpty()) {
            if (variantIndex < 0 || variantIndex >= stored.item.downloadUrls.size()) {
                return codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("variant_index %1 is out of range; this result has %2 variant(s) listed by media_search.")
                                      .arg(variantIndex)
                                      .arg(stored.item.downloadUrls.size()));
            }
            downloadUrl = QUrl(stored.item.downloadUrls.at(variantIndex));
        } else {
            if (variantIndex != 0) {
                return codedError(QStringLiteral("invalid_argument"),
                                  QStringLiteral("variant_index %1 is out of range; this result has a single downloadable variant (index 0).")
                                      .arg(variantIndex));
            }
            downloadUrl = QUrl(stored.item.downloadUrl);
        }
        if (downloadUrl.isEmpty()) {
            return codedError(QStringLiteral("provider_error"),
                              QStringLiteral("This search result carries no downloadable file URL (preview only). Pick another result."));
        }
    }

    const std::optional<QJsonObject> credit =
        isShutterstock ? std::optional<QJsonObject>(ShutterstockProvider::creditJson(stored.item, stored.kind, QString()))
                       : LicensePolicy::creditJson(stored.assessment, stored.providerId, stored.item.id, stored.item.name, stored.item.author,
                                                   stored.item.authorUrl, stored.item.infoUrl, stored.kind);
    if (!credit) {
        return codedError(QStringLiteral("license_denied"),
                          QStringLiteral("No credit record can be stamped for this asset (denied license or missing source page), so "
                                         "the download is refused."));
    }

    if (dryRun) {
        QJsonObject plan;
        plan.insert(QStringLiteral("dry_run"), true);
        plan.insert(QStringLiteral("provider"), stored.providerId);
        plan.insert(QStringLiteral("kind"), stored.kind);
        plan.insert(QStringLiteral("title"), stored.item.name);
        plan.insert(QStringLiteral("dest_dir"), destDir);
        plan.insert(QStringLiteral("license_assessment"), assessmentJson(stored.assessment));
        plan.insert(QStringLiteral("confirmation_required"), needsConfirmation);
        if (needsConfirmation) {
            plan.insert(QStringLiteral("confirmation_text"), confirmationText);
        }
        plan.insert(QStringLiteral("credit"), *credit);
        if (!isShutterstock) {
            MediaDownload::Request request = baseRequest(stored, args, *credit, stored.assessment, needsConfirmation);
            request.url = downloadUrl;
            const MediaDownload::Validation validation = MediaDownload::validate(request);
            if (!validation.plan) {
                return codedError(QStringLiteral("download_refused"), validation.error, plan);
            }
            plan.insert(QStringLiteral("dest_path"), validation.plan->destPath);
            plan.insert(QStringLiteral("max_bytes"), validation.plan->maxBytes);
        } else {
            plan.insert(QStringLiteral("hint"), QStringLiteral("Shutterstock dry run stops before licensing: no subscription is consumed."));
        }
        return ToolResult::ok(plan);
    }

    auto ctx = std::make_shared<DownloadContext>();
    ctx->args = args;
    ctx->stored = stored;
    ctx->credit = *credit;
    QJsonObject detail;
    detail.insert(QStringLiteral("provider"), stored.providerId);
    detail.insert(QStringLiteral("kind"), stored.kind);
    detail.insert(QStringLiteral("title"), stored.item.name);
    detail.insert(QStringLiteral("source_url"), stored.item.infoUrl);
    detail.insert(QStringLiteral("dest_dir"), destDir);
    std::weak_ptr<DownloadContext> weak = ctx;
    ctx->jobId = JobRegistry::instance().create(QStringLiteral("media_download"), detail, [weak]() {
        // Capture the context weakly (never a raw Downloader*): the
        // queued call may run after finishContext destroyed it.
        if (auto locked = weak.lock()) {
            QMetaObject::invokeMethod(QCoreApplication::instance(), [weak]() {
                if (auto ctx = weak.lock()) {
                    ctx->cancelled = true;
                    if (ctx->licenseReply) {
                        ctx->licenseReply->abort();
                    }
                    if (ctx->downloader) {
                        ctx->downloader->cancel();
                    }
                }
            }, Qt::QueuedConnection);
        }
    });
    downloadContexts().insert(ctx->jobId, ctx);
    auditLog(QStringLiteral("media_download"), args, true);

    if (isShutterstock) {
        const QString subscriptionId = args.value(QStringLiteral("shutterstock_subscription_id")).toString().trimmed();
        const QString size = args.value(QStringLiteral("shutterstock_size")).toString().trimmed();
        if (subscriptionId.isEmpty() || size.isEmpty()) {
            finishContext(ctx);
            JobRegistry::instance().fail(ctx->jobId, QStringLiteral("missing subscription/size"));
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Shutterstock download needs \"shutterstock_subscription_id\" (your API subscription) and "
                                             "\"shutterstock_size\" (the API size token, e.g. \"huge\" or \"hd\"). Nothing was licensed."));
        }
        startShutterstockLicense(ctx, subscriptionId, size, args.value(QStringLiteral("license_type")).toString().trimmed().toLower());
    } else {
        MediaDownload::Request request = baseRequest(stored, args, *credit, stored.assessment, confirmed);
        request.url = downloadUrl;
        const MediaDownload::Validation validation = MediaDownload::validate(request);
        if (!validation.plan) {
            finishContext(ctx);
            JobRegistry::instance().fail(ctx->jobId, validation.error);
            return codedError(QStringLiteral("download_refused"), validation.error);
        }
        startDownloader(ctx, *validation.plan);
    }

    QJsonObject result;
    result.insert(QStringLiteral("job_id"), ctx->jobId);
    result.insert(QStringLiteral("provider"), stored.providerId);
    result.insert(QStringLiteral("kind"), stored.kind);
    result.insert(QStringLiteral("title"), stored.item.name);
    result.insert(QStringLiteral("license_assessment"), assessmentJson(stored.assessment));
    result.insert(QStringLiteral("hint"),
                  QStringLiteral("Poll jobs action \"status\" with job_id for progress; the finished result carries file_path, the "
                                 "imported bin_id and the stamped kdenlive:credit record. jobs action \"cancel\" stops the download "
                                 "(a Shutterstock license already consumed is not refunded)."));
    return ToolResult::ok(result);
}

} // namespace

void registerOnlineMediaTools(ToolRegistry &registry)
{
    {
        ToolDef def;
        def.name = QStringLiteral("media_search");
        def.title = QStringLiteral("Search stock/open media online");
        def.description = QStringLiteral(
            "Search one official provider API with the user's own BYOK key: pexels (image|video), pixabay (image|video), openverse "
            "(image|audio, per-item CC license, no video), shutterstock (image|video, watermarked previews until licensed). Returns "
            "thumbnail, source page, author and the license assessment per item, plus an opaque result_id for media_download; "
            "downloadable URLs are never returned. google/bing/yahoo are refused (no official stock API; a search result licenses "
            "nothing), yahoo returns a manual browser URL. Missing BYOK key fails with setup instructions; keys are never tool arguments.");
        QJsonObject properties;
        properties.insert(QStringLiteral("provider"),
                          enumProp(QStringLiteral("Provider to search."),
                                   {QStringLiteral("pexels"), QStringLiteral("pixabay"), QStringLiteral("openverse"),
                                    QStringLiteral("shutterstock"), QStringLiteral("google"), QStringLiteral("bing"),
                                    QStringLiteral("yahoo")}));
        properties.insert(QStringLiteral("kind"),
                          enumProp(QStringLiteral("Media kind; required when the provider offers several."),
                                   {QStringLiteral("image"), QStringLiteral("video"), QStringLiteral("audio")}));
        properties.insert(QStringLiteral("query"), stringProp(QStringLiteral("Search text, as the user would type it.")));
        properties.insert(QStringLiteral("page"), intProp(QStringLiteral("Result page, 1-based (default 1)."), 1, 1000));
        QJsonObject schema;
        schema.insert(QStringLiteral("type"), QStringLiteral("object"));
        schema.insert(QStringLiteral("properties"), properties);
        schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("provider"), QStringLiteral("query")});
        schema.insert(QStringLiteral("additionalProperties"), false);
        def.inputSchema = schema;
        def.annotations = annotations(true, false);
        def.handler = [](const QJsonObject &args) { return mediaSearchTool(args); };
        registry.addTool(std::move(def));
    }
    {
        ToolDef def;
        def.name = QStringLiteral("media_download");
        def.title = QStringLiteral("Download a searched media asset into the bin");
        def.description = QStringLiteral(
            "Download one media_search result (result_id, expires in 30 min) into dest_dir inside the write allowed roots, as a jobs "
            "job with progress/cancel, then import it into the bin stamping the kdenlive:credit record. License policy: deny is "
            "refused, unknown/non-commercial needs the confirm_token flow showing the confirmation text verbatim, shutterstock licenses "
            "against your own subscription first (always confirmed, needs shutterstock_subscription_id + shutterstock_size). "
            "variant_index picks among the variants media_search listed. dry_run validates and plans without downloading or licensing. "
            "Arbitrary URLs are not accepted; the file URL comes from the stored search result.");
        QJsonObject properties;
        properties.insert(QStringLiteral("result_id"), stringProp(QStringLiteral("Opaque id from media_search (\"media:<uuid>\").")));
        properties.insert(QStringLiteral("dest_dir"),
                          stringProp(QStringLiteral("Existing directory inside the write allowed roots (MCPLIVE_MCP_ROOTS) to download into.")));
        properties.insert(QStringLiteral("variant_index"), intProp(QStringLiteral("Variant index from media_search (default 0)."), 0, 100));
        properties.insert(QStringLiteral("file_name"),
                          stringProp(QStringLiteral("Optional file name; sanitized, extension must fit the kind, never overwrites.")));
        properties.insert(QStringLiteral("shutterstock_subscription_id"),
                          stringProp(QStringLiteral("Shutterstock only: your API subscription id to license against.")));
        properties.insert(QStringLiteral("shutterstock_size"),
                          stringProp(QStringLiteral("Shutterstock only: API size token to license (e.g. \"huge\", \"hd\").")));
        properties.insert(QStringLiteral("license_type"),
                          enumProp(QStringLiteral("Shutterstock only: license type you are buying, recorded in the credit."),
                                   {QStringLiteral("standard"), QStringLiteral("editorial")}));
        def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("result_id"), QStringLiteral("dest_dir")});
        def.annotations = annotations(false, false);
        def.handler = [](const QJsonObject &args) { return mediaDownloadTool(args); };
        registry.addTool(std::move(def));
    }
}

} // namespace Mcp
