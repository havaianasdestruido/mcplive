/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/agenticsettings.h"

#include <KConfigGroup>

#include <QDebug>
#include <QJsonDocument>
#include <QJsonValue>
#include <QStringList>

#include <cmath>

namespace Mcp
{
namespace
{

constexpr auto kGroup = "mcp";

double sanitizedFactor(double factor)
{
    if (!std::isfinite(factor)) {
        return AgenticSettings::kDefaultSpeedFactor;
    }
    return qBound(AgenticSettings::kMinSpeedFactor, factor, AgenticSettings::kMaxSpeedFactor);
}

double sanitizedOpacity(double opacity)
{
    if (!std::isfinite(opacity)) {
        return AgenticSettings::kDefaultHighlightOpacity;
    }
    return qBound(0.05, opacity, 1.0);
}

int sanitizedResumeDelay(int delayMs)
{
    return qBound(0, delayMs, AgenticSettings::kMaxFollowResumeDelayMs);
}

QColor sanitizedColor(const QString &name, const QColor &fallback)
{
    const QColor color(name.trimmed());
    return color.isValid() ? color : fallback;
}

// Override keys identify a client across reconnects; they are not
// display names. Keep them short, printable and free of characters
// that would make the persisted JSON ambiguous to a human reader.
QString sanitizedClientKey(const QString &key)
{
    QString cleaned;
    cleaned.reserve(key.size());
    for (const QChar ch : key.trimmed()) {
        if (ch.isPrint() && !ch.isSpace()) {
            cleaned.append(ch);
        }
        if (cleaned.size() >= 128) {
            break;
        }
    }
    return cleaned;
}

QMap<QString, QColor> sanitizedOverrides(const QMap<QString, QColor> &overrides)
{
    QMap<QString, QColor> cleaned;
    for (auto it = overrides.cbegin(); it != overrides.cend(); ++it) {
        const QString key = sanitizedClientKey(it.key());
        if (key.isEmpty() || !it.value().isValid() || cleaned.contains(key)) {
            continue;
        }
        if (cleaned.size() >= AgenticSettings::kMaxAgentColorOverrides) {
            break;
        }
        cleaned.insert(key, it.value());
    }
    return cleaned;
}

bool parseSpeedMode(const QString &name, AgenticSettings::SpeedMode &mode)
{
    const QString normalized = name.trimmed().toLower();
    if (normalized == QStringLiteral("real-time") || normalized == QStringLiteral("realtime") || normalized == QStringLiteral("real_time")) {
        mode = AgenticSettings::SpeedMode::RealTime;
    } else if (normalized == QStringLiteral("accelerated")) {
        mode = AgenticSettings::SpeedMode::Accelerated;
    } else if (normalized == QStringLiteral("instant")) {
        mode = AgenticSettings::SpeedMode::Instant;
    } else {
        return false;
    }
    return true;
}

bool parseFollowMode(const QString &name, AgenticSettings::FollowMode &mode)
{
    const QString normalized = name.trimmed().toLower();
    if (normalized == QStringLiteral("off") || normalized == QStringLiteral("none")) {
        mode = AgenticSettings::FollowMode::Off;
    } else if (normalized == QStringLiteral("gentle")) {
        mode = AgenticSettings::FollowMode::Gentle;
    } else if (normalized == QStringLiteral("center") || normalized == QStringLiteral("centre")) {
        mode = AgenticSettings::FollowMode::Center;
    } else {
        return false;
    }
    return true;
}

bool parseColorMode(const QString &name, AgenticSettings::ColorMode &mode)
{
    const QString normalized = name.trimmed().toLower();
    if (normalized == QStringLiteral("automatic") || normalized == QStringLiteral("auto")) {
        mode = AgenticSettings::ColorMode::Automatic;
    } else if (normalized == QStringLiteral("single")) {
        mode = AgenticSettings::ColorMode::Single;
    } else if (normalized == QStringLiteral("high-contrast") || normalized == QStringLiteral("high_contrast")) {
        mode = AgenticSettings::ColorMode::HighContrast;
    } else {
        return false;
    }
    return true;
}

double relativeLuminance(const QColor &color)
{
    const auto channel = [](double value) { return value <= 0.03928 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4); };
    return 0.2126 * channel(color.redF()) + 0.7152 * channel(color.greenF()) + 0.0722 * channel(color.blueF());
}

} // namespace

