/*
SPDX-FileCopyrightText: 2014 Jean-Baptiste Mardelle <jb@kdenlive.org>
This file is part of Kdenlive. See www.kdenlive.org.

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "projectsortproxymodel.h"
#include "abstractprojectitem.h"
#include "projectitemmodel.h"

#include <QItemSelectionModel>

ProjectSortProxyModel::ProjectSortProxyModel(QObject *parent)
    : QSortFilterProxyModel(parent)
{
    m_collator.setLocale(QLocale()); // Locale used for sorting → OK
    m_collator.setCaseSensitivity(Qt::CaseInsensitive);
    m_collator.setNumericMode(true);
    m_selection = new QItemSelectionModel(this);
    connect(m_selection, &QItemSelectionModel::selectionChanged, this, &ProjectSortProxyModel::onCurrentRowChanged);
    setDynamicSortFilter(true);
}

void ProjectSortProxyModel::setSourceModel(QAbstractItemModel *sourceModel)
{
    if (sourceModel != nullptr && sourceModel != this->sourceModel()) {
        // Connect the cache invalidation BEFORE the base class connects its
        // own slots in QSortFilterProxyModel::setSourceModel(): on any
        // source change our cache is cleared first, then the proxy
        // re-evaluates rows against fresh data. DirectConnection (same
        // thread) preserves that order.
        auto clear = [this]() { clearSubtreeCache(); };
        connect(sourceModel, &QAbstractItemModel::dataChanged, this, clear, Qt::DirectConnection);
        connect(sourceModel, &QAbstractItemModel::rowsInserted, this, clear, Qt::DirectConnection);
        connect(sourceModel, &QAbstractItemModel::rowsRemoved, this, clear, Qt::DirectConnection);
        connect(sourceModel, &QAbstractItemModel::rowsMoved, this, clear, Qt::DirectConnection);
        connect(sourceModel, &QAbstractItemModel::layoutChanged, this, clear, Qt::DirectConnection);
        connect(sourceModel, &QAbstractItemModel::modelReset, this, clear, Qt::DirectConnection);
    }
    clearSubtreeCache();
    QSortFilterProxyModel::setSourceModel(sourceModel);
}

namespace {
// The proxy's source is always the ProjectItemModel. Fetching the item once
// (one model-lock acquisition) and reading its fields directly replaces up
// to six sourceModel()->data() calls per row, each taking the lock and
// boxing a QVariant.
std::shared_ptr<AbstractProjectItem> binItem(const QAbstractItemModel *source, const QModelIndex &index)
{
    auto *model = static_cast<const ProjectItemModel *>(source);
    return model != nullptr ? model->getBinItemByIndex(index) : nullptr;
}
} // namespace

// Responsible for item sorting!
bool ProjectSortProxyModel::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const
{
    // Fast path: with no active filter every row is accepted. This is the
    // common case (dynamicSortFilter re-evaluates rows on every insert and
    // data change), so avoid any sourceModel()->data() call here: each one
    // takes the bin model lock.
    if (m_searchString.isEmpty() && m_searchTag.isEmpty() && m_searchType.isEmpty() && m_searchRating.isEmpty() && m_usageFilter == UsageFilter::All) {
        return true;
    }
    // Accept if the item itself or any descendant is accepted on its own
    // merits (memoized per item, see subtreeAccepted).
    return subtreeAccepted(sourceModel()->index(sourceRow, 0, sourceParent));
}

bool ProjectSortProxyModel::subtreeAccepted(const QModelIndex &sourceIndex) const
{
    if (!sourceIndex.isValid()) {
        return false;
    }
    const quintptr key = sourceIndex.internalId();
    auto cached = m_subtreeCache.find(key);
    if (cached != m_subtreeCache.end()) {
        return cached->second;
    }
    bool accepted = filterAcceptsRowItself(binItem(sourceModel(), sourceIndex));
    if (!accepted) {
        const int childCount = sourceModel()->rowCount(sourceIndex);
        for (int i = 0; i < childCount; ++i) {
            if (subtreeAccepted(sourceModel()->index(i, 0, sourceIndex))) {
                accepted = true;
                break;
            }
        }
    }
    m_subtreeCache.emplace(key, accepted);
    return accepted;
}

bool ProjectSortProxyModel::filterAcceptsRowItself(const std::shared_ptr<AbstractProjectItem> &item) const
{
    if (!item) {
        return false;
    }
    // All active filters must match (AND). Fields are read directly from
    // the item; the values are exactly what the corresponding source
    // columns returned (see ProjectItemModel::mapToColumn / getData):
    // usage text, rating, clip type, tags, name, description, date.
    if (m_usageFilter != UsageFilter::All) {
        // Usage text is "", "3" or "sequence|total".
        // (toInt() on "3|5" fails and yields 0, which used to make every
        // partially-used clip look unused.)
        const QString &usage = item->usageText();
        const qsizetype separator = usage.indexOf(QLatin1Char('|'));
        const int usageCount = usage.isEmpty() ? 0 : (separator < 0 ? usage.toInt() : QStringView(usage).left(separator).toInt());
        if ((usageCount > 0 && m_usageFilter == UsageFilter::Unused) || (usageCount == 0 && m_usageFilter == UsageFilter::Used)) {
            return false;
        }
    }
    if (!m_searchRating.isEmpty() && !m_searchRating.contains(int(item->rating()))) {
        return false;
    }
    if (!m_searchType.isEmpty() && !m_searchType.contains(int(item->clipType()))) {
        return false;
    }
    if (!m_searchTag.isEmpty()) {
        const QString &tagData = item->tags();
        bool found = false;
        for (const QString &tag : m_searchTag) {
            if (tag == QLatin1Char('#')) {
                // a single # means we are looking for clips without tags
                if (tagData.isEmpty()) {
                    found = true;
                    break;
                }
            } else if (tagData.contains(tag, Qt::CaseInsensitive)) {
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    if (m_searchString.isEmpty()) {
        return true;
    }
    if (item->name().contains(m_searchString, Qt::CaseInsensitive) || item->description().contains(m_searchString, Qt::CaseInsensitive)) {
        return true;
    }
    // Date: formatting a QDateTime per row per keystroke is the most
    // expensive check here, and its string form only contains digits and
    // "-:T.+Z" style separators, so skip it when the search text contains
    // any other character (the overwhelmingly common case). The string
    // form matches what the date column's QVariant::toString() produced.
    for (const QChar c : m_searchString) {
        if (!c.isDigit() && c != QLatin1Char('-') && c != QLatin1Char(':') && c != QLatin1Char('T') && c != QLatin1Char('t') && c != QLatin1Char('.') &&
            c != QLatin1Char('+') && c != QLatin1Char('Z') && c != QLatin1Char('z') && c != QLatin1Char(' ')) {
            return false;
        }
    }
    return QVariant(item->date()).toString().contains(m_searchString, Qt::CaseInsensitive);
}

bool ProjectSortProxyModel::lessThan(const QModelIndex &left, const QModelIndex &right) const
{
    if (left.internalId() == right.internalId()) {
        return false;
    }
    // Sorting 20k rows runs ~340k comparisons; the old body made 4-6
    // sourceModel()->data() calls per comparison (lock + QVariant each).
    // Fetch each item once and read fields directly. The sort column's
    // value still comes from getData() so every column keeps its exact
    // QVariant type and ordering (date / int / collator on string).
    const std::shared_ptr<AbstractProjectItem> leftItem = binItem(sourceModel(), left);
    const std::shared_ptr<AbstractProjectItem> rightItem = binItem(sourceModel(), right);
    if (!leftItem || !rightItem) {
        return QSortFilterProxyModel::lessThan(left, right);
    }
    const int leftType = leftItem->itemType();
    const int rightType = rightItem->itemType();
    if (leftType == rightType) {
        // Special case, sequences folder always at top
        if (leftType == AbstractProjectItem::FolderItem) {
            if (leftItem->getData(AbstractProjectItem::SequenceFolder).toBool()) {
                return true;
            }
            if (rightItem->getData(AbstractProjectItem::SequenceFolder).toBool()) {
                return false;
            }
        }
        // Let the normal alphabetical sort happen. left/right already carry
        // the sort column; map it to the item data type the model serves.
        const auto *model = static_cast<const ProjectItemModel *>(sourceModel());
        const auto dataType = static_cast<AbstractProjectItem::DataType>(model->mapToColumn(left.column()));
        const QVariant leftData = leftItem->getData(dataType);
        const QVariant rightData = rightItem->getData(dataType);
        if (leftData.typeId() == QMetaType::QDateTime) {
            return leftData.toDateTime() < rightData.toDateTime();
        }
        if (leftData.typeId() == QMetaType::Int) {
            return leftData.toInt() < rightData.toInt();
        }
        return m_collator.compare(leftData.toString(), rightData.toString()) < 0;
    }
    if (sortOrder() == Qt::AscendingOrder) {
        return leftType < rightType;
    }
    return leftType > rightType;
}

QItemSelectionModel *ProjectSortProxyModel::selectionModel()
{
    return m_selection;
}

void ProjectSortProxyModel::slotSetSearchString(const QString &str)
{
    if (str == m_searchString) {
        return;
    }
    clearSubtreeCache();
    beginFilterChange();
    m_searchString = str;
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
}

void ProjectSortProxyModel::slotSetFilters(const QStringList &tagFilters, const QList<int> rateFilters, const QList<int> typeFilters, UsageFilter unusedFilter)
{
    if (tagFilters == m_searchTag && rateFilters == m_searchRating && typeFilters == m_searchType && unusedFilter == m_usageFilter) {
        return;
    }
    clearSubtreeCache();
    beginFilterChange();
    m_searchType = typeFilters;
    m_searchRating = rateFilters;
    m_searchTag = tagFilters;
    m_usageFilter = unusedFilter;
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
}

void ProjectSortProxyModel::slotClearSearchFilters()
{
    if (m_searchTag.isEmpty() && m_searchRating.isEmpty() && m_searchType.isEmpty() && m_usageFilter == UsageFilter::All) {
        return;
    }
    clearSubtreeCache();
    beginFilterChange();
    m_searchTag.clear();
    m_searchRating.clear();
    m_searchType.clear();
    m_usageFilter = UsageFilter::All;
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
}

void ProjectSortProxyModel::onCurrentRowChanged(const QItemSelection &current, const QItemSelection &previous)
{
    Q_UNUSED(previous)
    // Warning: the "current" parameter only represents the item that was newly selected, but not all selected items
    QModelIndexList indexes = m_selection->selectedIndexes();
    if (indexes.isEmpty()) {
        // No item selected
        Q_EMIT selectModel(QModelIndex());
        return;
    }
    if (indexes.contains(m_selection->currentIndex())) {
        // Select current item
        Q_EMIT selectModel(m_selection->currentIndex());
    } else {
        QModelIndexList newlySelected = current.indexes();
        if (!newlySelected.isEmpty()) {
            QModelIndex ix = newlySelected.takeLast();
            while (ix.column() != 0 && !newlySelected.isEmpty()) {
                ix = newlySelected.takeLast();
            }
            if (ix.column() == 0) {
                Q_EMIT selectModel(ix);
                return;
            }
        } else {
            if (!indexes.isEmpty()) {
                QModelIndex ix = indexes.takeLast();
                while (ix.column() != 0 && !indexes.isEmpty()) {
                    ix = indexes.takeLast();
                }
                if (ix.column() == 0) {
                    Q_EMIT selectModel(ix);
                    return;
                }
            }
        }
    }
}

void ProjectSortProxyModel::slotDataChanged(const QModelIndex &ix1, const QModelIndex &ix2, const QVector<int> &roles)
{
    Q_EMIT dataChanged(mapFromSource(ix1), mapFromSource(ix2), roles);
}

void ProjectSortProxyModel::selectAll(const QModelIndex &rootIndex)
{
    if (rowCount(rootIndex) == 0 || columnCount(rootIndex) == 0) {
        return;
    }
    QModelIndex topLeft = index(0, 0, rootIndex);
    QModelIndex bottomRight = index(rowCount(rootIndex) - 1, columnCount(rootIndex) - 1, rootIndex);
    QItemSelection selection(topLeft, bottomRight);
    m_selection->select(selection, QItemSelectionModel::Select);
}
