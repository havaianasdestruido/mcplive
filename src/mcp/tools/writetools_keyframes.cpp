/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "writetools_keyframes.h"

#include "assets/keyframes/model/keyframemodellist.hpp"
#include "assets/model/assetparametermodel.hpp"
#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "effects/effectstack/model/abstracteffectitem.hpp"
#include "effects/effectstack/model/effectitemmodel.hpp"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "mcp/ids.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/transaction.h"
#include "timeline2/model/timelineitemmodel.hpp"
#include "utils/gentime.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <cmath>
#include <memory>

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

struct Target {
    std::shared_ptr<TimelineItemModel> model;
    int clipId = -1;
    int clipDuration = 0;
    std::shared_ptr<EffectItemModel> effect;
    int effectRow = -1;
    QModelIndex paramIndex;
    QString parameter;
    QString error;
};

void collectEffects(const std::shared_ptr<EffectStackModel> &stack, const std::shared_ptr<TreeItem> &parent,
                    QList<std::shared_ptr<EffectItemModel>> &out)
{
    const int rows = parent ? int(parent->childCount()) : stack->rowCount();
    for (int row = 0; row < rows; ++row) {
        auto item = stack->getEffectStackRow(row, parent);
        if (!item) {
            continue;
        }
        if (auto effect = std::dynamic_pointer_cast<EffectItemModel>(item)) {
            out.append(effect);
        } else {
            collectEffects(stack, item, out); // effect group
        }
    }
}

QStringList keyframableNames(const std::shared_ptr<EffectItemModel> &effect)
{
    QStringList names;
    const auto params = effect->getKeyframableParameters();
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        names.append(it.key());
    }
    names.sort();
    return names;
}

/** Resolve clip_id + effect_id + parameter to a live effect parameter.
 *  effect_id accepts: catalog id ("brightness", first match in stack),
 *  stack row as integer string ("0"), or effect:<uuid> matching the
 *  kdenlive:mcp_id property when the effects tool minted one. */
