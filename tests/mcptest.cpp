/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

// Phase 0+1 contract tests for the native MCP server (see PLAN.md,
// PROTOCOL.md of the phase and the frozen interface contracts:
// Mcp::Server in src/mcp/mcpserver.h, Mcp::ToolRegistry in
// src/mcp/tools/toolregistry.h, Mcp::IdRegistry in
// src/mcp/session/idregistry.h).
//
// These tests only use the contract headers; they must not depend on Core,
// the timeline model or any widget. Phase 0: JSON-RPC 2.0 envelopes,
// legacy initialize / notifications/initialized / ping, modern
// server/discover with resultType, tools/list + tools/call app_status.
// Phase 1: ToolRegistry validation/callTool/resources, and the new
// server dispatch (resources/*, prompts/list, completion/complete,
// logging/setLevel, notifications/cancelled, tools/list pagination)
// exercised through tools/resources registered by the test itself.

#include "catch.hpp"

#include "mcp/mcpserver.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/session/idregistry.h"

#include <QJsonArray>
#include <QSet>
#include <QJsonObject>
#include <QString>
#include <QUuid>

namespace {

QJsonObject makeRequest(const QString &method, const QJsonObject &params = QJsonObject(), int id = 1)
{
    QJsonObject request;
    request.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    request.insert(QStringLiteral("id"), id);
    request.insert(QStringLiteral("method"), method);
    if (!params.isEmpty()) {
        request.insert(QStringLiteral("params"), params);
    }
    return request;
}

QJsonObject resultOf(const std::optional<QJsonObject> &response)
{
    REQUIRE(response.has_value());
    CHECK(response->value(QStringLiteral("jsonrpc")).toString() == QStringLiteral("2.0"));
    REQUIRE(response->contains(QStringLiteral("result")));
    CHECK(!response->contains(QStringLiteral("error")));
    return response->value(QStringLiteral("result")).toObject();
}

QJsonObject errorOf(const std::optional<QJsonObject> &response)
{
    REQUIRE(response.has_value());
    CHECK(response->value(QStringLiteral("jsonrpc")).toString() == QStringLiteral("2.0"));
    REQUIRE(response->contains(QStringLiteral("error")));
    return response->value(QStringLiteral("error")).toObject();
}


QJsonObject makeModernRequest(const QString &method, QJsonObject params = QJsonObject(), int id = 1)
{
    QJsonObject meta;
    meta.insert(QStringLiteral("io.modelcontextprotocol/protocolVersion"), QStringLiteral("2026-07-28"));
    meta.insert(QStringLiteral("io.modelcontextprotocol/clientCapabilities"), QJsonObject());
    params.insert(QStringLiteral("_meta"), meta);
    return makeRequest(method, params, id);
}

// Minimal ToolDef with the given inputSchema; handler echoes its args
// back as structuredContent and bumps *calls when given.
Mcp::ToolDef makeTool(const QString &name, const QJsonObject &inputSchema, int *calls = nullptr)
{
    Mcp::ToolDef def;
    def.name = name;
    def.title = name;
    def.description = QStringLiteral("test tool");
    def.inputSchema = inputSchema;
    def.handler = [calls](const QJsonObject &args) {
        if (calls) {
            ++(*calls);
        }
        return Mcp::ToolResult::ok(args);
    };
    return def;
}

QJsonObject schemaWith(const QJsonObject &properties, const QJsonArray &required = QJsonArray())
{
    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("additionalProperties"), false);
    if (!required.isEmpty()) {
        schema.insert(QStringLiteral("required"), required);
    }
    return schema;
}

QJsonObject prop(const QString &type)
{
    QJsonObject spec;
    spec.insert(QStringLiteral("type"), type);
    return spec;
}

} // namespace

TEST_CASE("MCP legacy initialize", "[MCP][Server]")
{
    Mcp::Server server;

    SECTION("initialize negotiates a supported legacy revision")
    {
        QJsonObject params;
        params.insert(QStringLiteral("protocolVersion"), QStringLiteral("2025-11-25"));
        params.insert(QStringLiteral("capabilities"), QJsonObject());
        QJsonObject clientInfo;
        clientInfo.insert(QStringLiteral("name"), QStringLiteral("mcptest"));
        clientInfo.insert(QStringLiteral("version"), QStringLiteral("0.0.1"));
        params.insert(QStringLiteral("clientInfo"), clientInfo);

        const auto response = server.handleMessage(makeRequest(QStringLiteral("initialize"), params, 42));
        const QJsonObject result = resultOf(response);
        CHECK(response->value(QStringLiteral("id")).toInt() == 42);
        CHECK(result.value(QStringLiteral("protocolVersion")).toString() == QStringLiteral("2025-11-25"));
        CHECK(result.value(QStringLiteral("capabilities")).toObject().contains(QStringLiteral("tools")));
        // No notifications client registered (the HTTP transport case):
        // subscribe must not be advertised where it would answer -32601.
        CHECK(!result.value(QStringLiteral("capabilities"))
                   .toObject()
                   .value(QStringLiteral("resources"))
                   .toObject()
                   .value(QStringLiteral("subscribe"))
                   .toBool());
        CHECK(result.value(QStringLiteral("serverInfo")).toObject().value(QStringLiteral("name")).toString() == QStringLiteral("mcplive"));
        // Legacy results carry no resultType (that is a 2026-07-28 field).
        CHECK(!result.contains(QStringLiteral("resultType")));
    }

    SECTION("older supported legacy revisions are accepted")
    {
        for (const QString &version : {QStringLiteral("2025-06-18"), QStringLiteral("2025-03-26")}) {
            QJsonObject params;
            params.insert(QStringLiteral("protocolVersion"), version);
            params.insert(QStringLiteral("capabilities"), QJsonObject());
            const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("initialize"), params)));
            CHECK(result.value(QStringLiteral("protocolVersion")).toString() == version);
        }
    }

    SECTION("notifications/initialized has no response")
    {
        QJsonObject notification;
        notification.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
        notification.insert(QStringLiteral("method"), QStringLiteral("notifications/initialized"));
        CHECK(!server.handleMessage(notification).has_value());
    }

    SECTION("ping answers with an empty result")
    {
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("ping"))));
        CHECK(result.isEmpty());
    }
}

TEST_CASE("MCP modern server/discover", "[MCP][Server]")
{
    Mcp::Server server;

    QJsonObject meta;
    meta.insert(QStringLiteral("io.modelcontextprotocol/protocolVersion"), QStringLiteral("2026-07-28"));
    meta.insert(QStringLiteral("io.modelcontextprotocol/clientCapabilities"), QJsonObject());
    QJsonObject params;
    params.insert(QStringLiteral("_meta"), meta);

    const auto response = server.handleMessage(makeRequest(QStringLiteral("server/discover"), params, 7));
    const QJsonObject result = resultOf(response);
    CHECK(response->value(QStringLiteral("id")).toInt() == 7);
    // Modern (2026-07-28) results are tagged; see PLAN.md section 4.
    CHECK(result.value(QStringLiteral("resultType")).toString() == QStringLiteral("complete"));
}

TEST_CASE("MCP tools/list and tools/call", "[MCP][Server]")
{
    Mcp::Server server;

    SECTION("tools/list exposes app_status with schema and annotations")
    {
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("tools/list"))));
        const QJsonArray tools = result.value(QStringLiteral("tools")).toArray();
        QJsonObject tool;
        for (const QJsonValue &item : tools) {
            if (item.toObject().value(QStringLiteral("name")).toString() == QStringLiteral("app_status")) {
                tool = item.toObject();
            }
        }
        REQUIRE(!tool.isEmpty());
        CHECK(tool.value(QStringLiteral("name")).toString() == QStringLiteral("app_status"));
        CHECK(tool.value(QStringLiteral("inputSchema")).toObject().value(QStringLiteral("type")).toString() == QStringLiteral("object"));
        CHECK(tool.contains(QStringLiteral("outputSchema")));
        CHECK(tool.contains(QStringLiteral("annotations")));
    }

    SECTION("tools/call app_status without a provider still succeeds")
    {
        QJsonObject params;
        params.insert(QStringLiteral("name"), QStringLiteral("app_status"));
        params.insert(QStringLiteral("arguments"), QJsonObject());
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("tools/call"), params)));
        CHECK(result.value(QStringLiteral("isError")).toBool(false) == false);
    }

    SECTION("tools/call app_status surfaces the provider status")
    {
        server.setAppStatusProvider([]() {
            QJsonObject status;
            status.insert(QStringLiteral("status"), QStringLiteral("ok"));
            status.insert(QStringLiteral("projectOpen"), false);
            return status;
        });
        QJsonObject params;
        params.insert(QStringLiteral("name"), QStringLiteral("app_status"));
        params.insert(QStringLiteral("arguments"), QJsonObject());
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("tools/call"), params)));
        CHECK(result.value(QStringLiteral("isError")).toBool(false) == false);
        // The provider payload must reach the client, as structuredContent
        // (preferred) or at least inside the text content fallback.
        const QJsonObject structured = result.value(QStringLiteral("structuredContent")).toObject();
        bool surfaced = structured.value(QStringLiteral("status")).toString() == QStringLiteral("ok");
        if (!surfaced) {
            for (const QJsonValue &item : result.value(QStringLiteral("content")).toArray()) {
                if (item.toObject().value(QStringLiteral("text")).toString().contains(QStringLiteral("ok"))) {
                    surfaced = true;
                }
            }
        }
        CHECK(surfaced);
    }

    SECTION("tools/call with an unknown tool fails")
    {
        QJsonObject params;
        params.insert(QStringLiteral("name"), QStringLiteral("no_such_tool"));
        params.insert(QStringLiteral("arguments"), QJsonObject());
        const auto response = server.handleMessage(makeRequest(QStringLiteral("tools/call"), params));
        REQUIRE(response.has_value());
        // Either a JSON-RPC error or a tool result with isError is acceptable;
        // silently succeeding is not.
        const bool rpcError = response->contains(QStringLiteral("error"));
        const bool toolError = response->value(QStringLiteral("result")).toObject().value(QStringLiteral("isError")).toBool(false);
        CHECK((rpcError || toolError));
    }
}

