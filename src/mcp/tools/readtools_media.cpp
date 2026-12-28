/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "readtools_media.h"

#include "core.h"
#include "definitions.h"
#include "doc/docundostack.hpp"
#include "effects/effectsrepository.hpp"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "renderpresets/renderpresetmodel.hpp"
#include "renderpresets/renderpresetrepository.hpp"

#include <QFileInfo>
#include <QJsonArray>
#include <QMap>
#include <QPair>
#include <QVector>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <mlt++/MltProducer.h>

#include <algorithm>
#include <memory>
#include <utility>

namespace Mcp
{

namespace
{

constexpr int kDefaultLimit = 50;
constexpr int kMaxLimit = 200;

QJsonObject readOnlyAnnotations()
{
    return QJsonObject{{QStringLiteral("readOnlyHint"), true},
                       {QStringLiteral("destructiveHint"), false},
                       {QStringLiteral("idempotentHint"), true},
                       {QStringLiteral("openWorldHint"), false}};
}

QJsonObject objectSchema(const QJsonObject &properties, const QJsonArray &required = {})
{
    QJsonObject schema{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
    if (!required.isEmpty()) {
        schema.insert(QStringLiteral("required"), required);
    }
    return schema;
}

QJsonObject stringProp(const QString &description)
{
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), description}};
}

QJsonObject enumProp(const QStringList &values, const QString &description)
{
    QJsonArray vals;
    for (const QString &v : values) {
        vals.append(v);
    }
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("enum"), vals},
                       {QStringLiteral("description"), description}};
}

QJsonObject limitProp()
{
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                       {QStringLiteral("minimum"), 1},
                       {QStringLiteral("maximum"), kMaxLimit},
                       {QStringLiteral("description"), QStringLiteral("Maximum items to return (default 50).")}};
}

QJsonObject cursorProp()
{
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("description"),
                        QStringLiteral("Opaque pagination cursor from a previous response's nextCursor; omit for the first page.")}};
}

int limitFrom(const QJsonObject &args)
{
    const int limit = args.value(QStringLiteral("limit")).toInt(kDefaultLimit);
    return std::clamp(limit, 1, kMaxLimit);
}

// Cursors are opaque to clients; internally they are the decimal offset
// into the (stable, sorted) result list. Returns -1 on a malformed cursor.
int offsetFrom(const QJsonObject &args)
{
    const QString cursor = args.value(QStringLiteral("cursor")).toString();
    if (cursor.isEmpty()) {
        return 0;
    }
    bool ok = false;
    const int offset = cursor.toInt(&ok);
    if (!ok || offset < 0) {
        return -1;
    }
    return offset;
}

ToolResult badCursor()
{
    return ToolResult::error(QStringLiteral("Invalid cursor: pass the nextCursor value from the previous response verbatim, "
                                            "or omit cursor for the first page."));
}

// Slice [offset, offset+limit) out of `all`, appending pagination fields.
QJsonObject paginate(const QJsonArray &all, int offset, int limit, const QString &itemsKey)
{
    QJsonArray page;
    const int total = int(all.size());
    const int end = std::min(total, offset + limit);
    for (int i = offset; i < end; ++i) {
        page.append(all.at(i));
    }
    QJsonObject out{{itemsKey, page}, {QStringLiteral("total"), total}, {QStringLiteral("offset"), offset}};
    if (end < total) {
        out.insert(QStringLiteral("nextCursor"), QString::number(end));
    }
    return out;
}