QString agenticSpeedModeName(AgenticSettings::SpeedMode mode)
{
    switch (mode) {
    case AgenticSettings::SpeedMode::RealTime:
        return QStringLiteral("real-time");
    case AgenticSettings::SpeedMode::Accelerated:
        return QStringLiteral("accelerated");
    case AgenticSettings::SpeedMode::Instant:
        return QStringLiteral("instant");
    }
    return QStringLiteral("real-time");
}

QString agenticFollowModeName(AgenticSettings::FollowMode mode)
{
    switch (mode) {
    case AgenticSettings::FollowMode::Off:
        return QStringLiteral("off");
    case AgenticSettings::FollowMode::Gentle:
        return QStringLiteral("gentle");
    case AgenticSettings::FollowMode::Center:
        return QStringLiteral("center");
    }
    return QStringLiteral("gentle");
}

QString agenticColorModeName(AgenticSettings::ColorMode mode)
{
    switch (mode) {
    case AgenticSettings::ColorMode::Automatic:
        return QStringLiteral("automatic");
    case AgenticSettings::ColorMode::Single:
        return QStringLiteral("single");
    case AgenticSettings::ColorMode::HighContrast:
        return QStringLiteral("high-contrast");
    }
    return QStringLiteral("automatic");
}

bool AgenticSettings::Values::operator==(const Values &other) const
{
    return enabled == other.enabled && speedMode == other.speedMode && speedFactor == other.speedFactor && followMode == other.followMode
           && followPauseOnManualInput == other.followPauseOnManualInput && followResumeDelayMs == other.followResumeDelayMs
           && colorMode == other.colorMode && accentColor == other.accentColor && agentColorOverrides == other.agentColorOverrides
           && showGhostCursor == other.showGhostCursor && showHighlights == other.showHighlights && showAgentLabels == other.showAgentLabels
           && showPanelOnEnable == other.showPanelOnEnable && highlightOpacity == other.highlightOpacity;
}

AgenticSettings::AgenticSettings(KSharedConfig::Ptr config, QObject *parent)
    : QObject(parent)
    , m_config(config ? config : KSharedConfig::openConfig())
    , m_values(readFromConfig())
{
}

AgenticSettings &AgenticSettings::instance()
{
    static AgenticSettings settings;
    return settings;
}

