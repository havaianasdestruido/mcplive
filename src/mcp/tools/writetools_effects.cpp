/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "writetools_effects.h"

#include "assets/model/assetparametermodel.hpp"
#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "effects/effectsrepository.hpp"
#include "effects/effectstack/model/effectitemmodel.hpp"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "mcp/ids.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "timeline2/model/timelineitemmodel.hpp"
#include "undohelper.hpp"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QDomElement>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <cmath>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

constexpr const char *kMcpIdProperty = "kdenlive:mcp_id";

// ---------------------------------------------------------------- helpers

struct ResolvedTimeline {
    KdenliveDoc *doc = nullptr;
    std::shared_ptr<TimelineItemModel> model;
    QUuid uuid;
    QString error;
};

/** Same sequence resolution as the other write tools. */
ResolvedTimeline resolveTimeline(const QJsonObject &args)
{
    ResolvedTimeline out;
    out.doc = pCore->currentDoc();
    if (out.doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (pass a .kdenlive file to `kdenlive --mcp <project>` or open one in the GUI), then retry.");
        return out;
    }
    const QString sequenceId = args.value(QStringLiteral("sequence_id")).toString().trimmed();
    if (!sequenceId.isEmpty()) {
        QString uuidText = sequenceId;
        if (uuidText.startsWith(QLatin1String("sequence:"))) {
            uuidText = uuidText.mid(9);
        }
        out.uuid = QUuid(uuidText);
        if (out.uuid.isNull()) {
            out.error = QStringLiteral("sequence_id '%1' is not a valid sequence id. Use the form sequence:<uuid> as returned by the sequences tool.").arg(sequenceId);
            return out;
        }
    } else {
        out.uuid = out.doc->activeUuid;
        if (out.uuid.isNull()) {
            const QList<QUuid> all = out.doc->getTimelinesUuids();
            if (!all.isEmpty()) {
                out.uuid = all.first();
            }
        }
    }
    if (out.uuid.isNull()) {
        out.error = QStringLiteral("The open project has no sequence/timeline yet. Create a sequence first (sequences tool), then retry.");
        return out;
    }
    out.model = out.doc->getTimeline(out.uuid, true);
    if (!out.model) {
        out.error = QStringLiteral("Sequence %1 is not loaded in the open project. Omit sequence_id for the active sequence, or pass a sequence:<uuid> from the sequences tool.")
                        .arg(out.uuid.toString(QUuid::WithoutBraces));
    }
    return out;
}

struct Target {
    std::shared_ptr<EffectStackModel> stack;
    QString kind; // "clip" | "track"
    int sessionId = -1;
    QString id; // display id clip:<uuid>/track:<uuid> (session fallback)
    PlaylistState::ClipState state = PlaylistState::VideoOnly;
    QString error;
};

/** Resolve clip_id XOR track_id (prefixed dest_ for copy destination). */
Target resolveTarget(TimelineItemModel &model, const QJsonObject &args, const QString &prefix, bool required)
{
    Target out;
    const QString clipText = args.value(prefix + QStringLiteral("clip_id")).toString().trimmed();
    const QString trackText = args.value(prefix + QStringLiteral("track_id")).toString().trimmed();
    if (!clipText.isEmpty() && !trackText.isEmpty()) {
        out.error = QStringLiteral("Pass only one of %1clip_id / %1track_id: an effect stack belongs to one clip or one track.").arg(prefix);
        return out;
    }
    if (clipText.isEmpty() && trackText.isEmpty()) {
        if (required) {
            out.error = QStringLiteral("%1clip_id or %1track_id is required: effects live on a timeline clip or track. Call timeline_get for current ids.").arg(prefix);
        }
        return out;
    }
    const bool isClip = !clipText.isEmpty();
    const QString text = isClip ? clipText : trackText;
    const std::optional<ResolvedId> resolved = resolveId(text);
    const QString wantKind = isClip ? QStringLiteral("clip") : QStringLiteral("track");
    if (!resolved.has_value() || resolved->kind != wantKind || resolved->sessionId < 0 ||
        (isClip ? !model.isClip(resolved->sessionId) : !model.isTrack(resolved->sessionId))) {
        out.error = QStringLiteral("%1 '%2' does not name a %3 in this sequence. Call timeline_get for current ids and retry.")
                        .arg(prefix + wantKind + QStringLiteral("_id"), text, wantKind);
        return out;
    }
    out.kind = wantKind;
    out.sessionId = resolved->sessionId;
    const QString persistent = existingPersistentId(wantKind, out.sessionId);
    out.id = QString(wantKind + QLatin1Char(':') + (persistent.isEmpty() ? QString::number(out.sessionId) : persistent));
    if (isClip) {
        out.stack = model.getClipEffectStackModel(out.sessionId);
        out.state = model.getClipState(out.sessionId).first;
    } else {
        out.stack = model.getTrackEffectStackModel(out.sessionId);
        out.state = model.isAudioTrack(out.sessionId) ? PlaylistState::AudioOnly : PlaylistState::VideoOnly;
    }
    if (!out.stack) {
        out.error = QStringLiteral("The %1 %2 has no effect stack (it may be a subtitle/composition item). Pick a regular clip or track from timeline_get.").arg(wantKind, text);
    }
    return out;
}

std::shared_ptr<EffectItemModel> effectAt(const std::shared_ptr<EffectStackModel> &stack, int row)
{
    if (!stack || row < 0 || row >= stack->rowCount()) {
        return nullptr;
    }
    return std::dynamic_pointer_cast<EffectItemModel>(stack->getEffectStackRow(row));
}