TEST_CASE("MCP JSON-RPC errors", "[MCP][Server]")
{
    Mcp::Server server;

    SECTION("unknown method returns -32601 and echoes the id")
    {
        QJsonObject request = makeRequest(QStringLiteral("no/such/method"));
        request.insert(QStringLiteral("id"), QStringLiteral("req-1"));
        const auto response = server.handleMessage(request);
        const QJsonObject error = errorOf(response);
        CHECK(error.value(QStringLiteral("code")).toInt() == -32601);
        CHECK(response->value(QStringLiteral("id")).toString() == QStringLiteral("req-1"));
    }

    SECTION("request without a method returns -32600")
    {
        QJsonObject request;
        request.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
        request.insert(QStringLiteral("id"), 3);
        const QJsonObject error = errorOf(server.handleMessage(request));
        CHECK(error.value(QStringLiteral("code")).toInt() == -32600);
    }
}

TEST_CASE("MCP IdRegistry", "[MCP][IdRegistry]")
{
    Mcp::IdRegistry registry;

    SECTION("minting is stable per session id and unique across ids")
    {
        const QString first = registry.idForSessionId(10);
        CHECK(!first.isEmpty());
        CHECK(!QUuid(first).isNull());
        CHECK(registry.idForSessionId(10) == first);
        CHECK(registry.idForSessionId(11) != first);
        const auto back = registry.sessionIdFor(first);
        REQUIRE(back.has_value());
        CHECK(back.value() == 10);
    }

    SECTION("unknown uuid has no session id")
    {
        CHECK(!registry.sessionIdFor(QUuid::createUuid().toString()).has_value());
    }

    SECTION("bind registers a persisted uuid (backfill on load)")
    {
        const QString persisted = QUuid::createUuid().toString();
        registry.bind(persisted, 20);
        const auto sessionId = registry.sessionIdFor(persisted);
        REQUIRE(sessionId.has_value());
        CHECK(sessionId.value() == 20);
        // Registry canonicalizes to lowercase without braces (contract).
        CHECK(registry.idForSessionId(20) == QUuid(persisted).toString(QUuid::WithoutBraces));
    }

    SECTION("forget drops the mapping and a new id is minted")
    {
        const QString minted = registry.idForSessionId(30);
        registry.forget(30);
        CHECK(!registry.sessionIdFor(minted).has_value());
        CHECK(registry.idForSessionId(30) != minted);
    }

    SECTION("clear drops every mapping")
    {
        const QString a = registry.idForSessionId(40);
        const QString b = registry.idForSessionId(41);
        registry.clear();
        CHECK(!registry.sessionIdFor(a).has_value());
        CHECK(!registry.sessionIdFor(b).has_value());
    }
}

// ---------------------------------------------------------------------------
// Phase 1: ToolRegistry (contract in PROTOCOL.md, owner A2)
// ---------------------------------------------------------------------------

TEST_CASE("MCP ToolResult factories", "[MCP][ToolRegistry]")
{
    QJsonObject payload;
    payload.insert(QStringLiteral("answer"), 42);
    const Mcp::ToolResult ok = Mcp::ToolResult::ok(payload);
    CHECK(!ok.isError);
    CHECK(ok.structured == payload);

    const Mcp::ToolResult err = Mcp::ToolResult::error(QStringLiteral("no project is open; open one and retry"));
    CHECK(err.isError);
    CHECK(err.errorText.contains(QStringLiteral("project")));
}

TEST_CASE("MCP ToolRegistry registration and lookup", "[MCP][ToolRegistry]")
{
    Mcp::ToolRegistry registry;
    CHECK(registry.tools().empty());
    CHECK(registry.findTool(QStringLiteral("echo")) == nullptr);
    CHECK(registry.findResource(QStringLiteral("mcplive://x")) == nullptr);

    registry.addTool(makeTool(QStringLiteral("echo"), schemaWith(QJsonObject())));
    REQUIRE(registry.tools().size() == 1);
    const Mcp::ToolDef *found = registry.findTool(QStringLiteral("echo"));
    REQUIRE(found != nullptr);
    CHECK(found->name == QStringLiteral("echo"));

    Mcp::ResourceDef resource;
    resource.uri = QStringLiteral("mcplive://project/info");
    resource.name = QStringLiteral("project-info");
    resource.title = QStringLiteral("Project info");
    resource.description = QStringLiteral("test resource");
    resource.mimeType = QStringLiteral("application/json");
    resource.read = []() {
        QJsonObject content;
        content.insert(QStringLiteral("projectOpen"), false);
        return Mcp::ToolResult::ok(content);
    };
    registry.addResource(resource);
    REQUIRE(registry.resources().size() == 1);
    const Mcp::ResourceDef *foundResource = registry.findResource(QStringLiteral("mcplive://project/info"));
    REQUIRE(foundResource != nullptr);
    CHECK(foundResource->mimeType == QStringLiteral("application/json"));
    const Mcp::ToolResult read = foundResource->read();
    CHECK(!read.isError);
    CHECK(read.structured.value(QStringLiteral("projectOpen")).toBool(true) == false);
}

TEST_CASE("MCP ToolRegistry callTool validation", "[MCP][ToolRegistry]")
{
    Mcp::ToolRegistry registry;
    int calls = 0;

    QJsonObject actionSpec = prop(QStringLiteral("string"));
    actionSpec.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("info"), QStringLiteral("settings")});
    QJsonObject limitSpec = prop(QStringLiteral("integer"));
    limitSpec.insert(QStringLiteral("minimum"), 1);
    limitSpec.insert(QStringLiteral("maximum"), 100);
    QJsonObject properties;
    properties.insert(QStringLiteral("action"), actionSpec);
    properties.insert(QStringLiteral("limit"), limitSpec);
    properties.insert(QStringLiteral("verbose"), prop(QStringLiteral("boolean")));
    registry.addTool(makeTool(QStringLiteral("project"), schemaWith(properties, QJsonArray{QStringLiteral("action")}), &calls));

    SECTION("unknown tool returns nullopt (server maps it to -32602)")
    {
        CHECK(!registry.callTool(QStringLiteral("no_such_tool"), QJsonObject()).has_value());
        CHECK(calls == 0);
    }

    SECTION("valid args reach the handler")
    {
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("info"));
        args.insert(QStringLiteral("limit"), 10);
        const auto result = registry.callTool(QStringLiteral("project"), args);
        REQUIRE(result.has_value());
        CHECK(!result->isError);
        CHECK(calls == 1);
        CHECK(result->structured.value(QStringLiteral("action")).toString() == QStringLiteral("info"));
    }

    // Every validation failure: isError result (not an exception, not a
    // JSON-RPC error at this layer), handler NOT called, and the message
    // names the offending argument so the model can self-correct.
    const auto expectInvalid = [&registry, &calls](const QJsonObject &args, const QString &named) {
        const int before = calls;
        const auto result = registry.callTool(QStringLiteral("project"), args);
        REQUIRE(result.has_value());
        CHECK(result->isError);
        CHECK(!result->errorText.isEmpty());
        CHECK(result->errorText.contains(named));
        CHECK(calls == before);
    };

    SECTION("missing required argument")
    {
        expectInvalid(QJsonObject(), QStringLiteral("action"));
    }

    SECTION("enum violation")
    {
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("bogus"));
        expectInvalid(args, QStringLiteral("action"));
    }

    SECTION("wrong basic type (string where integer expected)")
    {
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("info"));
        args.insert(QStringLiteral("limit"), QStringLiteral("ten"));
        expectInvalid(args, QStringLiteral("limit"));
    }

    SECTION("boolean is not an integer")
    {
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("info"));
        args.insert(QStringLiteral("limit"), true);
        expectInvalid(args, QStringLiteral("limit"));
    }

    SECTION("unknown argument with additionalProperties:false")
    {
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("info"));
        args.insert(QStringLiteral("bogus"), 1);
        expectInvalid(args, QStringLiteral("bogus"));
    }

    SECTION("below minimum and above maximum")
    {
        QJsonObject low;
        low.insert(QStringLiteral("action"), QStringLiteral("info"));
        low.insert(QStringLiteral("limit"), 0);
        expectInvalid(low, QStringLiteral("limit"));
        QJsonObject high;
        high.insert(QStringLiteral("action"), QStringLiteral("info"));
        high.insert(QStringLiteral("limit"), 101);
        expectInvalid(high, QStringLiteral("limit"));
    }
}

