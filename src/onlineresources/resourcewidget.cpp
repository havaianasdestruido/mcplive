/*
    SPDX-FileCopyrightText: 2021 Julius Künzel <julius.kuenzel@kde.org>
    SPDX-FileCopyrightText: 2011 Jean-Baptiste Mardelle <jb@kdenlive.org>
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "resourcewidget.hpp"

#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "mediacache.hpp"
#include "mediadownload.hpp"
#include "providerkeys.hpp"
#include "shutterstockprovider.hpp"
#include "undohelper.hpp"
#include "yahooprovider.hpp"

#include <KConfigGroup>
#include <KLocalizedString>
#include <KMessageBox>
#include <KRecentDirs>
#include <KSelectAction>
#include <KSharedConfig>
#include <KSqueezedTextLabel>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QStandardPaths>
#include <QTextEdit>
#include <QVBoxLayout>
#include <QFileDialog>
#include <QHostInfo>
#include <QBuffer>
#include <QFontDatabase>
#include <QIcon>
#include <QImageReader>
#include <QInputDialog>
#include <QMenu>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QToolBar>

#include <functional>
#include <memory>

ResourceWidget::ResourceWidget(QWidget *parent)
    : QWidget(parent)
    , m_showloadingWarning(true)
{
    setFont(QFontDatabase::systemFont(QFontDatabase::SmallestReadableFont));
    setupUi(this);

    int iconHeight = int(QFontInfo(font()).pixelSize() * 3.5);
    m_iconSize = QSize(int(iconHeight * pCore->getCurrentDar()), iconHeight);

    slider_zoom->setRange(0, 15);
    connect(slider_zoom, &QAbstractSlider::valueChanged, this, &ResourceWidget::slotSetIconSize);
    connect(button_zoomin, &QToolButton::clicked, this, [&]() { slider_zoom->setValue(qMin(slider_zoom->value() + 1, slider_zoom->maximum())); });
    connect(button_zoomout, &QToolButton::clicked, this, [&]() { slider_zoom->setValue(qMax(slider_zoom->value() - 1, slider_zoom->minimum())); });

    message_line->hide();

    m_stopAction = new QAction(i18n("Abort"), this);
    connect(m_stopAction, &QAction::triggered, this, &ResourceWidget::abortDownload);
    m_cancelDownloadAction = new QAction(i18n("Cancel download"), this);
    connect(m_cancelDownloadAction, &QAction::triggered, this, [this]() {
        if (m_downloader) {
            m_downloader->cancel();
        }
    });
    setupPhase17Rows();

    for (const QPair<QString, QString> &provider : ProvidersRepository::get()->getAllProviers()) {
        QIcon icon;
        switch (ProvidersRepository::get()->getProvider(provider.second)->type()) {
        case ProviderModel::AUDIO:
            icon = QIcon::fromTheme(QStringLiteral("player-volume"));
            break;
        case ProviderModel::VIDEO:
            icon = QIcon::fromTheme(QStringLiteral("camera-video"));
            break;
        case ProviderModel::IMAGE:
            icon = QIcon::fromTheme(QStringLiteral("camera-photo"));
            break;
        default:
            icon = QIcon();
        }
        service_list->addItem(icon, provider.first, provider.second);
    }
    connect(service_list, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, &ResourceWidget::slotChangeProvider);
    loadConfig();
    connect(provider_info, &KUrlLabel::leftClickedUrl, this, [&]() { slotOpenUrl(provider_info->url()); });
    connect(label_license, &KUrlLabel::leftClickedUrl, this, [&]() { slotOpenUrl(label_license->url()); });
    connect(search_text, &KLineEdit::returnKeyPressed, this, &ResourceWidget::slotStartSearch);
    connect(search_results, &QListWidget::currentRowChanged, this, &ResourceWidget::slotUpdateCurrentItem);
    connect(this, &ResourceWidget::gotPixmap, this, &ResourceWidget::slotShowPixmap);
    connect(button_preview, &QAbstractButton::clicked, this, [&]() {
        if (!m_currentProvider) {
            return;
        }

        slotPreviewItem();
    });

    connect(button_import, &QAbstractButton::clicked, this, [&]() {
        if (!m_currentProvider || !m_currentItem) {
            return;
        }
        if (m_currentItem->data(providerIdRole).toString() == QStringLiteral("shutterstock")) {
            // Paid stock: the button licenses first (a03); the
            // watermarked preview is never imported.
            licenseShutterstockItem();
        } else if (m_currentProvider->get()->downloadOAuth2()) {
            if (m_currentProvider->get()->requiresLogin()) {
                KMessageBox::information(this, i18n("Login is required to download this item.\nYou will be redirected to the login page now."));
            }
            m_currentProvider->get()->authorize();
        } else {
            if (m_currentItem->data(singleDownloadRole).toBool()) {
                if (m_currentItem->data(downloadRole).toString().isEmpty()) {
                    m_currentProvider->get()->slotFetchFiles(m_currentItem->data(idRole).toString());
                    return;
                } else {
                    slotSaveItem();
                }
            } else {
                slotChooseVersion(m_currentItem->data(downloadRole).toStringList(), m_currentItem->data(downloadLabelRole).toStringList());
            }
        }
    });

    page_number->setEnabled(false);

    connect(page_number, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this, &ResourceWidget::slotStartSearch);
    adjustSize();
}

ResourceWidget::~ResourceWidget()
{
    saveConfig();
}

/**
 * @brief ResourceWidget::saveConfig
 * Load current provider and zoom value from config file
 */
void ResourceWidget::loadConfig()
{
    KSharedConfigPtr config = KSharedConfig::openConfig();
    KConfigGroup resourceConfig(config, "OnlineResources");
    slider_zoom->setValue(resourceConfig.readEntry("zoom", 7));
    if (resourceConfig.readEntry("provider", service_list->itemText(0)).isEmpty()) {
        service_list->setCurrentIndex(0);
    } else {
        service_list->setCurrentItem(resourceConfig.readEntry("provider", service_list->itemText(0)));
    }
    slotChangeProvider();
}

/**
 * @brief ResourceWidget::saveConfig
 * Save current provider and zoom value to config file
 */
void ResourceWidget::saveConfig()
{
    KSharedConfigPtr config = KSharedConfig::openConfig();
    KConfigGroup resourceConfig(config, "OnlineResources");
    resourceConfig.writeEntry(QStringLiteral("provider"), service_list->currentText());
    resourceConfig.writeEntry(QStringLiteral("zoom"), slider_zoom->value());
    config->sync();
}

/**
 * @brief ResourceWidget::blockUI
 * @param block
 * Block or unblock the online resource ui
 */
void ResourceWidget::blockUI(bool block)
{
    buildin_box->setEnabled(!block);
    search_text->setEnabled(!block);
    service_list->setEnabled(!block);
    setCursor(block ? Qt::WaitCursor : Qt::ArrowCursor);
}

/**
 * @brief ResourceWidget::slotChangeProvider
 * Set m_currentProvider to the current selected provider of the service_list and update ui
 */