QString effectUuid(const std::shared_ptr<EffectItemModel> &item)
{
    if (!item) {
        return QString();
    }
    const char *raw = item->filter().get(kMcpIdProperty);
    return raw ? QString::fromUtf8(raw).trimmed() : QString();
}

/** Mint (or return) the persistent effect:<uuid>. Mutation-side only. */
QString mintEffectId(const std::shared_ptr<EffectItemModel> &item, bool forceNew = false)
{
    QString uuid = forceNew ? QString() : effectUuid(item);
    if (uuid.isEmpty() || QUuid(uuid).isNull()) {
        uuid = QUuid::createUuid().toString(QUuid::WithoutBraces);
        item->filter().set(kMcpIdProperty, uuid.toUtf8().constData());
    }
    return QString(QLatin1String("effect:") + uuid);
}

QJsonObject effectJson(const std::shared_ptr<EffectStackModel> &stack, int row, bool mintId)
{
    QJsonObject out;
    out.insert(QStringLiteral("index"), row);
    const auto item = effectAt(stack, row);
    if (!item) {
        out.insert(QStringLiteral("kind"), QStringLiteral("group"));
        return out;
    }
    const QString uuid = effectUuid(item);
    out.insert(QStringLiteral("effect_id"), mintId ? mintEffectId(item) : (uuid.isEmpty() ? QJsonValue::Null : QJsonValue(QString(QLatin1String("effect:") + uuid))));
    out.insert(QStringLiteral("catalog_id"), item->getAssetId());
    auto &repo = EffectsRepository::get();
    out.insert(QStringLiteral("name"), repo ? repo->getName(item->getAssetId()) : item->getAssetId());
    out.insert(QStringLiteral("enabled"), item->isAssetEnabled());
    out.insert(QStringLiteral("built_in"), item->isBuiltIn());
    out.insert(QStringLiteral("audio"), item->isAudio());
    QJsonObject params;
    for (const auto &pair : item->getAllParameters()) {
        params.insert(pair.first, QJsonValue::fromVariant(pair.second));
    }
    out.insert(QStringLiteral("params"), params);
    return out;
}

QJsonArray stackJson(const std::shared_ptr<EffectStackModel> &stack, bool mintIds)
{
    QJsonArray effects;
    for (int row = 0; row < stack->rowCount(); ++row) {
        effects.append(effectJson(stack, row, mintIds));
    }
    return effects;
}

/** Find an effect row by effect_id (effect:<uuid>) or index arg. */
bool resolveEffectRow(const std::shared_ptr<EffectStackModel> &stack, const QJsonObject &args, int &row, QString &error)
{
    const QString idText = args.value(QStringLiteral("effect_id")).toString().trimmed();
    if (!idText.isEmpty()) {
        QString uuid = idText;
        if (uuid.startsWith(QLatin1String("effect:"))) {
            uuid = uuid.mid(7);
        }
        for (int r = 0; r < stack->rowCount(); ++r) {
            if (effectUuid(effectAt(stack, r)) == uuid) {
                row = r;
                return true;
            }
        }
        error = QStringLiteral("effect_id '%1' is not in this stack (stale_id: it may have been removed, or belong to another clip/track). "
                               "Call effect_edit action list on the target for current effect ids, or address by index.")
                    .arg(idText);
        return false;
    }
    if (args.contains(QStringLiteral("index"))) {
        row = args.value(QStringLiteral("index")).toInt(-1);
        if (row < 0 || row >= stack->rowCount()) {
            error = QStringLiteral("index %1 is out of range: this stack has %2 effect(s), so index must be 0..%3. Call effect_edit action list to see the stack.")
                        .arg(row)
                        .arg(stack->rowCount())
                        .arg(stack->rowCount() - 1);
            return false;
        }
        return true;
    }
    error = QStringLiteral("effect_id (effect:<uuid> from effect_edit list/add) or index is required for this action.");
    return false;
}

// ------------------------------------------------------- catalog validation

struct ParamDef {
    QString name;
    QString type;
    bool hasMin = false;
    bool hasMax = false;
    double min = 0;
    double max = 0;
    double factor = 1;
    QString defaultValue;
    QStringList listValues;
    QStringList listNames;

    double displayMin() const { return factor != 0 ? min / factor : min; }
    double displayMax() const { return factor != 0 ? max / factor : max; }
    QString describe() const
    {
        QString text = QStringLiteral("%1 (%2").arg(name, type);
        if (hasMin && hasMax) {
            text += QStringLiteral(", range %1..%2").arg(displayMin()).arg(displayMax());
        } else if (hasMin) {
            text += QStringLiteral(", min %1").arg(displayMin());
        } else if (hasMax) {
            text += QStringLiteral(", max %1").arg(displayMax());
        }
        if (!defaultValue.isEmpty()) {
            text += QStringLiteral(", default %1").arg(defaultValue);
        }
        if (!listValues.isEmpty()) {
            text += QStringLiteral(", one of [%1]").arg(listValues.join(QStringLiteral(", ")));
        }
        return text + QLatin1Char(')');
    }
};