// Stability (a05): hostile arguments against the schema validator,
// prompts/get and list cursors. Each case used to reach the handler or
// flood the reply before the caps were enforced on every branch.
TEST_CASE("MCP hostile argument caps", "[MCP][ToolRegistry][Stability]")
{
    Mcp::ToolRegistry registry;
    int calls = 0;
    QJsonObject properties;
    properties.insert(QStringLiteral("a"), prop(QStringLiteral("string")));
    registry.addTool(makeTool(QStringLiteral("strict"), schemaWith(properties), &calls));

    SECTION("10000 unknown fields: error budget caps the reply")
    {
        QJsonObject args;
        for (int i = 0; i < 10000; ++i) {
            args.insert(QStringLiteral("unknown_%1").arg(i), 1);
        }
        const auto result = registry.callTool(QStringLiteral("strict"), args);
        REQUIRE(result.has_value());
        CHECK(result->isError);
        CHECK(result->structured.value(QStringLiteral("validationErrors")).toArray().size() <= 50);
        CHECK(result->errorText.size() < 20000);
        CHECK(calls == 0);
    }

    SECTION("free-form nested object still gets depth/size caps")
    {
        QJsonObject freeSchema;
        freeSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
        freeSchema.insert(QStringLiteral("additionalProperties"), true);
        QJsonObject props;
        props.insert(QStringLiteral("free"), freeSchema);
        registry.addTool(makeTool(QStringLiteral("freeform"), schemaWith(props), &calls));
        QJsonValue deep = QString(300000, QLatin1Char('x'));
        for (int i = 0; i < 200; ++i) {
            QJsonObject level;
            level.insert(QStringLiteral("n"), deep);
            deep = level;
        }
        QJsonObject args;
        args.insert(QStringLiteral("free"), deep.toObject());
        const auto result = registry.callTool(QStringLiteral("freeform"), args);
        REQUIRE(result.has_value());
        CHECK(result->isError);
        CHECK(calls == 0);
    }

    SECTION("union integer type rejects values beyond int32")
    {
        QJsonObject spec;
        spec.insert(QStringLiteral("type"), QJsonArray{QStringLiteral("integer"), QStringLiteral("null")});
        QJsonObject props;
        props.insert(QStringLiteral("n"), spec);
        registry.addTool(makeTool(QStringLiteral("unionint"), schemaWith(props), &calls));
        QJsonObject args;
        args.insert(QStringLiteral("n"), 1e20);
        const auto result = registry.callTool(QStringLiteral("unionint"), args);
        REQUIRE(result.has_value());
        CHECK(result->isError);
        CHECK(calls == 0);
    }

    SECTION("maxLength counts code points, not UTF-16 units")
    {
        QJsonObject spec = prop(QStringLiteral("string"));
        spec.insert(QStringLiteral("maxLength"), 2);
        QJsonObject props;
        props.insert(QStringLiteral("e"), spec);
        registry.addTool(makeTool(QStringLiteral("emoji"), schemaWith(props), &calls));
        QJsonObject args;
        args.insert(QStringLiteral("e"), QString::fromUtf8("\xF0\x9F\x98\x80\xF0\x9F\x98\x80"));
        const auto result = registry.callTool(QStringLiteral("emoji"), args);
        REQUIRE(result.has_value());
        CHECK(!result->isError);
        CHECK(calls == 1);
    }

    SECTION("lone surrogate string is rejected")
    {
        QJsonObject args;
        QString bad;
        bad.append(QChar(0xD800));
        args.insert(QStringLiteral("a"), bad);
        const auto result = registry.callTool(QStringLiteral("strict"), args);
        REQUIRE(result.has_value());
        CHECK(result->isError);
        CHECK(calls == 0);
    }

    SECTION("prompts/get caps argument size and rejects unknown/non-string")
    {
        Mcp::Server server;
        QJsonObject huge;
        huge.insert(QStringLiteral("goal"), QString(100000, QLatin1Char('g')));
        QJsonObject params;
        params.insert(QStringLiteral("name"), QStringLiteral("rough_cut"));
        params.insert(QStringLiteral("arguments"), huge);
        CHECK(errorOf(server.handleMessage(makeRequest(QStringLiteral("prompts/get"), params)))
                  .value(QStringLiteral("code"))
                  .toInt()
              == -32602);

        QJsonObject wrongType;
        wrongType.insert(QStringLiteral("goal"), QJsonObject());
        params.insert(QStringLiteral("arguments"), wrongType);
        CHECK(errorOf(server.handleMessage(makeRequest(QStringLiteral("prompts/get"), params)))
                  .value(QStringLiteral("code"))
                  .toInt()
              == -32602);

        QJsonObject unknown;
        unknown.insert(QStringLiteral("goal"), QStringLiteral("cut"));
        unknown.insert(QStringLiteral("bogus"), QStringLiteral("x"));
        params.insert(QStringLiteral("arguments"), unknown);
        CHECK(errorOf(server.handleMessage(makeRequest(QStringLiteral("prompts/get"), params)))
                  .value(QStringLiteral("code"))
                  .toInt()
              == -32602);
    }

    SECTION("oversized resources/read uri and signed cursor are invalid params")
    {
        Mcp::Server server;
        QJsonObject params;
        params.insert(QStringLiteral("uri"), QString(5000, QLatin1Char('u')));
        CHECK(errorOf(server.handleMessage(makeRequest(QStringLiteral("resources/read"), params)))
                  .value(QStringLiteral("code"))
                  .toInt()
              == -32602);
        // base64("+5"): strict-digit cursor decoding rejects the sign.
        QJsonObject listParams;
        listParams.insert(QStringLiteral("cursor"), QStringLiteral("KzU="));
        CHECK(errorOf(server.handleMessage(makeRequest(QStringLiteral("tools/list"), listParams)))
                  .value(QStringLiteral("code"))
                  .toInt()
              == -32602);
    }
}

// ---------------------------------------------------------------------------
// Phase 1: server dispatch for resources/prompts/completion/logging,
// cancellation and pagination. Tools/resources are registered by the
// test through Server::registry(), so no Core/project is needed.
// ---------------------------------------------------------------------------

TEST_CASE("MCP resources dispatch", "[MCP][Server][Phase1]")
{
    Mcp::Server server;
    Mcp::ResourceDef resource;
    resource.uri = QStringLiteral("mcplive://project/info");
    resource.name = QStringLiteral("project-info");
    resource.title = QStringLiteral("Project info");
    resource.description = QStringLiteral("test resource");
    resource.mimeType = QStringLiteral("application/json");
    resource.read = []() {
        QJsonObject content;
        content.insert(QStringLiteral("projectOpen"), false);
        return Mcp::ToolResult::ok(content);
    };
    server.registry().addResource(resource);

    SECTION("resources/list contains the registered resource")
    {
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("resources/list"))));
        bool seen = false;
        for (const QJsonValue &item : result.value(QStringLiteral("resources")).toArray()) {
            const QJsonObject entry = item.toObject();
            if (entry.value(QStringLiteral("uri")).toString() == QStringLiteral("mcplive://project/info")) {
                seen = true;
                CHECK(entry.value(QStringLiteral("mimeType")).toString() == QStringLiteral("application/json"));
                CHECK(!entry.value(QStringLiteral("name")).toString().isEmpty());
            }
        }
        CHECK(seen);
    }

    SECTION("resources/read returns contents with JSON text")
    {
        QJsonObject params;
        params.insert(QStringLiteral("uri"), QStringLiteral("mcplive://project/info"));
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("resources/read"), params)));
        const QJsonArray contents = result.value(QStringLiteral("contents")).toArray();
        REQUIRE(contents.size() == 1);
        const QJsonObject content = contents.first().toObject();
        CHECK(content.value(QStringLiteral("uri")).toString() == QStringLiteral("mcplive://project/info"));
        CHECK(content.value(QStringLiteral("mimeType")).toString() == QStringLiteral("application/json"));
        CHECK(content.value(QStringLiteral("text")).toString().contains(QStringLiteral("projectOpen")));
    }

    SECTION("resources/read unknown uri: -32002 legacy, -32602 modern")
    {
        QJsonObject params;
        params.insert(QStringLiteral("uri"), QStringLiteral("mcplive://no/such/resource"));
        const QJsonObject legacyError = errorOf(server.handleMessage(makeRequest(QStringLiteral("resources/read"), params)));
        CHECK(legacyError.value(QStringLiteral("code")).toInt() == -32002);
        const QJsonObject modernError = errorOf(server.handleMessage(makeModernRequest(QStringLiteral("resources/read"), params)));
        CHECK(modernError.value(QStringLiteral("code")).toInt() == -32602);
    }

    SECTION("resources/templates/list is an empty array, not -32601")
    {
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("resources/templates/list"))));
        CHECK(result.value(QStringLiteral("resourceTemplates")).toArray().isEmpty());
    }

    SECTION("modern resources/list carries resultType and cache hints")
    {
        const QJsonObject result = resultOf(server.handleMessage(makeModernRequest(QStringLiteral("resources/list"))));
        CHECK(result.value(QStringLiteral("resultType")).toString() == QStringLiteral("complete"));
        CHECK(result.contains(QStringLiteral("ttlMs")));
        CHECK(result.contains(QStringLiteral("cacheScope")));
    }
}

TEST_CASE("MCP prompts/completion/logging/cancelled dispatch", "[MCP][Server][Phase1]")
{
    Mcp::Server server;

    SECTION("prompts/list returns the Phase 5 catalog")
    {
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("prompts/list"))));
        CHECK(result.value(QStringLiteral("prompts")).toArray().size() == 8);
    }

    SECTION("completion/complete returns empty values and total 0")
    {
        QJsonObject ref;
        ref.insert(QStringLiteral("type"), QStringLiteral("ref/prompt"));
        ref.insert(QStringLiteral("name"), QStringLiteral("no_such_prompt"));
        QJsonObject argument;
        argument.insert(QStringLiteral("name"), QStringLiteral("x"));
        argument.insert(QStringLiteral("value"), QString());
        QJsonObject params;
        params.insert(QStringLiteral("ref"), ref);
        params.insert(QStringLiteral("argument"), argument);
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("completion/complete"), params)));
        const QJsonObject completion = result.value(QStringLiteral("completion")).toObject();
        CHECK(completion.value(QStringLiteral("values")).toArray().isEmpty());
        CHECK(completion.value(QStringLiteral("total")).toInt(-1) == 0);
    }

    SECTION("logging/setLevel accepts a valid level")
    {
        QJsonObject params;
        params.insert(QStringLiteral("level"), QStringLiteral("warning"));
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("logging/setLevel"), params)));
        Q_UNUSED(result);
    }

    SECTION("notifications/cancelled has no response and server stays alive")
    {
        QJsonObject params;
        params.insert(QStringLiteral("requestId"), 999);
        QJsonObject notification;
        notification.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
        notification.insert(QStringLiteral("method"), QStringLiteral("notifications/cancelled"));
        notification.insert(QStringLiteral("params"), params);
        CHECK(!server.handleMessage(notification).has_value());
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("ping"))));
        CHECK(result.isEmpty());
    }
}

