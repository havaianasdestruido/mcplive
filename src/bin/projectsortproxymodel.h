/*
SPDX-FileCopyrightText: 2014 Jean-Baptiste Mardelle <jb@kdenlive.org>
This file is part of Kdenlive. See www.kdenlive.org.

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QCollator>
#include <QSortFilterProxyModel>
#include <memory>
#include <unordered_map>

class AbstractProjectItem;
class QItemSelectionModel;

/**
 * @class ProjectSortProxyModel
 * @brief Acts as an filtering proxy for the Bin Views, used when triggering the lineedit filter.
 */
class ProjectSortProxyModel : public QSortFilterProxyModel
{
    Q_OBJECT

public:
    friend class Bin;
    enum UsageFilter { All, Used, Unused };

    explicit ProjectSortProxyModel(QObject *parent = nullptr);
    QItemSelectionModel *selectionModel();
    void setSourceModel(QAbstractItemModel *sourceModel) override;

public Q_SLOTS:
    /** @brief Set search string that will filter the view */
    void slotSetSearchString(const QString &str);
    /** @brief Set search tag that will filter the view */
    void slotSetFilters(const QStringList &tagFilters, const QList<int> rateFilters, const QList<int> typeFilters, UsageFilter unusedFilter);
    /** @brief Reset search filters */
    void slotClearSearchFilters();
    /** @brief Relay datachanged signal from view's model  */
    void slotDataChanged(const QModelIndex &ix1, const QModelIndex &ix2, const QVector<int> &roles);
    /** @brief Select all items in model */
    void selectAll(const QModelIndex &rootIndex = QModelIndex());

private Q_SLOTS:
    /** @brief Called when a row change is detected by selection model */
    void onCurrentRowChanged(const QItemSelection &current, const QItemSelection &previous);

protected:
    /** @brief Decide which items should be displayed depending on the search string  */
    // cppcheck-suppress unusedFunction
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override;
    /** @brief Reimplemented to show folders first  */
    bool lessThan(const QModelIndex &left, const QModelIndex &right) const override;
    bool filterAcceptsRowItself(const std::shared_ptr<AbstractProjectItem> &item) const;
    // True if the item itself or any descendant passes the filter. Memoized
    // per item in m_subtreeCache: without it, evaluating a folder rescans
    // its whole subtree and the proxy then re-evaluates every descendant
    // row on its own, so a filter pass over a nested 20k-item bin costs
    // O(depth * N) item evaluations (3x at depth 3) per keystroke.
    bool subtreeAccepted(const QModelIndex &sourceIndex) const;
    void clearSubtreeCache() const { m_subtreeCache.clear(); }

private:
    QItemSelectionModel *m_selection;
    QString m_searchString;
    QStringList m_searchTag;
    QList<int> m_searchType;
    QList<int> m_searchRating;
    UsageFilter m_usageFilter{UsageFilter::All};
    QCollator m_collator;
    // Keyed by source index internalId (the tree item id, unique per item
    // and stable while registered). Cleared whenever the filter changes
    // and on any source-model change signal, connected before the base
    // class processes the same signal (see setSourceModel), so a cached
    // result can never outlive the data it was computed from.
    mutable std::unordered_map<quintptr, bool> m_subtreeCache;

Q_SIGNALS:
    /** @brief Emitted when the row changes, used to prepare action for selected item  */
    void selectModel(const QModelIndex &);
    /** @brief Set item rating */
    void updateRating(const QModelIndex &index, uint rating);
};