QString assetTypeName(AssetListType::AssetType type)
{
    switch (type) {
    case AssetListType::Preferred:
        return QStringLiteral("preferred");
    case AssetListType::Video:
        return QStringLiteral("video");
    case AssetListType::Audio:
        return QStringLiteral("audio");
    case AssetListType::Custom:
        return QStringLiteral("custom");
    case AssetListType::CustomAudio:
        return QStringLiteral("custom_audio");
    case AssetListType::Template:
        return QStringLiteral("template");
    case AssetListType::TemplateAudio:
        return QStringLiteral("template_audio");
    case AssetListType::TemplateCustom:
        return QStringLiteral("template_custom");
    case AssetListType::TemplateCustomAudio:
        return QStringLiteral("template_custom_audio");
    case AssetListType::Favorites:
        return QStringLiteral("favorites");
    case AssetListType::AudioComposition:
        return QStringLiteral("audio_composition");
    case AssetListType::VideoShortComposition:
        return QStringLiteral("video_short_composition");
    case AssetListType::VideoComposition:
        return QStringLiteral("video_composition");
    case AssetListType::AudioTransition:
        return QStringLiteral("audio_transition");
    case AssetListType::VideoTransition:
        return QStringLiteral("video_transition");
    case AssetListType::LumaTransition:
        return QStringLiteral("luma_transition");
    case AssetListType::Text:
        return QStringLiteral("text");
    case AssetListType::Hidden:
        return QStringLiteral("hidden");
    }
    return QStringLiteral("unknown");
}

bool isAudioType(AssetListType::AssetType type)
{
    switch (type) {
    case AssetListType::Audio:
    case AssetListType::CustomAudio:
    case AssetListType::TemplateAudio:
    case AssetListType::TemplateCustomAudio:
    case AssetListType::AudioComposition:
    case AssetListType::AudioTransition:
        return true;
    default:
        return false;
    }
}

// ---------------------------------------------------------------- media_probe

