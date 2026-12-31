/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "perception_monitor.h"

#include "core.h"
#include "doc/kdenlivedoc.h"
#include "mcp/ids.h"
#include "mcp/tools/toolregistry.h"
#include "monitor/monitor.h"
#include "monitor/monitormanager.h"
#include "monitor/monitorproxy.h"
#include "profiles/profilemodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <memory>
#include <unordered_set>
#include <vector>

namespace Mcp {
namespace {

QJsonObject prop(const QString &type, const QString &description)
{
    return QJsonObject{{QStringLiteral("type"), type}, {QStringLiteral("description"), description}};
}

QJsonObject enumProp(const QStringList &values, const QString &description)
{
    QJsonArray array;
    for (const QString &value : values) {
        array.append(value);
    }
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("enum"), array},
                       {QStringLiteral("description"), description}};
}

QString displayId(const char *kind, int sessionId)
{
    const QString uuid = existingPersistentId(QLatin1String(kind), sessionId);
    return uuid.isEmpty() ? QString(QLatin1String(kind) + QLatin1Char(':') + QString::number(sessionId))
                          : QString(QLatin1String(kind) + QLatin1Char(':') + uuid);
}

struct Resolved {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QUuid uuid;
    QString error;
};

Resolved resolveTimeline(const QJsonObject &args)
{
    Resolved out;
    out.doc = pCore ? pCore->currentDoc() : nullptr;
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (project tool), then retry.");
        return out;
    }
    const QString sequenceId = args.value(QStringLiteral("sequence_id")).toString().trimmed();
    if (!sequenceId.isEmpty()) {
        QString text = sequenceId;
        if (text.startsWith(QLatin1String("sequence:"))) {
            text = text.mid(9);
        }
        out.uuid = QUuid(text);
        if (out.uuid.isNull()) {
            out.error = QStringLiteral("sequence_id '%1' is not valid; use sequence:<uuid> from the sequences tool, or omit it for the active sequence.")
                            .arg(sequenceId);
            return out;
        }
    } else {
        out.uuid = out.doc->activeUuid;
        if (out.uuid.isNull() && !out.doc->getTimelinesUuids().isEmpty()) {
            out.uuid = out.doc->getTimelinesUuids().first();
        }
    }
    if (out.uuid.isNull()) {
        out.error = QStringLiteral("The open project has no sequence yet. Create one with the sequences tool, then retry.");
        return out;
    }
    out.model = out.doc->getTimeline(out.uuid, true);
    if (!out.model) {
        out.error = QStringLiteral("Sequence %1 is not loaded. Call sequences list and pass a loaded sequence_id, or omit sequence_id.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces));
    }
    return out;
}

/** Headless playhead: document state per sequence (no consumer).
 *  In the GUI the project monitor owns the real position. */
QHash<QUuid, int> &headlessPlayheads()
{
    static QHash<QUuid, int> positions;
    return positions;
}

Monitor *projectMonitor()
{
    if (!pCore || !pCore->window() || !pCore->monitorManager()) {
        return nullptr;
    }
    return pCore->monitorManager()->projectMonitor();
}

int playheadFrame(const Resolved &resolved, Monitor *monitor)
{
    if (monitor != nullptr) {
        return monitor->position();
    }
    return headlessPlayheads().value(resolved.uuid, 0);
}

// Callers resolve the monitor once and pass it in: projectMonitor()
// walks pCore->window()/monitorManager() and stateJson used to repeat
// that walk (plus playheadFrame's) on every monitor call, which agents
// poll. Selection ids still cost one existingPersistentId() lookup per
// selected item; keep the selection small or add a position-only action.
QJsonObject stateJson(const Resolved &resolved, Monitor *monitor)
{
    QJsonObject out;
    out.insert(QStringLiteral("sequence_id"),
               QString(QLatin1String("sequence:") + resolved.uuid.toString(QUuid::WithoutBraces)));
    out.insert(QStringLiteral("sequence_name"), resolved.model->property("visibleSequenceName").toString());
    out.insert(QStringLiteral("active_sequence_id"),
               resolved.doc->activeUuid.isNull()
                   ? QJsonValue::Null
                   : QJsonValue(QString(QLatin1String("sequence:") + resolved.doc->activeUuid.toString(QUuid::WithoutBraces))));
    const int duration = resolved.model->duration();
    out.insert(QStringLiteral("duration_frames"), duration);
    out.insert(QStringLiteral("playhead_frame"), playheadFrame(resolved, monitor));
    const std::unique_ptr<ProfileModel> &profile = pCore->getCurrentProfile();
    if (profile) {
        out.insert(QStringLiteral("fps"),
                   QJsonObject{{QStringLiteral("num"), profile->frame_rate_num()},
                               {QStringLiteral("den"), profile->frame_rate_den()}});
    }
    const std::unordered_set<int> currentSelection = resolved.model->getCurrentSelection();
    QJsonArray selection;
    for (int id : currentSelection) {
        if (resolved.model->isClip(id)) {
            selection.append(displayId("clip", id));
        } else if (resolved.model->isComposition(id)) {
            selection.append(displayId("composition", id));
        }
    }
    out.insert(QStringLiteral("selection"), selection);
    out.insert(QStringLiteral("gui"), monitor != nullptr);
    out.insert(QStringLiteral("playing"), monitor != nullptr && monitor->isPlaying());
    if (monitor == nullptr) {
        out.insert(QStringLiteral("note"),
                   QStringLiteral("Headless: playhead/selection are document state with no consumer; play/pause need the GUI. "
                                  "Use preview_frame to see a frame."));
    }
    return out;
}

