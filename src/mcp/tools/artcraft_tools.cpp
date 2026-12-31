// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#include "artcraft_tools.h"
#include "toolregistry.h"
#include "artcraft/artcraftmcpclient.h"
#include <QJsonArray>
#include <cmath>
#include <map>
#include <memory>
namespace Mcp {
namespace {
const ArtCraftApp *appById(const QString &id) {
    static const QVector<ArtCraftApp> cat = artCraftCatalog();
    for (const auto &a : cat) if (a.id == id) return &a;
    return nullptr;
}

// Hostile-argument bounds (A15 fuzz, tests/artcraft/test_fuzz_args.py).
// The registry validator cannot see inside `arguments` (its schema is a
// bare object: the app owns that shape), so without these checks a
// caller could forward 5000-deep nesting, a 20MB string, 2M array items
// or NaN (silently serialized as null) straight into the app process,
// and a typo'd field name ("argumnets") was silently ignored, turning
// the call into one with empty arguments -- a false success. All checks
// run before any app process is spawned, and the walk is iterative so
// the depth check itself cannot overflow the stack.
constexpr int kMaxToolNameLength = 256;
constexpr int kMaxArgumentsDepth = 32;      // matches registry kMaxDepth
constexpr qint64 kMaxArgumentsNodes = 100000;
constexpr qint64 kMaxArgumentsChars = 4 * 1024 * 1024; // keys + strings

// Tool names are identifiers the app chooses; a localized app may name
// its tools in its own language (A24 i18n, tests/artcraft/test_i18n.py).
// Letters/numbers/marks in any script are valid (CJK, accented NFC or
// NFD combining, RTL Arabic/Hebrew); emoji, spaces, controls and bidi
// format characters are not -- a U+202E in a name is spoofing, not i18n.
// The schema pattern, this check and the tools/list filter must agree,
// so a listed tool is always a callable tool.
bool isValidToolName(const QString &name)
{
    if (name.isEmpty() || name.size() > kMaxToolNameLength)
        return false;
    for (qsizetype i = 0; i < name.size(); ++i) {
        const QChar c = name.at(i);
        if (c.isLetterOrNumber())
            continue;
        if (i > 0 && (c == QLatin1Char('_') || c == QLatin1Char('-')
                      || c == QLatin1Char('.')
                      || c.category() == QChar::Mark_NonSpacing
                      || c.category() == QChar::Mark_SpacingCombining
                      || c.category() == QChar::Mark_Enclosing))
            continue;
        return false;
    }
    return true;
}

bool hasLoneSurrogate(const QString &s) {
    for (qsizetype i = 0; i < s.size(); ++i) {
        if (s.at(i).isHighSurrogate()) {
            if (i + 1 >= s.size() || !s.at(i + 1).isLowSurrogate()) return true;
            ++i;
        } else if (s.at(i).isLowSurrogate()) {
            return true;
        }
    }
    return false;
}

// App-originated text is untrusted Unicode: a lone surrogate (JSON
// "\ud800" escape) forwarded verbatim makes our own JSON output invalid
// for strict parsers. Messages get U+FFFD; structured results containing
// one are refused whole rather than silently rewritten.
QString sanitizeMessage(QString text)
{
    for (qsizetype i = 0; i < text.size(); ++i) {
        if (text.at(i).isHighSurrogate()) {
            if (i + 1 < text.size() && text.at(i + 1).isLowSurrogate())
                ++i;
            else
                text[i] = QChar(0xFFFD);
        } else if (text.at(i).isLowSurrogate()) {
            text[i] = QChar(0xFFFD);
        }
    }
    return text;
}

bool containsLoneSurrogate(const QJsonValue &root)
{
    QVector<QJsonValue> stack{root};
    while (!stack.isEmpty()) {
        const QJsonValue v = stack.takeLast();
        if (v.isObject()) {
            const QJsonObject obj = v.toObject();
            for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
                if (hasLoneSurrogate(it.key()))
                    return true;
                stack.append(it.value());
            }
        } else if (v.isArray()) {
            for (const QJsonValue &item : v.toArray())
                stack.append(item);
        } else if (v.isString() && hasLoneSurrogate(v.toString())) {
            return true;
        }
    }
    return false;
}

// Returns an actionable error, or empty when `arguments` is safe to forward.
QString validateArguments(const QJsonObject &arguments) {
    struct Frame { QJsonValue value; int depth; };
    QVector<Frame> stack{{QJsonValue(arguments), 0}};
    qint64 nodes = 0, chars = 0;
    while (!stack.isEmpty()) {
        const Frame frame = stack.takeLast();
        if (++nodes > kMaxArgumentsNodes)
            return QStringLiteral("arguments has too many values (limit %1). Fix: pass fewer values.")
                .arg(kMaxArgumentsNodes);
        if (frame.depth > kMaxArgumentsDepth)
            return QStringLiteral("arguments is nested more than %1 levels deep. Fix: flatten the value.")
                .arg(kMaxArgumentsDepth);
        const QJsonValue &v = frame.value;
        if (v.isObject()) {
            const QJsonObject obj = v.toObject();
            for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
                chars += it.key().size();
                if (chars > kMaxArgumentsChars)
                    return QStringLiteral("arguments is too large (limit %1 characters of keys/strings). Fix: pass smaller values, e.g. file paths instead of inline data.")
                        .arg(kMaxArgumentsChars);
                if (hasLoneSurrogate(it.key()))
                    return QStringLiteral("arguments contains an unpaired surrogate in a key. Fix: pass valid Unicode text.");
                stack.append({it.value(), frame.depth + 1});
            }
        } else if (v.isArray()) {
            for (const QJsonValue &item : v.toArray())
                stack.append({item, frame.depth + 1});
        } else if (v.isString()) {
            const QString s = v.toString();
            chars += s.size();
            if (chars > kMaxArgumentsChars)
                return QStringLiteral("arguments is too large (limit %1 characters of keys/strings). Fix: pass smaller values, e.g. file paths instead of inline data.")
                    .arg(kMaxArgumentsChars);
            if (hasLoneSurrogate(s))
                return QStringLiteral("arguments contains an unpaired surrogate in a string. Fix: pass valid Unicode text.");
        } else if (v.isDouble() && !std::isfinite(v.toDouble())) {
            return QStringLiteral("arguments contains a non-finite number (NaN/Infinity), which JSON cannot represent. Fix: pass a finite number.");
        }
    }
    return {};
}

