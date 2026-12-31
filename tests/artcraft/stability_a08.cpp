// Stability harness a08 (Phases 25-26 ArtCraft). Uses ONLY the original
// public API so the same binary source builds against orig/ and fixed headers.
// Modes: catalog | discover | open <path> [appId|-] [waitMs]
#include "artcraftlauncher.h"
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QTextStream>
#include <QTimer>

static QTextStream out(stdout);
static void line(const QString &s) { out << s << "\n"; out.flush(); }

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    const QString mode = args.value(1);

    if (mode == "catalog") {
        const auto cat = artCraftCatalog();
        line(QStringLiteral("COUNT %1").arg(cat.size()));
        QSet<QString> ids, clis;
        bool dup = false, badCli = false, badFmt = false, badKind = false;
        for (const auto &a : cat) {
            if (ids.contains(a.id) || clis.contains(a.cli)) dup = true;
            ids.insert(a.id); clis.insert(a.cli);
            if (a.cli != a.id + "-cli") badCli = true;
            if (a.kinds.isEmpty() || a.name.isEmpty()) badKind = true;
            for (const QString &f : a.formats)
                if (f != f.toLower() || f.startsWith('.') || f.contains(' ')) badFmt = true;
            line(QStringLiteral("APP %1|%2|%3|%4|%5").arg(a.id, a.name, a.cli,
                 a.formats.join(','), a.kinds.join(',')));
        }
        line(QStringLiteral("DUP %1 BADCLI %2 BADFMT %3 BADKIND %4")
                 .arg(dup).arg(badCli).arg(badFmt).arg(badKind));
        for (const QString &ext : {QStringLiteral("png"), QStringLiteral("PNG"),
                 QStringLiteral(".png"), QStringLiteral(" png "), QStringLiteral("jpg"),
                 QStringLiteral("svg"), QStringLiteral("pdf"), QStringLiteral("mp4"),
                 QStringLiteral("wav"), QStringLiteral("zzz"), QStringLiteral(""),
                 QStringLiteral("tar.gz")}) {
            const ArtCraftApp *a = artCraftAppForExtension(ext);
            line(QStringLiteral("EXT [%1] -> %2").arg(ext, a ? a->id : QStringLiteral("(null)")));
        }
        line(QStringLiteral("SEARCHDIRS home=[%1]").arg(artCraftCliSearchDirs("/home/x y").join("|")));
        line(QStringLiteral("SEARCHDIRS empty=[%1]").arg(artCraftCliSearchDirs("").join("|")));
        line(QStringLiteral("SEARCHDIRS slash=[%1]").arg(artCraftCliSearchDirs("/home/x/").join("|")));
        return 0;
    }

    if (mode == "discover") {
        for (const auto &i : discoverArtCraft())
            line(QStringLiteral("INSTALL %1 cli=[%2] gui=[%3] installed=%4")
                     .arg(i.app.id, i.cliPath, i.guiPath).arg(i.installed()));
        return 0;
    }

    if (mode == "open") {
        const QString path = args.value(2);
        QString appId = args.value(3);
        if (appId == "-") appId.clear();
        const int waitMs = args.value(4, "800").toInt();
        ArtCraftLauncher launcher;
        int edits = 0;
        QObject::connect(&launcher, &ArtCraftLauncher::fileEdited, [&](const QString &p) {
            ++edits;
            line(QStringLiteral("EDITED [%1]").arg(p));
        });
        const QString err = launcher.openFile(path, appId);
        line(QStringLiteral("OPEN_RESULT err=[%1]").arg(err));
        line(QStringLiteral("READY"));
        QTimer::singleShot(waitMs, &app, &QCoreApplication::quit);
        app.exec();
        line(QStringLiteral("EDIT_COUNT %1").arg(edits));
        line(QStringLiteral("DONE"));
        return 0;
    }

    line(QStringLiteral("usage: catalog|discover|open <path> [appId|-] [waitMs]"));
    return 2;
}
