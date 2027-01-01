/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/mcpgui.h"

#include "mcp/agenticevents.h"
#include "mcp/agenticgate.h"
#include "mcp/agenticidentity.h"
#include "mcp/agenticpanel.h"
#include "mcp/agenticundo.h"
#include "mcp/notifications.h"
#include "mcp/permissions.h"
#include "mcp/tasks.h"
#include "mcp/transaction.h"

#include <QCoreApplication>
#include <QElapsedTimer>

#include "kdenlivesettings.h"
#include "mcp/discovery.h"
#include "mcp/mcpserver.h"
#include "mcp/mcpserverfactory.h"
#include "mcp/transport/localsockettransport.h"

#include <KActionCollection>
#include <KLocalizedString>
#include <KMessageBox>

#include <QAction>
#include <QCoreApplication>
#include <QDebug>
#include <QIcon>
#include <QJsonObject>
#include <QLabel>
#include <QPointer>
#include <QMainWindow>
#include <QStatusBar>

#include <vector>

namespace Mcp {

McpGuiController::McpGuiController(QMainWindow *window, KActionCollection *actions)
    : QObject(window)
    , m_window(window)
{
    m_toggleAction = new QAction(QIcon::fromTheme(QStringLiteral("network-server")), i18n("Enable MCP Server (mcplive)"), this);
    m_toggleAction->setCheckable(true);
    m_toggleAction->setToolTip(i18n("Let MCP clients (AI agents) read and edit the open project through a local socket. "
                                    "Off by default; edits share the undo history, so Ctrl+Z undoes them."));
    actions->addAction(QStringLiteral("mcp_toggle_server"), m_toggleAction);
    connect(m_toggleAction, &QAction::triggered, this, [this](bool checked) { setEnabled(checked, true); });

    m_disconnectAction = new QAction(QIcon::fromTheme(QStringLiteral("network-disconnect")), i18n("Disconnect MCP Clients"), this);
    m_disconnectAction->setEnabled(false);
    actions->addAction(QStringLiteral("mcp_disconnect_clients"), m_disconnectAction);
    connect(m_disconnectAction, &QAction::triggered, this, [this]() {
        if (m_transport) {
            m_transport->disconnectAll();
        }
        refreshUi();
    });

    m_statusLabel = new QLabel(window);
    m_statusLabel->setObjectName(QStringLiteral("mcpStatusLabel"));
    window->statusBar()->addPermanentWidget(m_statusLabel);

    // Live agentic panel (Phase 19): pause actually closes the
    // mutation gate transaction.cpp consults, the feed is the
    // AgentEvent bus runMutation publishes to, and Undo step goes
    // through AgenticUndoRegistry (which refuses to silently undo
    // later human edits). Hidden until the user opens it.
    m_panel = new AgenticPanel(window);
    window->addDockWidget(Qt::RightDockWidgetArea, m_panel);
    m_panel->hide();
    actions->addAction(QStringLiteral("mcp_agentic_panel"), m_panel->toggleViewAction());
    connect(m_panel, &AgenticPanel::pauseToggled, this, [](bool paused) {
        if (paused) {
            AgenticGate::instance().pause();
        } else {
            AgenticGate::instance().resume();
        }
    });
    connect(&AgenticGate::instance(), &AgenticGate::pausedChanged, m_panel, &AgenticPanel::setPaused);
    connect(&agenticEvents(), &AgenticEventBus::eventPublished, this, [this](const AgentEvent &event) {
        m_panel->appendFeed(event.summary);
        refreshUndoButton();
    });
    connect(m_panel, &AgenticPanel::undoRequested, this, [this]() {
        const auto [eventId, label] = AgenticUndoRegistry::instance().latestUndoable();
        if (!eventId.isEmpty()) {
            const AgenticUndoResult result = AgenticUndoRegistry::instance().undoStep(eventId);
            if (result.ok) {
                m_panel->noteStepUndone(label);
            } else {
                // Includes confirmation_required when later human
                // edits sit above the step: surface, never force.
                m_panel->appendFeed(result.error, AgenticPanel::FeedKind::StepFailed);
            }
        }
        refreshUndoButton();
    });

    if (KdenliveSettings::mcpEnabled()) {
        setEnabled(true, false);
    } else {
        refreshUi();
    }
}

McpGuiController::~McpGuiController()
{
    stop();
}

bool McpGuiController::isRunning() const
{
    return m_transport && m_transport->isListening();
}

int McpGuiController::clientCount() const
{
    return m_transport ? m_transport->clientCount() : 0;
}

void McpGuiController::setEnabled(bool enabled, bool persist)
{
    if (enabled && !isRunning()) {
        QString error;
        if (!start(&error)) {
            // Never leave the toggle claiming a server that is not up,
            // and never persist an opt-in that failed to start.
            m_toggleAction->setChecked(false);
            if (persist) {
                KdenliveSettings::setMcpEnabled(false);
            }
            KMessageBox::error(m_window, i18n("Could not start the MCP server:\n%1", error));
            refreshUi();
            return;
        }
    } else if (!enabled && isRunning()) {
        stop();
    }
    if (persist) {
        KdenliveSettings::setMcpEnabled(enabled);
    }
    m_toggleAction->setChecked(isRunning());
    refreshUi();
}

bool McpGuiController::start(QString *error)
{
    if (isRunning()) {
        return true;
    }
    const QString token = generateToken();
    m_socketName = QStringLiteral("mcplive-mcp-%1").arg(QCoreApplication::applicationPid());

    auto transport = std::make_unique<LocalSocketTransport>(this);
    QString listenError;
    if (!transport->listen(m_socketName, token, &listenError)) {
        if (error) {
            *error = listenError.isEmpty() ? i18n("Local socket listen failed.") : listenError;
        }
        return false;
    }

    DiscoveryInfo info;
    info.socketName = m_socketName;
    info.token = token;
    info.pid = QCoreApplication::applicationPid();
    QString discoveryError;
    if (!writeDiscoveryFile(info, &discoveryError)) {
        transport->close();
        if (error) {
            *error = discoveryError.isEmpty() ? i18n("Could not write the MCP discovery file.") : discoveryError;
        }
        return false;
    }

    ++m_generation;
    m_transport = std::move(transport);
    connect(m_transport.get(), &LocalSocketTransport::clientConnected, this, &McpGuiController::onClientConnected);
    connect(m_transport.get(), &LocalSocketTransport::clientDisconnected, this, &McpGuiController::onClientDisconnected);
    connect(m_transport.get(), &LocalSocketTransport::messageReceived, this, &McpGuiController::onMessage);
    // Token goes to the 0600 discovery file only, never to a log.
    qInfo() << "MCP: GUI server listening on local socket" << m_socketName << "(permission mode:" << KdenliveSettings::mcpPermissionMode() << ")";
    refreshUi();
    return true;
}

void McpGuiController::stop()
{
    if (!m_transport) {
        return;
    }
    ++m_generation;
    // Session-scoped state must not leak into the next start: a
    // forgotten pause, outstanding confirm tokens and the event
    // replay ring all belong to the session that just ended.
    AgenticGate::instance().resume();
    invalidateConfirmTokens();
    agenticEvents().clear();
    m_transport->disconnectAll();
    m_transport->close();
    m_transport.reset();
    // Clients still dispatching (stop clicked inside an elicitation
    // pump) keep their Server until onMessage unwinds and erases
    // them; everyone else is erased now, notifications included.
    const std::vector<quint64> ids = [&] {
        std::vector<quint64> out;
        for (const auto &[id, server] : m_servers) {
            Q_UNUSED(server)
            out.push_back(id);
        }
        return out;
    }();
    for (const quint64 id : ids) {
        if (m_dispatchDepth[id] > 0) {
            m_pendingErase.insert(id);
        } else {
            eraseClient(id);
        }
    }
    removeDiscoveryFile();
    qInfo() << "MCP: GUI server stopped";
    refreshUi();
}

void McpGuiController::eraseClient(quint64 clientId)
{
    if (auto it = m_notifIds.find(clientId); it != m_notifIds.end()) {
        Notifications::unregisterClient(it->second);
        m_notifIds.erase(it);
    }
    AgenticIdentityRegistry::instance().release(clientId);
    m_servers.erase(clientId);
    m_dispatchDepth.erase(clientId);
    m_pendingErase.erase(clientId);
}

void McpGuiController::refreshUndoButton()
{
    const auto [eventId, label] = AgenticUndoRegistry::instance().latestUndoable();
    m_panel->setCanUndo(!eventId.isEmpty(), label);
}

void McpGuiController::onClientConnected(quint64 clientId)
{
    if (m_servers.contains(clientId)) {
        return; // duplicate connect must not replace a live session
    }
    setAppMode(QStringLiteral("gui"));
    noteClientConnected();
    // Identity slot for this connection; released in eraseClient().
    // The key is generation-scoped so a later transport reusing
    // clientId 1 never inherits this client's identity.
    AgenticIdentityRegistry::instance().assign(clientId, QStringLiteral("%1:%2").arg(m_generation).arg(clientId));
    m_servers[clientId] = makeMcpServer(QStringLiteral("gui"), [this]() { return clientCount(); });
    // Shared ownership: the elicitation wait pumps the event loop, and a
    // disconnect/stop processed there erases this map entry. The Server
    // must outlive the handleMessage() call on the stack (UAF otherwise).
    std::shared_ptr<Server> serverShared = m_servers[clientId];
    Server *server = serverShared.get();
    server->setRequireLegacyInitialize(true);
    const quint64 generation = m_generation;
    const quint64 notifId = Notifications::registerClient([this, clientId, generation](const QJsonObject &message) {
        if (m_transport && generation == m_generation) {
            m_transport->sendMessage(clientId, message);
        }
    });
    m_notifIds[clientId] = notifId;
    server->setNotificationsClientId(notifId);
    server->setElicitationHandler([this, clientId, generation, server, serverShared](const QJsonObject &request, int timeoutMs) -> std::optional<QJsonObject> {
        if (!m_transport || generation != m_generation) {
            return std::nullopt;
        }
        m_transport->sendMessage(clientId, request);
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
            // Existence/generation BEFORE touching the server: the pump
            // may have run disconnect/stop. (Erase is deferred while
            // dispatching and serverShared keeps it alive regardless.)
            if (!m_transport || generation != m_generation || m_pendingErase.contains(clientId)) {
                return std::nullopt;
            }
            if (auto response = server->takePendingResponse(request.value(QStringLiteral("id")))) {
                return response;
            }
        }
        return std::nullopt;
    });
    qInfo() << "MCP: client connected (" << clientCount() << "total )";
    refreshUi();
}

