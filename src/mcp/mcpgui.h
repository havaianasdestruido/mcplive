/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QObject>
#include <QString>

#include <map>
#include <memory>

class QAction;
class KActionCollection;
class QLabel;
class QMainWindow;

namespace Mcp {

class LocalSocketTransport;
class Server;

/**
 * @brief Live MCP server inside the GUI process (Phase 3).
 *
 * Opt-in and OFF by default: nothing listens until the user enables
 * "Enable MCP Server" in the Settings menu (persisted as the
 * `mcpEnabled` KConfig setting) or the setting was already on at
 * startup. While enabled, a LocalSocketTransport serves the full tool
 * surface (same factory as headless) over the open document, so agent
 * edits land on the visible timeline and share the GUI undo stack
 * (Ctrl+Z undoes them). A discovery file (0600, token inside) lets
 * `kdenlive --mcp-bridge` find the socket; it is removed on stop.
 *
 * One Server per connected client, all dispatched serially on the GUI
 * thread by the transport's signals. The status bar shows the client
 * count; the Settings menu can disconnect all clients or stop the
 * server. Permission mode comes from the `mcpPermissionMode` setting
 * (read by permissions.cpp; env still wins).
 */
class McpGuiController : public QObject
{
    Q_OBJECT
public:
    /** Attach to the main window: creates menu actions + status
     * indicator, auto-starts when the opt-in setting is on. */
    explicit McpGuiController(QMainWindow *window, KActionCollection *actions);
    ~McpGuiController() override;

    bool isRunning() const;
    int clientCount() const;

    /** Start listening + write discovery file. False + error on failure
     * (nothing left listening, no discovery file). */
    bool start(QString *error = nullptr);
    /** Disconnect clients, stop listening, remove discovery file. */
    void stop();

private:
    void setEnabled(bool enabled, bool persist);
    void refreshUi();
    void onClientConnected(quint64 clientId);
    void onClientDisconnected(quint64 clientId);
    void onMessage(quint64 clientId, const QJsonObject &message);

    QMainWindow *m_window = nullptr;
    QAction *m_toggleAction = nullptr;
    QAction *m_disconnectAction = nullptr;
    QLabel *m_statusLabel = nullptr;
    std::unique_ptr<LocalSocketTransport> m_transport;
    std::map<quint64, std::unique_ptr<Server>> m_servers;
    std::map<quint64, quint64> m_notifIds;
    QString m_socketName;
};

} // namespace Mcp
