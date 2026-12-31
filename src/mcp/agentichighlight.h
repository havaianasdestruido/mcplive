/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QAbstractListModel>
#include <QColor>
#include <QTimer>
#include <QVariantList>
#include <QVector>

#include <functional>

namespace Mcp {

/**
 * @brief Temporary "the agent just touched this clip" highlights
 *        (Phase 19, live agentic mode).
 *
 * When an MCP tool mutates a timeline clip, the integrator calls
 * highlight(itemId, ...) and the clip glows in the agent's colour for
 * a few seconds, fading out at the end, so the user can follow what
 * the agent is doing on the visible timeline without the edit
 * stealing their place.
 *
 * Identity: `itemId` is the timeline session id — the same int the
 * timeline selection uses (TimelineModel::getCurrentSelection(),
 * requestAddToSelection(int)) and the same int Clip.qml already
 * receives as `clipId`. MCP tools resolve their persistent
 * `clip:<uuid>` ids to this session id first (see ids.h resolveId);
 * the original entity id can be passed along as `entityId` for
 * labelling/audit, but matching in QML is always by itemId.
 *
 * Deliberately NOT the selection: highlighting never calls
 * requestAddToSelection()/requestClearSelection(), never touches
 * TimelineModel's m_currentSelection and never pushes anything on
 * the undo stack. The user's own selection (red border in Clip.qml,
 * driven by its `selected` property) survives agent edits, which is
 * what lets the user keep editing alongside the agent. A clip can be
 * selected, highlighted, both, or neither; the QML overlay draws the
 * highlight glow independently of the selection border.
 *
 * QML consumption, two ways:
 *  - As a model (preferred for overlays/audit lists): roles itemId,
 *    entityId, color, label, opacity, remainingMs, progress.
 *    opacity/remainingMs/progress update via dataChanged on every
 *    tick (~30 fps) while a highlight is fading; during the hold
 *    phase (opacity constant) the model sleeps until fade start
 *    instead of waking bindings for no visual change (a24).
 *  - From a clip delegate that already knows its clipId:
 *        opacity: { agentHighlights.revision;
 *                   return agentHighlights.opacityFor(clipId); }
 *    Reading `revision` (bumped on structural changes and fade
 *    ticks) is what makes the binding re-evaluate; opacityFor()
 *    alone is a plain call.
 *  - `highlights` is a QVariantList snapshot (one QVariantMap per
 *    active highlight) for consumers that cannot take a model. It
 *    is rebuilt on structural changes (add/refresh/remove/clear);
 *    per-frame opacity belongs to the model roles / opacityFor().
 *
 * Semantics:
 *  - Re-highlighting an itemId refreshes it in place (new colour /
 *    label, expiry restarted); there is never more than one row per
 *    itemId.
 *  - Opacity is 1 until the fade window (last fadeDurationMs of the
 *    lifetime, clamped to the lifetime), then falls linearly to 0;
 *    the row is removed at expiry and highlightExpired() fires.
 *  - The list is capped (maxHighlights, oldest-expiring evicted
 *    first) so a runaway agent cannot flood the view.
 *  - Purely visual/session state: nothing is persisted, nothing
 *    marks the document modified. Call clear() on document switch
 *    or close — itemIds are only meaningful within one document.
 *  - GUI thread only, like the rest of the MCP GUI surface.
 */
class AgenticHighlightModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(bool active READ isActive NOTIFY countChanged)
    Q_PROPERTY(QVariantList highlights READ highlights NOTIFY highlightsChanged)
    Q_PROPERTY(quint64 revision READ revision NOTIFY revisionChanged)
    Q_PROPERTY(int defaultDurationMs READ defaultDurationMs WRITE setDefaultDurationMs NOTIFY defaultsChanged)
    Q_PROPERTY(int fadeDurationMs READ fadeDurationMs WRITE setFadeDurationMs NOTIFY defaultsChanged)
    Q_PROPERTY(QColor defaultColor READ defaultColor WRITE setDefaultColor NOTIFY defaultsChanged)

public:
    enum Role {
        ItemIdRole = Qt::UserRole + 1,
        EntityIdRole,
        ColorRole,
        LabelRole,
        OpacityRole,
        RemainingMsRole,
        ProgressRole,
    };
    Q_ENUM(Role)

