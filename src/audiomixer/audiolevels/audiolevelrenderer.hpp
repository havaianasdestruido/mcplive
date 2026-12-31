/*
    SPDX-FileCopyrightText: 2025 Kdenlive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "audioleveltypes.h"
#include <QObject>
#include <QPainter>
#include <QPixmap>
#include <QVector>
#include <QWidget>

/**
 * @brief Encapsulates layout state and calculations for audio level widgets
 *
 * This class handles the complex logic around HideIfSpaceIsLimited mode,
 * centralizing all related calculations and state management.
 */
class AudioLevelLayoutState
{
public:
    struct Config
    {
        AudioLevel::TickLabelsMode tickLabelsMode = AudioLevel::TickLabelsMode::Show;
        Qt::Orientation orientation = Qt::Vertical;
        QSize widgetSize;
        QFontMetrics fontMetrics = QFontMetrics(QFont());
        int audioChannels = 0;
        bool isHovered = false;
    };

    explicit AudioLevelLayoutState(const Config &config);

    // Public getters for configuration properties
    QSize getWidgetSize() const { return m_config.widgetSize; }
    Qt::Orientation getOrientation() const { return m_config.orientation; }
    AudioLevel::TickLabelsMode getTickLabelsMode() const { return m_config.tickLabelsMode; }
    int getAudioChannels() const { return m_config.audioChannels; }
    bool isHovered() const { return m_config.isHovered; }

    // Main state queries
    bool shouldDrawLabels() const { return m_shouldDrawLabels; }
    bool shouldDrawTicks() const { return m_shouldDrawTicks; }
    int getBorderOffset() const { return m_borderOffset; }
    int getBorderOffsetWithLabels() const { return m_borderOffsetWithLabels; }
    int getEffectiveBorderOffset() const;

    // Layout calculations
    int calculateSecondaryAxisLength() const;
    bool isInHoverLabelMode() const;

private:
    void calculateLayout();

    Config m_config;
    bool m_shouldDrawLabels = true;
    bool m_shouldDrawTicks = true;
    int m_borderOffset = 0;
    int m_borderOffsetWithLabels = 0;
};

/**
 * @brief Handles all drawing/painting operations for audio level widgets
 *
 * This class separates the rendering logic from the widget logic
 */
class AudioLevelRenderer : public QObject
{
    Q_OBJECT

public:
    // References into the owning widget: this is built on every paint, so it must
    // not copy the level vectors, palette or layout state. The widget outlives
    // every draw call that receives a RenderData.
    struct RenderData
    {
        const QVector<double> &valueDecibels;
        const QVector<double> &peakDecibels;
        const QVector<int> &valuePrimaryAxisPositions;
        const QVector<int> &peakPrimaryAxisPositions;
        int audioChannels = 0;
        Qt::Orientation orientation = Qt::Vertical;
        int maxDb = 0;
        bool isEnabled = true;
        const QPalette &palette;
        const QFont &font;
        QFontMetrics fontMetrics;
        int primaryAxisLength = 0;
        int secondaryAxisLength = 0;

        // Layout state - replaces multiple individual parameters
        const AudioLevelLayoutState &layoutState;

        // Clipping indicator support
        bool showClippingIndicator = false;
        const QVector<bool> &clippingStates;

        RenderData(const AudioLevelLayoutState &layout, const QVector<double> &values, const QVector<double> &peaks, const QVector<int> &valuePositions,
                   const QVector<int> &peakPositions, const QVector<bool> &clipping, const QPalette &pal, const QFont &fnt, const QFontMetrics &metrics)
            : valueDecibels(values)
            , peakDecibels(peaks)
            , valuePrimaryAxisPositions(valuePositions)
            , peakPrimaryAxisPositions(peakPositions)
            , palette(pal)
            , font(fnt)
            , fontMetrics(metrics)
            , layoutState(layout)
            , clippingStates(clipping)
        {
        }
    };

    explicit AudioLevelRenderer(QObject *parent = nullptr);
    ~AudioLevelRenderer() override = default;

    // Main drawing methods
    void drawBackground(QPainter &painter, const RenderData &data);
    void drawChannelLevels(QPainter &painter, const RenderData &data);
    void drawChannelBordersToPixmap(QPixmap &pixmap, const RenderData &data);
    void drawClippingIndicators(QPainter &painter, const RenderData &data);

    // Helper methods for coordinate conversion
    static int dBToPrimaryOffset(double dB, int maxDb, int primaryLength, Qt::Orientation orientation);
    static int channelToSecondaryOffset(int channelIndex, int secondaryAxisLength, int offset, Qt::Orientation orientation);

    static int calculatePrimaryAxisLength(const QSize &widgetSize, Qt::Orientation orientation, bool drawBlockLines);

private:
    // Peak indicator colors resolved once per paint instead of per channel
    struct PeakColors
    {
        QColor low;
        QColor mid;
        QColor high;
    };
    static PeakColors makePeakColors(const RenderData &data);
    static QColor peakColorFor(const PeakColors &colors, double peakDecibels);

    // Drawing helper methods
    void drawChannelBorders(QPainter &painter, const RenderData &data, bool fillBackground) const;
    void drawDbScale(QPainter &painter, const RenderData &data) const;
    void drawBlockLines(QPainter &painter, const RenderData &data);
    void drawChannelPeakIndicator(QPainter &painter, const RenderData &data, int channelIndex, const QColor &peakColor, bool blockLines) const;
    void drawChannelLevelsSolid(QPainter &painter, const RenderData &data, const PeakColors &peakColors, bool blockLines) const;
    void drawChannelLevelsGradient(QPainter &painter, const RenderData &data, const PeakColors &peakColors, bool blockLines) const;

    // Reused batch buffer for block lines (one drawLines call per paint)
    QVector<QLineF> m_blockLineBuffer;

    // Clipping indicator colors: resolving them builds a KColorScheme, which is
    // far too expensive to redo on every paint. Keyed on the palette colors the
    // result actually depends on.
    bool m_clippingColorsValid = false;
    bool m_clippingColorsEnabled = false;
    QPalette::ColorGroup m_clippingColorsGroup = QPalette::Active;
    QColor m_clippingKeyWindow;
    QColor m_clippingKeyWindowText;
    QColor m_clippingBorderColor;
    QColor m_clippingNeutralColor;

    // Helper functions for snapping to block lines
    static int snapDown(int value);
    static int snapUp(int value);
};