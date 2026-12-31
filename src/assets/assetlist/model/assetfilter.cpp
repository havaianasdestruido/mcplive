/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "assetfilter.hpp"

#include "abstractmodel/abstracttreemodel.hpp"
#include "abstractmodel/treeitem.hpp"
#include "assettreemodel.hpp"
#include "kdenlivesettings.h"

AssetFilter::AssetFilter(QObject *parent)
    : QSortFilterProxyModel(parent)

{
    m_includeListEnabled = KdenliveSettings::enableAssetsIncludeList();
    setFilterRole(Qt::DisplayRole);
    setSortRole(Qt::DisplayRole);
    setDynamicSortFilter(false);
}

void AssetFilter::setFilterName(bool enabled, const QString &pattern)
{
    if (enabled == m_name_enabled && pattern == m_name_value) {
        // textChanged also fires for programmatic/no-op edits; a full
        // refilter + view relayout for the same pattern is pure lag.
        return;
    }
    beginFilterChange();
    m_name_enabled = enabled;
    m_name_value = pattern;
    // Case-folded once here; cached name/id are folded too, so the
    // per-item contains() is case-sensitive (a28).
    m_name_pattern = normalizeText(pattern).toCaseFolded();
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
    // No sort(0) here: filtering never changes the relative order
    // of the rows that remain, and re-sorting a few hundred rows
    // with locale collation per keystroke was the search cost.
}

void AssetFilter::updateIncludeList()
{
    const bool enabled = KdenliveSettings::effectsFilter() && KdenliveSettings::enableAssetsIncludeList();
    if (enabled == m_includeListEnabled) {
        return;
    }
    beginFilterChange();
    m_includeListEnabled = enabled;
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
}

bool AssetFilter::lessThan(const QModelIndex &left, const QModelIndex &right) const
{
    // Same strings sourceModel()->data() returned for Display/Name role,
    // without the virtual data() dispatch; same ordering as
    // QString::localeAwareCompare(), without rebuilding a collator per call.
    auto *model = static_cast<AbstractTreeModel *>(sourceModel());
    const QString leftData = model->getItemById(int(left.internalId()))->dataColumn(AssetTreeModel::NameCol).toString();
    const QString rightData = model->getItemById(int(right.internalId()))->dataColumn(AssetTreeModel::NameCol).toString();
    return m_collator.compare(leftData, rightData) < 0;
}

bool AssetFilter::filterName(const std::shared_ptr<TreeItem> &item) const
{
    if (!m_name_enabled) {
        return true;
    }
    // Asset names are already translated when the repository parses them
    // (AbstractAssetsRepository), so the i18n() lookup that used to run here
    // per item per keystroke could only return its input. Normalized
    // name/id are cached per item; the pattern is normalized once in
    // setFilterName().
    const QString rawName = item->dataColumn(AssetTreeModel::NameCol).toString();
    const QString rawId = item->dataColumn(AssetTreeModel::IdCol).toString();
    const int itemKey = item->getId();
    auto it = m_normalizedCache.find(itemKey);
    if (it == m_normalizedCache.end() || it->rawName != rawName || it->rawId != rawId) {
        if (m_normalizedCache.size() > 8192) {
            m_normalizedCache.clear();
        }
        it = m_normalizedCache.insert(itemKey, NormalizedAsset{rawName, rawId, normalizeText(rawName).toCaseFolded(), normalizeText(rawId).toCaseFolded()});
    }
    return it->name.contains(m_name_pattern) || it->id.contains(m_name_pattern);
}

QString AssetFilter::normalizeText(const QString &text)
{
    // NormalizationForm_D decomposes letters with diacritics, and then the
    // diacritics are removed by checking isLetterOrNumber().
    const QString normalized = text.normalized(QString::NormalizationForm_D);
    QString newString;
    newString.reserve(normalized.size());
    for (const QChar c : normalized) {
        if (c.isLetterOrNumber() || c.isSpace()) {
            newString.append(c);
        }
    }
    return newString;
}

