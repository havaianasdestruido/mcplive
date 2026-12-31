// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
// Executable harness for test_fuzz_args.py (A15): builds one hostile
// argument set for the real `artcraft` proxy tool (via the real
// ToolRegistry validation path) and prints one JSON line:
// {case, ok, error, errorLen, elapsedMs}. Cases that cannot arrive via
// JSON text (NaN, lone surrogates, programmatic deep nesting) are built
// in code, because the handler must not trust its caller either.
#include "artcraft_tools.h"
#include "toolregistry.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <cmath>
#include <cstdio>
#include <limits>

static QJsonObject callArgs(QJsonValue arguments)
{
    return {{QStringLiteral("action"), QStringLiteral("call")},
            {QStringLiteral("app"), QStringLiteral("photocraft")},
            {QStringLiteral("tool"), QStringLiteral("adjust")},
            {QStringLiteral("arguments"), arguments}};
}

static QJsonObject buildCase(const QString &name)
{
    const QString call = QStringLiteral("call");
    if (name == QStringLiteral("baseline"))
        return callArgs(QJsonObject{{QStringLiteral("amount"), 1.5},
                                    {QStringLiteral("label"), QStringLiteral("héllo 🎨")}});
    if (name == QStringLiteral("baseline-no-arguments")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.remove(QStringLiteral("arguments"));
        return a;
    }
    if (name == QStringLiteral("apps"))
        return {{QStringLiteral("action"), QStringLiteral("apps")}};
    if (name == QStringLiteral("tools"))
        return {{QStringLiteral("action"), QStringLiteral("tools")},
                {QStringLiteral("app"), QStringLiteral("photocraft")}};
    // Wrong types at the top level.
    if (name == QStringLiteral("action-number"))
        return {{QStringLiteral("action"), 42}};
    if (name == QStringLiteral("action-null"))
        return {{QStringLiteral("action"), QJsonValue::Null}};
    if (name == QStringLiteral("action-array"))
        return {{QStringLiteral("action"), QJsonArray{call}}};
    if (name == QStringLiteral("action-object"))
        return {{QStringLiteral("action"), QJsonObject{{QStringLiteral("x"), 1}}}};
    if (name == QStringLiteral("action-missing"))
        return {{QStringLiteral("app"), QStringLiteral("photocraft")}};
    if (name == QStringLiteral("action-case"))
        return {{QStringLiteral("action"), QStringLiteral("CALL")},
                {QStringLiteral("app"), QStringLiteral("photocraft")},
                {QStringLiteral("tool"), QStringLiteral("adjust")}};
    if (name == QStringLiteral("action-unicode-homoglyph"))
        return {{QStringLiteral("action"), QStringLiteral("cаll")}, // Cyrillic а
                {QStringLiteral("app"), QStringLiteral("photocraft")},
                {QStringLiteral("tool"), QStringLiteral("adjust")}};
    if (name == QStringLiteral("action-whitespace"))
        return {{QStringLiteral("action"), QStringLiteral(" call ")},
                {QStringLiteral("app"), QStringLiteral("photocraft")},
                {QStringLiteral("tool"), QStringLiteral("adjust")}};
    if (name == QStringLiteral("app-number")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("app"), 7);
        return a;
    }
    if (name == QStringLiteral("app-object")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("app"), QJsonObject{{QStringLiteral("id"), QStringLiteral("photocraft")}});
        return a;
    }
    if (name == QStringLiteral("app-invented")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("app"), QStringLiteral("evilcraft"));
        return a;
    }
    if (name == QStringLiteral("app-case")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("app"), QStringLiteral("PhotoCraft"));
        return a;
    }
    if (name == QStringLiteral("app-whitespace")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("app"), QStringLiteral(" photocraft "));
        return a;
    }
    if (name == QStringLiteral("app-path-traversal")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("app"), QStringLiteral("../../bin/sh"));
        return a;
    }
    if (name == QStringLiteral("app-nul")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("app"), QStringLiteral("photocraft\0evil"));
        return a;
    }
    if (name == QStringLiteral("app-giant")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("app"), QString(300000, QLatin1Char('a')));
        return a;
    }
    if (name == QStringLiteral("app-missing-tools"))
        return {{QStringLiteral("action"), QStringLiteral("tools")}};
    if (name == QStringLiteral("tool-number")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("tool"), 3.14);
        return a;
    }
    if (name == QStringLiteral("tool-invented")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("tool"), QStringLiteral("delete_everything"));
        return a;
    }
    if (name == QStringLiteral("tool-whitespace-only")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("tool"), QStringLiteral("   "));
        return a;
    }
    if (name == QStringLiteral("tool-newline-injection")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("tool"),
                 QStringLiteral("adjust\n{\"jsonrpc\":\"2.0\",\"method\":\"evil\"}"));
        return a;
    }
    if (name == QStringLiteral("tool-nul")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("tool"), QStringLiteral("adjust\0evil"));
        return a;
    }
    if (name == QStringLiteral("tool-giant")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("tool"), QString(200000, QLatin1Char('t')));
        return a;
    }
    if (name == QStringLiteral("tool-lone-surrogate")) {
        QJsonObject a = callArgs(QJsonObject{});
        QString tool = QStringLiteral("adjust");
        tool.append(QChar(0xD800)); // unpaired high surrogate
        a.insert(QStringLiteral("tool"), tool);
        return a;
    }
    // arguments of the wrong shape.
    if (name == QStringLiteral("arguments-string"))
        return callArgs(QStringLiteral("amount=1"));
    if (name == QStringLiteral("arguments-array"))
        return callArgs(QJsonArray{1, 2, 3});
    if (name == QStringLiteral("arguments-null"))
        return callArgs(QJsonValue::Null);
    if (name == QStringLiteral("arguments-number"))
        return callArgs(42);
    if (name == QStringLiteral("arguments-bool"))
        return callArgs(true);
    // Hostile content inside arguments (validator schema cannot see in).
    if (name == QStringLiteral("arguments-deep-nesting")) {
        QJsonObject inner{{QStringLiteral("leaf"), 1}};
        for (int i = 0; i < 5000; ++i)
            inner = QJsonObject{{QStringLiteral("n"), inner}};
        return callArgs(inner);
    }
    if (name == QStringLiteral("arguments-deep-array")) {
        QJsonValue inner = 1;
        for (int i = 0; i < 5000; ++i)
            inner = QJsonArray{inner};
        return callArgs(QJsonObject{{QStringLiteral("n"), inner}});
    }
    if (name == QStringLiteral("arguments-giant-string"))
        return callArgs(QJsonObject{{QStringLiteral("blob"),
                                     QString(20 * 1024 * 1024, QLatin1Char('x'))}});
    if (name == QStringLiteral("arguments-many-nodes")) {
        // >100k nodes without a giant single container. (A single
        // 200k-key object is quadratic inside QJsonObject insertion
        // itself, before any handler runs -- a protocol-layer concern,
        // noted in the A15 report, not something this tool can bound.)
        QJsonArray many;
        for (int i = 0; i < 60000; ++i)
            many.append(QJsonObject{{QStringLiteral("k"), i}});
        return callArgs(QJsonObject{{QStringLiteral("items"), many}});
    }
    if (name == QStringLiteral("arguments-huge-array")) {
        QJsonArray many;
        for (int i = 0; i < 2000000; ++i)
            many.append(i);
        return callArgs(QJsonObject{{QStringLiteral("items"), many}});
    }
    if (name == QStringLiteral("arguments-nan"))
        return callArgs(QJsonObject{{QStringLiteral("x"),
                                     std::numeric_limits<double>::quiet_NaN()}});
    if (name == QStringLiteral("arguments-inf"))
        return callArgs(QJsonObject{{QStringLiteral("x"),
                                     std::numeric_limits<double>::infinity()}});
    if (name == QStringLiteral("arguments-lone-surrogate")) {
        QString s = QStringLiteral("ok");
        s.append(QChar(0xDC00)); // unpaired low surrogate
        return callArgs(QJsonObject{{QStringLiteral("label"), s}});
    }
    if (name == QStringLiteral("arguments-unicode-ok"))
        return callArgs(QJsonObject{
            {QStringLiteral("emoji"), QStringLiteral("🎨🖌️")},
            {QStringLiteral("rtl"), QStringLiteral("مرحبا")},
            {QStringLiteral("combining"), QStringLiteral("é")},
            {QStringLiteral("nested"),
             QJsonObject{{QStringLiteral("list"),
                          QJsonArray{1, QStringLiteral("two"), QJsonObject{}}}}}});
    // Unknown / misplaced fields: silent ignoring turns typos into
    // calls with empty arguments (false success).
    if (name == QStringLiteral("unknown-field-typo")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.remove(QStringLiteral("arguments"));
        a.insert(QStringLiteral("argumnets"),
                 QJsonObject{{QStringLiteral("amount"), 99}});
        return a;
    }
    if (name == QStringLiteral("apps-with-app"))
        return {{QStringLiteral("action"), QStringLiteral("apps")},
                {QStringLiteral("app"), QStringLiteral("evilcraft")}};
    if (name == QStringLiteral("tools-with-tool-and-arguments"))
        return {{QStringLiteral("action"), QStringLiteral("tools")},
                {QStringLiteral("app"), QStringLiteral("photocraft")},
                {QStringLiteral("tool"), QStringLiteral("adjust")},
                {QStringLiteral("arguments"), QJsonObject{}}};
    if (name == QStringLiteral("call-with-giant-unknown-field")) {
        QJsonObject a = callArgs(QJsonObject{});
        a.insert(QStringLiteral("padding"), QString(5000000, QLatin1Char('p')));
        return a;
    }
    return {{QStringLiteral("action"), QStringLiteral("no-such-case")}};
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QString name = QString::fromLocal8Bit(argv[1]);
    Mcp::ToolRegistry registry;
    Mcp::registerArtCraftTools(registry);
    const QJsonObject args = buildCase(name);
    QElapsedTimer t;
    t.start();
    auto r = registry.callTool(QStringLiteral("artcraft"), args);
    const qint64 elapsed = t.elapsed();
    QJsonObject out{{QStringLiteral("case"), name},
                    {QStringLiteral("ok"), r && !r->isError},
                    {QStringLiteral("error"), r ? r->errorText.left(300) : QStringLiteral("no tool")},
                    {QStringLiteral("errorLen"), r ? int(r->errorText.size()) : 0},
                    {QStringLiteral("elapsedMs"), double(elapsed)}};
    std::printf("%s\n", QJsonDocument(out).toJson(QJsonDocument::Compact).constData());
    return 0;
}
