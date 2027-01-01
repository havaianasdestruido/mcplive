/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include "mcp/tools/toolregistry.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

namespace Mcp {
namespace AiContract {

/**
 * Shared Phase 15 ai_* contract pieces (tests/mcp/README.md): every
 * ai_* tool is local-first; backend:"cloud" without allow_cloud:true
 * is refused with code "cloud_opt_in_required" naming allow_cloud
 * (even for tools with no cloud backend at all -- consent is refused
 * before availability, never a schema-enum dead end); dry_run:true on
 * start returns {action:"start", dry_run:true, plan:{tool, ...}} and
 * runs nothing, succeeding even with no backend installed.
 */

inline bool wantsCloud(const QJsonObject &args)
{
    return args.value(QStringLiteral("backend")).toString().trimmed() == QLatin1String("cloud");
}

inline bool allowCloud(const QJsonObject &args)
{
    return args.value(QStringLiteral("allow_cloud")).toBool(false);
}

inline bool dryRun(const QJsonObject &args)
{
    return args.value(QStringLiteral("dry_run")).toBool(false);
}

inline ToolResult cloudRefusal(const QString &tool, const QJsonArray &backends = {})
{
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), QStringLiteral("cloud_opt_in_required"));
    structured.insert(QStringLiteral("cloud_requires_opt_in"), true);
    if (!backends.isEmpty()) {
        structured.insert(QStringLiteral("backends"), backends);
    }
    return ToolResult::error(
        QStringLiteral("Cloud backend for %1 refused: cloud use is opt-in only and may cost money / send media off this "
                       "machine. Pass allow_cloud:true to opt in explicitly, or use a local backend (call %1 action "
                       "\"backends\" to see what is installed).")
            .arg(tool),
        structured);
}

inline ToolResult cloudUnavailable(const QString &tool, const QJsonArray &backends = {})
{
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), QStringLiteral("no_backend"));
    structured.insert(QStringLiteral("cloud_requires_opt_in"), true);
    if (!backends.isEmpty()) {
        structured.insert(QStringLiteral("backends"), backends);
    }
    return ToolResult::error(
        QStringLiteral("%1 has no cloud backend configured, so nothing was run even with allow_cloud:true. Use a local "
                       "backend (call %1 action \"backends\" to see what is installed).")
            .arg(tool),
        structured);
}

inline ToolResult dryPlan(const QString &tool, const QString &backend, bool backendAvailable,
                          const QJsonArray &backends = {}, QJsonObject planExtra = {},
                          const QString &action = QStringLiteral("start"))
{
    QJsonObject plan;
    plan.insert(QStringLiteral("tool"), tool);
    plan.insert(QStringLiteral("action"), action);
    plan.insert(QStringLiteral("backend"), backend.isEmpty() ? QStringLiteral("autodetect-local") : backend);
    plan.insert(QStringLiteral("backend_available"), backendAvailable);
    for (auto it = planExtra.constBegin(); it != planExtra.constEnd(); ++it) {
        plan.insert(it.key(), it.value());
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("dry_run"), true);
    out.insert(QStringLiteral("plan"), plan);
    out.insert(QStringLiteral("cloud_requires_opt_in"), true);
    if (!backends.isEmpty()) {
        out.insert(QStringLiteral("backends"), backends);
    }
    out.insert(QStringLiteral("hint"),
               backendAvailable
                   ? QStringLiteral("Dry run: nothing was run and no job was created. Repeat without dry_run to start.")
                   : QStringLiteral("Dry run: no usable backend is installed, so a real start would fail with no_backend; "
                                    "nothing was run and no job was created."));
    return ToolResult::ok(out);
}

} // namespace AiContract
} // namespace Mcp
