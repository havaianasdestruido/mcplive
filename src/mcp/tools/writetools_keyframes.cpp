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
#include <QRegularExpression>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <limits>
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
    QStringList keyframable; // sorted; resolved once, reused by list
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
    const auto params = effect->getKeyframableParameters(); // QMap: keys already sorted
    names.reserve(params.size());
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        names.append(it.key());
    }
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
    if (uuid.isNull()) {
        const QList<QUuid> all = doc->getTimelinesUuids();
        if (!all.isEmpty()) {
            uuid = all.first();
        }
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
    effects.reserve(stack->rowCount());
    collectEffects(stack, nullptr, effects);
    if (effects.isEmpty()) {
        out.error = QStringLiteral("Clip %1 has no effects yet. Add one with effect_edit (see effects_catalog), then keyframe its parameters.").arg(clipText);
        return out;
    }
    const QString effectText = args.value(QStringLiteral("effect_id")).toString().trimmed();
    // Only error paths need the stack description; build it lazily instead
    // of formatting one QString per effect on every successful call.
    const auto stackDescription = [&effects]() {
        QStringList parts;
        parts.reserve(effects.size());
        for (int i = 0; i < effects.size(); ++i) {
            parts.append(QStringLiteral("%1:%2").arg(i).arg(effects.at(i)->getAssetId()));
        }
        return parts.join(QStringLiteral(", "));
    };
    if (effectText.isEmpty()) {
        if (effects.size() == 1) {
            out.effect = effects.first();
            out.effectRow = 0;
        } else {
            out.error = QStringLiteral("effect_id is required: this clip has %1 effects (%2). Pass the catalog id or stack row.")
                            .arg(effects.size())
                            .arg(stackDescription());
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
                            .arg(effectText, stackDescription());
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
                                .arg(stackDescription());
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
                                .arg(effectText, stackDescription());
                return out;
            }
        }
    }

    out.parameter = args.value(QStringLiteral("parameter")).toString().trimmed();
    out.keyframable = keyframableNames(out.effect);
    const QStringList &keyframable = out.keyframable;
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
    if (!out.paramIndex.isValid() || !std::binary_search(keyframable.constBegin(), keyframable.constEnd(), out.parameter)) {
        out.error = QStringLiteral("Parameter '%1' is not keyframable on effect '%2'. Keyframable parameters: %3.")
                        .arg(out.parameter, out.effect->getAssetId(), keyframable.join(QStringLiteral(", ")));
        return out;
    }
    return out;
}

std::shared_ptr<KeyframeModelList> keyframeList(const Target &target, bool prepare = true)
{
    // prepareKeyframes() is not a pure read: checkConsistency() re-adds
    // missing keyframes directly, without an undo entry. list and
    // dry_run previews must not mutate, so they only read an already
    // prepared model (null = no keyframes materialized yet).
    if (prepare) {
        target.effect->prepareKeyframes();
    }
    return target.effect->getKeyframeModel();
}

QString interpolationName(KeyframeType::KeyframeEnum type)
{
    switch (type) {
    case KeyframeType::Discrete:
        return QStringLiteral("hold");
    case KeyframeType::Curve:
        return QStringLiteral("smooth");
    case KeyframeType::CurveSmooth:
        return QStringLiteral("smooth_natural");
    case KeyframeType::BounceIn:
        return QStringLiteral("bounce_in");
    case KeyframeType::BounceOut:
        return QStringLiteral("bounce_out");
    case KeyframeType::CubicIn:
        return QStringLiteral("cubic_in");
    case KeyframeType::CubicOut:
        return QStringLiteral("cubic_out");
    case KeyframeType::ExponentialIn:
        return QStringLiteral("exponential_in");
    case KeyframeType::ExponentialOut:
        return QStringLiteral("exponential_out");
    case KeyframeType::CircularIn:
        return QStringLiteral("circular_in");
    case KeyframeType::CircularOut:
        return QStringLiteral("circular_out");
    case KeyframeType::ElasticIn:
        return QStringLiteral("elastic_in");
    case KeyframeType::ElasticOut:
        return QStringLiteral("elastic_out");
    default:
        return QStringLiteral("linear");
    }
}

