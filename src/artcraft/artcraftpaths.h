// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#pragma once
#include "artcraftcatalog.h"
#include <QFileInfo>
#include <QMap>
#include <functional>
// Cross-OS ArtCraft path rules (A23). Pure string logic, parameterised by
// platform + environment, so Windows/macOS behaviour is testable on any host
// with a fake existence predicate. IMPORTANT: candidate directories below are
// *probed* locations (only used when the file exists there); this header does
// not assert where the real ArtCraft installer puts files on Windows/macOS,
// and simulated tests do not prove a real Windows/macOS install works.
// QFileInfo/QDir cannot parse simulated Windows paths on a POSIX host
// (backslash and "C:" are ordinary filename characters there), which is why
// separator/drive/UNC handling is implemented as strings, not via QFileInfo.
enum class ArtCraftPlatform { Linux, Windows, MacOS };
struct ArtCraftPathEnv {
    QString home;            // POSIX $HOME / Windows %USERPROFILE%
    QString localAppData;    // Windows %LOCALAPPDATA% (per-user installs)
    QString appData;         // Windows %APPDATA% (roaming; NOT probed for binaries)
    QString programFiles;    // Windows %ProgramFiles%
    QString programFilesX86; // Windows %ProgramFiles(x86)%
    QStringList pathDirs;    // already split (see artCraftSplitPathList)
    QString cliOverride;     // $ART_CRAFT_CLI
};
using ArtCraftExistsFn = std::function<bool(const QString &)>;

inline ArtCraftPlatform artCraftCurrentPlatform() {
#if defined(Q_OS_WIN)
    return ArtCraftPlatform::Windows;
#elif defined(Q_OS_MACOS)
    return ArtCraftPlatform::MacOS;
#else
    return ArtCraftPlatform::Linux;
#endif
}
inline bool artCraftIsWindows(ArtCraftPlatform p) { return p == ArtCraftPlatform::Windows; }
inline QChar artCraftSeparator(ArtCraftPlatform p) { return artCraftIsWindows(p) ? QChar('\\') : QChar('/'); }