ToolResult mediaProbe(const QJsonObject &args)
{
    const QString path = args.value(QStringLiteral("path")).toString();
    if (path.isEmpty()) {
        return ToolResult::error(QStringLiteral("media_probe needs a non-empty \"path\" to a media file on disk."));
    }
    const QFileInfo info(path);
    if (!info.exists()) {
        return ToolResult::error(QStringLiteral("File does not exist: %1. Pass an absolute path to an existing media file.").arg(path));
    }
    if (!info.isFile()) {
        return ToolResult::error(QStringLiteral("Not a regular file: %1. media_probe only reads media files, not directories or devices.").arg(path));
    }
    if (!info.isReadable()) {
        return ToolResult::error(QStringLiteral("File is not readable: %1. Check its permissions.").arg(path));
    }
    if (!pCore) {
        return ToolResult::error(QStringLiteral("Editor core is not initialized yet; retry once the project has finished loading."));
    }

    // Same probe path the bin uses when loading a clip (jobs/cliploadtask.cpp):
    // build a throwaway MLT producer for the file, probe() it when the
    // avformat service picked it up, then read the meta.media.* properties
    // MLT/FFmpeg filled in. The producer is local and discarded; nothing in
    // the project is touched.
    const QString canonical = info.canonicalFilePath();
    const QString probePath = canonical.isEmpty() ? info.absoluteFilePath() : canonical;
    std::unique_ptr<Mlt::Producer> producer(new Mlt::Producer(pCore->getProjectProfile(), nullptr, probePath.toUtf8().constData()));
    if (!producer->is_valid()) {
        return ToolResult::error(
            QStringLiteral("MLT could not open %1 as media. Check that the file is a supported audio/video/image file and is not corrupted.").arg(path));
    }
    const QString service = QString::fromUtf8(producer->get("mlt_service"));
    if (service.startsWith(QLatin1String("avformat"))) {
        producer->probe();
    }

    const int videoIndex = producer->get_int("video_index");
    const int audioIndex = producer->get_int("audio_index");
    const int width = producer->get_int("meta.media.width");
    const int height = producer->get_int("meta.media.height");
    const int fpsNum = producer->get_int("meta.media.frame_rate_num");
    const int fpsDen = producer->get_int("meta.media.frame_rate_den");
    const std::pair<int, int> projectFps = pCore->getProjectFpsInfo();

    QJsonArray streams;
    const int streamCount = std::min(99, producer->get_int("meta.media.nb_streams"));
    for (int i = 0; i < streamCount; ++i) {
        const QString prefix = QStringLiteral("meta.media.%1.").arg(i);
        const auto prop = [&producer, &prefix](const char *suffix) {
            return QString::fromUtf8(producer->get((prefix + QLatin1String(suffix)).toLatin1().constData()));
        };
        const auto propInt = [&producer, &prefix](const char *suffix) {
            return producer->get_int((prefix + QLatin1String(suffix)).toLatin1().constData());
        };
        QJsonObject stream{{QStringLiteral("index"), i},
                           {QStringLiteral("type"), prop("stream.type")},
                           {QStringLiteral("codec"), prop("codec.name")}};
        if (stream.value(QStringLiteral("type")).toString() == QLatin1String("audio")) {
            stream.insert(QStringLiteral("channels"), propInt("codec.channels"));
            stream.insert(QStringLiteral("sampleRate"), propInt("codec.sample_rate"));
            stream.insert(QStringLiteral("sampleFormat"), prop("codec.sample_fmt"));
        }
        if (stream.value(QStringLiteral("type")).toString() == QLatin1String("video")) {
            stream.insert(QStringLiteral("pixelFormat"), prop("codec.pix_fmt"));
            const QString frameRate = prop("stream.frame_rate");
            if (!frameRate.isEmpty()) {
                stream.insert(QStringLiteral("frameRate"), frameRate);
            }
        }
        const int bitRate = propInt("codec.bit_rate");
        if (bitRate > 0) {
            stream.insert(QStringLiteral("bitRate"), bitRate);
        }
        streams.append(stream);
    }

    QJsonObject out{{QStringLiteral("path"), info.absoluteFilePath()},
                    {QStringLiteral("canonicalPath"), probePath},
                    {QStringLiteral("isSymlink"), info.isSymLink()},
                    {QStringLiteral("sizeBytes"), double(info.size())},
                    {QStringLiteral("mltService"), service},
                    {QStringLiteral("hasVideo"), videoIndex > -1},
                    {QStringLiteral("hasAudio"), audioIndex > -1},
                    {QStringLiteral("videoStreamIndex"), videoIndex},
                    {QStringLiteral("audioStreamIndex"), audioIndex},
                    // get_length() is expressed in frames of the project
                    // profile fps, which is reported alongside so the
                    // number is never ambiguous.
                    {QStringLiteral("durationFrames"), producer->get_length()},
                    {QStringLiteral("projectFps"),
                     QJsonObject{{QStringLiteral("num"), projectFps.first}, {QStringLiteral("den"), projectFps.second}}},
                    {QStringLiteral("seekable"), producer->get_int("seekable") != 0},
                    {QStringLiteral("variableFrameRate"), producer->get_int("meta.media.variable_frame_rate") != 0},
                    {QStringLiteral("streams"), streams}};
    if (info.isSymLink()) {
        // Local read of the user's own file: following the link is the
        // expected behavior, but report where it actually pointed.
        out.insert(QStringLiteral("symlinkTarget"), info.symLinkTarget());
    }
    if (width > 0 && height > 0) {
        out.insert(QStringLiteral("width"), width);
        out.insert(QStringLiteral("height"), height);
    }
    if (fpsNum > 0 && fpsDen > 0) {
        out.insert(QStringLiteral("fps"), QJsonObject{{QStringLiteral("num"), fpsNum}, {QStringLiteral("den"), fpsDen}});
    }
    return ToolResult::ok(out);
}

// ----------------------------------------------------------- effects_catalog

QJsonObject effectSummary(const QString &id)
{
    auto &repo = EffectsRepository::get();
    const AssetListType::AssetType type = repo->getType(id);
    return QJsonObject{{QStringLiteral("id"), id},
                       {QStringLiteral("name"), repo->getName(id)},
                       {QStringLiteral("category"), assetTypeName(type)},
                       {QStringLiteral("isAudio"), repo->isAudioEffect(id)},
                       {QStringLiteral("isText"), repo->isTextEffect(id)},
                       {QStringLiteral("isGroup"), repo->isGroup(id)}};
}

