/*
    SPDX-FileCopyrightText: 2012 Simon Andreas Eugster <simon.eu@gmail.com>
    This file is part of kdenlive. See www.kdenlive.org.

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QImage>

#include <sys/types.h>

/**
  This class holds the correlation of two audio samples.
  It is mainly a container for data, the correlation itself is calculated
  in the class AudioCorrelation.
  */
class AudioCorrelationInfo
{
public:
    AudioCorrelationInfo(size_t mainSize, size_t subSize);
    ~AudioCorrelationInfo();

    size_t size() const;
    qint64 *correlationVector();
    qint64 const *correlationVector() const;

    /**
      Returns the maximum value in the correlation vector.
      If it has not been set before with setMax(), it will be calculated.
      */
    qint64 max() const;
    void setMax(qint64 max); ///< Can be set to avoid calculating the max again in this function

    /**
      Returns the index of the largest value in the correlation vector
      */
    size_t maxIndex() const;

    QImage toImage(size_t height = 400) const;

private:
    size_t m_mainSize;
    size_t m_subSize;

    qint64 *m_correlationVector;
    // Cached by max()/maxIndex() in a single scan; the vector is
    // mainSize + subSize + 1 entries (216001 for two 1h tracks) and
    // getShift() + toImage() used to rescan it on every call.
    // correlationVector() (non-const) invalidates the cache, since the
    // caller is about to (re)fill the vector.
    mutable qint64 m_max;
    mutable size_t m_maxIndex = 0;
    mutable bool m_maxIndexValid = false;
    void computeMax() const;
};