Target resolveTarget(const QJsonObject &args)
{
    Target out;
    KdenliveDoc *doc = pCore ? pCore->currentDoc() : nullptr;
    if (doc == nullptr) {
        out.error = QStringLiteral("No project is open. Open a project first (project tool), then retry.");
        return out;
    }
    QUuid uuid = doc->activeUuid;
    const QString sequenceId = args.value(QStringLiteral("sequence_id")).toString().trimmed();
    if (!sequenceId.isEmpty()) {
        QString text = sequenceId;
        if (text.startsWith(QLatin1String("sequence:"))) {
            text = text.mid(9);
        }
        uuid = QUuid(text);
        if (uuid.isNull()) {
            out.error = QStringLiteral("sequence_id '%1' is not valid; use sequence:<uuid> from the sequences tool.").arg(sequenceId);
            return out;
        }
    }
    if (uuid.isNull() && !doc->getTimelinesUuids().isEmpty()) {
        uuid = doc->getTimelinesUuids().first();
    }
    out.model = uuid.isNull() ? nullptr : doc->getTimeline(uuid, true);
    if (!out.model) {
        out.error = QStringLiteral("No loaded sequence. Create/open a sequence first (sequences tool), then retry.");
        return out;
    }
    const QString clipText = args.value(QStringLiteral("clip_id")).toString().trimmed();
    const auto resolved = resolveId(clipText);
    if (!resolved.has_value() || resolved->kind != QLatin1String("clip") || resolved->sessionId < 0 || !out.model->isClip(resolved->sessionId)) {
        out.error = QStringLiteral("stale_id: '%1' is not a clip on this sequence. Re-list with timeline_get and use a current clip:<uuid> id.").arg(clipText);
        return out;
    }
    out.clipId = resolved->sessionId;
    out.clipDuration = out.model->getItemPlaytime(out.clipId);

    auto stack = out.model->getClipEffectStackModel(out.clipId);
    if (!stack) {
        out.error = QStringLiteral("Clip %1 has no effect stack. Add an effect first (effect_edit), then keyframe its parameters.").arg(clipText);
        return out;
    }
    QList<std::shared_ptr<EffectItemModel>> effects;
    collectEffects(stack, nullptr, effects);
    if (effects.isEmpty()) {
        out.error = QStringLiteral("Clip %1 has no effects yet. Add one with effect_edit (see effects_catalog), then keyframe its parameters.").arg(clipText);
        return out;
    }
    const QString effectText = args.value(QStringLiteral("effect_id")).toString().trimmed();
    QStringList stackDescription;
    for (int i = 0; i < effects.size(); ++i) {
        stackDescription.append(QStringLiteral("%1:%2").arg(i).arg(effects.at(i)->getAssetId()));
    }
    if (effectText.isEmpty()) {
        if (effects.size() == 1) {
            out.effect = effects.first();
            out.effectRow = 0;
        } else {
            out.error = QStringLiteral("effect_id is required: this clip has %1 effects (%2). Pass the catalog id or stack row.")
                            .arg(effects.size())
                            .arg(stackDescription.join(QStringLiteral(", ")));
            return out;
        }
    } else if (effectText.startsWith(QLatin1String("effect:"))) {
        const QString wanted = effectText.mid(7);
        for (int i = 0; i < effects.size() && !out.effect; ++i) {
            Mlt::Properties *asset = effects.at(i)->getAsset();
            if (asset && QString::fromUtf8(asset->get("kdenlive:mcp_id")) == wanted) {
                out.effect = effects.at(i);
                out.effectRow = i;
            }
        }
        if (!out.effect) {
            out.error = QStringLiteral("No effect %1 on this clip. Stack: %2. Use effect_edit/timeline_get to list current effects.")
                            .arg(effectText, stackDescription.join(QStringLiteral(", ")));
            return out;
        }
    } else {
        bool isRow = false;
        const int row = effectText.toInt(&isRow);
        if (isRow) {
            if (row < 0 || row >= effects.size()) {
                out.error = QStringLiteral("effect row %1 is out of range: stack has %2 effects (%3).")
                                .arg(row)
                                .arg(effects.size())
                                .arg(stackDescription.join(QStringLiteral(", ")));
                return out;
            }
            out.effect = effects.at(row);
            out.effectRow = row;
        } else {
            for (int i = 0; i < effects.size() && !out.effect; ++i) {
                if (effects.at(i)->getAssetId() == effectText) {
                    out.effect = effects.at(i);
                    out.effectRow = i;
                }
            }
            if (!out.effect) {
                out.error = QStringLiteral("No effect '%1' on this clip. Stack: %2. Add it with effect_edit first.")
                                .arg(effectText, stackDescription.join(QStringLiteral(", ")));
                return out;
            }
        }
    }

    out.parameter = args.value(QStringLiteral("parameter")).toString().trimmed();
    const QStringList keyframable = keyframableNames(out.effect);
    if (out.parameter.isEmpty()) {
        if (keyframable.size() == 1) {
            out.parameter = keyframable.first();
        } else {
            out.error = QStringLiteral("parameter is required for effect '%1'. Keyframable parameters: %2.")
                            .arg(out.effect->getAssetId(), keyframable.join(QStringLiteral(", ")));
            return out;
        }
    }
    out.paramIndex = out.effect->getParamIndexFromName(out.parameter);
    if (!out.paramIndex.isValid() || !keyframable.contains(out.parameter)) {
        out.error = QStringLiteral("Parameter '%1' is not keyframable on effect '%2'. Keyframable parameters: %3.")
                        .arg(out.parameter, out.effect->getAssetId(), keyframable.join(QStringLiteral(", ")));
        return out;
    }
    return out;
}

std::shared_ptr<KeyframeModelList> keyframeList(const Target &target)
{
    target.effect->prepareKeyframes();
    return target.effect->getKeyframeModel();
}

