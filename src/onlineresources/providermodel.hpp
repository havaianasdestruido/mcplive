/*
    SPDX-FileCopyrightText: 2021 Julius Künzel <julius.kuenzel@kde.org>
    SPDX-FileCopyrightText: 2011 Jean-Baptiste Mardelle <jb@kdenlive.org>
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonDocument>
#include <QMap>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QOAuth2AuthorizationCodeFlow>
#include <QOAuthHttpServerReplyHandler>
#include <QObject>
#include <QPixmap>
#include <QTemporaryFile>

#include <functional>

#include "providerkeys.hpp"

struct ResourceItemInfo
{
    QString fileType;
    QString name;
    QString description;
    QString id;
    QString infoUrl;
    QString license;
    QString author;
    QString authorUrl;
    int width = 0;
    int height = 0;
    int duration = 0;
    QString downloadUrl;
    QString filetype;
    QStringList downloadUrls;
    QStringList downloadLabels;
    QString imageUrl;
    QString previewUrl;
    // Fase 17: provenance for license display + credit stamping (a16)
    QString providerId;   ///< e.g. "pexels"; from provider JSON
    QString licenseName;  ///< e.g. "Pexels License" (license holds the URL)
    QString attribution;  ///< required|appreciated|not_required|unknown
    // int filesize;
};

class ProviderModel : public QObject
{
    Q_OBJECT
public:
    enum SERVICETYPE { UNKNOWN = 0, AUDIO = 1, VIDEO = 2, IMAGE = 3 };
    ProviderModel() = delete;
    ProviderModel(const QString &path);

    void authorize();
    void refreshAccessToken();
    bool is_valid() const;
    QString name() const;
    QString homepage() const;
    ProviderModel::SERVICETYPE type() const;
    QString attribution() const;
    bool downloadOAuth2() const;
    bool requiresLogin() const;
    // Fase 17 (BYOK providers): identity/license defaults + key state.
    // hasUserKey() never exposes the key itself.
    QString providerId() const;
    QString licenseName() const;
    QString attributionStrength() const;
    bool hasUserKey() const;
    ProviderKeys::ByokSpec byokSpec() const;
    // Fase 17 (a11): re-resolve the BYOK key after the GUI stored or
    // cleared it, so saving a key needs no restart. No-op non-BYOK.
    void reloadUserKey();
    // Fase 17 (a11): override one declarative search parameter at
    // runtime (Openverse license filter). Empty value clears it.
    // Overrides never carry secrets: the key placeholders are
    // resolved separately and are not overridable here.
    void setSearchParamOverride(const QString &key, const QString &value);

public Q_SLOTS:
    void slotStartSearch(const QString &searchText, int page);
    void slotFetchFiles(const QString &id);
    // void slotShowResults(QNetworkReply *reply);

protected:
    QOAuthHttpServerReplyHandler *m_replyHandler;
    QOAuth2AuthorizationCodeFlow m_oauth2;
    QString m_path;
    QString m_name;
    QString m_homepage;
    SERVICETYPE m_type;
    QString m_clientkey;
    QString m_providerId;
    QString m_licenseName;
    QString m_attributionStrength;
    ProviderKeys::ByokSpec m_byok;
    QMap<QString, QString> m_searchParamOverrides;
    int m_cacheTtlSeconds = 0; ///< >0: cache search responses (Pixabay terms)
    QString m_attribution;
    bool m_invalid;
    QJsonDocument m_doc;
    QString m_apiroot;
    QJsonObject m_search;
    QJsonObject m_download;
    QNetworkAccessManager *m_networkManager;

private:
    bool m_oauth2InitDone = false;

    void validate();
    // GET with manual redirects: https only, max 5 hops, auth
    // headers stripped cross-host, secret query params dropped.
    // QNAM's automatic policy resends a raw Authorization header
    // to the redirect target host (verified against a local mock).
    void getFollowingSafeRedirects(QNetworkRequest request, int redirectsLeft,
                                   const std::function<void(QNetworkReply *)> &done,
                                   const std::function<void(QNetworkReply *)> &onSslError);
    void initOAuth2();
    QUrl getSearchUrl(const QString &searchText, const int page = 1);
    QString searchCacheFile(const QString &searchText, const int page) const;
    int effectiveCacheTtlSeconds() const; // a12: JSON TTL capped by MediaCache policy
    QByteArray readSearchCache(const QString &searchText, const int page) const;
    void writeSearchCache(const QString &searchText, const int page, const QByteArray &data) const;
    QUrl getFilesUrl(const QString &id);
    QJsonValue objectGetValue(QJsonObject item, QString key);
    QString objectGetString(QJsonObject item, const QString &key, const QString &id = QString(), const QString &parentKey = QString());
    QString replacePlaceholders(QString string, const QString &query = QString(), const int page = 0, const QString &id = QString());
    std::pair<QList<ResourceItemInfo>, const int> parseSearchResponse(const QByteArray &res);
    std::pair<QStringList, QStringList> parseFilesResponse(const QByteArray &res, const QString &id);
    QTemporaryFile *m_tmpThumbFile;
    const int m_perPage = 15;

Q_SIGNALS:
    void searchDone(QList<ResourceItemInfo> &list, const int pageCount);
    void searchError(const QString &msg = QString());
    void fetchedFiles(QStringList, QStringList, const QString &token = QString());
    void authenticated(const QString &token);
    void usePreview();
    void authorizeWithBrowser(const QUrl &url);
};
