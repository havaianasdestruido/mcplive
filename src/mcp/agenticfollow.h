/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

class QEvent;
class TimelineWidget;

namespace Mcp
{

/**
 * @brief Follow camera for the live agentic mode (Phase 19).
 *
 * When an MCP agent edits the open timeline, follow() pans (horizontal
 * scroll) and, only when needed, zooms the timeline view so the frame
 * range the agent just touched becomes visible — the "camera follows
 * the ghost cursor" half of the agentic window. It moves ONLY the
 * view: never the playhead, the selection or the active track, and it
 * never edits the document, so it is safe to call after any tool call
 * (including read-only ones the UI wants to point at).
 *
 * The human always wins. Concretely:
 *  - Off by default. Nothing moves until the integrator enables it
 *    (agentic-mode toggle); disabling cancels any running animation
 *    and drops any pending target immediately.
 *  - Any human input on the timeline (wheel, mouse press, key press,
 *    touch, native gesture), a zoom change that did not come from
 *    this class (zoom slider / shortcuts), a QML drag/pan in progress,
 *    or a scroll position that diverges from what this class last set
 *    (scrollbar drag, playback auto-scroll, edge scrolling) cancels
 *    the animation and starts a cooldown (default 4 s, extended by
 *    further input). follow() calls during cooldown are dropped, not
 *    queued: the camera never jumps to a stale target seconds later.
 *    The next fresh agent action after the cooldown resumes following.
 *  - Least invasive move: if the focus range is already comfortably
 *    visible, nothing moves. Scroll-only is preferred; zoom changes
 *    are capped per move and eased together with the scroll so the
 *    view glides instead of teleporting.
 *  - Bursts are coalesced (minimum interval between camera moves,
 *    latest target wins) and two agents alternating far apart cannot
 *    make the camera ping-pong (cross-agent dwell).
 *  - The view from before the first follow of an enabled session is
 *    remembered; restoreSavedView() returns to it, but only when the
 *    human explicitly asks — never automatically.
 *
 * Vertical (track) following is deliberately NOT done here: the QML
 * root exposes no setScrollPosY, and the only existing lever,
 * TimelineController::setActiveTrack(), would steal the human's
 * active track. AgentFocus::trackId is carried for the overlay /
 * a future QML hook; it does not move the view.
 *
 * GUI thread only, like the rest of the GUI MCP surface. One instance
 * per TimelineWidget; attach() again when the current timeline tab
 * changes. Integration points are listed in the Phase 19 a10 report:
 * this class is inert until constructed, attached and enabled.
 */
class AgenticFollowCam : public QObject
{
    Q_OBJECT
public:
    /** Frame range an agent action touched (inclusive, timeline frames). */
    struct AgentFocus
    {
        int startFrame = -1;
        int endFrame = -1; ///< < startFrame means "single frame at startFrame"
        int trackId = -1;  ///< informational only, see class docs
        QString agentId;   ///< distinguishes agents for the dwell rule; empty = default agent
        QString label;     ///< human-readable step, echoed in signals for the activity feed
    };

    enum class FollowResult {
        Moved,              ///< animation (or instant jump) started
        AlreadyVisible,     ///< focus comfortably on screen; view untouched
        Coalesced,          ///< merged into the pending target; will move shortly
        SuppressedDisabled, ///< toggle off (or suspended)
        SuppressedCooldown, ///< human recently took control; target dropped
        SuppressedHumanBusy,///< human is dragging/panning right now; target dropped
        NoViewport,         ///< no widget attached / not visible / QML root missing
        InvalidFocus,       ///< negative or empty frame range
    };
    Q_ENUM(FollowResult)

    enum class TakeoverReason {
        HumanInput,     ///< wheel / press / key / touch / gesture on the timeline
        ExternalZoom,   ///< scaleFactor changed by slider, shortcut, fit-zoom, ...
        ScrollDiverged, ///< scroll moved without us (scrollbar, playback, edge scroll)
        DragInProgress, ///< QML reports a clip drag, trim or pan
    };
    Q_ENUM(TakeoverReason)

    struct Config
    {
        int cooldownMs = 4000;       ///< hands-off period after human takeover
        int minMoveIntervalMs = 350; ///< coalescing window for agent bursts
        int crossAgentDwellMs = 1200;///< min time before another agent may yank the camera far away
        double marginFraction = 0.12;///< viewport margin kept around the focus (each side)
        double minFocusFraction = 0.18;///< zoom in if focus is narrower than this share of the viewport
        double maxZoomRatioPerMove = 4.0;///< cap on zoom change in a single move (either direction)
        double minScale = 0.001;     ///< absolute px/frame floor (comboScale range, timelinewidget.cpp)
        double maxScale = 32.0;      ///< absolute px/frame ceiling
        int minAnimMs = 250;
        int maxAnimMs = 700;
        double animDurationScale = 1.0;///< Phase 19 speed setting; 0 = instant, 2 = half speed
    };

