/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/notifications.h"

#include "mcp/protocol/protocol.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonValue>
#include <QMap>
#include <QSet>
#include <QPointer>
#include <QTimer>
#include <QVector>

namespace Mcp
{
namespace Notifications
{
namespace
{

constexpr int MaxListensPerClient = 32;
constexpr int MaxLegacySubscriptionsPerClient = 64;
constexpr int MaxFilterUris = 1000;
constexpr int MaxUriLength = 2048;
// Trailing debounce, but never starve a client that edits continuously:
// pending events flush at most this long after the first one.
constexpr qint64 MaxDebounceDelayMs = 1000;

struct Listen {
    QJsonValue id; // JSON-RPC id of the subscriptions/listen request
    bool toolsListChanged = false;
    bool promptsListChanged = false;
    bool resourcesListChanged = false;
    QSet<QString> resourceUris;
};

struct Client {
    SendFunction send;
    ClientEra era = ClientEra::Unknown;
    QSet<QString> legacyUris;
    QMap<QString, Listen> listens; // key: canonical subscription id
};

struct State {
    QMap<quint64, Client> clients;
    quint64 nextClientId = 1;
    KnownResourceUrisProvider knownUrisProvider;
    int debounceMs = 150;
    QPointer<QTimer> timer; // parented to QCoreApplication; must not dangle across app teardown
    bool revisionPending = false;
    quint64 pendingRevision = 0;
    // Total subscribed URIs across clients (legacyUris + every listen's
    // resourceUris). bumpRevision() fires on every undo-stack change and
    // id mint; with a connected-but-unsubscribed client (the common
    // case) notifyRevisionChanged must not arm the debounce timer and
    // walk every client 150 ms later just to deliver nothing.
    int revisionInterest = 0;
    QSet<ListKind> pendingLists;
    QVector<QJsonObject> pendingAgenticEvents;
    QElapsedTimer pendingSince;
    bool flushing = false;
};

State &state()
{
    static State s;
    return s;
}

int clientRevisionInterest(const Client &client)
{
    int interest = client.legacyUris.size();
    for (const Listen &listen : client.listens) {
        interest += listen.resourceUris.size();
    }
    return interest;
}

QStringList knownResourceUris()
{
    State &s = state();
    if (s.knownUrisProvider) {
        return s.knownUrisProvider();
    }
    return QStringList{QStringLiteral("mcplive://project/info"), QStringLiteral("mcplive://sequences")};
}

bool isKnownResource(const QString &uri)
{
    return knownResourceUris().contains(uri);
}

// Canonical map key for a JSON-RPC id (string or number), so a listen
// request id 7 and a cancelled requestId 7 meet, while "7" stays a
// different subscription, as JSON-RPC ids require.
QString idKey(const QJsonValue &id)
{
    if (id.isString()) {
        return QStringLiteral("s:") + id.toString();
    }
    if (id.isDouble()) {
        // -0 and 0 are the same JSON-RPC id; without this they keyed as
        // two different subscriptions on one connection.
        const double value = id.toDouble() == 0.0 ? 0.0 : id.toDouble();
        return QStringLiteral("n:") + QString::number(value, 'g', 17);
    }
    return QString();
}

QJsonValue messageId(const QJsonObject &message)
{
    return message.value(QStringLiteral("id"));
}

bool paramsObject(const QJsonObject &message, QJsonObject &params)
{
    const QJsonValue value = message.value(QStringLiteral("params"));
    if (value.isUndefined() || value.isNull()) {
        params = QJsonObject();
        return true;
    }
    if (!value.isObject()) {
        return false;
    }
    params = value.toObject();
    return true;
}

QJsonObject makeNotification(const QString &method, QJsonObject params, const QJsonValue &subscriptionId)
{
    if (!subscriptionId.isUndefined()) {
        QJsonObject meta = params.value(QStringLiteral("_meta")).toObject();
        meta.insert(QStringLiteral("io.modelcontextprotocol/subscriptionId"), subscriptionId);
        params.insert(QStringLiteral("_meta"), meta);
    }
    QJsonObject notification;
    notification.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    notification.insert(QStringLiteral("method"), method);
    notification.insert(QStringLiteral("params"), params);
    return notification;
}

QString listChangedMethod(ListKind kind)
{
    switch (kind) {
    case ListKind::Tools:
        return QStringLiteral("notifications/tools/list_changed");
    case ListKind::Prompts:
        return QStringLiteral("notifications/prompts/list_changed");
    case ListKind::Resources:
        return QStringLiteral("notifications/resources/list_changed");
    }
    return QString();
}

bool listenWantsList(const Listen &listen, ListKind kind)
{
    switch (kind) {
    case ListKind::Tools:
        return listen.toolsListChanged;
    case ListKind::Prompts:
        return listen.promptsListChanged;
    case ListKind::Resources:
        return listen.resourcesListChanged;
    }
    return false;
}

struct Delivery {
    SendFunction send;
    QJsonObject message;
};

void deliver(const std::vector<Delivery> &deliveries)
{
    // Snapshot-then-send: a send callback may unregister its client
    // (write failure); the copies keep this loop safe regardless.
    for (const Delivery &delivery : deliveries) {
        if (delivery.send) {
            delivery.send(delivery.message);
        }
    }
}

void scheduleFlush()
{
    State &s = state();
    if (s.debounceMs <= 0 || QCoreApplication::instance() == nullptr) {
        flushPending();
        return;
    }
    if (s.pendingSince.isValid() && s.pendingSince.elapsed() >= MaxDebounceDelayMs) {
        flushPending();
        return;
    }
    if (!s.pendingSince.isValid()) {
        s.pendingSince.start();
    }
    if (s.timer == nullptr) {
        s.timer = new QTimer(QCoreApplication::instance());
        s.timer->setSingleShot(true);
        QObject::connect(s.timer, &QTimer::timeout, []() { flushPending(); });
    }
    s.timer->start(s.debounceMs); // trailing edge: restart per event
}

QJsonObject unregisteredError(const QJsonObject &message)
{
    return Protocol::makeErrorResponse(messageId(message), Protocol::ErrorMethodNotFound,
                                       QStringLiteral("Method not found: %1 is not available on this transport "
                                                      "(it cannot push notifications; use the GUI bridge or stdio).")
                                           .arg(message.value(QStringLiteral("method")).toString()));
}

} // namespace

quint64 registerClient(SendFunction send)
{
    State &s = state();
    const quint64 id = s.nextClientId++;
    Client client;
    client.send = std::move(send);
    s.clients.insert(id, std::move(client));
    return id;
}

void unregisterClient(quint64 clientId)
{
    State &s = state();
    const auto it = s.clients.constFind(clientId);
    if (it == s.clients.constEnd()) {
        return;
    }
    s.revisionInterest -= clientRevisionInterest(it.value());
    s.clients.erase(it);
}

void setClientEra(quint64 clientId, ClientEra era)
{
    auto it = state().clients.find(clientId);
    if (it != state().clients.end()) {
        it->era = era;
    }
}

void closeClient(quint64 clientId)
{
    State &s = state();
    const auto it = s.clients.constFind(clientId);
    if (it == s.clients.constEnd()) {
        return;
    }
    const Client client = it.value();
    s.revisionInterest -= clientRevisionInterest(client);
    s.clients.erase(it);
    // Graceful closure: complete every open listen request so the
    // client can tell a clean shutdown from a dropped transport.
    std::vector<Delivery> deliveries;
    for (const Listen &listen : client.listens) {
        QJsonObject meta;
        meta.insert(QStringLiteral("io.modelcontextprotocol/subscriptionId"), listen.id);
        QJsonObject result;
        result.insert(QStringLiteral("_meta"), meta);
        deliveries.push_back({client.send, Protocol::makeResultResponse(listen.id, result, true)});
    }
    deliver(deliveries);
}

void shutdownAll()
{
    const QList<quint64> ids = state().clients.keys();
    for (const quint64 id : ids) {
        closeClient(id);
    }
}

void setKnownResourceUrisProvider(KnownResourceUrisProvider provider)
{
    state().knownUrisProvider = std::move(provider);
}

std::optional<QJsonObject> handleSubscribe(quint64 clientId, const QJsonObject &message)
{
    using namespace Protocol;
    if (isModernRequest(message)) {
        return makeErrorResponse(messageId(message), ErrorMethodNotFound,
                                 QStringLiteral("Method not found: resources/subscribe was removed in protocol "
                                                "version %1; use subscriptions/listen with resourceSubscriptions.")
                                     .arg(modernProtocolVersion()));
    }
    State &s = state();
    auto it = s.clients.find(clientId);
    if (it == s.clients.end()) {
        return unregisteredError(message);
    }
    QJsonObject params;
    const QString uri = paramsObject(message, params) ? params.value(QStringLiteral("uri")).toString() : QString();
    if (uri.isEmpty() || uri.size() > MaxUriLength) {
        return makeErrorResponse(messageId(message), ErrorInvalidParams,
                                 QStringLiteral("Invalid params: resources/subscribe requires a string uri."));
    }
    if (!isKnownResource(uri)) {
        QJsonObject data;
        data.insert(QStringLiteral("uri"), uri);
        return makeErrorResponse(messageId(message), ErrorResourceNotFound,
                                 QStringLiteral("Resource not found: %1. Call resources/list for the available URIs.").arg(uri), data);
    }
    const bool isNew = !it->legacyUris.contains(uri);
    if (isNew && it->legacyUris.size() >= MaxLegacySubscriptionsPerClient) {
        return makeErrorResponse(messageId(message), ErrorInvalidParams,
                                 QStringLiteral("Invalid params: too many resource subscriptions (max %1).")
                                     .arg(MaxLegacySubscriptionsPerClient));
    }
    it->era = ClientEra::Legacy;
    it->legacyUris.insert(uri); // idempotent
    if (isNew) {
        s.revisionInterest += 1;
    }
    return makeResultResponse(messageId(message), QJsonObject(), false);
}

std::optional<QJsonObject> handleUnsubscribe(quint64 clientId, const QJsonObject &message)
{
    using namespace Protocol;
    if (isModernRequest(message)) {
        return makeErrorResponse(messageId(message), ErrorMethodNotFound,
                                 QStringLiteral("Method not found: resources/unsubscribe was removed in protocol "
                                                "version %1; cancel the subscriptions/listen request instead.")
                                     .arg(modernProtocolVersion()));
    }
    State &s = state();
    auto it = s.clients.find(clientId);
    if (it == s.clients.end()) {
        return unregisteredError(message);
    }
    QJsonObject params;
    const QString uri = paramsObject(message, params) ? params.value(QStringLiteral("uri")).toString() : QString();
    if (uri.isEmpty() || uri.size() > MaxUriLength) {
        return makeErrorResponse(messageId(message), ErrorInvalidParams,
                                 QStringLiteral("Invalid params: resources/unsubscribe requires a string uri."));
    }
    if (!isKnownResource(uri)) {
        QJsonObject data;
        data.insert(QStringLiteral("uri"), uri);
        return makeErrorResponse(messageId(message), ErrorResourceNotFound,
                                 QStringLiteral("Resource not found: %1. Call resources/list for the available URIs.").arg(uri), data);
    }
    if (it->legacyUris.remove(uri) > 0) { // idempotent: not subscribed is fine
        s.revisionInterest -= 1;
    }
    return makeResultResponse(messageId(message), QJsonObject(), false);
}

std::optional<QJsonObject> handleListen(quint64 clientId, const QJsonObject &message)
{
    using namespace Protocol;
    if (!isModernRequest(message)) {
        return makeErrorResponse(messageId(message), ErrorMethodNotFound,
                                 QStringLiteral("Method not found: subscriptions/listen exists only in protocol "
                                                "version %1; legacy clients use resources/subscribe.")
                                     .arg(modernProtocolVersion()));
    }
    State &s = state();
    auto it = s.clients.find(clientId);
    if (it == s.clients.end()) {
        return unregisteredError(message);
    }
    const QJsonValue id = messageId(message);
    const QString key = idKey(id);
    if (key.isEmpty() || (id.isString() && id.toString().size() > 256)) {
        return makeErrorResponse(QJsonValue(QJsonValue::Null), ErrorInvalidRequest,
                                 QStringLiteral("Invalid Request: subscriptions/listen requires a string or number id; "
                                                "it becomes the subscriptionId."));
    }
    if (it->listens.contains(key)) {
        return makeErrorResponse(id, ErrorInvalidParams,
                                 QStringLiteral("Invalid params: a subscriptions/listen stream with this id is "
                                                "already open on this connection; cancel it or use a fresh id."));
    }
    if (it->listens.size() >= MaxListensPerClient) {
        return makeErrorResponse(id, ErrorInvalidParams,
                                 QStringLiteral("Invalid params: too many open subscriptions/listen streams (max %1).")
                                     .arg(MaxListensPerClient));
    }
    QJsonObject params;
    if (!paramsObject(message, params)) {
        return makeErrorResponse(id, ErrorInvalidParams, QStringLiteral("Invalid params: params must be an object."));
    }
    const QJsonValue filterValue = params.value(QStringLiteral("notifications"));
    if (!filterValue.isUndefined() && !filterValue.isNull() && !filterValue.isObject()) {
        return makeErrorResponse(id, ErrorInvalidParams,
                                 QStringLiteral("Invalid params: notifications must be an object filter "
                                                "{toolsListChanged, promptsListChanged, resourcesListChanged, "
                                                "resourceSubscriptions}."));
    }
    const QJsonObject filter = filterValue.toObject();

    Listen listen;
    listen.id = id;
    const auto boolField = [&filter](const QString &name, bool &out) {
        const QJsonValue value = filter.value(name);
        if (value.isUndefined() || value.isNull()) {
            out = false;
            return true;
        }
        if (!value.isBool()) {
            return false;
        }
        out = value.toBool();
        return true;
    };
    if (!boolField(QStringLiteral("toolsListChanged"), listen.toolsListChanged)
        || !boolField(QStringLiteral("promptsListChanged"), listen.promptsListChanged)
        || !boolField(QStringLiteral("resourcesListChanged"), listen.resourcesListChanged)) {
        return makeErrorResponse(id, ErrorInvalidParams,
                                 QStringLiteral("Invalid params: toolsListChanged, promptsListChanged and "
                                                "resourcesListChanged must be booleans when present."));
    }
    const QJsonValue urisValue = filter.value(QStringLiteral("resourceSubscriptions"));
    if (!urisValue.isUndefined() && !urisValue.isNull()) {
        const QJsonArray uriArray = urisValue.toArray();
        if (!urisValue.isArray() || uriArray.size() > MaxFilterUris) {
            return makeErrorResponse(id, ErrorInvalidParams,
                                     QStringLiteral("Invalid params: resourceSubscriptions must be an array of at "
                                                    "most %1 resource URIs.")
                                         .arg(MaxFilterUris));
        }
        // Resolve the known set once: isKnownResource() per entry would
        // call the provider (and rebuild its QStringList) up to
        // MaxFilterUris times for one listen request.
        const QStringList knownList = knownResourceUris();
        const QSet<QString> known(knownList.constBegin(), knownList.constEnd());
        for (const QJsonValue &uriValue : uriArray) {
            const QString uri = uriValue.toString();
            if (!uriValue.isString() || uri.isEmpty() || uri.size() > MaxUriLength) {
                return makeErrorResponse(id, ErrorInvalidParams,
                                         QStringLiteral("Invalid params: resourceSubscriptions entries must be "
                                                        "non-empty URI strings."));
            }
            // Unknown URIs are omitted from the acknowledgment, not an
            // error: the ack is how the client learns what was honored.
            if (known.contains(uri)) {
                listen.resourceUris.insert(uri);
            }
        }
    }

    it->era = ClientEra::Modern;
    s.revisionInterest += listen.resourceUris.size();
    it->listens.insert(key, listen);

    // Acknowledgment first, before any notification for this
    // subscription; it echoes the honored subset of the filter.
    QJsonObject honored;
    if (listen.toolsListChanged) {
        honored.insert(QStringLiteral("toolsListChanged"), true);
    }
    if (listen.promptsListChanged) {
        honored.insert(QStringLiteral("promptsListChanged"), true);
    }
    if (listen.resourcesListChanged) {
        honored.insert(QStringLiteral("resourcesListChanged"), true);
    }
    if (!listen.resourceUris.isEmpty()) {
        QStringList uris(listen.resourceUris.constBegin(), listen.resourceUris.constEnd());
        uris.sort();
        QJsonArray array;
        for (const QString &uri : uris) {
            array.append(uri);
        }
        honored.insert(QStringLiteral("resourceSubscriptions"), array);
    }
    QJsonObject ackParams;
    ackParams.insert(QStringLiteral("notifications"), honored);
    const SendFunction send = it->send;
    if (send) {
        send(makeNotification(QStringLiteral("notifications/subscriptions/acknowledged"), ackParams, id));
    }
    return std::nullopt; // long-lived: result only on graceful closure
}

bool handleCancelled(quint64 clientId, const QJsonObject &message)
{
    State &s = state();
    auto it = s.clients.find(clientId);
    if (it == s.clients.end()) {
        return false;
    }
    QJsonObject params;
    if (!paramsObject(message, params)) {
        return false;
    }
    const QString key = idKey(params.value(QStringLiteral("requestId")));
    if (key.isEmpty()) {
        return false;
    }
    const auto listenIt = it->listens.constFind(key);
    if (listenIt == it->listens.constEnd()) {
        return false;
    }
    s.revisionInterest -= listenIt->resourceUris.size();
    it->listens.erase(listenIt);
    return true;
}

bool handleMessage(quint64 clientId, const QJsonObject &message, std::optional<QJsonObject> &response)
{
    const QString method = message.value(QStringLiteral("method")).toString();
    if (method == QStringLiteral("resources/subscribe")) {
        response = handleSubscribe(clientId, message);
        return true;
    }
    if (method == QStringLiteral("resources/unsubscribe")) {
        response = handleUnsubscribe(clientId, message);
        return true;
    }
    if (method == QStringLiteral("subscriptions/listen")) {
        response = handleListen(clientId, message);
        return true;
    }
    if (method == QStringLiteral("notifications/cancelled")) {
        if (handleCancelled(clientId, message)) {
            response = std::nullopt;
            return true;
        }
        return false; // not ours: normal cancelled handling/logging
    }
    return false;
}

void notifyRevisionChanged(quint64 revision)
{
    State &s = state();
    if (s.revisionInterest == 0) {
        return; // nobody subscribed to any URI: no timer, no flush walk
    }
    s.revisionPending = true;
    s.pendingRevision = revision;
    scheduleFlush();
}

void notifyListChanged(ListKind kind)
{
    State &s = state();
    if (s.clients.isEmpty()) {
        return;
    }
    // Nobody can receive it (e.g. only modern clients whose listen
    // filter excludes this kind): do not arm the debounce timer and
    // walk every client 150 ms later to deliver nothing.
    bool interested = false;
    for (const Client &client : s.clients) {
        if (client.era != ClientEra::Modern && client.listens.isEmpty()) {
            interested = true;
            break;
        }
        for (const Listen &listen : client.listens) {
            if (listenWantsList(listen, kind)) {
                interested = true;
                break;
            }
        }
        if (interested) {
            break;
        }
    }
    if (!interested) {
        return;
    }
    s.pendingLists.insert(kind);
    scheduleFlush();
}

void queueAgenticEvent(const QJsonObject &params)
{
    state().pendingAgenticEvents.append(params);
}

void flushAgenticEvents()
{
    State &s = state();
    if (s.pendingAgenticEvents.isEmpty() || s.clients.isEmpty()) {
        s.pendingAgenticEvents.clear();
        return;
    }
    const QVector<QJsonObject> pending = s.pendingAgenticEvents;
    s.pendingAgenticEvents.clear();
    std::vector<Delivery> deliveries;
    for (const Client &client : s.clients) {
        for (const QJsonObject &params : pending) {
            deliveries.push_back({client.send, makeNotification(QStringLiteral("notifications/agentic/event"), params,
                                                                 QJsonValue(QJsonValue::Undefined))});
        }
    }
    deliver(deliveries);
}

void flushPending()
{
    State &s = state();
    if (s.timer != nullptr) {
        s.timer->stop();
    }
    if (s.flushing) {
        return; // re-entrant notify during send: outer flush reschedules
    }
    if (!s.revisionPending && s.pendingLists.isEmpty()) {
        s.pendingSince.invalidate();
        return;
    }
    const bool revisionPending = s.revisionPending;
    const quint64 revision = s.pendingRevision;
    const QSet<ListKind> lists = s.pendingLists;
    s.revisionPending = false;
    s.pendingLists.clear();
    s.pendingAgenticEvents.clear();
    s.pendingSince.invalidate();

    // Build each distinct message once per flush and share it across
    // deliveries (QJsonObject copies are implicitly shared and nothing
    // mutates them afterwards). Legacy messages are byte-identical for
    // every client; modern ones differ only in the subscriptionId that
    // makeNotification stamps onto the shared params. Serialization
    // still happens per client inside each transport's sendMessage --
    // see REPORT.md for the pre-serialized-bytes follow-up.
    QJsonObject legacyListChanged[3];
    bool legacyListBuilt[3] = {false, false, false};
    QHash<QString, QJsonObject> legacyUpdated; // uri -> notification
    QHash<QString, QJsonObject> modernUpdatedParams; // uri -> params
    std::vector<Delivery> deliveries;
    // Per client: list kinds + up to MaxLegacySubscriptionsPerClient
    // legacy URIs + per-listen kinds/URIs. Reserve for the common case
    // without pretending lists.size()+2 bounds it.
    deliveries.reserve(std::size_t(s.clients.size()) * (lists.size() + 8));
    for (const Client &client : s.clients) {
        if (client.era != ClientEra::Modern && client.listens.isEmpty()) {
            for (const ListKind kind : lists) {
                // Legacy: no opt-in filter, listChanged capability is
                // it. Modern clients get list_changed only through
                // their listen filter below, never twice.
                const int index = int(kind);
                if (!legacyListBuilt[index]) {
                    legacyListChanged[index] =
                        makeNotification(listChangedMethod(kind), QJsonObject(), QJsonValue(QJsonValue::Undefined));
                    legacyListBuilt[index] = true;
                }
                deliveries.push_back({client.send, legacyListChanged[index]});
            }
        }
        if (revisionPending) {
            QStringList uris(client.legacyUris.constBegin(), client.legacyUris.constEnd());
            uris.sort();
            for (const QString &uri : uris) {
                auto cached = legacyUpdated.constFind(uri);
                if (cached == legacyUpdated.constEnd()) {
                    QJsonObject params;
                    params.insert(QStringLiteral("uri"), uri);
                    cached = legacyUpdated.insert(
                        uri, makeNotification(QStringLiteral("notifications/resources/updated"), params,
                                              QJsonValue(QJsonValue::Undefined)));
                }
                deliveries.push_back({client.send, cached.value()});
            }
        }
        for (const Listen &listen : client.listens) {
            for (const ListKind kind : lists) {
                if (listenWantsList(listen, kind)) {
                    deliveries.push_back({client.send, makeNotification(listChangedMethod(kind), QJsonObject(), listen.id)});
                }
            }
            if (revisionPending) {
                QStringList uris(listen.resourceUris.constBegin(), listen.resourceUris.constEnd());
                uris.sort();
                for (const QString &uri : uris) {
                    auto cached = modernUpdatedParams.constFind(uri);
                    if (cached == modernUpdatedParams.constEnd()) {
                        QJsonObject params;
                        params.insert(QStringLiteral("uri"), uri);
                        QJsonObject meta;
                        meta.insert(QStringLiteral("mcplive/revision"), double(revision));
                        params.insert(QStringLiteral("_meta"), meta);
                        cached = modernUpdatedParams.insert(uri, params);
                    }
                    deliveries.push_back({client.send, makeNotification(QStringLiteral("notifications/resources/updated"),
                                                                         cached.value(), listen.id)});
                }
            }
        }
    }

    s.flushing = true;
    deliver(deliveries);
    s.flushing = false;
    if (s.revisionPending || !s.pendingLists.isEmpty()) {
        scheduleFlush();
    }
}

void setDebounceMs(int ms)
{
    state().debounceMs = qBound(0, ms, 60000);
}

int clientCount()
{
    return state().clients.size();
}

int subscriptionCount()
{
    int count = 0;
    for (const Client &client : state().clients) {
        count += client.legacyUris.size() + client.listens.size();
    }
    return count;
}

void reset()
{
    State &s = state();
    if (s.timer != nullptr) {
        s.timer->stop();
    }
    s.clients.clear();
    s.revisionInterest = 0;
    s.knownUrisProvider = nullptr;
    s.revisionPending = false;
    s.pendingLists.clear();
    s.pendingSince.invalidate();
    s.flushing = false;
}

} // namespace Notifications
} // namespace Mcp