void ResourceWidget::slotChangeProvider()
{
    if (m_currentProvider != nullptr) {
        m_currentProvider->get()->disconnect(this);
    }

    // Reset backoff when provider changes assuming the new has not put us under rate limit (yet)
    m_backoff = 0;
    m_backoffCooldownTimer.invalidate();

    details_box->setEnabled(false);
    button_import->setEnabled(false);
    button_preview->setEnabled(false);
    info_browser->clear();
    search_results->clear();
    page_number->blockSignals(true);
    page_number->setValue(1);
    page_number->setMaximum(1);
    page_number->blockSignals(false);

    if (service_list->currentData().toString().isEmpty()) {
        provider_info->clear();
        buildin_box->setEnabled(false);
        m_currentProvider = nullptr;
        refreshKeyRow();
        return;
    } else {
        buildin_box->setEnabled(true);
        message_line->hide();
    }

    m_currentProvider = &ProvidersRepository::get()->getProvider(service_list->currentData().toString());

    // Provider attribution line stays visible with the results
    // (Pexels/Pixabay guidelines, "Made with Openverse", ...).
    const QString attributionLine = m_currentProvider->get()->attribution();
    provider_info->setText(attributionLine.isEmpty() ? i18n("Media provided by %1", m_currentProvider->get()->name()) : attributionLine);
    refreshKeyRow();
    provider_info->setUrl(m_currentProvider->get()->homepage());
    connect(m_currentProvider->get(), &ProviderModel::searchDone, this, &ResourceWidget::slotSearchFinished);
    connect(m_currentProvider->get(), &ProviderModel::searchError, this, &ResourceWidget::slotDisplayError);

    connect(m_currentProvider->get(), &ProviderModel::fetchedFiles, this, &ResourceWidget::slotChooseVersion);
    connect(m_currentProvider->get(), &ProviderModel::authenticated, this, &ResourceWidget::slotAccessTokenReceived);

    // automatically kick of a search if we have search text and we switch services.
    if (!search_text->text().isEmpty()) {
        slotStartSearch();
    }
}

/**
 * @brief ResourceWidget::slotOpenUrl
 * @param url link to open in external browser
 * Open a url in a external browser
 */
void ResourceWidget::slotOpenUrl(const QString &url)
{
    QDesktopServices::openUrl(QUrl(url));
}

/**
 * @brief ResourceWidget::slotStartSearch
 * Calls slotStartSearch on the object for the currently selected service.
 */
void ResourceWidget::slotStartSearch()
{
    // Abort and clear all active image downloads from previous searches
    for (QNetworkReply *reply : std::as_const(m_activeImageReplies)) {
        reply->abort();
        reply->deleteLater();
    }
    m_activeImageReplies.clear();
    // Stop and delete all active delay timers from previous searches
    for (QTimer *timer : std::as_const(m_imageBackoffTimers)) {
        timer->stop();
        timer->deleteLater();
    }
    m_imageBackoffTimers.clear();
    message_line->clearActions();
    message_line->setText(i18nc("@info:status", "Search pending…"));
    message_line->setMessageType(KMessageWidget::Information);
    message_line->addAction(m_stopAction);
    message_line->show();

    blockUI(true);
    details_box->setEnabled(false);
    button_import->setEnabled(false);
    button_preview->setEnabled(false);
    info_browser->clear();
    search_results->clear();
    m_currentProvider->get()->slotStartSearch(search_text->text(), page_number->value());
}

/**
 * @brief ResourceWidget::slotDisplayError
 * @param message the error text
 * Displays the items of list in the search_results ListView
 */
void ResourceWidget::slotDisplayError(const QString &message)
{
    message_line->setText(i18n("Search failed! %1", message));
    message_line->setMessageType(KMessageWidget::Error);
    message_line->show();
    page_number->setEnabled(false);
    service_list->setEnabled(true);
    buildin_box->setEnabled(true);
    setCursor(Qt::ArrowCursor);
}

/**
 * @brief ResourceWidget::slotSearchFinished
 * @param list list of the found items
 * @param pageCount number of found pages
 * Displays the items of list in the search_results ListView
 */
void ResourceWidget::slotSearchFinished(const QList<ResourceItemInfo> &list, int pageCount)
{
    QMutexLocker lock(&m_imageLock);
    m_imagesUrl.clear();
    if (list.isEmpty()) {
        message_line->setText(i18nc("@info", "No items found."));
        message_line->setMessageType(KMessageWidget::Error);
        message_line->show();
        blockUI(false);
        return;
    }

    message_line->setMessageType(KMessageWidget::Information);
    message_line->show();
    int count = 0;
    for (const ResourceItemInfo &item : std::as_const(list)) {
        message_line->setText(i18nc("@info:progress", "Parsing item %1 of %2…", count, list.count()));
        // if item has no name use "Created by Author", if item even has no author use "Unnamed"
        QListWidgetItem *listItem = new QListWidgetItem(
            item.name.isEmpty() ? (item.author.isEmpty() ? i18n("Unnamed") : i18nc("Created by author name", "Created by %1", item.author)) : item.name);
        if (!item.imageUrl.isEmpty()) {
            m_imagesUrl << item.imageUrl;
        }

        listItem->setData(idRole, item.id);
        listItem->setData(nameRole, item.name);
        listItem->setData(filetypeRole, item.filetype);
        listItem->setData(descriptionRole, item.description);
        listItem->setData(imageRole, item.imageUrl);
        listItem->setData(previewRole, item.previewUrl);
        listItem->setData(authorUrl, item.authorUrl);
        listItem->setData(authorRole, item.author);
        listItem->setData(widthRole, item.width);
        listItem->setData(heightRole, item.height);
        listItem->setData(durationRole, item.duration);
        listItem->setData(urlRole, item.infoUrl);
        listItem->setData(licenseRole, item.license);
        listItem->setData(providerIdRole, item.providerId);
        listItem->setData(licenseNameRole, item.licenseName);
        listItem->setData(attributionRole, item.attribution);
        if (item.downloadUrl.isEmpty() && item.downloadUrls.length() > 0) {
            listItem->setData(singleDownloadRole, false);
            listItem->setData(downloadRole, item.downloadUrls);
            listItem->setData(downloadLabelRole, item.downloadLabels);
        } else {
            listItem->setData(singleDownloadRole, true);
            listItem->setData(downloadRole, item.downloadUrl);
        }
        search_results->addItem(listItem);
        count++;
    }
    m_imagesUrl.removeDuplicates();
    message_line->hide();
    page_number->setMaximum(pageCount);
    page_number->setEnabled(true);
    blockUI(false);
    lock.unlock();
    slotLoadImages();
}

void ResourceWidget::slotShowPixmap(const QString &url, const QPixmap &pixmap)
{
    for (int i = 0; i < search_results->count(); i++) {
        auto item = search_results->item(i);
        if (item->data(imageRole).toString() == url) {
            item->setIcon(pixmap);
            break;
        }
    }
}

void ResourceWidget::abortDownload()
{
    message_line->clearActions();
    slotSearchFinished({}, 1);
    // Abort in-flight thumbnails but keep the manager (and its
    // pooled connections) for the next search -- see slotLoadImages.
    for (QNetworkReply *reply : std::as_const(m_activeImageReplies)) {
        reply->abort();
        reply->deleteLater();
    }
    m_activeImageReplies.clear();
}

namespace {
// Decode a remote thumbnail at icon size, not at provider size
// (perf a23). The pixmap only ever becomes a list icon: m_iconSize
// is ~3.5 font heights and the zoom slider tops out at 15/4 of
// that, so decoding a 1024px (or larger) preview in full and
// holding it per item wasted GUI-thread decode time and memory,
// then paid a full-size scale on every paint. QImageReader scaled
// decode (libjpeg DCT scaling where available) caps both at the
// largest icon the widget can show; smaller images pass through
// untouched. Cache still stores the original bytes.
QPixmap decodeThumbnail(const QByteArray &data, const QSize &iconSize)
{
    const QSize maxIcon = iconSize * (15.0 / 4.0);
    QBuffer buffer(const_cast<QByteArray *>(&data));
    buffer.open(QBuffer::ReadOnly);
    QImageReader reader(&buffer);
    const QSize size = reader.size();
    if (size.isValid() && maxIcon.isValid() && (size.width() > maxIcon.width() || size.height() > maxIcon.height())) {
        reader.setScaledSize(size.scaled(maxIcon, Qt::KeepAspectRatio));
    }
    const QImage image = reader.read();
    return image.isNull() ? QPixmap() : QPixmap::fromImage(image);
}
} // namespace

