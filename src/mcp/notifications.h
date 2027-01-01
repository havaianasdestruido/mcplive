/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

namespace Mcp
{
namespace Notifications
{

/**
 * Server-to-client change notifications (Phase 3).
 *
 * One process-wide registry of subscribed clients. A "client" is one
 * bidirectional channel that can receive unsolicited JSON-RPC messages:
 * a GUI local-socket connection (A1/A3), or the single stdio channel in
 * headless mode. Request/response-only channels (the current HTTP
 * transport, which has no SSE stream yet) must NOT register here; the
 * handle* functions answer -32601 for unregistered client ids so the
 * limitation is explicit instead of silently dropping notifications.
 *
 * Two eras, one registry:
 *  - Legacy (2025-11-25 and earlier): resources/subscribe +
 *    resources/unsubscribe with params {uri}; changes arrive as
 *    notifications/resources/updated {uri}. List-changed notifications
 *    go to every registered legacy client (legacy has no opt-in filter;
 *    the listChanged capabilities are the opt-in).
 *  - Modern (2026-07-28): subscriptions/listen is a long-lived request.
 *    params.notifications is an opt-in filter {toolsListChanged,
 *    promptsListChanged, resourcesListChanged, resourceSubscriptions[]}.
 *    The first message for a subscription is
 *    notifications/subscriptions/acknowledged carrying the honored
 *    subset of the filter; every later notification carries
 *    params._meta["io.modelcontextprotocol/subscriptionId"] equal to the
 *    JSON-RPC id of the listen request. There is no immediate result:
 *    the listen request only completes on graceful server shutdown
 *    (closeClient/shutdownAll with graceful=true). The client ends a
 *    subscription with notifications/cancelled referencing the listen
 *    request id (handleCancelled), or by disconnecting
 *    (unregisterClient).
 *
 * Revision changes (ids.cpp bumpRevision: GUI edit, agent edit, undo,
 * redo, document switch, id minting) are debounced and then delivered
 * as resources/updated for every subscribed URI: both live resources
 * (mcplive://project/info, mcplive://sequences) mirror document state,
 * so any revision bump can change either. List-changed events are
 * explicit (notifyListChanged) because the tool/prompt/resource lists
 * are static in this phase; the API exists so registry changes and
 * future dynamic lists have one call site.
 *
 * Threading: main (GUI) thread only, like the rest of the MCP layer.
 * The debounce timer needs a running event loop; flushPending() forces
 * immediate delivery (tests, shutdown).
 */

/** Sends one complete JSON-RPC message to a client. Must not throw
 *  (the app builds with -fno-exceptions) and must not call back into
 *  handle* synchronously; writing to the transport is enough. */
using SendFunction = std::function<void(const QJsonObject &message)>;

/** Returns the resource URIs this server currently exposes, used to
 *  validate legacy subscribes (unknown URI = -32002) and to compute the
 *  honored subset of a modern resourceSubscriptions filter (unknown
 *  URIs are silently omitted from the acknowledgment). */
using KnownResourceUrisProvider = std::function<QStringList()>;

enum class ListKind {
    Tools,
    Prompts,
    Resources,
};

/** Protocol era of a registered client, for list-changed routing:
 *  legacy clients get list_changed unconditionally, modern clients
 *  only through a subscriptions/listen filter. Unknown (default)
 *  behaves legacy until the client opens a listen stream. */
enum class ClientEra {
    Unknown,
    Legacy,
    Modern,
};

/** Register a bidirectional client channel; returns its client id
 *  (never 0). The same id is passed to every handle* call for that
 *  client and to unregisterClient/closeClient on disconnect. */
quint64 registerClient(SendFunction send);

/** Drop a client and all its subscriptions without sending anything
 *  (transport already gone). Unknown ids are ignored. */
void unregisterClient(quint64 clientId);

/** Tell the registry which era a client negotiated (initialize =
 *  Legacy, server/discover or a modern _meta request = Modern).
 *  Optional but recommended: without it, a modern client that has not
 *  opened a listen stream yet still receives legacy list_changed. */
void setClientEra(quint64 clientId, ClientEra era);

/** Graceful end: send the completion result for every open
 *  subscriptions/listen request of this client, then unregister it.
 *  Use when the server stops serving a still-connected client
 *  (GUI toggle off, shutdown). */
void closeClient(quint64 clientId);

/** Graceful end for every client (server shutdown). */
void shutdownAll();

/** Override the known-resource set. Default: the two live resources
 *  mcplive://project/info and mcplive://sequences. The host should
 *  install a provider reading its ToolRegistry so future resources are
 *  subscribable without touching this file. Pass an empty function to
 *  restore the default. */
void setKnownResourceUrisProvider(KnownResourceUrisProvider provider);

/**
 * Dispatch entry points for A4 (mcpserver). Each takes the full parsed
 * JSON-RPC request message and returns the response to write back, or
 * std::nullopt when there is no response yet (accepted
 * subscriptions/listen). Era mismatches are answered here:
 * resources/subscribe in the modern era and subscriptions/listen in a
 * legacy era both get -32601 with a pointer to the right method.
 */
std::optional<QJsonObject> handleSubscribe(quint64 clientId, const QJsonObject &message);
std::optional<QJsonObject> handleUnsubscribe(quint64 clientId, const QJsonObject &message);
std::optional<QJsonObject> handleListen(quint64 clientId, const QJsonObject &message);

/** notifications/cancelled: ends the modern subscription whose listen
 *  request id it references. Returns true when it matched one (the
 *  caller still sends no response; cancelled is a notification). */
bool handleCancelled(quint64 clientId, const QJsonObject &message);

/** Convenience dispatcher: routes resources/subscribe,
 *  resources/unsubscribe, subscriptions/listen and
 *  notifications/cancelled. Returns true when the method was one of
 *  those (response holds the reply, possibly nullopt for listen and
 *  cancelled); false leaves the message to the normal dispatch. */
bool handleMessage(quint64 clientId, const QJsonObject &message, std::optional<QJsonObject> &response);

/** Document revision changed (called from ids.cpp bumpRevision).
 *  Debounced: a burst of edits coalesces into one resources/updated
 *  per subscribed URI per client/subscription. */
void notifyRevisionChanged(quint64 revision);

/** A list changed (tools/prompts/resources). Debounced like revision
 *  changes; delivered to legacy clients unconditionally and to modern
 *  subscriptions that opted in via the matching filter flag. */
void notifyListChanged(ListKind kind);

/** Queue one notifications/agentic/event (Phase 19). Queued, never sent
 *  inline: the event is published during the mutating tool call, but the
 *  wire contract is notification AFTER that tool's response, so the
 *  transports call flushAgenticEvents() right after writing a response.
 *  Delivered to every registered client, one message per event (never
 *  coalesced: clients count one event per mutation). */
void queueAgenticEvent(const QJsonObject &params);
void flushAgenticEvents();

/** Deliver everything pending right now, ignoring the debounce. */
void flushPending();

/** Debounce window for revision/list notifications (default 150 ms).
 *  0 delivers synchronously inside notify*. */
void setDebounceMs(int ms);

/** Counters for app_status/diagnostics. */
int clientCount();
int subscriptionCount(); // legacy URI subscriptions + modern listens

/** Test/shutdown helper: forget every client and pending event
 *  without sending anything. */
void reset();

} // namespace Notifications
} // namespace Mcp