bool AssetFilter::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const
{
    QModelIndex row = sourceModel()->index(sourceRow, 0, sourceParent);
    auto *model = static_cast<AbstractTreeModel *>(sourceModel());
    std::shared_ptr<TreeItem> item = model->getItemById(int(row.internalId()));
    if (item->dataColumn(AssetTreeModel::IdCol).toString() != QLatin1String("root")) {
        // This is an asset
        if (m_includeListEnabled) {
            if (!item->dataColumn(AssetTreeModel::IncludeListCol).toBool()) {
                return false;
            }
        }
    } else {
        // In that case, we have a category. We hide it if it does not have children.
        // This re-evaluates children that the proxy will evaluate again as
        // their own rows; that is only acceptable because applyAll() is now
        // cache-backed (see filterName()).
        bool accepted = false;
        for (int i = 0; i < sourceModel()->rowCount(row) && !accepted; ++i) {
            accepted = filterAcceptsRow(i, row);
        }
        return accepted;
    }
    return applyAll(item);
}

bool AssetFilter::isVisible(const QModelIndex &sourceIndex)
{
    auto parent = sourceModel()->parent(sourceIndex);
    if (sourceIndex.row() < 0) {
        return false;
    }
    return filterAcceptsRow(sourceIndex.row(), parent);
}

bool AssetFilter::applyAll(std::shared_ptr<TreeItem> item) const
{
    return filterName(item);
}

QModelIndex AssetFilter::getNextChild(const QModelIndex &current)
{
    QModelIndex nextItem = current.sibling(current.row() + 1, current.column());
    if (!nextItem.isValid()) {
        QModelIndex folder = index(current.parent().row() + 1, 0, QModelIndex());
        if (!folder.isValid()) {
            return current;
        }
        while (folder.isValid() && rowCount(folder) == 0) {
            folder = folder.sibling(folder.row() + 1, folder.column());
        }
        if (folder.isValid() && rowCount(folder) > 0) {
            return index(0, current.column(), folder);
        }
        nextItem = current;
    }
    return nextItem;
}

QModelIndex AssetFilter::getPreviousChild(const QModelIndex &current)
{
    QModelIndex nextItem = current.sibling(current.row() - 1, current.column());
    if (!nextItem.isValid()) {
        QModelIndex folder = index(current.parent().row() - 1, 0, QModelIndex());
        if (!folder.isValid()) {
            return current;
        }
        while (folder.isValid() && rowCount(folder) == 0) {
            folder = folder.sibling(folder.row() - 1, folder.column());
        }
        if (folder.isValid() && rowCount(folder) > 0) {
            return index(rowCount(folder) - 1, current.column(), folder);
        }
        nextItem = current;
    }
    return nextItem;
}

QModelIndex AssetFilter::firstVisibleItem(const QModelIndex &current)
{
    if (current.isValid() && isVisible(mapToSource(current))) {
        return current;
    }
    QModelIndex folder = index(0, 0, QModelIndex());
    if (!folder.isValid()) {
        return current;
    }
    while (folder.isValid() && rowCount(folder) == 0) {
        folder = index(folder.row() + 1, 0, QModelIndex());
    }
    if (rowCount(folder) > 0) {
        return index(0, 0, folder);
    }
    return current;
}

QModelIndex AssetFilter::getCategory(int catRow) const
{
    QModelIndex cat = index(catRow, 0, QModelIndex());
    return cat;
}

QVariantList AssetFilter::getCategories() const
{
    // Categories visible in the proxy. This used to iterate the *source*
    // row count while indexing the proxy, producing invalid indexes for
    // every filtered-out category on each search keystroke.
    QVariantList list;
    list.reserve(rowCount());
    for (int i = 0; i < rowCount(); i++) {
        list << index(i, 0, QModelIndex());
    }
    return list;
}

QModelIndex AssetFilter::getModelIndex(const QModelIndex &current)
{
    QModelIndex sourceIndex = mapToSource(current);
    return sourceIndex; // this returns an integer
}

QModelIndex AssetFilter::getProxyIndex(const QModelIndex &current)
{
    QModelIndex sourceIndex = mapFromSource(current);
    return sourceIndex; // this returns an integer
}