void ResourceWidget::slotLoadImages()
{
    if (!m_imageLock.tryLock()) {
        // Another request is loading, wait
        return;
    }
    if (m_imagesUrl.isEmpty()) {
        // No images to load
        m_imageLock.unlock();
        return;
    }
    // Reuse one QNetworkAccessManager for the widget's lifetime
    // (perf a23): deleting it per search threw away the connection
    // pool, DNS cache and TLS sessions, so every page of thumbnails
    // re-paid TCP+TLS handshakes to the same CDN hosts. Stale
    // replies are aborted in slotStartSearch instead.
    if (!m_networkManager) {
        m_networkManager = new QNetworkAccessManager(this);
    }
    qDebug() << "Starting image download for" << m_imagesUrl.size() << "URLs";
    QSharedPointer<QMap<QString, int>> retryCount(new QMap<QString, int>());

    // Make a copy of the URLs before we start processing
    QStringList urls = m_imagesUrl;
    // Clear the original list to avoid reprocessing
    m_imagesUrl.clear();
    m_imageLock.unlock();

    // Start downloads for all URLs
    for (const QString &url : urls) {
        retryCount->insert(url, 0);
        downloadImage(url, retryCount);
    }
}

void ResourceWidget::downloadImage(const QString &url, QSharedPointer<QMap<QString, int>> retryCount)
{
    // Fase 17 (a12): thumbnail cache first. Policy inside
    // MediaCache decides per provider (Pixabay 24 h, Pexels/
    // Openverse 7 days, Shutterstock/search engines never).
    const QString providerId = m_currentProvider ? m_currentProvider->get()->providerId() : QString();
    if (const std::optional<QByteArray> cached = MediaCache::readThumbnail(providerId, url)) {
        const QPixmap pixmap = decodeThumbnail(*cached, m_iconSize);
        if (!pixmap.isNull()) {
            Q_EMIT gotPixmap(url, pixmap);
            return;
        }
    }
    // Apply delay if needed (for handling rate limiting)
    if (m_backoff > 0) {
        QTimer *timer = new QTimer(this);
        timer->setSingleShot(true);
        connect(timer, &QTimer::timeout, this, [this, url, retryCount, timer]() {
            m_imageBackoffTimers.remove(timer);
            timer->deleteLater();
            downloadImage(url, retryCount);
        });
        m_imageBackoffTimers.insert(timer);
        timer->start(m_backoff);
        return;
    }

    // a14 SSRF/RAM guard. The preview URL comes from the provider's
    // search response (for Openverse/search engines: an arbitrary
    // third-party host). The old code fed it to QUrl::fromUserInput
    // and readAll() with no scheme/host check, no cap and Qt's
    // default redirects: "file:///etc/passwd",
    // "http://169.254.169.254/..." and LAN hosts were fetched, and a
    // hostile host could stream unbounded bytes into RAM. Now: https
    // only (plain http is upgraded, never fetched as-is), the a08
    // AnyPublicHttps host rules, a public-DNS check per hop, manual
    // redirects re-validated per hop, 5 MiB streaming cap (the
    // thumbnail cache cap), image Content-Type, 15 s stall timeout.
    QUrl startUrl(url);
    if (startUrl.scheme() == QStringLiteral("http")) {
        startUrl.setScheme(QStringLiteral("https"));
        startUrl.setPort(-1);
    }
    QString urlError;
    if (!MediaDownload::isAllowedUrl(startUrl, {}, MediaDownload::HostPolicy::AnyPublicHttps, &urlError)) {
        qDebug() << "Refusing thumbnail URL:" << urlError;
        return;
    }
    auto fetch = std::make_shared<std::function<void(const QUrl &, int)>>();
    *fetch = [this, url, retryCount, fetch](const QUrl &target, int redirectsLeft) {
        QHostInfo::lookupHost(target.host(), this, [this, url, retryCount, fetch, target, redirectsLeft](const QHostInfo &info) {
            if (!m_networkManager) {
                return; // downloads aborted while resolving
            }
            if (info.error() != QHostInfo::NoError || info.addresses().isEmpty()) {
                qDebug() << "Thumbnail host did not resolve:" << target.host();
                return;
            }
            for (const QHostAddress &address : info.addresses()) {
                if (!MediaDownload::isPublicAddress(address)) {
                    qDebug() << "Refusing thumbnail host resolving to a non-public address:" << target.host();
                    return;
                }
            }
            QNetworkRequest request(target);
            request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
            request.setTransferTimeout(15000);
            QNetworkReply *reply = m_networkManager->get(request);
            m_activeImageReplies.insert(reply);
            auto body = std::make_shared<QByteArray>();
            auto overflow = std::make_shared<bool>(false);
            connect(reply, &QNetworkReply::readyRead, this, [reply, body, overflow]() {
                *body += reply->readAll();
                if (body->size() > 5 * 1024 * 1024) {
                    *overflow = true;
                    reply->abort();
                }
            });
            connect(reply, &QNetworkReply::finished, this, [this, reply, url, retryCount, fetch, target, redirectsLeft, body, overflow]() {
                m_activeImageReplies.remove(reply);
                const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                const QUrl redirect = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
                const QString contentType = reply->header(QNetworkRequest::ContentTypeHeader).toString();
                const QNetworkReply::NetworkError error = reply->error();
                reply->deleteLater();
                if (*overflow) {
                    qDebug() << "Thumbnail exceeded the 5 MiB cap:" << url;
                    return;
                }
                if (status >= 300 && status < 400 && !redirect.isEmpty()) {
                    const QUrl next = target.resolved(redirect);
                    QString hopError;
                    if (redirectsLeft <= 0 || !MediaDownload::isAllowedUrl(next, {}, MediaDownload::HostPolicy::AnyPublicHttps, &hopError)) {
                        qDebug() << "Refusing thumbnail redirect:" << hopError;
                        return;
                    }
                    (*fetch)(next, redirectsLeft - 1);
                    return;
                }
                if (error == QNetworkReply::NoError && status >= 200 && status < 300) {
                    if (!MediaDownload::isAllowedContentType(QStringLiteral("image"), contentType)) {
                        qDebug() << "Thumbnail is not an image (" << contentType << "):" << url;
                        return;
                    }
                    const QPixmap pixmap = decodeThumbnail(*body, m_iconSize);
                    if (!pixmap.isNull()) {
                        // Only bytes that decoded as an image enter
                        // the thumbnail cache (a12 caps/policy inside).
                        MediaCache::writeThumbnail(m_currentProvider ? m_currentProvider->get()->providerId() : QString(), url, *body);
                        Q_EMIT gotPixmap(url, pixmap);
                    } else {
                        qDebug() << "Failed to load image from URL:" << url << "- Invalid image format";
                    }
                    // Decay backoff after successful download
                    if (m_backoff > 0) {
                        m_backoff = m_backoff / 2;
                        if (m_backoff < 1000) m_backoff = 0;
                    }
                } else if (status == 429) {
                    // Rate limited, retry with exponential backoff
                    int attempts = retryCount->value(url);
                    if (attempts < 3) {
                        retryCount->insert(url, attempts + 1);
                        int backoffSingleImageCurrentAttempt = 1000 * ((1 << (attempts + 1)) - 1);
                        int newBackoff = qMin(qMax(m_backoff * 2, backoffSingleImageCurrentAttempt), 15000);
                        if (!m_backoffCooldownTimer.isValid() || m_backoffCooldownTimer.elapsed() > m_backoff) {
                            if (newBackoff > m_backoff) {
                                m_backoff = newBackoff;
                                m_backoffCooldownTimer.restart();
                            }
                        }
                        downloadImage(url, retryCount);
                    }
                } else {
                    qDebug() << "Error downloading thumbnail, HTTP" << status << ":" << url;
                }
            });
        });
    };
    (*fetch)(startUrl, 3);
}

