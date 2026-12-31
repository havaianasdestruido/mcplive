/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QColor>
#include <QDateTime>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QVector>

#include <optional>

namespace Mcp
{

/**
 * @brief Per-client identity for the live agentic mode (Phase 19).
 *
 * When several MCP clients edit the same window at once, every ghost
 * cursor, timeline highlight, undo entry and audit line needs to answer
 * "who did this?" at a glance. This registry gives each connected MCP
 * client a stable display name plus a redundant visual identity:
 *
 *  - a color from the Okabe-Ito palette, chosen because its eight hues
 *    stay distinguishable under the common forms of color-vision
 *    deficiency (the black slot is replaced by mid grey so the identity
 *    also survives dark timeline backgrounds);
 *  - a shape (circle, square, triangle, ...) and, once more than eight
 *    clients are connected, a fill pattern -- identity is NEVER carried
 *    by color alone, so legends, cursors and highlights must render at
 *    least name/initials + shape next to the color;
 *  - initials for the small cursor badge, and a text color (black or
 *    white, whichever contrasts more) for text drawn on the color.
 *
 * Assignment is stable for the life of a connection: a slot freed by a
 * disconnect is only handed to a later client, existing clients are
 * never recolored or renumbered, and a reconnecting client that presents
 * the same @p clientKey reclaims its old slot when it is still free.
 * With eight or fewer clients every color/shape pair is unique; beyond
 * that, slots repeat with a different pattern and a higher cycle number
 * (the least-used slot is always picked first).
 *
 * The human editor is a first-class identity too (clientId 0, neutral
 * grey, "You"), so event attribution can tell human edits, agent edits
 * and undo/redo apart in one history -- the input for per-author undo
 * and for the visual audit trail.
 *
 * This header is deliberately free of editor/widget dependencies
 * (QtCore + QColor only): the GUI layer renders identities, the server
 * layer feeds names from the MCP handshake, and tests can drive the
 * registry without a window. Threading: main (GUI) thread only, like
 * the rest of the MCP layer; no locking is done here.
 */

/// Redundant non-color encoding, one per palette slot.
enum class AgenticShape {
    Circle,
    Square,
    Triangle,
    Diamond,
    Pentagon,
    Hexagon,
    Cross,
    Star,
};

/// Fill pattern; Solid for the first eight clients, then cycles so a
/// repeated color/shape pair is still visually distinct.
enum class AgenticPattern {
    Solid,
    Striped,
    Dotted,
    CrossHatched,
};

/// What an attributed event describes. ToolCall is a read or a call
/// whose effect is unknown to the caller; Mutation is a call that
/// changed the document (and therefore owns an undo step).
enum class AgenticEventKind {
    Connected,
    Disconnected,
    ToolCall,
    Mutation,
    DryRun,
    Undo,
    Redo,
    Paused,
    Resumed,
    Error,
    Note,
};

/// One palette slot: the identity ingredients before a name is attached.
struct AgenticPaletteEntry {
    int slot = -1;
    QColor color;
    /// Black or white, whichever has the higher WCAG contrast on color.
    QColor onColor;
    AgenticShape shape = AgenticShape::Circle;
    /// Human color name ("blue", "orange", ...) for legends and for
    /// screen-reader text; never rely on the hue alone.
    QString colorName;
};

/// A connected client's identity. Copies are snapshots: after a
/// disconnect the snapshot stays valid for history/audit rendering.
struct AgenticIdentity {
    /// Transport client id; 0 is reserved for the human editor.
    quint64 clientId = 0;
    /// Opaque stable key supplied by the host (e.g. clientInfo
    /// name+version, or the transport session id). Used only to reclaim
    /// a color slot on reconnect; never shown and never trusted as a
    /// display name.
    QString clientKey;
    /// Sanitized name as presented by the client ("Claude Code").
    QString baseName;
    /// baseName, disambiguated among live clients ("Claude Code (2)").
    QString displayName;
    /// One or two letters for the cursor badge ("CC").
    QString initials;
    int slot = -1;  ///< Palette slot 0..7; -1 for the human.
    int cycle = 0;   ///< 0 for the first eight clients, then 1, 2, ...
    QColor color;
    QColor onColor;  ///< Text color to draw on top of color.
    AgenticShape shape = AgenticShape::Circle;
    AgenticPattern pattern = AgenticPattern::Solid;
    QString colorName;
    QDateTime connectedAt;
    bool human = false;

    bool isValid() const { return human || slot >= 0; }
    /// "Claude Code (2) - blue circle", for legends/tooltips/a11y text.
    QString label() const;
    /// color adjusted (hue preserved) until it contrasts at least
    /// @p minRatio (WCAG graphical-object guidance: 3.0) with
    /// @p background. Use this, not the raw color, on timeline surfaces
    /// whose background follows the user's theme.
    QColor colorOn(const QColor &background, double minRatio = 3.0) const;
    QJsonObject toJson() const;
    QVariantMap toVariantMap() const;
};

/// One attributed event: who did what, with the identity snapshot taken
/// at attribution time so history survives disconnects and renames.
struct AgenticEvent {
    quint64 sequence = 0; ///< Monotonic per registry, starting at 1.
    QDateTime at;
    AgenticIdentity identity;
    AgenticEventKind kind = AgenticEventKind::Note;
    QString tool;         ///< MCP tool name, when applicable.
    QString summary;      ///< Short human line ("Split 3 clips").
    QStringList targetIds; ///< Affected entity ids (clip/track/...).
    /// Document revision after the event, when the caller knows it
    /// (Mcp::currentRevision()); lets the UI jump from an audit line to
    /// the matching undo step.
    std::optional<quint64> revision;