AgenticSettings::Values AgenticSettings::readFromConfig() const
{
    const Values defaults;
    const KConfigGroup group(m_config, QString::fromLatin1(kGroup));
    Values values;
    values.enabled = group.readEntry(QStringLiteral("mcpAgenticEnabled"), defaults.enabled);

    const QString speedMode = group.readEntry(QStringLiteral("mcpAgenticSpeedMode"), agenticSpeedModeName(defaults.speedMode));
    if (!parseSpeedMode(speedMode, values.speedMode)) {
        qWarning() << "MCP agentic settings: unknown mcpAgenticSpeedMode" << speedMode << "- using real-time";
        values.speedMode = defaults.speedMode;
    }
    values.speedFactor = sanitizedFactor(group.readEntry(QStringLiteral("mcpAgenticSpeedFactor"), defaults.speedFactor));

    const QString followMode = group.readEntry(QStringLiteral("mcpAgenticFollowMode"), agenticFollowModeName(defaults.followMode));
    if (!parseFollowMode(followMode, values.followMode)) {
        qWarning() << "MCP agentic settings: unknown mcpAgenticFollowMode" << followMode << "- using gentle";
        values.followMode = defaults.followMode;
    }
    values.followPauseOnManualInput = group.readEntry(QStringLiteral("mcpAgenticFollowPauseOnManualInput"), defaults.followPauseOnManualInput);
    values.followResumeDelayMs = sanitizedResumeDelay(group.readEntry(QStringLiteral("mcpAgenticFollowResumeDelayMs"), defaults.followResumeDelayMs));

    const QString colorMode = group.readEntry(QStringLiteral("mcpAgenticColorMode"), agenticColorModeName(defaults.colorMode));
    if (!parseColorMode(colorMode, values.colorMode)) {
        qWarning() << "MCP agentic settings: unknown mcpAgenticColorMode" << colorMode << "- using automatic";
        values.colorMode = defaults.colorMode;
    }
    values.accentColor = sanitizedColor(group.readEntry(QStringLiteral("mcpAgenticAccentColor"), defaults.accentColor.name(QColor::HexRgb)),
                                        defaults.accentColor);

    const QString overridesJson = group.readEntry(QStringLiteral("mcpAgenticAgentColors"), QStringLiteral("{}"));
    const QJsonDocument document = QJsonDocument::fromJson(overridesJson.toUtf8());
    if (!document.isObject()) {
        if (!overridesJson.trimmed().isEmpty() && overridesJson.trimmed() != QStringLiteral("{}")) {
            qWarning() << "MCP agentic settings: mcpAgenticAgentColors is not a JSON object - ignoring agent colour overrides";
        }
    } else {
        QMap<QString, QColor> overrides;
        const QJsonObject object = document.object();
        for (auto it = object.cbegin(); it != object.cend(); ++it) {
            if (it.value().isString()) {
                const QColor color(it.value().toString().trimmed());
                if (color.isValid()) {
                    overrides.insert(it.key(), color);
                }
            }
        }
        values.agentColorOverrides = sanitizedOverrides(overrides);
    }

    values.showGhostCursor = group.readEntry(QStringLiteral("mcpAgenticShowGhostCursor"), defaults.showGhostCursor);
    values.showHighlights = group.readEntry(QStringLiteral("mcpAgenticShowHighlights"), defaults.showHighlights);
    values.showAgentLabels = group.readEntry(QStringLiteral("mcpAgenticShowAgentLabels"), defaults.showAgentLabels);
    values.showPanelOnEnable = group.readEntry(QStringLiteral("mcpAgenticShowPanelOnEnable"), defaults.showPanelOnEnable);
    values.highlightOpacity = sanitizedOpacity(group.readEntry(QStringLiteral("mcpAgenticHighlightOpacity"), defaults.highlightOpacity));
    return values;
}

void AgenticSettings::writeToConfig() const
{
    KConfigGroup group(m_config, QString::fromLatin1(kGroup));
    group.writeEntry(QStringLiteral("mcpAgenticEnabled"), m_values.enabled);
    group.writeEntry(QStringLiteral("mcpAgenticSpeedMode"), agenticSpeedModeName(m_values.speedMode));
    group.writeEntry(QStringLiteral("mcpAgenticSpeedFactor"), m_values.speedFactor);
    group.writeEntry(QStringLiteral("mcpAgenticFollowMode"), agenticFollowModeName(m_values.followMode));
    group.writeEntry(QStringLiteral("mcpAgenticFollowPauseOnManualInput"), m_values.followPauseOnManualInput);
    group.writeEntry(QStringLiteral("mcpAgenticFollowResumeDelayMs"), m_values.followResumeDelayMs);
    group.writeEntry(QStringLiteral("mcpAgenticColorMode"), agenticColorModeName(m_values.colorMode));
    group.writeEntry(QStringLiteral("mcpAgenticAccentColor"), m_values.accentColor.name(QColor::HexRgb));

    QJsonObject overrides;
    for (auto it = m_values.agentColorOverrides.cbegin(); it != m_values.agentColorOverrides.cend(); ++it) {
        overrides.insert(it.key(), it.value().name(QColor::HexRgb));
    }
    group.writeEntry(QStringLiteral("mcpAgenticAgentColors"),
                     QString::fromUtf8(QJsonDocument(overrides).toJson(QJsonDocument::Compact)));

    group.writeEntry(QStringLiteral("mcpAgenticShowGhostCursor"), m_values.showGhostCursor);
    group.writeEntry(QStringLiteral("mcpAgenticShowHighlights"), m_values.showHighlights);
    group.writeEntry(QStringLiteral("mcpAgenticShowAgentLabels"), m_values.showAgentLabels);
    group.writeEntry(QStringLiteral("mcpAgenticShowPanelOnEnable"), m_values.showPanelOnEnable);
    group.writeEntry(QStringLiteral("mcpAgenticHighlightOpacity"), m_values.highlightOpacity);
}