/**
 * @brief ResourceWidget::slotUpdateCurrentItem
 * Set m_currentItem to the current selected item of the search_results ListView and
 * show its details within the details_box
 */
void ResourceWidget::slotUpdateCurrentItem()
{
    details_box->setEnabled(false);
    button_import->setEnabled(false);
    button_preview->setEnabled(false);

    // get the item the user selected
    m_currentItem = search_results->currentItem();
    if (!m_currentItem) {
        return;
    }

    if (m_currentProvider->get()->type() != ProviderModel::IMAGE && !m_currentItem->data(previewRole).toString().isEmpty()) {
        button_preview->show();
    } else {
        button_preview->hide();
    }

    QString details = "<h3>" + m_currentItem->text();

    if (!m_currentItem->data(urlRole).toString().isEmpty()) {
        details += QStringLiteral(" <a href=\"%1\">%2</a>").arg(m_currentItem->data(urlRole).toString(), i18nc("the url link pointing to a web page", "link"));
    }

    details.append(QStringLiteral("</h3>"));

    if (!m_currentItem->data(authorUrl).toString().isEmpty()) {
        details += i18n("Created by <a href=\"%1\">", m_currentItem->data(authorUrl).toString());
        if (!m_currentItem->data(authorRole).toString().isEmpty()) {
            details.append(m_currentItem->data(authorRole).toString());
        } else {
            details.append(i18n("Author"));
        }
        details.append(QStringLiteral("</a><br />"));
    } else if (!m_currentItem->data(authorRole).toString().isEmpty()) {
        details.append(i18n("Created by %1", m_currentItem->data(authorRole).toString()) + QStringLiteral("<br />"));
    } else {
        details.append(QStringLiteral("<br />"));
    }

    if (m_currentProvider->get()->type() != ProviderModel::AUDIO && m_currentItem->data(widthRole).toInt() != 0) {
        details.append(i18n("Size: %1 x %2", m_currentItem->data(widthRole).toInt(), m_currentItem->data(heightRole).toInt()) + QStringLiteral("<br />"));
    }
    if (m_currentItem->data(durationRole).toInt() != 0) {
        details.append(i18n("Duration: %1 sec", m_currentItem->data(durationRole).toInt()) + QStringLiteral("<br />"));
    }
    details.append(m_currentItem->data(descriptionRole).toString());
    const LicensePolicy::Assessment assessment = currentAssessment();
    if (!assessment.licenseName.isEmpty()) {
        details.append(i18n("<br /><b>License:</b> %1", assessment.licenseName.toHtmlEscaped()));
    }
    const QString attribution = m_currentItem->data(attributionRole).toString();
    if (attribution == QStringLiteral("required")) {
        details.append(i18n("<br /><b>Credit required</b> — it is stamped on the clip and collected for the end title/description."));
    } else if (attribution == QStringLiteral("appreciated")) {
        details.append(i18n("<br />Credit appreciated — it is stamped on the clip automatically."));
    } else if (attribution == QStringLiteral("unknown")) {
        details.append(i18n("<br /><b>License not verified</b> — check the source page before publishing."));
    }
    for (const QString &warning : assessment.warnings) {
        details.append(QStringLiteral("<br />") + warning.toHtmlEscaped());
    }
    info_browser->setHtml(details);

    const QString licenseName = m_currentItem->data(licenseNameRole).toString();
    label_license->setText(licenseName.isEmpty() ? licenseNameFromUrl(m_currentItem->data(licenseRole).toString(), true) : licenseName);
    label_license->setTipText(licenseNameFromUrl(m_currentItem->data(licenseRole).toString(), false));
    label_license->setUseTips(true);
    label_license->setUrl(m_currentItem->data(licenseRole).toString());

    details_box->setEnabled(true);
    button_preview->setEnabled(true);
    // The import button tells the truth about the license state
    // before anything is downloaded (a09): paid stock licenses,
    // denied licenses cannot import, confirmation happens on click.
    if (m_currentItem->data(providerIdRole).toString() == QStringLiteral("shutterstock")) {
        button_import->setText(i18nc("@action:button", "License…"));
        button_import->setEnabled(true);
        button_import->setToolTip(i18n("License this asset on your own Shutterstock API subscription, then download it. "
                                       "The preview is watermarked and is never imported."));
    } else if (assessment.decision == LicensePolicy::Decision::Deny) {
        button_import->setText(i18nc("@action:button", "Import"));
        button_import->setEnabled(false);
        button_import->setToolTip(assessment.warnings.value(0, i18n("License policy refuses this download.")));
    } else {
        button_import->setText(i18nc("@action:button", "Import"));
        button_import->setEnabled(true);
        button_import->setToolTip(assessment.decision == LicensePolicy::Decision::AllowWithConfirmation
                                      ? i18n("You will be asked to confirm the license terms before downloading.")
                                      : QString());
    }
}

/**
 * @brief ResourceWidget::licenseNameFromUrl
 * @param licenseUrl
 * @param shortName Whether the long name like "Attribution-NonCommercial-ShareAlike 3.0" or the short name like "CC BY-NC-SA 3.0" should be returned
 * @return the license name "Unnamed License" if url is not known.
 */
QString ResourceWidget::licenseNameFromUrl(const QString &licenseUrl, const bool shortName)
{
    QString licenseName;
    QString licenseShortName;

    if (licenseUrl.contains("creativecommons.org")) {
        if (licenseUrl.contains(QStringLiteral("/sampling+/"))) {
            licenseName = i18nc("Creative Commons License", "CC Sampling+");
        } else if (licenseUrl.contains(QStringLiteral("/by/"))) {
            licenseName = i18nc("Creative Commons License", "Creative Commons Attribution");
            licenseShortName = i18nc("Creative Commons License (short)", "CC BY");
        } else if (licenseUrl.contains(QStringLiteral("/by-nd/"))) {
            licenseName = i18nc("Creative Commons License", "Creative Commons Attribution-NoDerivs");
            licenseShortName = i18nc("Creative Commons License (short)", "CC BY-ND");
        } else if (licenseUrl.contains(QStringLiteral("/by-nc-sa/"))) {
            licenseName = i18nc("Creative Commons License", "Creative Commons Attribution-NonCommercial-ShareAlike");
            licenseShortName = i18nc("Creative Commons License (short)", "CC BY-NC-SA");
        } else if (licenseUrl.contains(QStringLiteral("/by-sa/"))) {
            licenseName = i18nc("Creative Commons License", "Creative Commons Attribution-ShareAlike");
            licenseShortName = i18nc("Creative Commons License (short)", "CC BY-SA");
        } else if (licenseUrl.contains(QStringLiteral("/by-nc/"))) {
            licenseName = i18nc("Creative Commons License", "Creative Commons Attribution-NonCommercial");
            licenseShortName = i18nc("Creative Commons License (short)", "CC BY-NC");
        } else if (licenseUrl.contains(QStringLiteral("/by-nc-nd/"))) {
            licenseName = i18nc("Creative Commons License", "Creative Commons Attribution-NonCommercial-NoDerivs");
            licenseShortName = i18nc("Creative Commons License (short)", "CC BY-NC-ND");
        } else if (licenseUrl.contains(QLatin1String("/publicdomain/zero/"))) {
            licenseName = i18nc("Creative Commons License", "Creative Commons 0");
            licenseShortName = i18nc("Creative Commons License (short)", "CC 0");
        } else if (licenseUrl.endsWith(QLatin1String("/publicdomain")) || licenseUrl.contains(QLatin1String("openclipart.org/share"))) {
            licenseName = i18nc("License", "Public Domain");
        } else {
            licenseShortName = i18nc("Short for: Unknown Creative Commons License", "Unknown CC License");
            licenseName = i18n("Unknown Creative Commons License");
        }

        if (licenseUrl.contains(QStringLiteral("/1.0"))) {
            licenseName.append(QStringLiteral(" 1.0"));
            licenseShortName.append(QStringLiteral(" 1.0"));
        } else if (licenseUrl.contains(QStringLiteral("/2.0"))) {
            licenseName.append(QStringLiteral(" 2.0"));
            licenseShortName.append(QStringLiteral(" 2.0"));
        } else if (licenseUrl.contains(QStringLiteral("/2.5"))) {
            licenseName.append(QStringLiteral(" 2.5"));
            licenseShortName.append(QStringLiteral(" 2.5"));
        } else if (licenseUrl.contains(QStringLiteral("/3.0"))) {
            licenseName.append(QStringLiteral(" 3.0"));
            licenseShortName.append(QStringLiteral(" 3.0"));
        } else if (licenseUrl.contains(QStringLiteral("/4.0"))) {
            licenseName.append(QStringLiteral(" 4.0"));
            licenseShortName.append(QStringLiteral(" 4.0"));
        }
    } else if (licenseUrl.contains("pexels.com/license/")) {
        licenseName = i18n("Pexels License");
    } else if (licenseUrl.contains("pixabay.com/service/license/")) {
        licenseName = i18n("Pixabay License");
        ;
    } else {
        licenseName = i18n("Unknown License");
    }

    if (shortName && !licenseShortName.isEmpty()) {
        return licenseShortName;
    } else {
        return licenseName;
    }
}

