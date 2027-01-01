/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/agentic_tools.h"

#include "mcp/agenticgate.h"
#include "mcp/agenticevents.h"
#include "mcp/notifications.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVector>

namespace Mcp {
namespace {

// Session state for the live agentic mode. One process-wide session:
// the gate and the event bus it drives are process-wide singletons
// too, and MCP dispatch is serial on the main thread.
struct AgenticSession {
    bool enabled = false;
    QString speed = QStringLiteral("realtime");
    QVector<QJsonObject> trail; // audit events recorded while enabled
    bool wired = false;
};

AgenticSession &session()
{
    static AgenticSession s;
    return s;
}

// Subscribe to the event bus once. transaction.cpp publishes exactly
// one AgentEvent per successful mutation (runMutation) and undo/redo
// (runUndoStep); reads, dry runs, refused mutations and the agentic
// tool itself publish nothing, which is the golden 69/70 contract.
void wireBus()
{
    AgenticSession &s = session();
    if (s.wired) {
        return;
    }
    s.wired = true;
    QObject::connect(&AgenticEventBus::instance(), &AgenticEventBus::eventPublished, &AgenticEventBus::instance(),
                     [](const AgentEvent &event) {
                         AgenticSession &sess = session();
                         if (!sess.enabled) {
                             return; // disabled: mutations work, no event, no trail
                         }
                         QJsonObject entry;
                         entry.insert(QStringLiteral("tool"), event.tool);
                         entry.insert(QStringLiteral("action"), event.action);
                         entry.insert(QStringLiteral("summary"), event.summary);
                         entry.insert(QStringLiteral("revision"), static_cast<double>(event.revision));
                         entry.insert(QStringLiteral("timestamp"),
                                      event.timestamp.toUTC().toString(Qt::ISODateWithMs));
                         sess.trail.append(entry);
                         if (sess.trail.size() > AgenticEventBus::RingCapacity) {
                             sess.trail.removeFirst();
                         }
                         // Queued, not sent: the wire notification must
                         // arrive AFTER the mutating tool's response
                         // (transports flush after sendMessage).
                         Notifications::queueAgenticEvent(entry);
                     });
}

ToolResult codedError(const QString &code, const QString &message)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, structured);
}

QJsonObject statusJson()
{
    const AgenticSession &s = session();
    QJsonObject out;
    out.insert(QStringLiteral("enabled"), s.enabled);
    out.insert(QStringLiteral("paused"), s.enabled && AgenticGate::instance().isPaused());
    out.insert(QStringLiteral("speed"), s.speed);
    out.insert(QStringLiteral("current_step"),
               s.trail.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(s.trail.last()));
    out.insert(QStringLiteral("next_step"), QJsonValue(QJsonValue::Null));
    out.insert(QStringLiteral("event_count"), int(s.trail.size()));
    return out;
}