ToolResult effectsCatalog(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString(QStringLiteral("list"));
    auto &repo = EffectsRepository::get();
    if (!repo) {
        return ToolResult::error(QStringLiteral("Effects repository is not initialized yet; retry once the editor has finished loading."));
    }

    if (action == QLatin1String("get")) {
        const QString id = args.value(QStringLiteral("id")).toString();
        if (id.isEmpty()) {
            return ToolResult::error(QStringLiteral("effects_catalog action \"get\" needs an \"id\"; use action \"list\" to discover effect ids."));
        }
        if (!repo->exists(id)) {
            return ToolResult::error(
                QStringLiteral("No effect with id \"%1\" in the catalog. Use effects_catalog action \"list\" (optionally with \"query\") to find valid ids.")
                    .arg(id));
        }
        QJsonObject out = effectSummary(id);
        out.insert(QStringLiteral("description"), repo->getDescription(id));
        out.insert(QStringLiteral("version"), repo->getVersion(id));
        bool isPreferred = false;
        bool isIncluded = false;
        bool supportsTenBit = false;
        repo->getAttributes(id, &isPreferred, &isIncluded, &supportsTenBit);
        out.insert(QStringLiteral("isPreferred"), isPreferred);
        out.insert(QStringLiteral("isIncludedInList"), isIncluded);
        out.insert(QStringLiteral("supportsTenBit"), supportsTenBit);
        return ToolResult::ok(out);
    }

    if (action != QLatin1String("list")) {
        return ToolResult::error(QStringLiteral("Unknown effects_catalog action \"%1\"; use \"list\" or \"get\".").arg(action));
    }
    const int offset = offsetFrom(args);
    if (offset < 0) {
        return badCursor();
    }
    const QString query = args.value(QStringLiteral("query")).toString();
    const QString category = args.value(QStringLiteral("category")).toString();

    QJsonArray all;
    for (const auto &entry : repo->getNames()) {
        const QString &id = entry.first;
        const QString &name = entry.second;
        if (!query.isEmpty() && !name.contains(query, Qt::CaseInsensitive) && !id.contains(query, Qt::CaseInsensitive)) {
            continue;
        }
        const AssetListType::AssetType type = repo->getType(id);
        if (!category.isEmpty()) {
            const bool matches = category == assetTypeName(type) || (category == QLatin1String("audio") && isAudioType(type)) ||
                                 (category == QLatin1String("video") && !isAudioType(type));
            if (!matches) {
                continue;
            }
        }
        all.append(effectSummary(id));
    }
    return ToolResult::ok(paginate(all, offset, limitFrom(args), QStringLiteral("effects")));
}

// --------------------------------------------------------------------- render

ToolResult renderPresets(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString(QStringLiteral("presets"));
    if (action != QLatin1String("presets")) {
        return ToolResult::error(QStringLiteral("Unknown render action \"%1\"; the only read action is \"presets\".").arg(action));
    }
    const int offset = offsetFrom(args);
    if (offset < 0) {
        return badCursor();
    }
    auto &repo = RenderPresetRepository::get();
    if (!repo) {
        return ToolResult::error(QStringLiteral("Render preset repository is not initialized yet; retry once the editor has finished loading."));
    }
    const QString query = args.value(QStringLiteral("query")).toString();
    const QString category = args.value(QStringLiteral("category")).toString();

    QJsonArray all;
    for (const QString &name : repo->getAllPresets()) {
        if (!query.isEmpty() && !name.contains(query, Qt::CaseInsensitive)) {
            continue;
        }
        // presetExists() was just implied by getAllPresets(); getPreset()
        // falls back to a default for unknown names, so only call it for
        // names the repository itself listed.
        auto &model = repo->getPreset(name);
        if (!model) {
            continue;
        }
        if (!category.isEmpty() && model->groupId() != category) {
            continue;
        }
        QJsonObject preset{{QStringLiteral("name"), model->name()},
                           {QStringLiteral("category"), model->groupId()},
                           {QStringLiteral("extension"), model->extension()},
                           {QStringLiteral("renderer"), model->renderer()},
                           {QStringLiteral("editable"), model->editable()},
                           {QStringLiteral("isManual"), model->isManual()},
                           {QStringLiteral("isValid"), model->isValid()}};
        if (!model->note().isEmpty()) {
            preset.insert(QStringLiteral("note"), model->note());
        }
        if (!model->standard().isEmpty()) {
            preset.insert(QStringLiteral("standard"), model->standard());
        }
        all.append(preset);
    }

    QJsonObject out = paginate(all, offset, limitFrom(args), QStringLiteral("presets"));
    QJsonArray categories;
    const QMap<QString, QString> categoryMap = repo->getAllCategories();
    for (auto it = categoryMap.constBegin(); it != categoryMap.constEnd(); ++it) {
        categories.append(QJsonObject{{QStringLiteral("id"), it.key()}, {QStringLiteral("name"), it.value()}});
    }
    out.insert(QStringLiteral("categories"), categories);
    return ToolResult::ok(out);
}