QString interpolationName(KeyframeType::KeyframeEnum type)
{
    switch (type) {
    case KeyframeType::Discrete:
        return QStringLiteral("hold");
    case KeyframeType::Curve:
    case KeyframeType::CurveSmooth:
        return QStringLiteral("smooth");
    default:
        return QStringLiteral("linear");
    }
}

bool parseInterpolation(const QString &text, KeyframeType::KeyframeEnum &type)
{
    if (text.isEmpty() || text == QLatin1String("linear")) {
        type = KeyframeType::Linear;
    } else if (text == QLatin1String("smooth") || text == QLatin1String("curve")) {
        type = KeyframeType::Curve;
    } else if (text == QLatin1String("hold") || text == QLatin1String("discrete")) {
        type = KeyframeType::Discrete;
    } else {
        return false;
    }
    return true;
}

QJsonArray keyframesJson(const Target &target, const std::shared_ptr<KeyframeModelList> &list)
{
    QJsonArray array;
    if (!list) {
        return array;
    }
    const double fps = pCore->getCurrentFps();
    for (int i = 0; i < list->count(); ++i) {
        const int frame = list->getPosAtIndex(i).frames(fps);
        QJsonObject entry;
        entry.insert(QStringLiteral("frame"), frame);
        entry.insert(QStringLiteral("interpolation"), interpolationName(list->keyframeType(GenTime(frame, fps))));
        const QVariant value = list->getInterpolatedValue(frame, QPersistentModelIndex(target.paramIndex));
        bool ok = false;
        const double number = value.toDouble(&ok);
        if (ok) {
            entry.insert(QStringLiteral("value"), number);
        } else {
            entry.insert(QStringLiteral("value"), value.toString());
        }
        array.append(entry);
    }
    return array;
}

QJsonObject baseResult(const Target &target, const QString &action)
{
    QJsonObject out;
    out.insert(QStringLiteral("action"), action);
    out.insert(QStringLiteral("effect_id"), target.effect->getAssetId());
    out.insert(QStringLiteral("effect_row"), target.effectRow);
    out.insert(QStringLiteral("parameter"), target.parameter);
    out.insert(QStringLiteral("clip_duration_frames"), target.clipDuration);
    return out;
}

bool validateFrame(const Target &target, int frame, const QString &field, QString &error)
{
    if (frame < 0 || (target.clipDuration > 0 && frame >= target.clipDuration)) {
        error = QStringLiteral("%1 %2 is outside the clip: frames are relative to clip start, valid range 0..%3. Pick a frame inside the clip.")
                    .arg(field)
                    .arg(frame)
                    .arg(qMax(0, target.clipDuration - 1));
        return false;
    }
    return true;
}

bool validateValue(const Target &target, double value, QString &error)
{
    if (!std::isfinite(value)) {
        error = QStringLiteral("value must be a finite number for parameter '%1'.").arg(target.parameter);
        return false;
    }
    const QVariant minVar = target.effect->data(target.paramIndex, AssetParameterModel::MinRole);
    const QVariant maxVar = target.effect->data(target.paramIndex, AssetParameterModel::MaxRole);
    const QVariant defVar = target.effect->data(target.paramIndex, AssetParameterModel::DefaultRole);
    bool minOk = false;
    bool maxOk = false;
    const double min = minVar.toDouble(&minOk);
    const double max = maxVar.toDouble(&maxOk);
    if (minOk && maxOk && max > min && (value < min || value > max)) {
        error = QStringLiteral("value %1 is outside the range for parameter '%2' of effect '%3': valid %4..%5, default %6. Retry inside the range.")
                    .arg(value)
                    .arg(target.parameter, target.effect->getAssetId())
                    .arg(min)
                    .arg(max)
                    .arg(defVar.toString());
        return false;
    }
    return true;
}

ToolResult keyframesList(const QJsonObject &args)
{
    Target target = resolveTarget(args);
    if (!target.error.isEmpty()) {
        return ToolResult::error(target.error);
    }
    QJsonObject out = baseResult(target, QStringLiteral("list"));
    out.insert(QStringLiteral("keyframes"), keyframesJson(target, keyframeList(target)));
    out.insert(QStringLiteral("keyframable_parameters"), QJsonArray::fromStringList(keyframableNames(target.effect)));
    return ToolResult::ok(out);
}