/**
 * @brief ResourceWidget::slotSetIconSize
 * @param size
 * Set the icon size for the search_results ListView
 */
void ResourceWidget::slotSetIconSize(int size)
{
    if (!search_results) {
        return;
    }
    QSize zoom = m_iconSize;
    zoom = zoom * (size / 4.0);
    search_results->setIconSize(zoom);
}

/**
 * @brief ResourceWidget::slotPreviewItem
 * Emits the previewClip signal if m_currentItem is valid to display a preview in the Clip Monitor
 */
void ResourceWidget::slotPreviewItem()
{
    if (!m_currentItem) {
        return;
    }
    blockUI(true);
    const QString path = m_currentItem->data(previewRole).toString();
    if (m_showloadingWarning && !QUrl::fromUserInput(path).isLocalFile()) {
        message_line->setText(i18n("Please be patient while the preview is loading"));
        message_line->setMessageType(KMessageWidget::Warning);
        message_line->show();
        QTimer::singleShot(6000, message_line, &KMessageWidget::animatedHide);
        repaint();
        // Only show this warning once
        m_showloadingWarning = false;
    }
    Q_EMIT previewClip(path, i18n("Online Resources Preview"));
    blockUI(false);
}

/**
 * @brief ResourceWidget::slotChooseVersion
 * @param urls list of download urls pointing to the certain file version
 * @param labels list of labels for the certain file version (needs to have the same order than urls)
 * @param accessToken access token to pass through to slotSaveItem
 * Displays a dialog to let the user choose a file version (e.g. filetype, quality) if there are multiple versions
 * available
 */
void ResourceWidget::slotChooseVersion(const QStringList &urls, const QStringList &labels, const QString &accessToken)
{
    if (urls.isEmpty() || labels.isEmpty()) {
        return;
    }
    if (urls.length() == 1) {
        slotSaveItem(urls.first(), accessToken);
        return;
    }
    bool ok;
    QString name = QInputDialog::getItem(this, i18nc("@title:window", "Choose File Version"), i18n("Please choose the version you want to download"), labels, 0,
                                         false, &ok);
    if (!ok || name.isEmpty()) {
        return;
    }
    slotSaveItem(urls.at(labels.indexOf(name)), accessToken);
}

/**
 * @brief ResourceWidget::currentKind
 * Media kind of the current provider as "image"|"video"|"audio".
 */
QString ResourceWidget::currentKind() const
{
    if (!m_currentProvider) {
        return QString();
    }
    switch (m_currentProvider->get()->type()) {
    case ProviderModel::VIDEO:
        return QStringLiteral("video");
    case ProviderModel::AUDIO:
        return QStringLiteral("audio");
    default:
        return QStringLiteral("image");
    }
}

LicensePolicy::Assessment ResourceWidget::currentAssessment() const
{
    LicensePolicy::Evidence evidence;
    if (m_currentItem) {
        evidence.providerId = m_currentItem->data(providerIdRole).toString();
        evidence.licenseUrl = m_currentItem->data(licenseRole).toString();
        evidence.licenseSlug = LicensePolicy::ccSlugFrom(evidence.licenseUrl);
        if (evidence.licenseSlug.isEmpty()) {
            evidence.licenseSlug = LicensePolicy::ccSlugFrom(m_currentItem->data(licenseNameRole).toString());
        }
    }
    return LicensePolicy::assess(evidence);
}

/**
 * @brief ResourceWidget::slotSaveItem
 * Fase 17 (a11): every import goes through the a09 license policy
 * and the a08 safe downloader. The old KIO::file_copy path (no
 * license gate, no SSRF guard, overwrite, generic attribution
 * dialog) is gone; credit is stamped structurally on the clip
 * (a16 kdenlive:credit) instead of optionally pasted into notes.
 * The folder the user picks is the allowed root for the download.
 */
void ResourceWidget::slotSaveItem(const QString &originalUrl, const QString &accessToken)
{
    if (!m_currentItem || !m_currentProvider) {
        return;
    }
    const QUrl srcUrl(originalUrl.isEmpty() ? m_currentItem->data(downloadRole).toString() : originalUrl);
    if (srcUrl.isEmpty()) {
        return;
    }
    const LicensePolicy::Assessment assessment = currentAssessment();
    if (assessment.decision == LicensePolicy::Decision::Deny) {
        KMessageBox::error(this, assessment.warnings.value(0, i18n("License policy refuses this download.")), i18n("License"));
        return;
    }
    bool confirmed = false;
    if (assessment.decision == LicensePolicy::Decision::AllowWithConfirmation) {
        if (KMessageBox::questionTwoActions(this, assessment.confirmationText, i18n("Confirm license"),
                                            KGuiItem(i18nc("@action:button", "Download")), KStandardGuiItem::cancel())
            != KMessageBox::PrimaryAction) {
            return;
        }
        confirmed = true;
    }
    QString providerId = m_currentItem->data(providerIdRole).toString();
    if (providerId.isEmpty()) {
        providerId = m_currentProvider->get()->name().toLower();
    }
    QString sourceUrl = m_currentItem->data(urlRole).toString();
    if (sourceUrl.isEmpty()) {
        sourceUrl = m_currentProvider->get()->homepage();
    }
    const std::optional<QJsonObject> credit = LicensePolicy::creditJson(
        assessment, providerId, m_currentItem->data(idRole).toString(), m_currentItem->data(nameRole).toString(),
        m_currentItem->data(authorRole).toString(), m_currentItem->data(authorUrl).toString(), sourceUrl, currentKind());
    if (!credit) {
        KMessageBox::error(this, i18n("No credit record can be stamped for this asset, so the download is refused."), i18n("License"));
        return;
    }
    QString startDir = KRecentDirs::dir(QStringLiteral(":KdenliveOnlineResourceFolder"));
    if (startDir.isEmpty()) {
        startDir = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    }
    const QString destDir = QFileDialog::getExistingDirectory(this, i18n("Download into folder"), startDir);
    if (destDir.isEmpty()) {
        return;
    }
    QMap<QString, QString> headers;
    if (!accessToken.isEmpty()) {
        headers.insert(QStringLiteral("Authorization"), QStringLiteral("Bearer %1").arg(accessToken));
    }
    startSafeDownload(srcUrl, destDir, *credit, assessment, confirmed, headers);
}