bool parseInterpolation(const QString &rawText, KeyframeType::KeyframeEnum &type)
{
    const QString text = rawText.trimmed().toLower();
    if (text.isEmpty() || text == QLatin1String("linear")) {
        type = KeyframeType::Linear;
    } else if (text == QLatin1String("smooth") || text == QLatin1String("smooth_loose") || text == QLatin1String("curve")) {
        type = KeyframeType::Curve;
    } else if (text == QLatin1String("smooth_natural") || text == QLatin1String("curve_smooth")) {
        type = KeyframeType::CurveSmooth;
    } else if (text == QLatin1String("hold") || text == QLatin1String("discrete")) {
        type = KeyframeType::Discrete;
    } else if (text == QLatin1String("bounce_in")) {
        type = KeyframeType::BounceIn;
    } else if (text == QLatin1String("bounce_out")) {
        type = KeyframeType::BounceOut;
    } else if (text == QLatin1String("cubic_in")) {
        type = KeyframeType::CubicIn;
    } else if (text == QLatin1String("cubic_out")) {
        type = KeyframeType::CubicOut;
    } else if (text == QLatin1String("exponential_in")) {
        type = KeyframeType::ExponentialIn;
    } else if (text == QLatin1String("exponential_out")) {
        type = KeyframeType::ExponentialOut;
    } else if (text == QLatin1String("circular_in")) {
        type = KeyframeType::CircularIn;
    } else if (text == QLatin1String("circular_out")) {
        type = KeyframeType::CircularOut;
    } else if (text == QLatin1String("elastic_in")) {
        type = KeyframeType::ElasticIn;
    } else if (text == QLatin1String("elastic_out")) {
        type = KeyframeType::ElasticOut;
    } else {
        return false;
    }
    return true;
}

constexpr int kDefaultKeyframeLimit = 1000;
constexpr int kMaxKeyframeLimit = 10000;