// Absolute = POSIX "/x", Windows "C:\x" / "C:/x" / UNC "\\server\share\x".
// Deliberately NOT absolute: "C:foo" (drive-relative: depends on that drive's
// cwd), "\foo" and "/foo" on Windows (rooted on the *current* drive).
inline bool artCraftIsAbsolutePath(ArtCraftPlatform p, const QString &path) {
    const QString s = path.trimmed();
    if (!artCraftIsWindows(p)) return s.startsWith('/');
    if (s.size() >= 3 && s[0].isLetter() && s[1] == ':' && (s[2] == '\\' || s[2] == '/')) return true;
    const QString norm = QString(s).replace('/', '\\');
    if (norm.startsWith(QStringLiteral("\\\\"))) { // UNC needs server + share
        const QStringList parts = norm.mid(2).split('\\', Qt::SkipEmptyParts);
        return parts.size() >= 2;
    }
    return false;
}
// Lexical clean: native separators, collapse repeats (UNC prefix preserved),
// drop ".", resolve ".." without escaping the root/drive/UNC share, strip a
// trailing separator (except at a root). No filesystem access, no symlink or
// case resolution.
inline QString artCraftCleanPath(ArtCraftPlatform p, const QString &path) {
    QString s = path.trimmed();
    if (s.isEmpty()) return s;
    const QChar sep = artCraftSeparator(p);
    if (artCraftIsWindows(p)) s.replace('/', '\\'); // POSIX: backslash is a filename char, keep it
    QString prefix;
    QString rest = s;
    if (artCraftIsWindows(p) && s.startsWith(QStringLiteral("\\\\"))) {
        const QStringList parts = s.mid(2).split('\\', Qt::SkipEmptyParts);
        if (parts.size() >= 2) { prefix = QStringLiteral("\\\\") + parts[0] + '\\' + parts[1]; rest = parts.mid(2).join('\\'); }
    } else if (artCraftIsWindows(p) && s.size() >= 2 && s[0].isLetter() && s[1] == ':') {
        prefix = s.left(2); rest = s.mid(2);
        if (rest.startsWith('\\')) { prefix += '\\'; rest = rest.mid(1); }
    } else if (!artCraftIsWindows(p) && s.startsWith('/')) {
        prefix = QStringLiteral("/"); rest = s.mid(1);
    }
    QStringList out;
    for (const QString &part : rest.split(sep, Qt::SkipEmptyParts)) {
        if (part == QStringLiteral(".")) continue;
        if (part == QStringLiteral("..")) {
            if (!out.isEmpty() && out.last() != QStringLiteral("..")) out.removeLast();
            else if (prefix.isEmpty()) out.push_back(part); // relative: keep leading ..
            continue; // absolute: never escape root/drive/share
        }
        out.push_back(part);
    }
    QString joined = out.join(sep);
    if (prefix.isEmpty()) return joined.isEmpty() ? QStringLiteral(".") : joined;
    if (joined.isEmpty()) return prefix;
    return prefix.endsWith(sep) ? QString(prefix + joined) : QString(prefix + sep + joined);
}
inline QString artCraftJoinPath(ArtCraftPlatform p, const QString &base, const QStringList &parts) {
    QStringList all{base};
    all += parts;
    return artCraftCleanPath(p, all.join(artCraftSeparator(p)));
}
inline QString artCraftBaseName(ArtCraftPlatform p, const QString &path) {
    const QString clean = artCraftCleanPath(p, path);
    const int i = clean.lastIndexOf(artCraftSeparator(p));
    return i < 0 ? clean : clean.mid(i + 1);
}
// Equality for de-duplication / fake-FS matching. Windows and default-APFS
// macOS are case-insensitive; Linux is not. (A case-sensitive APFS volume can
// hold two names differing only by case; this helper must not be used to
// decide deletions.)
inline bool artCraftPathEquals(ArtCraftPlatform p, const QString &a, const QString &b) {
    const QString ca = artCraftCleanPath(p, a), cb = artCraftCleanPath(p, b);
    return p == ArtCraftPlatform::Linux ? ca == cb
                                        : ca.compare(cb, Qt::CaseInsensitive) == 0;
}
inline QString artCraftToNativeSeparators(ArtCraftPlatform p, const QString &path) {
    return artCraftCleanPath(p, path);
}
inline QString artCraftFromNativeSeparators(ArtCraftPlatform p, const QString &path) {
    QString s = artCraftCleanPath(p, path);
    if (artCraftIsWindows(p)) s.replace('\\', '/');
    return s;
}
// %VAR% on Windows (case-insensitive names, unknown left intact, matching
// ExpandEnvironmentStrings), $VAR/${VAR} on POSIX.
inline QString artCraftExpandEnv(ArtCraftPlatform p, const QString &value,
                                 const QMap<QString, QString> &vars) {
    QString out = value;
    if (artCraftIsWindows(p)) {
        for (auto it = vars.cbegin(); it != vars.cend(); ++it)
            out.replace('%' + it.key() + '%', it.value(), Qt::CaseInsensitive);
        return out;
    }
    for (auto it = vars.cbegin(); it != vars.cend(); ++it) {
        out.replace(QStringLiteral("${") + it.key() + '}', it.value());
        out.replace('$' + it.key(), it.value());
    }
    return out;
}
// PATH list: ';' on Windows (so the ':' in "C:\..." never splits an entry),
// ':' on POSIX. Entries are trimmed, unquoted (Windows), env-expanded, and
// empty entries dropped (an empty POSIX entry would mean "cwd": never probe).
inline QStringList artCraftSplitPathList(ArtCraftPlatform p, const QString &value,
                                         const QMap<QString, QString> &vars = {}) {
    QStringList out;
    for (QString entry : value.split(artCraftIsWindows(p) ? ';' : ':', Qt::SkipEmptyParts)) {
        entry = artCraftExpandEnv(p, entry.trimmed(), vars).trimmed();
        if (entry.size() >= 2 && entry.startsWith('"') && entry.endsWith('"'))
            entry = entry.mid(1, entry.size() - 2).trimmed();
        if (!entry.isEmpty()) out.push_back(artCraftCleanPath(p, entry));
    }
    return out;
}
inline QStringList artCraftCliExecutableNames(const ArtCraftApp &app, ArtCraftPlatform p) {
    // .exe first on Windows; the extensionless name is kept as a fallback for
    // shims. .bat/.cmd are NOT probed: QProcess cannot launch them directly.
    return artCraftIsWindows(p) ? QStringList{app.cli + ".exe", app.cli} : QStringList{app.cli};
}
inline QStringList artCraftGuiExecutableNames(const ArtCraftApp &app, ArtCraftPlatform p) {
    if (artCraftIsWindows(p)) return {app.name + ".exe", app.id + ".exe"};
    if (p == ArtCraftPlatform::MacOS) return {app.name, app.id}; // inside Contents/MacOS
    return {app.id};
}
inline QString artCraftMacBundlePath(const QString &applicationsDir, const ArtCraftApp &app) {
    return artCraftJoinPath(ArtCraftPlatform::MacOS, applicationsDir, {app.name + ".app"});
}
// "/Applications/PhotoCraft.app/Contents/MacOS/PhotoCraft" -> ".../PhotoCraft.app"
inline QString artCraftMacBundleForExecutable(const QString &path) {
    const QString clean = artCraftCleanPath(ArtCraftPlatform::MacOS, path);
    const QString marker = QStringLiteral(".app/Contents/MacOS/");
    const int i = clean.indexOf(marker);
    return i < 0 ? QString() : clean.left(i + 4);
}
inline void artCraftAppendUnique(ArtCraftPlatform p, QStringList &list, const QString &path) {
    if (path.trimmed().isEmpty()) return;
    const QString clean = artCraftCleanPath(p, path);
    for (const QString &e : list) if (artCraftPathEquals(p, e, clean)) return;
    list.push_back(clean);
}
// Ordered directories probed for the CLI helper. POSIX order preserves the
// Phase-25 documented order (~/.local/bin, /usr/local/bin, /opt/homebrew/bin,
// then the .app bundle); ~/Applications is added before /Applications.
inline QStringList artCraftCliCandidateDirs(const ArtCraftApp &app, ArtCraftPlatform p,
                                            const ArtCraftPathEnv &env) {
    QStringList dirs;
    auto add = [&](const QString &d) { artCraftAppendUnique(p, dirs, d); };
    if (artCraftIsWindows(p)) {
        QString local = env.localAppData.trimmed();
        if (local.isEmpty() && !env.home.trimmed().isEmpty())
            local = artCraftJoinPath(p, env.home, {"AppData", "Local"});
        if (!local.isEmpty()) {
            add(artCraftJoinPath(p, local, {"Programs", "ArtCraft"}));
            add(artCraftJoinPath(p, local, {"ArtCraft"}));
            add(artCraftJoinPath(p, local, {"Programs", app.name}));
            add(artCraftJoinPath(p, local, {app.name}));
        }
        for (const QString &pf : {env.programFiles, env.programFilesX86}) {
            if (pf.trimmed().isEmpty()) continue;
            add(artCraftJoinPath(p, pf, {"ArtCraft"}));
            add(artCraftJoinPath(p, pf, {app.name}));
        }
        if (!env.home.trimmed().isEmpty()) {
            add(artCraftJoinPath(p, env.home, {"scoop", "shims"}));
            add(artCraftJoinPath(p, env.home, {".local", "bin"}));
        }
    } else {
        if (!env.home.trimmed().isEmpty()) add(artCraftJoinPath(p, env.home, {".local", "bin"}));
        add(QStringLiteral("/usr/local/bin"));
        add(QStringLiteral("/opt/homebrew/bin"));
        if (p == ArtCraftPlatform::MacOS) {
            if (!env.home.trimmed().isEmpty())
                add(artCraftJoinPath(p, env.home, {"Applications", app.name + ".app", "Contents", "MacOS"}));
            add(artCraftJoinPath(p, QStringLiteral("/Applications"), {app.name + ".app", "Contents", "MacOS"}));
        }
    }
    for (const QString &d : env.pathDirs) add(d);
    return dirs;
}
// Full CLI candidate paths. $ART_CRAFT_CLI wins when absolute: a file whose
// basename is this app's CLI (with .exe on Windows), or a directory probed
// for it. Relative / drive-relative overrides are ignored, never resolved
// against an unknown cwd.
inline QStringList artCraftCliCandidatePaths(const ArtCraftApp &app, ArtCraftPlatform p,
                                             const ArtCraftPathEnv &env) {
    QStringList out;
    const QString overridePath = env.cliOverride.trimmed();
    if (!overridePath.isEmpty() && artCraftIsAbsolutePath(p, overridePath)) {
        const QString base = artCraftBaseName(p, overridePath);
        bool isThisCli = false;
        for (const QString &n : artCraftCliExecutableNames(app, p))
            if (base.compare(n, artCraftIsWindows(p) ? Qt::CaseInsensitive : Qt::CaseSensitive) == 0) isThisCli = true;
        if (isThisCli) artCraftAppendUnique(p, out, overridePath);
        else for (const QString &n : artCraftCliExecutableNames(app, p))
            artCraftAppendUnique(p, out, artCraftJoinPath(p, overridePath, {n}));
    }
    for (const QString &d : artCraftCliCandidateDirs(app, p, env))
        for (const QString &n : artCraftCliExecutableNames(app, p))
            artCraftAppendUnique(p, out, artCraftJoinPath(p, d, {n}));
    return out;
}
// Full GUI candidate paths. On macOS this is the binary inside the bundle
// (the .app directory itself is not directly launchable by QProcess).
inline QStringList artCraftGuiCandidatePaths(const ArtCraftApp &app, ArtCraftPlatform p,
                                             const ArtCraftPathEnv &env) {
    QStringList out;
    if (p == ArtCraftPlatform::MacOS) {
        QStringList appsDirs;
        if (!env.home.trimmed().isEmpty()) appsDirs.push_back(artCraftJoinPath(p, env.home, {"Applications"}));
        appsDirs.push_back(QStringLiteral("/Applications"));
        for (const QString &a : appsDirs)
            for (const QString &n : artCraftGuiExecutableNames(app, p))
                artCraftAppendUnique(p, out, artCraftJoinPath(p, artCraftMacBundlePath(a, app), {"Contents", "MacOS", n}));
    }
    for (const QString &d : artCraftCliCandidateDirs(app, p, env))
        for (const QString &n : artCraftGuiExecutableNames(app, p))
            artCraftAppendUnique(p, out, artCraftJoinPath(p, d, {n}));
    return out;
}
inline QString artCraftFindFirstExisting(const QStringList &candidates, const ArtCraftExistsFn &exists) {
    for (const QString &c : candidates) if (exists(c)) return c;
    return {};
}
// Real-filesystem predicate for the host platform only. Simulated foreign
// paths must pass a fake predicate instead.
inline bool artCraftRealFileExists(const QString &path) { return QFileInfo(path).isFile(); }

inline ArtCraftPathEnv artCraftPathEnvFromSystem() {
    const ArtCraftPlatform p = artCraftCurrentPlatform();
    ArtCraftPathEnv env;
    env.home = qEnvironmentVariable(artCraftIsWindows(p) ? "USERPROFILE" : "HOME");
    env.localAppData = qEnvironmentVariable("LOCALAPPDATA");
    env.appData = qEnvironmentVariable("APPDATA");
    env.programFiles = qEnvironmentVariable("ProgramFiles");
    env.programFilesX86 = qEnvironmentVariable("ProgramFiles(x86)");
    QMap<QString, QString> vars{{"HOME", env.home}, {"USERPROFILE", env.home},
        {"LOCALAPPDATA", env.localAppData}, {"APPDATA", env.appData},
        {"ProgramFiles", env.programFiles}, {"ProgramFiles(x86)", env.programFilesX86}};
    env.pathDirs = artCraftSplitPathList(p, qEnvironmentVariable("PATH"), vars);
    env.cliOverride = qEnvironmentVariable("ART_CRAFT_CLI");
    return env;
}