TEST_CASE("MCP tools/call through the registry", "[MCP][Server][Phase1]")
{
    Mcp::Server server;
    QJsonObject actionSpec = prop(QStringLiteral("string"));
    actionSpec.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("info"), QStringLiteral("settings")});
    QJsonObject properties;
    properties.insert(QStringLiteral("action"), actionSpec);
    server.registry().addTool(makeTool(QStringLiteral("project"), schemaWith(properties, QJsonArray{QStringLiteral("action")})));

    const auto call = [&server](const QString &name, const QJsonObject &args) {
        QJsonObject params;
        params.insert(QStringLiteral("name"), name);
        params.insert(QStringLiteral("arguments"), args);
        return server.handleMessage(makeRequest(QStringLiteral("tools/call"), params));
    };

    SECTION("registered tool is callable and listed")
    {
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("info"));
        const QJsonObject result = resultOf(call(QStringLiteral("project"), args));
        CHECK(result.value(QStringLiteral("isError")).toBool(true) == false);

        const QJsonObject list = resultOf(server.handleMessage(makeRequest(QStringLiteral("tools/list"))));
        bool seen = false;
        for (const QJsonValue &item : list.value(QStringLiteral("tools")).toArray()) {
            seen = seen || item.toObject().value(QStringLiteral("name")).toString() == QStringLiteral("project");
        }
        CHECK(seen);
    }

    SECTION("invalid arguments are an isError result naming the argument")
    {
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("bogus"));
        const QJsonObject result = resultOf(call(QStringLiteral("project"), args));
        CHECK(result.value(QStringLiteral("isError")).toBool(false) == true);
        bool namesArgument = false;
        for (const QJsonValue &item : result.value(QStringLiteral("content")).toArray()) {
            namesArgument = namesArgument || item.toObject().value(QStringLiteral("text")).toString().contains(QStringLiteral("action"));
        }
        CHECK(namesArgument);
    }

    SECTION("unknown tool is a JSON-RPC error, not an isError result")
    {
        const QJsonObject error = errorOf(call(QStringLiteral("no_such_tool"), QJsonObject()));
        CHECK(error.value(QStringLiteral("code")).toInt() == -32602);
    }
}

TEST_CASE("MCP tools/list pagination", "[MCP][Server][Phase1]")
{
    Mcp::Server server;
    // Enough tools that any sane page size paginates; the test adapts:
    // follow nextCursor until absent and require every tool exactly
    // once across pages (a single generous page also passes).
    constexpr int toolCount = 60;
    for (int i = 0; i < toolCount; ++i) {
        server.registry().addTool(makeTool(QStringLiteral("tool_%1").arg(i), schemaWith(QJsonObject())));
    }

    QSet<QString> seen;
    QString cursor;
    int pages = 0;
    do {
        QJsonObject params;
        if (!cursor.isEmpty()) {
            params.insert(QStringLiteral("cursor"), cursor);
        }
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("tools/list"), params)));
        for (const QJsonValue &item : result.value(QStringLiteral("tools")).toArray()) {
            const QString name = item.toObject().value(QStringLiteral("name")).toString();
            CHECK(!seen.contains(name)); // no repeats across pages
            seen.insert(name);
        }
        cursor = result.value(QStringLiteral("nextCursor")).toString();
        ++pages;
        REQUIRE(pages <= toolCount + 2); // cursor must make progress
    } while (!cursor.isEmpty());

    for (int i = 0; i < toolCount; ++i) {
        CHECK(seen.contains(QStringLiteral("tool_%1").arg(i)));
    }
    CHECK(seen.contains(QStringLiteral("app_status")));

    SECTION("cursor past the end is an empty page")
    {
        QJsonObject params;
        // base64("offset:999999"): the canonical server-issued cursor
        // form (sec-b4). A bare base64 number is a cursor this server
        // never issued and is rejected below, not guessed at.
        params.insert(QStringLiteral("cursor"), QStringLiteral("b2Zmc2V0Ojk5OTk5OQ=="));
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("tools/list"), params)));
        CHECK(result.value(QStringLiteral("tools")).toArray().isEmpty());
    }

    SECTION("garbage cursor is -32602")
    {
        QJsonObject params;
        params.insert(QStringLiteral("cursor"), QStringLiteral("!!!not-base64!!!"));
        const QJsonObject error = errorOf(server.handleMessage(makeRequest(QStringLiteral("tools/list"), params)));
        CHECK(error.value(QStringLiteral("code")).toInt() == -32602);
        // base64("999999"): well-formed base64, but not the canonical
        // "offset:<n>" form, so still a forged cursor.
        params.insert(QStringLiteral("cursor"), QStringLiteral("OTk5OTk5"));
        const QJsonObject bareError = errorOf(server.handleMessage(makeRequest(QStringLiteral("tools/list"), params)));
        CHECK(bareError.value(QStringLiteral("code")).toInt() == -32602);
    }
}

// ---------------------------------------------------------------------------
// Phase 2 contract tests: ids / transaction / permissions (PROTOCOL.md).
// Guarded by __has_include so this file builds before A1/A2/A7 land and
// exercises the real headers once they do. Only Core-free surface is
// called: malformed-id resolution, revision guard, dry_run/error paths
// of runMutation, schema augmentation, permission/path helpers.
// ---------------------------------------------------------------------------
#if __has_include("mcp/ids.h")
#include "mcp/ids.h"
TEST_CASE("MCP ids resolveId rejects malformed ids", "[MCP][Phase2][Ids]")
{
    CHECK_FALSE(Mcp::resolveId(QString()).has_value());
    CHECK_FALSE(Mcp::resolveId(QStringLiteral("nocolon")).has_value());
    CHECK_FALSE(Mcp::resolveId(QStringLiteral("clip:")).has_value());
    CHECK_FALSE(Mcp::resolveId(QStringLiteral(":123")).has_value());
    // Session form parses without a document (kind + session id).
    const auto session = Mcp::resolveId(QStringLiteral("clip:123"));
    if (session.has_value()) {
        CHECK(session->kind == QStringLiteral("clip"));
        CHECK(session->sessionId == 123);
        CHECK_FALSE(session->persistent);
    }
    // existingPersistentId never mints and is empty without a document.
    CHECK(Mcp::existingPersistentId(QStringLiteral("clip"), 123).isEmpty());
}

TEST_CASE("MCP expected_revision guard", "[MCP][Phase2][Ids]")
{
    Mcp::ToolResult error;
    QJsonObject noGuard;
    CHECK(Mcp::checkExpectedRevision(noGuard, error));
    QJsonObject matching;
    matching.insert(QStringLiteral("expected_revision"),
                    static_cast<qint64>(Mcp::currentRevision()));
    CHECK(Mcp::checkExpectedRevision(matching, error));
    QJsonObject stale;
    stale.insert(QStringLiteral("expected_revision"),
                 static_cast<qint64>(Mcp::currentRevision() + 999999));
    CHECK_FALSE(Mcp::checkExpectedRevision(stale, error));
    CHECK(error.isError);
    CHECK(error.errorText.contains(QStringLiteral("revision"), Qt::CaseInsensitive));
}
#endif

#if __has_include("mcp/transaction.h")
#include "mcp/transaction.h"
TEST_CASE("MCP runMutation dry_run and error paths", "[MCP][Phase2][Transaction]")
{
    SECTION("dry_run reaches fn as dry and marks the result")
    {
        bool sawDry = false;
        QJsonObject args;
        args.insert(QStringLiteral("dry_run"), true);
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("test_mutation"), args, [&sawDry](bool dryRun) {
                sawDry = dryRun;
                QJsonObject structured;
                structured.insert(QStringLiteral("planned"), true);
                return Mcp::ToolResult::ok(structured);
            });
        CHECK(sawDry);
        CHECK_FALSE(result.isError);
        CHECK(result.structured.value(QStringLiteral("dry_run")).toBool());
        CHECK(result.structured.contains(QStringLiteral("revision")));
    }
    SECTION("fn error propagates as isError")
    {
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("test_mutation"), QJsonObject(),
            [](bool) { return Mcp::ToolResult::error(QStringLiteral("boom: fix it")); });
        CHECK(result.isError);
        CHECK(result.errorText.contains(QStringLiteral("boom")));
    }
    SECTION("stale expected_revision blocks fn")
    {
        bool called = false;
        QJsonObject args;
        args.insert(QStringLiteral("expected_revision"), qint64(999999999));
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("test_mutation"), args, [&called](bool) {
                called = true;
                return Mcp::ToolResult::ok(QJsonObject());
            });
        CHECK_FALSE(called);
        CHECK(result.isError);
    }
    SECTION("fractional or huge expected_revision never matches")
    {
        for (double bad : {0.5, 1e30, -1.0}) {
            QJsonObject args;
            args.insert(QStringLiteral("expected_revision"), bad);
            bool called = false;
            const Mcp::ToolResult result = Mcp::runMutation(
                QStringLiteral("test_mutation"), args, [&called](bool) {
                    called = true;
                    return Mcp::ToolResult::ok(QJsonObject());
                });
            CHECK_FALSE(called);
            CHECK(result.isError);
        }
    }
    SECTION("fn error resets depth and the next mutation runs")
    {
        // No throwing-fn section: the app builds -fno-exceptions (only
        // tests/ enables them), so runMutation cannot contain an
        // exception -- one thrown here unwinds through frames with no
        // cleanup registered, the DepthGuard destructor never runs,
        // and mutationDepth leaks for the rest of the process (that
        // leak is what used to fail the nested-dry_run section below
        // and the MRTR elicitation case with a spurious "busy").
        // Contract (transaction.h): fn reports failure via ToolResult
        // and must not throw. What is guaranteed, and checked here,
        // is depth reset on the error path.
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("test_mutation"), QJsonObject(),
            [](bool) { return Mcp::ToolResult::error(QStringLiteral("boom: fix it")); });
        CHECK(result.isError);
        CHECK_FALSE(Mcp::mutationInProgress());
        // Next mutation is not stuck behind a dangling macro/depth.
        const Mcp::ToolResult next = Mcp::runMutation(
            QStringLiteral("test_mutation"), QJsonObject(),
            [](bool) { return Mcp::ToolResult::ok(QJsonObject()); });
        CHECK_FALSE(next.isError);
        CHECK_FALSE(Mcp::mutationInProgress());
    }
    SECTION("nested call inherits outer dry_run")
    {
        bool innerDry = false;
        QJsonObject args;
        args.insert(QStringLiteral("dry_run"), true);
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("test_mutation"), args, [&innerDry](bool) {
                return Mcp::runMutationNested(QStringLiteral("inner"), QJsonObject(),
                                               [&innerDry](bool dryRun) {
                                                   innerDry = dryRun;
                                                   return Mcp::ToolResult::ok(QJsonObject());
                                               });
            });
        CHECK_FALSE(result.isError);
        CHECK(innerDry);
    }
    SECTION("mutationArgsSchema adds the three conventions")
    {
        QJsonObject properties;
        properties.insert(QStringLiteral("frame"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}});
        const QJsonObject schema = Mcp::mutationArgsSchema(properties, QJsonArray{QStringLiteral("frame")});
        const QJsonObject props = schema.value(QStringLiteral("properties")).toObject();
        CHECK(props.contains(QStringLiteral("frame")));
        CHECK(props.contains(QStringLiteral("dry_run")));
        CHECK(props.contains(QStringLiteral("expected_revision")));
        CHECK(props.contains(QStringLiteral("confirm_token")));
        CHECK(schema.value(QStringLiteral("additionalProperties")).toBool(true) == false);
    }
}
#endif

