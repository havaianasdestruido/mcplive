/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/agenticfollow.h"

#include "timeline2/view/timelinecontroller.h"
#include "timeline2/view/timelinewidget.h"

#include <QEvent>
#include <QKeyEvent>
#include <QQuickItem>
#include <QThread>
#include <QtMath>

#include <cmath>

namespace Mcp
{

namespace
{
constexpr int kScrollDivergenceTolerancePx = 3;
constexpr int kAnimTickMs = 16; // ~60 fps glide

double easeInOutCubic(double t)
{
    return t < 0.5 ? 4.0 * t * t * t : 1.0 - std::pow(-2.0 * t + 2.0, 3.0) / 2.0;
}
} // namespace

FollowTarget computeFollowTarget(int viewportWidthPx, double currentScale, int currentScrollPx, int focusStartFrame, int focusEndFrame,
                                 const AgenticFollowCam::Config &config)
{
    FollowTarget result;
    result.targetScale = currentScale;
    result.targetScrollPx = currentScrollPx;
    if (viewportWidthPx <= 0 || currentScale <= 0.0 || focusStartFrame < 0) {
        return result;
    }
    const int endFrame = qMax(focusStartFrame, focusEndFrame);
    const double spanFrames = qMax(1, endFrame - focusStartFrame);
    const double centerFrame = focusStartFrame + (endFrame - focusStartFrame) / 2.0;
    const double marginPx = config.marginFraction * viewportWidthPx;
    const double focusStartPx = focusStartFrame * currentScale;
    const double focusEndPx = endFrame * currentScale;
    const double focusWidthPx = spanFrames * currentScale;

    // Least invasive first: comfortably on screen means hands off,
    // even if the focus is not centered. Only a really tiny focus
    // (agent editing a few frames at a very zoomed-out view) still
    // earns a zoom-in so the human can actually see the action.
    const bool comfortablyVisible = focusStartPx >= currentScrollPx + marginPx / 2.0 && focusEndPx <= currentScrollPx + viewportWidthPx - marginPx / 2.0 &&
                                    focusWidthPx >= viewportWidthPx * config.minFocusFraction / 2.0;
    if (comfortablyVisible) {
        return result;
    }

    double desiredScale = currentScale;
    const double usablePx = viewportWidthPx * (1.0 - 2.0 * config.marginFraction);
    if (focusWidthPx > usablePx) {
        // Too wide: zoom out just enough to fit with margins.
        desiredScale = usablePx / spanFrames;
    } else if (focusWidthPx < viewportWidthPx * config.minFocusFraction) {
        // Too small to read: zoom in until it takes a fair share.
        desiredScale = viewportWidthPx * config.minFocusFraction / spanFrames;
    }
    // Cap the zoom change per move so one action never throws the
    // human to a completely different magnification, then clamp to
    // the absolute range the zoom slider itself can produce.
    desiredScale = qBound(currentScale / config.maxZoomRatioPerMove, desiredScale, currentScale * config.maxZoomRatioPerMove);
    desiredScale = qBound(config.minScale, desiredScale, config.maxScale);

    double targetScrollPx;
    if (spanFrames * desiredScale > usablePx) {
        // Still wider than the viewport (zoom-out was capped): align
        // the start of the action with the left margin so its
        // beginning is visible instead of centering on the middle.
        targetScrollPx = focusStartFrame * desiredScale - marginPx;
    } else {
        targetScrollPx = centerFrame * desiredScale - viewportWidthPx / 2.0;
    }
    result.targetScale = desiredScale;
    result.targetScrollPx = qMax(0, qRound(targetScrollPx));
    result.needsMove = qAbs(result.targetScrollPx - currentScrollPx) > 2 || qAbs(desiredScale / currentScale - 1.0) > 0.01;
    if (!result.needsMove) {
        result.targetScale = currentScale;
        result.targetScrollPx = currentScrollPx;
    }
    return result;
}

AgenticFollowCam::AgenticFollowCam(QObject *parent)
    : QObject(parent)
{
    m_clock.start();
    m_animTimer.setInterval(kAnimTickMs);
    connect(&m_animTimer, &QTimer::timeout, this, &AgenticFollowCam::onAnimTick);
    m_pendingTimer.setSingleShot(true);
    connect(&m_pendingTimer, &QTimer::timeout, this, &AgenticFollowCam::onPendingTimeout);
    m_cooldownTimer.setSingleShot(true);
    connect(&m_cooldownTimer, &QTimer::timeout, this, [this]() {
        if (!inCooldown() && m_cooldownSignalled) {
            m_cooldownSignalled = false;
            Q_EMIT cooldownChanged(false);
        }
    });
}

AgenticFollowCam::~AgenticFollowCam()
{
    if (m_widget) {
        m_widget->removeEventFilter(this);
    }
}

void AgenticFollowCam::attach(TimelineWidget *widget)
{
    if (m_widget == widget) {
        return;
    }
    cancelAnimation(false);
    m_hasPending = false;
    m_pendingTimer.stop();
    m_savedViewValid = false;
    if (m_widget) {
        m_widget->removeEventFilter(this);
        disconnect(m_widget->controller(), &TimelineController::scaleFactorChanged, this, &AgenticFollowCam::onScaleFactorChanged);
    }
    m_widget = widget;
    if (m_widget) {
        m_widget->installEventFilter(this);
        connect(m_widget->controller(), &TimelineController::scaleFactorChanged, this, &AgenticFollowCam::onScaleFactorChanged);
    }
}

TimelineWidget *AgenticFollowCam::widget() const
{
    return m_widget.data();
}

void AgenticFollowCam::setEnabled(bool enabled)
{
    if (m_enabled == enabled) {
        return;
    }
    m_enabled = enabled;
    if (!enabled) {
        cancelAnimation(false);
        m_hasPending = false;
        m_pendingTimer.stop();
        m_savedViewValid = false;
        m_cooldownUntilMs = 0;
        m_cooldownTimer.stop();
        if (m_cooldownSignalled) {
            m_cooldownSignalled = false;
            Q_EMIT cooldownChanged(false);
        }
    }
    Q_EMIT enabledChanged(enabled);
}

void AgenticFollowCam::setSuspended(bool suspended)
{
    if (m_suspended == suspended) {
        return;
    }
    m_suspended = suspended;
    if (suspended) {
        cancelAnimation(false);
        m_hasPending = false;
        m_pendingTimer.stop();
    }
    Q_EMIT suspendedChanged(suspended);
}

void AgenticFollowCam::setConfig(const Config &config)
{
    m_config = config;
    m_config.cooldownMs = qBound(0, m_config.cooldownMs, 60000);
    m_config.minMoveIntervalMs = qBound(0, m_config.minMoveIntervalMs, 10000);
    m_config.crossAgentDwellMs = qBound(0, m_config.crossAgentDwellMs, 30000);
    m_config.marginFraction = qBound(0.0, m_config.marginFraction, 0.4);
    m_config.minFocusFraction = qBound(0.01, m_config.minFocusFraction, 0.9);
    m_config.maxZoomRatioPerMove = qBound(1.0, m_config.maxZoomRatioPerMove, 16.0);
    m_config.minScale = qMax(0.0001, m_config.minScale);
    m_config.maxScale = qMax(m_config.minScale, m_config.maxScale);
    m_config.minAnimMs = qBound(0, m_config.minAnimMs, 5000);
    m_config.maxAnimMs = qBound(m_config.minAnimMs, m_config.maxAnimMs, 10000);
    m_config.animDurationScale = qBound(0.0, m_config.animDurationScale, 8.0);
}

bool AgenticFollowCam::inCooldown() const
{
    return m_clock.elapsed() < m_cooldownUntilMs;
}

int AgenticFollowCam::cooldownRemainingMs() const
{
    return int(qMax<qint64>(0, m_cooldownUntilMs - m_clock.elapsed()));
}

void AgenticFollowCam::beginAgentGesture()
{
    ++m_agentGestureDepth;
}

void AgenticFollowCam::endAgentGesture()
{
    m_agentGestureDepth = qMax(0, m_agentGestureDepth - 1);
}

bool AgenticFollowCam::readView(ViewState *view, int *viewportWidthPx) const
{
    if (!m_widget || !m_widget->isVisible() || !m_widget->rootObject() || !m_widget->controller()) {
        return false;
    }
    QQuickItem *root = m_widget->rootObject();
    const double scale = m_widget->controller()->scaleFactor();
    if (scale <= 0.0) {
        return false;
    }
    QVariant scrollValue;
    if (!QMetaObject::invokeMethod(root, "getScrollPos", Qt::DirectConnection, Q_RETURN_ARG(QVariant, scrollValue))) {
        return false;
    }
    // scrollView spans root.width - headerWidth in Timeline.qml.
    const int headerWidth = root->property("headerWidth").toInt();
    const int viewport = qRound(root->width()) - qMax(0, headerWidth);
    if (viewport < 50) {
        return false;
    }
    view->scale = scale;
    view->scrollPx = qMax(0, scrollValue.toInt());
    if (viewportWidthPx) {
        *viewportWidthPx = viewport;
    }
    return true;
}

void AgenticFollowCam::applyView(const ViewState &view)
{
    if (!m_widget || !m_widget->rootObject() || !m_widget->controller()) {
        return;
    }
    m_applyingView = true;
    if (qAbs(view.scale - m_widget->controller()->scaleFactor()) > 1e-9) {
        // Emits updateZoom (slider stays in sync, QSignalBlocker on
        // that side) and scaleFactorChanged; the QML onTimeScaleChanged
        // handler recenters on the playhead, so scroll must be set
        // right after, in the same GUI-thread turn, before any frame
        // is rendered — no visible jump.
        m_widget->controller()->setScaleFactor(view.scale);
    }
    // DirectConnection on purpose: TimelineController::setScrollPos()
    // queues, which would lag the animation by an event-loop turn.
    QMetaObject::invokeMethod(m_widget->rootObject(), "setScrollPos", Qt::DirectConnection, Q_ARG(QVariant, view.scrollPx));
    m_expectedScrollPx = view.scrollPx;
    m_applyingView = false;
}

bool AgenticFollowCam::humanBusy() const
{
    if (!m_widget || !m_widget->rootObject()) {
        return false;
    }
    QQuickItem *root = m_widget->rootObject();
    // Readonly QML properties in Timeline.qml; invalid QVariant (older
    // QML) reads as false rather than blocking the camera forever.
    return root->property("dragInProgress").toBool() || root->property("isPanning").toBool();
}

AgenticFollowCam::FollowResult AgenticFollowCam::follow(const AgentFocus &focus)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (focus.startFrame < 0) {
        return FollowResult::InvalidFocus;
    }
    if (!m_enabled || m_suspended) {
        return FollowResult::SuppressedDisabled;
    }
    if (inCooldown()) {
        // Dropped, not queued: no stale jump when the cooldown ends.
        m_hasPending = false;
        m_pendingTimer.stop();
        return FollowResult::SuppressedCooldown;
    }
    ViewState view;
    int viewport = 0;
    if (!readView(&view, &viewport)) {
        return FollowResult::NoViewport;
    }
    if (humanBusy()) {
        // The press that started the drag already began the cooldown
        // via eventFilter; do not extend it from the agent side.
        return FollowResult::SuppressedHumanBusy;
    }

