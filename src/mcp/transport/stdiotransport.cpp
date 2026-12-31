/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "stdiotransport.h"

#include <QJsonDocument>
#include <QJsonParseError>
#include <QJsonValue>
#include <QSocketNotifier>
#include <QtGlobal>

#ifdef Q_OS_WIN
#include <QCoreApplication>
#include <QMetaObject>
#include <QPointer>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Mcp {

namespace {
// 16 MiB per line: far above any legitimate MCP request for an editor
// (tool arguments are small; media travels by path, not base64), low enough
// that a broken/hostile client cannot exhaust memory with one endless line.
const int kMaxLineSize = 16 * 1024 * 1024;
const int kReadChunkSize = 64 * 1024;
} // namespace

#ifdef Q_OS_WIN
struct StdioTransport::ReaderState {
    std::atomic<bool> alive{true};
    std::atomic<int> queued{0}; // lines posted but not yet processed
};
#endif

StdioTransport::StdioTransport(QObject *parent)
    : QObject(parent)
{
}

StdioTransport::~StdioTransport()
{
#ifdef Q_OS_WIN
    if (m_readerState) {
        m_readerState->alive.store(false);
        // The detached reader thread may still be blocked in std::getline;
        // it checks alive before delivering and ends on EOF/process exit.
        // ReaderState itself is intentionally leaked in that case rather
        // than freed under the thread.
        m_readerState = nullptr;
    }
#endif
}

int StdioTransport::maxLineSize()
{
    return kMaxLineSize;
}

void StdioTransport::start()
{
    if (m_started || m_closed) {
        return;
    }
    m_started = true;

#ifdef Q_OS_WIN
    m_readerState = new ReaderState;
    ReaderState *state = m_readerState;
    QPointer<StdioTransport> self(this);
    std::thread([self, state]() {
        // Chunked reads with the same line cap as POSIX: std::getline
        // accumulated an unbounded line before processLine() could
        // reject it, so one endless line exhausted memory.
        // Post through QCoreApplication, never check the QPointer from
        // this reader thread: QPointer is not thread-safe and checking
        // it races the destructor on the main thread (crash c04). The
        // lambda runs on the main thread, where the check is safe.
        // Bound the queue too: lines posted while the handler is busy
        // were unbounded (state->queued existed but was never used).
        auto deliver = [self, state](const QByteArray &bytes, bool eof) {
            while (state->alive.load() && state->queued.load() > 64) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (!state->alive.load()) {
                return;
            }
            state->queued.fetch_add(1);
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, state, bytes, eof]() {
                    state->queued.fetch_sub(1);
                    if (!self) {
                        return;
                    }
                    if (eof) {
                        self->finishEof();
                    } else {
                        self->processLine(bytes);
                    }
                },
                Qt::QueuedConnection);
        };
        QByteArray pending;
        bool discarding = false;
        char chunk[64 * 1024];
        for (;;) {
            const std::size_t count = std::fread(chunk, 1, sizeof(chunk), stdin);
            if (count == 0) {
                break;
            }
            qsizetype offset = 0;
            while (offset < static_cast<qsizetype>(count)) {
                const QByteArrayView view(chunk + offset, static_cast<qsizetype>(count) - offset);
                const qsizetype newline = view.indexOf('\n');
                if (discarding) {
                    if (newline < 0) {
                        offset = static_cast<qsizetype>(count);
                    } else {
                        discarding = false;
                        offset += newline + 1;
                    }
                    continue;
                }
                if (newline < 0) {
                    pending.append(view);
                    offset = static_cast<qsizetype>(count);
                    if (pending.size() > kMaxLineSize) {
                        deliver(pending, false); // processLine answers -32700
                        pending.clear();
                        discarding = true;
                    }
                } else {
                    pending.append(view.left(newline));
                    deliver(pending, false);
                    pending.clear();
                    offset += newline + 1;
                }
            }
            if (!state->alive.load()) {
                return;
            }
        }
        if (!discarding && !pending.isEmpty()) {
            deliver(pending, false); // final line without trailing newline
        }
        deliver(QByteArray(), true); // EOF, same queue/accounting
    }).detach();
