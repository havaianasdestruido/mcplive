/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QDockWidget>
#include <QString>
#include <QStringList>
#include <QTimer>

class QComboBox;
class QLabel;
class QListWidget;
class QPushButton;

namespace Mcp {

/**
 * @brief Dock panel for live agentic mode (Phase 19).
 *
 * Pure presentation + user intent: this widget owns no server, no
 * document and no undo stack. The integrator (McpGuiController or the
 * main window) feeds it state through the public slots and reacts to
 * its signals:
 *
 *  - setCurrentStep()/setNextStep(): what the agent is doing now and
 *    what it queued next (empty string = none / idle).
 *  - appendFeed()/stepStarted()/stepFinished()/stepFailed(): the
 *    visual audit trail, newest at the bottom, capped so a long
 *    session cannot grow it without bound.
 *  - pauseToggled(bool): user pressed Pause/Resume. Pausing only
 *    stops the agent/animation; the editor stays fully editable.
 *    The integrator must honour it between steps (never mid-mutation)
 *    and call setPaused() back if it refuses or auto-resumes.
 *  - undoRequested(): user pressed "Undo step". The panel never
 *    undoes anything itself; the integrator undoes one agent step on
 *    the shared GUI undo stack and reports back via setCanUndo() and
 *    noteStepUndone().
 *  - speedChanged(double): animation speed factor (1.0 = real time).
 *    kInstantSpeed means "no animation, apply immediately"; use
 *    animationDurationMs() instead of open-coding that check.
 *
 * GUI thread only, like the rest of the MCP layer. The dock has a
 * stable objectName so QMainWindow::saveState()/restoreState() can
 * persist its position and visibility.
 */
class AgenticPanel : public QDockWidget
{
    Q_OBJECT
public:
    /** Speed factor meaning "instant": no animation at all. */
    static constexpr double kInstantSpeed = -1.0;
    /** Oldest feed entries are dropped beyond this many rows. */
    static constexpr int kMaxFeedEntries = 500;

    enum class FeedKind {
        Info,
        StepStarted,
        StepFinished,
        StepFailed,
        Undone,
    };
    Q_ENUM(FeedKind)

    explicit AgenticPanel(QWidget *parent = nullptr);
    ~AgenticPanel() override = default;

    bool isPaused() const;
    /** Current speed factor, or kInstantSpeed. */
    double speedFactor() const;
    bool isInstant() const;
    /** Duration an animation of @p baseMs (at 1x) should take at the
     *  current speed; 0 when instant. Never negative. */
    int animationDurationMs(int baseMs) const;
    QString currentStep() const;
    QString nextStep() const;

public Q_SLOTS:
    /** Empty @p text = agent idle. */
    void setCurrentStep(const QString &text);
    /** Empty @p text = nothing queued. */
    void setNextStep(const QString &text);
    /** Both steps back to idle/none; feed and pause are kept. */
    void clearSteps();

    /** Append one timestamped row to the audit feed. */
    void appendFeed(const QString &text, FeedKind kind = FeedKind::Info);
    /** Convenience wrappers: feed row + current/next bookkeeping. */
    void stepStarted(const QString &text);
    void stepFinished(const QString &text);
    void stepFailed(const QString &text, const QString &error = QString());
    /** Feed row for a step the integrator undid on request. */
    void noteStepUndone(const QString &text);
    void clearFeed();

    /** Reflect pause state; emits pauseToggled() only on change,
     *  whether the change came from the button or from here. */
    void setPaused(bool paused);
    /** Enable/disable "Undo step"; @p stepLabel names what would be
     *  undone (shown in the tooltip), empty = generic. */
    void setCanUndo(bool canUndo, const QString &stepLabel = QString());
    /** Select a speed preset (0.5/1/2/4 or kInstantSpeed); other
     *  positive values are added as a custom entry. Emits
     *  speedChanged() only on change. Values <= 0 other than
     *  kInstantSpeed are ignored. */
    void setSpeedFactor(double factor);

Q_SIGNALS:
    void pauseToggled(bool paused);
    void undoRequested();
    void speedChanged(double factor);

private:
    void flushFeed();
    void refreshStatus();
    void refreshPauseButton();

    QLabel *m_statusLabel = nullptr;
    QLabel *m_currentStepLabel = nullptr;
    QLabel *m_nextStepLabel = nullptr;
    QListWidget *m_feed = nullptr;
    QPushButton *m_pauseButton = nullptr;
    QPushButton *m_undoButton = nullptr;
    QComboBox *m_speedCombo = nullptr;
    QString m_currentStep;
    QString m_nextStep;
    bool m_paused = false;
    // a24: feed rows queued for one batched insert+trim+scroll per
    // 100ms instead of layout+scroll per event under burst.
    QStringList m_pendingFeed;
    QTimer m_feedTimer;
};

} // namespace Mcp
