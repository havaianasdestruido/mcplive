/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "writetools_subtitles.h"

#include "bin/model/subtitlemodel.hpp"
#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "timeline2/model/timelineitemmodel.hpp"
#include "undohelper.hpp"
#include "utils/gentime.h"

#include <QColor>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <memory>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- helpers

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QString error;
};

ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore->currentDoc();
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (project tool action open/new), then retry.");
        return out;
    }
    QUuid uuid;
    const QString sequenceId = args.value(QStringLiteral("sequence_id")).toString().trimmed();
    if (!sequenceId.isEmpty()) {
        QString uuidText = sequenceId;
        if (uuidText.startsWith(QLatin1String("sequence:"))) {
            uuidText = uuidText.mid(9);
        }
        uuid = QUuid(uuidText);
        if (uuid.isNull()) {
            out.error = QStringLiteral("sequence_id '%1' is not valid. Use sequence:<uuid> as returned by the sequences tool, or omit it for the active sequence.").arg(sequenceId);
            return out;
        }
    } else {
        uuid = out.doc->activeUuid;
        if (uuid.isNull() && !out.doc->getTimelinesUuids().isEmpty()) {
            uuid = out.doc->getTimelinesUuids().first();
        }
    }
    if (uuid.isNull()) {
        out.error = QStringLiteral("The open project has no sequence yet. Create one with the sequences tool, then retry.");
        return out;
    }
    out.model = out.doc->getTimeline(uuid, true);
    if (!out.model) {
        out.error = QStringLiteral("Sequence %1 is not loaded. List sequences with the sequences tool and pass a current sequence_id, or omit it.").arg(uuid.toString(QUuid::WithoutBraces));
    }
    return out;
}

double fps()
{
    const double f = pCore->getCurrentFps();
    return f > 0 ? f : 25.0;
}

int framesOf(const GenTime &time)
{
    return time.frames(fps());
}

GenTime timeOf(int frame)
{
    return GenTime(frame, fps());
}

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject enumProp(const QStringList &values, const QString &description)
{
    QJsonObject p = prop(QStringLiteral("string"), description);
    QJsonArray arr;
    for (const QString &v : values) {
        arr.append(v);
    }
    p.insert(QStringLiteral("enum"), arr);
    return p;
}

QJsonObject intProp(const QString &description, int minimum, int maximum)
{
    QJsonObject p = prop(QStringLiteral("integer"), description);
    p.insert(QStringLiteral("minimum"), minimum);
    p.insert(QStringLiteral("maximum"), maximum);
    return p;
}

QString cueId(int sessionId)
{
    return QString(QLatin1String("subtitle:") + QString::number(sessionId));
}

bool parseCueId(const QJsonObject &args, int &sessionId, ToolResult &error)
{
    const QString text = args.value(QStringLiteral("subtitle_id")).toString().trimmed();
    if (text.isEmpty()) {
        error = ToolResult::error(QStringLiteral("subtitle_id is required for this action. Use subtitle:<id> as returned by subtitles action list/add."));
        return false;
    }
    QString num = text;
    if (num.startsWith(QLatin1String("subtitle:"))) {
        num = num.mid(9);
    }
    bool ok = false;
    sessionId = num.toInt(&ok);
    if (!ok || sessionId < 0) {
        error = ToolResult::error(QStringLiteral("subtitle_id '%1' is not valid. Use subtitle:<integer id> from subtitles action list (ids are session ids; re-list after reopening the project).").arg(text));
        return false;
    }
    return true;
}

QJsonObject cueJson(const std::shared_ptr<SubtitleModel> &subs, int id)
{
    const int layer = subs->getLayerForId(id);
    const int start = framesOf(subs->getStartPosForId(id));
    const int end = subs->getSubtitleEnd(id);
    QJsonObject cue;
    cue.insert(QStringLiteral("id"), cueId(id));
    cue.insert(QStringLiteral("layer"), layer);
    cue.insert(QStringLiteral("start_frame"), start);
    cue.insert(QStringLiteral("end_frame"), end);
    cue.insert(QStringLiteral("duration_frames"), end - start);
    cue.insert(QStringLiteral("text"), subs->getText(id));
    cue.insert(QStringLiteral("style_name"), subs->getStyleName(id));
    return cue;
}

