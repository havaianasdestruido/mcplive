/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "discovery.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QStandardPaths>

#ifndef Q_OS_WIN
#include <cerrno>
#include <csignal>
#include <sys/types.h>
#endif

namespace Mcp
{
namespace
{

constexpr int kDiscoveryVersion = 1;

QString runtimeDir()
{
    const QString xdg = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    if (!xdg.isEmpty()) {
        return xdg;
    }
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (!runtime.isEmpty()) {
        return runtime;
    }
    return QStandardPaths::writableLocation(QStandardPaths::TempLocation);
}

bool pidAlive(qint64 pid)
{
    if (pid <= 0) {
        return false;
    }
#ifdef Q_OS_WIN
    // No cheap portable liveness check without extra linkage; treat a
    // foreign pid as alive so removeDiscoveryFile() stays conservative
    // and the bridge learns the truth by connecting.
    return pid == QCoreApplication::applicationPid();
#else
    if (::kill(static_cast<pid_t>(pid), 0) == 0) {
        return true;
    }
    return errno == EPERM; // exists, owned by someone else
#endif
}

} // namespace

QString discoveryFilePath()
{
    return QDir(runtimeDir()).absoluteFilePath(QStringLiteral("mcplive-mcp.json"));
}

QString generateToken()
{
    QString token;
    token.reserve(64);
    for (int i = 0; i < 4; ++i) {
        token += QString::number(QRandomGenerator::system()->generate64(), 16).rightJustified(16, QLatin1Char('0'));
    }
    return token;
}

bool writeDiscoveryFile(const DiscoveryInfo &info, QString *error)
{
    auto fail = [error](const QString &message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };
    if (info.socketName.isEmpty() || info.token.isEmpty() || info.pid <= 0) {
        return fail(QStringLiteral("Refusing to write an incomplete MCP discovery file (socket, token and pid are all required)."));
    }
    const QString path = discoveryFilePath();
    const QDir dir = QFileInfo(path).absoluteDir();
    if (!dir.exists() && !QDir().mkpath(dir.absolutePath())) {
        return fail(QStringLiteral("Could not create the runtime directory %1 for the MCP discovery file.").arg(dir.absolutePath()));
    }

    QJsonObject object;
    object.insert(QStringLiteral("socket"), info.socketName);
    object.insert(QStringLiteral("token"), info.token);
    object.insert(QStringLiteral("pid"), static_cast<double>(info.pid));
    object.insert(QStringLiteral("version"), kDiscoveryVersion);
    const QByteArray payload = QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';

    // Write to a sibling temp file, lock it down to 0600 BEFORE the
    // token lands in it, then rename over the target: readers only
    // ever see a complete file, and the secret is never world-readable
    // even briefly.
    const QString tempPath = path + QStringLiteral(".tmp-%1").arg(QCoreApplication::applicationPid());
    QFile temp(tempPath);
    if (!temp.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return fail(QStringLiteral("Could not write the MCP discovery file in %1: %2").arg(dir.absolutePath(), temp.errorString()));
    }
    if (!temp.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
        temp.close();
        QFile::remove(tempPath);
        return fail(QStringLiteral("Could not restrict permissions on the MCP discovery file in %1; not publishing the token.").arg(dir.absolutePath()));
    }
    if (temp.write(payload) != payload.size() || !temp.flush()) {
        const QString message = temp.errorString();
        temp.close();
        QFile::remove(tempPath);
        return fail(QStringLiteral("Could not write the MCP discovery file in %1: %2").arg(dir.absolutePath(), message));
    }
    temp.close();
    // QFile::rename does not overwrite on every platform; the target
    // is ours to replace (single GUI instance publishes it).
    QFile::remove(path);
    if (!QFile::rename(tempPath, path)) {
        QFile::remove(tempPath);
        return fail(QStringLiteral("Could not publish the MCP discovery file at %1.").arg(path));
    }
    return true;
}

std::optional<DiscoveryInfo> readDiscoveryFile()
{
    QFile file(discoveryFilePath());
    if (!file.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
    if (!document.isObject()) {
        return std::nullopt;
    }
    const QJsonObject object = document.object();
    if (object.value(QStringLiteral("version")).toInt(-1) != kDiscoveryVersion) {
        return std::nullopt;
    }
    DiscoveryInfo info;
    info.socketName = object.value(QStringLiteral("socket")).toString().trimmed();
    info.token = object.value(QStringLiteral("token")).toString().trimmed();
    info.pid = static_cast<qint64>(object.value(QStringLiteral("pid")).toDouble(0));
    if (info.socketName.isEmpty() || info.token.isEmpty() || info.pid <= 0) {
        return std::nullopt;
    }
    return info;
}

bool isDiscoveryStale(const DiscoveryInfo &info)
{
    return !pidAlive(info.pid);
}

void removeDiscoveryFile()
{
    const std::optional<DiscoveryInfo> existing = readDiscoveryFile();
    if (existing.has_value() && existing->pid != QCoreApplication::applicationPid() && pidAlive(existing->pid)) {
        return; // another live instance published it; not ours to remove
    }
    QFile::remove(discoveryFilePath());
}

} // namespace Mcp
