/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/mcpgui.h"

#include "mcp/notifications.h"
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
#include <QMainWindow>
#include <QStatusBar>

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
    m_transport->disconnectAll();
    m_transport->close();
    m_transport.reset();
    m_servers.clear();
    removeDiscoveryFile();
    qInfo() << "MCP: GUI server stopped";
    refreshUi();
}

void McpGuiController::onClientConnected(quint64 clientId)
{
    setAppMode(QStringLiteral("gui"));
    noteClientConnected();
    m_servers[clientId] = makeMcpServer(QStringLiteral("gui"), [this]() { return clientCount(); });
    Server *server = m_servers[clientId].get();
    const quint64 notifId = Notifications::registerClient([this, clientId](const QJsonObject &message) {
        if (m_transport) {
            m_transport->sendMessage(clientId, message);
        }
    });
    m_notifIds[clientId] = notifId;
    server->setNotificationsClientId(notifId);
    server->setElicitationHandler([this, clientId, server](const QJsonObject &request, int timeoutMs) -> std::optional<QJsonObject> {
        if (!m_transport) {
            return std::nullopt;
        }
        m_transport->sendMessage(clientId, request);
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
            if (auto response = server->takePendingResponse(request.value(QStringLiteral("id")))) {
                return response;
            }
            if (!m_transport || m_servers.find(clientId) == m_servers.end()) {
                return std::nullopt;
            }
        }
        return std::nullopt;
    });
    qInfo() << "MCP: client connected (" << clientCount() << "total )";
    refreshUi();
}

void McpGuiController::onClientDisconnected(quint64 clientId)
{
    noteClientDisconnected();
    if (auto it = m_notifIds.find(clientId); it != m_notifIds.end()) {
        Notifications::unregisterClient(it->second);
        m_notifIds.erase(it);
    }
    m_servers.erase(clientId);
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
    const auto response = it->second->handleMessage(message);
    if (response.has_value() && m_transport) {
        m_transport->sendMessage(clientId, response.value());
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
