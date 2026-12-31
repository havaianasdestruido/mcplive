/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <KSharedConfig>

#include <QColor>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QString>
#include <QVector>

namespace Mcp
{

/**
 * @brief Persisted settings for the live agentic mode (Phase 19).
 *
 * This is only the *presentation* preference store: whether the editor
 * window shows the agent working (ghost cursor, highlights, follow-cam,
 * agent panel), how fast that presentation runs, whether the view
 * follows the agent, and which colours agents get. It deliberately
 * grants nothing:
 *
 * - `enabled` defaults to **false** (opt-in, like `mcpEnabled`).
 * - Turning agentic mode on does NOT start the MCP server, does NOT
 *   change `mcpPermissionMode`, and does NOT widen allowed roots. The
 *   GUI server keeps its own separate opt-in (see mcpgui.h); agentic
 *   mode with the server off simply shows nothing.
 * - Turning it off hides the presentation only. It does not disconnect
 *   clients or pause mutations (that is the pause gate's job); an agent
 *   connected through the GUI server keeps editing, just invisibly,
 *   exactly as in Phase 3.
 *
 * Persistence is the existing KConfig group "mcp" (same group as
 * `mcpEnabled` / `mcpPermissionMode`), read/written directly through
 * KConfigGroup the way permissions.cpp reads `mcpPermissionMode`, so
 * the settings work before/without matching entries in
 * kdenlivesettings.kcfg. The integrator may add kcfg entries with the
 * same names/defaults for a settings page; the keys are:
 *
 *   mcpAgenticEnabled                 Bool    false
 *   mcpAgenticSpeedMode               String  "real-time"
 *   mcpAgenticSpeedFactor             Double  2.0   (accelerated only)
 *   mcpAgenticFollowMode              String  "gentle"
 *   mcpAgenticFollowPauseOnManualInput Bool   true
 *   mcpAgenticFollowResumeDelayMs     Int     4000
 *   mcpAgenticColorMode               String  "automatic"
 *   mcpAgenticAccentColor             String  "#0072b2"
 *   mcpAgenticAgentColors             String  "{}"  (JSON key -> #rrggbb)
 *   mcpAgenticShowGhostCursor         Bool    true
 *   mcpAgenticShowHighlights          Bool    true
 *   mcpAgenticShowAgentLabels         Bool    true
 *   mcpAgenticShowPanelOnEnable       Bool    true
 *   mcpAgenticHighlightOpacity        Double  0.35
 *
 * Every value read from disk or JSON is sanitised: unknown enum names
 * fall back to the default, numbers are clamped (NaN/inf become the
 * default), invalid colours become the default / are dropped from the
 * override map. A hand-edited or downgraded config can therefore never
 * put the presentation layer into an undefined state.
 *
 * Setters persist immediately (write + sync) and emit only on a real
 * change. Callers driving a slider should setAutoSave(false), update
 * freely, then save() once. With auto-save off, changes are
 * session-only until save() -- that is also how a CLI/demo override
 * should be applied so it never silently becomes the user's stored
 * preference.
 *
 * Threading: GUI thread only, like the rest of the presentation layer.
 * The singleton must first be touched there; tests construct their own
 * instance over a temporary KSharedConfig instead.
 */
class AgenticSettings : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY enabledChanged)
    Q_PROPERTY(SpeedMode speedMode READ speedMode WRITE setSpeedMode NOTIFY speedChanged)
    Q_PROPERTY(double speedFactor READ speedFactor WRITE setSpeedFactor NOTIFY speedChanged)
    Q_PROPERTY(double effectiveSpeedFactor READ effectiveSpeedFactor NOTIFY speedChanged)
    Q_PROPERTY(FollowMode followMode READ followMode WRITE setFollowMode NOTIFY followChanged)
    Q_PROPERTY(ColorMode colorMode READ colorMode WRITE setColorMode NOTIFY colorsChanged)
    Q_PROPERTY(QColor accentColor READ accentColor WRITE setAccentColor NOTIFY colorsChanged)