QJsonObject styleJson(const QString &name, const SubtitleStyle &style)
{
    QJsonObject out;
    out.insert(QStringLiteral("name"), name);
    out.insert(QStringLiteral("font_name"), style.fontName());
    out.insert(QStringLiteral("font_size"), style.fontSize());
    out.insert(QStringLiteral("primary_color"), style.primaryColour().name(QColor::HexRgb).toUpper());
    out.insert(QStringLiteral("outline_color"), style.outlineColour().name(QColor::HexRgb).toUpper());
    out.insert(QStringLiteral("back_color"), style.backColour().name(QColor::HexRgb).toUpper());
    out.insert(QStringLiteral("bold"), style.bold());
    out.insert(QStringLiteral("italic"), style.italic());
    out.insert(QStringLiteral("alignment"), style.alignment());
    out.insert(QStringLiteral("margin_v"), style.marginV());
    out.insert(QStringLiteral("outline"), style.outline());
    return out;
}

QString timestamp(int frame, bool vtt)
{
    const double seconds = frame / fps();
    const int totalMs = static_cast<int>(std::llround(seconds * 1000.0));
    const int h = totalMs / 3600000;
    const int m = (totalMs / 60000) % 60;
    const int s = (totalMs / 1000) % 60;
    const int ms = totalMs % 1000;
    return QStringLiteral("%1:%2:%3%4%5")
        .arg(h, 2, 10, QLatin1Char('0'))
        .arg(m, 2, 10, QLatin1Char('0'))
        .arg(s, 2, 10, QLatin1Char('0'))
        .arg(vtt ? QStringLiteral(".") : QStringLiteral(","))
        .arg(ms, 3, 10, QLatin1Char('0'));
}

/** Validate start/end/text shared by add/update. Teaches ranges. */
bool validateCue(int start, int end, const QString &text, ToolResult &error)
{
    if (start < 0) {
        error = ToolResult::error(QStringLiteral("start_frame must be >= 0 (got %1). Frames are integers at the project fps; omit nothing, pass e.g. start_frame 0.").arg(start));
        return false;
    }
    if (end <= start) {
        error = ToolResult::error(QStringLiteral("end_frame (%1) must be greater than start_frame (%2); a cue needs at least 1 frame, typically 25-75 frames (1-3 s).").arg(end).arg(start));
        return false;
    }
    if (text.trimmed().isEmpty()) {
        error = ToolResult::error(QStringLiteral("text must not be empty. Pass the cue text, e.g. \"Hello world\" (use \\n for a second line)."));
        return false;
    }
    return true;
}

std::shared_ptr<SubtitleModel> ensureSubs(const ResolvedTimeline &timeline, bool create)
{
    auto subs = timeline.model->getSubtitleModel();
    if (!subs && create) {
        subs = timeline.model->createSubtitleModel();
    }
    return subs;
}

// ---------------------------------------------------------------- actions

ToolResult listAction(const QJsonObject &args)
{
    const ResolvedTimeline timeline = resolveTimeline(args);
    if (!timeline.model) {
        return ToolResult::error(timeline.error);
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("list"));
    const auto subs = ensureSubs(timeline, false);
    QJsonArray cues;
    QJsonArray styles;
    if (subs) {
        std::vector<int> ids;
        for (int id : subs->getAllSubIds()) {
            ids.push_back(id);
        }
        std::sort(ids.begin(), ids.end(), [&subs](int a, int b) {
            const int la = subs->getLayerForId(a);
            const int lb = subs->getLayerForId(b);
            if (la != lb) {
                return la < lb;
            }
            return framesOf(subs->getStartPosForId(a)) < framesOf(subs->getStartPosForId(b));
        });
        const int limit = qBound(1, args.value(QStringLiteral("limit")).toInt(500), 5000);
        const int offset = qMax(0, args.value(QStringLiteral("cursor")).toString().toInt());
        for (int i = offset; i < static_cast<int>(ids.size()) && cues.size() < limit; ++i) {
            cues.append(cueJson(subs, ids[static_cast<size_t>(i)]));
        }
        if (offset + cues.size() < static_cast<int>(ids.size())) {
            out.insert(QStringLiteral("next_cursor"), QString::number(offset + cues.size()));
        }
        out.insert(QStringLiteral("count"), static_cast<int>(ids.size()));
        for (const auto &pair : subs->getAllSubtitleStyles()) {
            styles.append(styleJson(pair.first, pair.second));
        }
        out.insert(QStringLiteral("max_layer"), subs->getMaxLayer());
        out.insert(QStringLiteral("locked"), subs->isLocked());
    } else {
        out.insert(QStringLiteral("count"), 0);
        out.insert(QStringLiteral("max_layer"), 0);
        out.insert(QStringLiteral("locked"), false);
    }
    out.insert(QStringLiteral("subtitles"), cues);
    out.insert(QStringLiteral("styles"), styles);
    out.insert(QStringLiteral("fps"), fps());
    return ToolResult::ok(out);
}