void AgenticSettings::applyValues(const Values &next)
{
    if (next == m_values) {
        return;
    }
    const Values previous = m_values;
    m_values = next;
    if (m_autoSave) {
        writeToConfig();
        m_config->sync();
    }
    if (previous.enabled != m_values.enabled) {
        Q_EMIT enabledChanged(m_values.enabled);
    }
    if (previous.speedMode != m_values.speedMode || previous.speedFactor != m_values.speedFactor) {
        Q_EMIT speedChanged();
    }
    if (previous.followMode != m_values.followMode || previous.followPauseOnManualInput != m_values.followPauseOnManualInput
        || previous.followResumeDelayMs != m_values.followResumeDelayMs) {
        Q_EMIT followChanged();
    }
    if (previous.colorMode != m_values.colorMode || previous.accentColor != m_values.accentColor
        || previous.agentColorOverrides != m_values.agentColorOverrides) {
        Q_EMIT colorsChanged();
    }
    if (previous.showGhostCursor != m_values.showGhostCursor || previous.showHighlights != m_values.showHighlights
        || previous.showAgentLabels != m_values.showAgentLabels || previous.showPanelOnEnable != m_values.showPanelOnEnable
        || previous.highlightOpacity != m_values.highlightOpacity) {
        Q_EMIT visibilityChanged();
    }
    Q_EMIT changed();
}

bool AgenticSettings::enabled() const
{
    return m_values.enabled;
}

void AgenticSettings::setEnabled(bool enabled)
{
    Values next = m_values;
    next.enabled = enabled;
    applyValues(next);
}

AgenticSettings::SpeedMode AgenticSettings::speedMode() const
{
    return m_values.speedMode;
}

void AgenticSettings::setSpeedMode(SpeedMode mode)
{
    Values next = m_values;
    next.speedMode = mode;
    applyValues(next);
}

double AgenticSettings::speedFactor() const
{
    return m_values.speedFactor;
}

void AgenticSettings::setSpeedFactor(double factor)
{
    Values next = m_values;
    next.speedFactor = sanitizedFactor(factor);
    applyValues(next);
}

double AgenticSettings::effectiveSpeedFactor() const
{
    switch (m_values.speedMode) {
    case SpeedMode::RealTime:
        return 1.0;
    case SpeedMode::Accelerated:
        return m_values.speedFactor;
    case SpeedMode::Instant:
        return kInstantSpeedFactor;
    }
    return 1.0;
}

bool AgenticSettings::presentationAnimated() const
{
    return m_values.enabled && m_values.speedMode != SpeedMode::Instant;
}

int AgenticSettings::animationDurationMs(int baseMs) const
{
    if (baseMs <= 0 || m_values.speedMode == SpeedMode::Instant) {
        return 0;
    }
    return qMax(1, static_cast<int>(std::lround(baseMs / effectiveSpeedFactor())));
}