    const qint64 now = m_clock.elapsed();
    const int centerFrame = focus.startFrame + (qMax(focus.startFrame, focus.endFrame) - focus.startFrame) / 2;
    const double visibleFrames = viewport / view.scale;
    const bool farFromLastTarget = m_lastTargetCenterFrame >= 0 && qAbs(centerFrame - m_lastTargetCenterFrame) > visibleFrames;
    const bool otherAgent = !m_lastMoveAgentId.isEmpty() && focus.agentId != m_lastMoveAgentId;

    qint64 waitMs = 0;
    if (m_lastMoveStartMs >= 0) {
        // Burst coalescing: at most one camera move per interval.
        waitMs = qMax(waitMs, m_lastMoveStartMs + m_config.minMoveIntervalMs - now);
        // Two agents working far apart must not ping-pong the camera.
        if (otherAgent && farFromLastTarget) {
            waitMs = qMax(waitMs, m_lastMoveStartMs + m_config.crossAgentDwellMs - now);
        }
    }
    const bool smoothRetarget = isAnimating() && !farFromLastTarget;
    if (waitMs > 0 && !smoothRetarget) {
        // Redirecting a glide to a nearby target is smooth; a far
        // jump mid-glide (even from the same agent in a burst) would
        // restart the animation repeatedly and never arrive, so it
        // coalesces instead, latest target wins.
        m_pendingFocus = focus;
        m_hasPending = true;
        m_pendingTimer.start(int(waitMs));
        return FollowResult::Coalesced;
    }
    return followNow(focus);
}

