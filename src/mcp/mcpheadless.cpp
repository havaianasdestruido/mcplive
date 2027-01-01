/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcpheadless.h"

#include "core.h"
#include "doc/kdenlivedoc.h"
#include "mcp/mcpserver.h"
#include "mcp/mcpserverfactory.h"
#include "mcp/notifications.h"
#include "mcp/tasks.h"
#include "mcp/transaction.h"

#include <QElapsedTimer>
#include "mcp/transport/httptransport.h"
#include "mcp/transport/mcplog.h"
#include "mcp/transport/stdiotransport.h"

#include <config-kdenlive.h>

#include <QCoreApplication>
#include <QDebug>
#include <QFileInfo>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QSocketNotifier>
#include <QUrl>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

#ifndef Q_OS_WIN
#include <csignal>
#include <unistd.h>
#endif

namespace Mcp {

namespace {

// Ordered headless shutdown. Core::clean() alone segfaults with a project
// open: pooled tasks (audio levels, thumbnails) keep using MLT while the
// bin model is destroyed, and ProjectClip's destructor dereferences the
// already-deleted document unless closing is set. Mirror MainWindow's
// destructor order instead.
void cleanCoreHeadless(int exitCode = 0)
{
    // Bounded shutdown: slotCancelJobs() alone waits up to 5 s per task
    // pool (and pool destructors wait indefinitely), so after a long
    // session the server outlived the client's stdin-EOF grace period
    // and had to be killed (golden: "server did not exit on stdin
    // EOF"). The client is already gone and headless shutdown persists
    // nothing, so cap the whole cleanup: if it has not finished in
    // 1.5 s, exit the process instead of lingering as a zombie server
    // holding the project. Stage logs show where it was stuck.
    std::thread([exitCode]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        std::fprintf(stderr, "[mcplive] warning: headless shutdown exceeded 1.5s, exiting\n");
        std::fflush(stderr);
        std::_Exit(exitCode);
    }).detach();
    qInfo() << "MCP: shutting down (prepare)";
    pCore->closing = true;
    pCore->prepareShutdown();
    qInfo() << "MCP: shutting down (cancel jobs)";
    pCore->taskManager.slotCancelJobs(false, {});
    qInfo() << "MCP: shutting down (finish)";
    pCore->finishShutdown();
    Core::clean();
    qInfo() << "MCP: shutdown complete";
}

#ifndef Q_OS_WIN
// Self-pipe for SIGINT/SIGTERM in HTTP-only mode: the signal handler only
// writes one byte (async-signal-safe), the event loop does the quitting.
int g_signalPipe[2] = {-1, -1};

void handleTerminationSignal(int)
{
    const char byte = 1;
    const ssize_t written = ::write(g_signalPipe[1], &byte, 1);
    Q_UNUSED(written);
}
#endif

} // namespace

int runHeadless(const QString &projectPath)
{
    HeadlessOptions options;
    options.projectPath = projectPath;
    return runHeadless(options);
}