AgenticSettings::FollowMode AgenticSettings::followMode() const
{
    return m_values.followMode;
}

void AgenticSettings::setFollowMode(FollowMode mode)
{
    Values next = m_values;
    next.followMode = mode;
    applyValues(next);
}

bool AgenticSettings::followEnabled() const
{
    return m_values.followMode != FollowMode::Off;
}

bool AgenticSettings::followPauseOnManualInput() const
{
    return m_values.followPauseOnManualInput;
}

void AgenticSettings::setFollowPauseOnManualInput(bool pause)
{
    Values next = m_values;
    next.followPauseOnManualInput = pause;
    applyValues(next);
}

int AgenticSettings::followResumeDelayMs() const
{
    return m_values.followResumeDelayMs;
}

void AgenticSettings::setFollowResumeDelayMs(int delayMs)
{
    Values next = m_values;
    next.followResumeDelayMs = sanitizedResumeDelay(delayMs);
    applyValues(next);
}

AgenticSettings::ColorMode AgenticSettings::colorMode() const
{
    return m_values.colorMode;
}

void AgenticSettings::setColorMode(ColorMode mode)
{
    Values next = m_values;
    next.colorMode = mode;
    applyValues(next);
}

QColor AgenticSettings::accentColor() const
{
    return m_values.accentColor;
}

void AgenticSettings::setAccentColor(const QColor &color)
{
    if (!color.isValid()) {
        return;
    }
    Values next = m_values;
    next.accentColor = color;
    applyValues(next);
}

QMap<QString, QColor> AgenticSettings::agentColorOverrides() const
{
    return m_values.agentColorOverrides;
}

bool AgenticSettings::setAgentColorOverride(const QString &clientKey, const QColor &color)
{
    const QString key = sanitizedClientKey(clientKey);
    if (key.isEmpty()) {
        return false;
    }
    Values next = m_values;
    if (!color.isValid()) {
        if (next.agentColorOverrides.remove(key) == 0) {
            return false;
        }
    } else {
        if (!next.agentColorOverrides.contains(key) && next.agentColorOverrides.size() >= kMaxAgentColorOverrides) {
            return false;
        }
        next.agentColorOverrides.insert(key, color);
    }
    applyValues(next);
    return true;
}

void AgenticSettings::clearAgentColorOverrides()
{
    Values next = m_values;
    next.agentColorOverrides.clear();
    applyValues(next);
}

QVector<QColor> AgenticSettings::palette()
{
    // Okabe-Ito, reordered so consecutive slots are far apart in hue;
    // black is replaced by mid grey for dark timeline backgrounds.
    return {QColor(0x00, 0x72, 0xb2), QColor(0xd5, 0x5e, 0x00), QColor(0x00, 0x9e, 0x73), QColor(0xe6, 0x9f, 0x00),
            QColor(0xcc, 0x79, 0xa7), QColor(0x56, 0xb4, 0xe9), QColor(0xf0, 0xe4, 0x42), QColor(0x99, 0x99, 0x99)};
}

QColor AgenticSettings::colorForAgent(int slot, const QString &clientKey, const QColor &background) const
{
    const QString key = sanitizedClientKey(clientKey);
    if (!key.isEmpty()) {
        const auto it = m_values.agentColorOverrides.constFind(key);
        if (it != m_values.agentColorOverrides.cend()) {
            return it.value();
        }
    }
    switch (m_values.colorMode) {
    case ColorMode::Single:
        return m_values.accentColor;
    case ColorMode::HighContrast:
        return background.isValid() && relativeLuminance(background) <= 0.5 ? QColor(Qt::white) : QColor(Qt::black);
    case ColorMode::Automatic: {
        const QVector<QColor> colors = palette();
        const int index = ((slot % colors.size()) + colors.size()) % colors.size();
        return colors.at(index);
    }
    }
    return m_values.accentColor;
}

bool AgenticSettings::showGhostCursor() const
{
    return m_values.showGhostCursor;
}

