/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QObject>

class QSocketNotifier;
class QTimer;

namespace Mcp {

/**
 * @brief MCP stdio transport: newline-delimited JSON (NDJSON) on stdin/stdout.
 *
 * Reading never blocks the main (GUI) thread:
 *  - POSIX: a QSocketNotifier on fd 0 plus non-blocking read() drains whatever
 *    is available; partial lines are buffered until the terminating '\n'.
 *  - Windows: QSocketNotifier does not work on console/pipe stdin handles, so
 *    a dedicated reader thread does blocking line reads and posts each line
 *    back to this object's thread with a queued invocation. The thread is
 *    detached and ends on EOF or process exit; destroying the transport marks
 *    it dead so late lines are dropped instead of delivered.
 *
 * stdout carries only MCP messages: one compact JSON object per line.
 * Anything else (logs, warnings) must go to stderr — see mcplog.h.
 *
 * Malformed input does not kill the server: a line that is not valid JSON is
 * answered with a JSON-RPC parse error (-32700, id null) and a line that is
 * valid JSON but not an object with invalid request (-32600, id null).
 * Lines longer than maxLineSize() are rejected the same way (-32700) and
 * discarded up to the next newline, so a hostile or broken client cannot
 * grow the buffer without bound.
 *
 * Threading: start() and sendMessage() must be called from the thread that
 * owns this object (the main thread); signals are emitted from that thread.
 */
class StdioTransport : public QObject
{
    Q_OBJECT
public:
    explicit StdioTransport(QObject *parent = nullptr);
    ~StdioTransport() override;

    /**
     * @brief Start reading stdin line by line. Idempotent.
     * Connect to the signals before calling this: data already waiting on
     * stdin (or an already-closed stdin) is delivered synchronously.
     */
    void start();

    /** @brief Write one compact JSON line to stdout and flush it. */
    void sendMessage(const QJsonObject &message);

    /** @brief POSIX: write to this fd instead of STDOUT_FILENO.
     * Used with reserveStdoutForMcp() so library printf()s that hit fd 1
     * (redirected to stderr) cannot pollute the protocol channel. */
    void setOutputFd(int fd);

    /** @brief True once stdin EOF was seen (closed() already emitted). */
    bool isClosed() const { return m_closed; }

    /** @brief Maximum accepted input line size in bytes (without the '\n'). */
    static int maxLineSize();

Q_SIGNALS:
    void messageReceived(const QJsonObject &message);
    void closed(); // EOF on stdin (emitted exactly once)

private:
    void onStdinReadable();
    void processBuffer();
    void processLine(const QByteArray &line);
    void sendError(int code, const QString &message, const QString &detail);
    void finishEof(bool processPendingLine = true);
    bool writeAll(const QByteArray &data);

    QSocketNotifier *m_notifier = nullptr;
    QTimer *m_eofPollTimer = nullptr; // POSIX POLLHUP fallback, see start()
    int m_outputFd = 1; // STDOUT_FILENO unless reserveStdoutForMcp() ran
    QByteArray m_buffer;
    // Bytes of m_buffer already known to contain no '\n' (partial line):
    // resuming the search here keeps a line arriving in many chunks
    // linear instead of rescanning from 0 on every chunk.
    qsizetype m_scanOffset = 0;
    bool m_started = false;
    bool m_closed = false;
    bool m_discardingOversizedLine = false;
#ifdef Q_OS_WIN
    struct ReaderState;
    ReaderState *m_readerState = nullptr;
#endif
};

} // namespace Mcp