#if __has_include("mcp/permissions.h")
#include "mcp/permissions.h"
#include <QDir>
#include <QTemporaryDir>
TEST_CASE("MCP permissions helpers", "[MCP][Phase2][Permissions]")
{
    // Mode is one of the three contract values (env-driven, default edit).
    const Mcp::PermissionMode mode = Mcp::permissionMode();
    CHECK((mode == Mcp::PermissionMode::ReadOnly || mode == Mcp::PermissionMode::Edit ||
           mode == Mcp::PermissionMode::Full));
    SECTION("confirm tokens are non-empty and distinct")
    {
        const QString a = Mcp::issueConfirmToken(QStringLiteral("clip_remove"), QJsonObject());
        const QString b = Mcp::issueConfirmToken(QStringLiteral("clip_remove"), QJsonObject());
        CHECK_FALSE(a.isEmpty());
        CHECK(a != b);
    }
    SECTION("pathAllowed rejects empty path")
    {
        CHECK_FALSE(Mcp::pathAllowed(QString(), true));
        CHECK_FALSE(Mcp::pathAllowed(QString(), false));
    }
    SECTION("gate checks each path argument against its own direction's roots")
    {
        // Disjoint read/write roots: the input "path" of an audio job
        // start is a read, its "output_path" a write. Checking the
        // input against the write roots refused read-only media and
        // allowed reading from write-only roots.
        QTemporaryDir roots;
        REQUIRE(roots.isValid());
        REQUIRE(QDir().mkpath(QString(roots.path() + QStringLiteral("/read"))));
        REQUIRE(QDir().mkpath(QString(roots.path() + QStringLiteral("/write"))));
        const QByteArray oldRead = qgetenv("MCPLIVE_MCP_READ_ROOTS");
        const QByteArray oldWrite = qgetenv("MCPLIVE_MCP_WRITE_ROOTS");
        const QByteArray oldMode = qgetenv("MCPLIVE_MCP_PERMISSIONS");
        qputenv("MCPLIVE_MCP_READ_ROOTS", (QString(roots.path() + QStringLiteral("/read"))).toUtf8());
        qputenv("MCPLIVE_MCP_WRITE_ROOTS", (QString(roots.path() + QStringLiteral("/write"))).toUtf8());
        qputenv("MCPLIVE_MCP_PERMISSIONS", "edit");
        const QString inRead = QString(roots.path() + QStringLiteral("/read/in.wav"));
        const QString inWrite = QString(roots.path() + QStringLiteral("/write/in.wav"));
        Mcp::ToolResult error;
        for (const QString &tool : {QStringLiteral("transcribe"), QStringLiteral("ai_silence"),
                                    QStringLiteral("ai_separate"), QStringLiteral("ai_denoise"),
                                    QStringLiteral("ai_colorize"), QStringLiteral("ai_detect"),
                                    QStringLiteral("ai_interpolate"), QStringLiteral("ai_matting"),
                                    QStringLiteral("ai_stabilize"), QStringLiteral("ai_upscale")}) {
            INFO(tool.toStdString());
            CHECK(Mcp::checkPermission(tool, {{QStringLiteral("action"), QStringLiteral("start")},
                                              {QStringLiteral("path"), inRead}}, error));
            CHECK_FALSE(Mcp::checkPermission(tool, {{QStringLiteral("action"), QStringLiteral("start")},
                                                    {QStringLiteral("path"), inWrite}}, error));
            CHECK(error.structured.value(QStringLiteral("code")).toString()
                  == QStringLiteral("outside_allowed_roots"));
        }
        // The output side of the same call stays write-checked.
        CHECK(Mcp::checkPermission(QStringLiteral("ai_denoise"),
                                   {{QStringLiteral("action"), QStringLiteral("start")},
                                    {QStringLiteral("path"), inRead},
                                    {QStringLiteral("output_path"), QString(roots.path() + QStringLiteral("/write/o.wav"))}},
                                   error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("ai_denoise"),
                                         {{QStringLiteral("action"), QStringLiteral("start")},
                                          {QStringLiteral("path"), inRead},
                                          {QStringLiteral("output_path"), QString(roots.path() + QStringLiteral("/read/o.wav"))}},
                                         error));
        // ai_search "paths" are read inputs for index and query.
        for (const QString &action : {QStringLiteral("index"), QStringLiteral("query")}) {
            INFO(action.toStdString());
            CHECK(Mcp::checkPermission(QStringLiteral("ai_search"),
                                       {{QStringLiteral("action"), action},
                                        {QStringLiteral("paths"), QJsonArray{inRead}}},
                                       error));
            CHECK_FALSE(Mcp::checkPermission(QStringLiteral("ai_search"),
                                             {{QStringLiteral("action"), action},
                                              {QStringLiteral("paths"), QJsonArray{inWrite}}},
                                             error));
        }
        // ai_voice "destination" is an enum (bin|clip|file), not a
        // path; only its "output_path" is root-checked.
        CHECK(Mcp::checkPermission(QStringLiteral("ai_voice"),
                                   {{QStringLiteral("action"), QStringLiteral("start")},
                                    {QStringLiteral("destination"), QStringLiteral("bin")}},
                                   error));
        CHECK(Mcp::checkPermission(QStringLiteral("ai_voice"),
                                   {{QStringLiteral("action"), QStringLiteral("start")},
                                    {QStringLiteral("destination"), QStringLiteral("file")},
                                    {QStringLiteral("output_path"), QString(roots.path() + QStringLiteral("/write/v.wav"))}},
                                   error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("ai_voice"),
                                         {{QStringLiteral("action"), QStringLiteral("start")},
                                          {QStringLiteral("destination"), QStringLiteral("file")},
                                          {QStringLiteral("output_path"), QString(roots.path() + QStringLiteral("/read/v.wav"))}},
                                         error));
        // Remaining ai_* pure path keys, each in its own direction:
        // workflow/reference/model files are read, the stabilize
        // analysis file is written.
        CHECK(Mcp::checkPermission(QStringLiteral("ai_generate"),
                                   {{QStringLiteral("action"), QStringLiteral("start")},
                                    {QStringLiteral("workflow_path"), inRead},
                                    {QStringLiteral("output_path"), QString(roots.path() + QStringLiteral("/write/g.png"))}},
                                   error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("ai_generate"),
                                         {{QStringLiteral("action"), QStringLiteral("start")},
                                          {QStringLiteral("workflow_path"), inWrite},
                                          {QStringLiteral("output_path"), QString(roots.path() + QStringLiteral("/write/g.png"))}},
                                         error));
        CHECK(Mcp::checkPermission(QStringLiteral("ai_voice"),
                                   {{QStringLiteral("action"), QStringLiteral("start")},
                                    {QStringLiteral("reference_audio_path"), inRead}},
                                   error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("ai_voice"),
                                         {{QStringLiteral("action"), QStringLiteral("start")},
                                          {QStringLiteral("reference_audio_path"), inWrite}},
                                         error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("ai_silence"),
                                         {{QStringLiteral("action"), QStringLiteral("start")},
                                          {QStringLiteral("path"), inRead},
                                          {QStringLiteral("model_path"), inWrite}},
                                         error));
        CHECK(Mcp::checkPermission(QStringLiteral("ai_stabilize"),
                                   {{QStringLiteral("action"), QStringLiteral("start")},
                                    {QStringLiteral("path"), inRead},
                                    {QStringLiteral("analysis_path"), QString(roots.path() + QStringLiteral("/write/a.trf"))}},
                                   error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("ai_stabilize"),
                                         {{QStringLiteral("action"), QStringLiteral("start")},
                                          {QStringLiteral("path"), inRead},
                                          {QStringLiteral("analysis_path"), QString(roots.path() + QStringLiteral("/read/a.trf"))}},
                                         error));
        // Neighboring tools audited with the ai_* ones: media_relink
        // and interchange import read their "path", render writes
        // its chapters sidecar.
        CHECK(Mcp::checkPermission(QStringLiteral("media_relink"), {{QStringLiteral("path"), inRead}}, error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("media_relink"), {{QStringLiteral("path"), inWrite}}, error));
        CHECK(Mcp::checkPermission(QStringLiteral("media_relink"),
                                   {{QStringLiteral("search_folder"), QString(roots.path() + QStringLiteral("/read"))}}, error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("media_relink"),
                                         {{QStringLiteral("search_folder"), QString(roots.path() + QStringLiteral("/write"))}}, error));
        CHECK(Mcp::checkPermission(QStringLiteral("interchange"),
                                   {{QStringLiteral("action"), QStringLiteral("import_otio")},
                                    {QStringLiteral("path"), inRead}},
                                   error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("interchange"),
                                         {{QStringLiteral("action"), QStringLiteral("import_otio")},
                                          {QStringLiteral("path"), inWrite}},
                                         error));
        CHECK(Mcp::checkPermission(QStringLiteral("interchange"),
                                   {{QStringLiteral("action"), QStringLiteral("export_otio")},
                                    {QStringLiteral("path"), QString(roots.path() + QStringLiteral("/write/x.otio"))}},
                                   error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("render"),
                                         {{QStringLiteral("action"), QStringLiteral("start")},
                                          {QStringLiteral("output_path"), QString(roots.path() + QStringLiteral("/write/r.mp4"))},
                                          {QStringLiteral("chapters_path"), QString(roots.path() + QStringLiteral("/read/r.txt"))}},
                                         error));
        // Listing voices mutates nothing: allowed in read-only,
        // while starting synthesis stays refused there.
        qputenv("MCPLIVE_MCP_PERMISSIONS", "read-only");
        CHECK(Mcp::checkPermission(QStringLiteral("ai_voice"),
                                   {{QStringLiteral("action"), QStringLiteral("voices")}}, error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("ai_voice"),
                                         {{QStringLiteral("action"), QStringLiteral("start")},
                                          {QStringLiteral("destination"), QStringLiteral("bin")}},
                                         error));
        // ai_search query only ranks the existing index: allowed in
        // read-only, while index (writes the cache) stays refused.
        CHECK(Mcp::checkPermission(QStringLiteral("ai_search"),
                                   {{QStringLiteral("action"), QStringLiteral("query")},
                                    {QStringLiteral("text"), QStringLiteral("cat")}},
                                   error));
        CHECK_FALSE(Mcp::checkPermission(QStringLiteral("ai_search"),
                                         {{QStringLiteral("action"), QStringLiteral("index")},
                                          {QStringLiteral("paths"), QJsonArray{inRead}}},
                                         error));
        qputenv("MCPLIVE_MCP_READ_ROOTS", oldRead);
        qputenv("MCPLIVE_MCP_WRITE_ROOTS", oldWrite);
        qputenv("MCPLIVE_MCP_PERMISSIONS", oldMode);
    }
}
#endif