ToolResult exportAction(const QJsonObject &args)
{
    if (permissionMode() == PermissionMode::ReadOnly) {
        return ToolResult::error(QStringLiteral("Permission mode is read-only; export writes a file. Switch the GUI permission mode to edit/full or unset MCPLIVE_MCP_PERMISSIONS, then retry."));
    }
    const ResolvedTimeline timeline = resolveTimeline(args);
    if (!timeline.model) {
        return ToolResult::error(timeline.error);
    }
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    if (path.isEmpty()) {
        return ToolResult::error(QStringLiteral("path is required for export, e.g. /home/user/subs.srt or /home/user/subs.vtt (inside an allowed root)."));
    }
    QString format = args.value(QStringLiteral("format")).toString().trimmed().toLower();
    if (format.isEmpty()) {
        if (path.endsWith(QLatin1String(".vtt"), Qt::CaseInsensitive)) {
            format = QStringLiteral("vtt");
        } else if (path.endsWith(QLatin1String(".srt"), Qt::CaseInsensitive)) {
            format = QStringLiteral("srt");
        }
    }
    if (format != QLatin1String("srt") && format != QLatin1String("vtt")) {
        return ToolResult::error(QStringLiteral("format must be \"srt\" or \"vtt\" (got '%1'); or end path with .srt/.vtt and omit format.").arg(format.isEmpty() ? path : format));
    }
    if (!pathAllowed(path, true)) {
        return ToolResult::error(QStringLiteral("Path '%1' is outside the allowed write roots. Export under the project/home directory or extend MCPLIVE_MCP_ROOTS.").arg(path));
    }
    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool(false);
    const auto subs = ensureSubs(timeline, false);
    const int count = subs ? subs->count() : 0;
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("export"));
    out.insert(QStringLiteral("path"), path);
    out.insert(QStringLiteral("format"), format);
    out.insert(QStringLiteral("count"), count);
    if (dryRun) {
        out.insert(QStringLiteral("dry_run"), true);
        out.insert(QStringLiteral("would_overwrite"), QFileInfo::exists(path));
        return ToolResult::ok(out);
    }
    if (QFileInfo::exists(path) && !args.value(QStringLiteral("overwrite")).toBool(false)) {
        return ToolResult::error(QStringLiteral("'%1' already exists. Pass overwrite:true to replace it, or choose another path.").arg(path));
    }
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        return ToolResult::error(QStringLiteral("Cannot write '%1': %2. Check the directory exists and is writable.").arg(path, file.errorString()));
    }
    QTextStream stream(&file);
    stream.setEncoding(QStringConverter::Utf8);
    const bool vtt = format == QLatin1String("vtt");
    if (vtt) {
        stream << "WEBVTT\n\n";
    }
    int index = 1;
    if (subs) {
        auto all = subs->getAllSubtitles();
        std::sort(all.begin(), all.end(), [](const auto &a, const auto &b) {
            if (a.first.first != b.first.first) {
                return a.first.first < b.first.first;
            }
            return a.first.second < b.first.second;
        });
        for (const auto &item : all) {
            const int start = framesOf(item.first.second);
            const int end = framesOf(item.second.endTime());
            if (!vtt) {
                stream << index++ << "\n";
            }
            stream << timestamp(start, vtt) << " --> " << timestamp(end, vtt) << "\n";
            QString text = item.second.text();
            text.replace(QStringLiteral("\\N"), QStringLiteral("\n"));
            stream << text.trimmed() << "\n\n";
        }
    }
    file.close();
    out.insert(QStringLiteral("dry_run"), false);
    out.insert(QStringLiteral("bytes"), static_cast<qint64>(QFileInfo(path).size()));
    return ToolResult::ok(out);
}

