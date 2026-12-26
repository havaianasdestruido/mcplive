/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcpheadless.h"

#include "core.h"
#include "doc/kdenlivedoc.h"
#include "mcp/mcpserver.h"
#include "mcp/transport/mcplog.h"
#include "mcp/transport/stdiotransport.h"

#include <config-kdenlive.h>

#include <QCoreApplication>
#include <QDebug>
#include <QFileInfo>
#include <QJsonObject>
#include <QObject>
#include <QUrl>

#include <cstdlib>

namespace Mcp {

int runHeadless(const QString &projectPath)
{
    // stdout is the MCP protocol channel: every Qt/KF/MLT log line must go
    // to stderr before anything else can print. main() already installs
    // this when it spots --mcp in the raw argv; installing again here keeps
    // runHeadless() safe for any other caller (the handler must be
    // idempotent, see transport/mcplog.h).
    installStderrLogRedirect();

    // Same headless bootstrap as --render/--verify-file: testMode skips the
    // splash screen, lockfile and crash recovery. The QApplication already
    // exists (created in main()); the model code expects one even headless.
    if (!Core::build(KdenlivePackageType::Unknown, true)) {
        qCritical() << "MCP: failed to initialize Kdenlive core.";
        return EXIT_FAILURE;
    }

    QUrl projectUrl;
    if (!projectPath.isEmpty()) {
        projectUrl = QUrl::fromLocalFile(QFileInfo(projectPath).absoluteFilePath());
    }
    // Empty URL is fine: initHeadless() still sets up MLT and an empty
    // project manager, and the client can open a project later.
    pCore->initHeadless(projectUrl);
    qApp->processEvents();

    Server server;
    server.setAppStatusProvider([]() {
        QJsonObject status;
        status.insert(QStringLiteral("version"), QStringLiteral(KDENLIVE_VERSION));
        status.insert(QStringLiteral("mode"), QStringLiteral("headless"));
        KdenliveDoc *doc = pCore ? pCore->currentDoc() : nullptr;
        status.insert(QStringLiteral("projectOpen"), doc != nullptr);
        status.insert(QStringLiteral("projectPath"), doc ? doc->url().toLocalFile() : QString());
        return status;
    });

    StdioTransport transport;
    QObject::connect(&transport, &StdioTransport::messageReceived, &server, [&server, &transport](const QJsonObject &message) {
        const auto response = server.handleMessage(message);
        if (response.has_value()) {
            transport.sendMessage(response.value());
        }
    });
    QObject::connect(&transport, &StdioTransport::closed, qApp, &QCoreApplication::quit);

    qInfo() << "MCP: serving over stdio" << (projectUrl.isEmpty() ? QStringLiteral("(no project)") : projectUrl.toLocalFile());
    transport.start();
    const int result = qApp->exec();

    Core::clean();
    qApp->processEvents();
    return result;
}

} // namespace Mcp