ToolResult dispatch(const QJsonObject &args)
{
    wireBus();
    AgenticSession &s = session();
    const QString action = args.value(QStringLiteral("action")).toString().trimmed().toLower();

    if (action == QLatin1String("status")) {
        QJsonObject out = statusJson();
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("enable")) {
        QString speed = args.value(QStringLiteral("speed")).toString().trimmed().toLower();
        if (speed.isEmpty()) {
            speed = s.speed;
        }
        // Wire vocabulary is realtime|fast|instant (golden 69/70);
        // accept the pacing module's spellings as aliases.
        if (speed == QLatin1String("real-time") || speed == QLatin1String("real_time")) {
            speed = QStringLiteral("realtime");
        } else if (speed == QLatin1String("accelerated")) {
            speed = QStringLiteral("fast");
        }
        if (speed != QLatin1String("realtime") && speed != QLatin1String("fast") && speed != QLatin1String("instant")) {
            return codedError(QStringLiteral("invalid_argument"),
                              QStringLiteral("Unknown agentic speed \"%1\". Valid speed values: \"realtime\", \"fast\", \"instant\" "
                                             "(instant = no presentation pacing, the headless/test mode).")
                                  .arg(speed));
        }
        s.enabled = true;
        s.speed = speed;
        QJsonObject out = statusJson();
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("disable")) {
        s.enabled = false;
        AgenticGate::instance().resume(); // disabling clears any pause
        QJsonObject out = statusJson();
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("pause")) {
        if (!s.enabled) {
            return codedError(QStringLiteral("agentic_disabled"),
                              QStringLiteral("Agentic mode is disabled, so there is nothing to pause. Call agentic action \"enable\" first."));
        }
        AgenticGate::instance().pause(); // idempotent: re-pause updates state
        QJsonObject out = statusJson();
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("resume")) {
        if (!s.enabled) {
            return codedError(QStringLiteral("agentic_disabled"),
                              QStringLiteral("Agentic mode is disabled, so it cannot be resumed. Call agentic action \"enable\" first."));
        }
        AgenticGate::instance().resume();
        QJsonObject out = statusJson();
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }
    if (action == QLatin1String("events")) {
        int limit = args.value(QStringLiteral("limit")).toInt(50);
        if (limit < 1) {
            limit = 1;
        }
        QJsonArray events;
        const int from = qMax(0, int(s.trail.size()) - limit);
        for (int i = from; i < s.trail.size(); ++i) {
            events.append(s.trail.at(i));
        }
        QJsonObject out;
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("enabled"), s.enabled);
        out.insert(QStringLiteral("paused"), s.enabled && AgenticGate::instance().isPaused());
        out.insert(QStringLiteral("count"), int(events.size()));
        out.insert(QStringLiteral("events"), events);
        return ToolResult::ok(out);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown agentic action \"%1\". Valid actions: enable, disable, pause, resume, status, events.").arg(action));
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

} // namespace

void registerAgenticTools(ToolRegistry &registry)
{
    wireBus();
    QJsonObject properties;
    QJsonObject action = prop(QStringLiteral("string"),
                              QStringLiteral("enable {speed?}: turn live agentic mode on. disable: turn it off (clears pause). "
                                             "pause/resume: gate mutations while enabled (paused mutations are refused, reads keep working). "
                                             "status: enabled/paused/speed/current_step/next_step. events {limit?}: audit trail of mutations "
                                             "recorded while enabled."));
    action.insert(QStringLiteral("enum"), QJsonArray{QStringLiteral("enable"), QStringLiteral("disable"), QStringLiteral("pause"),
                                                     QStringLiteral("resume"), QStringLiteral("status"), QStringLiteral("events")});
    properties.insert(QStringLiteral("action"), action);
    properties.insert(QStringLiteral("speed"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("enable only: presentation speed \"realtime\" | \"fast\" | \"instant\" (instant = no pacing, "
                                          "headless-safe). Aliases real-time/accelerated are accepted.")));
    QJsonObject limit = prop(QStringLiteral("integer"), QStringLiteral("events only: max trail entries returned (default 50)."));
    limit.insert(QStringLiteral("minimum"), 1);
    limit.insert(QStringLiteral("maximum"), 500);
    properties.insert(QStringLiteral("limit"), limit);

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    schema.insert(QStringLiteral("additionalProperties"), false);

    ToolDef def;
    def.name = QStringLiteral("agentic");
    def.title = QStringLiteral("Live agentic mode");
    def.description = QStringLiteral("Control the live agentic mode (Phase 19): action \"enable\" {speed: realtime|fast|instant} makes every "
                                     "successful mutation push one notifications/agentic/event {tool, action, revision} after its response and "
                                     "records it in the audit trail (action \"events\"); \"pause\" refuses new mutations with an agentic_paused "
                                     "error while reads and status keep working, \"resume\" reopens the gate, \"disable\" stops events and clears "
                                     "any pause. Works headless (speed instant); presentation (cursor/highlight/panel) is GUI-only.");
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), false);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("agentic"), args, error)) {
            auditLog(QStringLiteral("agentic"), args, false);
            return error;
        }
        ToolResult result = dispatch(args);
        auditLog(QStringLiteral("agentic"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