// ---------------------------------------------------------------------------
// Phase 3 contract tests: discovery / local socket / notifications.
// Guarded by __has_include so this file builds before A6/A1/A5 land and
// exercises the real headers once they do. Only Core-free surface:
// discovery file round-trip + permissions, token generation, local
// socket auth handshake, subscribe dispatch through the Server.
// ---------------------------------------------------------------------------
#if __has_include("mcp/discovery.h")
#include "mcp/discovery.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

TEST_CASE("MCP discovery file round-trip", "[MCP][Phase3][Discovery]")
{
    QTemporaryDir runtimeDir;
    REQUIRE(runtimeDir.isValid());
    qputenv("XDG_RUNTIME_DIR", runtimeDir.path().toUtf8());

    SECTION("tokens are non-empty and distinct")
    {
        const QString a = Mcp::generateToken();
        const QString b = Mcp::generateToken();
        CHECK_FALSE(a.isEmpty());
        CHECK(a != b);
    }
    SECTION("write/read/remove with 0600 permissions")
    {
        Mcp::DiscoveryInfo info;
        info.socketName = QStringLiteral("mcplive-mcp-test");
        info.token = Mcp::generateToken();
        info.pid = 4242;
        QString error;
        REQUIRE(Mcp::writeDiscoveryFile(info, &error));
        const QString path = Mcp::discoveryFilePath();
        CHECK(path.startsWith(runtimeDir.path()));
        const QFileDevice::Permissions perms = QFileInfo(path).permissions();
        // Owner-only: the token inside is the GUI session credential.
        CHECK_FALSE(perms.testFlag(QFileDevice::ReadGroup));
        CHECK_FALSE(perms.testFlag(QFileDevice::ReadOther));
        const auto readBack = Mcp::readDiscoveryFile();
        REQUIRE(readBack.has_value());
        CHECK(readBack->socketName == info.socketName);
        CHECK(readBack->token == info.token);
        CHECK(readBack->pid == info.pid);
        Mcp::removeDiscoveryFile();
        CHECK_FALSE(Mcp::readDiscoveryFile().has_value());
    }
    qunsetenv("XDG_RUNTIME_DIR");
}
#endif

#if __has_include("mcp/transport/localsockettransport.h")
#include "mcp/transport/localsockettransport.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QLocalSocket>

namespace {
// Pump the event loop until pred() or timeout; mcptest has no QtTest.
bool pumpUntil(const std::function<bool()> &pred, int timeoutMs = 3000)
{
    QElapsedTimer timer;
    timer.start();
    while (!pred() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    return pred();
}
} // namespace

TEST_CASE("MCP local socket transport auth", "[MCP][Phase3][LocalSocket]")
{
    const QString socketName = QStringLiteral("mcplive-mcp-test-%1").arg(QCoreApplication::applicationPid());
    // listen() refuses auth tokens shorter than 32 characters (same
    // floor as the HTTP transport; generateToken() issues 64 hex).
    // The old 27-char test token tripped that floor, so the REQUIRE
    // below failed and the auth sections never ran.
    const QString token = QStringLiteral("test-token-0123456789abcdef0123456789");
    {
        Mcp::LocalSocketTransport shortTokenTransport;
        QString shortError;
        CHECK_FALSE(shortTokenTransport.listen(socketName, QStringLiteral("test-token-0123456789abcdef"), &shortError));
        CHECK_FALSE(shortTokenTransport.isListening());
    }
    Mcp::LocalSocketTransport transport;
    QString error;
    REQUIRE(transport.listen(socketName, token, &error));
    CHECK(transport.isListening());
    CHECK(transport.clientCount() == 0);

    SECTION("wrong token is disconnected, no message delivered")
    {
        bool delivered = false;
        QObject::connect(&transport, &Mcp::LocalSocketTransport::messageReceived, &transport,
                         [&delivered](quint64, const QJsonObject &) { delivered = true; });
        QLocalSocket client;
        client.connectToServer(socketName);
        REQUIRE(pumpUntil([&client] { return client.state() == QLocalSocket::ConnectedState; }));
        client.write("{\"mcplive_auth\":\"wrong\"}\n");
        client.flush();
        CHECK(pumpUntil([&client] { return client.state() == QLocalSocket::UnconnectedState; }));
        CHECK_FALSE(delivered);
        CHECK(transport.clientCount() == 0);
    }
    SECTION("right token handshakes and NDJSON flows both ways")
    {
        quint64 seenClient = 0;
        QJsonObject seenMessage;
        QObject::connect(&transport, &Mcp::LocalSocketTransport::messageReceived, &transport,
                         [&seenClient, &seenMessage](quint64 clientId, const QJsonObject &message) {
                             seenClient = clientId;
                             seenMessage = message;
                         });
        QLocalSocket client;
        client.connectToServer(socketName);
        REQUIRE(pumpUntil([&client] { return client.state() == QLocalSocket::ConnectedState; }));
        client.write(QByteArray("{\"mcplive_auth\":\"") + token.toUtf8() + "\"}\n");
        client.flush();
        REQUIRE(pumpUntil([&client] { return client.canReadLine(); }));
        CHECK(client.readLine().contains("ok"));
        CHECK(transport.clientCount() == 1);
        client.write("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"ping\"}\n");
        client.flush();
        REQUIRE(pumpUntil([&seenMessage] { return !seenMessage.isEmpty(); }));
        CHECK(seenMessage.value(QStringLiteral("method")).toString() == QStringLiteral("ping"));
        QJsonObject reply;
        reply.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
        reply.insert(QStringLiteral("id"), 7);
        reply.insert(QStringLiteral("result"), QJsonObject());
        transport.sendMessage(seenClient, reply);
        REQUIRE(pumpUntil([&client] { return client.canReadLine(); }));
        CHECK(client.readLine().contains("\"id\":7"));
        transport.disconnectAll();
        CHECK(pumpUntil([&transport] { return transport.clientCount() == 0; }));
    }
    transport.close();
    CHECK_FALSE(transport.isListening());
}
#endif

#if __has_include("mcp/notifications.h")
#include "mcp/notifications.h"
TEST_CASE("MCP notifications subscribe dispatch", "[MCP][Phase3][Notifications]")
{
    // Dispatch contract (A5): subscribe/unsubscribe answer a result,
    // unknown uri is -32602 naming the uri. Exercised through the
    // Server so A4's wiring is covered too; if dispatch is not wired
    // yet this fails loudly instead of silently passing.
    Mcp::Server server;
    const quint64 notifId = Mcp::Notifications::registerClient([](const QJsonObject &) {});
    server.setNotificationsClientId(notifId);
    QJsonObject params;
    params.insert(QStringLiteral("uri"), QStringLiteral("mcplive://project/info"));
    const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("resources/subscribe"), params)));
    CHECK((result.isEmpty() || result.contains(QStringLiteral("subscribed"))));
    const QJsonObject unsub = resultOf(server.handleMessage(makeRequest(QStringLiteral("resources/unsubscribe"), params, 2)));
    CHECK((unsub.isEmpty() || unsub.contains(QStringLiteral("subscribed"))));
    QJsonObject badParams;
    badParams.insert(QStringLiteral("uri"), QStringLiteral("mcplive://nope"));
    const QJsonObject error = errorOf(server.handleMessage(makeRequest(QStringLiteral("resources/subscribe"), badParams, 3)));
    CHECK(error.value(QStringLiteral("code")).toInt() == -32002); // legacy resource-not-found
    // With a registered notifications channel, subscribe is advertised.
    QJsonObject initParams;
    initParams.insert(QStringLiteral("protocolVersion"), QStringLiteral("2025-11-25"));
    initParams.insert(QStringLiteral("capabilities"), QJsonObject());
    const QJsonObject init = resultOf(server.handleMessage(makeRequest(QStringLiteral("initialize"), initParams, 4)));
    CHECK(init.value(QStringLiteral("capabilities"))
              .toObject()
              .value(QStringLiteral("resources"))
              .toObject()
              .value(QStringLiteral("subscribe"))
              .toBool());
    Mcp::Notifications::unregisterClient(notifId);
}
#endif

// Phase 4 write tools (A1-A7): each header is optional at compile time
// so this test builds before integration; when present, registration
// must expose the tool with an action enum in its schema. Handler
// behaviour needs Core/timeline and is covered by the golden harness
// against the real binary, not here.
#if __has_include("mcp/tools/writetools_effects.h")
#include "mcp/tools/writetools_effects.h"
TEST_CASE("MCP effect_edit registration", "[MCP][Phase4][Effects]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerEffectsWriteTools(registry);
    const Mcp::ToolDef *tool = registry.findTool(QStringLiteral("effect_edit"));
    REQUIRE(tool != nullptr);
    CHECK(tool->inputSchema.value(QStringLiteral("properties")).toObject().contains(QStringLiteral("action")));
}
#endif

#if __has_include("mcp/tools/writetools_transitions.h")
#include "mcp/tools/writetools_transitions.h"
TEST_CASE("MCP transition_edit registration", "[MCP][Phase4][Transitions]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerTransitionsWriteTools(registry);
    CHECK(registry.findTool(QStringLiteral("transition_edit")) != nullptr);
}
#endif

#if __has_include("mcp/tools/writetools_keyframes.h")
#include "mcp/tools/writetools_keyframes.h"
TEST_CASE("MCP keyframes registration", "[MCP][Phase4][Keyframes]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerKeyframesWriteTools(registry);
    CHECK(registry.findTool(QStringLiteral("keyframes")) != nullptr);
}
#endif