void addKeyframesJson(QJsonObject &out, const Target &target, const std::shared_ptr<KeyframeModelList> &list, int offset = 0,
                      int limit = kDefaultKeyframeLimit)
{
    QJsonArray array;
    int total = 0;
    if (list) {
        const double fps = pCore->getCurrentFps();
        const QPersistentModelIndex paramIndex(target.paramIndex);
        // One pass over the ordered positions. The previous loop called
        // getPosAtIndex(i) per keyframe, which copied and sorted all
        // positions every time: O(n^2 log n) plus an unbounded response
        // payload on clips with thousands of keyframes.
        const QList<GenTime> positions = list->getKeyframePositions();
        total = int(positions.size());
        const int begin = qBound(0, offset, total);
        const int end = qMin(total, begin + qBound(1, limit, kMaxKeyframeLimit));
        for (int i = begin; i < end; ++i) {
            const GenTime pos = positions.at(i);
            const int frame = pos.frames(fps);
            QJsonObject entry;
            entry.insert(QStringLiteral("frame"), frame);
            bool ok = false;
            entry.insert(QStringLiteral("interpolation"), interpolationName(list->getKeyframe(pos, &ok).second));
            const QVariant value = list->getInterpolatedValue(frame, paramIndex);
            ok = false;
            const double number = value.toDouble(&ok);
            if (ok && std::isfinite(number)) {
                entry.insert(QStringLiteral("value"), number);
            } else {
                entry.insert(QStringLiteral("value"), value.toString());
            }
            array.append(entry);
        }
        out.insert(QStringLiteral("keyframes_offset"), begin);
    }
    out.insert(QStringLiteral("keyframes"), array);
    out.insert(QStringLiteral("keyframes_total"), total);
    out.insert(QStringLiteral("keyframes_truncated"), total > int(array.size()) + qMax(0, offset));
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

bool parseFrameArg(const QJsonObject &args, const QString &field, int &frame, QString &error)
{
    const QJsonValue raw = args.value(field);
    // QJsonValue::toInt() silently maps 1.9, "10", true and 1e10 to the
    // default, which then read as a bogus "frame -1 outside the clip".
    // Reject non-integer frames explicitly instead.
    if (!args.contains(field) || !raw.isDouble() || !std::isfinite(raw.toDouble()) || std::floor(raw.toDouble()) != raw.toDouble() ||
        raw.toDouble() < double(std::numeric_limits<int>::min()) || raw.toDouble() > double(std::numeric_limits<int>::max())) {
        error = QStringLiteral("%1 must be an integer frame relative to clip start (0 = first frame).").arg(field);
        return false;
    }
    frame = int(raw.toDouble());
    return true;
}

bool validateFrame(const Target &target, int frame, const QString &field, QString &error)
{
    if (target.clipDuration <= 0) {
        error = QStringLiteral("Clip has no playable frames (duration %1), so no keyframe frame is valid.").arg(target.clipDuration);
        return false;
    }
    if (frame < 0 || frame >= target.clipDuration) {
        error = QStringLiteral("%1 %2 is outside the clip: frames are relative to clip start, valid range 0..%3. Pick a frame inside the clip.")
                    .arg(field)
                    .arg(frame)
                    .arg(target.clipDuration - 1);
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
    bool minOk = false;
    bool maxOk = false;
    double min = minVar.toDouble(&minOk);
    double max = maxVar.toDouble(&maxOk);
    // Catalog min/max are display units; keyframe values are raw MLT
    // values (same convention as effect_edit and the parameter model,
    // which divide the bounds by factor). Without this, audiopan
    // "start" (display 0..1000, factor 1000, raw 0..1) accepted a
    // keyframe value of 500 and wrote it straight to MLT.
    bool factorOk = false;
    const double factor = target.effect->data(target.paramIndex, AssetParameterModel::FactorRole).toDouble(&factorOk);
    if (factorOk && std::isfinite(factor) && factor > 0) {
        min /= factor;
        max /= factor;
    }
    // Enforce each finite bound on its own: previously a missing/equal
    // bound (min == max, or only one side defined) disabled all checks.
    const bool belowMin = minOk && std::isfinite(min) && value < min;
    const bool aboveMax = maxOk && std::isfinite(max) && value > max;
    if (belowMin || aboveMax) {
        error = QStringLiteral("value %1 is outside the range for parameter '%2' of effect '%3': valid %4..%5, default %6. Retry inside the range.")
                    .arg(value)
                    .arg(target.parameter, target.effect->getAssetId())
                    .arg(minOk && std::isfinite(min) ? QString::number(min, 'g', 10) : QStringLiteral("-inf"))
                    .arg(maxOk && std::isfinite(max) ? QString::number(max, 'g', 10) : QStringLiteral("inf"))
                    .arg(target.effect->data(target.paramIndex, AssetParameterModel::DefaultRole).toString());
        return false;
    }
    return true;
}

ParamType targetParamType(const Target &target)
{
    return target.effect->data(target.paramIndex, AssetParameterModel::TypeRole).value<ParamType>();
}

bool isRectType(ParamType type)
{
    return type == ParamType::AnimatedRect || type == ParamType::AnimatedFakeRect || type == ParamType::Geometry;
}

bool isPointType(ParamType type)
{
    return type == ParamType::AnimatedPoint || type == ParamType::AnimatedFakePoint;
}

/** Validate a rect/point string value; on success @p normalized holds the
 *  canonical space-separated form handed to the keyframe model.
 *  QString::toDouble() accepts "nan"/"inf", so finiteness and magnitude
 *  must be checked explicitly: a NaN rect poisons MLT geometry and
 *  1e308 overflows the int rects downstream. String values are only
 *  accepted for rect/point parameters -- accepting them for numeric
 *  parameters bypassed range validation entirely ("99999 8888" on
 *  brightness). Complement to effect_edit's rect validation (a05):
 *  catalog values may carry "%" components, keyframe values are the
 *  resolved numeric form, so no percent suffix here. */
bool validateStringValue(const Target &target, const QString &text, QString &normalized, QString &error)
{
    const ParamType type = targetParamType(target);
    if (type == ParamType::Color) {
        // The core parses color keyframes with toUInt(..., 0), so a raw
        // "#RRGGBB" would silently become 0 (transparent black). Accept
        // the documented hex form and convert to 0xAARRGGBB.
        static const QRegularExpression colorRe(QStringLiteral("^#([0-9a-fA-F]{6}|[0-9a-fA-F]{8})$"));
        const QString trimmed = text.trimmed();
        if (!colorRe.match(trimmed).hasMatch()) {
            error = QStringLiteral("color value for '%1' must be \"#RRGGBB\" or \"#AARRGGBB\", not \"%2\".").arg(target.parameter, text);
            return false;
        }
        const QString hex = trimmed.mid(1).toUpper();
        normalized = QStringLiteral("0x") + (hex.size() == 6 ? QStringLiteral("FF") + hex : hex);
        return true;
    }
    if (type == ParamType::Roto_spline) {
        error = QStringLiteral("Parameter '%1' is a roto spline; keyframing it via MCP is not supported yet.").arg(target.parameter);
        return false;
    }
    if (!isRectType(type) && !isPointType(type)) {
        error = QStringLiteral("Parameter '%1' of '%2' is numeric: pass value as a JSON number, not the string \"%3\".")
                    .arg(target.parameter, target.effect->getAssetId(), text);
        return false;
    }
    static const QRegularExpression whitespace(QStringLiteral("\\s+"));
    const QStringList parts = text.trimmed().split(whitespace, Qt::SkipEmptyParts);
    const bool countOk = isRectType(type) ? (parts.size() == 4 || parts.size() == 5) : (parts.size() == 2);
    if (!countOk) {
        error = isRectType(type)
                    ? QStringLiteral("rect value for '%1' must be \"x y width height opacity\" (4-5 numbers, opacity optional).").arg(target.parameter)
                    : QStringLiteral("point value for '%1' must be \"x y\" (2 numbers).").arg(target.parameter);
        return false;
    }
    constexpr double kMaxCoordinate = 1000000.0;
    QStringList out;
    out.reserve(parts.size());
    for (int i = 0; i < parts.size(); ++i) {
        bool ok = false;
        const double v = parts.at(i).toDouble(&ok);
        if (!ok || !std::isfinite(v) || std::abs(v) > kMaxCoordinate) {
            error = QStringLiteral("value component '%1' for '%2' must be a finite number within +/-%3 pixels.")
                        .arg(parts.at(i), target.parameter)
                        .arg(kMaxCoordinate);
            return false;
        }
        if (isRectType(type) && (i == 2 || i == 3) && v <= 0) {
            error = QStringLiteral("rect value for '%1': width/height must be > 0 pixels (got %2). Retry with a value like \"0 0 100 100 0.5\".")
                        .arg(target.parameter)
                        .arg(v);
            return false;
        }
        if (isRectType(type) && i == 4 && (v < 0 || v > 1)) {
            error = QStringLiteral("rect value for '%1': opacity must be 0..1 (got %2). Retry with a value like \"0 0 100 100 0.5\".")
                        .arg(target.parameter)
                        .arg(v);
            return false;
        }
        out.append(QString::number(v, 'g', 10));
    }
    normalized = out.join(QLatin1Char(' '));
    return true;
}

ToolResult keyframesList(const QJsonObject &args)
{
    Target target = resolveTarget(args);
    if (!target.error.isEmpty()) {
        return ToolResult::error(target.error);
    }
    int offset = 0;
    int limit = kDefaultKeyframeLimit;
    QString error;
    if (args.contains(QStringLiteral("offset")) && (!parseFrameArg(args, QStringLiteral("offset"), offset, error) || offset < 0)) {
        return ToolResult::error(QStringLiteral("offset must be an integer >= 0."));
    }
    if (args.contains(QStringLiteral("limit")) &&
        (!parseFrameArg(args, QStringLiteral("limit"), limit, error) || limit < 1 || limit > kMaxKeyframeLimit)) {
        return ToolResult::error(QStringLiteral("limit must be an integer 1..%1.").arg(kMaxKeyframeLimit));
    }
    QJsonObject out = baseResult(target, QStringLiteral("list"));
    addKeyframesJson(out, target, keyframeList(target, false), offset, limit);
    out.insert(QStringLiteral("keyframable_parameters"), QJsonArray::fromStringList(target.keyframable));
    return ToolResult::ok(out);
}

ToolResult keyframesMutate(const QJsonObject &args, const QString &action, bool dryRun)
{
    Target target = resolveTarget(args);
    if (!target.error.isEmpty()) {
        return ToolResult::error(target.error);
    }
    auto list = keyframeList(target, !dryRun);
    if (!list && !dryRun) {
        return ToolResult::error(QStringLiteral("Effect '%1' has no keyframe model for parameter '%2'.").arg(target.effect->getAssetId(), target.parameter));
    }
    const double fps = pCore->getCurrentFps();
    QString error;

    if (action == QLatin1String("set")) {
        int frame = -1;
        if (!parseFrameArg(args, QStringLiteral("frame"), frame, error) || !validateFrame(target, frame, QStringLiteral("frame"), error)) {
            return ToolResult::error(error);
        }
        // Phase 8: rect/point parameters (qtblend rect "x y w h opacity",
        // rotate_anchor "x y") take a string value; numeric parameters
        // keep the number path with range validation.
        const QJsonValue rawValue = args.value(QStringLiteral("value"));
        const bool stringValue = rawValue.isString();
        if (!args.contains(QStringLiteral("value")) || (!rawValue.isDouble() && !stringValue)) {
            return ToolResult::error(QStringLiteral("set needs a numeric value (or a string like \"x y w h opacity\" for rect parameters) for parameter '%1'.").arg(target.parameter));
        }
        const double value = rawValue.toDouble();
        QString normalizedString;
        if (stringValue) {
            if (!validateStringValue(target, rawValue.toString(), normalizedString, error)) {
                return ToolResult::error(error);
            }
        } else if (targetParamType(target) == ParamType::Color || targetParamType(target) == ParamType::Roto_spline ||
                   isRectType(targetParamType(target)) || isPointType(targetParamType(target))) {
            return ToolResult::error(
                QStringLiteral("Parameter '%1' is a %2: pass value as a string \"%3\", not a bare number.")
                    .arg(target.parameter,
                         targetParamType(target) == ParamType::Color ? QStringLiteral("color")
                         : targetParamType(target) == ParamType::Roto_spline ? QStringLiteral("roto spline (not supported via MCP yet)")
                         : isRectType(targetParamType(target)) ? QStringLiteral("rect")
                                                               : QStringLiteral("point"),
                         targetParamType(target) == ParamType::Color ? QStringLiteral("#RRGGBB")
                         : isRectType(targetParamType(target)) ? QStringLiteral("x y width height opacity")
                                                               : QStringLiteral("x y")));
        } else if (!validateValue(target, value, error)) {
            return ToolResult::error(error);
        }
        KeyframeType::KeyframeEnum type = KeyframeType::Linear;
        if (args.contains(QStringLiteral("interpolation")) && !args.value(QStringLiteral("interpolation")).isString()) {
            return ToolResult::error(QStringLiteral("interpolation must be a string: linear, smooth, smooth_natural, hold or an easing variant."));
        }
        if (!parseInterpolation(args.value(QStringLiteral("interpolation")).toString(), type)) {
            return ToolResult::error(QStringLiteral("interpolation must be linear, smooth, smooth_natural, hold, bounce_in/out, cubic_in/out, exponential_in/out, circular_in/out or elastic_in/out."));
        }
        QJsonObject out = baseResult(target, action);
        out.insert(QStringLiteral("frame"), frame);
        out.insert(QStringLiteral("value"), stringValue ? QJsonValue(normalizedString) : QJsonValue(value));
        out.insert(QStringLiteral("interpolation"), interpolationName(type));
        const bool existed = list && list->hasKeyframe(frame);
        out.insert(QStringLiteral("existed"), existed);
        if (dryRun) {
            addKeyframesJson(out, target, list);
            return ToolResult::ok(out);
        }
        const GenTime pos(frame, fps);
        const QPersistentModelIndex paramIndex(target.paramIndex);
        if (!existed && !list->addKeyframe(pos, type)) {
            return ToolResult::error(QStringLiteral("Could not add a keyframe at frame %1 on '%2'.").arg(frame).arg(target.parameter));
        }
        // Value for this parameter (other keyframable params keep theirs).
        const int ix = list->getIndexForPos(pos);
        const QVariant variantValue = stringValue ? QVariant(normalizedString) : QVariant(value);
        if (!list->updateKeyframe(pos, variantValue, ix, paramIndex) || !list->hasKeyframe(frame)) {
            // Returning an error rolls the whole macro back, including a
            // keyframe addKeyframe() just created.
            return ToolResult::error(QStringLiteral("Could not set value at frame %1 on '%2'.").arg(frame).arg(target.parameter));
        }
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        if (!list->updateKeyframeType(pos, int(type), paramIndex, undo, redo)) {
            // Push the composed undo even on partial failure so the macro
            // rollback also reverts parameters whose type already changed.
            pCore->pushUndo(undo, redo, QStringLiteral("Keyframe interpolation"));
            return ToolResult::error(
                QStringLiteral("Could not set interpolation %1 at frame %2 on '%3'; the change was rolled back.").arg(interpolationName(type)).arg(frame).arg(target.parameter));
        }
        pCore->pushUndo(undo, redo, QStringLiteral("Keyframe interpolation"));
        addKeyframesJson(out, target, list);
        return ToolResult::ok(out);
    }

    if (action == QLatin1String("remove")) {
        int frame = -1;
        if (!parseFrameArg(args, QStringLiteral("frame"), frame, error) || !validateFrame(target, frame, QStringLiteral("frame"), error)) {
            return ToolResult::error(error);
        }
        if (!list || !list->hasKeyframe(frame)) {
            return ToolResult::error(QStringLiteral("No keyframe at frame %1 on '%2'. List first with action \"list\".").arg(frame).arg(target.parameter));
        }
        QJsonObject out = baseResult(target, action);
        out.insert(QStringLiteral("frame"), frame);
        if (!dryRun && (!list->removeKeyframe(frame) || list->hasKeyframe(frame))) {
            return ToolResult::error(QStringLiteral("Could not remove the keyframe at frame %1; the change was rolled back.").arg(frame));
        }
        addKeyframesJson(out, target, list);
        return ToolResult::ok(out);
    }

    // move
    int from = -1;
    int to = -1;
    if (!parseFrameArg(args, QStringLiteral("frame"), from, error) || !parseFrameArg(args, QStringLiteral("to_frame"), to, error) ||
        !validateFrame(target, from, QStringLiteral("frame"), error) || !validateFrame(target, to, QStringLiteral("to_frame"), error)) {
        return ToolResult::error(error);
    }
    if (!list || !list->hasKeyframe(from)) {
        return ToolResult::error(QStringLiteral("No keyframe at frame %1 on '%2'. List first with action \"list\".").arg(from).arg(target.parameter));
    }
    if (to != from && list && list->hasKeyframe(to)) {
        return ToolResult::error(QStringLiteral("A keyframe already exists at to_frame %1; remove it first or pick another frame.").arg(to));
    }
    QJsonObject out = baseResult(target, action);
    out.insert(QStringLiteral("frame"), from);
    out.insert(QStringLiteral("to_frame"), to);
    if (!dryRun && to != from &&
        (!list->moveKeyframe(GenTime(from, fps), GenTime(to, fps), true) || !list->hasKeyframe(to) || list->hasKeyframe(from))) {
        return ToolResult::error(QStringLiteral("Could not move the keyframe from %1 to %2; the change was rolled back.").arg(from).arg(to));
    }
    addKeyframesJson(out, target, list);
    return ToolResult::ok(out);
}

ToolResult keyframesTool(const QJsonObject &args)
{
    if (args.contains(QStringLiteral("action")) && !args.value(QStringLiteral("action")).isString()) {
        return ToolResult::error(QStringLiteral("action must be a string: set, list, remove or move."));
    }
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
                               QStringLiteral("set: create/update keyframe at frame with value+interpolation. list: read keyframes (paginated with limit/offset; responses cap the "
                               "echoed keyframes and report keyframes_total/keyframes_truncated). remove: delete at frame (needs confirm_token; dry_run does not). "
                               "move: frame -> to_frame (to_frame must be free).")));
    properties.insert(QStringLiteral("sequence_id"), prop(QStringLiteral("string"), QStringLiteral("sequence:<uuid>; omit for the active sequence.")));
    properties.insert(QStringLiteral("clip_id"), prop(QStringLiteral("string"), QStringLiteral("clip:<uuid> from timeline_get. Required.")));
    properties.insert(QStringLiteral("effect_id"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Effect on the clip: catalog id (e.g. \"brightness\"), stack row (\"0\"), or effect:<uuid>. Omit only when the clip has exactly one effect.")));
    properties.insert(QStringLiteral("parameter"),
                      prop(QStringLiteral("string"),
                           QStringLiteral("Keyframable parameter name (see list result keyframable_parameters). Omit only when the effect has exactly one. Color parameters take "
                                          "\"#RRGGBB\"/\"#AARRGGBB\" values; roto spline parameters are not supported via MCP.")));
    QJsonObject frame = prop(QStringLiteral("integer"),
                             QStringLiteral("Keyframe frame relative to clip start, 0..clip duration-1 (0 = first frame). Required for set/remove/move source."));
    frame.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("frame"), frame);
    QJsonObject toFrame = prop(QStringLiteral("integer"),
                               QStringLiteral("Destination frame for move, relative to clip start, 0..clip duration-1; must not already hold a keyframe (moving onto itself is a no-op)."));
    toFrame.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("to_frame"), toFrame);
    properties.insert(QStringLiteral("value"),
                      QJsonObject{{QStringLiteral("type"), QJsonArray{QStringLiteral("number"), QStringLiteral("string")}},
                                  {QStringLiteral("description"),
                                   QStringLiteral("Keyframe value for set. Numeric parameters: a finite number in raw MLT units (not display units) - a string never bypasses the range "
                                                  "check. Rect parameters: \"x y width height opacity\" (4-5 whitespace-separated numbers, width/height > 0, opacity 0..1, components "
                                                  "within +/-1000000 px); point parameters: \"x y\"; color parameters: \"#RRGGBB\" or \"#AARRGGBB\". Out-of-range errors teach the "
                                                  "valid range and default.")}});
    QJsonObject offsetProp = prop(QStringLiteral("integer"), QStringLiteral("list: skip this many keyframes (pagination)."));
    offsetProp.insert(QStringLiteral("minimum"), 0);
    properties.insert(QStringLiteral("offset"), offsetProp);
    QJsonObject limitProp = prop(QStringLiteral("integer"), QStringLiteral("list: max keyframes returned (default 1000, max 10000); keyframes_total/keyframes_truncated report the full count."));
    limitProp.insert(QStringLiteral("minimum"), 1);
    limitProp.insert(QStringLiteral("maximum"), kMaxKeyframeLimit);
    properties.insert(QStringLiteral("limit"), limitProp);
    properties.insert(QStringLiteral("interpolation"),
                      enumProp({QStringLiteral("linear"), QStringLiteral("smooth"), QStringLiteral("smooth_loose"), QStringLiteral("smooth_natural"), QStringLiteral("hold"), QStringLiteral("bounce_in"), QStringLiteral("bounce_out"), QStringLiteral("cubic_in"), QStringLiteral("cubic_out"), QStringLiteral("exponential_in"), QStringLiteral("exponential_out"), QStringLiteral("circular_in"), QStringLiteral("circular_out"), QStringLiteral("elastic_in"), QStringLiteral("elastic_out")},
                               QStringLiteral("Interpolation from this keyframe to the next (default linear).")));
    ToolDef def;
    def.name = QStringLiteral("keyframes");
    def.title = QStringLiteral("Keyframes");
    def.description = QStringLiteral("Set/list/remove/move keyframes on an effect parameter of a timeline clip. Frames are integers relative to clip start; "
                                     "interpolation linear/smooth/smooth_natural/hold/easing variants; values validated against the parameter range. One undo step per mutation; dry_run previews.");
    def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action"), QStringLiteral("clip_id")});
    def.annotations.insert(QStringLiteral("readOnlyHint"), false);
    def.annotations.insert(QStringLiteral("destructiveHint"), true); // remove needs confirm_token
    def.handler = [](const QJsonObject &args) { return keyframesTool(args); };
    registry.addTool(def);
}

} // namespace Mcp