AgenticFollowCam::FollowResult AgenticFollowCam::followNow(const AgentFocus &focus)
{
    if (!m_enabled || m_suspended) {
        return FollowResult::SuppressedDisabled;
    }
    if (inCooldown()) {
        return FollowResult::SuppressedCooldown;
    }
    ViewState view;
    int viewport = 0;
    if (!readView(&view, &viewport)) {
        return FollowResult::NoViewport;
    }
    if (humanBusy()) {
        return FollowResult::SuppressedHumanBusy;
    }
    const FollowTarget target = computeFollowTarget(viewport, view.scale, view.scrollPx, focus.startFrame, focus.endFrame, m_config);
    if (!target.needsMove) {
        m_hasPending = false;
        m_pendingTimer.stop();
        return FollowResult::AlreadyVisible;
    }
    if (!m_savedViewValid) {
        m_savedView = view;
        m_savedViewValid = true;
    }
    m_hasPending = false;
    m_pendingTimer.stop();
    startMove(focus, view, ViewState{target.targetScale, target.targetScrollPx});
    return FollowResult::Moved;
}

void AgenticFollowCam::startMove(const AgentFocus &focus, const ViewState &from, const ViewState &to)
{
    if (m_animTimer.isActive()) {
        // Redirected mid-glide: close out the previous move first so
        // started/finished pairs stay balanced for the activity feed.
        m_animTimer.stop();
        Q_EMIT followFinished(false);
    }
    Q_EMIT followStarted(focus.agentId, focus.label, focus.startFrame, qMax(focus.startFrame, focus.endFrame));
    m_animFrom = from;
    m_animTo = to;
    m_lastMoveAgentId = focus.agentId;
    m_lastTargetCenterFrame = focus.startFrame + (qMax(focus.startFrame, focus.endFrame) - focus.startFrame) / 2;
    m_lastMoveStartMs = m_clock.elapsed();
    m_expectedScrollPx = from.scrollPx;

    int viewport = 0;
    ViewState ignored;
    readView(&ignored, &viewport);
    const double distanceViewports = viewport > 0 ? qAbs(to.scrollPx - from.scrollPx) / double(viewport) : 0.0;
    const double zoomSteps = from.scale > 0.0 && to.scale > 0.0 ? qAbs(std::log2(to.scale / from.scale)) : 0.0;
    double duration = 250.0 + 150.0 * qMin(2.0, distanceViewports) + 100.0 * zoomSteps;
    duration = qBound(double(m_config.minAnimMs), duration, double(m_config.maxAnimMs)) * m_config.animDurationScale;
    m_animDurationMs = qRound(duration);
    m_animStartMs = m_clock.elapsed();
    if (m_animDurationMs < kAnimTickMs) {
        m_animTimer.stop();
        applyView(to);
        Q_EMIT followFinished(true);
        return;
    }
    if (!m_animTimer.isActive()) {
        m_animTimer.start();
    }
}