#if __has_include("mcp/tools/writetools_titles.h")
#include "mcp/tools/writetools_titles.h"
TEST_CASE("MCP title_edit registration", "[MCP][Phase4][Titles]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerTitlesWriteTools(registry);
    CHECK(registry.findTool(QStringLiteral("title_edit")) != nullptr);
}
#endif

#if __has_include("mcp/tools/writetools_subtitles.h")
#include "mcp/tools/writetools_subtitles.h"
TEST_CASE("MCP subtitles registration", "[MCP][Phase4][Subtitles]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerSubtitlesWriteTools(registry);
    CHECK(registry.findTool(QStringLiteral("subtitles")) != nullptr);
}
#endif

#if __has_include("mcp/tools/writetools_audio.h")
#include "mcp/tools/writetools_audio.h"
TEST_CASE("MCP audio_edit registration", "[MCP][Phase4][Audio]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerAudioWriteTools(registry);
    CHECK(registry.findTool(QStringLiteral("audio_edit")) != nullptr);
}
#endif

#if __has_include("mcp/tools/writetools_media.h")
#include "mcp/tools/writetools_media.h"
TEST_CASE("MCP media relink/proxy registration", "[MCP][Phase4][Media]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerMediaWriteTools(registry);
    CHECK(registry.findTool(QStringLiteral("media_relink")) != nullptr);
    CHECK(registry.findTool(QStringLiteral("media_proxy")) != nullptr);
}
#endif

// Phase 5 perception/workflow tools (A1-A7): same optional-header
// pattern as Phase 4. Registration only; rendering/analysis behaviour
// needs Core/MLT and is covered by golden 45-52 against the real
// binary (and the mock for protocol shape).
#if __has_include("mcp/tools/perception_preview.h")
#include "mcp/tools/perception_preview.h"
TEST_CASE("MCP preview_frame registration", "[MCP][Phase5][Preview]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerPreviewTools(registry);
    const Mcp::ToolDef *tool = registry.findTool(QStringLiteral("preview_frame"));
    REQUIRE(tool != nullptr);
    CHECK(tool->inputSchema.value(QStringLiteral("properties")).toObject().contains(QStringLiteral("frame")));
}
#endif

#if __has_include("mcp/tools/perception_contact.h")
#include "mcp/tools/perception_contact.h"
TEST_CASE("MCP contact_sheet/waveform registration", "[MCP][Phase5][Contact]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerContactWaveTools(registry);
    CHECK(registry.findTool(QStringLiteral("contact_sheet")) != nullptr);
    CHECK(registry.findTool(QStringLiteral("waveform")) != nullptr);
}
#endif

#if __has_include("mcp/tools/perception_qc.h")
#include "mcp/tools/perception_qc.h"
TEST_CASE("MCP qc_report registration", "[MCP][Phase5][Qc]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerQcTools(registry);
    CHECK(registry.findTool(QStringLiteral("qc_report")) != nullptr);
}
#endif

#if __has_include("mcp/tools/perception_monitor.h")
#include "mcp/tools/perception_monitor.h"
TEST_CASE("MCP monitor registration", "[MCP][Phase5][Monitor]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerMonitorTools(registry);
    const Mcp::ToolDef *tool = registry.findTool(QStringLiteral("monitor"));
    REQUIRE(tool != nullptr);
    CHECK(tool->inputSchema.value(QStringLiteral("properties")).toObject().contains(QStringLiteral("action")));
}
#endif

#if __has_include("mcp/tools/analyze_tools.h")
#include "mcp/tools/analyze_tools.h"
TEST_CASE("MCP media_analyze registration", "[MCP][Phase5][Analyze]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerAnalyzeTools(registry);
    CHECK(registry.findTool(QStringLiteral("media_analyze")) != nullptr);
}
#endif

#if __has_include("mcp/tools/workflow_tools.h")
#include "mcp/tools/workflow_tools.h"
TEST_CASE("MCP edit_workflow registration", "[MCP][Phase5][Workflow]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerWorkflowTools(registry);
    const Mcp::ToolDef *tool = registry.findTool(QStringLiteral("edit_workflow"));
    REQUIRE(tool != nullptr);
    CHECK(tool->inputSchema.value(QStringLiteral("properties")).toObject().contains(QStringLiteral("action")));
}
#endif

#if __has_include("mcp/prompts.h")
#include "mcp/prompts.h"
TEST_CASE("MCP prompts registration", "[MCP][Phase5][Prompts]")
{
    // prompts.h surface is A7's; only require the header to compile
    // standalone here. Behaviour pinned by golden 52.
    SUCCEED("mcp/prompts.h present");
}
#endif

// Phase 6 render/jobs/interchange/transcribe/validate/tasks (A1-A7):
// optional-header registration pattern; behaviour pinned by golden
// 53-60 against the real binary (mock for protocol shape).
#if __has_include("mcp/tools/render_tools.h")
#include "mcp/tools/render_tools.h"
TEST_CASE("MCP render registration", "[MCP][Phase6][Render]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerRenderTools(registry);
    const Mcp::ToolDef *tool = registry.findTool(QStringLiteral("render"));
    REQUIRE(tool != nullptr);
    CHECK(tool->inputSchema.value(QStringLiteral("properties")).toObject().contains(QStringLiteral("action")));
}
#endif

#if __has_include("mcp/tools/jobs_tools.h")
#include "mcp/tools/jobs_tools.h"
TEST_CASE("MCP jobs registration", "[MCP][Phase6][Jobs]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerJobsTools(registry);
    CHECK(registry.findTool(QStringLiteral("jobs")) != nullptr);
}
#endif

// Phase 18 editor Python scripts (a02): list/describe/run over a temp
// script dir injected via MCPLIVE_SCRIPTS_DIRS. dry_run and validation
// are synchronous; the real run is a job, pumped to completion.
#if __has_include("mcp/tools/scripttools.h")
#include "mcp/tools/scripttools.h"
#include "mcp/jobs.h"

TEST_CASE("MCP scripts list describe run", "[MCP][Phase18][Scripts]")
{
    QTemporaryDir scriptDir;
    REQUIRE(scriptDir.isValid());
    const auto writeFile = [](const QString &path, const QByteArray &content) {
        QFile file(path);
        REQUIRE(file.open(QIODevice::WriteOnly));
        file.write(content);
    };
    writeFile(scriptDir.filePath(QStringLiteral("echo_params.py")),
              "import json, sys\n"
              "data = json.load(sys.stdin)\n"
              "print(json.dumps({'got': data['params']}))\n");
    writeFile(scriptDir.filePath(QStringLiteral("echo_params.json")),
              "{\"id\": \"echo_params\", \"name\": \"Echo params\", \"category\": \"test\","
              " \"parameters\": [{\"name\": \"threshold\", \"type\": \"number\", \"minimum\": 0,"
              " \"maximum\": 1, \"default\": 0.5},"
              " {\"name\": \"label\", \"type\": \"string\", \"required\": true}]}");
    writeFile(scriptDir.filePath(QStringLiteral("bare.py")), "print('{\"ok\": true}')\n");
    qputenv("MCPLIVE_SCRIPTS_DIRS", scriptDir.path().toUtf8());

    Mcp::ToolRegistry registry;
    Mcp::registerScriptTools(registry);
    REQUIRE(registry.findTool(QStringLiteral("scripts")) != nullptr);
    const auto call = [&registry](const QJsonObject &args) {
        auto result = registry.callTool(QStringLiteral("scripts"), args);
        REQUIRE(result.has_value());
        return *result;
    };

    SECTION("list and describe expose the manifest")
    {
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("list"));
        args.insert(QStringLiteral("query"), QStringLiteral("echo"));
        const Mcp::ToolResult listed = call(args);
        CHECK_FALSE(listed.isError);
        CHECK(listed.structured.value(QStringLiteral("count")).toInt() == 1);

        args = QJsonObject();
        args.insert(QStringLiteral("action"), QStringLiteral("describe"));
        args.insert(QStringLiteral("script_id"), QStringLiteral("echo_params"));
        const Mcp::ToolResult described = call(args);
        CHECK_FALSE(described.isError);
        const QJsonObject schema = described.structured.value(QStringLiteral("parameter_schema")).toObject();
        CHECK(schema.value(QStringLiteral("properties")).toObject().contains(QStringLiteral("threshold")));
        CHECK(schema.value(QStringLiteral("required")).toArray().contains(QStringLiteral("label")));
    }

    SECTION("dry_run applies defaults, invalid params are rejected")
    {
        QJsonObject params;
        params.insert(QStringLiteral("label"), QStringLiteral("x"));
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("run"));
        args.insert(QStringLiteral("script_id"), QStringLiteral("echo_params"));
        args.insert(QStringLiteral("params"), params);
        args.insert(QStringLiteral("dry_run"), true);
        const Mcp::ToolResult dry = call(args);
        CHECK_FALSE(dry.isError);
        CHECK(dry.structured.value(QStringLiteral("effective_params")).toObject()
                  .value(QStringLiteral("threshold")).toDouble() == 0.5);

        params.insert(QStringLiteral("threshold"), 2.0); // above maximum
        args.insert(QStringLiteral("params"), params);
        const Mcp::ToolResult invalid = call(args);
        CHECK(invalid.isError);
        CHECK(invalid.structured.value(QStringLiteral("code")).toString() == QStringLiteral("invalid_params"));
    }

    SECTION("unknown script id teaches the available ids")
    {
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("describe"));
        args.insert(QStringLiteral("script_id"), QStringLiteral("nope"));
        const Mcp::ToolResult missing = call(args);
        CHECK(missing.isError);
        CHECK(missing.structured.value(QStringLiteral("code")).toString() == QStringLiteral("script_not_found"));
    }

    SECTION("run executes as a job and parses JSON output")
    {
        QJsonObject params;
        params.insert(QStringLiteral("label"), QStringLiteral("hello"));
        QJsonObject args;
        args.insert(QStringLiteral("action"), QStringLiteral("run"));
        args.insert(QStringLiteral("script_id"), QStringLiteral("echo_params"));
        args.insert(QStringLiteral("params"), params);
        const Mcp::ToolResult started = call(args);
        REQUIRE_FALSE(started.isError);
        const QString jobId = started.structured.value(QStringLiteral("job_id")).toString();
        REQUIRE(jobId.startsWith(QStringLiteral("job:")));
        Mcp::Job job;
        const bool done = pumpUntil([&]() {
            return Mcp::JobRegistry::instance().get(jobId, job) && Mcp::jobStateIsTerminal(job.state);
        }, 10000);
        REQUIRE(done);
        CHECK(job.state == Mcp::JobState::Done);
        CHECK(job.result.value(QStringLiteral("output")).toObject()
                  .value(QStringLiteral("got")).toObject()
                  .value(QStringLiteral("label")).toString() == QStringLiteral("hello"));
    }

    qunsetenv("MCPLIVE_SCRIPTS_DIRS");
}
#endif

