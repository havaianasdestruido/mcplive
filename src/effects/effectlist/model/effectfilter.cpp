/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "effectfilter.hpp"
#include "abstractmodel/treeitem.hpp"
#include "assets/assetlist/model/assettreemodel.hpp"
#include "effecttreemodel.hpp"
#include "kdenlivesettings.h"
#include <KLocalizedString>

EffectFilter::EffectFilter(QObject *parent)
    : AssetFilter(parent)
    , m_tenBitFilterActive(KdenliveSettings::effectsFilter() && KdenliveSettings::tenbitpipeline())
{
}

void EffectFilter::refreshTenBitFilter()
{
    m_tenBitFilterActive = KdenliveSettings::effectsFilter() && KdenliveSettings::tenbitpipeline();
    // Filter only: invalidate() also throws away the sort order and
    // pays a full locale-collation re-sort for a visibility toggle.
    invalidateFilter();
}

void EffectFilter::setFilterType(bool enabled, AssetListType::AssetType type)
{
    if (enabled == m_type_enabled && type == m_type_value && m_deprecatedResolved) {
        return;
    }
    beginFilterChange();
    m_type_enabled = enabled;
    m_type_value = type;
    if (!m_deprecatedResolved) {
        getDeprecatedCategory();
    }
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
}

bool EffectFilter::lessThan(const QModelIndex &left, const QModelIndex &right) const
{
    // Deprecated category last; check before fetching any strings.
    if (left == m_deprecatedCategory) {
        return false;
    } else if (right == m_deprecatedCategory) {
        return true;
    }
    return AssetFilter::lessThan(left, right);
}

void EffectFilter::reloadFilterOnFavorite()
{
    if (m_type_enabled && m_type_value == AssetListType::AssetType::Favorites) {
        beginFilterChange();
        endFilterChange(QSortFilterProxyModel::Direction::Rows);
    }
}

bool EffectFilter::filterType(const std::shared_ptr<TreeItem> &item) const
{
    auto itemType = item->dataColumn(AssetTreeModel::TypeCol).value<AssetListType::AssetType>();
    if (itemType == AssetListType::AssetType::Hidden) {
        return false;
    }
    if (!m_type_enabled) {
        return true;
    }
    if (m_type_value == AssetListType::AssetType::Favorites) {
        return item->dataColumn(AssetTreeModel::FavCol).toBool();
    }
    if (m_type_value == AssetListType::AssetType::Preferred) {
        return item->dataColumn(AssetTreeModel::PreferredCol).toBool();
    }
    if (m_type_value == AssetListType::AssetType::Custom) {
        return itemType == m_type_value || itemType == AssetListType::AssetType::CustomAudio || itemType == AssetListType::TemplateCustom ||
               itemType == AssetListType::TemplateCustomAudio;
    }
    if (m_type_value == AssetListType::AssetType::Video) {
        return itemType == m_type_value || itemType == AssetListType::AssetType::Custom || itemType == AssetListType::Template ||
               itemType == AssetListType::TemplateCustom;
    }
    if (m_type_value == AssetListType::AssetType::Audio) {
        return itemType == m_type_value || itemType == AssetListType::AssetType::CustomAudio || itemType == AssetListType::TemplateAudio ||
               itemType == AssetListType::TemplateCustomAudio;
    }
    return itemType == m_type_value;
}

bool EffectFilter::applyAll(std::shared_ptr<TreeItem> item) const
{
    // Cheapest checks first; this runs for every effect on every keystroke
    // (twice, via the category recursion in AssetFilter). Semantics are
    // unchanged, including the Preferred search path skipping filterType().
    const bool searching = !m_name_value.isEmpty();
    if (!(searching && m_type_value == AssetListType::AssetType::Preferred) && !filterType(item)) {
        return false;
    }
    if (m_tenBitFilterActive &&
        item->dataColumn(AssetTreeModel::IdCol).toString() != QLatin1String("root")) {
        if (!item->dataColumn(AssetTreeModel::TenBitCol).toBool()) {
            return false;
        }
    }
    return !searching || filterName(item);
}

void EffectFilter::getDeprecatedCategory()
{
    m_deprecatedResolved = true;
    const QString deprecatedName = i18n("Deprecated");
    auto *model = static_cast<AbstractTreeModel *>(sourceModel());
    for (int i = 0; i < sourceModel()->rowCount(); i++) {
        QModelIndex row = sourceModel()->index(i, 0, QModelIndex());
        std::shared_ptr<TreeItem> item = model->getItemById(int(row.internalId()));
        if (item->dataColumn(AssetTreeModel::NameCol).toString() == deprecatedName) {
            m_deprecatedCategory = row;
            break;
        }
    }
}
