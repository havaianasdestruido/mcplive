// Strict executable-interface tests for ArtCraft catalog + discovery (A01).
// No source grepping: every check calls artCraftCatalog(),
// artCraftAppForExtension(), artCraftCliSearchDirs(), findArtCraftCli() or
// discoverArtCraft() with fake HOME / PATH / ART_CRAFT_CLI and fake files.
// Build: g++ -std=c++17 -fPIC -I<repo>/src/artcraft
//          test_catalog_discovery.cpp -o /tmp/t $(pkg-config --cflags --libs Qt6Core)
// Oracle: dev-docs/artcraft/integration.md (20 apps; lookup order
// $ART_CRAFT_CLI, ~/.local/bin, /usr/local/bin, /opt/homebrew/bin, bundle;
// missing app = honest not-installed) + header comments.
#include "artcraftdiscovery.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QSet>
#include <QTemporaryDir>
#include <cstdio>

static int failures = 0, checks = 0;
static void check(bool ok, const QString &what) {
    ++checks;
    printf("%s %s\n", ok ? "PASS" : "FAIL", qPrintable(what));
    if (!ok) ++failures;
}
static bool writeFile(const QString &path, bool executable) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write("#!/bin/sh\nexit 0\n");
    f.close();
    return f.setPermissions(executable ? (QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)
                                       : (QFile::ReadOwner | QFile::WriteOwner));
}
static const ArtCraftApp *byId(const QVector<ArtCraftApp> &cat, const QString &id) {
    for (const auto &a : cat)
        if (a.id == id) return &a;
    return nullptr;
}
static QString extId(const QString &ext) {
    const auto *a = artCraftAppForExtension(ext);
    return a ? a->id : QStringLiteral("(null)");
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);

    // ---- Catalog shape -------------------------------------------------
    const auto cat = artCraftCatalog();
    check(cat.size() == 20, QStringLiteral("catalog has exactly 20 apps, got %1").arg(cat.size()));
    QSet<QString> ids, names, clis;
    const QSet<QString> knownKinds = {"image", "animation", "title", "data",
                                      "video", "audio", "3d", "any"};
    bool shape = true;
    for (const auto &a : cat) {
        ids.insert(a.id); names.insert(a.name); clis.insert(a.cli);
        shape &= !a.id.isEmpty() && !a.name.isEmpty();
        shape &= (a.cli == a.id + QStringLiteral("-cli"));
        shape &= !a.kinds.isEmpty();
        for (const auto &k : a.kinds) shape &= knownKinds.contains(k);
        QSet<QString> seen;
        for (const auto &f : a.formats) {
            shape &= !f.isEmpty() && f == f.toLower() && !f.startsWith('.') && !seen.contains(f);
            seen.insert(f);
        }
        if (a.id != QStringLiteral("craft-anything")) shape &= !a.formats.isEmpty();
    }
    check(ids.size() == cat.size() && names.size() == cat.size() && clis.size() == cat.size(),
          "no duplicate id/name/cli in catalog");
    check(shape, "cli==id+-cli, kinds known/non-empty, formats lowercase/dotless/unique");
    for (const char *must : {"photocraft", "vectorcraft", "filmcraft", "soundcraft",
                             "anicraft", "effectcraft", "pdfcraft", "craft-anything"})
        check(byId(cat, must) != nullptr, QStringLiteral("catalog contains %1").arg(must));

    // ---- Extension routing ---------------------------------------------
    check(extId("png") == "photocraft" && extId("PNG") == "photocraft", "png/PNG -> photocraft");
    check(extId(".png") == "photocraft" && extId(" png ") == "photocraft",
          "'.png' and ' png ' normalize to photocraft");
    check(extId("jpg") == "photocraft" && extId("jpeg") == "photocraft", "jpg/jpeg -> photocraft");
    check(extId("tiff") == "photocraft" && extId("tif") == "photocraft", "tiff/tif -> photocraft");
    check(extId("pdf") == "pdfcraft", "pdf -> pdfcraft (not first catalog match)");
    check(extId("mp4") == "filmcraft" && extId("mov") == "filmcraft" && extId("mkv") == "filmcraft",
          "mp4/mov/mkv -> filmcraft");
    check(extId("svg") == "vectorcraft" && extId("docx") == "wordcraft" &&
              extId("pptx") == "deckcraft" && extId("xlsx") == "gridcraft" &&
              extId("wav") == "soundcraft" && extId("json") == "anicraft",
          "uncontested extensions route to their app");
    check(extId("xyz123") == "craft-anything", "unknown extension -> craft-anything (kind=any)");
    check(extId("") == "(null)" && extId(".") == "(null)", "empty extension -> null");
    // Every app that declares formats must be reachable by at least one of
    // them, or be a deliberate specialist shadowed only on shared formats.
    for (const auto &a : cat) {
        if (a.formats.isEmpty()) continue;
        bool reachable = false;
        for (const auto &f : a.formats) reachable |= (extId(f) == a.id);
        printf("INFO reachable-by-extension %s=%d\n", qPrintable(a.id), int(reachable));
    }

    // ---- Search dirs -----------------------------------------------------
    check(artCraftCliSearchDirs("/home/x") ==
              QStringList{"/home/x/.local/bin", "/usr/local/bin", "/opt/homebrew/bin"},
          "search dirs order for normal home");
    check(!artCraftCliSearchDirs("").contains("/.local/bin"),
          "empty home does not yield /.local/bin");
    check(artCraftCliSearchDirs("/home/x/").first() == "/home/x/.local/bin",
          "trailing slash home has no double slash");
    check(artCraftCliSearchDirs("/pasta com espaço/ünïcode").first() ==
              "/pasta com espaço/ünïcode/.local/bin",
          "space/unicode home preserved");

    // ---- Discovery with fake HOME/PATH/env ------------------------------
    QTemporaryDir tmp(QDir::tempPath() + "/a01 fake ünïcode-XXXXXX");
    check(tmp.isValid(), "temp root with space+unicode created");
    const QString home = tmp.path() + "/home";
    const QString pathBin = tmp.path() + "/path bin";
    const QString envBin = tmp.path() + "/env bin";
    QDir().mkpath(home + "/.local/bin");
    QDir().mkpath(pathBin);
    QDir().mkpath(envBin);
    qputenv("HOME", home.toUtf8());
    qputenv("PATH", pathBin.toUtf8());
    qunsetenv("ART_CRAFT_CLI");

    auto installedCount = [] {
        int n = 0;
        for (const auto &i : discoverArtCraft()) n += i.installed() ? 1 : 0;
        return n;
    };
    check(discoverArtCraft().size() == 20, "discover returns one entry per catalog app");
    check(installedCount() == 0, "nothing installed -> 0 installed (honest not-installed)");

    const ArtCraftApp *photo = byId(cat, "photocraft");
    const ArtCraftApp *film = byId(cat, "filmcraft");
    const ArtCraftApp *sound = byId(cat, "soundcraft");

    // CLI absent / present-but-not-executable / directory / executable.
    check(findArtCraftCli(*photo).isEmpty(), "absent CLI -> empty");
    writeFile(home + "/.local/bin/photocraft-cli", false);
    check(findArtCraftCli(*photo).isEmpty(), "non-executable file in ~/.local/bin is not a CLI");
    QDir().mkpath(home + "/.local/bin/filmcraft-cli");
    check(findArtCraftCli(*film).isEmpty(), "directory named filmcraft-cli is not a CLI");
    writeFile(home + "/.local/bin/soundcraft-cli", true);
    check(findArtCraftCli(*sound) == home + "/.local/bin/soundcraft-cli",
          "executable in ~/.local/bin (space/unicode HOME) found");

    // Non-executable in ~/.local/bin must not shadow executable on PATH.
    writeFile(pathBin + "/photocraft-cli", true);
    check(findArtCraftCli(*photo) == pathBin + "/photocraft-cli",
          "PATH executable wins over non-executable ~/.local/bin file");

    // Symlinks: dangling rejected, to-executable accepted.
    QFile::link(tmp.path() + "/ghost", home + "/.local/bin/anicraft-cli");
    QFile::link(home + "/.local/bin/soundcraft-cli", home + "/.local/bin/vectorcraft-cli");
    check(findArtCraftCli(*byId(cat, "anicraft")).isEmpty(), "dangling symlink rejected");
    check(findArtCraftCli(*byId(cat, "vectorcraft")) == home + "/.local/bin/vectorcraft-cli",
          "symlink to executable accepted");

    // PATH fallback incl. GUI, duplicate PATH entries, non-exec on PATH.
    writeFile(pathBin + "/gridcraft-cli", true);
    writeFile(pathBin + "/gridcraft", true);
    writeFile(pathBin + "/wordcraft-cli", false);
    qputenv("PATH", (pathBin + ":" + pathBin).toUtf8());
    bool gridOk = false, wordInstalled = true;
    for (const auto &i : discoverArtCraft()) {
        if (i.app.id == "gridcraft")
            gridOk = i.installed() && i.cliPath == pathBin + "/gridcraft-cli" &&
                     i.guiPath == pathBin + "/gridcraft";
        if (i.app.id == "wordcraft") wordInstalled = i.installed();
    }
    check(gridOk, "PATH cli+gui discovered (space/unicode PATH, duplicate entries)");
    check(!wordInstalled, "non-executable on PATH does not count as installed");
    qputenv("PATH", pathBin.toUtf8());

    // $ART_CRAFT_CLI pointing at one app's binary must not install all 20.
    writeFile(envBin + "/deckcraft-cli", true);
    qputenv("ART_CRAFT_CLI", (envBin + "/deckcraft-cli").toUtf8());
    check(findArtCraftCli(*byId(cat, "deckcraft")) == envBin + "/deckcraft-cli",
          "env binary used for its own app");
    check(findArtCraftCli(*photo) == pathBin + "/photocraft-cli",
          "env binary of another app not returned for photocraft");
    QSet<QString> cliPaths;
    bool dupCli = false;
    for (const auto &i : discoverArtCraft()) {
        if (!i.cliPath.isEmpty() && cliPaths.contains(i.cliPath)) dupCli = true;
        cliPaths.insert(i.cliPath);
    }
    check(!dupCli, "no cliPath shared by two different apps");

    // $ART_CRAFT_CLI as a directory containing the CLIs.
    writeFile(envBin + "/notecraft-cli", true);
    qputenv("ART_CRAFT_CLI", envBin.toUtf8());
    check(findArtCraftCli(*byId(cat, "notecraft")) == envBin + "/notecraft-cli",
          "env directory joined with <app>-cli");
    check(findArtCraftCli(*film).isEmpty(), "env directory without the CLI -> empty, not the dir");

    // Env: nonexistent falls through; non-executable rejected; padded
    // whitespace trimmed; relative path absolutized.
    qputenv("ART_CRAFT_CLI", (tmp.path() + "/ghost-cli").toUtf8());
    check(findArtCraftCli(*sound) == home + "/.local/bin/soundcraft-cli",
          "nonexistent env falls through to search dirs");
    writeFile(envBin + "/mailcraft-cli", false);
    qputenv("ART_CRAFT_CLI", (envBin + "/mailcraft-cli").toUtf8());
    check(findArtCraftCli(*byId(cat, "mailcraft")).isEmpty(),
          "non-executable env binary rejected");
    writeFile(envBin + "/solidcraft-cli", true);
    qputenv("ART_CRAFT_CLI", ("  " + envBin + "/solidcraft-cli  ").toUtf8());
    check(findArtCraftCli(*byId(cat, "solidcraft")) == envBin + "/solidcraft-cli",
          "whitespace-padded env trimmed");
    const QString cwd = QDir::currentPath();
    QDir::setCurrent(envBin);
    qputenv("ART_CRAFT_CLI", "solidcraft-cli");
    check(findArtCraftCli(*byId(cat, "solidcraft")) == envBin + "/solidcraft-cli",
          "relative env path absolutized");
    QDir::setCurrent(cwd);
    qunsetenv("ART_CRAFT_CLI");

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