    static constexpr int kDefaultDurationMs = 2400;
    static constexpr int kDefaultFadeMs = 600;
    static constexpr int kTickMs = 33; // ~30 fps fade
    static constexpr int kMaxDurationMs = 60000;
    static constexpr int kDefaultMaxHighlights = 256;

    explicit AgenticHighlightModel(QObject *parent = nullptr);

    // QAbstractListModel
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const { return static_cast<int>(m_entries.size()); }
    bool isActive() const { return !m_entries.isEmpty(); }
    quint64 revision() const { return m_revision; }
    QVariantList highlights() const;

    int defaultDurationMs() const { return m_defaultDurationMs; }
    void setDefaultDurationMs(int ms);
    int fadeDurationMs() const { return m_fadeDurationMs; }
    void setFadeDurationMs(int ms);
    QColor defaultColor() const { return m_defaultColor; }
    void setDefaultColor(const QColor &color);
    int maxHighlights() const { return m_maxHighlights; }
    void setMaxHighlights(int max);

    /**
     * Mark (or refresh) the highlight on a timeline item.
     * durationMs <= 0 uses defaultDurationMs(); an invalid colour
     * uses defaultColor(). Returns false and does nothing for
     * itemId < 0. `label` is a short human tag (agent/tool name,
     * e.g. "split clip"); `entityId` is the optional persistent
     * MCP id ("clip:<uuid>") the edit was addressed by.
     */
    Q_INVOKABLE bool highlight(int itemId, const QColor &color = QColor(), int durationMs = 0, const QString &label = QString(),
                               const QString &entityId = QString());
    /** Highlight several items at once (e.g. both halves of a split,
     *  every clip a ripple moved). Invalid ids are skipped. */
    Q_INVOKABLE void highlightMany(const QVariantList &itemIds, const QColor &color = QColor(), int durationMs = 0,
                                   const QString &label = QString());
    Q_INVOKABLE bool removeHighlight(int itemId);
    Q_INVOKABLE void clear();

    Q_INVOKABLE bool contains(int itemId) const;
    /** Current fade opacity for itemId, 0 when not highlighted. */
    Q_INVOKABLE double opacityFor(int itemId) const;
    Q_INVOKABLE QColor colorFor(int itemId) const;
    Q_INVOKABLE QString labelFor(int itemId) const;

    /** Test hook: replace the wall clock (ms since epoch). Passing
     *  an empty function restores the real clock. Production code
     *  never calls this. */
    void setClockForTest(std::function<qint64()> clock);

Q_SIGNALS:
    void countChanged();
    void highlightsChanged();
    void revisionChanged();
    void defaultsChanged();
    void highlightAdded(int itemId);
    void highlightRefreshed(int itemId);
    void highlightExpired(int itemId);
    void highlightRemoved(int itemId);

private:
    struct Entry {
        int itemId = -1;
        QString entityId;
        QColor color;
        QString label;
        qint64 startedMs = 0;
        qint64 expiresMs = 0;
        int durationMs = 0;
        int fadeMs = 0;
    };

    qint64 nowMs() const;
    int indexOf(int itemId) const;
    static double opacityAt(const Entry &entry, qint64 now);
    void removeRowAt(int row, bool expired);
    void updateTimer();
    void bumpRevision();
    void onTick();

    QVector<Entry> m_entries;
    QTimer m_tick;
    std::function<qint64()> m_clock;
    quint64 m_revision = 0;
    int m_defaultDurationMs = kDefaultDurationMs;
    int m_fadeDurationMs = kDefaultFadeMs;
    // Cyan: distinct from the red selection border in Clip.qml and
    // from typical clip tag colours. Multi-agent setups pass their
    // own colour per highlight() call instead.
    QColor m_defaultColor = QColor(0x00, 0xc2, 0xff);
    int m_maxHighlights = kDefaultMaxHighlights;
};

} // namespace Mcp
