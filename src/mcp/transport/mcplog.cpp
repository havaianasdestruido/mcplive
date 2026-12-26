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

    QString line = QStringLiteral("[mcplive] %1: %2").arg(QString::fromLatin1(level), message);
    if (context.category && context.category[0] != '\0' && qstrcmp(context.category, "default") != 0) {
        line += QStringLiteral(" (%1)").arg(QString::fromLatin1(context.category));
    }
    if (context.file && context.line > 0) {
        line += QStringLiteral(" [%1:%2]").arg(QString::fromLatin1(context.file)).arg(context.line);
    }
    const QByteArray utf8 = line.toUtf8();
    std::fprintf(stderr, "%s\n", utf8.constData());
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

} // namespace Mcp
