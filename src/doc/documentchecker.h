/*
    SPDX-FileCopyrightText: 2008 Jean-Baptiste Mardelle <jb@kdenlive.org>

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "definitions.h"
#include "ui_missingclips_ui.h"

#include <QDir>
#include <QDomElement>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QUrl>

class DocumentChecker : public QObject
{
    Q_OBJECT

public:
    enum MissingStatus { Fixed, Reload, Missing, MissingButProxy, Placeholder, Remove, Remote };
    enum MissingType { Clip, Proxy, Luma, AssetFile, TitleImage, TitleFont, Effect, Transition, MissingBinClip, CircularRef };
    friend class KdenliveTests;
    struct DocumentResource
    {
        MissingStatus status = MissingStatus::Missing;
        MissingType type;
        QString originalFilePath;
        QString newFilePath;
        /** @brief id of the clip that includes the missing item */
        QString clipId;
        /** @brief id of other clips that includes the missing item - used for title images - so that only one occurrence appears in the dialog. */
        QStringList relatedIds;
        QString hash;
        QString fileSize;
        ClipType::ProducerType clipType;
    };

    explicit DocumentChecker(QUrl url, const QDomDocument &doc);
    ~DocumentChecker() override;
    /**
     * @brief checks for problems with the project
     * Checks for missing proxies, wrong duration clips, missing fonts, missing images, missing source clips, missing effects, missing transitions
     * @returns whether error have been found
     */
    bool hasErrorInProject();
    /** @brief Apply only the automatic (Fixed) repairs, without showing
     * the missing-items dialog. For headless/MCP project loading, where
     * missing clips stay missing so they can be reported and relinked.
     * Call after hasErrorInProject(). */
    /** @brief true when the project has no main_bin playlist and cannot be recovered at all */
    bool missingMainBin() const { return m_missingMainBin; }
    static QString fixLutFile(const QString &file);
    static QString fixLumaPath(const QString &file);
    static QString searchLuma(const QDir &dir, const QString &file);

    static QString readableNameForClipType(ClipType::ProducerType type);
    static QString readableNameForMissingType(MissingType type);
    static QString readableNameForMissingStatus(MissingStatus type);

    static QString searchPathRecursively(const QDir &dir, const QString &fileName, ClipType::ProducerType type = ClipType::Unknown);
    static QString searchFileRecursively(const QDir &dir, const QString &matchSize, const QString &matchHash, const QString &fileName);
    static QString searchDirRecursively(const QDir &dir, const QString &matchHash, const QString &fullName);

    /** @brief One-walk index of a relink search tree, for resolving many
     * missing items against the same folder.
     *
     * The per-item searches above each walk the whole tree, so resolving
     * M missing clips in a folder of F files costs M recursive walks
     * (directory reads + stats, plus re-hashing every size-matching file
     * once per clip). Building this index walks the tree once, in the
     * exact order the recursive searches visit entries (a directory's
     * files in name order, then its subdirectories in name order,
     * depth-first), so first-match results are identical. Hashes of
     * size-matching candidates are computed at most once per file for
     * the lifetime of the index (one user-triggered search pass); the
     * index is a local of that pass, never cached across searches, so
     * files added between searches are always seen. */
    struct SearchIndex
    {
        QHash<QString, QString> firstPathByName;
        QHash<qint64, QStringList> pathsBySize;
        mutable QHash<QString, QString> hashByPath;
    };
    static SearchIndex buildSearchIndex(const QDir &dir);
    /** @brief searchFileRecursively() against a prebuilt index: first
     * size+hash match in walk order, or empty. */
    static QString searchFileInIndex(const SearchIndex &index, const QString &matchSize, const QString &matchHash);
    /** @brief searchPathRecursively() name match against a prebuilt
     * index, or empty. Exact name only: callers must fall back to
     * searchPathRecursively() for names containing glob characters
     * (* ? [ ]), which the recursive search treats as a name filter
     * pattern, and for slideshows. */
    static QString searchNameInIndex(const SearchIndex &index, const QString &fileName);

    bool resolveProblemsWithGUI();
    /** @brief Headless counterpart: apply automatic fixes (Fixed/Reload)
     * and leave genuinely missing clips in place as missing placeholders
     * instead of aborting the open, so callers can report and relink them. */
    bool resolveProblemsHeadless();
    /** @brief Get a count of missing items in each category */
    QMap<DocumentChecker::MissingType, int> getCheckResults();
    /** @brief Check if a luma seems to be an internally generated MLT luma file  */
    static bool isMltBuildInLuma(const QString &lumaName);

    std::vector<DocumentResource> resourceItems() { return m_items; }

