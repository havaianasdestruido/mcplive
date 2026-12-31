/*
    SPDX-FileCopyrightText: 2010 Simon Andreas Eugster <simon.eu@gmail.com>
    This file is part of kdenlive. See www.kdenlive.org.

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/**

  Vectorscope.

  The basis matrix for converting RGB to YUV is
  (in this example for calculating the YUV value of red):

mRgb2Yuv =                       r =

   0.29900   0.58700   0.11400     1.00000
  -0.14741  -0.28939   0.43680  x  0.00000
   0.61478  -0.51480  -0.09998     0.00000

  The resulting YUV value is then drawn on the circle
  using U and V as coordinate values.

  The maximum length of such an UV vector is reached
  for the colors Red and Cyan: 0.632.
  To make optimal use of space in the circle, this value
  can be used for scaling.

  As we are dealing with RGB values in a range of {0,...,255}
  and the conversion values are made for [0,1], we already
  divide the conversion values by 255 previously, e.g. in
  GNU octave.

  The basis matrix for converting RGB to YPbPr is:

mRgb2YPbPr =                        r =

   0.299000   0.587000   0.114000     1.0000
  -0.168736  -0.331264   0.500000  x  0.0000
   0.500000  -0.418688  -0.081312     0.0000

   Note that YUV and YPbPr are not the same.
   * YUV is used for analog transfer of PAL/NTSC
   * YPbPr is used for analog transfer of YCbCr sources
     like DVD/DVB.
   It does _not_ matter for the Vectorscope what color space
   the input video is; The used color space is just a tool
   to visualize the hue. The difference is merely that the
   scope looks slightly different when choosing the respectively
   other color space; The way the Vectorscope works stays the same.

   YCbCr is basically YPbPr for digital use (it is defined
   on a range of {16,219} for Y and {16,240} for Cb/Cr
   components).

  See also:
    http://www.poynton.com/ColorFAQ.html
    https://de.wikipedia.org/wiki/Vektorskop
    https://www.elektroniktutor.de/geraetetechnik/vektskop.html

 */

#include "vectorscopegenerator.h"
#include "colorconstants.h"
#include <cmath>
#include <cstring>

// The maximum distance from the center for any RGB color is 0.63, so
// no need to make the circle bigger than required.
const double SCALING = 1 / .7;

const double VectorscopeGenerator::scaling = 1 / .7;

/**
  Input point is on [-1,1]², 0 being at the center,
  and positive directions are →top/→right.

  Maps to the coordinates used in QImages with the 0 point
  at the top left corner.

 -1          +1
+1+-----------+
  |    +      |
  |  --0++    |
  |    -      |
-1+-----------+
     vvv
   mapped to
      v
  0      x
 0+------+
  |0++   |
  |-     |
  |-     |
 y+------+

  With y:
  1. Scale from [-1,1] to [0,1] with                    y01 := (y+1)/2
  2. Invert (Orientation of the y axis changes) with    y10 := 1-y01
  3. Scale from [1,0] to [height-1,0] with              yy  := (height-1) * y10
  x does not need to be inverted.

 */
QPoint VectorscopeGenerator::mapToCircle(const QSize &targetSize, const QPointF &point) const
{
    return {int((targetSize.width() - 1) * (point.x() + 1) / 2), int((targetSize.height() - 1) * (1 - (point.y() + 1) / 2))};
}