    QJsonObject toJson() const;
    QVariantMap toVariantMap() const;
};

/** The eight Okabe-Ito slots, in assignment order. The order spreads
 *  the most confusable hues apart, so the first few clients -- the
 *  common case -- are also the most distinguishable. */
QVector<AgenticPaletteEntry> agenticPalette();
int agenticPaletteSize();

QString agenticShapeName(AgenticShape shape);
QString agenticPatternName(AgenticPattern pattern);
QString agenticEventKindName(AgenticEventKind kind);

/** Strip control/format characters, collapse whitespace and cap the
 *  length of a client-supplied name. Returns an empty string when
 *  nothing printable remains; the registry then falls back to a
 *  generated name. Client names are untrusted input (any local process
 *  can claim to be "Claude Code"), so this is also the place that keeps
 *  bidi/zero-width tricks out of the UI. */
QString sanitizeAgenticName(const QString &rawName);
QString agenticInitialsFor(const QString &displayName);

/** WCAG 2.x relative luminance and contrast ratio (1.0 .. 21.0). */
double agenticRelativeLuminance(const QColor &color);
double agenticContrastRatio(const QColor &a, const QColor &b);
/** Black or white, whichever contrasts more with @p background. */
QColor agenticBestTextColor(const QColor &background);
/** @p color with lightness stepped (hue/saturation preserved) until it
 *  reaches @p minRatio against @p background; black/white fallback when
 *  the hue cannot get there. Alpha is preserved. */
QColor agenticAccessibleVariant(const QColor &color, const QColor &background, double minRatio = 3.0);

/**
 * Registry of live client identities plus the bounded attributed-event
 * history. Construct one per window in tests; the GUI uses instance().
 */
class AgenticIdentityRegistry : public QObject
{
    Q_OBJECT
public:
    /// Process-wide registry for the GUI layer.
    static AgenticIdentityRegistry &instance();

    explicit AgenticIdentityRegistry(QObject *parent = nullptr);

    /** Assign (or return the existing) identity for a connection.
     *  @p rawName is the clientInfo name when known, empty at connect
     *  time -- call updateName() once the handshake reveals it; the
     *  color/shape never change on rename. Assigning the same
     *  @p clientId twice is idempotent. clientId 0 is reserved for the
     *  human and returns the human identity. */
    AgenticIdentity assign(quint64 clientId, const QString &clientKey, const QString &rawName = QString());
    /** Attach the real clientInfo name after initialize/discover.
     *  No-op (invalid identity) for an unknown clientId. */
    AgenticIdentity updateName(quint64 clientId, const QString &rawName);
    /** Free the slot. The identity snapshot in past events is kept, and
     *  the clientKey->slot memory lets a reconnect reclaim the color.
     *  Returns the released identity, or an invalid one if unknown. */
    AgenticIdentity release(quint64 clientId);

    std::optional<AgenticIdentity> identityFor(quint64 clientId) const;
    /// Live agent identities in connection order (human excluded).
    QVector<AgenticIdentity> identities() const;
    int clientCount() const;
    /// The reserved human identity (clientId 0).
    AgenticIdentity humanIdentity() const;

    /** Record an event attributed to a client. Unknown clientIds are
     *  still recorded, as "Unknown agent" in neutral grey -- an audit
     *  trail must not silently drop events -- but they do not create a
     *  live identity. Emits eventAttributed(). */
    AgenticEvent attribute(quint64 clientId, AgenticEventKind kind, const QString &tool, const QString &summary,
                           const QStringList &targetIds = QStringList(),
                           std::optional<quint64> revision = std::nullopt);
    AgenticEvent attributeHuman(AgenticEventKind kind, const QString &summary,
                                const QStringList &targetIds = QStringList(),
                                std::optional<quint64> revision = std::nullopt);

    /// Newest-last history, optionally filtered to one client
    /// (std::nullopt = everyone, 0 = human only). @p limit <= 0 = all
    /// retained events.
    QVector<AgenticEvent> history(int limit = 0, std::optional<quint64> clientId = std::nullopt) const;
    void clearHistory();
    /// Cap on retained events (oldest dropped). Default 512.
    void setHistoryLimit(int limit);
    int historyLimit() const { return m_historyLimit; }

    /// Whole live state for status bars / app_status / QML models:
    /// {human: {...}, clients: [...], clientCount: n}.
    QJsonObject toJson() const;

Q_SIGNALS:
    void identityAssigned(const Mcp::AgenticIdentity &identity);
    void identityRenamed(const Mcp::AgenticIdentity &identity);
    void identityReleased(const Mcp::AgenticIdentity &identity);
    void eventAttributed(const Mcp::AgenticEvent &event);

private:
    AgenticIdentity makeIdentity(quint64 clientId, const QString &clientKey, const QString &rawName);
    QString disambiguate(const QString &baseName, quint64 selfClientId) const;
    AgenticEvent record(const AgenticIdentity &identity, AgenticEventKind kind, const QString &tool,
                        const QString &summary, const QStringList &targetIds, std::optional<quint64> revision);

    QVector<AgenticIdentity> m_identities; ///< Connection order.
    // clientKey -> last slot, so a reconnecting client keeps its color.
    // Bounded (oldest evicted) in assign(); keys are untrusted strings.
    QVector<QPair<QString, int>> m_rememberedSlots;
    QVector<AgenticEvent> m_history;
    quint64 m_nextSequence = 1;
    int m_historyLimit = 512;
    int m_anonymousCount = 0; ///< For generated "Agent N" names.
};

} // namespace Mcp

Q_DECLARE_METATYPE(Mcp::AgenticIdentity)
Q_DECLARE_METATYPE(Mcp::AgenticEvent)