#else
    // A client that goes away must not kill us with SIGPIPE on the next
    // response; writeAll() reports EPIPE instead.
    std::signal(SIGPIPE, SIG_IGN);

    const int flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    }
    m_notifier = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &StdioTransport::onStdinReadable);
    // Data may already be waiting (or stdin may already be at EOF, e.g. a
    // regular file): QSocketNotifier reports readiness, but check once now
    // so an immediately-closed stdin still produces closed().
    onStdinReadable();
#endif
}

void StdioTransport::onStdinReadable()
{
#ifdef Q_OS_WIN
    // Unused on Windows (reader thread path); kept so the class has one
    // implementation of the slot on every platform.
#else
    if (m_closed) {
        return;
    }
    char chunk[kReadChunkSize];
    for (;;) {
        const ssize_t count = ::read(STDIN_FILENO, chunk, sizeof(chunk));
        if (count > 0) {
            if (m_discardingOversizedLine) {
                // Drop everything up to and including the next newline.
                const qsizetype newline = QByteArrayView(chunk, count).indexOf('\n');
                if (newline < 0) {
                    continue;
                }
                m_discardingOversizedLine = false;
                m_buffer.append(chunk + newline + 1, static_cast<int>(count - newline - 1));
            } else {
                m_buffer.append(chunk, static_cast<int>(count));
            }
            processBuffer();
            if (m_closed) {
                return;
            }
            continue;
        }
        if (count == 0) {
            finishEof();
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return; // drained for now; notifier will fire again
        }
        // Any other read error is treated like EOF: the client is gone.
        qWarning("mcplive MCP stdio: stdin read error %d", errno);
        finishEof();
        return;
    }
#endif
}

void StdioTransport::processBuffer()
{
    // Consume by offset and remove once at the end: left()+remove(0,n)
    // per line memmoved the whole remainder for every pipelined message
    // (quadratic in one read chunk) and indexOf rescanned from 0.
    qsizetype consumed = 0;
    for (;;) {
        const qsizetype newline = m_buffer.indexOf('\n', qMax(consumed, m_scanOffset));
        if (newline < 0) {
            m_scanOffset = m_buffer.size();
            if (m_buffer.size() - consumed > kMaxLineSize) {
                sendError(-32700, QStringLiteral("Parse error"),
                          QStringLiteral("line exceeds maximum size of %1 bytes").arg(kMaxLineSize));
                m_buffer.clear();
                m_scanOffset = 0;
                m_discardingOversizedLine = true;
                return;
            }
            break;
        }
        const QByteArray line = m_buffer.mid(consumed, newline - consumed);
        consumed = newline + 1;
        m_scanOffset = consumed;
        if (line.size() > kMaxLineSize) {
            sendError(-32700, QStringLiteral("Parse error"),
                      QStringLiteral("line exceeds maximum size of %1 bytes").arg(kMaxLineSize));
            if (m_closed) {
                return; // finishEof() already cleared m_buffer
            }
            continue;
        }
        processLine(line);
        if (m_closed) {
            return; // finishEof() already cleared m_buffer
        }
    }
    if (consumed > 0) {
        m_buffer.remove(0, consumed);
        m_scanOffset -= consumed;
    }
}