QImage VectorscopeGenerator::calculateVectorscope(const QSize &vectorscopeSize, qreal scalingFactor, const QImage &image, const float &gain,
                                                  const VectorscopeGenerator::PaintMode &paintMode, const VectorscopeGenerator::ColorSpace &colorSpace, bool,
                                                  uint accelFactor) const
{
    if (vectorscopeSize.width() <= 0 || vectorscopeSize.height() <= 0 || image.width() <= 0 || image.height() <= 0) {
        // Invalid size
        return QImage();
    }
    if (accelFactor < 1) { accelFactor = 1; }

    // Prepare the vectorscope data
    const int cw = (vectorscopeSize.width() < vectorscopeSize.height()) ? vectorscopeSize.width() : vectorscopeSize.height();

    // Create base vectorscope without zoom initially
    QImage baseScope = QImage(cw, cw, QImage::Format_ARGB32);
    baseScope.setDevicePixelRatio(scalingFactor);
    baseScope.fill(qRgba(0, 0, 0, 0));

    // Just an average for the number of image pixels per scope pixel.
    const double avgPxPerPx =
        double(image.depth()) / 8 * (image.bytesPerLine() * image.height()) / baseScope.size().width() / baseScope.size().height() / accelFactor;

    // Conversion coefficients selected once instead of per pixel. The
    // values and the order of operations below are exactly the ones the
    // per-pixel switch used, so u/v (and every plotted point) are
    // bit-identical.
    double uR, uG, uB, vR, vG, vB;
    double drV, dgU, dgV, dbU;
    if (colorSpace == VectorscopeGenerator::ColorSpace_YUV) {
        uR = -0.0005781;
        uG = -0.001135;
        uB = 0.001713;
        vR = 0.002411;
        vG = -0.002019;
        vB = -0.0003921;
        drV = 290.8;
        dgU = -100.6;
        dgV = -148;
        dbU = 517.2;
    } else { // ColorSpace_YPbPr
        uR = -0.0006671;
        uG = -0.001299;
        uB = 0.0019608;
        vR = 0.001961;
        vG = -0.001642;
        vB = -0.0003189;
        drV = 357.5;
        dgU = -87.75;
        dgV = -182;
        dbU = 451.9;
    }

    // Green/Green2 increments depend only on the current channel value
    // (0..255) and the per-frame avgPxPerPx: tabulate the exact same
    // expressions once instead of up to 4 double divisions per pixel.
    // avgPxPerPx is 0 only for sub-8-bit input formats, where the old
    // code divided by zero; saturate instead of invoking UB there.
    int greenR[256], greenG[256], greenBA[256], green2R[256], green2BA[256];
    if (paintMode == PaintMode_Green || paintMode == PaintMode_Green2) {
        for (int value = 0; value < 256; ++value) {
            if (avgPxPerPx > 0) {
                greenR[value] = int((255 - value) / (3 * avgPxPerPx));
                greenG[value] = int(20 * (255 - value) / (avgPxPerPx));
                greenBA[value] = int((255 - value) / (avgPxPerPx));
                green2R[value] = int(ceil((255 - value) / (4 * avgPxPerPx)));
                green2BA[value] = int(ceil((255 - value) / (avgPxPerPx)));
            } else {
                greenR[value] = greenG[value] = greenBA[value] = green2R[value] = green2BA[value] = 255 - value;
            }
        }
    }

    // mapToCircle() inlined with the same arithmetic (note it maps into
    // vectorscopeSize, which may be non-square, while the bounds check
    // below is against the square baseScope -- preserved as-is).
    const double sizeWm1 = vectorscopeSize.width() - 1;
    const double sizeHm1 = vectorscopeSize.height() - 1;
    const int scopeW = baseScope.width();
    const int scopeH = baseScope.height();
    uchar *const outBits = baseScope.bits();
    const qsizetype outBytesPerLine = baseScope.bytesPerLine();

    // Walk row by row through ScopePixelReader like the other colour
    // scopes: the sampled pixels are the same ones (flat indices 0,
    // accelFactor, 2 * accelFactor, ...; the per-row start offset keeps
    // the sampling phase across rows), but this avoids a modulo, a
    // division and QImage::pixel()/setPixel() dispatch per sampled
    // pixel. Plotted pixels are written straight into the scan lines
    // of the fresh Format_ARGB32 baseScope.
    const ScopePixelReader reader(image);
    const int iw = image.width();
    for (int y = 0; y < image.height(); ++y) {
        const uchar *line = reader.scanLine(y);
        const uint rowStart = uint(y) * uint(iw);
        const uint remainder = rowStart % accelFactor;
        const int firstX = remainder == 0 ? 0 : int(accelFactor - remainder);
        for (int x = firstX; x < iw; x += int(accelFactor)) {
            int r, g, b, a;
            reader.rgba(line, x, y, r, g, b, a);

            const double u = uR * r + uG * g + uB * b;
            const double v = vR * r + vG * g + vB * b;

            const int ptX = int(sizeWm1 * (SCALING * u + 1) / 2);
            const int ptY = int(sizeHm1 * (1 - (SCALING * v + 1) / 2));
            if (ptX >= scopeW || ptX < 0 || ptY >= scopeH || ptY < 0) {
                // Point lies outside, don't plot it
                continue;
            }
            uchar *const dst = outBits + ptY * outBytesPerLine + 4 * ptX;
            QRgb value;
            switch (paintMode) {
            case PaintMode_YUV:
            case PaintMode_Chroma: {
                // see yuvColorWheel; default Y: lower = darker
                const double dy = paintMode == PaintMode_YUV ? 128 : 200;
                double dr = dy + drV * v;
                double dg = dy + dgU * u + dgV * v;
                double db = dy + dbU * u;
                // YUV clamps to [0, 255]; Chroma deliberately does not
                // clamp before scaling by dmax below (original behaviour,
                // preserved bit-for-bit).
                if (paintMode == PaintMode_YUV) {
                    if (dr < 0) {
                        dr = 0;
                    }
                    if (dg < 0) {
                        dg = 0;
                    }
                    if (db < 0) {
                        db = 0;
                    }
                    if (dr > 255) {
                        dr = 255;
                    }
                    if (dg > 255) {
                        dg = 255;
                    }
                    if (db > 255) {
                        db = 255;
                    }
                }
                if (paintMode == PaintMode_Chroma) {
                    // Scale the RGB values back to max 255
                    double dmax = dr;
                    if (dg > dmax) {
                        dmax = dg;
                    }
                    if (db > dmax) {
                        dmax = db;
                    }
                    dmax = 255 / dmax;
                    dr *= dmax;
                    dg *= dmax;
                    db *= dmax;
                }
                value = qRgba(int(dr), int(dg), int(db), 255);
                break;
            }
            case PaintMode_Original:
                value = qRgba(r, g, b, a);
                break;
            case PaintMode_Green: {
                QRgb px;
                std::memcpy(&px, dst, sizeof(px));
                value = qRgba(qRed(px) + greenR[qRed(px)], qGreen(px) + greenG[qGreen(px)], qBlue(px) + greenBA[qBlue(px)],
                              qAlpha(px) + greenBA[qAlpha(px)]);
                break;
            }
            case PaintMode_Green2: {
                QRgb px;
                std::memcpy(&px, dst, sizeof(px));
                value = qRgba(qRed(px) + green2R[qRed(px)], 255, qBlue(px) + green2BA[qBlue(px)], qAlpha(px) + green2BA[qAlpha(px)]);
                break;
            }
            case PaintMode_Black:
            default: {
                QRgb px;
                std::memcpy(&px, dst, sizeof(px));
                value = qRgba(0, 0, 0, qAlpha(px) + (255 - qAlpha(px)) / 20);
                break;
            }
            }
            std::memcpy(dst, &value, sizeof(value));
        }
    }

    if (gain <= 1.0) {
        // No scaling required, return base scope
        return baseScope;
    }

    // Calculate the region of interest (ROI) in the original (unscaled base) scope
    int cropSize = int(cw / gain);

    // Calculate the center point
    int centerX = baseScope.width() / 2;
    int centerY = baseScope.height() / 2;

    // Calculate the top-left corner of our ROI
    int cropX = centerX - (cropSize / 2);
    int cropY = centerY - (cropSize / 2);

    // Ensure we don't go out of bounds
    cropX = qBound(0, cropX, baseScope.width() - cropSize);
    cropY = qBound(0, cropY, baseScope.height() - cropSize);

    // Crop first to get the ROI
    QImage croppedScope = baseScope.copy(cropX, cropY, cropSize, cropSize);

    // Then scale it up to target size
    QImage scaledScope = croppedScope.scaled(cw, cw, Qt::KeepAspectRatio, Qt::SmoothTransformation);

    return scaledScope;
}
