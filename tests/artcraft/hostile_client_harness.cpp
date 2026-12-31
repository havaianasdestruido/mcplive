// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
// Executable harness for test_hostile_client.py: drives the real
// ArtCraftMcpClient and the real artcraft proxy tool against
// hostile_mcp_server.py and prints one JSON line per operation.
// Usage: harness <server.py> <op>
//   ops: list | list2 | list+call | proxy-tools | proxy-call |
//        proxy-call-empty | proxy-call-badargs | proxy-unknown
#include "artcraft/artcraftmcpclient.h"
#include "artcraft_tools.h"
#include "toolregistry.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <cstdio>

static void emitResult(const QString &op, bool ok, const QString &error,
                       qint64 elapsedMs, const QJsonObject &value)
{
    QJsonObject out{{QStringLiteral("op"), op},
                    {QStringLiteral("ok"), ok},
                    {QStringLiteral("error"), error},
                    {QStringLiteral("elapsedMs"), double(elapsedMs)},
                    {QStringLiteral("tools"),
                     value.value(QStringLiteral("tools")).toArray().size()},
                    {QStringLiteral("truncated"),
                     value.value(QStringLiteral("truncated")).toBool()},
                    {QStringLiteral("totalTools"),
                     value.value(QStringLiteral("totalTools")).toInt()}};
    // Keep small values for assertions; never dump a giant tools/list.
    if (QJsonDocument(value).toJson(QJsonDocument::Compact).size() < 4096)
        out.insert(QStringLiteral("value"), value);
    std::printf("%s\n", QJsonDocument(out).toJson(QJsonDocument::Compact).constData());
    std::fflush(stdout);
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QString server = QString::fromLocal8Bit(argv[1]);
    const QString op = QString::fromLocal8Bit(argv[2]);
    // Generous: CI machines are contended; oversize needs time to move 32MB.
    const int kTimeoutMs = qEnvironmentVariableIntValue("HARNESS_TIMEOUT_MS") > 0
        ? qEnvironmentVariableIntValue("HARNESS_TIMEOUT_MS") : 5000;

    if (op.startsWith(QStringLiteral("proxy"))) {
        // ART_CRAFT_CLI points findArtCraftCli() at the hostile server.
        Mcp::ToolRegistry registry;
        Mcp::registerArtCraftTools(registry);
        QJsonObject args;
        if (op == QStringLiteral("proxy-tools"))
            args = {{QStringLiteral("action"), QStringLiteral("tools")},
                    {QStringLiteral("app"), QStringLiteral("photocraft")}};
        else if (op == QStringLiteral("proxy-call"))
            args = {{QStringLiteral("action"), QStringLiteral("call")},
                    {QStringLiteral("app"), QStringLiteral("photocraft")},
                    {QStringLiteral("tool"), QStringLiteral("adjust")},
                    {QStringLiteral("arguments"), QJsonObject{}}};
        else if (op == QStringLiteral("proxy-call-empty"))
            args = {{QStringLiteral("action"), QStringLiteral("call")},
                    {QStringLiteral("app"), QStringLiteral("photocraft")},
                    {QStringLiteral("tool"), QString()}};
        else if (op == QStringLiteral("proxy-call-badargs"))
            args = {{QStringLiteral("action"), QStringLiteral("call")},
                    {QStringLiteral("app"), QStringLiteral("photocraft")},
                    {QStringLiteral("tool"), QStringLiteral("adjust")},
                    {QStringLiteral("arguments"), QStringLiteral("not-an-object")}};
        else
            args = {{QStringLiteral("action"), QStringLiteral("tools")},
                    {QStringLiteral("app"), QStringLiteral("nope")}};
        QElapsedTimer t;
        t.start();
        auto r = registry.callTool(QStringLiteral("artcraft"), args);
        emitResult(op, r && !r->isError, r ? r->errorText : QStringLiteral("no tool"),
                   t.elapsed(), r ? r->structured : QJsonObject{});
        return 0;
    }

    ArtCraftMcpClient client(QStringLiteral("python3"), {server});
    QElapsedTimer t;
    t.start();
    auto r = client.listTools(kTimeoutMs);
    emitResult(QStringLiteral("list"), r.ok, r.error, t.elapsed(), r.value);
    if (op == QStringLiteral("list2")) {
        t.restart();
        r = client.listTools(kTimeoutMs);
        emitResult(QStringLiteral("list2"), r.ok, r.error, t.elapsed(), r.value);
    } else if (op == QStringLiteral("list+call")) {
        t.restart();
        r = client.callTool(QStringLiteral("adjust"), {}, kTimeoutMs);
        emitResult(QStringLiteral("call"), r.ok, r.error, t.elapsed(), r.value);
    }
    return 0;
}
