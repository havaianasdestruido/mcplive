// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
// Executable harness for test_i18n.py (A24): drives the real ArtCraft
// integration surface (catalog routing, discovery, launcher, round-trip,
// MCP client, `artcraft` proxy tool via the real ToolRegistry) and prints
// one JSON line per invocation. HARNESS_LOCALE sets QLocale::setDefault
// to prove locale does not change routing/identifiers.
#include "artcraft/artcraftlauncher.h"
#include "artcraft/artcraftmcpclient.h"
#include "artcraft/artcraftroundtrip.h"
#include "artcraft_tools.h"
#include "toolregistry.h"
#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <cstdio>

static void printJson(const QJsonObject &o)
{
    std::printf("%s\n", QJsonDocument(o).toJson(QJsonDocument::Compact).constData());
    std::fflush(stdout);
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QString localeName = qEnvironmentVariable("HARNESS_LOCALE");
    if (!localeName.isEmpty())
        QLocale::setDefault(QLocale(localeName));
    const QString mode = QString::fromLocal8Bit(argv[1]);

    if (mode == QStringLiteral("proxy")) {
        // argv[2]: file with the JSON arguments object for the tool.
        QFile f(QString::fromLocal8Bit(argv[2]));
        f.open(QIODevice::ReadOnly);
        const QJsonObject args = QJsonDocument::fromJson(f.readAll()).object();
        Mcp::ToolRegistry registry;
        Mcp::registerArtCraftTools(registry);
        auto r = registry.callTool(QStringLiteral("artcraft"), args);
        printJson({{QStringLiteral("ok"), r && !r->isError},
                   {QStringLiteral("error"), r ? r->errorText : QStringLiteral("no tool")},
                   {QStringLiteral("structured"), r ? r->structured : QJsonObject{}}});
        return 0;
    }
    if (mode == QStringLiteral("client-call")) {
        ArtCraftMcpClient client(QString::fromLocal8Bit(argv[2]));
        auto r = client.callTool(QString::fromUtf8(argv[3]), {}, 10000);
        printJson({{QStringLiteral("ok"), r.ok},
                   {QStringLiteral("error"), r.error},
                   {QStringLiteral("value"), r.value}});
        return 0;
    }
    if (mode == QStringLiteral("discover")) {
        QJsonArray apps;
        for (const auto &i : discoverArtCraft())
            apps.append(QJsonObject{{QStringLiteral("id"), i.app.id},
                                    {QStringLiteral("cli"), i.cliPath},
                                    {QStringLiteral("installed"), i.installed()}});
        printJson({{QStringLiteral("apps"), apps}});
        return 0;
    }
    if (mode == QStringLiteral("launch")) {
        ArtCraftLauncher launcher;
        const QString error = launcher.openFile(QString::fromLocal8Bit(argv[2]));
        printJson({{QStringLiteral("error"), error}});
        return 0;
    }
    if (mode == QStringLiteral("roundtrip")) {
        const QString dest = importArtCraftReturn(QString::fromLocal8Bit(argv[2]),
                                                  QString::fromLocal8Bit(argv[3]),
                                                  QStringLiteral("photocraft"));
        printJson({{QStringLiteral("dest"), dest}});
        return 0;
    }
    if (mode == QStringLiteral("ext")) {
        const ArtCraftApp *a = artCraftAppForExtension(QString::fromUtf8(argv[2]));
        printJson({{QStringLiteral("app"), a ? a->id : QString()},
                   {QStringLiteral("kindApp"),
                    artCraftAppForKind(QString::fromUtf8(argv[3]), QString::fromUtf8(argv[2]))}});
        return 0;
    }
    if (mode == QStringLiteral("locale-probe")) {
        // Identifier/number formatting that must not depend on locale:
        // extension case folding (Turkish I) and %1 integer rendering in
        // machine-facing error messages (Arabic-Indic digits/grouping).
        const ArtCraftApp *tiff = artCraftAppForExtension(QStringLiteral("TIFF"));
        printJson({{QStringLiteral("locale"), QLocale().name()},
                   {QStringLiteral("tiffApp"), tiff ? tiff->id : QString()},
                   {QStringLiteral("argInt"),
                    QStringLiteral("limit %1").arg(100000)},
                   {QStringLiteral("lowerI"), QStringLiteral("TIFF").toLower()}});
        return 0;
    }
    std::fprintf(stderr, "unknown mode\n");
    return 2;
}
