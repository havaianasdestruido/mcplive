/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcpbridge.h"

#include "mcp/discovery.h"
#include "mcp/transport/mcplog.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QPointer>
#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QObject>
#include <QSocketNotifier>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>

#ifndef Q_OS_WIN
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#else
#include <chrono>
#include <thread>
#endif

namespace Mcp {
namespace {

constexpr int kConnectTimeoutMs = 5000;
constexpr int kAuthTimeoutMs = 5000;
// Pause stdin while the socket backlog is above this; resume on drain.
constexpr qint64 kSocketBacklogLimit = 16 * 1024 * 1024;

bool writeAllToStdout(int fd, const QByteArray &data)
{
#ifdef Q_OS_WIN
    Q_UNUSED(fd)
    const std::size_t written = std::fwrite(data.constData(), 1, static_cast<std::size_t>(data.size()), stdout);
    std::fflush(stdout);
    return written == static_cast<std::size_t>(data.size());
#else
    int offset = 0;
    while (offset < data.size()) {
        const ssize_t count = ::write(fd, data.constData() + offset, static_cast<std::size_t>(data.size() - offset));
        if (count > 0) {
            offset += static_cast<int>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        return false; // EPIPE above all: the MCP client disappeared
    }
    return true;
#endif
}

/**
 * Byte relay between stdin/stdout and the GUI socket. No NDJSON parsing:
 * chunks move verbatim in both directions, so framing, batching and any
 * future protocol revision pass through untouched.
 */
class Bridge : public QObject
{
    Q_OBJECT
public:
    Bridge(QLocalSocket *socket, int stdoutFd, QObject *parent = nullptr)
        : QObject(parent)
        , m_socket(socket)
        , m_stdoutFd(stdoutFd)
    {
        connect(m_socket, &QLocalSocket::readyRead, this, &Bridge::onSocketReadable);
        connect(m_socket, &QLocalSocket::disconnected, this, &Bridge::onSocketDisconnected);
        connect(m_socket, &QLocalSocket::errorOccurred, this, &Bridge::onSocketError);
        connect(m_socket, &QLocalSocket::bytesWritten, this, [this](qint64) {
            if (m_socket->bytesToWrite() < kSocketBacklogLimit) {
                m_socketBackedUp->store(false);
                if (m_stdinNotifier != nullptr) {
                    m_stdinNotifier->setEnabled(true);
                }
            }
        });
    }

    // Bytes that arrived glued to the auth reply are protocol data.
    bool feedInitial(const QByteArray &data)
    {
        return data.isEmpty() || writeAllToStdout(m_stdoutFd, data);
    }

    bool isFinished() const { return m_finishing; }
    int exitCode() const { return m_exitCode; }

    void startStdin()
    {
#ifndef Q_OS_WIN
        const int flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
        if (flags >= 0) {
            ::fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
        }
        m_stdinNotifier = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
        connect(m_stdinNotifier, &QSocketNotifier::activated, this, &Bridge::onStdinReadable);
        onStdinReadable(); // data (or EOF) may already be waiting
#else
        // QSocketNotifier does not work on Windows pipe stdin; a detached
        // reader thread posts chunks/EOF back to this object's thread.
        // The reader must never check the QPointer or dereference this
        // (stack) Bridge: QPointer is not thread-safe, and socket
        // disconnect exits exec() and destroys the Bridge while the
        // reader is blocked in fread (crash c04 UAF). It observes only
        // shared atomics (socket backlog + queued bytes, so posting is
        // bounded like the POSIX backlog pause) and posts through
        // QCoreApplication; the QPointer is checked in the lambda, on
        // the main thread, where that check is safe.
        QPointer<Bridge> self(this);
        auto backedUp = m_socketBackedUp;
        auto queuedBytes = std::make_shared<std::atomic<qint64>>(0);
        std::thread([self, backedUp, queuedBytes]() {
            QByteArray chunk(64 * 1024, Qt::Uninitialized);
            for (;;) {
                while (backedUp->load() || queuedBytes->load() > kSocketBacklogLimit) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                const std::size_t count = std::fread(chunk.data(), 1, static_cast<std::size_t>(chunk.size()), stdin);
                if (count > 0) {
                    const QByteArray data = chunk.left(static_cast<int>(count));
                    queuedBytes->fetch_add(data.size());
                    QMetaObject::invokeMethod(
                        QCoreApplication::instance(),
                        [self, queuedBytes, data]() {
                            queuedBytes->fetch_sub(data.size());
                            if (self) {
                                self->forwardToSocket(data);
                            }
                        },
                        Qt::QueuedConnection);
                }
                if (count < static_cast<std::size_t>(chunk.size())) {
                    QMetaObject::invokeMethod(
                        QCoreApplication::instance(),
                        [self]() {
                            if (self) {
                                self->onStdinEof();
                            }
                        },
                        Qt::QueuedConnection);
                    return;
                }
            }
        }).detach();
#endif
    }

private Q_SLOTS:
    void onSocketReadable()
    {
        const QByteArray data = m_socket->readAll();
        if (!data.isEmpty() && !writeAllToStdout(m_stdoutFd, data)) {
            finish(EXIT_FAILURE, QStringLiteral("MCP bridge: stdout closed (client gone), disconnecting from the editor."));
        }
    }

    void onSocketDisconnected()
    {
        if (!m_finishing) {
            finish(EXIT_FAILURE, QStringLiteral("MCP bridge: the editor closed the connection (GUI quit or MCP disabled)."));
        }
    }

    void onSocketError(QLocalSocket::LocalSocketError error)
    {
        if (!m_finishing && error != QLocalSocket::PeerClosedError) {
            finish(EXIT_FAILURE, QStringLiteral("MCP bridge: socket error: %1").arg(m_socket->errorString()));
        }
    }

    void onStdinReadable()
    {
#ifndef Q_OS_WIN
        QByteArray chunk(64 * 1024, Qt::Uninitialized);
        for (;;) {
            const ssize_t count = ::read(STDIN_FILENO, chunk.data(), static_cast<std::size_t>(chunk.size()));
            if (count > 0) {
                forwardToSocket(QByteArray::fromRawData(chunk.constData(), static_cast<int>(count)));
                if (m_finishing) {
                    return;
                }
                if (m_socket->bytesToWrite() >= kSocketBacklogLimit) {
                    m_stdinNotifier->setEnabled(false); // resumed on bytesWritten
                    return;
                }
                continue;
            }
            if (count == 0) {
                onStdinEof();
                return;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            finish(EXIT_FAILURE, QStringLiteral("MCP bridge: reading stdin failed."));
            return;
        }
#endif
    }

private:
    void forwardToSocket(const QByteArray &data)
    {
        if (m_finishing || data.isEmpty()) {
            return;
        }
        if (m_socket->bytesToWrite() >= kSocketBacklogLimit) {
            m_socketBackedUp->store(true);
        }
        if (m_socket->write(data) < 0) {
            finish(EXIT_FAILURE, QStringLiteral("MCP bridge: writing to the editor socket failed: %1").arg(m_socket->errorString()));
        }
    }

    void onStdinEof()
    {
        if (m_finishing) {
            return;
        }
        m_finishing = true;
        m_exitCode = EXIT_SUCCESS;
        // Flush whatever the client sent, then hang up cleanly. The GUI
        // treats this as a normal client disconnect.
        m_socket->flush();
        m_socket->disconnectFromServer();
        QCoreApplication::exit(EXIT_SUCCESS);
    }

    void finish(int code, const QString &message)
    {
        if (m_finishing) {
            return;
        }
        m_finishing = true;
        m_exitCode = code;
        std::fprintf(stderr, "%s\n", qPrintable(message));
        m_socket->abort();
        QCoreApplication::exit(code);
    }

    QLocalSocket *m_socket;
    int m_stdoutFd;
    // Shared with the Windows reader thread: it must observe the
    // backlog flag without dereferencing this (stack) Bridge, whose
    // lifetime ends when exec() returns (crash c04).
    std::shared_ptr<std::atomic<bool>> m_socketBackedUp = std::make_shared<std::atomic<bool>>(false);
    QSocketNotifier *m_stdinNotifier = nullptr;
    bool m_finishing = false;
    int m_exitCode = EXIT_SUCCESS;
};

// Reads one NDJSON line (the auth reply) with a deadline. Bytes past the
// newline stay in `leftover` -- they are already MCP protocol data.
bool readAuthReply(QLocalSocket *socket, QByteArray &leftover, QString &error)
{
    QByteArray buffer;
    // One total deadline (not per-read: a drip-feeding fake server
    // could otherwise hold the bridge for 64 KiB x timeout), and
    // bounded reads (readAll() buffered a burst whole before the
    // size check ran).
    QElapsedTimer deadline;
    deadline.start();
    while (!buffer.contains('\n')) {
        const qint64 remaining = kAuthTimeoutMs - deadline.elapsed();
        if (remaining <= 0 || !socket->waitForReadyRead(static_cast<int>(remaining))) {
            error = QStringLiteral("timed out waiting for the editor to answer authentication");
            return false;
        }
        buffer += socket->read(64 * 1024);
        if (buffer.size() > 64 * 1024) {
            error = QStringLiteral("oversized authentication reply");
            return false;
        }
    }
    const int newline = buffer.indexOf('\n');
    const QByteArray line = buffer.left(newline).trimmed();
    leftover = buffer.mid(newline + 1);
    const QJsonDocument doc = QJsonDocument::fromJson(line);
    if (!doc.isObject() || doc.object().value(QStringLiteral("mcplive_auth")).toString() != QLatin1String("ok")) {
        error = QStringLiteral("the editor rejected authentication (stale discovery file?)");
        return false;
    }
    return true;
}

} // namespace

int runBridge()
{
    installStderrLogRedirect();
#ifndef Q_OS_WIN
    std::signal(SIGPIPE, SIG_IGN);
#endif
    // Reserve stdout before anything can print to it (see mcplog.h).
    const int stdoutFd = reserveStdoutForMcp();

    const std::optional<DiscoveryInfo> discovery = readDiscoveryFile();
    if (!discovery.has_value()) {
        std::fprintf(stderr,
                     "MCP bridge: no running mcplive GUI instance found (no discovery file at %s).\n"
                     "Open the editor and enable MCP in its settings, then retry. "
                     "For a headless server use --mcp instead.\n",
                     qPrintable(discoveryFilePath()));
        return EXIT_FAILURE;
    }

    QLocalSocket socket;
    socket.connectToServer(discovery->socketName);
    if (!socket.waitForConnected(kConnectTimeoutMs)) {
        std::fprintf(stderr,
                     "MCP bridge: could not connect to the editor socket \"%s\" (%s). "
                     "The discovery file may be stale (editor pid %lld); "
                     "make sure the GUI is running with MCP enabled.\n",
                     qPrintable(discovery->socketName), qPrintable(socket.errorString()),
                     static_cast<long long>(discovery->pid));
        return EXIT_FAILURE;
    }

    // Auth handshake: the only line the bridge itself speaks. The token
    // goes to the socket only, never to a log.
    QJsonObject auth;
    auth.insert(QStringLiteral("mcplive_auth"), discovery->token);
    const QByteArray authLine = QJsonDocument(auth).toJson(QJsonDocument::Compact) + '\n';
    if (socket.write(authLine) != authLine.size() || !socket.flush()) {
        std::fprintf(stderr, "MCP bridge: failed to send authentication to the editor.\n");
        return EXIT_FAILURE;
    }
    QByteArray leftover;
    QString authError;
    if (!readAuthReply(&socket, leftover, authError)) {
        std::fprintf(stderr, "MCP bridge: %s.\n", qPrintable(authError));
        return EXIT_FAILURE;
    }

    std::fprintf(stderr, "MCP bridge: connected to the running editor (pid %lld), relaying stdio.\n",
                 static_cast<long long>(discovery->pid));

    Bridge bridge(&socket, stdoutFd >= 0 ? stdoutFd : 1);
    if (!bridge.feedInitial(leftover)) {
        std::fprintf(stderr, "MCP bridge: stdout closed (client gone).\n");
        return EXIT_FAILURE;
    }
    bridge.startStdin();
    // EOF can arrive during startStdin(), before exec(): exit() is a
    // no-op without a running loop, so do not enter exec() at all then.
    return bridge.isFinished() ? bridge.exitCode() : QCoreApplication::exec();
}

} // namespace Mcp

#include "mcpbridge.moc"
