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
#include <QTemporaryFile>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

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
        if (uuid.isNull()) {
            const QList<QUuid> all = out.doc->getTimelinesUuids();
            if (!all.isEmpty()) {
                uuid = all.first();
            }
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

int framesOf(const GenTime &time, double fpsValue)
{
    return time.frames(fpsValue);
}

int framesOf(const GenTime &time)
{
    return framesOf(time, fps());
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

// knownLayer/knownStart let list pass values it already computed for
// sorting instead of paying two more model lookups per cue.
QJsonObject cueJson(const std::shared_ptr<SubtitleModel> &subs, int id, int knownLayer = -1, int knownStart = -1)
{
    const int layer = knownLayer >= 0 ? knownLayer : subs->getLayerForId(id);
    const int start = knownStart >= 0 ? knownStart : framesOf(subs->getStartPosForId(id));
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

// Append "HH:MM:SS,mmm" (or .mmm for VTT) without QString::arg
// allocations (a16). qint64 total kept: frame up to the schema maximum
// (100M) at low fps is >24 days, overflowing an int millisecond total.
void appendTimestamp(QString &out, int frame, bool vtt, double fpsValue)
{
    const qint64 totalMs = frame <= 0 ? 0 : std::llround(frame / fpsValue * 1000.0);
    char buf[32];
    const int len = std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld%c%03lld",
                                  static_cast<long long>(totalMs / 3600000),
                                  static_cast<long long>((totalMs / 60000) % 60),
                                  static_cast<long long>((totalMs / 1000) % 60), vtt ? '.' : ',',
                                  static_cast<long long>(totalMs % 1000));
    out.append(QLatin1String(buf, len));
}

constexpr int kMaxFrame = 100000000; // matches the input schema
constexpr int kMaxCueChars = 4000;   // same bound as ai_translate segments

/** Validate start/end/text shared by add/update. Teaches ranges. */
bool validateCue(int start, int end, const QString &text, ToolResult &error)
{
    if (start < 0 || start > kMaxFrame) {
        error = ToolResult::error(
            QStringLiteral("start_frame must be 0..%1 (got %2). Frames are integers at the project fps, e.g. start_frame 0.").arg(kMaxFrame).arg(start));
        return false;
    }
    if (end <= start || end > kMaxFrame) {
        error = ToolResult::error(
            QStringLiteral("end_frame (%1) must be greater than start_frame (%2) and at most %3; a cue needs at least 1 frame, typically 25-75 frames (1-3 s).")
                .arg(end)
                .arg(start)
                .arg(kMaxFrame));
        return false;
    }
    if (text.trimmed().isEmpty()) {
        error = ToolResult::error(QStringLiteral("text must not be empty. Pass the cue text, e.g. \"Hello world\" (use \\n for a second line)."));
        return false;
    }
    for (const QChar ch : text) {
        if (ch.category() == QChar::Other_Control && ch != QLatin1Char('\n') && ch != QLatin1Char('\t')) {
            error = ToolResult::error(QStringLiteral("text must not contain control characters (only line breaks). Remove them and retry."));
            return false;
        }
    }
    if (text.size() > kMaxCueChars) {
        error = ToolResult::error(
            QStringLiteral("text is %1 chars (max %2 per cue). Split it into shorter cues.").arg(text.size()).arg(kMaxCueChars));
        return false;
    }
    return true;
}

/**
 * Style/font names are written verbatim into the ASS file
 * ("Style: name,font,..." and "Dialogue: ...,style,..."), so a comma
 * shifts every following field and a newline injects whole extra
 * style/dialogue lines into the burn-in file. Reject both.
 */
bool validateAssName(const QString &field, const QString &name, ToolResult &error)
{
    if (name.trimmed().isEmpty() || name.contains(QLatin1Char(',')) || name.contains(QLatin1Char('%')) || name.contains(QLatin1Char('\n')) || name.contains(QLatin1Char('\r'))) {
        error = ToolResult::error(
            QStringLiteral("%1 must be a non-empty name without commas, % or line breaks (got '%2'), e.g. \"Default\" or \"Arial\".").arg(field, name));
        return false;
    }
    return true;
}

/** Strict integer argument: JSON 1.9 or "12" must not silently truncate. */
bool intArg(const QJsonObject &args, const QString &field, int fallback, int &value, ToolResult &error)
{
    if (!args.contains(field)) {
        value = fallback;
        return true;
    }
    const QJsonValue raw = args.value(field);
    const double number = raw.toDouble();
    if (!raw.isDouble() || !std::isfinite(number) || std::floor(number) != number || number < -2147483648.0 || number > 2147483647.0) {
        error = ToolResult::error(QStringLiteral("%1 must be an integer (got %2).").arg(field, raw.toVariant().toString()));
        return false;
    }
    value = static_cast<int>(number);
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
        // The model map is already ordered by (layer, start) -- the
        // exact listing order -- so a page is a map walk plus id
        // resolution for the window only (a16 subtitleWindow, already
        // in the model; the rejected hunk was its first caller).
        const double fpsValue = fps();
        const int limit = qBound(1, args.value(QStringLiteral("limit")).toInt(500), 5000);
        const int count = subs->count();
        // Clamp before adding: a cursor near INT_MAX must not overflow.
        const int offset = qBound(0, args.value(QStringLiteral("cursor")).toString().toInt(), count);
        for (const auto &ref : subs->subtitleWindow(offset, limit)) {
            const int start = framesOf(ref.start, fpsValue);
            const int end = framesOf(ref.event->endTime(), fpsValue);
            QJsonObject cue;
            cue.insert(QStringLiteral("id"), cueId(ref.id));
            cue.insert(QStringLiteral("layer"), ref.layer);
            cue.insert(QStringLiteral("start_frame"), start);
            cue.insert(QStringLiteral("end_frame"), end);
            cue.insert(QStringLiteral("duration_frames"), end - start);
            cue.insert(QStringLiteral("text"), ref.event->text());
            cue.insert(QStringLiteral("style_name"), ref.event->styleName());
            cues.append(cue);
        }
        if (offset + cues.size() < count) {
            out.insert(QStringLiteral("next_cursor"), QString::number(offset + cues.size()));
        }
        out.insert(QStringLiteral("count"), count);
        // Styles ride along on every page; cap them so a pathological
        // ASS import (thousands of styles) cannot bloat every listing.
        constexpr int kMaxStylesListed = 500;
        const auto &allStyles = subs->getAllSubtitleStyles();
        for (const auto &pair : allStyles) {
            if (styles.size() >= kMaxStylesListed) {
                break;
            }
            styles.append(styleJson(pair.first, pair.second));
        }
        out.insert(QStringLiteral("styles_count"), static_cast<int>(allStyles.size()));
        out.insert(QStringLiteral("styles_truncated"), static_cast<int>(allStyles.size()) > styles.size());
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

ToolResult exportAction(const QJsonObject &args, bool dryRun)
{
    // Routed through runMutation by subtitlesTool: permission gate
    // (read-only refusal, allowed roots, confirm_token when overwriting
    // an existing file), audit log and revision stamp. The old direct
    // path checked read-only by hand and overwrote files with no
    // confirmation at all.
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
    // sec-a3: an explicit format used to let the path be anything
    // (~/.bashrc, an autostart .desktop, a .py in the user scripts
    // folder) with cue text as content. The extension must match.
    if (!path.endsWith(QLatin1Char('.') + format, Qt::CaseInsensitive)) {
        return ToolResult::error(QStringLiteral("Export path must end in .%1: %2. Pick a subtitle file name.").arg(format, path));
    }
    const QFileInfo destInfo(path);
    if (destInfo.exists() && !destInfo.isFile()) {
        return ToolResult::error(QStringLiteral("Path '%1' is not a regular file; export to a plain .%2 path.").arg(path, format));
    }
    if (!destInfo.absoluteDir().exists()) {
        return ToolResult::error(QStringLiteral("Destination folder does not exist: %1. Create it first or pick another path.").arg(destInfo.absoluteDir().absolutePath()));
    }
    if (QFileInfo(path).isSymLink()) {
        return ToolResult::error(QStringLiteral("Refusing to export over the symbolic link %1 (target %2). Pass the real target path or remove the link.")
                                     .arg(path, QFileInfo(path).symLinkTarget()));
    }
    if (!pathAllowed(path, true)) {
        return ToolResult::error(QStringLiteral("Path '%1' is outside the allowed write roots. Export under the project/home directory or extend MCPLIVE_MCP_ROOTS.").arg(path));
    }
    // dryRun comes from runMutation (parsed/validated there); do not
    // re-read args here -- redeclaring the parameter name in the
    // outermost block is ill-formed, and it could disagree with the gate.
    const auto subs = ensureSubs(timeline, false);
    int count = 0;
    if (subs) {
        for (const auto &item : subs->subtitleList()) {
            if (item.second.isDialogue()) {
                ++count;
            }
        }
    }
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
    // Write a temp sibling and commit atomically (commitTempFile):
    // opening dest directly followed symlinks and truncated a file
    // created after the exists() check above.
    QTemporaryFile file(destInfo.absoluteDir().filePath(QStringLiteral(".mcplive-subs-XXXXXX")));
    file.setAutoRemove(false);
    if (!file.open()) {
        return ToolResult::error(QStringLiteral("Cannot write '%1': %2. Check the directory exists and is writable.").arg(path, file.errorString()));
    }
    const bool vtt = format == QLatin1String("vtt");
    // Build in one reserved buffer and write once (a16); chronological
    // order, dialogue-only and text sanitising kept from the integrated
    // version, as is the atomic temp-file commit below.
    QString content;
    content.reserve(qMin<qsizetype>(qsizetype(count) * 64, qsizetype(64) * 1024 * 1024));
    if (vtt) {
        content += QStringLiteral("WEBVTT\n\n");
    }
    int index = 1;
    if (subs) {
        // Sort pointers into the ordered map instead of copying every
        // event: chronological order (layer as tiebreak), since
        // SRT/VTT players and re-import expect cues in time order.
        std::vector<const std::pair<const std::pair<int, GenTime>, SubtitleEvent> *> all;
        all.reserve(subs->subtitleList().size());
        for (const auto &item : subs->subtitleList()) {
            if (item.second.isDialogue()) {
                all.push_back(&item);
            }
        }
        std::sort(all.begin(), all.end(), [](const auto *a, const auto *b) {
            if (a->first.second != b->first.second) {
                return a->first.second < b->first.second;
            }
            return a->first.first < b->first.first;
        });
        const double fpsValue = fps();
        for (const auto *item : all) {
            const int start = framesOf(item->first.second, fpsValue);
            const int end = framesOf(item->second.endTime(), fpsValue);
            if (!vtt) {
                content += QString::number(index++);
                content += QLatin1Char('\n');
            }
            appendTimestamp(content, start, vtt, fpsValue);
            content += QStringLiteral(" --> ");
            appendTimestamp(content, end, vtt, fpsValue);
            content += QLatin1Char('\n');
            QString text = item->second.text();
            if (text.contains(QLatin1String("\\N"))) {
                text.replace(QStringLiteral("\\N"), QStringLiteral("\n"));
            }
            text = text.trimmed();
            // A blank line would split the cue on re-import; a literal
            // "-->" is invalid inside a WebVTT cue payload.
            text.replace(QRegularExpression(QStringLiteral("\n[ \t]*\n+")), QStringLiteral("\n"));
            if (vtt) {
                text.replace(QLatin1String("-->"), QLatin1String("--&gt;"));
            }
            content += text;
            content += QStringLiteral("\n\n");
        }
    }
    const QByteArray bytes = content.toUtf8();
    if (file.write(bytes) != bytes.size()) {
        return ToolResult::error(QStringLiteral("Could not write '%1': %2. Check free disk space and retry.").arg(path, file.errorString()));
    }
    file.close();
    QString commitError;
    if (!commitTempFile(file.fileName(), destInfo.absoluteFilePath(),
                        args.value(QStringLiteral("overwrite")).toBool(false), commitError)) {
        return ToolResult::error(commitError);
    }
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
        int start = -1;
        int end = -1;
        int layer = 0;
        ToolResult error;
        if (!intArg(args, QStringLiteral("start_frame"), -1, start, error) || !intArg(args, QStringLiteral("end_frame"), -1, end, error)
            || !intArg(args, QStringLiteral("layer"), 0, layer, error)) {
            return error;
        }
        const QString text = args.value(QStringLiteral("text")).toString();
        const QString styleName = args.value(QStringLiteral("style_name")).toString(QStringLiteral("Default")).trimmed();
        if (!validateCue(start, end, text, error) || !validateAssName(QStringLiteral("style_name"), styleName, error)) {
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
        const int oldMaxLayer = subs->getMaxLayer();
        if (layer > oldMaxLayer) {
            subs->setMaxLayer(layer);
        }
        const auto before = subs->getAllSubIds();
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        const SubtitleEvent event(true, timeOf(end), styleName, QString(), 0, 0, 0, QString(), text);
        if (!subs->addSubtitle({layer, timeOf(start)}, event, undo, redo)) {
            if (subs->getMaxLayer() != oldMaxLayer) {
                subs->setMaxLayer(oldMaxLayer); // failed add leaves no trace
            }
            return ToolResult::error(QStringLiteral("Could not add cue at frame %1 layer %2: another cue already starts there, or the track is locked. Re-list with subtitles action list and pick a free start_frame/layer.").arg(start).arg(layer));
        }
        pCore->pushUndo(undo, redo, QStringLiteral("Add subtitle"));
        int newId = -1;
        for (int id : subs->getAllSubIds()) {
            if (before.count(id) == 0) {
                newId = id;
                break; // one cue was added; no need to scan the rest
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
        const GenTime oldPos = subs->getStartPosForId(id);
        const int oldStart = framesOf(oldPos);
        const SubtitleEvent oldEvent = subs->getSubtitle(oldLayer, oldPos);
        if (dryRun && action == QLatin1String("remove")) {
            out.insert(QStringLiteral("subtitle"), cueJson(subs, id));
            out.insert(QStringLiteral("would_remove"), true);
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
        // Validation runs before the dry_run return so a preview cannot
        // succeed for values the real call would reject.
        int newStart = oldStart;
        int newEnd = framesOf(oldEvent.endTime());
        int newLayer = oldLayer;
        if (!intArg(args, QStringLiteral("start_frame"), oldStart, newStart, error)
            || !intArg(args, QStringLiteral("end_frame"), newEnd, newEnd, error)
            || !intArg(args, QStringLiteral("layer"), oldLayer, newLayer, error)) {
            return error;
        }
        const QString newText = args.contains(QStringLiteral("text")) ? args.value(QStringLiteral("text")).toString() : oldEvent.text();
        const QString newStyle = args.contains(QStringLiteral("style_name")) ? args.value(QStringLiteral("style_name")).toString().trimmed()
                                                                              : oldEvent.styleName();
        if (!validateCue(newStart, newEnd, newText, error) || !validateAssName(QStringLiteral("style_name"), newStyle, error)) {
            return error;
        }
        if (newLayer < 0 || newLayer > 16) {
            return ToolResult::error(QStringLiteral("layer must be 0..16 (got %1).").arg(newLayer));
        }
        if (dryRun) {
            out.insert(QStringLiteral("subtitle"), cueJson(subs, id));
            out.insert(QStringLiteral("would_update"),
                       QJsonObject{{QStringLiteral("start_frame"), newStart},
                                   {QStringLiteral("end_frame"), newEnd},
                                   {QStringLiteral("layer"), newLayer},
                                   {QStringLiteral("text"), newText},
                                   {QStringLiteral("style_name"), newStyle}});
            return ToolResult::ok(out);
        }
        SubtitleEvent newEvent = oldEvent;
        newEvent.setEndTime(timeOf(newEnd));
        newEvent.setText(newText);
        newEvent.setStyleName(newStyle);
        const int oldMaxLayer = subs->getMaxLayer();
        if (newLayer > oldMaxLayer) {
            subs->setMaxLayer(newLayer);
        }
        if (!subs->removeSubtitle(id) || !subs->addSubtitle(id, {newLayer, timeOf(newStart)}, newEvent)) {
            // Restore the original cue and layer count; nothing was
            // pushed to undo yet, so runMutation rollback cannot do it.
            if (!subs->hasSubtitle(id)) {
                subs->addSubtitle(id, {oldLayer, timeOf(oldStart)}, oldEvent);
            }
            if (subs->getMaxLayer() != oldMaxLayer) {
                subs->setMaxLayer(oldMaxLayer);
            }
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
            if (file.open(QIODevice::ReadOnly)) {
                // Count on raw bytes: decoding the whole file to UTF-16
                // (plus a regex compile+scan for .ass) just to estimate a
                // cue count doubled the file in memory for a dry run.
                const QByteArray content = file.readAll();
                if (lower.endsWith(QLatin1String(".sbv"))) {
                    // SBV timing lines are "0:02:30.000,0:04:46.000"
                    // (no "-->", no "Dialogue:"), so the generic count
                    // below estimated 0 cues for every SBV file.
                    static const QRegularExpression sbvTiming(
                        QStringLiteral(R"(^\d+:\d{2}:\d{2}[.,]\d+\s*,\s*\d+:\d{2}:\d{2}[.,]\d+\s*$)"),
                        QRegularExpression::MultilineOption);
                    const QString text = QString::fromLatin1(content);
                    cues = static_cast<int>(text.count(sbvTiming));
                } else {
                    cues = static_cast<int>(content.count("-->"));
                    if (cues == 0) {
                        cues = static_cast<int>(content.count("\nDialogue:")) + (content.startsWith("Dialogue:") ? 1 : 0);
                    }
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
        bool encodingConfident = false;
        const QByteArray encoding = SubtitleModel::guessFileEncoding(path, &encodingConfident);
        subs->importSubtitle(path, offset, true, static_cast<float>(fps()), static_cast<float>(fps()), encoding.isEmpty() ? QByteArray("UTF-8") : encoding);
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
        ToolResult nameError;
        if (!validateAssName(QStringLiteral("style_name"), name, nameError)) {
            return nameError;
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
            if (font.isEmpty() || font.size() > 100 || font.contains(QLatin1Char(',')) || font.contains(QLatin1Char('\n')) || font.contains(QLatin1Char('\r'))) {
                return ToolResult::error(
                    QStringLiteral("font_name must be a font family name of 1-100 characters without commas or line breaks, e.g. \"Arial\" or \"DejaVu Sans\"."));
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
            static const QRegularExpression hexColor(QStringLiteral("^#[0-9A-Fa-f]{6}$"));
            const QColor color(text);
            if (!color.isValid() || !hexColor.match(text).hasMatch()) {
                // #RGB / #RRGGBBAA were accepted before and their alpha /
                // shorthand silently changed meaning in style output.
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
            if (!args.value(QStringLiteral("bold")).isBool()) {
                return ToolResult::error(QStringLiteral("bold must be true or false."));
            }
            style.setBold(args.value(QStringLiteral("bold")).toBool());
        }
        if (args.contains(QStringLiteral("italic"))) {
            if (!args.value(QStringLiteral("italic")).isBool()) {
                return ToolResult::error(QStringLiteral("italic must be true or false."));
            }
            style.setItalic(args.value(QStringLiteral("italic")).toBool());
        }
        if (args.contains(QStringLiteral("alignment"))) {
            int parsed = 0;
            ToolResult intError;
            if (!intArg(args, QStringLiteral("alignment"), 0, parsed, intError)) {
                return intError;
            }
            const int alignment = parsed;
            if (alignment < 1 || alignment > 9) {
                return ToolResult::error(QStringLiteral("alignment must be 1..9 (ASS numpad layout; got %1). 2 = bottom-center (default), 8 = top-center, 5 = center.").arg(alignment));
            }
            style.setAlignment(alignment);
        }
        if (args.contains(QStringLiteral("margin_v"))) {
            int parsed = 0;
            ToolResult intError;
            if (!intArg(args, QStringLiteral("margin_v"), 0, parsed, intError)) {
                return intError;
            }
            const int margin = parsed;
            if (margin < 0 || margin > 500) {
                return ToolResult::error(QStringLiteral("margin_v must be 0..500 px (got %1); default 40.").arg(margin));
            }
            style.setMarginV(margin);
        }
        if (args.contains(QStringLiteral("outline"))) {
            if (!args.value(QStringLiteral("outline")).isDouble()) {
                return ToolResult::error(QStringLiteral("outline must be a number 0..20, e.g. 2."));
            }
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
        return runMutation(QStringLiteral("subtitles_export"), args, [args](bool dryRun) { return exportAction(args, dryRun); });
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
                               QStringLiteral("list: cues (paginated) + styles (capped at 500, see styles_count/styles_truncated). add: start_frame/end_frame/text; a cue already "
                                              "starting at the same layer+start_frame is rejected. update/remove: subtitle_id (remove needs confirm_token). import: path "
                                              "(.srt/.vtt/.ass/.sbv). export: path (.srt/.vtt, chronological; overwriting needs overwrite:true + confirm_token). "
                                              "style: style_name + style fields. from_transcription: Phase 6, errors clearly.")));
    properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
    properties.insert(QStringLiteral("subtitle_id"), prop(QStringLiteral("string"), QStringLiteral("subtitle:<id> from list/add. Required for update/remove.")));
    properties.insert(QStringLiteral("start_frame"), intProp(QStringLiteral("Cue start in frames (>= 0) for add/update."), 0, 100000000));
    properties.insert(QStringLiteral("end_frame"), intProp(QStringLiteral("Cue end in frames (> start_frame) for add/update."), 0, 100000000));
    QJsonObject textProp = prop(QStringLiteral("string"),
                                QStringLiteral("Cue text for add/update: non-empty, up to 4000 characters, no control characters; \\n for a second line (blank lines are collapsed on export)."));
    textProp.insert(QStringLiteral("maxLength"), 4000);
    properties.insert(QStringLiteral("text"), textProp);
    properties.insert(QStringLiteral("layer"), intProp(QStringLiteral("Subtitle layer 0..16 (0 = main) for add/update."), 0, 16));
    properties.insert(QStringLiteral("path"), prop(QStringLiteral("string"), QStringLiteral("File path for import (.srt/.vtt/.ass/.sbv, extension case-insensitive) or export (.srt/.vtt only), inside allowed roots.")));
    properties.insert(QStringLiteral("format"), enumProp({QStringLiteral("srt"), QStringLiteral("vtt")}, QStringLiteral("Export format; omit to infer from path extension.")));
    properties.insert(QStringLiteral("overwrite"),
                      prop(QStringLiteral("boolean"),
                           QStringLiteral("Export: must be true to replace an existing file (default false = error if it exists); replacing also needs confirm_token from a first call. dry_run reports would_overwrite without consuming a token.")));
    properties.insert(QStringLiteral("offset_frames"),
                      intProp(QStringLiteral("Import: shift all cues by this many frames, -1000000..1000000 (may be negative)."), -1000000, 1000000));
    QJsonObject styleName = prop(QStringLiteral("string"),
                                 QStringLiteral("Style name for add/update/style (default \"Default\"): non-empty, no commas, % or line breaks (written verbatim into the ASS file)."));
    styleName.insert(QStringLiteral("pattern"), QStringLiteral("^[^,%\\r\\n]+$"));
    properties.insert(QStringLiteral("style_name"), styleName);
    QJsonObject fontName = prop(QStringLiteral("string"),
                                QStringLiteral("Style: font family, e.g. \"Arial\": 1-100 characters, no commas or line breaks."));
    fontName.insert(QStringLiteral("pattern"), QStringLiteral("^[^,\\r\\n]+$"));
    fontName.insert(QStringLiteral("maxLength"), 100);
    properties.insert(QStringLiteral("font_name"), fontName);
    QJsonObject fontSize = prop(QStringLiteral("number"), QStringLiteral("Style: font size 4..200 (default 60, typical 40-70 at 1080p)."));
    fontSize.insert(QStringLiteral("minimum"), 4);
    fontSize.insert(QStringLiteral("maximum"), 200);
    properties.insert(QStringLiteral("font_size"), fontSize);
    const auto colorProp = [](const QString &description) {
        QJsonObject color = prop(QStringLiteral("string"), description);
        color.insert(QStringLiteral("pattern"), QStringLiteral("^#[0-9A-Fa-f]{6}$"));
        return color;
    };
    properties.insert(QStringLiteral("primary_color"),
                      colorProp(QStringLiteral("Style: text color, exactly \"#RRGGBB\" (no #RGB shorthand, no alpha), e.g. \"#FFFFFF\".")));
    properties.insert(QStringLiteral("outline_color"),
                      colorProp(QStringLiteral("Style: outline color, exactly \"#RRGGBB\" (no #RGB shorthand, no alpha), e.g. \"#000000\".")));
    properties.insert(QStringLiteral("back_color"),
                      colorProp(QStringLiteral("Style: background/shadow color, exactly \"#RRGGBB\" (no #RGB shorthand, no alpha).")));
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
    def.description = QStringLiteral("List subtitles, import SRT/WebVTT/ASS/SBV, export SRT/WebVTT (chronological, escaped), add/update/remove cues by frame, and edit "
                                     "basic style (font, size, #RRGGBB colors, alignment). Mutations are one undo step; dry_run validates and previews without "
                                     "applying or consuming a confirm_token; remove and export-overwrite need confirm_token from a first call.");
    def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), true);
    def.handler = [](const QJsonObject &args) {
        // export writes a file outside runMutation, so it needs the
        // central gate itself (allowed roots, overwrite confirmation,
        // audit); other actions are gated by runMutation.
        if (args.value(QStringLiteral("action")).toString() == QLatin1String("export")) {
            ToolResult error;
            if (!checkPermission(QStringLiteral("subtitles"), args, error)) { auditLog(QStringLiteral("subtitles"), args, false); return error; }
            ToolResult result = subtitlesTool(args);
            auditLog(QStringLiteral("subtitles"), args, !result.isError);
            return result;
        }
        return subtitlesTool(args);
    };
    registry.addTool(def);
}

} // namespace Mcp
