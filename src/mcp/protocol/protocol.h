/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>

namespace Mcp
{
namespace Protocol
{

// JSON-RPC 2.0 error codes used by the MCP layer. Parse errors (-32700) are
// produced by the transport, which owns the raw text line; everything here
// works on already-parsed messages.
const int ErrorInvalidRequest = -32600;
const int ErrorMethodNotFound = -32601;
const int ErrorInvalidParams = -32602;
const int ErrorInternal = -32603;
// MCP-specific: resources/read for a URI this server does not expose.
const int ErrorResourceNotFound = -32002;
// MCP-specific: the client asked for a protocol revision this server does
// not speak (modern era, version carried in _meta).
const int ErrorUnsupportedProtocolVersion = -32022;
// Modern era: an HTTP mirror header (MCP-Protocol-Version, Mcp-Method,
// Mcp-Name) disagrees with the JSON-RPC body it mirrors.
const int ErrorHeaderMismatch = -32020;
// Modern era: processing needs a client capability the client did not
// declare in _meta clientCapabilities.
const int ErrorMissingClientCapability = -32021;

// The one modern (stateless) revision this server speaks.
QString modernProtocolVersion();
// Legacy revisions accepted in the initialize handshake, newest first.
QStringList legacyProtocolVersions();
// Every revision this server can speak, newest first.
QStringList supportedProtocolVersions();
// Allocation-free membership test for the per-request hot path
// (supportedProtocolVersions() builds a QStringList on every call).
bool isSupportedProtocolVersion(QStringView version);

QString serverName();
QString serverVersion();
QJsonObject serverInfo();
// Capabilities advertised in initialize / server/discover: tools,
// resources (subscribe, Phase 3), prompts (8 workflow prompts,
// Phase 5), completion and logging/setLevel. listChanged stays
// false: no list-change notifications are pushed yet.
// @p modern adds capabilities.extensions (io.modelcontextprotocol/tasks,
// Phase 6); legacy initialize never advertises it (plan D10).
// @p notificationsAvailable is false on transports that cannot push
// (the shared HTTP server: single-POST responses, no SSE stream), so
// resources.subscribe is only advertised where resources/subscribe
// and subscriptions/listen actually dispatch instead of answering
// -32601. Conformance 2026-07-28 (server-stateless) flags the mismatch.
QJsonObject serverCapabilities(bool modern = false, bool notificationsAvailable = true);

// Protocol version declared by the client in params._meta, accepting both
// the namespaced key used by the modern revision
// ("io.modelcontextprotocol/protocolVersion") and the plain
// "protocolVersion" key. Returns an empty string when absent or not a
// string.
QString requestedProtocolVersion(const QJsonObject &message);
// True only when the request declares the modern revision. This is the sole
// switch for modern result fields (resultType, ttlMs, cacheScope): legacy
// clients never see them.
bool isModernRequest(const QJsonObject &message);

// Validates the modern per-request _meta envelope: params._meta must be
// an object carrying io.modelcontextprotocol/protocolVersion (the plain
// "protocolVersion" key is still accepted) naming the modern revision
// and io.modelcontextprotocol/clientCapabilities as an object.
// io.modelcontextprotocol/clientInfo is optional; when present it must
// be an object whose name/version, when present, are strings. Returns
// false with an actionable @p problem otherwise; the caller answers
// ErrorInvalidParams (-32602), over HTTP with status 400. Callers check
// for an unsupported version first (ErrorUnsupportedProtocolVersion),
// so a version that is present but not modern is reported here as a
// mismatch with the modern envelope.
bool validateModernMeta(const QJsonObject &message, QString &problem);

// Methods removed in the modern revision (initialize, ping,
// logging/setLevel, resources/subscribe, resources/unsubscribe).
// A modern request for one is ErrorMethodNotFound, HTTP 404.
bool isRemovedInModern(const QString &method);

// error.data for ErrorUnsupportedProtocolVersion:
// {supported: [...every revision spoken...], requested: <version>}.
QJsonObject unsupportedVersionData(const QString &requestedVersion);

// Builds a JSON-RPC success response. When @p modern is true, the result
// gains resultType: "complete" unless it already carries a resultType.
QJsonObject makeResultResponse(const QJsonValue &id, const QJsonObject &result, bool modern);
// Builds a JSON-RPC error response. @p data is included only when it is not
// undefined.
QJsonObject makeErrorResponse(const QJsonValue &id, int code, const QString &message,
                              const QJsonValue &data = QJsonValue(QJsonValue::Undefined));

// --- Elicitation (destructive confirmation, Phase 3) ---------------------
// Legacy era: the server sends an elicitation/create request to the
// client and correlates the response by id. Modern era: MRTR -- the
// tools/call result is resultType "input_required" carrying
// inputRequests + an opaque requestState; the client retries the same
// call with params.inputResponses + params.requestState echoed.
// Clients without the elicitation capability never see either shape:
// the Phase 2 confirm_token flow remains the fallback.

// True when a client-capabilities object declares elicitation (the key
// is present and an object; form/url sub-capabilities are not required
// for the boolean confirmation form this server sends).
bool clientDeclaresElicitation(const QJsonObject &clientCapabilities);
// Client capabilities declared in a modern request's _meta
// (io.modelcontextprotocol/clientCapabilities); empty object when absent.
QJsonObject modernClientCapabilities(const QJsonObject &message);

// Params for elicitation/create (legacy) and for the single MRTR
// inputRequest (modern): a message plus a requestedSchema with one
// required boolean "confirm" property.
QJsonObject elicitationConfirmParams(const QString &message, const QJsonObject &summary);
// Full legacy server->client elicitation/create request message.
QJsonObject makeElicitationCreateRequest(const QJsonValue &id, const QString &message, const QJsonObject &summary);

enum class ElicitationOutcome { Confirmed, Declined, Unavailable };
// Parses an elicitation result object ({action, content?}): accept with
// content.confirm == true confirms; decline/cancel (or accept without
// confirm) declines; anything malformed is Unavailable so the caller
// falls back to confirm_token instead of guessing.
ElicitationOutcome parseElicitationResult(const QJsonObject &result);

// Key of the single confirmation inputRequest/inputResponse pair.
QString confirmationInputKey();
// MRTR InputRequiredResult for a destructive confirmation: resultType
// "input_required", inputRequests {<key>: {method: "elicitation/create",
// params: elicitationConfirmParams(...)}} and the opaque requestState.
QJsonObject makeInputRequiredResult(const QString &message, const QJsonObject &summary, const QString &requestState);

// requestState mint/verify: opaque, tamper-evident (HMAC over a
// per-process secret), bound to tool + canonical arguments (minus
// confirm_token/dry_run) + expiry + a caller-supplied context (the
// document revision at mint time, so consent cannot be replayed
// after the document moved on or a different project was opened).
// SINGLE-USE (sec-b4): a state that verifies is consumed whether the
// elicitation answer was accept, decline or malformed -- otherwise a
// declined confirmation could be replayed with the answer flipped to
// accept, and an accepted one re-executed until expiry.
// verifyRequestState returns false for tampered, expired, replayed or
// mismatched state; the caller rejects the retry instead of executing.
QString mintRequestState(const QString &tool, const QJsonObject &arguments, const QString &context = QString(),
                         int ttlSeconds = 300);
bool verifyRequestState(const QString &state, const QString &tool, const QJsonObject &arguments,
                        const QString &context = QString());

// The app_status tool definition, as returned by tools/list. The server
// registers it in its ToolRegistry at construction; the definition lives
// here so the Phase 0 shape stays pinned in one place.
QJsonObject appStatusToolDefinition();

// Status payload used when no app status provider is installed, and as the
// base that provider fields overlay. @p protocolVersion is the effective
// revision for this request/session and may be empty.
QJsonObject defaultAppStatus(const QString &protocolVersion, bool initialized);

} // namespace Protocol
} // namespace Mcp
