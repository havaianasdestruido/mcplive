// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#pragma once
#include "artcraftcatalog.h"
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QMutex>
#include <QSet>
#include <QProcessEnvironment>
#include "artcraftpaths.h"
#include <QStandardPaths>
// Phase 25: discover installed ArtCraft apps/CLIs, registered as external
// apps in MCPLive the same way Glaxnimate/Inkscape are (settings path +
// openExternalApp). No app bundled; missing app = honest not-installed.
// A CLI only counts when it is an executable regular file (symlinks
// followed): a directory or non-executable file named <app>-cli must not
// mark the app installed nor shadow a working CLI later in the order.
// A23: candidate generation is platform-parameterised in artcraftpaths.h
// (Windows .exe/LOCALAPPDATA/Program Files, macOS .app bundles incl.
// ~/Applications, POSIX ~/.local/bin). Only existing files count; the
// QStandardPaths fallback covers PATH/PATHEXT on the real host.
struct ArtCraftInstall { ArtCraftApp app; QString cliPath, guiPath; bool installed() const { return !cliPath.isEmpty() || !guiPath.isEmpty(); } };
inline bool artCraftIsExecutableFile(const QString &path) {
    const QFileInfo fi(path);
    return fi.isFile() && fi.isExecutable();
}
inline QString artCraftExecutableIn(const QString &dir, const QString &name) {
    for (const QString &candidate : {QString(dir + QLatin1Char('/') + name),
                                     QString(dir + QLatin1Char('/') + name + QStringLiteral(".exe"))}) {
        if (artCraftIsExecutableFile(candidate))
            return QFileInfo(candidate).absoluteFilePath();
    }
    return {};
}
inline QStringList artCraftCliFileNames(const ArtCraftApp &app) {
    QStringList names{app.cli};
#if defined(Q_OS_WIN)
    names << app.cli + QStringLiteral(".exe");
#endif
    return names;
}
inline QString artCraftCliInDir(const ArtCraftApp &app, const QString &dir) {
    for (const QString &name : artCraftCliFileNames(app)) {
        const QString p = QDir(dir).filePath(name);
        if (artCraftIsExecutableFile(p)) return QFileInfo(p).absoluteFilePath();
    }
    return {};
}
// A11: PATH lookup that only honors absolute PATH entries. A relative
// entry ("." or empty, i.e. the current/project directory) would let a
// file dropped in the project folder shadow the real app/CLI -- the
// editor is routinely launched from inside a project tree. The result
// is always an absolute path to an executable regular file.
inline QString artCraftFindExecutable(const QString &name) {
    if (name.isEmpty() || name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\')))
        return {};
    QStringList dirs;
    for (const QString &d : qEnvironmentVariable("PATH").split(QDir::listSeparator()))
        if (QDir::isAbsolutePath(d)) dirs << d;
    const QString p = QStandardPaths::findExecutable(name, dirs);
    return artCraftIsExecutableFile(p) ? QFileInfo(p).absoluteFilePath() : QString();
}
// A11: environment for ArtCraft child processes. The parent (editor /
// MCP server) environment is inherited minus dynamic-loader and
// plugin-path variables: a hostile or stray LD_PRELOAD /
// QT_PLUGIN_PATH / PYTHONPATH / NODE_OPTIONS in the launching
// environment must not inject code into the external app. Everything
// else (HOME, PATH, display, app API keys) is preserved.
inline QProcessEnvironment artCraftChildEnvironment() {
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    const QStringList keys = env.keys();
    for (const QString &k : keys) {
        if (k.startsWith(QStringLiteral("LD_")) || k.startsWith(QStringLiteral("DYLD_"))
            || k.startsWith(QStringLiteral("_RLD"))
            || k == QStringLiteral("QT_PLUGIN_PATH")
            || k == QStringLiteral("QT_QPA_PLATFORM_PLUGIN_PATH")
            || k == QStringLiteral("QML2_IMPORT_PATH") || k == QStringLiteral("QML_IMPORT_PATH")
            || k == QStringLiteral("PYTHONPATH") || k == QStringLiteral("PYTHONHOME")
            || k == QStringLiteral("NODE_OPTIONS") || k == QStringLiteral("RUBYLIB")
            || k == QStringLiteral("PERL5LIB") || k == QStringLiteral("GCONV_PATH")
            || k == QStringLiteral("LOCPATH") || k == QStringLiteral("NLSPATH"))
            env.remove(k);
    }
    return env;
}
inline QString findArtCraftCli(const ArtCraftApp &app) {
    // $ART_CRAFT_CLI is global, so it can only name one app's binary or a
    // directory holding every <app>-cli. Accepting any existing path for
    // every app marked all 20 installed with the same wrong binary.
    const QString env = qEnvironmentVariable("ART_CRAFT_CLI").trimmed();
    if (!env.isEmpty()) {
        const QFileInfo fi(env);
        if (fi.isDir()) {
            const QString p = artCraftCliInDir(app, fi.absoluteFilePath());
            if (!p.isEmpty()) return p;
        } else if (artCraftCliFileNames(app).contains(fi.fileName()) &&
                   artCraftIsExecutableFile(env)) {
            return fi.absoluteFilePath();
        }
        // Wrong app / missing / not executable: fall through to the
        // regular search instead of returning a path that cannot run.
    }
    for (const QString &d : artCraftCliSearchDirs(QDir::homePath())) {
        const QString p = artCraftCliInDir(app, d);
        if (!p.isEmpty()) return p;
    }
    // A23 cross-OS candidates (Windows LOCALAPPDATA/Program Files/.exe,
    // macOS ~/Applications bundles), still executable-file + absolute only.
    for (const QString &c : artCraftCliCandidatePaths(app, artCraftCurrentPlatform(), artCraftPathEnvFromSystem()))
        if (QDir::isAbsolutePath(c) && artCraftIsExecutableFile(c)) return QFileInfo(c).absoluteFilePath();
    return artCraftFindExecutable(app.cli);
}
inline QString findArtCraftGui(const ArtCraftApp &app) {
    if (const QString p = artCraftFindExecutable(app.id); !p.isEmpty()) return p;
    for (const QString &c : artCraftGuiCandidatePaths(app, artCraftCurrentPlatform(), artCraftPathEnvFromSystem()))
        if (QDir::isAbsolutePath(c) && artCraftIsExecutableFile(c)) return QFileInfo(c).absoluteFilePath();
    const QString bundleDir = QStringLiteral("/Applications/") + app.name
        + QStringLiteral(".app/Contents/MacOS");
    for (const QString &name : {app.id, app.name}) {
        if (const QString p = artCraftExecutableIn(bundleDir, name); !p.isEmpty()) return p;
    }
    return {};
}
// The unified gateway (stability area A22, tests in
// tests/artcraft/test_gateway.py). The ArtCraft Launcher ships
// `craft-ai-mcp` beside itself, copies it to ArtCraft/mcp/bin and
// registers that copy with MCP clients as `craft-ai-mcp --stdio`;
// $ARTCRAFT_LAUNCHER_GATEWAY_PATH is the launcher's own override naming
// another gateway (development/tests). Mirror that contract:
//  - env set: it names THE gateway. If it is not an executable regular
//    file the gateway is unavailable -- fail closed, never silently
//    fall back to a different binary found elsewhere (the launcher's
//    locate_gateway() behaves the same way).
//  - env unset: the same search dirs as the app CLIs (~/.local/bin,
//    /usr/local/bin, /opt/homebrew/bin), then PATH. A directory or a
//    non-executable file never counts as installed.
// Returns the executable path, or empty when the gateway is absent.
inline QString findArtCraftGateway() {
    const QString env = qEnvironmentVariable("ARTCRAFT_LAUNCHER_GATEWAY_PATH");
    if (!env.isEmpty()) return artCraftIsExecutableFile(env) ? env : QString();
#ifdef Q_OS_WIN
    const QStringList names{QStringLiteral("craft-ai-mcp.exe"), QStringLiteral("craft-ai-mcp")};
#else
    const QStringList names{QStringLiteral("craft-ai-mcp")};
#endif
    for (const QString &d : artCraftCliSearchDirs(QDir::homePath()))
        for (const QString &n : names) {
            const QString p = d + QLatin1Char('/') + n;
            if (artCraftIsExecutableFile(p)) return p;
        }
    return artCraftFindExecutable(QStringLiteral("craft-ai-mcp")); // A11 absolute PATH only
}
inline QVector<ArtCraftInstall> discoverArtCraft() {
    QVector<ArtCraftInstall> out;
    QSet<QString> seenIds;
    for (const auto &a : artCraftCatalogRef()) {
        if (seenIds.contains(a.id)) continue; // duplicate catalog entry: first wins
        seenIds.insert(a.id);
        out.push_back({a, findArtCraftCli(a), findArtCraftGui(a)});
    }
    return out;
}

// A13: cached discovery for hot paths (proxy bursts; uncached stats every
// search dir + PATH for 20 apps per call). Keyed on $ART_CRAFT_CLI/$PATH/
// $HOME so env changes bust it; install without env change picked up after
// TTL. User-initiated launch keeps discoverArtCraft()/findArtCraftCli().
inline QVector<ArtCraftInstall> discoverArtCraftCached(qint64 ttlMs = 2000) {
    struct Cache { QMutex mutex; QVector<ArtCraftInstall> value; QString signature; QElapsedTimer age; bool valid = false; };
    static Cache cache;
    const QString signature = qEnvironmentVariable("ART_CRAFT_CLI") + QLatin1Char('\n')
        + qEnvironmentVariable("PATH") + QLatin1Char('\n') + QDir::homePath();
    QMutexLocker lock(&cache.mutex);
    if (!cache.valid || cache.signature != signature || cache.age.elapsed() > ttlMs) {
        cache.value = discoverArtCraft(); cache.signature = signature;
        cache.age.restart(); cache.valid = true;
    }
    return cache.value;
}
inline QString findArtCraftCliCached(const QString &appId) {
    for (const auto &i : discoverArtCraftCached()) if (i.app.id == appId) return i.cliPath;
    return {};
}
