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
#include <QTemporaryFile>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace Mcp
{
namespace
{

constexpr int kDiscoveryVersion = 1;

QString runtimeDir()
{
    const QString xdg = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    // Absolute only (sec-a1): a relative XDG_RUNTIME_DIR resolves
    // against each process's cwd, so GUI and bridge would use
    // different files -- and a planted cwd could host the token.
    if (!xdg.isEmpty() && QDir::isAbsolutePath(xdg)) {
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
    // Real liveness check (mcp a03): assuming every foreign pid dead
    // made removeDiscoveryFile() delete a live instance's file.
    if (pid == QCoreApplication::applicationPid()) {
        return true;
    }
    HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        return ::GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD exitCode = 0;
    const bool alive = ::GetExitCodeProcess(process, &exitCode) && exitCode == STILL_ACTIVE;
    ::CloseHandle(process);
    return alive;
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
#ifndef Q_OS_WIN
    // The token must never land in a directory other users can write:
    // with XDG_RUNTIME_DIR unset the fallback can be a shared temp dir,
    // where a planted symlink/hardlink at the predictable temp name
    // would redirect or expose the token. Refuse world/group-writable
    // runtime dirs instead of publishing into them.
    struct stat dirStat {};
    if (::stat(dir.absolutePath().toLocal8Bit().constData(), &dirStat) != 0
        || dirStat.st_uid != ::geteuid() || (dirStat.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        return fail(QStringLiteral("Refusing to publish the MCP discovery token in %1: the runtime directory is not owned by this user or is writable by others. Set XDG_RUNTIME_DIR to a private (0700) directory.").arg(dir.absolutePath()));
    }
#endif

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
    // QTemporaryFile creates with O_EXCL under a random name
    // (sec-a1): the old predictable ".tmp-<pid>" opened with
    // Truncate followed a pre-planted symlink in a shared runtime
    // dir (the TempLocation fallback is world-writable /tmp),
    // truncating and chmod-0600-ing the link target before the
    // token payload landed in it.
    QTemporaryFile temp(dir.absoluteFilePath(QStringLiteral("mcplive-mcp-XXXXXX.tmp")));
    temp.setAutoRemove(false);
    if (!temp.open()) {
        return fail(QStringLiteral("Could not write the MCP discovery file in %1: %2").arg(dir.absolutePath(), temp.errorString()));
    }
    const QString tempPath = temp.fileName();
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
#ifndef Q_OS_WIN
    // rename(2) replaces atomically, including over a planted
    // symlink (the link itself is replaced, never followed). The
    // old remove()+rename() left a window with no file at all --
    // and, in a shared dir, a window to plant one (sec-a1).
    if (::rename(tempPath.toUtf8().constData(), path.toUtf8().constData()) != 0) {
        QFile::remove(tempPath);
        return fail(QStringLiteral("Could not publish the MCP discovery file at %1.").arg(path));
    }
#else
    QFile::remove(path);
    if (!QFile::rename(tempPath, path)) {
        QFile::remove(tempPath);
        return fail(QStringLiteral("Could not publish the MCP discovery file at %1.").arg(path));
    }
#endif
    return true;
}

std::optional<DiscoveryInfo> readDiscoveryFile()
{
#ifndef Q_OS_WIN
    // The file carries a bearer token and names the socket the
    // bridge will trust with tool calls: refuse anything that is
    // not a regular file owned by us with owner-only permissions
    // (sec-a1). In the /tmp fallback another local user could
    // otherwise plant a discovery file pointing at their socket
    // and receive the bridge's requests.
    struct stat st {};
    if (::lstat(discoveryFilePath().toUtf8().constData(), &st) != 0 || !S_ISREG(st.st_mode)
        || st.st_uid != ::getuid() || (st.st_mode & 0077) != 0) {
        return std::nullopt;
    }
#endif
    QFile file(discoveryFilePath());
    if (!file.open(QIODevice::ReadOnly) || file.size() > 64 * 1024) {
        return std::nullopt;
    }
    const QJsonDocument document = QJsonDocument::fromJson(file.read(64 * 1024));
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
    const double pidValue = object.value(QStringLiteral("pid")).toDouble(0);
    // Bound before casting: an out-of-range double->qint64 cast is
    // UB, and pid/socket/token from a planted file are untrusted.
    if (pidValue < 1 || pidValue > 2147483647.0 || info.socketName.size() > 256 || info.token.size() > 512) {
        return std::nullopt;
    }
    info.pid = static_cast<qint64>(pidValue);
    if (info.socketName.isEmpty() || info.token.isEmpty()) {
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