void ResourceWidget::startSafeDownload(const QUrl &url, const QString &destDir, const QJsonObject &credit,
                                       const LicensePolicy::Assessment &assessment, bool confirmed,
                                       const QMap<QString, QString> &headers)
{
    if (m_downloader && m_downloader->isRunning()) {
        KMessageBox::information(this, i18n("A download is already running. Cancel it or wait for it to finish."), i18n("Download"));
        return;
    }
    MediaDownload::Request request;
    request.url = url;
    request.providerId = credit.value(QStringLiteral("provider")).toString();
    request.kind = currentKind();
    request.destDir = destDir;
    request.suggestedFileName = m_currentItem ? m_currentItem->data(nameRole).toString() : QString();
    if (request.suggestedFileName.isEmpty() && m_currentItem) {
        request.suggestedFileName = request.providerId + QLatin1Char('-') + m_currentItem->data(idRole).toString();
    }
    request.allowedRoots = {destDir}; // the folder the user just picked
    request.license = LicensePolicy::toDownloadLicenseState(assessment, confirmed);
    request.credit = credit;
    if (request.providerId == QStringLiteral("pexels")) {
        request.allowedHosts = {QStringLiteral("images.pexels.com"), QStringLiteral("videos.pexels.com")};
    } else if (request.providerId == QStringLiteral("pixabay")) {
        request.allowedHosts = {QStringLiteral("cdn.pixabay.com"), QStringLiteral("pixabay.com")};
    } else if (request.providerId == QStringLiteral("shutterstock")) {
        request.allowedHosts = {url.host()}; // exact licensed host, canDownload()-checked by the caller
    } else {
        request.hostPolicy = MediaDownload::HostPolicy::AnyPublicHttps;
    }
    const MediaDownload::Validation validation = MediaDownload::validate(request);
    if (!validation.plan) {
        KMessageBox::error(this, validation.error, i18n("Download refused"));
        return;
    }
    delete m_downloader;
    m_downloader = new MediaDownload::Downloader(this);
    connect(m_downloader, &MediaDownload::Downloader::progress, this, [this](qint64 received, qint64 total) {
        message_line->setText(total > 0 ? i18nc("@info:progress", "Downloading… %1 of %2 bytes", received, total)
                                        : i18nc("@info:progress", "Downloading… %1 bytes", received));
        message_line->setMessageType(KMessageWidget::Information);
        message_line->show();
    });
    connect(m_downloader, &MediaDownload::Downloader::finished, this,
            [this](const QString &filePath, const QJsonObject &creditRecord) { importDownloadedFile(filePath, creditRecord); });
    connect(m_downloader, &MediaDownload::Downloader::failed, this, [this](const QString &error) {
        message_line->hide();
        KMessageBox::error(this, error, i18n("Download failed"));
    });
    message_line->clearActions();
    message_line->addAction(m_cancelDownloadAction);
    message_line->setText(i18nc("@info:progress", "Downloading…"));
    message_line->setMessageType(KMessageWidget::Information);
    message_line->show();
    if (!m_downloader->start(*validation.plan, headers)) {
        message_line->hide();
        KMessageBox::error(this, i18n("Download could not be started."), i18n("Download failed"));
    }
}

void ResourceWidget::importDownloadedFile(const QString &filePath, const QJsonObject &credit)
{
    KRecentDirs::add(QStringLiteral(":KdenliveOnlineResourceFolder"), QFileInfo(filePath).absolutePath());
    auto model = pCore->projectItemModel();
    QString binId;
    const QStringList existing = model->getClipByUrl(QFileInfo(filePath));
    if (!existing.isEmpty()) {
        binId = existing.first();
    } else {
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        binId = ClipCreator::createClipFromFile(filePath, QStringLiteral("-1"), model, undo, redo);
        if (binId.isEmpty() || binId == QStringLiteral("-1")) {
            message_line->hide();
            KMessageBox::error(this, i18n("Downloaded to %1, but importing into the bin failed.", filePath), i18n("Import failed"));
            return;
        }
        pCore->pushUndo(undo, redo, i18n("Import online media"));
    }
    if (auto clip = model->getClipByBinID(binId)) {
        clip->setProducerProperty(QStringLiteral("kdenlive:credit"),
                                  QString::fromUtf8(QJsonDocument(credit).toJson(QJsonDocument::Compact)));
    }
    message_line->setText(i18nc("@info:status", "Imported %1 — credit stamped on the clip.", QFileInfo(filePath).fileName()));
    message_line->setMessageType(KMessageWidget::Positive);
    message_line->show();
    QTimer::singleShot(6000, message_line, &KMessageWidget::animatedHide);
}

/**
 * @brief ResourceWidget::licenseShutterstockItem
 * Paid stock (a03): confirm, license on the user's own API
 * subscription, then download the issued file URL through the
 * same safe path. The destination folder is picked BEFORE
 * licensing so cancelling never consumes the subscription.
 */