void StdioTransport::processLine(const QByteArray &rawLine)
{
    QByteArray line = rawLine;
    if (line.endsWith('\r')) { // tolerate CRLF clients
        line.chop(1);
    }
    if (line.trimmed().isEmpty()) {
        return; // blank lines carry no message
    }
    if (line.size() > kMaxLineSize) { // Windows reader path has no buffer cap
        sendError(-32700, QStringLiteral("Parse error"),
                  QStringLiteral("line exceeds maximum size of %1 bytes").arg(kMaxLineSize));
        return;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(line, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        // QJsonDocument only parses objects/arrays at top level, so a
        // bare JSON scalar (null/true/42/"ping") lands here even though
        // it is valid JSON: that is -32600 Invalid Request, not -32700.
        QJsonParseError scalarError;
        QJsonDocument::fromJson(QByteArray("[") + line + QByteArray("]"), &scalarError);
        if (scalarError.error == QJsonParseError::NoError) {
            sendError(-32600, QStringLiteral("Invalid Request"),
                      QStringLiteral("message must be a JSON object"));
            return;
        }
        sendError(-32700, QStringLiteral("Parse error"), parseError.errorString());
        return;
    }
    if (!document.isObject()) {
        // Valid JSON, but MCP messages are single JSON-RPC objects
        // (no batches): that is an invalid request, not a parse error.
        sendError(-32600, QStringLiteral("Invalid Request"),
                  QStringLiteral("message must be a JSON object"));
        return;
    }
    Q_EMIT messageReceived(document.object());
}

void StdioTransport::sendError(int code, const QString &message, const QString &detail)
{
    QJsonObject error;
    error.insert(QStringLiteral("code"), code);
    error.insert(QStringLiteral("message"), message);
    if (!detail.isEmpty()) {
        error.insert(QStringLiteral("data"), detail);
    }
    QJsonObject response;
    response.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    response.insert(QStringLiteral("id"), QJsonValue::Null);
    response.insert(QStringLiteral("error"), error);
    sendMessage(response);
}

void StdioTransport::sendMessage(const QJsonObject &message)
{
    QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact);
    // append() reallocates+copies the whole line when toJson() left no
    // spare capacity (multi-MB for image results); write the newline
    // separately in that case. Same thread, so no interleaving.
    const bool written = line.capacity() > line.size() ? writeAll(line.append('\n'))
                                                       : (writeAll(line) && writeAll(QByteArrayLiteral("\n")));
    if (!written && !m_closed) {
        // Broken pipe etc.: the client is gone. Report closure once,
        // through the same path as stdin EOF, but do not treat a buffered
        // partial line as a final message.
        finishEof(false);
    }
}

void StdioTransport::setOutputFd(int fd)
{
    if (fd >= 0) {
        m_outputFd = fd;
    }
}

bool StdioTransport::writeAll(const QByteArray &data)
{
#ifdef Q_OS_WIN
    const std::size_t written = std::fwrite(data.constData(), 1, static_cast<std::size_t>(data.size()), stdout);
    std::fflush(stdout);
    return written == static_cast<std::size_t>(data.size());
#else
    int offset = 0;
    while (offset < data.size()) {
        const ssize_t count = ::write(m_outputFd, data.constData() + offset,
                                      static_cast<std::size_t>(data.size() - offset));
        if (count > 0) {
            offset += static_cast<int>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        // EAGAIN should not happen (stdout is left blocking), and any other
        // error (EPIPE above all) means the client disappeared.
        return false;
    }
    return true; // ::write is unbuffered: the line is already flushed
#endif
}

void StdioTransport::finishEof(bool processPendingLine)
{
    if (m_closed) {
        return;
    }
    // Mark closed first: answering the final line below may fail to write
    // and re-enter here, and closed() must be emitted exactly once.
    m_closed = true;
    if (m_notifier) {
        m_notifier->setEnabled(false);
    }
    // A final line without trailing newline is still a message.
    if (processPendingLine && !m_buffer.isEmpty() && !m_discardingOversizedLine) {
        const QByteArray line = m_buffer;
        m_buffer.clear();
        m_scanOffset = 0;
        processLine(line);
    } else {
        m_buffer.clear();
        m_scanOffset = 0;
    }
    Q_EMIT closed();
}

} // namespace Mcp