#if __has_include("mcp/tools/interchange_export.h")
#include "mcp/tools/interchange_export.h"
TEST_CASE("MCP interchange export registration", "[MCP][Phase6][OtioExport]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerInterchangeExportTools(registry);
    CHECK(registry.findTool(QStringLiteral("interchange")) != nullptr);
}
#endif

#if __has_include("mcp/tools/interchange_import.h")
#include "mcp/tools/interchange_import.h"
TEST_CASE("MCP interchange import registration", "[MCP][Phase6][OtioImport]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerInterchangeImportTools(registry);
    SUCCEED("interchange import registered");
}
#endif

#if __has_include("mcp/tools/transcribe_tools.h")
#include "mcp/tools/transcribe_tools.h"
TEST_CASE("MCP transcribe registration", "[MCP][Phase6][Transcribe]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerTranscribeTools(registry);
    CHECK(registry.findTool(QStringLiteral("transcribe")) != nullptr);
}
#endif

#if __has_include("mcp/tools/render_validate.h")
#include "mcp/tools/render_validate.h"
TEST_CASE("MCP render_validate registration", "[MCP][Phase6][Validate]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerRenderValidateTools(registry);
    CHECK(registry.findTool(QStringLiteral("render_validate")) != nullptr);
}
#endif

#if __has_include("mcp/tasks.h")
#include "mcp/tasks.h"
TEST_CASE("MCP tasks header", "[MCP][Phase6][Tasks]")
{
    SUCCEED("mcp/tasks.h present");
}
#endif

#if __has_include("mcp/jobs.h")
#include "mcp/jobs.h"
TEST_CASE("MCP jobs core header", "[MCP][Phase6][JobsCore]")
{
    SUCCEED("mcp/jobs.h present");
}
#endif

// Phase 7 big-project (a05): pagination surface of the big listings and
// the rough_cut segment cap contract. Golden 61-64 exercise the flow;
// these pin the schemas so a rename breaks loudly here, not in clients.
#if __has_include("mcp/tools/readtools_timeline.h")
#include "mcp/tools/readtools_timeline.h"
TEST_CASE("MCP big-project timeline pagination schema", "[MCP][Phase7][BigProject]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerTimelineReadTools(registry);
    const Mcp::ToolDef *tool = registry.findTool(QStringLiteral("timeline_get"));
    REQUIRE(tool != nullptr);
    const QJsonObject props = tool->inputSchema.value(QStringLiteral("properties")).toObject();
    CHECK(props.contains(QStringLiteral("limit")));
    CHECK(props.contains(QStringLiteral("cursor")));
}
#endif

#if __has_include("mcp/tools/readtools_project.h")
#include "mcp/tools/readtools_project.h"
TEST_CASE("MCP big-project bin pagination schema", "[MCP][Phase7][BigProject]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerProjectReadTools(registry);
    const Mcp::ToolDef *tool = registry.findTool(QStringLiteral("bin_list"));
    REQUIRE(tool != nullptr);
    const QJsonObject props = tool->inputSchema.value(QStringLiteral("properties")).toObject();
    CHECK(props.contains(QStringLiteral("limit")));
    CHECK(props.contains(QStringLiteral("cursor")));
}
#endif

#if __has_include("mcp/tools/readtools_media.h")
#include "mcp/tools/readtools_media.h"
TEST_CASE("MCP big-project catalog pagination schema", "[MCP][Phase7][BigProject]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerMediaReadTools(registry);
    const Mcp::ToolDef *tool = registry.findTool(QStringLiteral("effects_catalog"));
    REQUIRE(tool != nullptr);
    const QJsonObject props = tool->inputSchema.value(QStringLiteral("properties")).toObject();
    CHECK(props.contains(QStringLiteral("limit")));
    CHECK(props.contains(QStringLiteral("cursor")));
}
#endif

#if __has_include("mcp/tools/workflow_tools.h")
#include "mcp/tools/workflow_tools.h"
TEST_CASE("MCP big-project rough_cut schema", "[MCP][Phase7][BigProject]")
{
    Mcp::ToolRegistry registry;
    Mcp::registerWorkflowTools(registry);
    const Mcp::ToolDef *tool = registry.findTool(QStringLiteral("edit_workflow"));
    REQUIRE(tool != nullptr);
    const QJsonObject props = tool->inputSchema.value(QStringLiteral("properties")).toObject();
    CHECK(props.contains(QStringLiteral("segments")));
    CHECK(props.contains(QStringLiteral("action")));
}
#endif


TEST_CASE("MCP elicitation consent cannot be pre-planted or replayed", "[MCP][Elicitation][Stability]")
{
    // The handler funnels through runMutation: if an earlier case
    // leaked mutation depth, every call here answers "busy" without
    // executing, the legacy section passes for the wrong reason
    // (isError + calls==0) and the MRTR section fails as a mute
    // calls==0. Fail at the leak, not downstream of it.
    REQUIRE_FALSE(Mcp::mutationInProgress());
    Mcp::setPermissionModeOverride(Mcp::PermissionMode::Edit);
    int calls = 0;
    const auto registerDestructive = [&calls](Mcp::Server &server) {
        Mcp::ToolDef def;
        def.name = QStringLiteral("clip_remove");
        def.description = QStringLiteral("destructive test tool");
        def.inputSchema = Mcp::mutationArgsSchema(QJsonObject(), QJsonArray());
        def.handler = [&calls](const QJsonObject &args) {
            return Mcp::runMutation(QStringLiteral("clip_remove"), args, [&calls](bool) {
                ++calls;
                return Mcp::ToolResult::ok(QJsonObject{{QStringLiteral("removed"), true}});
            });
        };
        server.registry().addTool(def);
    };
    const QJsonObject accept = QJsonObject{{QStringLiteral("action"), QStringLiteral("accept")},
                                           {QStringLiteral("content"),
                                            QJsonObject{{QStringLiteral("confirm"), true}}}};

    SECTION("legacy: unsolicited accept for the predictable next id is dropped")
    {
        Mcp::Server server;
        registerDestructive(server);
        QJsonObject initParams;
        initParams.insert(QStringLiteral("protocolVersion"), QStringLiteral("2025-11-25"));
        initParams.insert(QStringLiteral("capabilities"),
                          QJsonObject{{QStringLiteral("elicitation"), QJsonObject()}});
        resultOf(server.handleMessage(makeRequest(QStringLiteral("initialize"), initParams, 1)));
        // Pre-plant an accept for mcplive-elicit-1 before any request.
        QJsonObject planted;
        planted.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
        planted.insert(QStringLiteral("id"), QStringLiteral("mcplive-elicit-1"));
        planted.insert(QStringLiteral("result"), accept);
        CHECK_FALSE(server.handleMessage(planted).has_value());
        // Handler times out (user never answered): must fall back to
        // confirm_token, never consume the planted accept.
        server.setElicitationHandler([](const QJsonObject &, int) { return std::nullopt; });
        QJsonObject params;
        params.insert(QStringLiteral("name"), QStringLiteral("clip_remove"));
        params.insert(QStringLiteral("arguments"), QJsonObject());
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("tools/call"), params, 2)));
        CHECK(result.value(QStringLiteral("isError")).toBool());
        CHECK(calls == 0);
    }

    SECTION("modern MRTR: requestState is single-use and session-bound")
    {
        Mcp::Server server;
        registerDestructive(server);
        const auto modernCall = [](const QJsonObject &extraParams, int id) {
            QJsonObject params;
            params.insert(QStringLiteral("name"), QStringLiteral("clip_remove"));
            params.insert(QStringLiteral("arguments"), QJsonObject());
            for (auto it = extraParams.constBegin(); it != extraParams.constEnd(); ++it) {
                params.insert(it.key(), it.value());
            }
            QJsonObject meta;
            meta.insert(QStringLiteral("io.modelcontextprotocol/protocolVersion"), QStringLiteral("2026-07-28"));
            meta.insert(QStringLiteral("io.modelcontextprotocol/clientCapabilities"),
                        QJsonObject{{QStringLiteral("elicitation"), QJsonObject()}});
            params.insert(QStringLiteral("_meta"), meta);
            return makeRequest(QStringLiteral("tools/call"), params, id);
        };
        const QJsonObject first = resultOf(server.handleMessage(modernCall(QJsonObject(), 1)));
        REQUIRE(first.value(QStringLiteral("resultType")).toString() == QStringLiteral("input_required"));
        const QString state = first.value(QStringLiteral("requestState")).toString();
        REQUIRE_FALSE(state.isEmpty());
        QJsonObject retry;
        retry.insert(QStringLiteral("inputResponses"), QJsonObject{{QStringLiteral("mcplive_confirm"), accept}});
        retry.insert(QStringLiteral("requestState"), state);
        const QJsonObject done = resultOf(server.handleMessage(modernCall(retry, 2)));
        CHECK_FALSE(done.value(QStringLiteral("isError")).toBool());
        CHECK(calls == 1);
        // Replay of the same consent must not execute again.
        const QJsonObject replay = errorOf(server.handleMessage(modernCall(retry, 3)));
        CHECK_FALSE(replay.isEmpty());
        CHECK(calls == 1);
        // Nor may another session spend this session's state.
        Mcp::Server other;
        registerDestructive(other);
        const QJsonObject foreign = errorOf(other.handleMessage(modernCall(retry, 4)));
        CHECK_FALSE(foreign.isEmpty());
        CHECK(calls == 1);
    }
    Mcp::setPermissionModeOverride(std::nullopt);
}
