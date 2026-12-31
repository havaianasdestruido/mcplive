/*
SPDX-FileCopyrightText: 2016 Jean-Baptiste Mardelle <jb@kdenlive.org>
This file is part of Kdenlive. See www.kdenlive.org.

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QImage>
#include <QMap>
#include <QUrl>

namespace Mlt {
class Producer;
class Frame;
} // namespace Mlt

namespace KThumb {
QPixmap getImage(const QUrl &url, int width, int height = -1);
QPixmap getImage(const QUrl &url, int frame, int width, int height = -1, QMap<QString, QString> params = QMap<QString, QString>());
QPixmap getImageWithParams(const QUrl &url, QMap<QString, QString> params, int width, int height = -1);
QImage getFrame(Mlt::Producer *producer, int framepos, int width, int height, int displayWidth = 0);
QImage getFrame(Mlt::Producer &producer, int framepos, int width, int height, int displayWidth = 0);
QImage getFrame(Mlt::Frame *frame, int width = 0, int height = 0, int scaledWidth = 0);
/** Like getFrame(producer, ...) but returns Format_RGB32 directly:
 *  one RGBA8888->RGB32 conversion instead of RGBA8888->ARGB32 here
 *  plus a second ARGB32->RGB32 in the caller. For opaque timeline
 *  frames (MCP preview/contact_sheet) that are encoded right after. */
QImage getFrameRgb32(Mlt::Producer *producer, int framepos, int width, int height);
/** @brief Calculates image variance, useful to know if a thumbnail is interesting.
 *  @return an integer between 0 and 100. 0 means no variance, eg. black image while bigger values mean contrasted image
 * */
int imageVariance(const QImage &image);
} // namespace KThumb