public:
    /** How fast the agent's work is *presented*. Never affects how
     * fast mutations are applied: pacing is replay-only. */
    enum class SpeedMode {
        RealTime,    ///< Nominal authored durations, factor 1. Default.
        Accelerated, ///< Nominal durations divided by speedFactor().
        Instant,     ///< No animation; final state immediately.
    };
    Q_ENUM(SpeedMode)

    /** Whether the timeline view follows the agent's target. */
    enum class FollowMode {
        Off,    ///< View never moves on the agent's account.
        Gentle, ///< Scroll only when the target is (nearly) off-screen. Default.
        Center, ///< Keep the agent's target centred.
    };
    Q_ENUM(FollowMode)

    /** How agent colours are chosen. Identity is never colour alone:
     * consumers pair the colour with name/shape/initials. */
    enum class ColorMode {
        Automatic,    ///< Per-agent palette colour (slot based). Default.
        Single,       ///< Every agent uses accentColor().
        HighContrast, ///< Black or white, whichever contrasts the background.
    };
    Q_ENUM(ColorMode)

    static constexpr double kDefaultSpeedFactor = 2.0;
    static constexpr double kMinSpeedFactor = 0.25;
    static constexpr double kMaxSpeedFactor = 8.0;
    /// effectiveSpeedFactor() in Instant mode. Matches the sentinel
    /// the agent panel / ghost cursor already use (<= 0 = instant).
    static constexpr double kInstantSpeedFactor = -1.0;
    static constexpr int kDefaultFollowResumeDelayMs = 4000;
    static constexpr int kMaxFollowResumeDelayMs = 60000;
    static constexpr double kDefaultHighlightOpacity = 0.35;
    static constexpr int kMaxAgentColorOverrides = 64;

    /** Loads (and sanitises) from @p config, group "mcp". Pass a
     * temporary-file config in tests; the default is the user config. */
    explicit AgenticSettings(KSharedConfig::Ptr config = KSharedConfig::openConfig(), QObject *parent = nullptr);

    /** Process-wide instance for the GUI. First call must be on the
     * GUI thread. */
    static AgenticSettings &instance();

    // -- Master switch (default off) -----------------------------------
    bool enabled() const;
    void setEnabled(bool enabled);

    // -- Speed ----------------------------------------------------------
    SpeedMode speedMode() const;
    void setSpeedMode(SpeedMode mode);
    /// Multiplier used in Accelerated mode, clamped to
    /// [kMinSpeedFactor, kMaxSpeedFactor]. Stored even in other modes
    /// so switching back restores the user's factor.
    double speedFactor() const;
    void setSpeedFactor(double factor);
    /// Factor consumers should actually animate with: 1 in RealTime,
    /// speedFactor() in Accelerated, kInstantSpeedFactor in Instant.
    double effectiveSpeedFactor() const;
    /// True when presentation should animate at all (enabled and not
    /// Instant). Consumers still check the individual show* toggles.
    bool presentationAnimated() const;
    /// Duration for a step authored as @p baseMs under the current
    /// speed: 0 when Instant, otherwise base/factor, minimum 1 ms.
    int animationDurationMs(int baseMs) const;

    // -- Follow ---------------------------------------------------------
    FollowMode followMode() const;
    void setFollowMode(FollowMode mode);
    bool followEnabled() const;
    /// When true, manual scrolling/zooming/editing suspends following
    /// instead of fighting the user for the viewport. Default true.
    bool followPauseOnManualInput() const;
    void setFollowPauseOnManualInput(bool pause);
    /// How long following stays suspended after manual input before it
    /// may resume on the next agent step. 0 = resume immediately.
    int followResumeDelayMs() const;
    void setFollowResumeDelayMs(int delayMs);

    // -- Colours --------------------------------------------------------
    ColorMode colorMode() const;
    void setColorMode(ColorMode mode);
    /// Colour for Single mode and the fallback accent. Default is
    /// Okabe-Ito blue (#0072b2).
    QColor accentColor() const;
    void setAccentColor(const QColor &color);
    /// Explicit per-agent overrides, keyed by a stable client key
    /// (not a display name, which is untrusted and can change).
    QMap<QString, QColor> agentColorOverrides() const;
    /// Set/clear one override. An invalid @p color clears it. Keys are
    /// trimmed and capped; empty keys are ignored. Returns false when
    /// nothing was stored (empty key, or override cap reached for a
    /// new key).
    bool setAgentColorOverride(const QString &clientKey, const QColor &color);
    void clearAgentColorOverrides();
    /// Colour to draw agent @p slot with. An explicit override for
    /// @p clientKey always wins (the user asked for that colour);
    /// otherwise Single -> accent, HighContrast -> black/white against
    /// @p background (pass the real timeline background; black when
    /// unknown), Automatic -> palette colour for the slot. The
    /// identity registry, when integrated, remains authoritative for
    /// slot assignment; this is the settings/fallback side.
    QColor colorForAgent(int slot, const QString &clientKey = QString(), const QColor &background = QColor()) const;
    /// Automatic-mode palette: Okabe-Ito hues (distinguishable under
    /// common colour-vision deficiencies), black replaced by mid grey
    /// so it survives dark themes, ordered so early slots differ most.
    static QVector<QColor> palette();

    // -- Visibility -----------------------------------------------------
    bool showGhostCursor() const;
    void setShowGhostCursor(bool show);
    bool showHighlights() const;
    void setShowHighlights(bool show);
    bool showAgentLabels() const;
    void setShowAgentLabels(bool show);
    /// Open the agent panel when agentic mode is switched on.
    bool showPanelOnEnable() const;
    void setShowPanelOnEnable(bool show);
    /// Highlight fill opacity, clamped to [0.05, 1.0].
    double highlightOpacity() const;
    void setHighlightOpacity(double opacity);

    // -- Persistence / bulk ---------------------------------------------
    bool autoSave() const;
    void setAutoSave(bool autoSave);
    /// Write all values and sync the config file.
    void save();
    /// Re-read from disk (e.g. after an external settings page wrote
    /// the same keys). Emits the usual signals for what changed.
    void reload();
    /// Back to every default above, persisted like any other change.
    void resetToDefaults();

    /** Snake-case JSON form (enabled, speed_mode, speed_factor,
     * follow_mode, follow_pause_on_manual_input,
     * follow_resume_delay_ms, color_mode, accent_color, agent_colors,
     * show_ghost_cursor, show_highlights, show_agent_labels,
     * show_panel_on_enable, highlight_opacity) plus the derived,
     * read-only effective_speed_factor. For app_status / a future
     * settings tool / tests. */
    QJsonObject toJson() const;
    /** Apply a partial JSON object atomically: every key is validated
     * first, so a bad value changes nothing. Unknown keys are an
     * error (typos must not pass silently); effective_speed_factor is
     * accepted and ignored so toJson() round-trips. On failure returns
     * false and, when @p error is given, names the offending key. */
    bool applyJson(const QJsonObject &json, QString *error = nullptr);

