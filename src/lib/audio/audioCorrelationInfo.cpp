/*
    SPDX-FileCopyrightText: 2012 Simon Andreas Eugster <simon.eu@gmail.com>
    This file is part of kdenlive. See www.kdenlive.org.

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "audioCorrelationInfo.h"

AudioCorrelationInfo::AudioCorrelationInfo(size_t mainSize, size_t subSize)
    : m_mainSize(mainSize)
    , m_subSize(subSize)
    , m_max(-1)
{
    m_correlationVector = new qint64[m_mainSize + m_subSize + 1];
}

AudioCorrelationInfo::~AudioCorrelationInfo()
{
    delete[] m_correlationVector;
}

size_t AudioCorrelationInfo::size() const
{
    return m_mainSize + m_subSize + 1;
}

void AudioCorrelationInfo::setMax(qint64 max)
{
    m_max = max;
}

void AudioCorrelationInfo::computeMax() const
{
    qint64 max = 0;
    size_t index = 0;
    const size_t width = size();
    for (size_t i = 0; i < width; ++i) {
        if (m_correlationVector[i] > max) {
            max = m_correlationVector[i];
            index = i;
        }
    }
    m_max = max;
    m_maxIndex = index;
    m_maxIndexValid = true;
}

qint64 AudioCorrelationInfo::max() const
{
    if (m_max <= 0) {
        computeMax();
        Q_ASSERT(m_max > 0);
    }
    return m_max;
}

size_t AudioCorrelationInfo::maxIndex() const
{
    if (!m_maxIndexValid) {
        computeMax();
    }
    return m_maxIndex;
}

qint64 *AudioCorrelationInfo::correlationVector()
{
    m_max = -1;
    m_maxIndexValid = false;
    return m_correlationVector;
}

QImage AudioCorrelationInfo::toImage(size_t height) const
{
    size_t width = size();
    qint64 maxVal = max();

    QImage img(int(width), int(height), QImage::Format_ARGB32);
    img.fill(qRgb(255, 255, 255));

    if (maxVal == 0) {
        return img;
    }

    // Same pixels as the old setPixel() loop, without its per-pixel
    // bounds check and format dispatch (width can be ~216k columns).
    const QRgb barColor = qRgb(50, 50, 50);
    for (int x = 0; x < int(width); ++x) {
        int val = img.height() * int(m_correlationVector[x] / maxVal);
        for (int y = img.height() - 1; y > img.height() - val - 1; --y) {
            reinterpret_cast<QRgb *>(img.scanLine(y))[x] = barColor;
        }
    }

    return img;
}
