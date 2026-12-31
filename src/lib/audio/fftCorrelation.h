/*
SPDX-FileCopyrightText: 2012 Simon A. Eugster (Granjow)  <simon.eu@gmail.com>
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QtGlobal>
#include <cstddef>
#include <memory>
/** @class FFTCorrelation
    @brief This class provides methods to calculate convolution
    and correlation of two vectors by means of FFT, which
    is O(n log n) (convolution in spatial domain would be
    O(n²)).
  */
class FFTCorrelation
{
public:
    /** Smallest FFT size (power of two, at least 64) that holds the full
        convolution of vectors of the given sizes without wrap-around. */
    static size_t fftSizeFor(size_t leftSize, size_t rightSize);

    /** A left (reference) vector already normalized and transformed, for
        correlating many right vectors against the same reference (multicam
        sync: every camera aligns against one reference track). Preparing
        once avoids redoing the reference FFT for every child. Not
        thread-safe: correlate() reuses scratch buffers, so use one
        instance from one thread at a time. */
    class PreparedLeft
    {
    public:
        PreparedLeft();
        ~PreparedLeft();
        PreparedLeft(PreparedLeft &&other) noexcept;
        PreparedLeft &operator=(PreparedLeft &&other) noexcept;
        PreparedLeft(const PreparedLeft &) = delete;
        PreparedLeft &operator=(const PreparedLeft &) = delete;

        /** Normalize and transform \c left for an FFT of \c fftSize
            (see fftSizeFor()). Must be called before correlate(). */
        void prepare(const qint64 *left, size_t leftSize, size_t fftSize);

        /** Correlate the prepared reference with \c right.
            \c out_correlated must be a pre-allocated vector of size
            leftSize + rightSize + 1, where leftSize is the size passed
            to prepare(). The FFT size from prepare() must be at least
            fftSizeFor(leftSize, rightSize). */
        void correlate(const qint64 *right, size_t rightSize, qint64 *out_correlated) const;

        size_t fftSize() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };

    /**
      Computes the convolution between \c left and \c right.
      \c out_convolved must be a pre-allocated vector of size
      \c leftSize + \c rightSize + 1.
      */
    static void convolve(const float *left, const size_t leftSize, const float *right, const size_t rightSize, float *out_convolved);

    /**
      Computes the correlation between \c left and \c right.
      \c out_correlated must be a pre-allocated vector of size
      \c leftSize + \c rightSize + 1.
      */
    static void correlate(const qint64 *left, const size_t leftSize, const qint64 *right, const size_t rightSize, float *out_correlated);

    static void correlate(const qint64 *left, const size_t leftSize, const qint64 *right, const size_t rightSize, qint64 *out_correlated);
};
