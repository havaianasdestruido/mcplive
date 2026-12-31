/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "asseticonprovider.hpp"
#include "assetlistwidget.hpp"

#include <QFont>
#include <QPainter>

AssetIconProvider::AssetIconProvider(bool effect, QObject *parent)
    : QObject(parent)
    , m_effect(effect)
{
}

const QPixmap AssetIconProvider::makePixmap(const QString &effectName)
{
    const auto cached = m_cache.constFind(effectName);
    if (cached != m_cache.constEnd()) {
        return cached.value();
    }
    QPixmap pix(30, 30);
    if (effectName.isEmpty()) {
        pix.fill(Qt::red);
        return pix;
    }
    QFont ft = QFont();
    // ft.setBold(true);
    ft.setPixelSize(25);
    uint hex = qHash(effectName.section(QLatin1Char('/'), 0, -2));
    QString t = QStringLiteral("#") + QString::number(hex, 16).toUpper().left(6);
    QColor col(t);
    bool isAudio = false;
    bool isCustom = false;
    bool isGroup = false;
    AssetListType::AssetType type = AssetListType::AssetType(effectName.section(QLatin1Char('/'), -2, -2).toInt());
    if (m_effect) {
        isAudio = AssetListWidget::isAudioType(type);
        isCustom = AssetListWidget::isCustomType(type);
        if (isCustom) {
            // isGroup = EffectsRepository::get()->isGroup(effectId);
        }
    } else {
        isAudio = (type == AssetListType::AssetType::AudioComposition) || (type == AssetListType::AssetType::AudioTransition);
    }
    QPainter p;
    if (isCustom) {
        pix.fill(Qt::transparent);
        p.begin(&pix);
        p.setPen(Qt::NoPen);
        p.setBrush(isGroup ? Qt::magenta : Qt::red);
        p.drawRoundedRect(pix.rect(), 4, 4);
        p.setPen(QPen());
    } else if (isAudio) {
        pix.fill(Qt::transparent);
        p.begin(&pix);
        p.setPen(Qt::NoPen);
        p.setBrush(col);
        p.drawEllipse(pix.rect());
        p.setPen(QPen());
    } else {
        pix.fill(col);
        p.begin(&pix);
    }
    p.setFont(ft);
    if (!effectName.isEmpty()) {
        p.drawText(pix.rect(), Qt::AlignCenter, effectName.at(effectName.length() - 1));
    }
    p.end();
    if (m_cache.size() > 1024) {
        m_cache.clear();
    }
    m_cache.insert(effectName, pix);
    return pix;
}
