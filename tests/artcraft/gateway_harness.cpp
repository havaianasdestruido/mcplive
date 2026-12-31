// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
// Executable harness for test_gateway.py (A22). Modes:
//   gateway-client        ArtCraftMcpClient::gateway(): available(),
//                         listTools(), callTool("photocraft.adjust")
//   proxy '<json args>'   real `artcraft` proxy tool via ToolRegistry
// Prints one JSON line. Uses only the pre-A22 public API so the same
// harness compiles against the unfixed code for the before/after proof.
#include "artcraft_tools.h"
#include "artcraft/artcraftmcpclient.h"
#include "toolregistry.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <cstdio>

static QString resultText(const QJsonObject &value)
{
    QString text;
    for (const auto &c : value.value(QStringLiteral("content")).toArray())
        text += c.toObject().value(QStringLiteral("text")).toString();
    return text;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QString mode = QString::fromLocal8Bit(argv[1]);
    QElapsedTimer t;
    t.start();
    QJsonObject out;
    if (mode == QStringLiteral("gateway-client")) {
        ArtCraftMcpClient client = ArtCraftMcpClient::gateway();
        out.insert(QStringLiteral("available"), client.available());
        auto list = client.listTools(5000);
        out.insert(QStringLiteral("listOk"), list.ok);
        out.insert(QStringLiteral("listError"), list.error);
        QJsonArray names;
        for (const auto &tool : list.value.value(QStringLiteral("tools")).toArray())
            names.append(tool.toObject().value(QStringLiteral("name")).toString());
        out.insert(QStringLiteral("tools"), names);
        auto call = client.callTool(QStringLiteral("photocraft.adjust"), {}, 5000);
        out.insert(QStringLiteral("callOk"), call.ok);
        out.insert(QStringLiteral("callError"), call.error);
        out.insert(QStringLiteral("callText"), resultText(call.value));
    } else if (mode == QStringLiteral("proxy")) {
        Mcp::ToolRegistry registry;
        Mcp::registerArtCraftTools(registry);
        const QJsonObject args = QJsonDocument::fromJson(QByteArray(argv[2])).object();
        auto r = registry.callTool(QStringLiteral("artcraft"), args);
        out.insert(QStringLiteral("ok"), r && !r->isError);
        out.insert(QStringLiteral("error"), r ? r->errorText : QStringLiteral("no tool"));
        out.insert(QStringLiteral("result"), r ? r->structured : QJsonObject{});
    } else {
        std::fprintf(stderr, "unknown mode\n");
        return 2;
    }
    out.insert(QStringLiteral("elapsedMs"), double(t.elapsed()));
    std::printf("%s\n", QJsonDocument(out).toJson(QJsonDocument::Compact).constData());
    return 0;
}
