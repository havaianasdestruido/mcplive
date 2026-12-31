/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "agenticidentity.h"

#include <QJsonArray>

#include <algorithm>
#include <cmath>

namespace Mcp
{

namespace
{

// Okabe-Ito colorblind-safe palette (Okabe & Ito, 2008), assignment
// order chosen so early clients get the most separable hues. The
// original black slot becomes mid grey: black is invisible on a dark
// timeline and grey still reads as "the neutral one" next to the hues.
// Shape and color name are part of the slot so identity never depends
// on hue perception alone.
struct PaletteSpec {
    const char *hex;
    const char *colorName;
    AgenticShape shape;
};

constexpr PaletteSpec kPalette[] = {
    {"#0072B2", "blue", AgenticShape::Circle},
    {"#E69F00", "orange", AgenticShape::Square},
    {"#009E73", "green", AgenticShape::Triangle},
    {"#D55E00", "vermillion", AgenticShape::Diamond},
    {"#CC79A7", "pink", AgenticShape::Pentagon},
    {"#56B4E9", "sky blue", AgenticShape::Hexagon},
    {"#F0E442", "yellow", AgenticShape::Cross},
    {"#999999", "grey", AgenticShape::Star},
};

constexpr int kPaletteSize = int(sizeof(kPalette) / sizeof(kPalette[0]));
constexpr int kMaxNameLength = 40;
constexpr int kMaxRememberedSlots = 64;

AgenticPattern patternForCycle(int cycle)
{
    switch (cycle % 4) {
    case 1:
        return AgenticPattern::Striped;
    case 2:
        return AgenticPattern::Dotted;
    case 3:
        return AgenticPattern::CrossHatched;
    default:
        return AgenticPattern::Solid;
    }
}

double linearChannel(double srgb)
{
    return srgb <= 0.04045 ? srgb / 12.92 : std::pow((srgb + 0.055) / 1.055, 2.4);
}

QJsonArray targetIdsJson(const QStringList &targetIds)
{
    QJsonArray array;
    for (const QString &id : targetIds) {
        array.append(id);
    }
    return array;
}

} // namespace

QVector<AgenticPaletteEntry> agenticPalette()
{
    QVector<AgenticPaletteEntry> entries;
    entries.reserve(kPaletteSize);
    for (int slot = 0; slot < kPaletteSize; ++slot) {
        AgenticPaletteEntry entry;
        entry.slot = slot;
        entry.color = QColor(QString::fromLatin1(kPalette[slot].hex));
        entry.onColor = agenticBestTextColor(entry.color);
        entry.shape = kPalette[slot].shape;
        entry.colorName = QString::fromLatin1(kPalette[slot].colorName);
        entries.append(entry);
    }
    return entries;
}

int agenticPaletteSize()
{
    return kPaletteSize;
}

QString agenticShapeName(AgenticShape shape)
{
    switch (shape) {
    case AgenticShape::Square:
        return QStringLiteral("square");
    case AgenticShape::Triangle:
        return QStringLiteral("triangle");
    case AgenticShape::Diamond:
        return QStringLiteral("diamond");
    case AgenticShape::Pentagon:
        return QStringLiteral("pentagon");
    case AgenticShape::Hexagon:
        return QStringLiteral("hexagon");
    case AgenticShape::Cross:
        return QStringLiteral("cross");
    case AgenticShape::Star:
        return QStringLiteral("star");
    case AgenticShape::Circle:
    default:
        return QStringLiteral("circle");
    }
}

QString agenticPatternName(AgenticPattern pattern)
{
    switch (pattern) {
    case AgenticPattern::Striped:
        return QStringLiteral("striped");
    case AgenticPattern::Dotted:
        return QStringLiteral("dotted");
    case AgenticPattern::CrossHatched:
        return QStringLiteral("cross-hatched");
    case AgenticPattern::Solid:
    default:
        return QStringLiteral("solid");
    }
}

QString agenticEventKindName(AgenticEventKind kind)
{
    switch (kind) {
    case AgenticEventKind::Connected:
        return QStringLiteral("connected");
    case AgenticEventKind::Disconnected:
        return QStringLiteral("disconnected");
    case AgenticEventKind::ToolCall:
        return QStringLiteral("tool_call");
    case AgenticEventKind::Mutation:
        return QStringLiteral("mutation");
    case AgenticEventKind::DryRun:
        return QStringLiteral("dry_run");
    case AgenticEventKind::Undo:
        return QStringLiteral("undo");
    case AgenticEventKind::Redo:
        return QStringLiteral("redo");
    case AgenticEventKind::Paused:
        return QStringLiteral("paused");
    case AgenticEventKind::Resumed:
        return QStringLiteral("resumed");
    case AgenticEventKind::Error:
        return QStringLiteral("error");
    case AgenticEventKind::Note:
    default:
        return QStringLiteral("note");
    }
}

namespace
{
QString sanitizeWithCap(const QString &rawName, int maxLength)
{
    // Scan only a bounded prefix: clientInfo names are untrusted and
    // a 16 MiB name must not cost a 16 MiB sanitize to keep 40 chars.
    const QStringView raw = QStringView(rawName).left(4096);
    QString cleaned;
    cleaned.reserve(raw.size());
    bool lastWasSpace = true; // also trims leading whitespace
    for (const QChar ch : raw) {
        // Drop control/format characters (incl. bidi overrides and
        // zero-width joiners): a client name must not be able to spoof
        // another identity or break the legend layout.
        if (ch.category() == QChar::Other_Control || ch.category() == QChar::Other_Format ||
            ch.category() == QChar::Other_Surrogate || ch.category() == QChar::Other_PrivateUse) {
            continue;
        }
        if (ch.isSpace()) {
            if (!lastWasSpace) {
                cleaned.append(QLatin1Char(' '));
                lastWasSpace = true;
            }
            continue;
        }
        cleaned.append(ch);
        lastWasSpace = false;
    }
    cleaned = cleaned.trimmed();
    if (cleaned.size() > maxLength) {
        cleaned = cleaned.left(maxLength).trimmed();
    }
    return cleaned;
}
} // namespace

QString sanitizeAgenticName(const QString &rawName)
{
    return sanitizeWithCap(rawName, kMaxNameLength);
}

QString agenticInitialsFor(const QString &displayName)
{
    const QStringList words = displayName.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QString initials;
    for (const QString &word : words) {
        if (initials.size() >= 2) {
            break;
        }
        // Skip a leading disambiguation suffix like "(2)".
        if (word.startsWith(QLatin1Char('('))) {
            continue;
        }
        for (const QChar ch : word) {
            if (ch.isLetterOrNumber()) {
                initials.append(ch.toUpper());
                break;
            }
        }
    }
    if (initials.isEmpty()) {
        initials = QStringLiteral("A");
    } else if (initials.size() == 1 && words.size() == 1 && words.first().size() > 1) {
        // One-word names ("Codex") read better with two letters ("CO")
        // than with a lone initial in the cursor badge.
        const QString word = words.first();
        for (int i = 1; i < word.size(); ++i) {
            if (word.at(i).isLetterOrNumber()) {
                initials.append(word.at(i).toUpper());
                break;
            }
        }
    }
    return initials;
}

double agenticRelativeLuminance(const QColor &color)
{
    if (!color.isValid()) {
        return 0.0;
    }
    return 0.2126 * linearChannel(color.redF()) + 0.7152 * linearChannel(color.greenF()) +
           0.0722 * linearChannel(color.blueF());
}

double agenticContrastRatio(const QColor &a, const QColor &b)
{
    const double la = agenticRelativeLuminance(a);
    const double lb = agenticRelativeLuminance(b);
    const double lighter = std::max(la, lb);
    const double darker = std::min(la, lb);
    return (lighter + 0.05) / (darker + 0.05);
}

QColor agenticBestTextColor(const QColor &background)
{
    static const QColor black(0, 0, 0);
    static const QColor white(255, 255, 255);
    return agenticContrastRatio(black, background) >= agenticContrastRatio(white, background) ? black : white;
}

QColor agenticAccessibleVariant(const QColor &color, const QColor &background, double minRatio)
{
    if (!color.isValid() || !background.isValid() || agenticContrastRatio(color, background) >= minRatio) {
        return color;
    }
    // Step lightness away from the background (darken on light
    // surfaces, lighten on dark ones), preserving hue/saturation so
    // the client keeps its recognizable color.
    const bool darken = agenticRelativeLuminance(background) > 0.18;
    float hue = 0.0F;
    float saturation = 0.0F;
    float lightness = 0.0F;
    float alpha = 1.0F;
    color.getHslF(&hue, &saturation, &lightness, &alpha);
    if (hue < 0.0F) { // achromatic: hue is undefined, keep it grey
        hue = 0.0F;
        saturation = 0.0F;
    }
    for (int step = 1; step <= 20; ++step) {
        const float candidateLightness =
            std::clamp(lightness + (darken ? -0.05F : 0.05F) * float(step), 0.0F, 1.0F);
        QColor candidate = QColor::fromHslF(hue, saturation, candidateLightness, alpha);
        if (agenticContrastRatio(candidate, background) >= minRatio) {
            return candidate;
        }
        if (candidateLightness <= 0.0F || candidateLightness >= 1.0F) {
            break;
        }
    }
    // The hue cannot reach the ratio (e.g. yellow on white at 4.5):
    // fall back to the text color that does, rather than shipping an
    // invisible identity.
    QColor fallback = agenticBestTextColor(background);
    fallback.setAlpha(color.alpha());
    return fallback;
}

QString AgenticIdentity::label() const
{
    if (human) {
        return displayName;
    }
    QString text = QStringLiteral("%1 - %2 %3").arg(displayName, colorName, agenticShapeName(shape));
    if (pattern != AgenticPattern::Solid) {
        text += QStringLiteral(", %1").arg(agenticPatternName(pattern));
    }
    return text;
}

QColor AgenticIdentity::colorOn(const QColor &background, double minRatio) const
{
    return agenticAccessibleVariant(color, background, minRatio);
}

QJsonObject AgenticIdentity::toJson() const
{
    QJsonObject object;
    object.insert(QStringLiteral("clientId"), qint64(clientId));
    object.insert(QStringLiteral("name"), displayName);
    object.insert(QStringLiteral("baseName"), baseName);
    object.insert(QStringLiteral("initials"), initials);
    object.insert(QStringLiteral("label"), label());
    object.insert(QStringLiteral("human"), human);
    object.insert(QStringLiteral("slot"), slot);
    object.insert(QStringLiteral("cycle"), cycle);
    object.insert(QStringLiteral("color"), color.name(QColor::HexRgb));
    object.insert(QStringLiteral("onColor"), onColor.name(QColor::HexRgb));
    object.insert(QStringLiteral("colorName"), colorName);
    object.insert(QStringLiteral("shape"), agenticShapeName(shape));
    object.insert(QStringLiteral("pattern"), agenticPatternName(pattern));
    if (connectedAt.isValid()) {
        object.insert(QStringLiteral("connectedAt"), connectedAt.toUTC().toString(Qt::ISODateWithMs));
    }
    return object;
}

QVariantMap AgenticIdentity::toVariantMap() const
{
    QVariantMap map;
    map.insert(QStringLiteral("clientId"), QVariant::fromValue<quint64>(clientId));
    map.insert(QStringLiteral("name"), displayName);
    map.insert(QStringLiteral("baseName"), baseName);
    map.insert(QStringLiteral("initials"), initials);
    map.insert(QStringLiteral("label"), label());
    map.insert(QStringLiteral("human"), human);
    map.insert(QStringLiteral("slot"), slot);
    map.insert(QStringLiteral("cycle"), cycle);
    map.insert(QStringLiteral("color"), color);
    map.insert(QStringLiteral("onColor"), onColor);
    map.insert(QStringLiteral("colorName"), colorName);
    map.insert(QStringLiteral("shape"), agenticShapeName(shape));
    map.insert(QStringLiteral("pattern"), agenticPatternName(pattern));
    return map;
}

QJsonObject AgenticEvent::toJson() const
{
    QJsonObject object;
    object.insert(QStringLiteral("sequence"), qint64(sequence));
    object.insert(QStringLiteral("at"), at.toUTC().toString(Qt::ISODateWithMs));
    object.insert(QStringLiteral("kind"), agenticEventKindName(kind));
    object.insert(QStringLiteral("identity"), identity.toJson());
    if (!tool.isEmpty()) {
        object.insert(QStringLiteral("tool"), tool);
    }
    object.insert(QStringLiteral("summary"), summary);
    if (!targetIds.isEmpty()) {
        object.insert(QStringLiteral("targetIds"), targetIdsJson(targetIds));
    }
    if (revision.has_value()) {
        object.insert(QStringLiteral("revision"), qint64(revision.value()));
    }
    return object;
}

QVariantMap AgenticEvent::toVariantMap() const
{
    QVariantMap map;
    map.insert(QStringLiteral("sequence"), QVariant::fromValue<quint64>(sequence));
    map.insert(QStringLiteral("at"), at);
    map.insert(QStringLiteral("kind"), agenticEventKindName(kind));
    map.insert(QStringLiteral("identity"), identity.toVariantMap());
    map.insert(QStringLiteral("tool"), tool);
    map.insert(QStringLiteral("summary"), summary);
    map.insert(QStringLiteral("targetIds"), targetIds);
    if (revision.has_value()) {
        map.insert(QStringLiteral("revision"), QVariant::fromValue<quint64>(revision.value()));
    }
    return map;
}

AgenticIdentityRegistry &AgenticIdentityRegistry::instance()
{
    static AgenticIdentityRegistry registry;
    return registry;
}

AgenticIdentityRegistry::AgenticIdentityRegistry(QObject *parent)
    : QObject(parent)
{
    // Allow queued signal delivery to UI models on other threads.
    qRegisterMetaType<AgenticIdentity>();
    qRegisterMetaType<AgenticEvent>();
}

AgenticIdentity AgenticIdentityRegistry::humanIdentity() const
{
    AgenticIdentity identity;
    identity.clientId = 0;
    identity.baseName = QStringLiteral("You");
    identity.displayName = QStringLiteral("You");
    identity.initials = QStringLiteral("Y");
    identity.slot = -1;
    identity.color = QColor(0x66, 0x66, 0x66);
    identity.onColor = agenticBestTextColor(identity.color);
    identity.colorName = QStringLiteral("grey");
    identity.human = true;
    return identity;
}

QString AgenticIdentityRegistry::disambiguate(const QString &baseName, quint64 selfClientId) const
{
    // Stable over tidy: existing clients keep their display name even
    // if a lower number frees up; only the newcomer is suffixed.
    int highest = 1;
    bool taken = false;
    for (const AgenticIdentity &other : m_identities) {
        if (other.clientId == selfClientId || other.baseName != baseName) {
            continue;
        }
        taken = true;
        // Recover "Name (N)" numbering so a third same-named client
        // does not collide with the second.
        const QString suffix = other.displayName.mid(baseName.size()).trimmed();
        if (suffix.startsWith(QLatin1Char('(')) && suffix.endsWith(QLatin1Char(')'))) {
            bool ok = false;
            const int number = suffix.mid(1, suffix.size() - 2).toInt(&ok);
            if (ok) {
                highest = std::max(highest, number);
            }
        }
    }
    if (!taken) {
        return baseName;
    }
    return QStringLiteral("%1 (%2)").arg(baseName).arg(highest + 1);
}

AgenticIdentity AgenticIdentityRegistry::makeIdentity(quint64 clientId, const QString &clientKey,
                                                      const QString &rawName)
{
    // Pick the least-used slot (lowest slot wins ties) so the first
    // eight clients are all unique; a remembered slot is reclaimed
    // when free, so a reconnecting client keeps its color.
    int usage[kPaletteSize] = {};
    for (const AgenticIdentity &other : m_identities) {
        if (other.slot >= 0 && other.slot < kPaletteSize) {
            ++usage[other.slot];
        }
    }
    int slot = 0;
    for (int candidate = 1; candidate < kPaletteSize; ++candidate) {
        if (usage[candidate] < usage[slot]) {
            slot = candidate;
        }
    }
    if (!clientKey.isEmpty()) {
        for (const auto &remembered : m_rememberedSlots) {
            if (remembered.first == clientKey && remembered.second >= 0 && remembered.second < kPaletteSize &&
                usage[remembered.second] == 0) {
                slot = remembered.second;
                break;
            }
        }
    }

    const AgenticPaletteEntry entry = agenticPalette().at(slot);
    AgenticIdentity identity;
    identity.clientId = clientId;
    identity.clientKey = clientKey.left(256);
    identity.baseName = sanitizeAgenticName(rawName);
    if (identity.baseName == QStringLiteral("You")) {
        identity.baseName = QStringLiteral("You (agent)"); // human is reserved
    }
    if (identity.baseName.isEmpty()) {
        identity.baseName = QStringLiteral("Agent %1").arg(++m_anonymousCount);
    }
    identity.displayName = disambiguate(identity.baseName, clientId);
    identity.initials = agenticInitialsFor(identity.displayName);
    identity.slot = slot;
    identity.cycle = usage[slot];
    identity.color = entry.color;
    identity.onColor = entry.onColor;
    identity.shape = entry.shape;
    identity.pattern = patternForCycle(identity.cycle);
    identity.colorName = entry.colorName;
    identity.connectedAt = QDateTime::currentDateTimeUtc();
    return identity;
}

AgenticIdentity AgenticIdentityRegistry::assign(quint64 clientId, const QString &clientKey, const QString &rawName)
{
    if (clientId == 0) {
        return humanIdentity();
    }
    for (const AgenticIdentity &existing : m_identities) {
        if (existing.clientId == clientId) {
            if (!sanitizeAgenticName(rawName).isEmpty() && existing.baseName != sanitizeAgenticName(rawName)) {
                return updateName(clientId, rawName);
            }
            return existing;
        }
    }
    const AgenticIdentity identity = makeIdentity(clientId, clientKey, rawName);
    m_identities.append(identity);
    if (!clientKey.isEmpty()) {
        m_rememberedSlots.removeIf([&clientKey](const QPair<QString, int> &pair) { return pair.first == clientKey; });
        m_rememberedSlots.append({clientKey, identity.slot});
        while (m_rememberedSlots.size() > kMaxRememberedSlots) {
            m_rememberedSlots.removeFirst();
        }
    }
    Q_EMIT identityAssigned(identity);
    return identity;
}

AgenticIdentity AgenticIdentityRegistry::updateName(quint64 clientId, const QString &rawName)
{
    const QString baseName = sanitizeAgenticName(rawName);
    for (AgenticIdentity &identity : m_identities) {
        if (identity.clientId != clientId) {
            continue;
        }
        if (baseName.isEmpty() || baseName == identity.baseName) {
            return identity;
        }
        identity.baseName = baseName == QStringLiteral("You") ? QStringLiteral("You (agent)") : baseName;
        identity.displayName = disambiguate(identity.baseName, clientId);
        identity.initials = agenticInitialsFor(identity.displayName);
        const AgenticIdentity renamed = identity; // handler may release()
        Q_EMIT identityRenamed(renamed);
        return renamed;
    }
    return AgenticIdentity{};
}

AgenticIdentity AgenticIdentityRegistry::release(quint64 clientId)
{
    for (int i = 0; i < m_identities.size(); ++i) {
        if (m_identities.at(i).clientId == clientId) {
            const AgenticIdentity released = m_identities.takeAt(i);
            Q_EMIT identityReleased(released);
            return released;
        }
    }
    return AgenticIdentity{};
}

std::optional<AgenticIdentity> AgenticIdentityRegistry::identityFor(quint64 clientId) const
{
    if (clientId == 0) {
        return humanIdentity();
    }
    for (const AgenticIdentity &identity : m_identities) {
        if (identity.clientId == clientId) {
            return identity;
        }
    }
    return std::nullopt;
}

QVector<AgenticIdentity> AgenticIdentityRegistry::identities() const
{
    return m_identities;
}

int AgenticIdentityRegistry::clientCount() const
{
    return int(m_identities.size());
}

AgenticEvent AgenticIdentityRegistry::record(const AgenticIdentity &identity, AgenticEventKind kind,
                                             const QString &tool, const QString &summary, const QStringList &targetIds,
                                             std::optional<quint64> revision)
{
    AgenticEvent event;
    event.sequence = m_nextSequence++;
    event.at = QDateTime::currentDateTimeUtc();
    event.identity = identity;
    event.kind = kind;
    event.tool = tool;
    // Summaries land in legends and audit lines; apply the same
    // untrusted-text hygiene as names, with a longer cap.
    event.summary = sanitizeWithCap(summary, 200);
    if (event.summary.isEmpty()) {
        event.summary = tool.isEmpty() ? agenticEventKindName(kind) : tool;
    }
    event.targetIds = targetIds.mid(0, 64);
    event.tool = event.tool.left(128);
    event.revision = revision;
    m_history.append(event);
    while (m_history.size() > m_historyLimit) {
        m_history.removeFirst();
    }
    Q_EMIT eventAttributed(event);
    return event;
}

AgenticEvent AgenticIdentityRegistry::attribute(quint64 clientId, AgenticEventKind kind, const QString &tool,
                                                const QString &summary, const QStringList &targetIds,
                                                std::optional<quint64> revision)
{
    if (clientId == 0) {
        return attributeHuman(kind, summary, targetIds, revision);
    }
    std::optional<AgenticIdentity> identity = identityFor(clientId);
    if (!identity.has_value()) {
        // Never drop an audit event, never resurrect a live identity:
        // attribute it to a neutral unknown-agent snapshot.
        AgenticIdentity unknown;
        unknown.clientId = clientId;
        unknown.baseName = QStringLiteral("Unknown agent");
        unknown.displayName = QStringLiteral("Unknown agent");
        unknown.initials = QStringLiteral("?");
        unknown.slot = -1;
        unknown.color = QColor(0x99, 0x99, 0x99);
        unknown.onColor = agenticBestTextColor(unknown.color);
        unknown.colorName = QStringLiteral("grey");
        identity = unknown;
    }
    return record(identity.value(), kind, tool, summary, targetIds, revision);
}

AgenticEvent AgenticIdentityRegistry::attributeHuman(AgenticEventKind kind, const QString &summary,
                                                     const QStringList &targetIds, std::optional<quint64> revision)
{
    return record(humanIdentity(), kind, QString(), summary, targetIds, revision);
}

QVector<AgenticEvent> AgenticIdentityRegistry::history(int limit, std::optional<quint64> clientId) const
{
    QVector<AgenticEvent> result;
    for (const AgenticEvent &event : m_history) {
        if (clientId.has_value() && event.identity.clientId != clientId.value()) {
            continue;
        }
        result.append(event);
    }
    if (limit > 0 && result.size() > limit) {
        result = result.mid(result.size() - limit);
    }
    return result;
}

void AgenticIdentityRegistry::clearHistory()
{
    m_history.clear();
}

void AgenticIdentityRegistry::setHistoryLimit(int limit)
{
    m_historyLimit = std::max(1, limit);
    while (m_history.size() > m_historyLimit) {
        m_history.removeFirst();
    }
}

QJsonObject AgenticIdentityRegistry::toJson() const
{
    QJsonArray clients;
    for (const AgenticIdentity &identity : m_identities) {
        clients.append(identity.toJson());
    }
    QJsonObject object;
    object.insert(QStringLiteral("human"), humanIdentity().toJson());
    object.insert(QStringLiteral("clients"), clients);
    object.insert(QStringLiteral("clientCount"), clientCount());
    return object;
}

} // namespace Mcp
