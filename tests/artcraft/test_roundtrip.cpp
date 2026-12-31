// A04 round-trip stability tests (Phase 28). Executable behavior tests for
// src/artcraft/artcraftroundtrip.h: version collision, corrupted history,
// original untouched, unknown kind, unicode/space names, simulated disk full.
// Usage: test_roundtrip [diskfull-copy <mountdir> <edited-outside>]
//        test_roundtrip [diskfull-history <mountdir> <edited-outside>]
#include "artcraftroundtrip.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <cstdio>
#include <sys/wait.h>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const QString &name, const QString &detail = {}) {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", qPrintable(name),
                detail.isEmpty() ? "" : " :: ", qPrintable(detail));
    ok ? ++g_pass : ++g_fail;
}
static bool writeFile(const QString &p, const QByteArray &data) {
    QFile f(p);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}
static QByteArray readFile(const QString &p) {
    QFile f(p);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("\x01missing");
}
static QJsonArray historyOf(const QString &orig) {
    return QJsonDocument::fromJson(readFile(orig + ".artcraft-history.json")).array();
}
static QString sub(QTemporaryDir &td, const QString &name) {
    const QString d = td.filePath(name);
    QDir().mkpath(d);
    return d + QLatin1Char('/');
}

static int diskfullCopy(const QString &dir, const QString &edited) {
    const QString orig = dir + "/clip.png";
    writeFile(orig, "ORIGINAL");
    const QString dest = importArtCraftReturn(orig, edited, "photocraft");
    check(dest.isEmpty(), "diskfull-copy: import fails (empty), no false success", dest);
    check(!QFileInfo::exists(dir + "/clip.v2.png"), "diskfull-copy: no partial version left");
    check(readFile(orig) == "ORIGINAL", "diskfull-copy: original intact");
    check(!QFileInfo::exists(orig + ".artcraft-history.json"), "diskfull-copy: no history created");
    std::printf("RESULT pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
static int diskfullHistory(const QString &dir, const QString &edited) {
    // Caller prepared: clip.png, big valid history, filler leaving little space.
    const QString orig = dir + "/clip.png";
    const QByteArray histBefore = readFile(orig + ".artcraft-history.json");
    const QString dest = importArtCraftReturn(orig, edited, "photocraft");
    check(dest.isEmpty(), "diskfull-history: import fails (empty), no false success", dest);
    check(!QFileInfo::exists(dir + "/clip.v2.png"), "diskfull-history: version rolled back");
    check(readFile(orig + ".artcraft-history.json") == histBefore,
          "diskfull-history: prior history byte-identical (not truncated)");
    check(readFile(orig) == "ORIGINAL", "diskfull-history: original intact");
    std::printf("RESULT pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    if (args.size() == 4 && args[1] == "diskfull-copy") return diskfullCopy(args[2], args[3]);
    if (args.size() == 4 && args[1] == "diskfull-history") return diskfullHistory(args[2], args[3]);

    // ---- kind routing / unknown kind ----
    check(artCraftAppForKind("image", "png") == "photocraft", "kind image/png");
    check(artCraftAppForKind("image", "svg") == "vectorcraft", "kind svg wins over image");
    check(artCraftAppForKind("image", "SVG") == "vectorcraft", "kind ext case-insensitive (SVG)");
    check(artCraftAppForKind("Image", "mp4") == "photocraft", "kind case-insensitive (Image, ext would give effectcraft)");
    check(artCraftAppForKind(" image ", "mp4") == "photocraft", "kind trimmed (ext would give effectcraft)");
    check(artCraftAppForKind("video", "mp4") == "effectcraft", "kind video/mp4");
    check(artCraftAppForKind("animation", "json") == "anicraft", "kind animation/json");
    check(artCraftAppForKind("audio", "wav") == "soundcraft", "kind audio/wav");
    check(artCraftAppForKind("title", "docx") == "wordcraft", "kind title/docx via ext");
    check(artCraftAppForKind("hologram", "xyz") == "craft-anything", "kind unknown+ext unknown -> A01 fallback");
    check(artCraftAppForKind("", "").isEmpty(), "kind empty -> empty");
    check(artCraftAppForKind("hologram", "png") == "photocraft", "kind unknown falls back to ext");

    QTemporaryDir td;
    if (!td.isValid()) { std::printf("FAIL tempdir\n"); return 1; }

    // ---- basic v2/v3, original untouched (bytes + mtime) ----
    {
        const QString d = sub(td, "basic"), orig = d + "clip.png", ed = d + "edited.png";
        writeFile(orig, "ORIGINAL");
        const QDateTime old = QDateTime::fromString("2020-01-02T03:04:05", Qt::ISODate);
        { QFile f(orig); f.open(QIODevice::ReadWrite); f.setFileTime(old, QFileDevice::FileModificationTime); }
        writeFile(ed, "EDITED1");
        const QString v2 = importArtCraftReturn(orig, ed, "photocraft");
        check(v2 == d + "clip.v2.png", "basic dest is clip.v2.png", v2);
        check(readFile(v2) == "EDITED1", "basic v2 content = edited");
        check(readFile(orig) == "ORIGINAL", "basic original bytes untouched");
        check(QFileInfo(orig).lastModified() == old, "basic original mtime untouched");
        writeFile(ed, "EDITED2");
        const QString v3 = importArtCraftReturn(orig, ed, "photocraft");
        check(v3 == d + "clip.v3.png" && readFile(v3) == "EDITED2", "basic second import v3", v3);
        const QJsonArray h = historyOf(orig);
        check(h.size() == 2 && h[0].toObject()["version"] == v2 && h[1].toObject()["app"] == "photocraft",
              "basic history has 2 entries in order");
    }
    // ---- collision: pre-existing v2 sentinel ----
    {
        const QString d = sub(td, "collision"), orig = d + "clip.png", ed = d + "e.png";
        writeFile(orig, "ORIGINAL"); writeFile(d + "clip.v2.png", "SENTINEL"); writeFile(ed, "NEW");
        const QString dest = importArtCraftReturn(orig, ed, "photocraft");
        check(dest == d + "clip.v3.png", "collision skips existing v2", dest);
        check(readFile(d + "clip.v2.png") == "SENTINEL", "collision sentinel v2 untouched");
    }
    // ---- gap: v3 exists, v2 missing -> must not reuse v2 ----
    {
        const QString d = sub(td, "gap"), orig = d + "clip.png", ed = d + "e.png";
        writeFile(orig, "ORIGINAL"); writeFile(d + "clip.v3.png", "OLDV3"); writeFile(ed, "NEW");
        const QString dest = importArtCraftReturn(orig, ed, "photocraft");
        check(dest == d + "clip.v4.png", "gap does not reuse v2 (monotonic)", dest);
    }
    // ---- original already versioned ----
    {
        const QString d = sub(td, "versioned"), orig = d + "clip.v2.png", ed = d + "e.png";
        writeFile(orig, "ORIGINAL"); writeFile(ed, "NEW");
        const QString dest = importArtCraftReturn(orig, ed, "photocraft");
        check(dest == d + "clip.v3.png", "clip.v2.png -> clip.v3.png (no .v2.v2)", dest);
        writeFile(ed, "NEW2");
        const QString dest2 = importArtCraftReturn(orig, ed, "photocraft");
        check(dest2 == d + "clip.v4.png", "clip.v2.png again -> clip.v4.png", dest2);
    }
    // ---- deleted version not reused (history remembers) ----
    {
        const QString d = sub(td, "deleted"), orig = d + "clip.png", ed = d + "e.png";
        writeFile(orig, "ORIGINAL"); writeFile(ed, "ONE");
        const QString v2 = importArtCraftReturn(orig, ed, "photocraft");
        QFile::remove(v2);
        writeFile(ed, "TWO");
        const QString dest = importArtCraftReturn(orig, ed, "photocraft");
        check(dest == d + "clip.v3.png", "deleted v2 not reused (history consulted)", dest);
    }
    // ---- no extension / multi-dot ----
    {
        const QString d = sub(td, "noext"), orig = d + "clip", ed = d + "e";
        writeFile(orig, "ORIGINAL"); writeFile(ed, "NEW");
        const QString dest = importArtCraftReturn(orig, ed, "photocraft");
        check(dest == d + "clip.v2", "no extension -> clip.v2 (no trailing dot)", dest);
        const QString d2 = sub(td, "multidot"), orig2 = d2 + "a.b.c.png", ed2 = d2 + "e.png";
        writeFile(orig2, "ORIGINAL"); writeFile(ed2, "NEW");
        check(importArtCraftReturn(orig2, ed2, "photocraft") == d2 + "a.b.c.v2.png", "multi-dot name");
    }
    // ---- glob metacharacters in name + existing version ----
    {
        const QString d = sub(td, "brackets"), orig = d + "clip [final] *.png", ed = d + "e.png";
        writeFile(orig, "ORIGINAL"); writeFile(d + "clip [final] *.v2.png", "SENTINEL"); writeFile(ed, "NEW");
        const QString dest = importArtCraftReturn(orig, ed, "photocraft");
        check(dest == d + "clip [final] *.v3.png", "bracket/star name skips existing v2", dest);
        check(readFile(d + "clip [final] *.v2.png") == "SENTINEL", "bracket/star sentinel untouched");
    }
    // ---- unicode + spaces ----
    {
        const QString d = sub(td, "unicode");
        const QString orig = d + QString::fromUtf8("meu clipe 🎬 ção final.png");
        const QString ed = d + QString::fromUtf8("editado 🎬.png");
        writeFile(orig, "ORIGINAL"); writeFile(ed, "NEW");
        const QString dest = importArtCraftReturn(orig, ed, "photocraft");
        check(dest == d + QString::fromUtf8("meu clipe 🎬 ção final.v2.png"), "unicode/space dest", dest);
        check(readFile(dest) == "NEW" && readFile(orig) == "ORIGINAL", "unicode/space contents");
        const QJsonArray h = historyOf(orig);
        check(h.size() == 1 && h[0].toObject()["version"] == dest, "unicode/space history round-trips");
    }
    // ---- corrupted history: quarantined, never silently destroyed ----
    for (const QByteArray &bad : {QByteArray("{not json!!"), QByteArray("{\"a\":1}"), QByteArray("[1,2")}) {
        const QString d = sub(td, "corrupt" + QString::number(bad.size()) + QString::number(qHash(bad) % 997));
        const QString orig = d + "clip.png", ed = d + "e.png";
        writeFile(orig, "ORIGINAL"); writeFile(ed, "NEW");
        writeFile(orig + ".artcraft-history.json", bad);
        const QString dest = importArtCraftReturn(orig, ed, "photocraft");
        check(dest == d + "clip.v2.png", "corrupt history: import still succeeds", dest);
        bool quarantined = false;
        for (const QString &f : QDir(d).entryList(QDir::Files))
            if (f.contains("corrupt") && readFile(d + f) == bad) quarantined = true;
        check(quarantined, "corrupt history: original bytes quarantined aside", QString::fromUtf8(bad));
        check(historyOf(orig).size() == 1, "corrupt history: new history valid, 1 entry");
    }
    // ---- valid history preserved ----
    {
        const QString d = sub(td, "histkeep"), orig = d + "clip.png", ed = d + "e.png";
        writeFile(orig, "ORIGINAL"); writeFile(ed, "NEW");
        writeFile(orig + ".artcraft-history.json",
                  "[{\"version\":\"/old/clip.v7.png\",\"app\":\"photocraft\",\"at\":\"2020-01-01T00:00:00Z\"}]");
        const QString dest = importArtCraftReturn(orig, ed, "photocraft");
        const QJsonArray h = historyOf(orig);
        check(h.size() == 2 && h[0].toObject()["version"] == "/old/clip.v7.png",
              "valid history entry preserved + appended");
        check(dest == d + "clip.v8.png", "history v7 -> next is v8 even if file gone", dest);
    }
    // ---- history path is a directory: fail, roll back ----
    {
        const QString d = sub(td, "histdir"), orig = d + "clip.png", ed = d + "e.png";
        writeFile(orig, "ORIGINAL"); writeFile(ed, "NEW");
        QDir().mkpath(orig + ".artcraft-history.json");
        const QString dest = importArtCraftReturn(orig, ed, "photocraft");
        check(dest.isEmpty(), "history is directory -> import fails, no false success", dest);
        check(!QFileInfo::exists(d + "clip.v2.png"), "history is directory -> version rolled back");
        check(readFile(orig) == "ORIGINAL", "history is directory -> original intact");
    }
    // ---- missing edited / missing original ----
    {
        const QString d = sub(td, "missing"), orig = d + "clip.png";
        writeFile(orig, "ORIGINAL");
        check(importArtCraftReturn(orig, d + "nope.png", "photocraft").isEmpty(), "missing edited -> empty");
        check(!QFileInfo::exists(d + "clip.v2.png") &&
              !QFileInfo::exists(orig + ".artcraft-history.json"), "missing edited -> nothing created");
        const QString ghost = d + "ghost.png", ed = d + "e.png";
        writeFile(ed, "NEW");
        check(importArtCraftReturn(ghost, ed, "photocraft").isEmpty(), "missing original -> empty");
        check(!QFileInfo::exists(d + "ghost.v2.png") &&
              !QFileInfo::exists(ghost + ".artcraft-history.json"), "missing original -> nothing created");
    }
    // ---- edited == original (app saved in place) ----
    {
        const QString d = sub(td, "inplace"), orig = d + "clip.png";
        writeFile(orig, "SAVED-IN-PLACE");
        const QString dest = importArtCraftReturn(orig, orig, "photocraft");
        check(dest == d + "clip.v2.png" && readFile(dest) == "SAVED-IN-PLACE" &&
              readFile(orig) == "SAVED-IN-PLACE", "edited==original copies to v2, original intact", dest);
    }
    // ---- concurrency: 8 parallel imports, distinct versions, full history ----
    {
        const QString d = sub(td, "concurrent"), orig = d + "clip.png";
        writeFile(orig, "ORIGINAL");
        constexpr int N = 8;
        for (int i = 0; i < N; ++i) writeFile(d + "e" + QString::number(i) + ".png",
                                              QByteArray("EDIT") + QByteArray::number(i));
        for (int i = 0; i < N; ++i) {
            if (fork() == 0) {
                const QString dest = importArtCraftReturn(
                    orig, d + "e" + QString::number(i) + ".png", "photocraft");
                writeFile(d + "result" + QString::number(i) + ".txt", dest.toUtf8());
                _exit(dest.isEmpty() ? 1 : 0);
            }
        }
        int okChildren = 0;
        for (int i = 0; i < N; ++i) { int st; wait(&st); if (WIFEXITED(st) && WEXITSTATUS(st) == 0) ++okChildren; }
        QStringList dests;
        for (int i = 0; i < N; ++i) dests << QString::fromUtf8(readFile(d + "result" + QString::number(i) + ".txt"));
        dests.removeDuplicates();
        check(okChildren == N, "concurrent: all 8 imports succeed", QString::number(okChildren));
        check(dests.size() == N && !dests.contains(QString()), "concurrent: 8 distinct versions",
              dests.join(","));
        bool contentsOk = true;
        for (const QString &v : dests) if (!readFile(v).startsWith("EDIT")) contentsOk = false;
        check(contentsOk && readFile(orig) == "ORIGINAL", "concurrent: contents + original intact");
        check(historyOf(orig).size() == N, "concurrent: history has all 8 entries",
              QString::number(historyOf(orig).size()));
    }

    std::printf("RESULT pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
