// Area A13 regression: the ArtCraft proxy must reuse one `<app>-cli mcp`
// process per app across calls instead of respawning + re-handshaking on
// every tools/call (measured 420 ms/call vs <1 ms/call persistent).
// Oracle: the fake server appends its pid to $FAKE_SPAWN_LOG on startup,
// so spawn count is observable behavior, not source inspection.
// Build/run: tests/artcraft/run_proxy_pool_test.sh
#include "mcp/tools/artcraft_tools.h"
#include "mcp/tools/toolregistry.h"
#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <cstdio>

static int failures = 0;
static void check(bool cond, const char *what) {
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++failures;
}
static int spawnCount() {
    QFile f(qEnvironmentVariable("FAKE_SPAWN_LOG"));
    if (!f.open(QIODevice::ReadOnly)) return 0;
    return QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts).size();
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    Mcp::ToolRegistry registry;
    Mcp::registerArtCraftTools(registry);
    auto call = [&](const QJsonObject &args) {
        return registry.callTool(QStringLiteral("artcraft"), args)
            .value_or(Mcp::ToolResult::error(QStringLiteral("tool not registered")));
    };

    const auto apps = call({{QStringLiteral("action"), QStringLiteral("apps")}});
    check(!apps.isError, "apps ok");
    check(apps.structured.value(QStringLiteral("apps")).toArray().size() == 20,
          "apps lists 20 catalog apps");
    check(spawnCount() == 0, "apps spawns no app process");

    for (int i = 0; i < 5; ++i) {
        const auto r = call({{QStringLiteral("action"), QStringLiteral("call")},
                             {QStringLiteral("app"), QStringLiteral("photocraft")},
                             {QStringLiteral("tool"), QStringLiteral("adjust")},
                             {QStringLiteral("arguments"), QJsonObject{}}});
        check(!r.isError, "call ok");
    }
    for (int i = 0; i < 2; ++i) {
        const auto r = call({{QStringLiteral("action"), QStringLiteral("tools")},
                             {QStringLiteral("app"), QStringLiteral("photocraft")}});
        check(!r.isError, "tools ok");
        check(r.structured.value(QStringLiteral("tools")).toArray().size() == 1,
              "tools forwards the fake tool");
    }
    // 7 proxy operations, one app: exactly one spawned process.
    check(spawnCount() == 1, "one process reused across 7 proxy calls");

    const auto unknown = call({{QStringLiteral("action"), QStringLiteral("call")},
                               {QStringLiteral("app"), QStringLiteral("nope")},
                               {QStringLiteral("tool"), QStringLiteral("x")}});
    check(unknown.isError, "unknown app still errors");
    check(spawnCount() == 1, "unknown app spawns nothing");

    printf(failures ? "%d FAILURES\n" : "ALL PASS\n", failures);
    return failures ? 1 : 0;
}