ToolResult mutation(const QJsonObject &args, const QString &action, bool dryRun)
{
    const ResolvedTimeline timeline = resolveTimeline(args);
    if (!timeline.model) {
        return ToolResult::error(timeline.error);
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);

    if (action == QLatin1String("add")) {
        const int start = args.value(QStringLiteral("start_frame")).toInt(-1);
        const int end = args.value(QStringLiteral("end_frame")).toInt(-1);
        const QString text = args.value(QStringLiteral("text")).toString();
        const int layer = args.value(QStringLiteral("layer")).toInt(0);
        const QString styleName = args.value(QStringLiteral("style_name")).toString(QStringLiteral("Default"));
        ToolResult error;
        if (!validateCue(start, end, text, error)) {
            return error;
        }
        if (layer < 0 || layer > 16) {
            return ToolResult::error(QStringLiteral("layer must be 0..16 (got %1); 0 is the main subtitle layer, higher layers stack above.").arg(layer));
        }
        auto subs = ensureSubs(timeline, !dryRun);
        if (subs && subs->isLocked()) {
            return ToolResult::error(QStringLiteral("The subtitle track is locked. Unlock it in the GUI (subtitle track head) or via track_edit, then retry."));
        }
        if (dryRun) {
            out.insert(QStringLiteral("would_add"), QJsonObject{{QStringLiteral("start_frame"), start},
                                                                {QStringLiteral("end_frame"), end},
                                                                {QStringLiteral("layer"), layer},
                                                                {QStringLiteral("text"), text},
                                                                {QStringLiteral("style_name"), styleName}});
            return ToolResult::ok(out);
        }
        if (layer > subs->getMaxLayer()) {
            subs->setMaxLayer(layer);
        }
        const auto before = subs->getAllSubIds();
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        const SubtitleEvent event(true, timeOf(end), styleName, QString(), 0, 0, 0, QString(), text);
        if (!subs->addSubtitle({layer, timeOf(start)}, event, undo, redo)) {
            return ToolResult::error(QStringLiteral("Could not add cue at frame %1 layer %2: another cue already starts there, or the track is locked. Re-list with subtitles action list and pick a free start_frame/layer.").arg(start).arg(layer));
        }
        pCore->pushUndo(undo, redo, QStringLiteral("Add subtitle"));
        int newId = -1;
        for (int id : subs->getAllSubIds()) {
            if (before.count(id) == 0) {
                newId = id;
            }
        }
        out.insert(QStringLiteral("subtitle"), newId >= 0 ? cueJson(subs, newId) : QJsonObject());
        out.insert(QStringLiteral("count"), subs->count());
        return ToolResult::ok(out);
    }

    if (action == QLatin1String("update") || action == QLatin1String("remove")) {
        int id = -1;
        ToolResult error;
        if (!parseCueId(args, id, error)) {
            return error;
        }
        auto subs = ensureSubs(timeline, false);
        if (!subs || !subs->hasSubtitle(id)) {
            return ToolResult::error(QStringLiteral("stale_id: %1 does not exist on this sequence. Re-list with subtitles action list and use a current id.").arg(cueId(id)));
        }
        if (subs->isLocked()) {
            return ToolResult::error(QStringLiteral("The subtitle track is locked. Unlock it in the GUI, then retry."));
        }
        const int oldLayer = subs->getLayerForId(id);
        const int oldStart = framesOf(subs->getStartPosForId(id));
        const SubtitleEvent oldEvent = subs->getSubtitle(oldLayer, subs->getStartPosForId(id));
        if (dryRun) {
            out.insert(QStringLiteral("subtitle"), cueJson(subs, id));
            out.insert(action == QLatin1String("remove") ? QStringLiteral("would_remove") : QStringLiteral("would_update"), true);
            return ToolResult::ok(out);
        }
        if (action == QLatin1String("remove")) {
            if (!subs->removeSubtitle(id)) {
                return ToolResult::error(QStringLiteral("Could not remove %1 (locked track?). Re-list and retry.").arg(cueId(id)));
            }
            Fun undo = [subs, id, oldLayer, oldStart, oldEvent]() { return subs->addSubtitle(id, {oldLayer, timeOf(oldStart)}, oldEvent); };
            Fun redo = [subs, id]() { return subs->removeSubtitle(id); };
            pCore->pushUndo(undo, redo, QStringLiteral("Remove subtitle"));
            out.insert(QStringLiteral("removed"), cueId(id));
            out.insert(QStringLiteral("count"), subs->count());
            return ToolResult::ok(out);
        }
        // update: remove + re-add under the same id, one undo step.
        const int newStart = args.contains(QStringLiteral("start_frame")) ? args.value(QStringLiteral("start_frame")).toInt() : oldStart;
        const int newEnd = args.contains(QStringLiteral("end_frame")) ? args.value(QStringLiteral("end_frame")).toInt() : framesOf(oldEvent.endTime());
        const QString newText = args.contains(QStringLiteral("text")) ? args.value(QStringLiteral("text")).toString() : oldEvent.text();
        const int newLayer = args.contains(QStringLiteral("layer")) ? args.value(QStringLiteral("layer")).toInt() : oldLayer;
        const QString newStyle = args.contains(QStringLiteral("style_name")) ? args.value(QStringLiteral("style_name")).toString() : oldEvent.styleName();
        if (!validateCue(newStart, newEnd, newText, error)) {
            return error;
        }
        if (newLayer < 0 || newLayer > 16) {
            return ToolResult::error(QStringLiteral("layer must be 0..16 (got %1).").arg(newLayer));
        }
        SubtitleEvent newEvent = oldEvent;
        newEvent.setEndTime(timeOf(newEnd));
        newEvent.setText(newText);
        newEvent.setStyleName(newStyle);
        if (newLayer > subs->getMaxLayer()) {
            subs->setMaxLayer(newLayer);
        }
        if (!subs->removeSubtitle(id) || !subs->addSubtitle(id, {newLayer, timeOf(newStart)}, newEvent)) {
            // Best-effort restore; runMutation rollback also covers via undo below if pushed.
            subs->addSubtitle(id, {oldLayer, timeOf(oldStart)}, oldEvent);
            return ToolResult::error(QStringLiteral("Could not update %1: target start_frame %2 layer %3 may already hold a cue. Re-list and pick a free position.").arg(cueId(id)).arg(newStart).arg(newLayer));
        }
        Fun undo = [subs, id, oldLayer, oldStart, oldEvent, newLayer, newStart]() {
            subs->removeSubtitle(id);
            return subs->addSubtitle(id, {oldLayer, timeOf(oldStart)}, oldEvent);
        };
        Fun redo = [subs, id, newLayer, newStart, newEvent]() {
            subs->removeSubtitle(id);
            return subs->addSubtitle(id, {newLayer, timeOf(newStart)}, newEvent);
        };
        pCore->pushUndo(undo, redo, QStringLiteral("Edit subtitle"));
        out.insert(QStringLiteral("subtitle"), cueJson(subs, id));
        return ToolResult::ok(out);
    }

    if (action == QLatin1String("import")) {
        const QString path = args.value(QStringLiteral("path")).toString().trimmed();
        if (path.isEmpty()) {
            return ToolResult::error(QStringLiteral("path is required for import, e.g. /home/user/subs.srt (also .vtt/.ass/.sbv, inside an allowed root)."));
        }
        const QString lower = path.toLower();
        if (!lower.endsWith(QLatin1String(".srt")) && !lower.endsWith(QLatin1String(".vtt")) && !lower.endsWith(QLatin1String(".ass"))
            && !lower.endsWith(QLatin1String(".sbv"))) {
            return ToolResult::error(QStringLiteral("Unsupported subtitle file '%1'. Import supports .srt, .vtt, .ass and .sbv; convert other formats to SRT first.").arg(path));
        }
        if (!pathAllowed(path, false)) {
            return ToolResult::error(QStringLiteral("Path '%1' is outside the allowed read roots. Move it under the project/home directory or extend MCPLIVE_MCP_ROOTS.").arg(path));
        }
        if (!QFileInfo::exists(path)) {
            return ToolResult::error(QStringLiteral("File '%1' does not exist. Check the path (absolute paths are safest) and retry.").arg(path));
        }
        const int offset = args.value(QStringLiteral("offset_frames")).toInt(0);
        if (dryRun) {
            QFile file(path);
            int cues = 0;
            if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
                const QString content = QString::fromUtf8(file.readAll());
                cues = content.count(QStringLiteral("-->"));
                if (cues == 0) {
                    cues = content.count(QRegularExpression(QStringLiteral("^Dialogue:"), QRegularExpression::MultilineOption));
                }
            }
            out.insert(QStringLiteral("would_import"), QJsonObject{{QStringLiteral("path"), path},
                                                                   {QStringLiteral("offset_frames"), offset},
                                                                   {QStringLiteral("estimated_cues"), cues}});
            return ToolResult::ok(out);
        }
        auto subs = ensureSubs(timeline, true);
        if (subs->isLocked()) {
            return ToolResult::error(QStringLiteral("The subtitle track is locked. Unlock it in the GUI, then retry."));
        }
        const int before = subs->count();
        subs->importSubtitle(path, offset, true, static_cast<float>(fps()), static_cast<float>(fps()));
        const int added = subs->count() - before;
        if (added <= 0) {
            return ToolResult::error(QStringLiteral("No cues were imported from '%1': the file may be empty, malformed, or every cue collides with an existing start. Validate it is SRT/WebVTT with '-->' timing lines, or import into an empty sequence.").arg(path));
        }
        out.insert(QStringLiteral("imported"), added);
        out.insert(QStringLiteral("count"), subs->count());
        out.insert(QStringLiteral("path"), path);
        return ToolResult::ok(out);
    }

    if (action == QLatin1String("style")) {
        const QString name = args.value(QStringLiteral("style_name")).toString(QStringLiteral("Default")).trimmed();
        if (name.isEmpty()) {
            return ToolResult::error(QStringLiteral("style_name must not be empty; omit it for \"Default\" or pass a name from subtitles action list styles."));
        }
        auto subs = ensureSubs(timeline, !dryRun);
        SubtitleStyle style;
        bool existed = false;
        if (subs) {
            const auto &styles = subs->getAllSubtitleStyles();
            const auto it = styles.find(name);
            if (it != styles.end()) {
                style = it->second;
                existed = true;
            }
        }
        const SubtitleStyle before = style;
        // Validate + apply fields, teaching ranges.
        if (args.contains(QStringLiteral("font_name"))) {
            const QString font = args.value(QStringLiteral("font_name")).toString().trimmed();
            if (font.isEmpty()) {
                return ToolResult::error(QStringLiteral("font_name must not be empty, e.g. \"Arial\" or \"DejaVu Sans\"."));
            }
            style.setFontName(font);
        }
        if (args.contains(QStringLiteral("font_size"))) {
            const double size = args.value(QStringLiteral("font_size")).toDouble();
            if (size < 4 || size > 200) {
                return ToolResult::error(QStringLiteral("font_size must be 4..200 (got %1); typical subtitle size is 40-70 at 1080p, default 60.").arg(size));
            }
            style.setFontSize(size);
        }
        const auto applyColor = [&args](const QString &field, const std::function<void(const QColor &)> &setter) -> ToolResult {
            if (!args.contains(field)) {
                return ToolResult::ok({});
            }
            const QString text = args.value(field).toString().trimmed();
            const QColor color(text);
            if (!color.isValid() || !text.startsWith(QLatin1Char('#'))) {
                return ToolResult::error(QStringLiteral("%1 must be a hex color like \"#FFFFFF\" (got '%2').").arg(field, text));
            }
            setter(color);
            return ToolResult::ok({});
        };
        ToolResult colorError = applyColor(QStringLiteral("primary_color"), [&style](const QColor &c) { style.setPrimaryColour(c); });
        if (colorError.isError) {
            return colorError;
        }
        colorError = applyColor(QStringLiteral("outline_color"), [&style](const QColor &c) { style.setOutlineColour(c); });
        if (colorError.isError) {
            return colorError;
        }
        colorError = applyColor(QStringLiteral("back_color"), [&style](const QColor &c) { style.setBackColour(c); });
        if (colorError.isError) {
            return colorError;
        }
        if (args.contains(QStringLiteral("bold"))) {
            style.setBold(args.value(QStringLiteral("bold")).toBool());
        }
        if (args.contains(QStringLiteral("italic"))) {
            style.setItalic(args.value(QStringLiteral("italic")).toBool());
        }
        if (args.contains(QStringLiteral("alignment"))) {
            const int alignment = args.value(QStringLiteral("alignment")).toInt();
            if (alignment < 1 || alignment > 9) {
                return ToolResult::error(QStringLiteral("alignment must be 1..9 (ASS numpad layout; got %1). 2 = bottom-center (default), 8 = top-center, 5 = center.").arg(alignment));
            }
            style.setAlignment(alignment);
        }
        if (args.contains(QStringLiteral("margin_v"))) {
            const int margin = args.value(QStringLiteral("margin_v")).toInt();
            if (margin < 0 || margin > 500) {
                return ToolResult::error(QStringLiteral("margin_v must be 0..500 px (got %1); default 40.").arg(margin));
            }
            style.setMarginV(margin);
        }
        if (args.contains(QStringLiteral("outline"))) {
            const double outline = args.value(QStringLiteral("outline")).toDouble();
            if (outline < 0 || outline > 20) {
                return ToolResult::error(QStringLiteral("outline must be 0..20 (got %1); default 1, 2-3 reads well on bright video.").arg(outline));
            }
            style.setOutline(outline);
        }
        out.insert(QStringLiteral("style"), styleJson(name, style));
        if (dryRun) {
            return ToolResult::ok(out);
        }
        subs->setSubtitleStyle(name, style);
        Fun undo = [subs, name, before, existed]() {
            if (existed) {
                subs->setSubtitleStyle(name, before);
            } else {
                subs->deleteSubtitleStyle(name);
            }
            return true;
        };
        Fun redo = [subs, name, style]() {
            subs->setSubtitleStyle(name, style);
            return true;
        };
        pCore->pushUndo(undo, redo, QStringLiteral("Subtitle style"));
        return ToolResult::ok(out);
    }

    return ToolResult::error(QStringLiteral("Unknown subtitles action '%1'. Use list, add, update, remove, import, export or style.").arg(action));
}