void ResourceWidget::licenseShutterstockItem()
{
    if (!m_currentItem || !m_currentProvider) {
        return;
    }
    const QString token = ProviderKeys::resolve(m_currentProvider->get()->byokSpec());
    if (token.isEmpty()) {
        KMessageBox::error(this, ProviderKeys::missingKeyMessage(m_currentProvider->get()->name(), m_currentProvider->get()->byokSpec()),
                           i18n("Shutterstock token missing"));
        return;
    }
    KConfigGroup resourceConfig(KSharedConfig::openConfig(), QStringLiteral("OnlineResources"));
    bool ok = false;
    const QString subscriptionId = QInputDialog::getText(
        this, i18n("License Shutterstock asset"), i18n("Your Shutterstock API subscription id:"),
        QLineEdit::Normal, resourceConfig.readEntry(QStringLiteral("shutterstock_subscription_id"), QString()), &ok);
    if (!ok || subscriptionId.trimmed().isEmpty()) {
        return;
    }
    const QString size = QInputDialog::getText(
        this, i18n("License Shutterstock asset"),
        i18n("Size to license (API size token, e.g. huge/medium/small for images, hd/sd for videos):"),
        QLineEdit::Normal, currentKind() == QStringLiteral("video") ? QStringLiteral("hd") : QStringLiteral("huge"), &ok);
    if (!ok || size.trimmed().isEmpty()) {
        return;
    }
    QString startDir = KRecentDirs::dir(QStringLiteral(":KdenliveOnlineResourceFolder"));
    if (startDir.isEmpty()) {
        startDir = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    }
    const QString destDir = QFileDialog::getExistingDirectory(this, i18n("Download into folder"), startDir);
    if (destDir.isEmpty()) {
        return;
    }
    const QString confirmText = i18n("License \"%1\" (asset %2) at size \"%3\" against your own Shutterstock API subscription? "
                                     "This consumes your subscription and cannot be undone by mcplive.",
                                     m_currentItem->data(nameRole).toString(), m_currentItem->data(idRole).toString(), size.trimmed());
    if (KMessageBox::questionTwoActions(this, confirmText, i18n("Confirm licensing"),
                                        KGuiItem(i18nc("@action:button", "License and download")), KStandardGuiItem::cancel())
        != KMessageBox::PrimaryAction) {
        return;
    }
    resourceConfig.writeEntry(QStringLiteral("shutterstock_subscription_id"), subscriptionId.trimmed());
    const auto licenseRequest = ShutterstockProvider::buildLicenseRequest(currentKind(), m_currentItem->data(idRole).toString(),
                                                                            subscriptionId.trimmed(), size.trimmed());
    if (!licenseRequest) {
        KMessageBox::error(this, i18n("Licensing needs a subscription id and a size."), i18n("Shutterstock"));
        return;
    }
    delete m_licenseManager;
    m_licenseManager = new QNetworkAccessManager(this);
    auto postJson = [this, token](const QUrl &url, const QJsonObject &body) {
        QNetworkRequest request(url);
        QSslConfiguration ssl = QSslConfiguration::defaultConfiguration();
        ssl.setPeerVerifyMode(QSslSocket::VerifyPeer); // a13: token only over verified TLS
        request.setSslConfiguration(ssl);
        request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        request.setRawHeader("Authorization", QStringLiteral("Bearer %1").arg(token).toUtf8());
        // a14: Qt forwards raw Authorization headers across hosts on
        // redirect (verified locally); a licensing POST must never be
        // redirected with the user's token attached. A 3xx surfaces
        // as a licensing failure instead.
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        request.setTransferTimeout(30000);
        return m_licenseManager->post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
    };
    message_line->setText(i18nc("@info:progress", "Licensing on your Shutterstock subscription…"));
    message_line->setMessageType(KMessageWidget::Information);
    message_line->show();
    QNetworkReply *licenseReply = postJson(licenseRequest->url, licenseRequest->body);
    connect(licenseReply, &QNetworkReply::finished, this, [this, licenseReply, postJson, destDir]() {
        const QByteArray data = licenseReply->readAll();
        const int status = licenseReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        licenseReply->deleteLater();
        const auto licensed = ShutterstockProvider::parseLicenseResponse(data);
        if (licenseReply->error() != QNetworkReply::NoError || !licensed) {
            message_line->hide();
            KMessageBox::error(this,
                               i18n("Shutterstock licensing failed (HTTP %1). Nothing was downloaded; check your subscription id, "
                                    "size and token.", status),
                               i18n("Shutterstock"));
            return;
        }
        auto beginDownload = [this, licensed, destDir](const QUrl &downloadUrl) {
            if (!ShutterstockProvider::canDownload(ShutterstockProvider::LicenseState::Licensed, downloadUrl)) {
                message_line->hide();
                KMessageBox::error(this, i18n("Shutterstock returned a download URL that failed the licensed-host check; "
                                              "refusing to fetch it."), i18n("Shutterstock"));
                return;
            }
            ResourceItemInfo item;
            item.id = m_currentItem->data(idRole).toString();
            item.name = m_currentItem->data(nameRole).toString();
            item.author = m_currentItem->data(authorRole).toString();
            item.authorUrl = m_currentItem->data(authorUrl).toString();
            item.infoUrl = m_currentItem->data(urlRole).toString();
            LicensePolicy::Evidence evidence;
            evidence.providerId = QStringLiteral("shutterstock");
            evidence.licensedPaid = true;
            const LicensePolicy::Assessment assessment = LicensePolicy::assess(evidence);
            QJsonObject credit = ShutterstockProvider::creditJson(item, currentKind(), licensed->licenseId);
            credit.insert(QStringLiteral("attribution"), assessment.attribution);
            startSafeDownload(downloadUrl, destDir, credit, assessment, true);
        };
        if (!licensed->downloadUrl.isEmpty()) {
            beginDownload(licensed->downloadUrl);
            return;
        }
        const auto downloadsUrl = ShutterstockProvider::buildDownloadRequestUrl(currentKind(), licensed->licenseId);
        if (!downloadsUrl) {
            message_line->hide();
            KMessageBox::error(this, i18n("Shutterstock license response carried no license id."), i18n("Shutterstock"));
            return;
        }
        QNetworkReply *downloadReply = postJson(*downloadsUrl, QJsonObject());
        connect(downloadReply, &QNetworkReply::finished, this, [this, downloadReply, beginDownload]() {
            const QByteArray downloadData = downloadReply->readAll();
            const int downloadStatus = downloadReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            downloadReply->deleteLater();
            const auto withUrl = ShutterstockProvider::parseLicenseResponse(downloadData);
            if (downloadReply->error() != QNetworkReply::NoError || !withUrl || withUrl->downloadUrl.isEmpty()) {
                message_line->hide();
                KMessageBox::error(this,
                                   i18n("Shutterstock licensed the asset but issued no download URL (HTTP %1). Check the license in "
                                        "your Shutterstock account before retrying, so you do not license twice.", downloadStatus),
                                   i18n("Shutterstock"));
                return;
            }
            beginDownload(withUrl->downloadUrl);
        });
    });
}

/**
 * @brief ResourceWidget::setupPhase17Rows
 * Programmatic rows above the details pane (no .ui surgery): BYOK
 * key entry with source status, Openverse license filter, manual
 * web search (a07: browser only, never fetched) and credits
 * preview from the bin's kdenlive:credit properties (a16).
 */