// -------------------------------------------------------------------- history

ToolResult historyList(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString(QStringLiteral("list"));
    if (action == QLatin1String("undo") || action == QLatin1String("redo")) {
        // Undo/redo mutate: same permission/revision/audit gates as every
        // write tool (Phase 3 race audit). Previously this lived in
        // writetools_clips.cpp bypassing runMutation entirely, so a
        // read-only client could undo the human's edits.
        return runUndoStep(action, args);
    }
    if (action != QLatin1String("list")) {
        return ToolResult::error(QStringLiteral("Unknown history action \"%1\"; use \"list\", \"undo\" or \"redo\".").arg(action));
    }
    const int offset = offsetFrom(args);
    if (offset < 0) {
        return badCursor();
    }
    if (!pCore) {
        return ToolResult::error(QStringLiteral("Editor core is not initialized yet; retry once the project has finished loading."));
    }
    const std::shared_ptr<DocUndoStack> stack = pCore->undoStack();
    if (!stack) {
        return ToolResult::ok(QJsonObject{{QStringLiteral("entries"), QJsonArray()},
                                          {QStringLiteral("total"), 0},
                                          {QStringLiteral("offset"), 0},
                                          {QStringLiteral("currentIndex"), 0},
                                          {QStringLiteral("canUndo"), false},
                                          {QStringLiteral("canRedo"), false},
                                          {QStringLiteral("note"), QStringLiteral("No document undo stack is active (no project open).")}});
    }

    // DocUndoStack is a QUndoStack: count()/index()/text(i) describe the
    // whole history; index() is the position of the next redoable command,
    // i.e. entries [0, index) are applied and [index, count) are redoable.
    const int count = stack->count();
    const int current = stack->index();
    QJsonArray all;
    for (int i = 0; i < count; ++i) {
        all.append(QJsonObject{{QStringLiteral("index"), i},
                               {QStringLiteral("label"), stack->text(i)},
                               {QStringLiteral("state"), i < current ? QStringLiteral("applied") : QStringLiteral("redoable")}});
    }
    QJsonObject out = paginate(all, offset, limitFrom(args), QStringLiteral("entries"));
    out.insert(QStringLiteral("currentIndex"), current);
    out.insert(QStringLiteral("canUndo"), stack->canUndo());
    out.insert(QStringLiteral("canRedo"), stack->canRedo());
    out.insert(QStringLiteral("undoLabel"), stack->undoText());
    out.insert(QStringLiteral("redoLabel"), stack->redoText());
    out.insert(QStringLiteral("isClean"), stack->isClean());
    return ToolResult::ok(out);
}

} // namespace