void AgenticSettings::setShowGhostCursor(bool show)
{
    Values next = m_values;
    next.showGhostCursor = show;
    applyValues(next);
}

bool AgenticSettings::showHighlights() const
{
    return m_values.showHighlights;
}

void AgenticSettings::setShowHighlights(bool show)
{
    Values next = m_values;
    next.showHighlights = show;
    applyValues(next);
}

bool AgenticSettings::showAgentLabels() const
{
    return m_values.showAgentLabels;
}

void AgenticSettings::setShowAgentLabels(bool show)
{
    Values next = m_values;
    next.showAgentLabels = show;
    applyValues(next);
}

bool AgenticSettings::showPanelOnEnable() const
{
    return m_values.showPanelOnEnable;
}

void AgenticSettings::setShowPanelOnEnable(bool show)
{
    Values next = m_values;
    next.showPanelOnEnable = show;
    applyValues(next);
}

double AgenticSettings::highlightOpacity() const
{
    return m_values.highlightOpacity;
}

void AgenticSettings::setHighlightOpacity(double opacity)
{
    Values next = m_values;
    next.highlightOpacity = sanitizedOpacity(opacity);
    applyValues(next);
}

bool AgenticSettings::autoSave() const
{
    return m_autoSave;
}

void AgenticSettings::setAutoSave(bool autoSave)
{
    m_autoSave = autoSave;
}

void AgenticSettings::save()
{
    writeToConfig();
    m_config->sync();
}

void AgenticSettings::reload()
{
    // Bypass applyValues' auto-save: reloading must never write the
    // just-read values back over a concurrent external edit.
    const bool wasAutoSave = m_autoSave;
    m_autoSave = false;
    applyValues(readFromConfig());
    m_autoSave = wasAutoSave;
}

void AgenticSettings::resetToDefaults()
{
    applyValues(Values{});
}

QJsonObject AgenticSettings::toJson() const
{
    QJsonObject overrides;
    for (auto it = m_values.agentColorOverrides.cbegin(); it != m_values.agentColorOverrides.cend(); ++it) {
        overrides.insert(it.key(), it.value().name(QColor::HexRgb));
    }
    return QJsonObject{
        {QStringLiteral("enabled"), m_values.enabled},
        {QStringLiteral("speed_mode"), agenticSpeedModeName(m_values.speedMode)},
        {QStringLiteral("speed_factor"), m_values.speedFactor},
        {QStringLiteral("effective_speed_factor"), effectiveSpeedFactor()},
        {QStringLiteral("follow_mode"), agenticFollowModeName(m_values.followMode)},
        {QStringLiteral("follow_pause_on_manual_input"), m_values.followPauseOnManualInput},
        {QStringLiteral("follow_resume_delay_ms"), m_values.followResumeDelayMs},
        {QStringLiteral("color_mode"), agenticColorModeName(m_values.colorMode)},
        {QStringLiteral("accent_color"), m_values.accentColor.name(QColor::HexRgb)},
        {QStringLiteral("agent_colors"), overrides},
        {QStringLiteral("show_ghost_cursor"), m_values.showGhostCursor},
        {QStringLiteral("show_highlights"), m_values.showHighlights},
        {QStringLiteral("show_agent_labels"), m_values.showAgentLabels},
        {QStringLiteral("show_panel_on_enable"), m_values.showPanelOnEnable},
        {QStringLiteral("highlight_opacity"), m_values.highlightOpacity},
    };
}