void ResourceWidget::setupPhase17Rows()
{
    m_keyRow = new QWidget(this);
    auto *layout = new QVBoxLayout(m_keyRow);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *keyLayout = new QHBoxLayout();
    m_keyEdit = new QLineEdit(m_keyRow);
    m_keyEdit->setEchoMode(QLineEdit::Password);
    m_keyEdit->setPlaceholderText(i18n("Paste your own API key (never saved in the project)"));
    m_keySaveButton = new QPushButton(i18nc("@action:button", "Save key"), m_keyRow);
    m_keyClearButton = new QPushButton(i18nc("@action:button", "Clear"), m_keyRow);
    m_signupButton = new QPushButton(i18nc("@action:button", "Get a key…"), m_keyRow);
    keyLayout->addWidget(m_keyEdit);
    keyLayout->addWidget(m_keySaveButton);
    keyLayout->addWidget(m_keyClearButton);
    keyLayout->addWidget(m_signupButton);
    layout->addLayout(keyLayout);
    m_keyStatus = new QLabel(m_keyRow);
    m_keyStatus->setWordWrap(true);
    layout->addWidget(m_keyStatus);
    auto *toolsLayout = new QHBoxLayout();
    m_licenseFilter = new QComboBox(m_keyRow);
    m_licenseFilter->addItem(i18n("Licenses: commercial + modification (CC0/PDM/BY/BY-SA)"),
                             QStringLiteral("cc0,pdm,by,by-sa"));
    m_licenseFilter->addItem(i18n("Licenses: + NonCommercial (confirmation per download)"),
                             QStringLiteral("cc0,pdm,by,by-sa,by-nc,by-nc-sa"));
    m_licenseFilter->addItem(i18n("Licenses: + NoDerivatives (download refused: editing is a derivative)"),
                             QStringLiteral("cc0,pdm,by,by-sa,by-nc,by-nc-sa,by-nd,by-nc-nd"));
    m_licenseFilter->setToolTip(i18n("Openverse license filter. NC needs non-commercial use; ND forbids derivatives, "
                                     "so ND downloads are refused by the license policy."));
    auto *manualButton = new QPushButton(i18nc("@action:button", "Manual web search…"), m_keyRow);
    manualButton->setToolTip(i18n("Open a Yahoo image/video search in your browser. Search results grant no license: "
                                  "verify it at the source page and import the file you downloaded yourself."));
    auto *creditsButton = new QPushButton(i18nc("@action:button", "Credits…"), m_keyRow);
    auto *clearCacheButton = new QPushButton(i18nc("@action:button", "Clear cache"), m_keyRow);
    clearCacheButton->setToolTip(i18n("Delete cached search results and thumbnails (downloaded files are not touched)."));
    connect(clearCacheButton, &QPushButton::clicked, this, [this]() {
        const MediaCache::Stats before = MediaCache::stats();
        MediaCache::clearAll();
        message_line->setText(i18nc("@info:status", "Online-media cache cleared (%1 files, %2 bytes).",
                                    before.searchFiles + before.thumbnailFiles, before.totalBytes()));
        message_line->setMessageType(KMessageWidget::Positive);
        message_line->show();
        QTimer::singleShot(6000, message_line, &KMessageWidget::animatedHide);
    });
    creditsButton->setToolTip(i18n("Preview the credits collected from bin clips (kdenlive:credit)."));
    toolsLayout->addWidget(m_licenseFilter);
    toolsLayout->addWidget(manualButton);
    toolsLayout->addWidget(creditsButton);
    toolsLayout->addWidget(clearCacheButton);
    layout->addLayout(toolsLayout);
    right_box->insertWidget(0, m_keyRow);

    connect(m_keySaveButton, &QPushButton::clicked, this, [this]() {
        if (!m_currentProvider) {
            return;
        }
        const ProviderKeys::ByokSpec spec = m_currentProvider->get()->byokSpec();
        if (ProviderKeys::storeUserKey(spec, m_keyEdit->text())) {
            m_currentProvider->get()->reloadUserKey();
            m_keyEdit->clear();
        }
        refreshKeyRow();
    });
    connect(m_keyClearButton, &QPushButton::clicked, this, [this]() {
        if (!m_currentProvider) {
            return;
        }
        ProviderKeys::clearUserKey(m_currentProvider->get()->byokSpec());
        m_currentProvider->get()->reloadUserKey();
        m_keyEdit->clear();
        refreshKeyRow();
    });
    connect(m_signupButton, &QPushButton::clicked, this, [this]() {
        if (m_currentProvider) {
            slotOpenUrl(m_currentProvider->get()->byokSpec().signupUrl);
        }
    });
    connect(m_licenseFilter, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (!m_currentProvider) {
            return;
        }
        m_currentProvider->get()->setSearchParamOverride(QStringLiteral("license"),
                                                         m_licenseFilter->itemData(index).toString());
        if (!search_text->text().isEmpty()) {
            slotStartSearch();
        }
    });
    connect(manualButton, &QPushButton::clicked, this, [this, manualButton]() {
        QMenu menu(this);
        QAction *images = menu.addAction(i18n("Yahoo Images (manual, no license granted)"));
        QAction *videos = menu.addAction(i18n("Yahoo Videos (manual, no license granted)"));
        QAction *chosen = menu.exec(manualButton->mapToGlobal(QPoint(0, manualButton->height())));
        if (chosen == images) {
            slotOpenUrl(YahooProvider::manualSearchUrl(YahooProvider::Kind::Image, search_text->text()).toString());
        } else if (chosen == videos) {
            slotOpenUrl(YahooProvider::manualSearchUrl(YahooProvider::Kind::Video, search_text->text()).toString());
        }
    });
    connect(creditsButton, &QPushButton::clicked, this, &ResourceWidget::showCreditsPreview);
    refreshKeyRow();
}

void ResourceWidget::refreshKeyRow()
{
    if (!m_keyRow) {
        return;
    }
    ProviderModel *model = m_currentProvider ? m_currentProvider->get() : nullptr;
    const ProviderKeys::ByokSpec spec = model ? model->byokSpec() : ProviderKeys::ByokSpec();
    const bool byok = spec.isByok();
    m_keyEdit->setVisible(byok);
    m_keySaveButton->setVisible(byok);
    m_keyClearButton->setVisible(byok);
    m_signupButton->setVisible(byok && !spec.signupUrl.isEmpty());
    m_licenseFilter->setVisible(model && model->providerId() == QStringLiteral("openverse"));
    if (!byok) {
        m_keyStatus->clear();
        return;
    }
    switch (ProviderKeys::source(spec)) {
    case ProviderKeys::KeySource::Environment:
        m_keyStatus->setText(i18n("Using your key from the %1 environment variable (it wins over a saved key).", spec.envVar));
        break;
    case ProviderKeys::KeySource::Wallet:
        m_keyStatus->setText(i18n("Your key for %1 is stored in KWallet. It is never written into the project file.", model->name()));
        break;
    case ProviderKeys::KeySource::Stored:
        m_keyStatus->setText(i18n("Your saved key for %1 is in the plain config file; saving it again moves it to KWallet when available. "
                                  "It is never written into the project file.", model->name()));
        break;
    case ProviderKeys::KeySource::None:
        m_keyStatus->setText(spec.required
                                 ? i18n("%1 needs your own API key (none is built in). Paste it above or set %2.", model->name(), spec.envVar)
                                 : i18n("Optional: paste your own %1 token for higher rate limits, or search anonymously.", model->name()));
        break;
    }
}

void ResourceWidget::showCreditsPreview()
{
    QStringList lines;
    QStringList warnings;
    auto model = pCore->projectItemModel();
    for (const QString &binId : model->getAllClipIds()) {
        auto clip = model->getClipByBinID(binId);
        if (!clip) {
            continue;
        }
        const QJsonObject credit = QJsonDocument::fromJson(clip->getProducerProperty(QStringLiteral("kdenlive:credit")).toUtf8()).object();
        if (credit.isEmpty()) {
            continue;
        }
        QString line = credit.value(QStringLiteral("title")).toString();
        if (!credit.value(QStringLiteral("author")).toString().isEmpty()) {
            line += i18n(" by %1", credit.value(QStringLiteral("author")).toString());
        }
        line += QStringLiteral(" — ") + credit.value(QStringLiteral("license")).toString();
        if (!credit.value(QStringLiteral("source_url")).toString().isEmpty()) {
            line += QStringLiteral(" (") + credit.value(QStringLiteral("source_url")).toString() + QLatin1Char(')');
        }
        if (!lines.contains(line)) {
            lines.append(line);
        }
        if (credit.value(QStringLiteral("attribution")).toString() == QStringLiteral("unknown")) {
            warnings.append(i18n("Unverified license: %1", credit.value(QStringLiteral("title")).toString()));
        }
    }
    QDialog dialog(this);
    dialog.setWindowTitle(i18n("Credits"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *text = new QTextEdit(&dialog);
    text->setReadOnly(true);
    text->setPlainText(lines.isEmpty() ? i18n("No online-media credits in the bin yet. Download an asset and its credit is "
                                              "stamped on the clip automatically.")
                                       : lines.join(QLatin1Char('\n')) + (warnings.isEmpty() ? QString() : QStringLiteral("\n\n") + warnings.join(QLatin1Char('\n'))));
    layout->addWidget(text);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.resize(560, 360);
    dialog.exec();
}

/**
 * @brief ResourceWidget::slotAccessTokenReceived
 * @param accessToken - the access token obtained from the provider
 * Calls slotSaveItem or slotChooseVersion for auth protected files
 */
void ResourceWidget::slotAccessTokenReceived(const QString &accessToken)
{
    if (!accessToken.isEmpty()) {
        if (m_currentItem->data(singleDownloadRole).toBool()) {
            if (m_currentItem->data(downloadRole).toString().isEmpty()) {
                m_currentProvider->get()->slotFetchFiles(m_currentItem->data(idRole).toString());
                return;
            } else {
                slotSaveItem(QString(), accessToken);
            }
        } else {
            slotChooseVersion(m_currentItem->data(downloadRole).toStringList(), m_currentItem->data(downloadLabelRole).toStringList(), accessToken);
        }

    } else {
        KMessageBox::error(this, i18n("Try importing again to establish a new connection"),
                           i18n("Error Getting Access Token from %1.", m_currentProvider->get()->name()));
    }
}
