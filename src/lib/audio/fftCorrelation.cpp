/*
SPDX-FileCopyrightText: 2012 Simon A. Eugster (Granjow)  <simon.eu@gmail.com>
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "fftCorrelation.h"
#include <QElapsedTimer>
extern "C" {
#include "../external/kiss_fft/kiss_fftr.h"
}

#include "kdenlive_debug.h"
#include <algorithm>
#include <limits>
#include <map>
#include <utility>
#include <vector>

namespace {

// kiss_fftr_alloc() recomputes the twiddle tables (a sin/cos per table
// entry) on every call; measured on a 262144-point FFT that setup costs
// more than the forward and inverse transforms combined, and the old
// code paid it twice per correlation. Cache the configs per FFT size
// instead (a30). A config carries a scratch tmpbuf, so it is not
// reentrant: the cache is thread_local and every use here is
// sequential within one call, which keeps that safe.
kiss_fftr_cfg cachedConfig(size_t size, bool inverse)
{
    struct ConfigCache
    {
        std::map<size_t, std::pair<kiss_fftr_cfg, kiss_fftr_cfg>> bySize;
        ~ConfigCache()
        {
            for (auto &entry : bySize) {
                kiss_fftr_free(entry.second.first);
                kiss_fftr_free(entry.second.second);
            }
        }
    };
    thread_local ConfigCache cache;
    auto &pair = cache.bySize[size];
    kiss_fftr_cfg &config = inverse ? pair.second : pair.first;
    if (config == nullptr) {
        config = kiss_fftr_alloc(int(size), inverse ? 1 : 0, nullptr, nullptr);
    }
    return config;
}

qint64 maxAbs(const qint64 *values, size_t size)
{
    qint64 max = 1;
    for (size_t i = 0; i < size; ++i) {
        // qAbs(INT64_MIN) overflows; clamp (security guard kept).
        const qint64 v = values[i] == qint64(-9223372036854775807LL - 1) ? qint64(9223372036854775807LL) : qAbs(values[i]);
        max = std::max(max, v);
    }
    return max;
}

bool invalidInput(const qint64 *left, size_t leftSize, const qint64 *right, size_t rightSize, const void *out)
{
    return left == nullptr || right == nullptr || out == nullptr || leftSize == 0 || rightSize == 0 || leftSize > (size_t(1) << 26)
           || rightSize > (size_t(1) << 26);
}

// Multiply the spectra in place into \c rightFFT and transform back
// into \c scratch (size \c fftSize), then write the correlation
// layout the callers expect: a leading 0 followed by
// leftSize + rightSize values.
template <typename Out>
bool multiplyAndInvert(const std::vector<kiss_fft_cpx> &leftFFT, std::vector<kiss_fft_cpx> &rightFFT, std::vector<float> &scratch, size_t fftSize,
                       size_t valueCount, Out *out)
{
    kiss_fftr_cfg inverse = cachedConfig(fftSize, true);
    if (inverse == nullptr) {
        return false;
    }
    // Convolution in spatial domain is a multiplication in fourier domain. O(n).
    for (size_t i = 0; i < rightFFT.size(); ++i) {
        const float leftR = leftFFT[i].r;
        const float leftI = leftFFT[i].i;
        const float rightR = rightFFT[i].r;
        const float rightI = rightFFT[i].i;
        rightFFT[i].r = leftR * rightR - leftI * rightI;
        rightFFT[i].i = leftR * rightI + leftI * rightR;
    }
    // Inverse fourier transformation to get the convolved data.
    // Insert one element at the beginning to obtain the same result
    // that we also get with the nested for loop correlation.
    kiss_fftri(inverse, rightFFT.data(), scratch.data());
    out[0] = Out(0);
    // valueCount can be fftSize + 1 when leftSize + rightSize - 1 is
    // exactly a power of two; that last value is the no-overlap shift
    // and is zero by construction, it is not in the transform output.
    const size_t inTransform = std::min(valueCount, fftSize);
    for (size_t i = 0; i < inTransform; ++i) {
        out[i + 1] = Out(scratch[i]);
    }
    for (size_t i = inTransform; i < valueCount; ++i) {
        out[i + 1] = Out(0);
    }
    return true;
}

} // namespace

size_t FFTCorrelation::fftSizeFor(size_t leftSize, size_t rightSize)
{
    // The linear convolution has leftSize + rightSize - 1 values;
    // padding to at least that (instead of twice the larger vector,
    // as before) avoids circular wrap-around and halves the FFT when
    // one side is much shorter than the other. The vectors must have
    // the same size (same frequency resolution!) and it should be a
    // power of 2 (for FFT).
    const size_t needed = (leftSize + rightSize > 0) ? leftSize + rightSize - 1 : 1;
    size_t size = 64;
    while (size < needed) {
        size = size << 1;
    }
    return size;
}

struct FFTCorrelation::PreparedLeft::Impl
{
    size_t fftSize = 0;
    size_t leftSize = 0;
    std::vector<kiss_fft_cpx> leftFFT;
    // Scratch reused by correlate(); mutable because correlate() is
    // const from the caller's point of view.
    mutable std::vector<float> scratch;
    mutable std::vector<kiss_fft_cpx> rightFFT;
};

FFTCorrelation::PreparedLeft::PreparedLeft()
    : m_impl(std::make_unique<Impl>())
{
}

FFTCorrelation::PreparedLeft::~PreparedLeft() = default;
FFTCorrelation::PreparedLeft::PreparedLeft(PreparedLeft &&other) noexcept = default;
FFTCorrelation::PreparedLeft &FFTCorrelation::PreparedLeft::operator=(PreparedLeft &&other) noexcept = default;

size_t FFTCorrelation::PreparedLeft::fftSize() const
{
    return m_impl->fftSize;
}

void FFTCorrelation::PreparedLeft::prepare(const qint64 *left, size_t leftSize, size_t fftSize)
{
    m_impl->fftSize = fftSize;
    m_impl->leftSize = leftSize;
    m_impl->leftFFT.resize(fftSize / 2 + 1);
    m_impl->rightFFT.resize(fftSize / 2 + 1);
    m_impl->scratch.assign(fftSize, 0.0f);

    // First the qint64 values need to be normalized to floats.
    // Dividing by the max value is maybe not the best solution, but
    // the maximum value after correlation should not be larger than
    // the longest vector since each value should be at most 1.
    // Multiply by the reciprocal instead of dividing every element.
    const float invMax = 1.0f / float(maxAbs(left, leftSize));
    for (size_t i = 0; i < leftSize; ++i) {
        m_impl->scratch[i] = float(left[i]) * invMax;
    }
    if (kiss_fftr_cfg config = cachedConfig(fftSize, false)) {
        kiss_fftr(config, m_impl->scratch.data(), m_impl->leftFFT.data());
    }
}

void FFTCorrelation::PreparedLeft::correlate(const qint64 *right, size_t rightSize, qint64 *out_correlated) const
{
    Q_ASSERT(m_impl->fftSize >= fftSizeFor(m_impl->leftSize, rightSize));
    const float invMax = 1.0f / float(maxAbs(right, rightSize));
    std::fill(m_impl->scratch.begin(), m_impl->scratch.end(), 0.0f);
    // One side needs to be reversed, since multiplication in
    // frequency domain (fourier space) calculates the convolution:
    // \sum l[x]r[N-x] and not the correlation: \sum l[x]r[x]
    for (size_t i = 0; i < rightSize; ++i) {
        m_impl->scratch[rightSize - 1 - i] = float(right[i]) * invMax;
    }
    if (kiss_fftr_cfg config = cachedConfig(m_impl->fftSize, false)) {
        kiss_fftr(config, m_impl->scratch.data(), m_impl->rightFFT.data());
    }
    // The correlation vector will have entries up to N (number of
    // entries of the vector), so converting to integers will not
    // lose that much of precision.
    multiplyAndInvert(m_impl->leftFFT, m_impl->rightFFT, m_impl->scratch, m_impl->fftSize, m_impl->leftSize + rightSize, out_correlated);
    // Match the direct correlate(), which stores qAbs(sum): without this,
    // clips longer than 200 frames (FFT path) align differently from
    // short ones when envelopes are anti-correlated.
    const size_t count = m_impl->leftSize + rightSize + 1;
    for (size_t i = 0; i < count; ++i) {
        const qint64 v = out_correlated[i];
        out_correlated[i] = v == qint64(-9223372036854775807LL - 1) ? qint64(9223372036854775807LL) : qAbs(v);
    }
}

void FFTCorrelation::correlate(const qint64 *left, const size_t leftSize, const qint64 *right, const size_t rightSize, qint64 *out_correlated)
{
    if (invalidInput(left, leftSize, right, rightSize, out_correlated)) {
        if (out_correlated != nullptr && leftSize + rightSize + 1 > leftSize) {
            out_correlated[0] = 0;
        }
        return;
    }
    QElapsedTimer t;
    t.start();
    PreparedLeft prepared;
    prepared.prepare(left, leftSize, fftSizeFor(leftSize, rightSize));
    prepared.correlate(right, rightSize, out_correlated);
    qCDebug(KDENLIVE_LOG) << "Correlation (FFT based) computed in " << t.elapsed() << " ms.";
}

void FFTCorrelation::correlate(const qint64 *left, const size_t leftSize, const qint64 *right, const size_t rightSize, float *out_correlated)
{
    if (invalidInput(left, leftSize, right, rightSize, out_correlated)) {
        if (out_correlated != nullptr && leftSize + rightSize + 1 > leftSize) {
            out_correlated[0] = 0;
        }
        return;
    }
    QElapsedTimer t;
    t.start();

    const size_t size = fftSizeFor(leftSize, rightSize);
    std::vector<float> scratch(size, 0.0f);
    std::vector<kiss_fft_cpx> leftFFT(size / 2 + 1);
    std::vector<kiss_fft_cpx> rightFFT(size / 2 + 1);

    // Normalize straight into the padded FFT input (see PreparedLeft).
    const float invMaxLeft = 1.0f / float(maxAbs(left, leftSize));
    for (size_t i = 0; i < leftSize; ++i) {
        scratch[i] = float(left[i]) * invMaxLeft;
    }
    if (kiss_fftr_cfg config = cachedConfig(size, false)) {
        kiss_fftr(config, scratch.data(), leftFFT.data());
    }

    std::fill(scratch.begin(), scratch.end(), 0.0f);
    const float invMaxRight = 1.0f / float(maxAbs(right, rightSize));
    for (size_t i = 0; i < rightSize; ++i) {
        scratch[rightSize - 1 - i] = float(right[i]) * invMaxRight;
    }
    if (kiss_fftr_cfg config = cachedConfig(size, false)) {
        kiss_fftr(config, scratch.data(), rightFFT.data());
    }

    multiplyAndInvert(leftFFT, rightFFT, scratch, size, leftSize + rightSize, out_correlated);
    qCDebug(KDENLIVE_LOG) << "Correlation (FFT based) computed in " << t.elapsed() << " ms.";
}

void FFTCorrelation::convolve(const float *left, const size_t leftSize, const float *right, const size_t rightSize, float *out_convolved)
{
    QElapsedTimer time;
    time.start();

    if (left == nullptr || right == nullptr || out_convolved == nullptr || leftSize > (size_t(1) << 27) || rightSize > (size_t(1) << 27)) {
        return; // size below would exceed 2^28: multi-GB FFT buffers
    }
    const size_t size = fftSizeFor(leftSize, rightSize);
    if (size > (size_t(1) << 28) || size > size_t(std::numeric_limits<int>::max())) {
        return;
    }
    std::vector<float> scratch(size, 0.0f);
    std::vector<kiss_fft_cpx> leftFFT(size / 2 + 1);
    std::vector<kiss_fft_cpx> rightFFT(size / 2 + 1);

    std::copy(left, left + leftSize, scratch.begin());
    if (kiss_fftr_cfg config = cachedConfig(size, false)) {
        kiss_fftr(config, scratch.data(), leftFFT.data());
    }

    std::fill(scratch.begin(), scratch.end(), 0.0f);
    std::copy(right, right + rightSize, scratch.begin());
    if (kiss_fftr_cfg config = cachedConfig(size, false)) {
        kiss_fftr(config, scratch.data(), rightFFT.data());
    }

    multiplyAndInvert(leftFFT, rightFFT, scratch, size, leftSize + rightSize, out_convolved);
    qCDebug(KDENLIVE_LOG) << "FFT convolution computed. Time taken: " << time.elapsed() << " ms";
}
