/*
    SPDX-FileCopyrightText: 2015-2016 Meltytech LLC
    SPDX-FileCopyrightText: 2019 Jean-Baptiste Mardelle <jb@kdenlive.org>
    SPDX-FileCopyrightText: 2024 Étienne André <eti.andre@gmail.com>

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "timelinewaveform.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "jobs/audiolevels/audiolevelstask.h"
#include "jobs/audiolevels/generators.h"
#include "kdenlivesettings.h"

#include <QPainter>
#include <algorithm>
#include <cmath>
#include <QPainterPath>
#include <doc/kdenlivedoc.h>

namespace {
// Normalize factor for a stored max level. Silence (max == 0), a very
// quiet clip (max below the waveform scaler, integer-divided to 0) or a
// not-yet-generated thumbnail must not produce an infinite factor:
// 0 * inf is NaN, which poisoned every waveform path coordinate.
double normalizeFactorFor(int16_t maxLevel)
{
    return maxLevel > 0 ? static_cast<double>(std::numeric_limits<int16_t>::max()) / maxLevel : 1.0;
}
} // namespace

TimelineWaveform::TimelineWaveform(QQuickItem *parent)
    : QQuickPaintedItem(parent)
    , m_speed(1.)
{
    setAntialiasing(false);
    setOpaquePainting(m_opaquePaint);
    setEnabled(false);
    // setRenderTarget(QQuickPaintedItem::FramebufferObject);
    // setMipmap(true);
    // setTextureSize(QSize(1, 1));
    connect(this, &TimelineWaveform::binIdChanged, this, [this]() {
        m_normalizeFactor = 1.;
        requestRecompute();
    });
    connect(this, &TimelineWaveform::channelsChanged, this, &TimelineWaveform::requestRecompute);
    connect(this, &TimelineWaveform::audioStreamChanged, this, &TimelineWaveform::requestRecompute);
    connect(this, &TimelineWaveform::scaleFactorChanged, this, &TimelineWaveform::requestRecompute);
    connect(this, &TimelineWaveform::speedChanged, this, &TimelineWaveform::requestRecompute);
    connect(this, &TimelineWaveform::waveInPointChanged, this, &TimelineWaveform::requestRecompute);
    connect(this, &TimelineWaveform::waveOutPointChanged, this, &TimelineWaveform::requestRecompute);
    connect(this, &TimelineWaveform::formatChanged, this, &TimelineWaveform::requestRecompute);
    connect(this, &TimelineWaveform::needRedraw, &QQuickItem::update);
    connect(this, &TimelineWaveform::normalizeChanged, [this] {
        if (m_normalize) {
            m_normalizeFactor = normalizeFactorFor(pCore->projectItemModel()->getAudioMaxLevel(m_binId, m_stream));
        } else {
            m_normalizeFactor = 1.0;
        }
        update();
    });
}

void TimelineWaveform::drawWaveformLines(QPainter *painter, const int ch, const int channels, const qreal yMiddle, const qreal channelHeight)
{
    // One vertical line per displayed point (roughly one per pixel when zoomed
    // out): collect them in the reused member buffer and submit a single
    // batched drawLines() instead of one drawLine() call per point. Geometry
    // and arithmetic are unchanged, so the rendered waveform is identical.
    m_lineBuffer.clear();
    m_lineBuffer.reserve(m_audioLevels.size() / channels + 1);
    for (int i = 0; i * channels + ch < m_audioLevels.size(); i++) {
        const auto level = m_audioLevels[i * channels + ch];
        if (level > 0) {
            const auto lineHeight = channelHeight * level * m_normalizeFactor / std::numeric_limits<int16_t>::max();
            m_lineBuffer.append(QLineF(i, yMiddle + lineHeight / 2, i, yMiddle - lineHeight / 2));
        }
    }
    painter->drawLines(m_lineBuffer.constData(), m_lineBuffer.size());
}

void TimelineWaveform::drawWaveformPath(QPainter *painter, const int ch, const int channels, const qreal yMiddle, const qreal channelHeight)
{
    QPainterPath path;
    path.moveTo(0, yMiddle);

    const double extraSpace = 1 / m_pointsPerPixel * AUDIOLEVELS_POINTS_PER_FRAME;
    const double xStep = 1.0 / m_pointsPerPixel;
    const qreal halfScale = channelHeight * m_normalizeFactor / (2.0 * std::numeric_limits<int16_t>::max());
    const int points = channels > 0 ? m_audioLevels.size() / channels : 0;
    // One lineTo per displayed point: reserve so the path storage
    // does not realloc-copy on every paint (a12).
    path.reserve(points + 3);
    if (points <= 0 || ch < 0 || ch >= channels) {
        return; // fewer samples than channels: levels[(points-1)*channels] read out of bounds
    }
    const int16_t *levels = m_audioLevels.constData() + ch;
    const double xLimit = width() + extraSpace;

    double x = 0;
    for (int i = 0; i < points; i++, x += xStep) {
        path.lineTo(x, yMiddle + levels[i * channels] * halfScale);
        if (x >= xLimit) {
            break;
        }
    }

    // extend and close the shape
    const auto level = points > 0 ? levels[(points - 1) * channels] : int16_t(0);
    path.lineTo(xLimit, yMiddle + level * halfScale);
    path.lineTo(xLimit, yMiddle);
    if (!m_opaquePaint) {
        painter->setCompositionMode(QPainter::CompositionMode_SourceIn);
    }
    painter->drawPath(path); // draw top waveform
    // Mirror via the painter transform instead of tr.map(path), which copied
    // the whole path (one allocation + transform pass per channel per paint).
    painter->save();
    painter->translate(0, 2 * yMiddle);
    painter->scale(1, -1);
    painter->drawPath(path); // draw bottom waveform
    painter->restore();
    if (!m_opaquePaint) {
        painter->setCompositionMode(QPainter::CompositionMode_SourceOver);
    }
}

void TimelineWaveform::requestRecompute()
{
    if (m_outPoint <= m_inPoint) {
        // Waveform not initialized
        return;
    }
    m_needRecompute = true;
    if (m_normalize && m_normalizeFactor == 1.) {
        m_normalizeFactor = normalizeFactorFor(pCore->projectItemModel()->getAudioMaxLevel(m_binId, m_stream));
    }
    update();
}

void TimelineWaveform::compute()
{
    // Corrupt probe (0 channels) divided by m_channels below; a 0/NaN/inf
    // speed or scale made timescale/pointsPerPixel inf or NaN.
    if (m_channels <= 0 || m_speed == 0. || !std::isfinite(m_speed) || !(m_scale > 0.) || !std::isfinite(m_scale)) {
        m_needRecompute = false;
        m_audioLevels.clear();
        return;
    }
    QVector<int16_t> levels;
    if (m_binId.isEmpty()) {
        m_needRecompute = false;
        m_audioLevels.clear();
        return;
    }
    if (m_stream >= 0) {
        // Implicitly shared copy: no deep copy unless we detach below (reverse).
        levels = pCore->projectItemModel()->getAudioLevelsByBinID(m_binId, m_stream);
        if (levels.isEmpty()) {
            m_needRecompute = false;
            m_audioLevels.clear();
            return;
        }
    }

    if (m_channels <= 0 || !(std::abs(m_speed) > 0) || !(m_scale > 0)) {
        m_needRecompute = false;
        m_audioLevels.clear();
        return;
    }
    const auto inPoint = static_cast<int>(m_inPoint);
    const auto clipLength = levels.size() / AUDIOLEVELS_POINTS_PER_FRAME / m_channels;
    const auto outPoint = qMin(clipLength, static_cast<int>(m_outPoint));

    if (inPoint < 0 || outPoint < 0 || outPoint <= inPoint || inPoint >= clipLength) {
        // Terminal for the current properties: don't retry (and stay blank)
        // on every repaint; the next property change re-requests a recompute.
        m_needRecompute = false;
        m_audioLevels.clear();
        return;
    }

    const double timescale = m_scale / std::abs(m_speed);
    const int length = outPoint - inPoint;
    const int inputPoints = AUDIOLEVELS_POINTS_PER_FRAME * length;
    const bool reverse = m_speed < 0;
    m_pointsPerPixel = static_cast<double>(AUDIOLEVELS_POINTS_PER_FRAME) / timescale;
    if (reverse) {
        // Reverse whole frames, preserving channel order inside each
        // frame. std::reverse on the interleaved array also swapped
        // L/R (and every other channel pair) of reversed clips.
        const int frameSize = AUDIOLEVELS_POINTS_PER_FRAME * m_channels;
        const int frames = levels.size() / frameSize;
        for (int i = 0, j = frames - 1; i < j; ++i, --j) {
            std::swap_ranges(levels.begin() + i * frameSize, levels.begin() + (i + 1) * frameSize, levels.begin() + j * frameSize);
        }
    }

    if (m_pointsPerPixel > 1) {
        // Resample the levels and store them
        const int outputPoints = qMax(1, int(std::round(length * timescale)));
        m_audioLevels.resize(outputPoints * m_channels);
        computePeaks(&levels[inPoint * AUDIOLEVELS_POINTS_PER_FRAME * m_channels], m_audioLevels.data(), m_channels, inputPoints, outputPoints);
    } else {
        // Just extract the part to be displayed
        m_audioLevels = levels.mid(inPoint * AUDIOLEVELS_POINTS_PER_FRAME * m_channels, inputPoints * m_channels);
    }

    if (!m_separateChannels) {
        // merge all channels into one (in-place operation)
        const int points = m_audioLevels.size() / m_channels;
        for (int i = 0; i < points; i++) {
            int16_t maxValue = 0;
            for (int ch = 0; ch < m_channels; ch++) {
                const auto val = m_audioLevels[i * m_channels + ch];
                maxValue = std::max(maxValue, val);
            }
            m_audioLevels[i] = maxValue;
        }
        m_audioLevels.resize(points);
    }
    m_needRecompute = false;
    // No update() here: compute() is called from paint(), which draws the
    // result in the same pass. Scheduling another repaint left one blank
    // frame and repainted every chunk twice per zoom/trim step.
}

void TimelineWaveform::paint(QPainter *painter)
{
    if (m_needRecompute) {
        compute();
    }

    if (m_audioLevels.isEmpty()) {
        return;
    }

    const auto channels = m_separateChannels ? qMax(1, m_channels) : 1;
    // Static: paint() runs on every timeline repaint, don't allocate a
    // QStringList (6 QStrings) each time just for the channel labels.
    static const QString channelNames[] = {QStringLiteral("L"), QStringLiteral("R"), QStringLiteral("C"),
                                           QStringLiteral("LFE"), QStringLiteral("BL"), QStringLiteral("BR")};

    // if the inpoint is not an integer, start drawing a bit further back so that the visible window is correct
    const double frac = (m_inPoint - std::floor(m_inPoint)) / m_pointsPerPixel * AUDIOLEVELS_POINTS_PER_FRAME;
    painter->translate(-frac, 0);

    for (int ch = 0; ch < channels; ch++) {
        const auto channelHeight = height() / channels;
        const auto yOrigin = ch * channelHeight;
        const auto fgColor = ch % 2 == 0 ? m_fgColorEven : m_fgColorOdd;
        const auto bgColor = ch % 2 == 0 ? m_bgColorEven : m_bgColorOdd;
        const auto yMiddle = yOrigin + channelHeight / 2;

        // draw background
        painter->setBrush(bgColor);
        painter->setPen(Qt::NoPen);
        painter->drawRect(0, yOrigin, width() + frac, channelHeight);

        // draw middle line
        painter->setBrush(Qt::NoBrush);
        painter->setPen(fgColor);
        painter->drawLine(0, yMiddle, width() + frac, yMiddle);

        // draw the waveform
        if (m_pointsPerPixel > 1) {
            painter->setBrush(Qt::NoBrush);
            painter->setPen(fgColor);
            if (!m_opaquePaint) {
                painter->setCompositionMode(QPainter::CompositionMode_SourceIn);
            }
            drawWaveformLines(painter, ch, channels, yMiddle, channelHeight);
            if (!m_opaquePaint) {
                painter->setCompositionMode(QPainter::CompositionMode_SourceOver);
            }
        } else {
            painter->setPen(Qt::NoPen);
            painter->setBrush(fgColor);
            drawWaveformPath(painter, ch, channels, yMiddle, channelHeight);
        }

        // draw channel names
        if (m_drawChannelNames && channels > 1 && m_channels > 1 && m_channels < 7) {
            painter->setPen(fgColor);
            painter->drawText(2, yOrigin + channelHeight, channelNames[ch]);
        }
    }
}
