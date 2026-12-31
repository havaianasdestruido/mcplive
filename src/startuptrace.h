/*
SPDX-FileCopyrightText: 2026 The mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QDebug>
#include <QElapsedTimer>

// Opt-in startup timing: set MCPLIVE_STARTUP_TRACE=1 to get one stderr line
// per stage with the elapsed time since process start. When the variable is
// unset the only cost is one cached bool check per stage, so the marks can
// stay in release builds permanently.
namespace StartupTrace
{
inline bool enabled()
{
    static const bool on = qEnvironmentVariableIsSet("MCPLIVE_STARTUP_TRACE");
    return on;
}

inline QElapsedTimer &timer()
{
    static QElapsedTimer t;
    static const bool started = [] {
        t.start();
        return true;
    }();
    Q_UNUSED(started);
    return t;
}

inline void mark(const char *stage)
{
    if (enabled()) {
        qInfo() << "[startup]" << timer().elapsed() << "ms" << stage;
    }
}
} // namespace StartupTrace
