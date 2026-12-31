// A17 harness: drives ArtCraftMcpClient::forApp (real client header) for one
// catalog app id against a fake CLI ($ART_CRAFT_CLI). Usage:
//   harness <app-id> list | harness <app-id> write <path>
// Prints one JSON line: {"ok":bool,"error":str,"available":bool}
#include "artcraft/artcraftmcpclient.h"
#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <cstdio>
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("a17-test"));
    QCoreApplication::setApplicationName(QStringLiteral("mcplive-a17"));
    if (argc < 3) { std::printf("{\"ok\":false,\"error\":\"usage\"}\n"); return 2; }
    const QString id = QString::fromUtf8(argv[1]);
    const QString op = QString::fromUtf8(argv[2]);
    static const QVector<ArtCraftApp> cat = artCraftCatalog();
    const ArtCraftApp *found = nullptr;
    for (const auto &a : cat) if (a.id == id) found = &a;
    if (!found) { std::printf("{\"ok\":false,\"error\":\"no catalog entry\"}\n"); return 2; }
    auto client = ArtCraftMcpClient::forApp(*found);
    ArtCraftMcpResult r;
    if (op == QStringLiteral("write")) {
        if (argc < 4) { std::printf("{\"ok\":false,\"error\":\"usage\"}\n"); return 2; }
        r = client.callTool(QStringLiteral("write_file"),
                            {{QStringLiteral("path"), QString::fromUtf8(argv[3])},
                             {QStringLiteral("content"), QStringLiteral("payload")}},
                            10000);
        // A tool-level refusal (isError) is an observable failure too.
        if (r.ok && r.value.value(QStringLiteral("isError")).toBool()) {
            r.ok = false;
            r.error = QStringLiteral("tool refused (isError)");
        }
    } else {
        r = client.listTools(10000);
    }
    const QJsonObject out{{QStringLiteral("ok"), r.ok},
                          {QStringLiteral("error"), r.error},
                          {QStringLiteral("available"), client.available()}};
    std::printf("%s\n", QJsonDocument(out).toJson(QJsonDocument::Compact).constData());
    return r.ok ? 0 : 1;
}