void AgenticFollowCam::onAnimTick()
{
    ViewState actual;
    int viewport = 0;
    if (!readView(&actual, &viewport)) {
        cancelAnimation(false);
        return;
    }
    if (humanBusy()) {
        noteTakeover(TakeoverReason::DragInProgress);
        return;
    }
    if (qAbs(actual.scrollPx - m_expectedScrollPx) > kScrollDivergenceTolerancePx) {
        // Scrollbar drag, playback auto-scroll, edge scrolling: the
        // view is being driven by someone else. Yield immediately.
        noteTakeover(TakeoverReason::ScrollDiverged);
        return;
    }
    const double t = m_animDurationMs > 0 ? qBound(0.0, double(m_clock.elapsed() - m_animStartMs) / m_animDurationMs, 1.0) : 1.0;
    const double eased = easeInOutCubic(t);
    ViewState step;
    step.scale = std::exp((1.0 - eased) * std::log(m_animFrom.scale) + eased * std::log(m_animTo.scale));
    step.scrollPx = qRound((1.0 - eased) * m_animFrom.scrollPx + eased * m_animTo.scrollPx);
    if (t >= 1.0) {
        step = m_animTo;
        m_animTimer.stop();
        applyView(step);
        Q_EMIT followFinished(true);
        return;
    }
    applyView(step);
}