// One persistent MCP client (one `<app>-cli mcp` process) per app, reused
// across proxy calls. Constructing a client per call respawned the app and
// re-ran the initialize handshake every time -- measured 400-525 ms/call
// with a fake server vs <1 ms/call persistent, and ~1000 ms/call when the
// app ignores stdin EOF and the destructor has to wait+kill (area A13).
// thread_local: QProcess has thread affinity (sharing one client across
// threads emits QObject/QSocketNotifier warnings, also measured), and
// tool handlers are serialized on MCPLive's main thread, so each calling
// thread owns its pool; different apps/threads still run in parallel.
// The client self-heals after desync/death (see artcraftmcpclient.h), and
// a changed CLI path (install/uninstall) replaces the pooled client.
ArtCraftMcpClient &pooledClient(const ArtCraftApp &app, bool useGateway) {
    struct Entry { QString program; std::unique_ptr<ArtCraftMcpClient> client; };
    thread_local std::map<QString, Entry> pool;
    const QString key = (useGateway ? QStringLiteral("gateway:") : QStringLiteral("direct:")) + app.id;
    const QString program = useGateway ? findArtCraftGateway() : findArtCraftCliCached(app.id);
    Entry &entry = pool[key];
    if (!entry.client || entry.program != program) {
        entry.program = program;
        // QProcess makes the client non-copyable/non-movable: rebuild
        // from the factory's program/args/errors instead of moving it.
        ArtCraftMcpClient proto = useGateway ? ArtCraftMcpClient::gateway()
                                             : ArtCraftMcpClient::forApp(app);
        entry.client = std::make_unique<ArtCraftMcpClient>(
            proto.program(), proto.args(), proto.launchError(), proto.missingError());
    }
    return *entry.client;
}
ToolResult handle(const QJsonObject &args) {
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QStringLiteral("apps")) {
        if (args.contains(QStringLiteral("app")) || args.contains(QStringLiteral("tool"))
            || args.contains(QStringLiteral("arguments")) || args.contains(QStringLiteral("via")))
            return ToolResult::error(QStringLiteral("action=apps takes no app/tool/arguments/via; remove them or use action=tools/call"));
        QJsonArray apps;
        for (const auto &i : discoverArtCraftCached())
            apps.append(QJsonObject{{QStringLiteral("id"), i.app.id}, {QStringLiteral("name"), i.app.name},
                                    {QStringLiteral("cli"), i.cliPath}, {QStringLiteral("installed"), i.installed()}});
        // The gateway is a route of its own, reported next to the apps
        // (discovery only: listing never spawns it).
        const QString gatewayPath = findArtCraftGateway();
        const QJsonObject gateway{{QStringLiteral("installed"), !gatewayPath.isEmpty()},
                                  {QStringLiteral("path"), gatewayPath},
                                  {QStringLiteral("argv"), QJsonArray{QStringLiteral("--stdio")}}};
        return ToolResult::ok({{QStringLiteral("apps"), apps}, {QStringLiteral("gateway"), gateway}});
    }
    // Route selection (A22): direct = the app's own `<app>-cli mcp`;
    // gateway = the unified `craft-ai-mcp --stdio`, whose tool names are
    // the gateway's own (list them with via=gateway). auto (default)
    // prefers direct and falls back to the gateway when the app CLI is
    // absent. An explicit route is honored exactly: it never silently
    // falls back to the other one.
    const QString via = args.value(QStringLiteral("via")).toString(QStringLiteral("auto"));
    if (via != QStringLiteral("auto") && via != QStringLiteral("direct")
        && via != QStringLiteral("gateway"))
        return ToolResult::error(QStringLiteral("via must be auto, direct or gateway"));
    if (action != QStringLiteral("tools") && action != QStringLiteral("call"))
        return ToolResult::error(action.isEmpty() ? QStringLiteral("action is missing: pass action=apps, action=tools with an app id, or action=call with app+tool+arguments") : QStringLiteral("unknown action '%1': use action=apps, action=tools or action=call").arg(action));
    if (action == QStringLiteral("tools")
        && (args.contains(QStringLiteral("tool")) || args.contains(QStringLiteral("arguments"))))
        return ToolResult::error(QStringLiteral("action=tools takes only app; remove tool/arguments or use action=call"));
    const ArtCraftApp *app = appById(args.value(QStringLiteral("app")).toString());
    if (!app) return ToolResult::error(QStringLiteral("Unknown ArtCraft app '%1'; use action=apps to list valid ids").arg(args.value(QStringLiteral("app")).toString()));
    // Validate the call shape before spawning the app process.
    QString tool;
    QJsonObject arguments;
    if (action == QStringLiteral("call")) {
        tool = args.value(QStringLiteral("tool")).toString();
        if (tool.isEmpty())
            return ToolResult::error(QStringLiteral("tool is required for action=call; use action=tools to list names"));
        if (tool.size() > kMaxToolNameLength)
            return ToolResult::error(QStringLiteral("tool name is too long (%1 characters, limit %2); use action=tools to list names")
                                         .arg(tool.size()).arg(kMaxToolNameLength));
        if (!isValidToolName(tool))
            return ToolResult::error(QStringLiteral("tool name contains invalid characters (letters, numbers, marks, '_', '-' and '.' only, in any script); use action=tools to list names"));
        const QJsonValue rawArguments = args.value(QStringLiteral("arguments"));
        if (!rawArguments.isUndefined() && !rawArguments.isObject())
            return ToolResult::error(QStringLiteral("arguments must be an object"));
        arguments = rawArguments.toObject();
        if (const QString problem = validateArguments(arguments); !problem.isEmpty())
            return ToolResult::error(problem);
    }
    const QString cliPath = findArtCraftCliCached(app->id);
    const QString gatewayPath = findArtCraftGateway();
    const bool useGateway = via == QStringLiteral("gateway")
                            || (via == QStringLiteral("auto") && cliPath.isEmpty());
    if (useGateway && gatewayPath.isEmpty())
        return ToolResult::error(via == QStringLiteral("gateway")
            ? QStringLiteral("the Craft gateway (craft-ai-mcp) is not installed (install via ArtCraft Launcher, Settings > AI agents, then retry, or use via=direct)")
            : app->name + QStringLiteral(" is not installed and neither is the Craft gateway (craft-ai-mcp) (install via ArtCraft Launcher, then retry)"));
    if (!useGateway && cliPath.isEmpty())
        return ToolResult::error(app->name + QStringLiteral(" is not installed (install via ArtCraft Launcher, then retry)")
                                 + (!gatewayPath.isEmpty()
                                        ? QStringLiteral("; the Craft gateway is installed, retry with via=gateway")
                                        : QString()));
    ArtCraftMcpClient &client = pooledClient(*app, useGateway);
    const QString route = useGateway ? QStringLiteral("gateway") : QStringLiteral("direct");
    if (action == QStringLiteral("tools")) {
        auto r = client.listTools();
        if (!r.ok) return ToolResult::error(r.error);
        // The app is untrusted input to our caller: drop malformed
        // entries instead of forwarding phantom tools, and cap the list
        // so a giant tools/list cannot blow up the caller's context.
        // Truncation and drops are disclosed, never silent.
        constexpr int kMaxForwardedTools = 1000;
        const QJsonArray allTools = r.value.value(QStringLiteral("tools")).toArray();
        QJsonArray out;
        int total = 0, dropped = 0;
        for (const auto &t : allTools) {
            if (out.size() >= kMaxForwardedTools) {
                // Past the cap, count the rest without validating each
                // entry (50k tools: ~210 ms of name extraction for entries
                // nobody receives vs ~68 ms counting, area A13).
                // totalTools stays exact for well-formed lists;
                // droppedTools counts only the scanned prefix, disclosed
                // by truncated/totalTools.
                total += int(allTools.size()) - total - dropped;
                break;
            }
            const QString name = t.toObject().value(QStringLiteral("name")).toString();
            // Listed must mean callable: names action=call would reject
            // (emoji/bidi/space/overlong/empty) are dropped + disclosed.
            if (!t.isObject() || !isValidToolName(name)
                || containsLoneSurrogate(t)) { ++dropped; continue; }
            ++total;
            QJsonObject toolObj = t.toObject();
            toolObj.insert(QStringLiteral("proxyName"),
                           ArtCraftMcpClient::proxyName(useGateway ? QStringLiteral("gateway") : app->id, name));
            out.append(toolObj);
        }
        QJsonObject result{{QStringLiteral("app"), app->id}, {QStringLiteral("via"), route},
                           {QStringLiteral("tools"), out}};
        if (total > out.size()) {
            result.insert(QStringLiteral("truncated"), true);
            result.insert(QStringLiteral("totalTools"), total);
        }
        if (dropped > 0) result.insert(QStringLiteral("droppedTools"), dropped);
        return ToolResult::ok(result);
    }
    // action == "call" (shape already validated above)
    auto r = client.callTool(tool, arguments);
    if (!r.ok) return ToolResult::error(r.error);
    if (containsLoneSurrogate(r.value))
        return ToolResult::error(app->name + QStringLiteral(" returned invalid Unicode (unpaired surrogate); refusing to forward it"));
    if (r.value.value(QStringLiteral("isError")).toBool()) {
        // Tool-level failure inside a well-formed result: surface it as
        // an error (with the app's text), never as proxy success.
        QString text;
        for (const auto &c : r.value.value(QStringLiteral("content")).toArray())
            text += c.toObject().value(QStringLiteral("text")).toString();
        if (text.isEmpty()) text = app->name + QStringLiteral(" tool ") + tool + QStringLiteral(" reported an error");
        return ToolResult::error(sanitizeMessage(text), r.value);
    }
    return ToolResult::ok(r.value);
}
} // namespace
void registerArtCraftTools(ToolRegistry &registry) {
    ToolDef def;
    def.name = QStringLiteral("artcraft");
    def.title = QStringLiteral("ArtCraft suite");
    def.description = QStringLiteral("Proxy to ArtCraft apps' MCP servers: list installed apps and the craft-ai-mcp gateway, list tools, call a tool. via=direct uses <app>-cli mcp, via=gateway uses craft-ai-mcp --stdio (tool names are the gateway's own), via=auto (default) prefers direct and falls back to the gateway. action=call is destructive-classified: it needs the confirm_token flow and its nested arguments paths must stay inside the allowed roots.");
    def.annotations = QJsonObject{{QStringLiteral("destructiveHint"), true},
                                  {QStringLiteral("openWorldHint"), true}};
    def.inputSchema = QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
        {QStringLiteral("properties"), QJsonObject{
            {QStringLiteral("action"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                {QStringLiteral("enum"), QJsonArray{QStringLiteral("apps"), QStringLiteral("tools"), QStringLiteral("call")}}}},
            {QStringLiteral("app"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                {QStringLiteral("maxLength"), 64},
                {QStringLiteral("pattern"), QStringLiteral("^[a-z0-9][a-z0-9-]*$")}}},
            {QStringLiteral("tool"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                {QStringLiteral("maxLength"), kMaxToolNameLength},
                {QStringLiteral("pattern"), QStringLiteral("^[\\p{L}\\p{N}][\\p{L}\\p{N}\\p{M}_.-]*$")}}},
            {QStringLiteral("via"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                {QStringLiteral("enum"), QJsonArray{QStringLiteral("auto"), QStringLiteral("direct"), QStringLiteral("gateway")}}}},
            {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("type"), QStringLiteral("object")}}},
            {QStringLiteral("confirm_token"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                {QStringLiteral("description"), QStringLiteral("Single-use token from a confirmation_required reply; required for action=call, bound to the exact arguments.")}}}}},
        {QStringLiteral("required"), QJsonArray{QStringLiteral("action")}},
        // Unknown fields error instead of being silently ignored: a
        // typo'd "argumnets" must not become a call with {} arguments.
        {QStringLiteral("additionalProperties"), false}};
    def.handler = handle;
    registry.addTool(def);
}
} // namespace Mcp