void registerMediaReadTools(ToolRegistry &registry)
{
    registry.addTool(ToolDef{QStringLiteral("media_probe"),
                             QStringLiteral("Probe media file"),
                             QStringLiteral("Probe a media file on disk with MLT/FFmpeg, the same way the bin loads clips: duration in "
                                            "frames (at the project fps, reported alongside), source fps as a rational, resolution, "
                                            "streams with codecs, audio channels/sample rate, seekable and variable-frame-rate flags. "
                                            "Read-only; does not add anything to the project."),
                             objectSchema(QJsonObject{{QStringLiteral("path"),
                                                       stringProp(QStringLiteral("Absolute path to the media file to probe."))}},
                                          QJsonArray{QStringLiteral("path")}),
                             QJsonObject{},
                             readOnlyAnnotations(),
                             [](const QJsonObject &args) { return mediaProbe(args); }});

    registry.addTool(
        ToolDef{QStringLiteral("effects_catalog"),
                QStringLiteral("Effects catalog"),
                QStringLiteral("List or inspect the effects the editor can apply. action \"list\" is paginated and can filter by "
                               "\"query\" (substring of name or id) and \"category\" (video, audio, custom, template, text, ...). "
                               "action \"get\" returns description/version/attributes for one effect \"id\". Read-only."),
                objectSchema(QJsonObject{{QStringLiteral("action"), enumProp({QStringLiteral("list"), QStringLiteral("get")},
                                                                             QStringLiteral("list (default) or get one effect by id."))},
                                         {QStringLiteral("id"), stringProp(QStringLiteral("Effect id, required for action \"get\"."))},
                                         {QStringLiteral("query"), stringProp(QStringLiteral("Case-insensitive substring filter on name/id (list only)."))},
                                         {QStringLiteral("category"),
                                          stringProp(QStringLiteral("Category filter (list only): video, audio, or an exact category name "
                                                                    "such as custom, template or text."))},
                                         {QStringLiteral("limit"), limitProp()},
                                         {QStringLiteral("cursor"), cursorProp()}}),
                QJsonObject{},
                readOnlyAnnotations(),
                [](const QJsonObject &args) { return effectsCatalog(args); }});

    registry.addTool(ToolDef{QStringLiteral("render"),
                             QStringLiteral("Render presets"),
                             QStringLiteral("List the render presets available to the editor (action \"presets\", paginated, optional "
                                            "\"query\" substring and \"category\" group filter), with the preset categories. Read-only; "
                                            "does not start a render."),
                             objectSchema(QJsonObject{{QStringLiteral("action"),
                                                       enumProp({QStringLiteral("presets")}, QStringLiteral("Only \"presets\" is supported."))},
                                                      {QStringLiteral("query"),
                                                       stringProp(QStringLiteral("Case-insensitive substring filter on preset name."))},
                                                      {QStringLiteral("category"),
                                                       stringProp(QStringLiteral("Exact preset category/group id filter."))},
                                                      {QStringLiteral("limit"), limitProp()},
                                                      {QStringLiteral("cursor"), cursorProp()}}),
                             QJsonObject{},
                             readOnlyAnnotations(),
                             [](const QJsonObject &args) { return renderPresets(args); }});

    registry.addTool(ToolDef{QStringLiteral("history"),
                             QStringLiteral("Undo history"),
                             QStringLiteral("List the document undo stack (action \"list\", paginated), or step it with action "
                                            "\"undo\"/\"redo\" -- the same stack as the GUI Ctrl+Z, each MCP mutation exactly one step. "
                                            "Undo/redo are mutations: they respect the permission mode, accept dry_run and "
                                            "expected_revision, and return the new revision."),
                             mutationArgsSchema(QJsonObject{{QStringLiteral("action"),
                                                             enumProp({QStringLiteral("list"), QStringLiteral("undo"), QStringLiteral("redo")},
                                                                      QStringLiteral("list (default), undo or redo one step."))},
                                                            {QStringLiteral("limit"), limitProp()},
                                                            {QStringLiteral("cursor"), cursorProp()}},
                                                QJsonArray{}),
                             QJsonObject{},
                             QJsonObject{{QStringLiteral("readOnlyHint"), false},
                                         {QStringLiteral("destructiveHint"), false},
                                         {QStringLiteral("idempotentHint"), false},
                                         {QStringLiteral("openWorldHint"), false}},
                             [](const QJsonObject &args) { return historyList(args); }});
}

} // namespace Mcp