Q_SIGNALS:
    void enabledChanged(bool enabled);
    void speedChanged();
    void followChanged();
    void colorsChanged();
    void visibilityChanged();
    /// Emitted after any of the above, once per setter/bulk change.
    void changed();

private:
    struct Values {
        bool enabled = false;
        SpeedMode speedMode = SpeedMode::RealTime;
        double speedFactor = kDefaultSpeedFactor;
        FollowMode followMode = FollowMode::Gentle;
        bool followPauseOnManualInput = true;
        int followResumeDelayMs = kDefaultFollowResumeDelayMs;
        ColorMode colorMode = ColorMode::Automatic;
        QColor accentColor = QColor(0x00, 0x72, 0xb2);
        QMap<QString, QColor> agentColorOverrides;
        bool showGhostCursor = true;
        bool showHighlights = true;
        bool showAgentLabels = true;
        bool showPanelOnEnable = true;
        double highlightOpacity = kDefaultHighlightOpacity;

        bool operator==(const Values &other) const;
        bool operator!=(const Values &other) const { return !(*this == other); }
    };

    Values readFromConfig() const;
    void writeToConfig() const;
    /// Replace current values, persist (if auto-save), emit signals
    /// for the groups that actually changed. No-op when equal.
    void applyValues(const Values &next);

    KSharedConfig::Ptr m_config;
    Values m_values;
    bool m_autoSave = true;
};

/// Stable wire/config names: "real-time" | "accelerated" | "instant",
/// "off" | "gentle" | "center", "automatic" | "single" | "high-contrast".
QString agenticSpeedModeName(AgenticSettings::SpeedMode mode);
QString agenticFollowModeName(AgenticSettings::FollowMode mode);
QString agenticColorModeName(AgenticSettings::ColorMode mode);

} // namespace Mcp