void McpGuiController::onClientDisconnected(quint64 clientId)
{
    if (!m_servers.contains(clientId) && !m_notifIds.contains(clientId)) {
        return; // already erased (stop() raced the transport signal)
    }
    noteClientDisconnected();
    if (m_dispatchDepth[clientId] > 0) {
        // A handleMessage() frame for this client is on the stack
        // (we are inside its event pump). Mark and let onMessage
        // erase on unwind; erasing here would drop the session
        // (identity/notifications) under its own dispatch.
        m_pendingErase.insert(clientId);
    } else {
        eraseClient(clientId);
    }
    qInfo() << "MCP: client disconnected (" << clientCount() << "total )";
    refreshUi();
}

void McpGuiController::onMessage(quint64 clientId, const QJsonObject &message)
{
    auto it = m_servers.find(clientId);
    if (it == m_servers.end()) {
        // Message raced ahead of clientConnected bookkeeping; create the
        // per-client server on demand rather than dropping the request.
        onClientConnected(clientId);
        it = m_servers.find(clientId);
    }
    const std::shared_ptr<Server> serverShared = it->second;
    const quint64 generation = m_generation;
    ++m_dispatchDepth[clientId];
    const auto response = serverShared->handleMessage(message);
    if (--m_dispatchDepth[clientId] <= 0 && m_pendingErase.contains(clientId)) {
        eraseClient(clientId);
        refreshUi();
        return; // disconnected mid-dispatch: nobody to answer
    }
    if (response.has_value() && m_transport && generation == m_generation && m_servers.contains(clientId)) {
        m_transport->sendMessage(clientId, response.value());
        Notifications::flushAgenticEvents(); // after the response, never before
    }
}

void McpGuiController::refreshUi()
{
    const int clients = clientCount();
    if (!isRunning()) {
        m_statusLabel->setText(i18n("MCP: off"));
    } else if (clients == 0) {
        m_statusLabel->setText(i18n("MCP: listening"));
    } else {
        m_statusLabel->setText(i18np("MCP: %1 client", "MCP: %1 clients", clients));
    }
    m_disconnectAction->setEnabled(isRunning() && clients > 0);
}

} // namespace Mcp