ToolResult monitorTool(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    const Resolved resolved = resolveTimeline(args);
    if (!resolved.model) {
        return ToolResult::error(resolved.error);
    }
    const int duration = resolved.model->duration();

    if (action == QLatin1String("get")) {
        QJsonObject out = stateJson(resolved, projectMonitor());
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }

    if (action == QLatin1String("set_playhead")) {
        if (!args.contains(QStringLiteral("frame"))) {
            return ToolResult::error(QStringLiteral("set_playhead needs \"frame\" (integer, 0..%1 for this sequence). "
                                                    "Read the current position with action \"get\" first if unsure.")
                                         .arg(duration));
        }
        const int frame = args.value(QStringLiteral("frame")).toInt(-1);
        if (frame < 0 || frame > duration) {
            return ToolResult::error(QStringLiteral("frame %1 is outside this sequence (valid 0..%2, duration_frames from action \"get\"). "
                                                    "Pick a frame inside the sequence and retry.")
                                         .arg(frame)
                                         .arg(duration));
        }
        if (Monitor *monitor = projectMonitor()) {
            if (MonitorProxy *proxy = monitor->getControllerProxy(); proxy != nullptr && monitor->position() != frame) {
                // noAudioScrub=true: an MCP seek is navigation, not a
                // human scrub; skip scrub_audio consumer work per seek.
                proxy->setPositionAdvanced(frame, true);
            }
        }
        headlessPlayheads().insert(resolved.uuid, frame);
        QJsonObject out = stateJson(resolved, projectMonitor());
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }

    if (action == QLatin1String("set_selection")) {
        const QJsonArray ids = args.value(QStringLiteral("clip_ids")).toArray();
        std::unordered_set<int> sessionIds;
        std::unordered_set<QString> seen;
        seen.reserve(ids.size());
        for (const QJsonValue &value : ids) {
            const QString id = value.toString().trimmed();
            if (!seen.insert(id).second) {
                continue; // duplicate: resolveId would rescan the timeline
            }
            const auto resolvedId = resolveId(id);
            if (!resolvedId || (resolvedId->kind != QLatin1String("clip") && resolvedId->kind != QLatin1String("composition"))) {
                return ToolResult::error(QStringLiteral("clip_id '%1' does not resolve to a timeline clip/composition in the open project "
                                                        "(stale id?). Call timeline_get to re-list current clip ids, then retry. "
                                                        "Selection was not changed.")
                                             .arg(id));
            }
            sessionIds.insert(resolvedId->sessionId);
        }
        if (!resolved.model->requestSetSelection(sessionIds)) {
            return ToolResult::error(QStringLiteral("The timeline refused that selection. Re-list clips with timeline_get and retry "
                                                    "with ids from the same sequence."));
        }
        QJsonObject out = stateJson(resolved, projectMonitor());
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }

    if (action == QLatin1String("play") || action == QLatin1String("pause")) {
        Monitor *monitor = projectMonitor();
        if (monitor == nullptr) {
            return ToolResult::error(QStringLiteral("'%1' needs the GUI monitor: this server is headless, so nothing would actually %2. "
                                                    "Playhead/selection still work as document state (set_playhead/set_selection); "
                                                    "use preview_frame to inspect frames, or connect to the GUI via --mcp-bridge.")
                                         .arg(action, action == QLatin1String("play") ? QStringLiteral("play") : QStringLiteral("pause")));
        }
        if (action == QLatin1String("play")) {
            pCore->monitorManager()->slotPlay();
        } else {
            pCore->monitorManager()->slotPause();
        }
        QJsonObject out = stateJson(resolved, projectMonitor());
        out.insert(QStringLiteral("action"), action);
        return ToolResult::ok(out);
    }

    return ToolResult::error(QStringLiteral("Unknown monitor action '%1'. Valid actions: get, set_playhead, set_selection, play, pause.").arg(action));
}

} // namespace

void registerMonitorTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp({QStringLiteral("get"), QStringLiteral("set_playhead"), QStringLiteral("set_selection"),
                                QStringLiteral("play"), QStringLiteral("pause")},
                               QStringLiteral("get: playhead frame, selection, active sequence, playing. set_playhead: move playhead to frame. "
                                              "set_selection: replace selection with clip_ids (empty array clears). play/pause: GUI monitor only.")));
    properties.insert(QStringLiteral("sequence_id"),
                      prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
    QJsonObject frame = prop(QStringLiteral("integer"),
                             QStringLiteral("Playhead frame for set_playhead, 0..duration_frames (see get). Integer frames at project fps."));
    frame.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("frame"), frame);
    QJsonObject clipIds;
    clipIds.insert(QStringLiteral("type"), QStringLiteral("array"));
    clipIds.insert(QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}});
    clipIds.insert(QStringLiteral("description"),
                   QStringLiteral("clip:<uuid>/composition:<uuid> ids from timeline_get for set_selection. Empty array clears the selection."));
    properties.insert(QStringLiteral("clip_ids"), clipIds);

    QJsonObject schema;
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), properties);
    schema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    schema.insert(QStringLiteral("additionalProperties"), false);

    ToolDef def;
    def.name = QStringLiteral("monitor");
    def.title = QStringLiteral("Monitor");
    def.description = QStringLiteral("Playhead and selection get/set plus playback play/pause (PLAN.md §6.6), so a human can follow the agent. "
                                     "Playhead/selection are view state: no undo step, no document modification, allowed in read-only mode. "
                                     "Headless: state only, play/pause return an honest error; use preview_frame to see frames.");
    def.inputSchema = schema;
    def.annotations.insert(QStringLiteral("readOnlyHint"), true);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.annotations.insert(QStringLiteral("idempotentHint"), true);
    def.annotations.insert(QStringLiteral("openWorldHint"), false);
    def.handler = [](const QJsonObject &args) { return monitorTool(args); };
    registry.addTool(def);
}

} // namespace Mcp
