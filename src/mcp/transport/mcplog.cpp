/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcplog.h"

#include <QByteArray>
#include <QMessageLogContext>
#include <QString>
#include <QtGlobal>

#include <atomic>
#include <cstdio>
#ifndef Q_OS_WIN
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

// One fprintf per message: stderr is line-buffered/locked by libc, so
// concurrent log calls from several threads do not interleave mid-line.
// Nothing here may call qDebug & friends (that would recurse into us).
void stderrMessageHandler(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    const char *level = "debug";
    switch (type) {
    case QtDebugMsg:
        level = "debug";
        break;
    case QtInfoMsg:
        level = "info";
        break;
    case QtWarningMsg:
        level = "warning";
        break;
    case QtCriticalMsg:
        level = "critical";
        break;
    case QtFatalMsg:
        level = "fatal";
        break;
    }

    // Build the line as bytes directly: the audit path sends a whole
    // JSON record through here per mutation, and the QString .arg()
    // version copied it twice more (UTF-16 build, then toUtf8()).
    QByteArray line;
    line.reserve(message.size() + 64);
    line.append("[mcplive] ");
    line.append(level);
    line.append(": ");
    // Sanitize client-controlled text (cancel reasons, paths, tool
    // arguments in audit records): raw newlines forge log lines and
    // ESC sequences drive the terminal of whoever reads the log.
    QByteArray text = message.toUtf8();
    for (char &c : text) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u < 0x20 && c != '\t') || u == 0x7f) {
            c = ' ';
        }
    }
    line.append(text);
    if (context.category && context.category[0] != '\0' && qstrcmp(context.category, "default") != 0) {
        line.append(" (");
        line.append(context.category);
        line.append(')');
    }
    if (context.file && context.line > 0) {
        line.append(" [");
        line.append(context.file);
        line.append(':');
        line.append(QByteArray::number(context.line));
        line.append(']');
    }
    line.append('\n');
    std::fwrite(line.constData(), 1, static_cast<std::size_t>(line.size()), stderr);
    std::fflush(stderr);
    // Qt aborts after a fatal message handler returns; nothing to do here.
}

std::atomic<bool> s_installed{false};

} // namespace

namespace Mcp {

void installStderrLogRedirect()
{
    bool expected = false;
    if (!s_installed.compare_exchange_strong(expected, true)) {
        return; // already installed
    }
    qInstallMessageHandler(stderrMessageHandler);
}

int reserveStdoutForMcp()
{
#ifdef Q_OS_WIN
    return -1;
#else
    static int reserved = -2;
    if (reserved != -2) {
        return reserved;
    }
    std::fflush(stdout);
    // CLOEXEC: child processes (renderers, scripts) must not inherit
    // the protocol channel and inject JSON-RPC into the client.
    const int dupFd = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0 || ::dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
        reserved = -1;
        return reserved;
    }
    reserved = dupFd;
    return reserved;
#endif
}

} // namespace Mcp