protected:
    static QMap<QString, QString> getAssetsServiceIds(const QDomDocument &doc, const QString &tagName);
    static void removeAssetsById(QDomDocument &doc, const QString &tagName, const QStringList &idsToDelete);

private:
    QUrl m_url;
    QDomDocument m_doc;
    QString m_documentid;
    QString m_root;
    QPair<QString, QString> m_rootReplacement;
    QString m_lastSavePath;

    QDomNodeList m_binEntries;
    std::vector<DocumentResource> m_items;

    // Membership-only collections (contains/insert/clear): QSet keeps
    // project-open checks O(1) instead of O(n) QStringList scans.
    QSet<QString> m_safeImages;
    QSet<QString> m_processedFonts;

    QSet<QString> m_binIds;
    bool m_missingMainBin = false;
    QStringList m_warnings;
    QMap<int, std::pair<QString, QUuid>> m_recoveryMap;
    QMap<int, QString> m_hashMap;

    QString ensureAbsolutePath(QString filepath);

    /** @brief Returns list of transitions ids / tag containing luma files */
    const QMap<QString, QString> getLumaPairs() const;
    /** @brief Returns list of filters ids / tag containing asset files */
    const QMap<QString, QString> getAssetPairs() const;

    /** @brief Check if the producer has an id. If not (should not happen, but...) try to recover it
     *  @returns true if the producer has been changed (id recovered), false if it was either already okay or could not be recovered
     */
    bool ensureProducerHasId(QDomElement &producer, const QDomNodeList &entries);
    bool ensureControlIdForItem(QDomElement &e, bool isBinClip);
    /** @brief Check if the producer represents an "invalid" placeholder (project saved with missing source). If such a placeholder is detected, it tries to
     * recover the original clip.
     *  @returns true if the producer has been changed (recovered), false if it was either already okay or could not be recovered
     */
    bool ensureProducerIsNotPlaceholder(QDomElement &producer);

    /** @brief Check for various missing elements */
    QString getMissingProducers(QDomElement &e, const QDomNodeList &entries, const QString &storageFolder);
    /** @brief Check if images and fonts in this clip exists, returns a list of images that do exist so we don't check twice. */
    void checkMissingImagesAndFonts(const QStringList &images, const QStringList &fonts, const QString &id);
    /** @brief If project path changed, try to relocate its resources */
    const QString relocateResource(QString sourceResource);

    static ClipType::ProducerType getClipType(const QString &service, const QString &resource);
    QString getProducerResource(const QDomElement &producer);
    static QString getKdenliveClipId(const QDomElement &producer);
    static QStringList getAssetsFilesByMltTag(const QDomDocument &doc, const QString &tagName, const QMap<QString, QString> &searchPairs);

    QStringList getInfoMessages();

    static bool isSlideshow(const QString &resource);
    bool isSequenceWithSpeedEffect(const QDomElement &producer);
    static bool isProfileHD(const QDomDocument &doc);

    void fixMissingItem(const DocumentChecker::DocumentResource &resource, const QDomNodeList &producers, const QDomNodeList &chains, const QDomNodeList &trans,
                        const QDomNodeList &filters);

    bool itemsContain(MissingType type, const QString &path = QString(), MissingStatus status = MissingStatus::Missing);
    int itemIndexFromResource(MissingType type, const QString &path);
    int itemIndexByClipId(const QString &clipId);

    void fixTitleImage(QDomElement &e, const QString &oldPath, const QString &newPath);
    void fixTitleFont(const QDomNodeList &producers, const QString &oldFont, const QString &newFont);
    void fixAssetResource(const QDomNodeList &assets, const QMap<QString, QString> &searchPairs, const QString &oldPath, const QString &newPath);

    /** @brief Update a filter's tag and id with a new name */
    static void fixAssetsById(QDomDocument &doc, const QString &tagName, const QString &oldId, const QString &newId);
    void usePlaceholderForClip(const QDomNodeList &items, const QString &clipId);
    void removeClip(const QDomNodeList &producers, const QDomNodeList &chains, const QDomNodeList &playlists, const QString &clipId);
    void fixClip(const QDomNodeList &items, const QString &clipId, const QString &newPath);

    void fixProxyClip(const QDomNodeList &items, const QString &id, const QString &oldUrl, const QString &newUrl);
    void removeProxy(const QDomNodeList &items, const QString &clipId, bool recreate);
    /** @brief Remove _missingsourcec flag in fixed clips */
    void fixMissingSource(const QString &id, const QDomNodeList &producers, const QDomNodeList &chains);

    QStringList fixSequences(QDomElement &e, const QDomNodeList &producers, const QStringList &tractorIds);
};

QDebug operator<<(QDebug qd, const DocumentChecker::DocumentResource &item);
