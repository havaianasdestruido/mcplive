/*
    SPDX-FileCopyrightText: 2021 Julius Künzel <julius.kuenzel@kde.org>
    SPDX-FileCopyrightText: 2011 Jean-Baptiste Mardelle <jb@kdenlive.org>
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "licensepolicy.hpp"
#include "mediadownload.hpp"
#include "providersrepository.hpp"
#include "ui_resourcewidget_ui.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QListWidgetItem>
#include <QMutex>
#include <QNetworkReply>
#include <QProcess>
#include <QSet>
#include <QSlider>
#include <QTimer>
#include <QUrl>
#include <QWidget>

const int imageRole = Qt::UserRole;
const int urlRole = Qt::UserRole + 1;
const int downloadRole = Qt::UserRole + 2;
const int durationRole = Qt::UserRole + 3;
const int previewRole = Qt::UserRole + 4;
const int authorRole = Qt::UserRole + 5;
const int authorUrl = Qt::UserRole + 6;
const int infoUrl = Qt::UserRole + 7;
const int infoData = Qt::UserRole + 8;
const int idRole = Qt::UserRole + 9;
const int licenseRole = Qt::UserRole + 10;
const int descriptionRole = Qt::UserRole + 11;
const int widthRole = Qt::UserRole + 12;
const int heightRole = Qt::UserRole + 13;
const int nameRole = Qt::UserRole + 14;
const int singleDownloadRole = Qt::UserRole + 15;
const int filetypeRole = Qt::UserRole + 16;
const int downloadLabelRole = Qt::UserRole + 17;
// Fase 17 provenance (a01/a09/a11): provider, license name and
// attribution strength travel with the item so the details pane and
// the download gate never have to guess them from a URL.
const int providerIdRole = Qt::UserRole + 18;
const int licenseNameRole = Qt::UserRole + 19;
const int attributionRole = Qt::UserRole + 20;

class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;

class ResourceWidget : public QWidget, public Ui::ResourceWidget_UI
{
    Q_OBJECT

public:
    explicit ResourceWidget(QWidget *parent = nullptr);
    ~ResourceWidget() override;

private Q_SLOTS:
    void slotChangeProvider();
    void slotOpenUrl(const QString &url);
    void slotStartSearch();
    void slotLoadImages();
    void slotShowPixmap(const QString &url, const QPixmap &pixmap);
    void slotSearchFinished(const QList<ResourceItemInfo> &list, const int pageCount);
    void slotDisplayError(const QString &message);
    void slotUpdateCurrentItem();
    void slotSetIconSize(int size);
    void slotPreviewItem();
    void slotChooseVersion(const QStringList &urls, const QStringList &labels, const QString &accessToken = QString());
    void slotSaveItem(const QString &originalUrl = QString(), const QString &accessToken = QString());
    void slotAccessTokenReceived(const QString &accessToken);
    void abortDownload();

private:
    std::unique_ptr<ProviderModel> *m_currentProvider{nullptr};
    QListWidgetItem *m_currentItem{nullptr};
    QStringList m_imagesUrl;
    QMutex m_imageLock;
    /** @brief Default icon size for the views. */
    QSize m_iconSize;
    int wheelAccumulatedDelta;
    bool m_showloadingWarning;
    QSet<QNetworkReply *> m_activeImageReplies;
    QSet<QTimer *> m_imageBackoffTimers;
    int m_backoff = 0;
    QElapsedTimer m_backoffCooldownTimer;
    QAction *m_stopAction;
    QAction *m_cancelDownloadAction{nullptr};
    // Fase 17 (a11) programmatic rows above the details pane: BYOK
    // key entry, Openverse license filter, manual-search/credits.
    QWidget *m_keyRow{nullptr};
    QLineEdit *m_keyEdit{nullptr};
    QPushButton *m_keySaveButton{nullptr};
    QPushButton *m_keyClearButton{nullptr};
    QPushButton *m_signupButton{nullptr};
    QLabel *m_keyStatus{nullptr};
    QComboBox *m_licenseFilter{nullptr};
    MediaDownload::Downloader *m_downloader{nullptr};
    QNetworkAccessManager *m_licenseManager{nullptr};
    void setupPhase17Rows();
    void refreshKeyRow();
    LicensePolicy::Assessment currentAssessment() const;
    QString currentKind() const;
    void startSafeDownload(const QUrl &url, const QString &destDir, const QJsonObject &credit,
                           const LicensePolicy::Assessment &assessment, bool confirmed,
                           const QMap<QString, QString> &headers = {});
    void licenseShutterstockItem();
    void importDownloadedFile(const QString &filePath, const QJsonObject &credit);
    void showCreditsPreview();
    QNetworkAccessManager *m_networkManager{nullptr};
    ResourceItemInfo getItemById(const QString &id);
    void loadConfig();
    void saveConfig();
    void blockUI(bool block);
    QString licenseNameFromUrl(const QString &licenseUrl, const bool shortName);
    void downloadImage(const QString &url, QSharedPointer<QMap<QString, int>> retryCount);

Q_SIGNALS:
    void addClip(const QUrl &, const QString &);
    void addLicenseInfo(const QString &);
    void previewClip(const QString &path, const QString &title);
    void gotPixmap(const QString &url, const QPixmap &pix);
};