ToolResult keyframesMutate(const QJsonObject &args, const QString &action, bool dryRun)
{
    Target target = resolveTarget(args);
    if (!target.error.isEmpty()) {
        return ToolResult::error(target.error);
    }
    auto list = keyframeList(target);
    if (!list) {
        return ToolResult::error(QStringLiteral("Effect '%1' has no keyframe model for parameter '%2'.").arg(target.effect->getAssetId(), target.parameter));
    }
    const double fps = pCore->getCurrentFps();
    QString error;

    if (action == QLatin1String("set")) {
        const int frame = args.value(QStringLiteral("frame")).toInt(-1);
        if (!validateFrame(target, frame, QStringLiteral("frame"), error)) {
            return ToolResult::error(error);
        }
        if (!args.contains(QStringLiteral("value")) || !args.value(QStringLiteral("value")).isDouble()) {
            return ToolResult::error(QStringLiteral("set needs a numeric value for parameter '%1'.").arg(target.parameter));
        }
        const double value = args.value(QStringLiteral("value")).toDouble();
        if (!validateValue(target, value, error)) {
            return ToolResult::error(error);
        }
        KeyframeType::KeyframeEnum type = KeyframeType::Linear;
        if (!parseInterpolation(args.value(QStringLiteral("interpolation")).toString(), type)) {
            return ToolResult::error(QStringLiteral("interpolation must be linear, smooth or hold."));
        }
        QJsonObject out = baseResult(target, action);
        out.insert(QStringLiteral("frame"), frame);
        out.insert(QStringLiteral("value"), value);
        out.insert(QStringLiteral("interpolation"), interpolationName(type));
        out.insert(QStringLiteral("existed"), list->hasKeyframe(frame));
        if (dryRun) {
            out.insert(QStringLiteral("keyframes"), keyframesJson(target, list));
            return ToolResult::ok(out);
        }
        if (!list->hasKeyframe(frame) && !list->addKeyframe(GenTime(frame, fps), type)) {
            return ToolResult::error(QStringLiteral("Could not add a keyframe at frame %1 on '%2'.").arg(frame).arg(target.parameter));
        }
        // Value for this parameter (other keyframable params keep theirs).
        const int ix = list->getIndexForPos(GenTime(frame, fps));
        if (!list->updateKeyframe(GenTime(frame, fps), QVariant(value), ix, QPersistentModelIndex(target.paramIndex))) {
            return ToolResult::error(QStringLiteral("Could not set value %1 at frame %2 on '%3'.").arg(value).arg(frame).arg(target.parameter));
        }
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        if (list->updateKeyframeType(GenTime(frame, fps), int(type), QPersistentModelIndex(target.paramIndex), undo, redo)) {
            pCore->pushUndo(undo, redo, QStringLiteral("Keyframe interpolation"));
        }
        out.insert(QStringLiteral("keyframes"), keyframesJson(target, list));
        return ToolResult::ok(out);
    }

    if (action == QLatin1String("remove")) {
        const int frame = args.value(QStringLiteral("frame")).toInt(-1);
        if (!validateFrame(target, frame, QStringLiteral("frame"), error)) {
            return ToolResult::error(error);
        }
        if (!list->hasKeyframe(frame)) {
            return ToolResult::error(QStringLiteral("No keyframe at frame %1 on '%2'. List first with action \"list\".").arg(frame).arg(target.parameter));
        }
        QJsonObject out = baseResult(target, action);
        out.insert(QStringLiteral("frame"), frame);
        if (!dryRun && !list->removeKeyframe(frame)) {
            return ToolResult::error(QStringLiteral("Could not remove the keyframe at frame %1.").arg(frame));
        }
        out.insert(QStringLiteral("keyframes"), keyframesJson(target, list));
        return ToolResult::ok(out);
    }

    // move
    const int from = args.value(QStringLiteral("frame")).toInt(-1);
    const int to = args.value(QStringLiteral("to_frame")).toInt(-1);
    if (!validateFrame(target, from, QStringLiteral("frame"), error) || !validateFrame(target, to, QStringLiteral("to_frame"), error)) {
        return ToolResult::error(error);
    }
    if (!list->hasKeyframe(from)) {
        return ToolResult::error(QStringLiteral("No keyframe at frame %1 on '%2'. List first with action \"list\".").arg(from).arg(target.parameter));
    }
    if (to != from && list->hasKeyframe(to)) {
        return ToolResult::error(QStringLiteral("A keyframe already exists at to_frame %1; remove it first or pick another frame.").arg(to));
    }
    QJsonObject out = baseResult(target, action);
    out.insert(QStringLiteral("frame"), from);
    out.insert(QStringLiteral("to_frame"), to);
    if (!dryRun && to != from && !list->moveKeyframe(GenTime(from, fps), GenTime(to, fps), true)) {
        return ToolResult::error(QStringLiteral("Could not move the keyframe from %1 to %2.").arg(from).arg(to));
    }
    out.insert(QStringLiteral("keyframes"), keyframesJson(target, list));
    return ToolResult::ok(out);
}