void AgenticFollowCam::cancelAnimation(bool completed)
{
    if (!m_animTimer.isActive()) {
        return;
    }
    m_animTimer.stop();
    Q_EMIT followFinished(completed);
}

void AgenticFollowCam::onPendingTimeout()
{
    if (!m_hasPending) {
        return;
    }
    m_hasPending = false;
    // Re-validates enabled/cooldown/busy/viewport; a target that was
    // coalesced before a human takeover is dropped, never replayed.
    followNow(m_pendingFocus);
}

void AgenticFollowCam::noteTakeover(TakeoverReason reason)
{
    cancelAnimation(false);
    m_hasPending = false;
    m_pendingTimer.stop();
    m_cooldownUntilMs = m_clock.elapsed() + m_config.cooldownMs;
    if (m_config.cooldownMs > 0) {
        m_cooldownTimer.start(m_config.cooldownMs);
        if (!m_cooldownSignalled) {
            m_cooldownSignalled = true;
            Q_EMIT cooldownChanged(true);
        }
    }
    Q_EMIT humanTakeover(reason);
}

void AgenticFollowCam::onScaleFactorChanged()
{
    if (m_applyingView || !m_enabled) {
        return;
    }
    // Zoom slider, keyboard zoom, fit-zoom, project load: not us.
    noteTakeover(TakeoverReason::ExternalZoom);
}

bool AgenticFollowCam::restoreSavedView()
{
    if (!m_savedViewValid) {
        return false;
    }
    ViewState view;
    int viewport = 0;
    if (!readView(&view, &viewport)) {
        return false;
    }
    cancelAnimation(false);
    m_hasPending = false;
    m_pendingTimer.stop();
    applyView(m_savedView);
    // The human just reclaimed the view explicitly; do not let the
    // next agent action immediately undo their restore.
    m_cooldownUntilMs = m_clock.elapsed() + m_config.cooldownMs;
    if (m_config.cooldownMs > 0) {
        m_cooldownTimer.start(m_config.cooldownMs);
        if (!m_cooldownSignalled) {
            m_cooldownSignalled = true;
            Q_EMIT cooldownChanged(true);
        }
    }
    Q_EMIT viewRestored();
    return true;
}

bool AgenticFollowCam::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_widget.data() && m_enabled && m_agentGestureDepth == 0) {
        bool humanInput = false;
        switch (event->type()) {
        case QEvent::Wheel:
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonDblClick:
        case QEvent::TouchBegin:
        case QEvent::NativeGesture:
            humanInput = true;
            break;
        case QEvent::KeyPress: {
            const int key = static_cast<QKeyEvent *>(event)->key();
            // A lone modifier (Ctrl held before a zoom wheel) is not
            // yet the human driving the view.
            humanInput = key != Qt::Key_Shift && key != Qt::Key_Control && key != Qt::Key_Alt && key != Qt::Key_Meta;
            break;
        }
        default:
            break;
        }
        if (humanInput) {
            noteTakeover(TakeoverReason::HumanInput);
        }
    }
    // Never consume: the human's input must reach the timeline exactly
    // as if this class were not installed.
    return QObject::eventFilter(watched, event);
}

} // namespace Mcp