    explicit AgenticFollowCam(QObject *parent = nullptr);
    ~AgenticFollowCam() override;

    /** Bind to a timeline view (nullptr detaches). Cancels any animation.
     *  Does not enable following. Safe to call on tab switches. */
    void attach(TimelineWidget *widget);
    TimelineWidget *widget() const;

    /** Master toggle (agentic mode). Default OFF. Turning off cancels
     *  animation + pending target and forgets the saved view. */
    void setEnabled(bool enabled);
    bool isEnabled() const { return m_enabled; }

    /** Temporary suspension (e.g. agent paused) without forgetting the
     *  toggle or the saved view. Cancels animation + pending target. */
    void setSuspended(bool suspended);
    bool isSuspended() const { return m_suspended; }

    void setConfig(const Config &config);
    Config config() const { return m_config; }

    /** Point the camera at an agent action. See class docs for the
     *  suppression rules; the result says exactly what happened. */
    FollowResult follow(const AgentFocus &focus);

    /** Human explicitly asks to go back to the pre-follow view.
     *  False when no view was saved or no viewport is attached.
     *  Works while disabled/cooldown: it is the human's own command. */
    bool restoreSavedView();
    bool hasSavedView() const { return m_savedViewValid; }

    bool isAnimating() const { return m_animTimer.isActive(); }
    bool inCooldown() const;
    int cooldownRemainingMs() const;

    /** Guard for synthetic input the agent overlay may generate: while
     *  the counter is > 0, widget events are not treated as human
     *  takeover. Prefer overlays that never synthesize QWidget events;
     *  this exists so one that does cannot fight the camera. */
    void beginAgentGesture();
    void endAgentGesture();

Q_SIGNALS:
    void enabledChanged(bool enabled);
    void suspendedChanged(bool suspended);
    void cooldownChanged(bool inCooldown);
    void humanTakeover(Mcp::AgenticFollowCam::TakeoverReason reason);
    void followStarted(const QString &agentId, const QString &label, int startFrame, int endFrame);
    void followFinished(bool completed); ///< false = cancelled (takeover/toggle/new target)
    void viewRestored();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct ViewState
    {
        double scale = 0.0;  ///< px per frame (TimelineController::scaleFactor)
        int scrollPx = 0;    ///< QML scrollView.contentX
    };

    bool readView(ViewState *view, int *viewportWidthPx) const;
    void applyView(const ViewState &view);
    bool humanBusy() const;
    void startMove(const AgentFocus &focus, const ViewState &from, const ViewState &to);
    void cancelAnimation(bool completed);
    void noteTakeover(TakeoverReason reason);
    void onAnimTick();
    void onPendingTimeout();
    void onScaleFactorChanged();
    FollowResult followNow(const AgentFocus &focus);

    QPointer<TimelineWidget> m_widget;
    Config m_config;
    bool m_enabled = false;
    bool m_suspended = false;
    int m_agentGestureDepth = 0;
    bool m_applyingView = false; ///< true while we set scale/scroll ourselves

    QElapsedTimer m_clock;          ///< monotonic, started in ctor
    qint64 m_cooldownUntilMs = 0;   ///< on m_clock
    bool m_cooldownSignalled = false;
    QTimer m_cooldownTimer;         ///< fires cooldownChanged(false) at expiry

    QTimer m_animTimer;
    ViewState m_animFrom;
    ViewState m_animTo;
    qint64 m_animStartMs = 0;
    int m_animDurationMs = 0;
    int m_expectedScrollPx = 0;     ///< last scroll we set (divergence check)

    bool m_hasPending = false;
    AgentFocus m_pendingFocus;
    QTimer m_pendingTimer;
    qint64 m_lastMoveStartMs = -1;
    QString m_lastMoveAgentId;
    int m_lastTargetCenterFrame = -1;

    ViewState m_savedView;
    bool m_savedViewValid = false;
};

/** Pure camera math, split out for unit tests (no GUI needed).
 *  Given the current view and a focus range, compute the least
 *  invasive target view. needsMove=false means the focus is already
 *  comfortably visible and target == current. */
struct FollowTarget
{
    bool needsMove = false;
    double targetScale = 0.0;
    int targetScrollPx = 0;
};
FollowTarget computeFollowTarget(int viewportWidthPx, double currentScale, int currentScrollPx, int focusStartFrame, int focusEndFrame,
                                 const AgenticFollowCam::Config &config);

} // namespace Mcp