std::vector<ParamDef> catalogParams(const QString &catalogId)
{
    std::vector<ParamDef> defs;
    auto &repo = EffectsRepository::get();
    if (!repo) {
        return defs;
    }
    const QDomElement xml = repo->getXml(catalogId);
    const QDomNodeList nodes = xml.elementsByTagName(QStringLiteral("parameter"));
    for (int i = 0; i < nodes.count(); ++i) {
        const QDomElement el = nodes.item(i).toElement();
        ParamDef def;
        def.name = el.attribute(QStringLiteral("name"));
        def.type = el.attribute(QStringLiteral("type"), QStringLiteral("double"));
        if (def.name.isEmpty()) {
            continue;
        }
        bool ok = false;
        def.min = el.attribute(QStringLiteral("min")).toDouble(&ok);
        def.hasMin = ok;
        def.max = el.attribute(QStringLiteral("max")).toDouble(&ok);
        def.hasMax = ok;
        def.factor = el.attribute(QStringLiteral("factor"), QStringLiteral("1")).toDouble(&ok);
        if (!ok || def.factor == 0) {
            def.factor = 1;
        }
        def.defaultValue = el.attribute(QStringLiteral("default"));
        const QString list = el.attribute(QStringLiteral("paramlist"));
        if (!list.isEmpty()) {
            def.listValues = list.split(QLatin1Char(';'));
        }
        const QString names = el.attribute(QStringLiteral("paramlistdisplay"));
        if (!names.isEmpty()) {
            def.listNames = names.split(QLatin1Char(','));
        }
        defs.push_back(def);
    }
    return defs;
}

const ParamDef *findParam(const std::vector<ParamDef> &defs, const QString &name)
{
    for (const ParamDef &def : defs) {
        if (def.name == name) {
            return &def;
        }
    }
    return nullptr;
}

QString validParamsText(const std::vector<ParamDef> &defs)
{
    QStringList parts;
    for (const ParamDef &def : defs) {
        parts.append(def.describe());
    }
    return parts.isEmpty() ? QStringLiteral("(no editable parameters)") : parts.join(QStringLiteral("; "));
}

/** Validate one user value against its catalog definition; on success
 *  @p mltValue is the string handed to AssetParameterModel::setParameter. */
bool validateParamValue(const QString &catalogId, const std::vector<ParamDef> &defs, const QString &name, const QJsonValue &value, QString &mltValue, QString &error)
{
    const ParamDef *def = findParam(defs, name);
    if (def == nullptr) {
        error = QStringLiteral("Effect '%1' has no parameter '%2'. Valid parameters: %3. Fix the name (or drop it) and retry.")
                    .arg(catalogId, name, validParamsText(defs));
        return false;
    }
    const QString &type = def->type;
    const bool numeric = type == QLatin1String("double") || type == QLatin1String("animated") || type == QLatin1String("colorwheel") ||
                         type == QLatin1String("position") || type == QLatin1String("keyframe");
    if (numeric) {
        if (!value.isDouble()) {
            error = QStringLiteral("Parameter '%1' of '%2' must be a number: %3. Retry with a JSON number in that range.")
                        .arg(name, catalogId, def->describe());
            return false;
        }
        const double v = value.toDouble();
        if (!std::isfinite(v) || (def->hasMin && v < def->displayMin()) || (def->hasMax && v > def->displayMax())) {
            error = QStringLiteral("Parameter '%1' value %2 is out of range for '%3': %4. Retry with a value inside the range (default %5).")
                        .arg(name)
                        .arg(v)
                        .arg(catalogId, def->describe(), def->defaultValue.isEmpty() ? QStringLiteral("n/a") : def->defaultValue);
            return false;
        }
        mltValue = QString::number(v, 'g', 10);
        return true;
    }
    if (type == QLatin1String("bool") || type == QLatin1String("switch")) {
        if (value.isBool()) {
            mltValue = value.toBool() ? QStringLiteral("1") : QStringLiteral("0");
            return true;
        }
        if (value.isDouble() && (value.toDouble() == 0 || value.toDouble() == 1)) {
            mltValue = QString::number(static_cast<int>(value.toDouble()));
            return true;
        }
        error = QStringLiteral("Parameter '%1' of '%2' is a boolean: pass true or false (default %3).").arg(name, catalogId, def->defaultValue);
        return false;
    }
    if (type == QLatin1String("list")) {
        QString candidate;
        if (value.isDouble()) {
            candidate = QString::number(value.toDouble(), 'g', 10);
        } else if (value.isString()) {
            candidate = value.toString();
            const int byName = def->listNames.indexOf(candidate);
            if (byName >= 0 && byName < def->listValues.size()) {
                candidate = def->listValues.at(byName);
            }
        }
        if (!def->listValues.isEmpty() && !def->listValues.contains(candidate)) {
            error = QStringLiteral("Parameter '%1' value '%2' is not valid for '%3': %4%5. Retry with one of those values.")
                        .arg(name, candidate, catalogId, def->describe(),
                             def->listNames.isEmpty() ? QString() : QStringLiteral(" (names: %1)").arg(def->listNames.join(QStringLiteral(", "))));
            return false;
        }
        mltValue = candidate;
        return true;
    }
    if (type == QLatin1String("color") || type == QLatin1String("fixedcolor")) {
        const QString text = value.toString().trimmed();
        static const QRegularExpression colorRe(QStringLiteral("^#[0-9a-fA-F]{6}([0-9a-fA-F]{2})?$"));
        if (!colorRe.match(text).hasMatch()) {
            error = QStringLiteral("Parameter '%1' of '%2' is a color: pass \"#RRGGBB\" (default %3), not '%4'.").arg(name, catalogId, def->defaultValue, text);
            return false;
        }
        mltValue = text;
        return true;
    }
    if (type == QLatin1String("animatedrect") || type == QLatin1String("rect") || type == QLatin1String("geometry")) {
        const QString text = value.toString().trimmed();
        const QStringList parts = text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        bool allNumbers = parts.size() >= 4;
        for (const QString &part : parts) {
            bool ok = false;
            part.toDouble(&ok);
            allNumbers = allNumbers && ok;
        }
        if (!allNumbers) {
            error = QStringLiteral("Parameter '%1' of '%2' is a rectangle: pass \"x y width height opacity\" in pixels (e.g. \"0 0 1920 1080 1\"), not '%3'. "
                                   "Tip: effect_edit action set_transform takes x/y/width/height/opacity/rotation as separate numbers.")
                        .arg(name, catalogId, text);
            return false;
        }
        mltValue = text;
        return true;
    }
    // url / keywords / fontfamily / curve / spline / other string-ish types:
    // accept a string, refuse anything else with the type named.
    if (!value.isString()) {
        error = QStringLiteral("Parameter '%1' of '%2' has type %3 and takes a string value (default %4). Retry with a JSON string.")
                    .arg(name, catalogId, type, def->defaultValue);
        return false;
    }
    mltValue = value.toString();
    return true;
}