int runHeadless(const HeadlessOptions &options)
{
    // stdout is the MCP protocol channel in stdio mode: every Qt/KF/MLT log
    // line must go to stderr before anything else can print. main() already
    // installs this when it spots --mcp/--mcp-http in the raw argv;
    // installing again here keeps runHeadless() safe for any other caller
    // (the handler must be idempotent, see transport/mcplog.h). HTTP-only
    // mode keeps the redirect too, so logs land in one predictable place.
    installStderrLogRedirect();

    const bool httpEnabled = options.httpEnabled || options.httpPort != 0;
    if (!options.stdio && !httpEnabled) {
        qCritical() << "MCP: no transport selected (neither stdio nor HTTP); nothing to serve.";
        return EXIT_FAILURE;
    }

    // Fail fast, before bootstrapping the core: a missing project file or a
    // missing HTTP token must be a clear stderr error and a non-zero exit,
    // never a half-started server. (Phase 0 limitation: a nonexistent
    // project silently served with projectOpen=false.)
    QFileInfo projectInfo;
    if (!options.projectPath.isEmpty()) {
        projectInfo.setFile(options.projectPath);
        if (!projectInfo.exists() || !projectInfo.isFile()) {
            qCritical() << "MCP: project file does not exist:" << options.projectPath;
            return EXIT_FAILURE;
        }
    }

    QString httpToken;
    if (httpEnabled) {
        httpToken = qEnvironmentVariable("MCPLIVE_MCP_TOKEN");
        // Length alone accepts "aaaa...a" (32x). Require some alphabet
        // spread as a cheap entropy floor; a generated token passes
        // trivially, a typed placeholder does not.
        QSet<QChar> distinct;
        for (const QChar ch : httpToken) {
            distinct.insert(ch);
        }
        if (httpToken.size() < 32 || distinct.size() < 8) {
            qCritical() << "MCP: --mcp-http requires a bearer token of at least 32 characters in the MCPLIVE_MCP_TOKEN environment "
                           "variable; refusing to start HTTP weakly authenticated.";
            return EXIT_FAILURE;
        }
    }

    // Reserve the real stdout for MCP before Core/MLT can print to it
    // (MLT's avformat query dumps YAML on fd 1; see mcplog.h).
    const int mcpStdoutFd = options.stdio ? reserveStdoutForMcp() : -1;

    // Same headless bootstrap as --render/--verify-file: testMode skips the
    // splash screen, lockfile and crash recovery. The QApplication already
    // exists (created in main()); the model code expects one even headless.
    if (!Core::build(KdenlivePackageType::Unknown, true)) {
        qCritical() << "MCP: failed to initialize Kdenlive core.";
        return EXIT_FAILURE;
    }

    QUrl projectUrl;
    if (!options.projectPath.isEmpty()) {
        projectUrl = QUrl::fromLocalFile(projectInfo.absoluteFilePath());
    }
    // Empty URL is fine: initHeadless() still sets up MLT and an empty
    // project manager, and the client can open a project later.
    pCore->initHeadless(projectUrl);
    qApp->processEvents();

    if (!projectUrl.isEmpty()) {
        // The file exists but may still fail to load (corrupt, wrong
        // format): that is also a hard error, not a server with no project.
        KdenliveDoc *doc = pCore->currentDoc();
        const QString openedPath = doc ? QFileInfo(doc->url().toLocalFile()).canonicalFilePath() : QString();
        if (doc == nullptr || openedPath != projectInfo.canonicalFilePath()) {
            qCritical() << "MCP: failed to open project file:" << projectInfo.absoluteFilePath();
            cleanCoreHeadless(EXIT_FAILURE);
            qApp->processEvents();
            return EXIT_FAILURE;
        }
    }

    // HTTP first: if the bind fails (port in use), exit before announcing
    // stdio readiness, so the client sees a dead process, not a server
    // missing the transport it asked for.
    std::unique_ptr<Server> httpServer;
    std::unique_ptr<HttpTransport> httpTransport;
    if (httpEnabled) {
        httpServer = makeMcpServer(QStringLiteral("headless"));
        httpTransport = std::make_unique<HttpTransport>();
        QObject::connect(httpTransport.get(), &HttpTransport::messageReceived, httpServer.get(),
                         [&httpServer, &httpTransport](const QJsonObject &message, quint64 requestId) {
                             const auto response = httpServer->handleMessage(message);
                             // Empty object is the transport's convention for
                             // "notification: 202, no body".
                             httpTransport->sendResponse(requestId, response.has_value() ? response.value() : QJsonObject());
                         });
        if (!httpTransport->listen(options.httpPort, httpToken)) {
            qCritical() << "MCP: failed to listen for HTTP on loopback:" << httpTransport->listenError();
            cleanCoreHeadless(EXIT_FAILURE);
            qApp->processEvents();
            return EXIT_FAILURE;
        }
        // The actual port is the discovery mechanism for ephemeral
        // mode; the token itself is never logged.
        qInfo() << "MCP: serving over HTTP on 127.0.0.1:" << httpTransport->serverPort()
                << "and [::1] when available (bearer token from MCPLIVE_MCP_TOKEN)";
    }

    std::unique_ptr<Server> stdioServer;
    std::unique_ptr<StdioTransport> stdioTransport;
    if (options.stdio) {
        setAppMode(QStringLiteral("headless"));
        stdioServer = makeMcpServer(QStringLiteral("headless"));
        stdioTransport = std::make_unique<StdioTransport>();
        stdioTransport->setOutputFd(mcpStdoutFd);
        {
            Server *server = stdioServer.get();
            server->setRequireLegacyInitialize(true);
            StdioTransport *transport = stdioTransport.get();
            const quint64 notifId = Notifications::registerClient([transport](const QJsonObject &message) { transport->sendMessage(message); });
            server->setNotificationsClientId(notifId);
            Tasks::setProgressSink([transport](const QJsonObject &message) { transport->sendMessage(message); });
            server->setElicitationHandler([server, transport](const QJsonObject &request, int timeoutMs) -> std::optional<QJsonObject> {
                transport->sendMessage(request);
                QElapsedTimer timer;
                timer.start();
                while (timer.elapsed() < timeoutMs && !transport->isClosed()) {
                    QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
                    if (auto response = server->takePendingResponse(request.value(QStringLiteral("id")))) {
                        return response;
                    }
                }
                return std::nullopt;
            });
        }
        QObject::connect(stdioTransport.get(), &StdioTransport::messageReceived, stdioServer.get(),
                         [&stdioServer, &stdioTransport](const QJsonObject &message) {
                             const auto response = stdioServer->handleMessage(message);
                             if (response.has_value()) {
                                 stdioTransport->sendMessage(response.value());
                                 // Agentic events are queued during the
                                 // mutation and must follow its response.
                                 Notifications::flushAgenticEvents();
                             }
                         });
        // stdio owns the lifecycle when present (Phase 0 behaviour): EOF
        // quits even if HTTP is also serving.
        QObject::connect(stdioTransport.get(), &StdioTransport::closed, qApp, &QCoreApplication::quit);
        qInfo() << "MCP: serving over stdio" << (projectUrl.isEmpty() ? QStringLiteral("(no project)") : projectUrl.toLocalFile());
        stdioTransport->start();
    } else {
        qInfo() << "MCP: HTTP-only mode," << (projectUrl.isEmpty() ? QStringLiteral("(no project)") : projectUrl.toLocalFile())
                << "-- send SIGINT/SIGTERM to stop.";
#ifndef Q_OS_WIN
        // No stdin EOF to end us: quit cleanly on SIGINT/SIGTERM so the core
        // cleanup below still runs.
        if (::pipe(g_signalPipe) == 0) {
            auto *notifier = new QSocketNotifier(g_signalPipe[0], QSocketNotifier::Read, qApp);
            QObject::connect(notifier, &QSocketNotifier::activated, qApp, [](auto, auto) {
                char byte = 0;
                const ssize_t readBytes = ::read(g_signalPipe[0], &byte, 1);
                Q_UNUSED(readBytes);
                QCoreApplication::quit();
            });
            std::signal(SIGINT, handleTerminationSignal);
            std::signal(SIGTERM, handleTerminationSignal);
        } else {
            qWarning() << "MCP: could not install signal handlers; kill the process to stop HTTP-only mode.";
        }
#endif
    }

    // EOF can arrive during start(), before exec(): quit() is a no-op
    // without a running loop, so do not enter exec() at all then.
    const int result = (stdioTransport && stdioTransport->isClosed()) ? 0 : qApp->exec();

    if (httpTransport) {
        httpTransport->close();
    }
    cleanCoreHeadless(result);
    qApp->processEvents();
    return result;
}

} // namespace Mcp
