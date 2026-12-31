/*
    SPDX-FileCopyrightText: 2010 Simon Andreas Eugster <simon.eu@gmail.com>
    This file is part of kdenlive. See www.kdenlive.org.

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "waveformgenerator.h"

#include <cmath>
#include <cstring>

#include <QDebug>
#include <QElapsedTimer>
#include <QImage>
#include <QPainter>
#include <QPalette>
#include <QSize>
#include <vector>

#define CHOP255(a) int((255) < (a) ? (255) : (a))

const uchar WaveformGenerator::distBorder(2);

WaveformGenerator::WaveformGenerator() = default;

WaveformGenerator::~WaveformGenerator() = default;

QImage WaveformGenerator::calculateWaveform(const QSize &waveformSize, qreal scalingFactor, const QImage &image, const WaveformGenerator::PaintMode paintMode,
                                            bool drawAxis, ITURec rec, uint accelFactor)
{
    // Q_ASSERT vanishes in release; accelFactor==0 divided/moduloed by zero below.
    if (accelFactor < 1) {
        accelFactor = 1;
    }

    // QTime time;
    // time.start();

    QSize scaledWaveformSize = waveformSize * scalingFactor;
    // Calculate the actual scope area dimensions (excluding borders); the widget can be resized smaller than the borders
    const int scopeWidth = int(scaledWaveformSize.width() - 2 * (distBorder * scalingFactor));
    const int scopeHeight = int(scaledWaveformSize.height() - 2 * (distBorder * scalingFactor));
    if (scopeWidth <= 0 || scopeHeight <= 0 || waveformSize.width() <= 2 * distBorder || waveformSize.height() <= 2 * distBorder || image.width() <= 0 ||
        image.height() <= 0) {
        return QImage();
    }

    QImage wave(scaledWaveformSize, QImage::Format_ARGB32);
    wave.setDevicePixelRatio(scalingFactor);

    QPainter davinci;
    bool ok = davinci.begin(&wave);
    if (!ok) {
        qDebug() << "Could not initialise QPainter for Waveform.";
        return wave;
    }

    const uint iw = uint(image.width());
    const auto totalPixels = image.width() * image.height();

    const uint scopeW = uint(scopeWidth);
    const uint scopeH = uint(scopeHeight);
    const uint scopeWLogicalPixels = waveformSize.width() - 2 * distBorder;
    const uint scopeHLogicalPixels = waveformSize.height() - 2 * distBorder;

    // One flat allocation instead of scopeW separate vectors per frame.
    // Layout is column-major ([x * scopeH + y]) as before.
    std::vector<uint> waveValues(size_t(scopeW) * size_t(scopeH), 0);

    // Number of input pixels that will fall on one scope pixel.
    // Must be a float because the acceleration factor can be high, leading to <1 expected px per px.
    const float pixelDepth = float(totalPixels / accelFactor) / (scopeW * scopeH);
    const float gain = 255.f / (8 * pixelDepth);

    // Subtract 1 from sizes because we start counting from 0.
    // Not doing it would result in attempts to paint outside of the image.
    const float hPrediv = (scopeH - 1) / 255.f;
    const float wPrediv = (scopeW - 1) / float(iw - 1);

    // Walk row by row instead of a flat index: the sampled pixels are the
    // same ones (flat indices 0, accelFactor, 2 * accelFactor, ...; the
    // per-row start offset keeps the sampling phase across rows), but this
    // avoids a modulo and a division per sampled pixel.
    const ScopePixelReader reader(image);
    for (int y = 0; y < image.height(); ++y) {
        const uchar *line = reader.scanLine(y);
        const uint rowStart = uint(y) * iw;
        const uint remainder = rowStart % accelFactor;
        const uint firstX = remainder == 0 ? 0 : accelFactor - remainder;
        for (uint x = firstX; x < iw; x += accelFactor) {
            int red, green, blue;
            reader.rgb(line, int(x), y, red, green, blue);

            float dY, dx, dy;

            if (rec == ITURec::Rec_601) {
                // CIE 601 Luminance
                dY = REC_601_R * red + REC_601_G * green + REC_601_B * blue;
            } else {
                // CIE 709 Luminance
                dY = REC_709_R * red + REC_709_G * green + REC_709_B * blue;
            }
            // dY is on [0,255] now.

            dy = dY * hPrediv;
            dx = float(x) * wPrediv;
            waveValues[size_t(dx) * scopeH + size_t(dy)]++;
        }
    }

    // Fill background of the parade with "dark2" color from AbstractScopeWidget instead of themes base color as the different paint modes are optimized
    // for a dark background.
    QColor darkBackground(25, 25, 23, 255);
    // Fill color for the border around the scope
    QColor waveformBorderColor = darkBackground.lighter(120);

    // Fill the entire area with border color first
    wave.fill(waveformBorderColor);
    // Fill the actual scope area with dark background
    davinci.fillRect(QRect(distBorder, distBorder, scopeWLogicalPixels, scopeHLogicalPixels), darkBackground);

    QRgb darkBackgroundRgb = darkBackground.rgb();

    // End the painter before writing pixels directly into the scan lines
    // (setPixel while a QPainter is active on the image was the old path);
    // it is restarted below for the axis. Bounds are clamped to the image
    // exactly where setPixel would have clipped (only reachable with a
    // scaling factor below 1, but the direct writes must stay in range).
    davinci.end();
    uchar *const bits = wave.bits();
    const qsizetype bytesPerLine = wave.bytesPerLine();
    const int iCount = qMin(int(scopeW), wave.width() - int(distBorder));
    const int jBegin = qMax(0, int(scopeH) + int(distBorder) - wave.height());
    const int jEnd = qMin(int(scopeH), int(scopeH) + int(distBorder));
    const auto putPixel = [&](int i, int j, QRgb value) {
        std::memcpy(bits + (int(scopeH) + int(distBorder) - j - 1) * bytesPerLine + 4 * (i + int(distBorder)), &value, sizeof(value));
    };

    switch (paintMode) {
    case PaintMode_Green:
        for (int i = 0; i < iCount; ++i) {
            for (int j = jBegin; j < jEnd; ++j) {
                const uint count = waveValues[size_t(i) * scopeH + size_t(j)];
                if (count == 0) {
                    // value and all logs are 0, alpha is 0: the result is
                    // exactly the dark background colour.
                    putPixel(i, j, darkBackgroundRgb);
                    continue;
                }
                // Logarithmic scale. Needs fine tuning by hand, but looks great.
                float value = gain * float(count);
                float logValue = value > 0.0f ? logf(value) : 0.0f;

                float rValue = 0.1f * value;
                float gValue = value;
                float bValue = 0.25f * value;

                float logR = rValue > 0.0f ? logf(rValue) : 0.0f;
                float logG = gValue > 0.0f ? logf(gValue) : 0.0f;
                float logB = bValue > 0.0f ? logf(bValue) : 0.0f;

                int alpha = CHOP255(64 * logValue);
                int inv_alpha = 255 - alpha;
                putPixel(i, j,
                         qRgba(CHOP255((qRed(darkBackgroundRgb) * inv_alpha + 52 * logR * alpha) / 255),
                               CHOP255((qGreen(darkBackgroundRgb) * inv_alpha + 52 * logG * alpha) / 255),
                               CHOP255((qBlue(darkBackgroundRgb) * inv_alpha + 52 * logB * alpha) / 255), 255));
            }
        }
        break;
    case PaintMode_Yellow:
        for (int i = 0; i < iCount; ++i) {
            for (int j = jBegin; j < jEnd; ++j) {
                const uint count = waveValues[size_t(i) * scopeH + size_t(j)];
                if (count == 0) {
                    putPixel(i, j, darkBackgroundRgb);
                    continue;
                }
                int alpha = CHOP255(gain * float(count));
                int inv_alpha = 255 - alpha;
                putPixel(i, j,
                         qRgba(CHOP255((qRed(darkBackgroundRgb) * inv_alpha + 255 * alpha) / 255),
                               CHOP255((qGreen(darkBackgroundRgb) * inv_alpha + 242 * alpha) / 255),
                               CHOP255((qBlue(darkBackgroundRgb) * inv_alpha + 0 * alpha) / 255), 255));
            }
        }
        break;
    default: // White mode
        for (int i = 0; i < iCount; ++i) {
            for (int j = jBegin; j < jEnd; ++j) {
                const uint count = waveValues[size_t(i) * scopeH + size_t(j)];
                if (count == 0) {
                    putPixel(i, j, darkBackgroundRgb);
                    continue;
                }
                int alpha = CHOP255(2.f * gain * float(count));
                int inv_alpha = 255 - alpha;
                putPixel(i, j,
                         qRgba(CHOP255((qRed(darkBackgroundRgb) * inv_alpha + 255 * alpha) / 255),
                               CHOP255((qGreen(darkBackgroundRgb) * inv_alpha + 255 * alpha) / 255),
                               CHOP255((qBlue(darkBackgroundRgb) * inv_alpha + 255 * alpha) / 255), 255));
            }
        }
        break;
    }

    if (drawAxis) {
        davinci.begin(&wave);
        if (paintMode != PaintMode_Green) {
            davinci.setPen(QPen(QColor(150, 255, 200, 32), 1));
        } else {
            // opposite color of the greenish base color we're using above (#005200);
            davinci.setPen(QPen(QColor(255, 255 - 52, 255, 32), 1));
        }
        for (int i = 0; i <= 10; ++i) {
            int dy = distBorder + int(i / 10.f * (scopeHLogicalPixels - 1));
            davinci.drawLine(distBorder, dy, scopeWLogicalPixels, dy);
        }
    }

    // uint diff = time.elapsed();
    // Q_EMIT signalCalculationFinished(wave, diff);

    return wave;
}
#undef CHOP255