/** Validate a params object; returns name -> MLT string pairs. */
bool validateParams(const QString &catalogId, const QJsonObject &params, std::vector<std::pair<QString, QString>> &out, QString &error)
{
    const std::vector<ParamDef> defs = catalogParams(catalogId);
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        QString mltValue;
        if (!validateParamValue(catalogId, defs, it.key(), it.value(), mltValue, error)) {
            return false;
        }
        out.emplace_back(it.key(), mltValue);
    }
    return true;
}

/** Apply validated params with one undo entry capturing old values.
 *  Caller is inside the runMutation macro. */
void applyParams(const std::shared_ptr<EffectItemModel> &item, const std::vector<std::pair<QString, QString>> &params, const QString &label)
{
    if (params.empty()) {
        return;
    }
    std::vector<std::pair<QString, QString>> before;
    for (const auto &pair : params) {
        before.emplace_back(pair.first, item->getParam(pair.first));
        item->setParameter(pair.first, pair.second);
    }
    Fun undo = [item, before]() {
        for (const auto &pair : before) {
            item->setParameter(pair.first, pair.second);
        }
        return true;
    };
    Fun redo = [item, params]() {
        for (const auto &pair : params) {
            item->setParameter(pair.first, pair.second);
        }
        return true;
    };
    pCore->pushUndo(new FunctionalUndoCommand(undo, redo, label));
}

QJsonObject baseResult(const ResolvedTimeline &timeline, const QString &action, const Target &target)
{
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("sequence_id"), QString(QLatin1String("sequence:") + timeline.uuid.toString(QUuid::WithoutBraces)));
    if (!target.kind.isEmpty()) {
        out.insert(QStringLiteral("target_kind"), target.kind);
        out.insert(QStringLiteral("target_id"), target.id);
    }
    return out;
}

QString presetFileFor(const QString &catalogId)
{
    const QDir dir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/effects/presets/"));
    return dir.absoluteFilePath(catalogId + QStringLiteral(".json"));
}

int findRowByCatalogId(const std::shared_ptr<EffectStackModel> &stack, const QString &catalogId)
{
    for (int row = 0; row < stack->rowCount(); ++row) {
        const auto item = effectAt(stack, row);
        if (item && item->getAssetId() == catalogId) {
            return row;
        }
    }
    return -1;
}

// ------------------------------------------------------------------- tool