ToolResult keyframesTool(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString(QStringLiteral("list"));
    if (action == QLatin1String("list")) {
        return keyframesList(args);
    }
    if (action != QLatin1String("set") && action != QLatin1String("remove") && action != QLatin1String("move")) {
        return ToolResult::error(QStringLiteral("Unknown keyframes action '%1'; use set, list, remove or move.").arg(action));
    }
    return runMutation(QStringLiteral("keyframes_") + action, args,
                       [args, action](bool dryRun) { return keyframesMutate(args, action, dryRun); });
}

} // namespace

void registerKeyframesWriteTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp({QStringLiteral("set"), QStringLiteral("list"), QStringLiteral("remove"), QStringLiteral("move")},
                               QStringLiteral("set: create/update keyframe at frame with value+interpolation. list: read keyframes. remove: delete at frame. move: frame -> to_frame.")));
    properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
    properties.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("clip:<uuid> from timeline_get. Required.")));
    properties.insert(QStringLiteral("effect_id"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Effect on the clip: catalog id (e.g. \"brightness\"), stack row (\"0\"), or effect:<uuid>. Omit only when the clip has exactly one effect.")));
    properties.insert(QStringLiteral("parameter"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Keyframable parameter name (see list result keyframable_parameters). Omit only when the effect has exactly one.")));
    QJsonObject frame = prop(QStringLiteral("integer"), QStringLiteral("Keyframe frame relative to clip start (0 = first frame). For set/remove/move source."));
    frame.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("frame"), frame);
    QJsonObject toFrame = prop(QStringLiteral("integer"), QStringLiteral("Destination frame for move, relative to clip start."));
    toFrame.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("to_frame"), toFrame);
    properties.insert(QStringLiteral("value"), prop(QStringLiteral("number"), QStringLiteral("Keyframe value for set, in the parameter's own units; out-of-range errors teach the valid range and default.")));
    properties.insert(QStringLiteral("interpolation"),
                      enumProp({QStringLiteral("linear"), QStringLiteral("smooth"), QStringLiteral("hold")},
                               QStringLiteral("Interpolation from this keyframe to the next (default linear).")));
    ToolDef def;
    def.name = QStringLiteral("keyframes");
    def.title = QStringLiteral("Keyframes");
    def.description = QStringLiteral("Set/list/remove/move keyframes on an effect parameter of a timeline clip. Frames are integers relative to clip start; "
                                     "interpolation linear/smooth/hold; values validated against the parameter range. One undo step per mutation; dry_run previews.");
    def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action"), QStringLiteral("clip_id")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), false);
    def.handler = [](const QJsonObject &args) { return keyframesTool(args); };
    registry.addTool(def);
}

} // namespace Mcp
