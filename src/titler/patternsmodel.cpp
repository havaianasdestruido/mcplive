/*
    Kdenlive TitleClip Pattern
    SPDX-FileCopyrightText: 2020 Rafał Lalik <rafallalik@gmail.com>

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "patternsmodel.h"
#include "titledocument.h"

#include <QGraphicsItem>
#include <QGraphicsScene>
#include <QIODevice>
#include <QPainter>

PatternsModel::PatternsModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

QVariant PatternsModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= patterns.size() || index.row() >= pixmaps.size()) return QVariant();

    if (role == Qt::DecorationRole) {
        if (scaledPixmaps.size() != pixmaps.size()) {
            scaledPixmaps.resize(pixmaps.size());
        }
        QPixmap &scaled = scaledPixmaps[index.row()];
        if (scaled.isNull()) {
            scaled = pixmaps[index.row()].scaled(m_tileSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
        return scaled;
    }
    else if (role == Qt::SizeHintRole)
        return m_tileSize;
    else if (role == Qt::UserRole)
        return patterns.value(index.row());

    return QVariant();
}

int PatternsModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : patterns.size();
}

void PatternsModel::addScene(const QString &pattern)
{
    int row = patterns.size();
    beginInsertRows(QModelIndex(), row, row);

    patterns.append(pattern);
    pixmaps.append(paintScene(pattern));
    scaledPixmaps.clear();
    ++modified_counter;

    endInsertRows();
}

QPixmap PatternsModel::paintScene(const QString &pattern)
{
    QDomDocument doc;
    doc.setContent(pattern);

    QList<QGraphicsItem *> items;
    int width = 0, height = 0, duration = 0, missing = 0;
    TitleDocument::loadFromXml(QString(), doc, items, width, height, nullptr, nullptr, nullptr, &duration, missing);

    if (width <= 0 || height <= 0) {
        // Malformed/old pattern without a frame size.
        width = 320;
        height = 180;
    }
    width = qBound(1, width, 8192);
    height = qBound(1, height, 8192);
    QGraphicsScene scene(0, 0, width, height);

    if (bkg) {
        auto *bkg_frame = new QGraphicsPixmapItem();
        bkg_frame->setTransform(bkg->transform());
        bkg_frame->setZValue(bkg->zValue());
        bkg_frame->setPixmap(bkg->pixmap());
        scene.addItem(bkg_frame);
    }
    for (QGraphicsItem *item : std::as_const(items)) {
        scene.addItem(item);
    }

    QPixmap pxm(qMax(width, 1), qMax(height, 1));
    QPainter painter(&pxm);
    painter.setRenderHint(QPainter::Antialiasing);
    scene.render(&painter);

    return pxm;
}

void PatternsModel::repaintScenes()
{
    if (patterns.isEmpty()) {
        return;
    }
    pixmaps.resize(patterns.size());
    for (int i = 0; i < patterns.size(); ++i) {
        pixmaps[i] = paintScene(patterns[i]);
    }
    scaledPixmaps.clear();

    Q_EMIT dataChanged(index(0), index(patterns.size() - 1));
}

void PatternsModel::removeScene(const QModelIndex &index)
{
    if (!index.isValid() || index.row() < 0 || index.row() >= patterns.size()) {
        return;
    }
    beginRemoveRows(QModelIndex(), index.row(), index.row());

    patterns.remove(index.row());
    pixmaps.remove(index.row());
    scaledPixmaps.clear();

    ++modified_counter;

    endRemoveRows();
}

void PatternsModel::removeAll()
{
    if (patterns.isEmpty()) {
        return;
    }
    beginRemoveRows(QModelIndex(), 0, patterns.size() - 1);

    patterns.clear();
    pixmaps.clear();
    scaledPixmaps.clear();

    ++modified_counter;

    endRemoveRows();
}

QByteArray PatternsModel::serialize()
{
    QByteArray encodedData;
    QDataStream stream(&encodedData, QIODevice::WriteOnly);

    for (const auto &p : std::as_const(patterns)) {
        stream << p;
    }
    modified_counter = 0;

    return encodedData;
}

void PatternsModel::deserialize(const QByteArray &data)
{
    removeAll();

    QByteArray ba = data;
    QDataStream stream(&ba, QIODevice::ReadOnly);
    // Corrupt config data: a bogus length prefix must not drive a huge
    // allocation or an unbounded pattern list, and a truncated stream
    // must stop instead of adding empty patterns forever.
    while (!stream.atEnd() && patterns.size() < 1000) {
        QString p;
        stream >> p;
        if (stream.status() != QDataStream::Ok || p.size() > 10 * 1024 * 1024) {
            break;
        }
        addScene(p);
    }
    modified_counter = 0;
}
