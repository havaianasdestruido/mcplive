/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/agenticpanel.h"

#include <KLocalizedString>

#include <QComboBox>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QTime>
#include <QVBoxLayout>
#include <QWidget>

#include <cmath>

namespace Mcp {

namespace {

QString feedPrefix(AgenticPanel::FeedKind kind)
{
    switch (kind) {
    case AgenticPanel::FeedKind::StepStarted:
        return QStringLiteral("▶ ");
    case AgenticPanel::FeedKind::StepFinished:
        return QStringLiteral("✓ ");
    case AgenticPanel::FeedKind::StepFailed:
        return QStringLiteral("✗ ");
    case AgenticPanel::FeedKind::Undone:
        return QStringLiteral("↩ ");
    case AgenticPanel::FeedKind::Info:
        break;
    }
    return QString();
}

} // namespace

AgenticPanel::AgenticPanel(QWidget *parent)
    : QDockWidget(i18n("Agent Activity"), parent)
{
    // Stable name so the main window can persist dock layout.
    setObjectName(QStringLiteral("mcpAgenticPanelDock"));
    setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea | Qt::BottomDockWidgetArea);

    auto *body = new QWidget(this);
    auto *layout = new QVBoxLayout(body);

    m_statusLabel = new QLabel(body);
    m_statusLabel->setObjectName(QStringLiteral("mcpAgenticStatusLabel"));
    layout->addWidget(m_statusLabel);

    auto *currentTitle = new QLabel(i18n("Current step:"), body);
    layout->addWidget(currentTitle);
    m_currentStepLabel = new QLabel(body);
    m_currentStepLabel->setObjectName(QStringLiteral("mcpAgenticCurrentStepLabel"));
    m_currentStepLabel->setWordWrap(true);
    m_currentStepLabel->setTextFormat(Qt::PlainText); // agent text is not HTML
    m_currentStepLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(m_currentStepLabel);

    auto *nextTitle = new QLabel(i18n("Next step:"), body);
    layout->addWidget(nextTitle);
    m_nextStepLabel = new QLabel(body);
    m_nextStepLabel->setObjectName(QStringLiteral("mcpAgenticNextStepLabel"));
    m_nextStepLabel->setWordWrap(true);
    m_nextStepLabel->setTextFormat(Qt::PlainText);
    m_nextStepLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(m_nextStepLabel);

    m_feed = new QListWidget(body);
    m_feed->setObjectName(QStringLiteral("mcpAgenticFeed"));
    m_feed->setAccessibleName(i18n("Agent activity feed"));
    m_feed->setSelectionMode(QAbstractItemView::NoSelection);
    m_feed->setWordWrap(true);
    layout->addWidget(m_feed, 1);

    auto *controls = new QHBoxLayout();
    m_pauseButton = new QPushButton(body);
    m_pauseButton->setObjectName(QStringLiteral("mcpAgenticPauseButton"));
    m_pauseButton->setCheckable(true);
    controls->addWidget(m_pauseButton);

    m_undoButton = new QPushButton(QIcon::fromTheme(QStringLiteral("edit-undo")), i18n("Undo step"), body);
    m_undoButton->setObjectName(QStringLiteral("mcpAgenticUndoButton"));
    m_undoButton->setEnabled(false);
    controls->addWidget(m_undoButton);
    layout->addLayout(controls);

    auto *speedRow = new QHBoxLayout();
    auto *speedLabel = new QLabel(i18n("Animation speed:"), body);
    speedRow->addWidget(speedLabel);
    m_speedCombo = new QComboBox(body);
    m_speedCombo->setObjectName(QStringLiteral("mcpAgenticSpeedCombo"));
    m_speedCombo->setAccessibleName(i18n("Animation speed"));
    speedLabel->setBuddy(m_speedCombo);
    m_speedCombo->addItem(i18n("Instant"), kInstantSpeed);
    m_speedCombo->addItem(i18n("0.5×"), 0.5);
    m_speedCombo->addItem(i18n("1× (real time)"), 1.0);
    m_speedCombo->addItem(i18n("2×"), 2.0);
    m_speedCombo->addItem(i18n("4×"), 4.0);
    m_speedCombo->setCurrentIndex(m_speedCombo->findData(1.0));
    speedRow->addWidget(m_speedCombo, 1);
    layout->addLayout(speedRow);

    setWidget(body);

    connect(m_pauseButton, &QPushButton::toggled, this, [this](bool checked) { setPaused(checked); });
    connect(m_undoButton, &QPushButton::clicked, this, &AgenticPanel::undoRequested);
    connect(m_speedCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (index >= 0) {
            Q_EMIT speedChanged(m_speedCombo->itemData(index).toDouble());
        }
    });

    m_feedTimer.setSingleShot(true);
    m_feedTimer.setInterval(100);
    m_feedTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_feedTimer, &QTimer::timeout, this, [this]() { flushFeed(); });

    refreshPauseButton();
    clearSteps(); // fills Idle/— placeholders + status
}

bool AgenticPanel::isPaused() const
{
    return m_paused;
}

double AgenticPanel::speedFactor() const
{
    return m_speedCombo->currentData().toDouble();
}

bool AgenticPanel::isInstant() const
{
    return speedFactor() == kInstantSpeed;
}