ToolResult subtitlesTool(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString().trimmed();
    if (action == QLatin1String("from_transcription")) {
        return ToolResult::error(QStringLiteral("from_transcription is not available yet: speech-to-text subtitle generation is a Phase 6 job in PLAN.md. For now import an SRT/WebVTT (action import) or add cues manually (action add)."));
    }
    if (action == QLatin1String("list")) {
        return listAction(args);
    }
    if (action == QLatin1String("export")) {
        return exportAction(args);
    }
    return runMutation(QStringLiteral("subtitles_") + action, args, [args, action](bool dryRun) { return mutation(args, action, dryRun); });
}

} // namespace

void registerSubtitlesWriteTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp({QStringLiteral("list"), QStringLiteral("add"), QStringLiteral("update"), QStringLiteral("remove"), QStringLiteral("import"),
                                QStringLiteral("export"), QStringLiteral("style"), QStringLiteral("from_transcription")},
                               QStringLiteral("list: cues + styles (paginated). add: start_frame/end_frame/text. update/remove: subtitle_id. import/export: path (.srt/.vtt). "
                                              "style: style_name + style fields. from_transcription: Phase 6, errors clearly.")));
    properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
    properties.insert(QStringLiteral("subtitle_id"), prop(QStringLiteral("string"), QStringLiteral("subtitle:<id> from list/add. Required for update/remove.")));
    properties.insert(QStringLiteral("start_frame"), intProp(QStringLiteral("Cue start in frames (>= 0) for add/update."), 0, 100000000));
    properties.insert(QStringLiteral("end_frame"), intProp(QStringLiteral("Cue end in frames (> start_frame) for add/update."), 0, 100000000));
    properties.insert(QStringLiteral("text"), prop(QStringLiteral("string"), QStringLiteral("Cue text for add/update; \\n for a second line.")));
    properties.insert(QStringLiteral("layer"), intProp(QStringLiteral("Subtitle layer 0..16 (0 = main) for add/update."), 0, 16));
    properties.insert(QStringLiteral("path"), prop(QStringLiteral("string"), QStringLiteral("File path for import (.srt/.vtt/.ass/.sbv) or export (.srt/.vtt), inside allowed roots.")));
    properties.insert(QStringLiteral("format"), enumProp({QStringLiteral("srt"), QStringLiteral("vtt")}, QStringLiteral("Export format; omit to infer from path extension.")));
    properties.insert(QStringLiteral("overwrite"), prop(QStringLiteral("boolean"), QStringLiteral("Export: replace existing file (default false).")));
    properties.insert(QStringLiteral("offset_frames"), intProp(QStringLiteral("Import: shift all cues by this many frames (may be negative)."), -1000000, 1000000));
    properties.insert(QStringLiteral("style_name"), prop(QStringLiteral("string"), QStringLiteral("Style name for add/update/style (default \"Default\").")));
    properties.insert(QStringLiteral("font_name"), prop(QStringLiteral("string"), QStringLiteral("Style: font family, e.g. \"Arial\".")));
    QJsonObject fontSize = prop(QStringLiteral("number"), QStringLiteral("Style: font size 4..200 (default 60, typical 40-70 at 1080p)."));
    fontSize.insert(QStringLiteral("minimum"), 4);
    fontSize.insert(QStringLiteral("maximum"), 200);
    properties.insert(QStringLiteral("font_size"), fontSize);
    properties.insert(QStringLiteral("primary_color"), prop(QStringLiteral("string"), QStringLiteral("Style: text color hex, e.g. \"#FFFFFF\".")));
    properties.insert(QStringLiteral("outline_color"), prop(QStringLiteral("string"), QStringLiteral("Style: outline color hex, e.g. \"#000000\".")));
    properties.insert(QStringLiteral("back_color"), prop(QStringLiteral("string"), QStringLiteral("Style: background/shadow color hex.")));
    properties.insert(QStringLiteral("bold"), prop(QStringLiteral("boolean"), QStringLiteral("Style: bold text.")));
    properties.insert(QStringLiteral("italic"), prop(QStringLiteral("boolean"), QStringLiteral("Style: italic text.")));
    properties.insert(QStringLiteral("alignment"), intProp(QStringLiteral("Style: ASS alignment 1..9 (2 bottom-center default, 8 top-center, 5 center)."), 1, 9));
    properties.insert(QStringLiteral("margin_v"), intProp(QStringLiteral("Style: vertical margin px 0..500 (default 40)."), 0, 500));
    QJsonObject outline = prop(QStringLiteral("number"), QStringLiteral("Style: outline width 0..20 (default 1)."));
    outline.insert(QStringLiteral("minimum"), 0);
    outline.insert(QStringLiteral("maximum"), 20);
    properties.insert(QStringLiteral("outline"), outline);
    properties.insert(QStringLiteral("limit"), intProp(QStringLiteral("List page size 1..5000 (default 500)."), 1, 5000));
    properties.insert(QStringLiteral("cursor"), prop(QStringLiteral("string"), QStringLiteral("next_cursor from previous list response.")));

    ToolDef def;
    def.name = QStringLiteral("subtitles");
    def.title = QStringLiteral("Subtitles");
    def.description = QStringLiteral("List/import/export SRT+WebVTT subtitles, add/update/remove cues by frame, and edit basic style (font, size, colors, alignment). "
                                     "Mutations are one undo step; dry_run previews; remove needs confirm_token from a first call.");
    def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), true);
    def.handler = [](const QJsonObject &args) { return subtitlesTool(args); };
    registry.addTool(def);
}

} // namespace Mcp