ToolResult effectEdit(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();

    // Read actions bypass runMutation so read-only clients can inspect.
    if (action == QLatin1String("list") || action == QLatin1String("preset_list")) {
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        TimelineItemModel &model = *timeline.model;
        if (action == QLatin1String("preset_list")) {
            QString catalogId = args.value(QStringLiteral("catalog_id")).toString().trimmed();
            if (catalogId.isEmpty()) {
                Target target = resolveTarget(model, args, QString(), true);
                if (!target.error.isEmpty()) {
                    return ToolResult::error(target.error);
                }
                int row = -1;
                QString error;
                if (!resolveEffectRow(target.stack, args, row, error)) {
                    return ToolResult::error(error);
                }
                const auto item = effectAt(target.stack, row);
                if (!item) {
                    return ToolResult::error(QStringLiteral("That stack entry is an effect group; presets apply to single effects. Pick an effect index from effect_edit list."));
                }
                catalogId = item->getAssetId();
            }
            auto &repo = EffectsRepository::get();
            if (!repo || !repo->exists(catalogId)) {
                return ToolResult::error(QStringLiteral("No effect with catalog_id '%1'. Use effects_catalog action list to find valid ids.").arg(catalogId));
            }
            // getPresetList lives on an instance; a throwaway stack item is
            // overkill -- read the same JSON file the GUI writes.
            QJsonArray presets;
            QFile file(presetFileFor(catalogId));
            if (file.open(QIODevice::ReadOnly)) {
                const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
                for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
                    presets.append(it.key());
                }
            }
            QJsonObject out = baseResult(timeline, action, Target());
            out.insert(QStringLiteral("catalog_id"), catalogId);
            out.insert(QStringLiteral("presets"), presets);
            return ToolResult::ok(out);
        }
        Target target = resolveTarget(model, args, QString(), true);
        if (!target.error.isEmpty()) {
            return ToolResult::error(target.error);
        }
        QJsonObject out = baseResult(timeline, action, target);
        out.insert(QStringLiteral("effects"), stackJson(target.stack, false));
        out.insert(QStringLiteral("effects_enabled"), target.stack->isStackEnabled());
        return ToolResult::ok(out);
    }

    return runMutation(QStringLiteral("effect_edit"), args, [&args, &action](bool dryRun) -> ToolResult {
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        TimelineItemModel &model = *timeline.model;
        Target target = resolveTarget(model, args, QString(), true);
        if (!target.error.isEmpty()) {
            return ToolResult::error(target.error);
        }
        QJsonObject out = baseResult(timeline, action, target);
        auto &repo = EffectsRepository::get();
        if (!repo) {
            return ToolResult::error(QStringLiteral("Effects repository is not initialized yet; retry once the editor has finished loading."));
        }

        if (action == QLatin1String("add")) {
            const QString catalogId = args.value(QStringLiteral("catalog_id")).toString().trimmed();
            if (catalogId.isEmpty()) {
                return ToolResult::error(QStringLiteral("catalog_id is required for action add (e.g. \"brightness\"). Use effects_catalog action list/query to discover ids."));
            }
            if (!repo->exists(catalogId)) {
                return ToolResult::error(QStringLiteral("No effect with catalog_id '%1' in the catalog. Use effects_catalog action list (optionally with query) to find valid ids, then retry.").arg(catalogId));
            }
            std::vector<std::pair<QString, QString>> params;
            QString error;
            if (!validateParams(catalogId, args.value(QStringLiteral("params")).toObject(), params, error)) {
                return ToolResult::error(error);
            }
            out.insert(QStringLiteral("catalog_id"), catalogId);
            out.insert(QStringLiteral("name"), repo->getName(catalogId));
            if (dryRun) {
                out.insert(QStringLiteral("would_add"), true);
                out.insert(QStringLiteral("valid_parameters"), validParamsText(catalogParams(catalogId)));
                return ToolResult::ok(out);
            }
            const int before = target.stack->rowCount();
            const bool added = target.kind == QLatin1String("clip") ? !model.addClipEffect(target.sessionId, catalogId, false).isEmpty()
                                                                     : model.addTrackEffect(target.sessionId, catalogId);
            if (!added || target.stack->rowCount() <= before) {
                return ToolResult::error(QStringLiteral("The editor refused to add '%1' (%2) to this %3. It may be unique (already present), the wrong kind "
                                                        "(audio effect on a video target or vice versa), or unsupported on tracks. Check effect_edit list and effects_catalog isAudio, then retry.")
                                             .arg(catalogId, repo->getName(catalogId), target.kind));
            }
            const int row = target.stack->rowCount() - 1;
            const auto item = effectAt(target.stack, row);
            if (item) {
                applyParams(item, params, QStringLiteral("Set effect parameters"));
            }
            out.insert(QStringLiteral("effect"), effectJson(target.stack, row, true));
            out.insert(QStringLiteral("effects"), stackJson(target.stack, true));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("set_transform") || action == QLatin1String("set_color")) {
            if (target.kind != QLatin1String("clip") && action == QLatin1String("set_transform")) {
                return ToolResult::error(QStringLiteral("set_transform applies to a clip (clip_id), not a track. Pass clip_id from timeline_get."));
            }
            // Resolve shortcut values into (catalogId, params) edits first,
            // validating ranges before touching the stack.
            struct Edit {
                QString catalogId;
                std::vector<std::pair<QString, QString>> params;
            };
            std::vector<Edit> edits;
            QString error;
            if (action == QLatin1String("set_transform")) {
                const double opacity = args.contains(QStringLiteral("opacity")) ? args.value(QStringLiteral("opacity")).toDouble() : 1.0;
                const double rotation = args.contains(QStringLiteral("rotation")) ? args.value(QStringLiteral("rotation")).toDouble() : 0.0;
                if (opacity < 0 || opacity > 1) {
                    return ToolResult::error(QStringLiteral("opacity %1 is out of range: opacity must be 0..1 (default 1). Retry inside the range.").arg(opacity));
                }
                if (rotation < -360 || rotation > 360) {
                    return ToolResult::error(QStringLiteral("rotation %1 is out of range: rotation must be -360..360 degrees (default 0). Retry inside the range.").arg(rotation));
                }
                const QSize profile = pCore->getCurrentFrameSize();
                double x = 0, y = 0, w = profile.width(), h = profile.height();
                const int existing = findRowByCatalogId(target.stack, QStringLiteral("qtblend"));
                if (existing >= 0) {
                    const QStringList parts = effectAt(target.stack, existing)->getParam(QStringLiteral("rect")).split(QLatin1Char(' '), Qt::SkipEmptyParts);
                    if (parts.size() >= 4) {
                        x = parts.at(0).toDouble();
                        y = parts.at(1).toDouble();
                        w = parts.at(2).toDouble();
                        h = parts.at(3).toDouble();
                    }
                }
                if (args.contains(QStringLiteral("x"))) x = args.value(QStringLiteral("x")).toDouble();
                if (args.contains(QStringLiteral("y"))) y = args.value(QStringLiteral("y")).toDouble();
                if (args.contains(QStringLiteral("width"))) w = args.value(QStringLiteral("width")).toDouble();
                if (args.contains(QStringLiteral("height"))) h = args.value(QStringLiteral("height")).toDouble();
                if (w <= 0 || h <= 0) {
                    return ToolResult::error(QStringLiteral("width/height must be > 0 pixels (got %1x%2; profile is %3x%4). Retry with positive sizes.").arg(w).arg(h).arg(profile.width()).arg(profile.height()));
                }
                Edit edit;
                edit.catalogId = QStringLiteral("qtblend");
                edit.params.emplace_back(QStringLiteral("rect"),
                                         QStringLiteral("%1 %2 %3 %4 %5").arg(x).arg(y).arg(w).arg(h).arg(opacity));
                if (args.contains(QStringLiteral("rotation"))) {
                    edit.params.emplace_back(QStringLiteral("rotation"), QString::number(rotation, 'g', 10));
                }
                edits.push_back(edit);
                out.insert(QStringLiteral("transform"),
                           QJsonObject{{QStringLiteral("x"), x}, {QStringLiteral("y"), y}, {QStringLiteral("width"), w},
                                       {QStringLiteral("height"), h}, {QStringLiteral("opacity"), opacity}, {QStringLiteral("rotation"), rotation}});
            } else {
                const struct {
                    const char *arg;
                    const char *catalogId;
                    const char *param;
                } mappings[] = {{"brightness", "brightness", "level"}, {"gamma", "gamma", "gamma"}};
                bool any = false;
                for (const auto &mapping : mappings) {
                    const QString argName = QString::fromLatin1(mapping.arg);
                    if (!args.contains(argName)) {
                        continue;
                    }
                    any = true;
                    QJsonObject params;
                    params.insert(QString::fromLatin1(mapping.param), args.value(argName));
                    Edit edit;
                    edit.catalogId = QString::fromLatin1(mapping.catalogId);
                    if (!validateParams(edit.catalogId, params, edit.params, error)) {
                        return ToolResult::error(error + QStringLiteral(" (via set_color %1)").arg(argName));
                    }
                    edits.push_back(edit);
                }
                for (const char *argName : {"lift", "gain"}) {
                    const QString name = QString::fromLatin1(argName);
                    if (!args.contains(name)) {
                        continue;
                    }
                    any = true;
                    QJsonObject params;
                    for (const char *channel : {"_r", "_g", "_b"}) {
                        params.insert(name + QString::fromLatin1(channel), args.value(name));
                    }
                    Edit edit;
                    edit.catalogId = QStringLiteral("lift_gamma_gain");
                    if (!validateParams(edit.catalogId, params, edit.params, error)) {
                        return ToolResult::error(error + QStringLiteral(" (via set_color %1, applied to all channels)").arg(name));
                    }
                    edits.push_back(edit);
                }
                if (!any) {
                    return ToolResult::error(QStringLiteral("set_color needs at least one of brightness (0..4, default 1), gamma (0.01..3, default 1), "
                                                            "lift (0..5, default 0) or gain (0..5, default 1). Pass the ones to change."));
                }
            }
            if (dryRun) {
                out.insert(QStringLiteral("would_apply"), true);
                return ToolResult::ok(out);
            }
            for (const Edit &edit : edits) {
                int row = findRowByCatalogId(target.stack, edit.catalogId);
                if (row < 0) {
                    const bool added = target.kind == QLatin1String("clip") ? !model.addClipEffect(target.sessionId, edit.catalogId, false).isEmpty()
                                                                             : model.addTrackEffect(target.sessionId, edit.catalogId);
                    if (!added) {
                        return ToolResult::error(QStringLiteral("The editor refused to add '%1' to this %2, so %3 cannot apply. Check the target kind and retry.")
                                                     .arg(edit.catalogId, target.kind, action));
                    }
                    row = findRowByCatalogId(target.stack, edit.catalogId);
                }
                const auto item = effectAt(target.stack, row);
                if (!item) {
                    return ToolResult::error(QStringLiteral("Effect '%1' vanished from the stack during %2; re-read effect_edit list and retry.").arg(edit.catalogId, action));
                }
                if (!item->isAssetEnabled()) {
                    Fun undo = []() { return true; };
                    Fun redo = []() { return true; };
                    item->markEnabled(true, undo, redo);
                    pCore->pushUndo(undo, redo, QStringLiteral("Enable effect"));
                }
                applyParams(item, edit.params, QStringLiteral("Set effect parameters"));
                mintEffectId(item);
            }
            out.insert(QStringLiteral("effects"), stackJson(target.stack, true));
            return ToolResult::ok(out);
        }

        // Remaining actions address one existing effect.
        int row = -1;
        QString error;
        if (!resolveEffectRow(target.stack, args, row, error)) {
            return ToolResult::error(error);
        }
        const auto item = effectAt(target.stack, row);
        out.insert(QStringLiteral("effect_before"), effectJson(target.stack, row, false));

        if (action == QLatin1String("update")) {
            if (!item) {
                return ToolResult::error(QStringLiteral("That stack entry is an effect group; update applies to single effects. Pick an effect index from effect_edit list."));
            }
            std::vector<std::pair<QString, QString>> params;
            if (!validateParams(item->getAssetId(), args.value(QStringLiteral("params")).toObject(), params, error)) {
                return ToolResult::error(error);
            }
            const bool hasEnabled = args.contains(QStringLiteral("enabled"));
            if (params.empty() && !hasEnabled) {
                return ToolResult::error(QStringLiteral("update needs params and/or enabled. Valid parameters for '%1': %2.")
                                             .arg(item->getAssetId(), validParamsText(catalogParams(item->getAssetId()))));
            }
            if (dryRun) {
                out.insert(QStringLiteral("would_update"), true);
                return ToolResult::ok(out);
            }
            if (hasEnabled && args.value(QStringLiteral("enabled")).toBool() != item->isAssetEnabled()) {
                Fun undo = []() { return true; };
                Fun redo = []() { return true; };
                item->markEnabled(args.value(QStringLiteral("enabled")).toBool(), undo, redo);
                pCore->pushUndo(undo, redo, QStringLiteral("Toggle effect"));
            }
            applyParams(item, params, QStringLiteral("Set effect parameters"));
            out.insert(QStringLiteral("effect"), effectJson(target.stack, row, true));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("remove")) {
            if (item && item->isBuiltIn()) {
                return ToolResult::error(QStringLiteral("'%1' is a built-in effect and cannot be removed; disable it instead with action update enabled:false.").arg(item->getAssetId()));
            }
            if (dryRun) {
                out.insert(QStringLiteral("would_remove"), true);
                return ToolResult::ok(out);
            }
            if (item) {
                target.stack->removeEffect(item);
            } else {
                QString effectName;
                Fun undo = []() { return true; };
                Fun redo = []() { return true; };
                const auto group = target.stack->getEffectStackRow(row);
                target.stack->removeEffectWithUndo(group ? QString() : QString(), effectName, row, undo, redo);
                pCore->pushUndo(undo, redo, QStringLiteral("Delete effect group"));
            }
            out.insert(QStringLiteral("removed"), true);
            out.insert(QStringLiteral("effects"), stackJson(target.stack, true));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("reorder")) {
            if (!args.contains(QStringLiteral("to_index"))) {
                return ToolResult::error(QStringLiteral("to_index is required for reorder (0..%1). Effects apply top to bottom; index 0 runs first.").arg(target.stack->rowCount() - 1));
            }
            const int to = args.value(QStringLiteral("to_index")).toInt(-1);
            if (to < 0 || to >= target.stack->rowCount()) {
                return ToolResult::error(QStringLiteral("to_index %1 is out of range: this stack has %2 effect(s), so to_index must be 0..%3.")
                                             .arg(to)
                                             .arg(target.stack->rowCount())
                                             .arg(target.stack->rowCount() - 1));
            }
            if (dryRun) {
                out.insert(QStringLiteral("would_move_to"), to);
                return ToolResult::ok(out);
            }
            if (to != row) {
                target.stack->moveEffectByRow(to, row);
            }
            out.insert(QStringLiteral("effects"), stackJson(target.stack, true));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("copy")) {
            Target dest = resolveTarget(model, args, QStringLiteral("dest_"), false);
            if (!dest.error.isEmpty()) {
                return ToolResult::error(dest.error);
            }
            if (dest.stack == nullptr) {
                dest = target; // duplicate in place
            }
            out.insert(QStringLiteral("dest_kind"), dest.kind);
            out.insert(QStringLiteral("dest_id"), dest.id);
            if (dryRun) {
                out.insert(QStringLiteral("would_copy"), true);
                return ToolResult::ok(out);
            }
            const auto source = target.stack->getEffectStackRow(row);
            const int before = dest.stack->rowCount();
            if (!source || !dest.stack->copyEffect(source, dest.state) || dest.stack->rowCount() <= before) {
                return ToolResult::error(QStringLiteral("The editor refused to copy this effect to the destination %1. Audio/video kind mismatch is the usual cause; "
                                                        "check effects_catalog isAudio against the destination kind and retry.")
                                             .arg(dest.kind));
            }
            const int newRow = dest.stack->rowCount() - 1;
            const auto copied = effectAt(dest.stack, newRow);
            if (copied) {
                mintEffectId(copied, true); // never share the source identity
            }
            out.insert(QStringLiteral("effect"), effectJson(dest.stack, newRow, true));
            out.insert(QStringLiteral("effects"), stackJson(dest.stack, true));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("preset_apply") || action == QLatin1String("preset_save")) {
            if (!item) {
                return ToolResult::error(QStringLiteral("That stack entry is an effect group; presets apply to single effects. Pick an effect index from effect_edit list."));
            }
            const QString presetName = args.value(QStringLiteral("preset_name")).toString().trimmed();
            if (presetName.isEmpty()) {
                return ToolResult::error(QStringLiteral("preset_name is required for %1. Use preset_list to see saved presets for '%2'.").arg(action, item->getAssetId()));
            }
            const QString presetFile = presetFileFor(item->getAssetId());
            if (action == QLatin1String("preset_save")) {
                out.insert(QStringLiteral("preset_name"), presetName);
                out.insert(QStringLiteral("catalog_id"), item->getAssetId());
                out.insert(QStringLiteral("undoable"), false);
                if (dryRun) {
                    out.insert(QStringLiteral("would_save_preset"), true);
                    return ToolResult::ok(out);
                }
                QDir().mkpath(QFileInfo(presetFile).absolutePath());
                item->savePreset(presetFile, presetName);
                out.insert(QStringLiteral("saved"), true);
                return ToolResult::ok(out);
            }
            const auto loaded = item->loadPreset(presetFile, presetName);
            if (loaded.isEmpty()) {
                return ToolResult::error(QStringLiteral("No preset '%1' for '%2'. Use preset_list (catalog_id %2) to see saved presets, or preset_save first.")
                                             .arg(presetName, item->getAssetId()));
            }
            std::vector<std::pair<QString, QString>> params;
            for (const auto &pair : loaded) {
                params.emplace_back(pair.first, pair.second.toString());
            }
            if (dryRun) {
                out.insert(QStringLiteral("would_apply_preset"), presetName);
                return ToolResult::ok(out);
            }
            applyParams(item, params, QStringLiteral("Apply effect preset"));
            out.insert(QStringLiteral("preset_name"), presetName);
            out.insert(QStringLiteral("effect"), effectJson(target.stack, row, true));
            return ToolResult::ok(out);
        }

        return ToolResult::error(QStringLiteral("Unknown action '%1'. Use one of: list, add, update, remove, reorder, copy, preset_list, preset_apply, preset_save, set_transform, set_color.").arg(action));
    });
}