int AgenticPanel::animationDurationMs(int baseMs) const
{
    if (baseMs <= 0 || isInstant()) {
        return 0;
    }
    return qMax(1, static_cast<int>(std::lround(baseMs / speedFactor())));
}

QString AgenticPanel::currentStep() const
{
    return m_currentStep;
}

QString AgenticPanel::nextStep() const
{
    return m_nextStep;
}

void AgenticPanel::setCurrentStep(const QString &text)
{
    if (m_currentStep == text) {
        return;
    }
    m_currentStep = text;
    m_currentStepLabel->setText(text.isEmpty() ? i18n("Idle") : text);
    refreshStatus();
}

void AgenticPanel::setNextStep(const QString &text)
{
    if (m_nextStep == text) {
        return;
    }
    m_nextStep = text;
    m_nextStepLabel->setText(text.isEmpty() ? QStringLiteral("—") : text);
}

void AgenticPanel::clearSteps()
{
    setCurrentStep(QString());
    setNextStep(QString());
}

void AgenticPanel::appendFeed(const QString &text, FeedKind kind)
{
    if (text.isEmpty()) {
        return;
    }
    const QString stamp = QTime::currentTime().toString(QStringLiteral("HH:mm:ss"));
    m_pendingFeed.append(QStringLiteral("[%1] %2%3").arg(stamp, feedPrefix(kind), text.left(512)));
    if (!m_feedTimer.isActive()) {
        m_feedTimer.start();
    }
}

void AgenticPanel::flushFeed()
{
    if (m_pendingFeed.isEmpty()) {
        return;
    }
    // One batched insert, one trim, one scroll for the whole burst
    // (a24: 60 events/s used to mean 60 layouts + 60 scrolls/s).
    m_feed->addItems(m_pendingFeed);
    m_pendingFeed.clear();
    while (m_feed->count() > kMaxFeedEntries) {
        delete m_feed->takeItem(0);
    }
    m_feed->scrollToBottom();
}

void AgenticPanel::stepStarted(const QString &text)
{
    setCurrentStep(text);
    appendFeed(text, FeedKind::StepStarted);
}

void AgenticPanel::stepFinished(const QString &text)
{
    appendFeed(text, FeedKind::StepFinished);
    if (m_currentStep == text) {
        // Promote the queued step, if any; the integrator's next
        // stepStarted() will overwrite it either way.
        setCurrentStep(m_nextStep);
        setNextStep(QString());
    }
}

void AgenticPanel::stepFailed(const QString &text, const QString &error)
{
    appendFeed(error.isEmpty() ? text : i18n("%1 — failed: %2", text, error), FeedKind::StepFailed);
    if (m_currentStep == text) {
        setCurrentStep(QString());
    }
}

void AgenticPanel::noteStepUndone(const QString &text)
{
    appendFeed(i18n("Undid: %1", text), FeedKind::Undone);
}

void AgenticPanel::clearFeed()
{
    m_feedTimer.stop();
    m_pendingFeed.clear();
    m_feed->clear();
}

void AgenticPanel::setPaused(bool paused)
{
    if (m_paused == paused) {
        refreshPauseButton();
        return;
    }
    m_paused = paused;
    refreshPauseButton();
    refreshStatus();
    appendFeed(paused ? i18n("Agent paused") : i18n("Agent resumed"));
    Q_EMIT pauseToggled(m_paused);
}

void AgenticPanel::setCanUndo(bool canUndo, const QString &stepLabel)
{
    m_undoButton->setEnabled(canUndo);
    m_undoButton->setToolTip(stepLabel.isEmpty() ? i18n("Undo the last agent step")
                                                  : i18n("Undo: %1", stepLabel));
}

void AgenticPanel::setSpeedFactor(double factor)
{
    if (factor != kInstantSpeed && (!std::isfinite(factor) || factor <= 0.0)) {
        return;
    }
    if (factor != kInstantSpeed) {
        factor = qBound(0.1, factor, 32.0);
    }
    if (factor == speedFactor()) {
        return;
    }
    int index = m_speedCombo->findData(factor);
    if (index < 0) {
        m_speedCombo->addItem(i18n("%1×", QString::number(factor, 'g', 3)), factor);
        index = m_speedCombo->count() - 1;
    }
    // currentIndexChanged emits speedChanged().
    m_speedCombo->setCurrentIndex(index);
}

void AgenticPanel::refreshStatus()
{
    if (m_paused) {
        m_statusLabel->setText(i18n("Paused — editor is yours"));
    } else if (m_currentStep.isEmpty()) {
        m_statusLabel->setText(i18n("Agent idle"));
    } else {
        m_statusLabel->setText(i18n("Agent working…"));
    }
}

void AgenticPanel::refreshPauseButton()
{
    // Keep the check state in sync without re-entering setPaused().
    const QSignalBlocker blocker(m_pauseButton);
    m_pauseButton->setChecked(m_paused);
    m_pauseButton->setIcon(QIcon::fromTheme(m_paused ? QStringLiteral("media-playback-start")
                                                     : QStringLiteral("media-playback-pause")));
    m_pauseButton->setText(m_paused ? i18n("Resume") : i18n("Pause"));
    m_pauseButton->setToolTip(m_paused ? i18n("Let the agent continue")
                                       : i18n("Pause the agent between steps; editing stays available"));
}

} // namespace Mcp