bool AgenticSettings::applyJson(const QJsonObject &json, QString *error)
{
    Values next = m_values;
    const auto fail = [error](const QString &key, const QString &reason) {
        if (error) {
            *error = QStringLiteral("%1: %2").arg(key, reason);
        }
        return false;
    };

    for (auto it = json.cbegin(); it != json.cend(); ++it) {
        const QString key = it.key();
        const QJsonValue value = it.value();
        if (key == QStringLiteral("effective_speed_factor")) {
            continue; // Derived; accepted so toJson() round-trips.
        }
        if (key == QStringLiteral("enabled") || key == QStringLiteral("follow_pause_on_manual_input")
            || key == QStringLiteral("show_ghost_cursor") || key == QStringLiteral("show_highlights")
            || key == QStringLiteral("show_agent_labels") || key == QStringLiteral("show_panel_on_enable")) {
            if (!value.isBool()) {
                return fail(key, QStringLiteral("expected a boolean"));
            }
            const bool flag = value.toBool();
            if (key == QStringLiteral("enabled")) {
                next.enabled = flag;
            } else if (key == QStringLiteral("follow_pause_on_manual_input")) {
                next.followPauseOnManualInput = flag;
            } else if (key == QStringLiteral("show_ghost_cursor")) {
                next.showGhostCursor = flag;
            } else if (key == QStringLiteral("show_highlights")) {
                next.showHighlights = flag;
            } else if (key == QStringLiteral("show_agent_labels")) {
                next.showAgentLabels = flag;
            } else {
                next.showPanelOnEnable = flag;
            }
        } else if (key == QStringLiteral("speed_mode") || key == QStringLiteral("follow_mode") || key == QStringLiteral("color_mode")) {
            if (!value.isString()) {
                return fail(key, QStringLiteral("expected a string"));
            }
            const QString name = value.toString();
            const bool ok = key == QStringLiteral("speed_mode") ? parseSpeedMode(name, next.speedMode)
                            : key == QStringLiteral("follow_mode") ? parseFollowMode(name, next.followMode)
                                                                   : parseColorMode(name, next.colorMode);
            if (!ok) {
                return fail(key, QStringLiteral("unknown value '%1'").arg(name));
            }
        } else if (key == QStringLiteral("speed_factor") || key == QStringLiteral("highlight_opacity")) {
            if (!value.isDouble()) {
                return fail(key, QStringLiteral("expected a number"));
            }
            if (key == QStringLiteral("speed_factor")) {
                next.speedFactor = sanitizedFactor(value.toDouble());
            } else {
                next.highlightOpacity = sanitizedOpacity(value.toDouble());
            }
        } else if (key == QStringLiteral("follow_resume_delay_ms")) {
            if (!value.isDouble()) {
                return fail(key, QStringLiteral("expected a number"));
            }
            next.followResumeDelayMs = sanitizedResumeDelay(static_cast<int>(std::lround(value.toDouble())));
        } else if (key == QStringLiteral("accent_color")) {
            if (!value.isString() || !QColor(value.toString().trimmed()).isValid()) {
                return fail(key, QStringLiteral("expected a colour such as #0072b2"));
            }
            next.accentColor = QColor(value.toString().trimmed());
        } else if (key == QStringLiteral("agent_colors")) {
            if (!value.isObject()) {
                return fail(key, QStringLiteral("expected an object mapping client key to colour"));
            }
            QMap<QString, QColor> overrides;
            const QJsonObject object = value.toObject();
            for (auto entry = object.cbegin(); entry != object.cend(); ++entry) {
                const QColor color(entry.value().isString() ? entry.value().toString().trimmed() : QString());
                if (!color.isValid() || sanitizedClientKey(entry.key()).isEmpty()) {
                    return fail(key, QStringLiteral("invalid entry for '%1'").arg(entry.key()));
                }
                overrides.insert(entry.key(), color);
            }
            if (overrides.size() > kMaxAgentColorOverrides) {
                return fail(key, QStringLiteral("at most %1 overrides").arg(kMaxAgentColorOverrides));
            }
            next.agentColorOverrides = sanitizedOverrides(overrides);
        } else {
            return fail(key, QStringLiteral("unknown setting"));
        }
    }

    applyValues(next);
    return true;
}

} // namespace Mcp
