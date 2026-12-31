/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "assettreemodel.hpp"
#include "abstractmodel/treeitem.hpp"
#include "effects/effectsrepository.hpp"
#include "transitions/transitionsrepository.hpp"
#include <QIcon>

AssetTreeModel::AssetTreeModel(QObject *parent)
    : AbstractTreeModel(parent)
{
}

QHash<int, QByteArray> AssetTreeModel::roleNames() const
{
    QHash<int, QByteArray> roles;
    roles[IdRole] = "identifier";
    roles[NameRole] = "name";
    roles[FavoriteRole] = "favorite";
    roles[TypeRole] = "type";
    return roles;
}

QString AssetTreeModel::getName(const QModelIndex &index) const
{
    if (!index.isValid()) {
        return QString();
    }
    std::shared_ptr<TreeItem> item = getItemById(int(index.internalId()));
    if (item->depth() == 1) {
        return item->dataColumn(0).toString();
    }
    return item->dataColumn(AssetTreeModel::NameCol).toString();
}

Qt::ItemFlags AssetTreeModel::flags(const QModelIndex &index) const
{
    if (!index.isValid()) return Qt::ItemFlags();
    std::shared_ptr<TreeItem> item = getItemById(int(index.internalId()));
    if (item->dataColumn(AssetTreeModel::IdCol).toString() == QLatin1String("root")) {
        return Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    }
    return Qt::ItemIsDragEnabled | Qt::ItemIsEnabled | Qt::ItemIsSelectable;
}

bool AssetTreeModel::isFavorite(const QModelIndex &index, bool isEffect) const
{
    if (!index.isValid()) {
        return false;
    }
    std::shared_ptr<TreeItem> item = getItemById(int(index.internalId()));
    if (isEffect && item->depth() == 1) {
        return false;
    }
    return item->dataColumn(AssetTreeModel::FavCol).toBool();
}

QString AssetTreeModel::getDescription(bool isEffect, const QModelIndex &index) const
{
    if (!index.isValid()) {
        return QString();
    }
    std::shared_ptr<TreeItem> item = getItemById(int(index.internalId()));
    if (isEffect && item->depth() == 1) {
        return QString();
    }
    auto id = item->dataColumn(AssetTreeModel::IdCol).toString();
    if (isEffect && EffectsRepository::get()->exists(id)) {
        return EffectsRepository::get()->getDescription(id);
    }
    if (!isEffect && TransitionsRepository::get()->exists(id)) {
        return TransitionsRepository::get()->getDescription(id);
    }
    return QString();
}

QVariant AssetTreeModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid()) {
        return QVariant();
    }

    std::shared_ptr<TreeItem> item = getItemById(int(index.internalId()));
    Q_ASSERT(item);
    switch (role) {
    case IdRole:
        return item->dataColumn(AssetTreeModel::IdCol);
    case FavoriteRole:
        return item->dataColumn(AssetTreeModel::FavCol);
    case TypeRole:
        return item->dataColumn(AssetTreeModel::TypeCol);
    case NameRole:
    case Qt::ToolTipRole:
    case Qt::DisplayRole:
        return item->dataColumn(AssetTreeModel::NameCol);
    case IncludeListRole:
        return item->dataColumn(AssetTreeModel::IncludeListCol);
    case TenBitRole:
        return item->dataColumn(AssetTreeModel::TenBitCol);
    case Qt::DecorationRole: {
        // Queried for every visible row on every repaint/scroll: fetch each
        // column once and build the icon-provider key in a single allocation.
        // The pixmap itself is cached inside AssetIconProvider.
        const QString name = item->dataColumn(AssetTreeModel::NameCol).toString();
        if (name.isEmpty() || item->dataColumn(AssetTreeModel::IdCol).toString() == QLatin1String("root")) {
            return QIcon();
        }
        if (auto pt = item->parentItem().lock()) {
            const QString category = pt->dataColumn(AssetTreeModel::NameCol).toString();
            QString key;
            key.reserve(category.size() + 8);
            key.append(category);
            key.append(QLatin1Char('/'));
            key.append(QString::number(item->dataColumn(AssetTreeModel::TypeCol).toInt()));
            key.append(QLatin1Char('/'));
            key.append(name.at(0).toUpper());
            return QIcon(m_assetIconProvider->makePixmap(key));
        }
        return QIcon();
    }
    default:
        return QVariant();
    }
}
