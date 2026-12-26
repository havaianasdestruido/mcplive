/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

// Phase 0 contract tests for the native MCP server (see PLAN.md and the
// frozen interface contract: Mcp::Server in src/mcp/mcpserver.h,
// Mcp::IdRegistry in src/mcp/session/idregistry.h).
//
// These tests only use the contract headers; they must not depend on Core,
// the timeline model or any widget. Assertions stay within what the
// contract guarantees: JSON-RPC 2.0 envelopes, the legacy initialize /
// notifications/initialized / ping methods, modern server/discover with
// resultType, tools/list exposing only app_status in this phase, and
// tools/call for app_status.

#include "catch.hpp"

#include "mcp/mcpserver.h"
#include "mcp/session/idregistry.h"

#include <QJsonArray>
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

    SECTION("tools/list exposes only app_status in Phase 0")
    {
        const QJsonObject result = resultOf(server.handleMessage(makeRequest(QStringLiteral("tools/list"))));
        const QJsonArray tools = result.value(QStringLiteral("tools")).toArray();
        REQUIRE(tools.size() == 1);
        const QJsonObject tool = tools.first().toObject();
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
