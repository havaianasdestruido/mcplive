/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QHash>
#include <QObject>
#include <QPixmap>
#include <QString>

/** @class AssetIconProvider
    @brief \@todo Describe class AssetIconProvider
    @todo Describe class AssetIconProvider
 */
class AssetIconProvider : public QObject
{
public:
    explicit AssetIconProvider(bool effect, QObject *parent);
    const QPixmap makePixmap(const QString &effectName);

private:
    bool m_effect;
    /** @brief Generated icons, keyed by the same "category/type/letter"
     * string the model builds. DecorationRole is queried for every visible
     * row on every repaint/scroll, and each miss used to allocate a pixmap,
     * build a font and paint shape+letter from scratch. The distinct icon
     * set is tiny (categories x types x first letters), so this stays small;
     * it is cleared wholesale if it ever grows past a generous bound. */
    QHash<QString, QPixmap> m_cache;
};
