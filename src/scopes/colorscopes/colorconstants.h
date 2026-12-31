#pragma once
/*
    SPDX-FileCopyrightText: 2020 Simon Andreas Eugster <simon.eu@gmail.com>
    This file is part of kdenlive. See www.kdenlive.org.
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#include <QImage>
#include <cstring>

/**
 * Fast read-only RGB access to a scope input frame.
 *
 * The colour scopes scan every (sampled) pixel of every frame. Calling
 * QImage::pixel(x, y) per pixel repeats the format dispatch and bounds
 * handling millions of times per frame, so for the 32-bit formats the
 * monitor actually delivers (RGBA8888 from VideoWidget::image(), the
 * premultiplied FBO image on the OpenGL path, ARGB32/RGB32) the channels
 * are read straight from the scan line instead. constScanLine() never
 * detaches or copies the image.
 *
 * The values returned are exactly qRed/qGreen/qBlue of QImage::pixel().
 * Note QImage::pixel() returns the stored channels as-is, so for the
 * premultiplied formats the stored (premultiplied) channels are read
 * directly too -- that is what the scopes have always analysed, and it is
 * identical to the unpremultiplied colour for the usual opaque video
 * frame. Every other format falls back to QImage::pixel() unchanged.
 * Alpha itself is not returned because no colour scope uses it.
 */
class ScopePixelReader
{
public:
    explicit ScopePixelReader(const QImage &image)
        : m_image(image)
        , m_kind(kindFor(image.format()))
        , m_hasAlpha(image.format() != QImage::Format_RGB32 && image.format() != QImage::Format_RGBX8888)
    {
    }

    /** Scan line for row @p y, or nullptr when the fallback path is used. */
    const uchar *scanLine(int y) const { return m_kind == Kind::Fallback ? nullptr : m_image.constScanLine(y); }

    inline void rgb(const uchar *line, int x, int y, int &r, int &g, int &b) const
    {
        switch (m_kind) {
        case Kind::Argb32: {
            QRgb pixel;
            std::memcpy(&pixel, line + 4 * x, sizeof(pixel));
            r = qRed(pixel);
            g = qGreen(pixel);
            b = qBlue(pixel);
            return;
        }
        case Kind::Rgba8888: {
            const uchar *p = line + 4 * x;
            r = p[0];
            g = p[1];
            b = p[2];
            return;
        }
        case Kind::Fallback: {
            const QRgb pixel = m_image.pixel(x, y);
            r = qRed(pixel);
            g = qGreen(pixel);
            b = qBlue(pixel);
            return;
        }
        }
        r = g = b = 0; // unreachable, Kind is exhaustive
    }

    /** Like rgb(), plus alpha exactly as qAlpha(QImage::pixel()) returns it
     *  (255 for the X formats, whose stored alpha byte is meaningless). */
    inline void rgba(const uchar *line, int x, int y, int &r, int &g, int &b, int &a) const
    {
        switch (m_kind) {
        case Kind::Argb32: {
            QRgb pixel;
            std::memcpy(&pixel, line + 4 * x, sizeof(pixel));
            r = qRed(pixel);
            g = qGreen(pixel);
            b = qBlue(pixel);
            a = m_hasAlpha ? qAlpha(pixel) : 255;
            return;
        }
        case Kind::Rgba8888: {
            const uchar *p = line + 4 * x;
            r = p[0];
            g = p[1];
            b = p[2];
            a = m_hasAlpha ? p[3] : 255;
            return;
        }
        case Kind::Fallback: {
            const QRgb pixel = m_image.pixel(x, y);
            r = qRed(pixel);
            g = qGreen(pixel);
            b = qBlue(pixel);
            a = qAlpha(pixel);
            return;
        }
        }
        r = g = b = a = 0; // unreachable, Kind is exhaustive
    }

private:
    enum class Kind { Argb32, Rgba8888, Fallback };

    static Kind kindFor(QImage::Format format)
    {
        switch (format) {
        case QImage::Format_ARGB32:
        case QImage::Format_ARGB32_Premultiplied:
        case QImage::Format_RGB32:
            return Kind::Argb32;
        case QImage::Format_RGBA8888:
        case QImage::Format_RGBA8888_Premultiplied:
        case QImage::Format_RGBX8888:
            return Kind::Rgba8888;
        default:
            return Kind::Fallback;
        }
    }

    const QImage &m_image;
    Kind m_kind;
    bool m_hasAlpha;
};

/**
 * ITU-R Recommendation for luminance calculation.
 * See http://www.poynton.com/ColorFAQ.html for details.
 */
enum class ITURec {
    Rec_601, Rec_709
};

// CIE 601 luminance factors
constexpr float REC_601_R = .299f;
constexpr float REC_601_G = .587f;
constexpr float REC_601_B = .114f;

// CIE 709 luminance factors
constexpr float REC_709_R = .2125f;
constexpr float REC_709_G = .7154f;
constexpr float REC_709_B = .0721f;