// ---------------------------------------------------------------- schemas

QJsonObject prop(const QString &type, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), type);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject enumProp(const QJsonArray &values, const QString &description)
{
    QJsonObject p;
    p.insert(QStringLiteral("type"), QStringLiteral("string"));
    p.insert(QStringLiteral("enum"), values);
    p.insert(QStringLiteral("description"), description);
    return p;
}

QJsonObject numberProp(const QString &description, double min, double max)
{
    QJsonObject p = prop(QStringLiteral("number"), description);
    p.insert(QStringLiteral("minimum"), min);
    p.insert(QStringLiteral("maximum"), max);
    return p;
}

} // namespace

void registerEffectsWriteTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp({QStringLiteral("list"), QStringLiteral("add"), QStringLiteral("update"), QStringLiteral("remove"), QStringLiteral("reorder"),
                                QStringLiteral("copy"), QStringLiteral("preset_list"), QStringLiteral("preset_apply"), QStringLiteral("preset_save"),
                                QStringLiteral("set_transform"), QStringLiteral("set_color")},
                               QStringLiteral("list: read the target stack. add: catalog_id (+params). update: effect_id/index + params and/or enabled. "
                                              "remove: destructive, needs confirm_token from a first call. reorder: to_index. copy: to dest_clip_id/dest_track_id "
                                              "(omit to duplicate in place). preset_list/preset_apply/preset_save: preset_name. set_transform: clip x/y/width/height/"
                                              "opacity/rotation. set_color: brightness/gamma/lift/gain shortcuts.")));
    properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
    properties.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("Target clip: clip:<uuid> or clip:<session id> from timeline_get. Exactly one of clip_id/track_id.")));
    properties.insert(QStringLiteral("track_id"), prop(QStringLiteral("string"), QStringLiteral("Target track: track:<uuid> or track:<session id> from timeline_get. Exactly one of clip_id/track_id.")));
    properties.insert(QStringLiteral("dest_clip_id"), prop(QStringLiteral("string"), QStringLiteral("Copy destination clip (copy only).")));
    properties.insert(QStringLiteral("dest_track_id"), prop(QStringLiteral("string"), QStringLiteral("Copy destination track (copy only).")));
    properties.insert(QStringLiteral("catalog_id"), prop(QStringLiteral("string"), QStringLiteral("Effect id from effects_catalog (add, preset_list), e.g. \"brightness\".")));
    properties.insert(QStringLiteral("effect_id"), prop(QStringLiteral("string"), QStringLiteral("effect:<uuid> from effect_edit list/add. Alternative to index.")));
    QJsonObject index = prop(QStringLiteral("integer"), QStringLiteral("Stack index from effect_edit list (0 = first applied). Alternative to effect_id."));
    index.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("index"), index);
    QJsonObject toIndex = prop(QStringLiteral("integer"), QStringLiteral("Destination stack index for reorder."));
    toIndex.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("to_index"), toIndex);
    properties.insert(QStringLiteral("params"),
                      prop(QStringLiteral("object"),
                           QStringLiteral("Parameter values by name, validated against the catalog: numbers in the catalog range (e.g. brightness level 0..4, "
                                          "default 1), booleans, list values, \"#RRGGBB\" colors, \"x y w h opacity\" rects. Invalid values are refused with the valid range.")));
    properties.insert(QStringLiteral("enabled"), prop(QStringLiteral("boolean"), QStringLiteral("Enable/disable the effect (update).")));
    properties.insert(QStringLiteral("preset_name"), prop(QStringLiteral("string"), QStringLiteral("Preset name for preset_apply/preset_save (same preset store as the GUI).")));
    properties.insert(QStringLiteral("x"), prop(QStringLiteral("number"), QStringLiteral("set_transform: left position in pixels.")));
    properties.insert(QStringLiteral("y"), prop(QStringLiteral("number"), QStringLiteral("set_transform: top position in pixels.")));
    properties.insert(QStringLiteral("width"), prop(QStringLiteral("number"), QStringLiteral("set_transform: width in pixels (> 0).")));
    properties.insert(QStringLiteral("height"), prop(QStringLiteral("number"), QStringLiteral("set_transform: height in pixels (> 0).")));
    properties.insert(QStringLiteral("opacity"), numberProp(QStringLiteral("set_transform: opacity 0..1 (default 1)."), 0, 1));
    properties.insert(QStringLiteral("rotation"), numberProp(QStringLiteral("set_transform: rotation in degrees -360..360 (default 0)."), -360, 360));
    properties.insert(QStringLiteral("brightness"), numberProp(QStringLiteral("set_color: brightness level 0..4 (default 1)."), 0, 4));
    properties.insert(QStringLiteral("gamma"), numberProp(QStringLiteral("set_color: gamma 0.01..3 (default 1)."), 0.01, 3));
    properties.insert(QStringLiteral("lift"), numberProp(QStringLiteral("set_color: lift all channels 0..5 (default 0)."), 0, 5));
    properties.insert(QStringLiteral("gain"), numberProp(QStringLiteral("set_color: gain all channels 0..5 (default 1)."), 0, 5));

    ToolDef def;
    def.name = QStringLiteral("effect_edit");
    def.title = QStringLiteral("Edit effects");
    def.description = QStringLiteral("List/add/update/remove/reorder/copy effects on a timeline clip or track, apply/save presets, and set_transform/set_color shortcuts. "
                                     "Effect instances carry persistent effect:<uuid> ids. Parameters are validated against the effects catalog; invalid values are refused "
                                     "with an error teaching the valid range/type/default. One undo step per call; dry_run previews without mutating; remove needs "
                                     "confirm_token from a first call. Discover catalog ids with effects_catalog.");
    def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), true);
    def.handler = [](const QJsonObject &args) { return effectEdit(args); };
    registry.addTool(def);
}

} // namespace Mcp
