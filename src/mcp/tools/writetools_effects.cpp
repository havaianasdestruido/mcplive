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
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QJsonDocument>
#include <QDomElement>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QPair>
#include <QVariant>
#include <QVector>
#include <QUuid>

#include <cmath>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

constexpr const char *kMcpIdProperty = "kdenlive:mcp_id";

// Strict argument typing: QJsonValue::toString()/toDouble()/toBool()
// silently map wrong-typed values to ""/0/false, which turned e.g.
// sequence_id:123 into "mutate the active sequence", enabled:"false"
// into "disable", and params:"level=99" into "add with defaults".
bool stringArg(const QJsonObject &args, const QString &name, QString &out, QString &error)
{
    out.clear();
    if (!args.contains(name)) {
        return true;
    }
    if (!args.value(name).isString()) {
        error = QStringLiteral("%1 must be a string. Nothing was mutated; fix the argument type and retry.").arg(name);
        return false;
    }
    out = args.value(name).toString().trimmed();
    return true;
}

bool intArg(const QJsonObject &args, const QString &name, int &out, QString &error)
{
    out = -1;
    if (!args.contains(name)) {
        return true;
    }
    const QJsonValue value = args.value(name);
    const double v = value.toDouble();
    if (!value.isDouble() || !std::isfinite(v) || std::floor(v) != v || v < -2147483648.0 || v > 2147483647.0) {
        error = QStringLiteral("%1 must be an integer. Nothing was mutated; fix the argument type and retry.").arg(name);
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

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
    QString sequenceId;
    if (!stringArg(args, QStringLiteral("sequence_id"), sequenceId, out.error)) {
        return out;
    }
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
    QString clipText;
    QString trackText;
    if (!stringArg(args, prefix + QStringLiteral("clip_id"), clipText, out.error) ||
        !stringArg(args, prefix + QStringLiteral("track_id"), trackText, out.error)) {
        return out;
    }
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
    const bool hasUuid = !uuid.isEmpty() && !QUuid(uuid).isNull();
    out.insert(QStringLiteral("effect_id"),
               mintId && !hasUuid ? QJsonValue(mintEffectId(item))
                                  : (hasUuid ? QJsonValue(QString(QLatin1String("effect:") + uuid)) : QJsonValue::Null));
    const QString catalogId = item->getAssetId();
    out.insert(QStringLiteral("catalog_id"), catalogId);
    auto &repo = EffectsRepository::get();
    // getName() asserts/throws for ids outside the repository (custom or
    // built-in stack entries); exists() is a hash lookup.
    out.insert(QStringLiteral("name"), repo && repo->exists(catalogId) ? repo->getName(catalogId) : catalogId);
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
    QString idText;
    if (!stringArg(args, QStringLiteral("effect_id"), idText, error)) {
        return false;
    }
    int indexRow = -1;
    const bool hasIndex = args.contains(QStringLiteral("index"));
    if (hasIndex && !intArg(args, QStringLiteral("index"), indexRow, error)) {
        return false;
    }
    if (!idText.isEmpty()) {
        QString uuid = idText;
        if (uuid.startsWith(QLatin1String("effect:"))) {
            uuid = uuid.mid(7);
        }
        // Minted ids are lowercase without braces; accept the same
        // uuid in upper case / braced form instead of stale_id.
        const QUuid parsed(uuid);
        if (!parsed.isNull()) {
            uuid = parsed.toString(QUuid::WithoutBraces);
        }
        for (int r = 0; r < stack->rowCount(); ++r) {
            const QString stored = effectUuid(effectAt(stack, r));
            const QUuid storedParsed(stored);
            if (stored == uuid || (!storedParsed.isNull() && storedParsed.toString(QUuid::WithoutBraces) == uuid)) {
                if (hasIndex && indexRow != r) {
                    error = QStringLiteral("effect_id '%1' is at index %2, not index %3. Pass only one of effect_id/index, or make them agree. "
                                           "Nothing was mutated.")
                                .arg(idText)
                                .arg(r)
                                .arg(indexRow);
                    return false;
                }
                row = r;
                return true;
            }
        }
        error = QStringLiteral("effect_id '%1' is not in this stack (stale_id: it may have been removed, or belong to another clip/track). "
                               "Call effect_edit action list on the target for current effect ids, or address by index.")
                    .arg(idText);
        return false;
    }
    if (hasIndex) {
        row = indexRow;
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

struct CatalogParams {
    std::vector<ParamDef> defs;
    QHash<QString, int> byName; // name -> index into defs (first wins)
};

/** Parsed catalog parameter definitions for @p catalogId, cached.
 *  EffectsRepository::getXml() deep-clones the catalog DOM node on every
 *  call, and the walk below re-parses every attribute and re-splits every
 *  paramlist; validating a handful of params used to pay that per call
 *  (up to 4x in one set_color). Built-in catalog XML never changes after
 *  repository init, so it is cached by catalog id and the cache is
 *  consulted before getXml(). Custom/template-custom effects can be
 *  reloaded from disk (reloadCustom), so they bypass the cache and keep
 *  the old re-parse behaviour. */
std::shared_ptr<const CatalogParams> catalogParams(const QString &catalogId)
{
    static const auto empty = std::make_shared<const CatalogParams>();
    auto &repo = EffectsRepository::get();
    if (!repo || !repo->exists(catalogId)) {
        return empty;
    }
    const AssetListType::AssetType type = repo->getType(catalogId);
    const bool cacheable = type != AssetListType::Custom && type != AssetListType::CustomAudio && type != AssetListType::TemplateCustom
        && type != AssetListType::TemplateCustomAudio;
    static QHash<QString, std::shared_ptr<const CatalogParams>> cache;
    static QMutex cacheMutex;
    if (cacheable) {
        QMutexLocker locker(&cacheMutex);
        const auto cached = cache.constFind(catalogId);
        if (cached != cache.constEnd()) {
            return cached.value();
        }
    }
    auto parsed = std::make_shared<CatalogParams>();
    const QDomElement xml = repo->getXml(catalogId);
    const QDomNodeList nodes = xml.elementsByTagName(QStringLiteral("parameter"));
    parsed->defs.reserve(static_cast<size_t>(nodes.count()));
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
        // The core only scales by a positive factor (FactorRole users
        // guard factor > 0); a negative/non-finite factor would flip
        // displayMin/displayMax and reject (or admit) everything.
        // Non-numeric factors ("%width", "100 100") fall back to 1.
        if (!ok || !std::isfinite(def.factor) || def.factor <= 0) {
            def.factor = 1;
        }
        // Bounds that parse to nan/inf are not bounds.
        def.hasMin = def.hasMin && std::isfinite(def.min);
        def.hasMax = def.hasMax && std::isfinite(def.max);
        def.defaultValue = el.attribute(QStringLiteral("default"));
        const QString list = el.attribute(QStringLiteral("paramlist"));
        if (!list.isEmpty()) {
            def.listValues = list.split(QLatin1Char(';'));
        }
        const QString names = el.attribute(QStringLiteral("paramlistdisplay"));
        if (!names.isEmpty()) {
            def.listNames = names.split(QLatin1Char(','));
        }
        if (!parsed->byName.contains(def.name)) {
            parsed->byName.insert(def.name, static_cast<int>(parsed->defs.size()));
        }
        parsed->defs.push_back(std::move(def));
    }
    if (cacheable) {
        QMutexLocker locker(&cacheMutex);
        cache.insert(catalogId, parsed);
    }
    return parsed;
}

const ParamDef *findParam(const CatalogParams &catalog, const QString &name)
{
    const auto it = catalog.byName.constFind(name);
    return it == catalog.byName.constEnd() ? nullptr : &catalog.defs[static_cast<size_t>(it.value())];
}

QString validParamsText(const CatalogParams &catalog)
{
    QStringList parts;
    parts.reserve(static_cast<qsizetype>(catalog.defs.size()));
    for (const ParamDef &def : catalog.defs) {
        parts.append(def.describe());
    }
    return parts.isEmpty() ? QStringLiteral("(no editable parameters)") : parts.join(QStringLiteral("; "));
}

/** Validate one user value against its catalog definition; on success
 *  @p mltValue is the string handed to AssetParameterModel::setParameter. */
bool validateParamValue(const QString &catalogId, const CatalogParams &catalog, const QString &name, const QJsonValue &value, QString &mltValue, QString &error)
{
    const ParamDef *def = findParam(catalog, name);
    if (def == nullptr) {
        error = QStringLiteral("Effect '%1' has no parameter '%2'. Valid parameters: %3. Fix the name (or drop it) and retry.")
                    .arg(catalogId, name, validParamsText(catalog));
        return false;
    }
    const QString &type = def->type;
    // Fixed/hidden/readonly parameters are owned by the effect itself
    // (AssetParameterModel keeps fixed params out of the editable rows);
    // multiswitch/filterjob/effectbuttons encode composite state in the
    // name/value that a raw string would corrupt. Refuse them instead
    // of forwarding an unchecked string to MLT.
    if (type == QLatin1String("fixed") || type == QLatin1String("hidden") || type == QLatin1String("readonly") ||
        type == QLatin1String("multiswitch") || type == QLatin1String("filterjob") || type == QLatin1String("effectbuttons")) {
        error = QStringLiteral("Parameter '%1' of '%2' has type %3 and is not directly editable. Valid parameters: %4.")
                    .arg(name, catalogId, type, validParamsText(catalog));
        return false;
    }
    // Every numeric catalog type must be here: anything missing falls
    // through to the string branch below, where "999999"/"nan" would
    // bypass the catalog range entirely. "constant" alone is ~1/3 of
    // the shipped catalog (769 of 2413 parameters in data/effects).
    const bool numeric = type == QLatin1String("double") || type == QLatin1String("float") || type == QLatin1String("constant") ||
                         type == QLatin1String("integer") || type == QLatin1String("animated") || type == QLatin1String("colorwheel") ||
                         type == QLatin1String("position") || type == QLatin1String("keyframe") || type == QLatin1String("simplekeyframe");
    if (numeric) {
        if (!value.isDouble()) {
            error = QStringLiteral("Parameter '%1' of '%2' must be a number: %3. Retry with a JSON number in that range.")
                        .arg(name, catalogId, def->describe());
            return false;
        }
        const double v = value.toDouble();
        // A missing/unparseable bound (max="%width") must not admit
        // 1e308 into MLT geometry/audio math; cap unbounded sides.
        // A paramlist on a numeric parameter is an enumeration.
        const bool enumerated = !def->listValues.isEmpty() && !def->listValues.contains(QString::number(v, 'g', 10));
        const bool unboundedExtreme = (!def->hasMin && v < -10000000.0) || (!def->hasMax && v > 10000000.0);
        const bool nonInteger = type == QLatin1String("integer") && std::floor(v) != v;
        if (!std::isfinite(v) || enumerated || unboundedExtreme || nonInteger || (def->hasMin && v < def->displayMin()) ||
            (def->hasMax && v > def->displayMax())) {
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
    if (type == QLatin1String("list") || type == QLatin1String("listdependency")) {
        QString candidate;
        if (value.isDouble() && std::isfinite(value.toDouble())) {
            candidate = QString::number(value.toDouble(), 'g', 10);
        } else if (value.isString()) {
            candidate = value.toString();
            const int byName = def->listNames.indexOf(candidate);
            if (byName >= 0 && byName < def->listValues.size()) {
                candidate = def->listValues.at(byName);
            }
        }
        if (candidate.isEmpty() || (!def->listValues.isEmpty() && !def->listValues.contains(candidate))) {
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
    const bool rectLike = type == QLatin1String("animatedrect") || type == QLatin1String("rect") || type == QLatin1String("geometry") ||
                          type == QLatin1String("fakerect") || type == QLatin1String("animatedfakerect");
    const bool pointLike = type == QLatin1String("point") || type == QLatin1String("fakepoint") || type == QLatin1String("animatedpoint") ||
                           type == QLatin1String("animatedfakepoint");
    if (rectLike || pointLike) {
        const QString text = value.isString() ? value.toString().trimmed() : QString();
        static const QRegularExpression whitespace(QStringLiteral("\\s+"));
        const QStringList parts = text.split(whitespace, Qt::SkipEmptyParts);
        // QString::toDouble() accepts "nan"/"inf" (ok=true): without
        // finiteness/magnitude checks a rect string poisons MLT
        // geometry. Components past opacity were forwarded unchecked.
        // Fake rects/points may carry "%" components (catalog defaults
        // like "0 0 100% 100%"); the suffix is kept, the number checked.
        const bool percentOk = type.startsWith(QLatin1String("fake")) || type.startsWith(QLatin1String("animatedfake"));
        bool valid = value.isString() && (pointLike ? parts.size() == 2 : (parts.size() == 4 || parts.size() == 5));
        QStringList normalized;
        for (int i = 0; valid && i < parts.size(); ++i) {
            QString token = parts.at(i);
            const bool percent = percentOk && token.endsWith(QLatin1Char('%'));
            if (percent) {
                token.chop(1);
            }
            bool ok = false;
            const double v = token.toDouble(&ok);
            valid = ok && std::isfinite(v) && std::abs(v) <= 1000000.0 && (pointLike || i < 2 || i > 3 || v > 0) && (pointLike || i < 4 || (v >= 0 && v <= 1));
            if (valid) {
                normalized.append(QString::number(v, 'g', 10) + (percent ? QStringLiteral("%") : QString()));
            }
        }
        if (!valid) {
            error = QStringLiteral("Parameter '%1' of '%2' is a %3: pass \"%4\" with finite numbers%5, not '%6'. "
                                   "Tip: effect_edit action set_transform takes x/y/width/height/opacity/rotation as separate numbers.")
                        .arg(name, catalogId, pointLike ? QStringLiteral("point") : QStringLiteral("rectangle"),
                             pointLike ? QStringLiteral("x y") : QStringLiteral("x y width height opacity"),
                             pointLike ? QString() : QStringLiteral(" (width/height > 0, opacity 0..1)"), text);
            return false;
        }
        mltValue = normalized.join(QLatin1Char(' '));
        return true;
    }
    if (type == QLatin1String("roto-spline")) {
        // Stored as JSON {"<frame>": [[[x,y],[x,y],[x,y]], ...]} (or a bare
        // spline array); coordinates are frame-relative (0..1 is the frame).
        // Unvalidated, coordinates around 1e6 segfault melt and >=1000 hang
        // it for minutes per frame; garbage silently renders unmasked
        // (a26-masks). Empty string is the catalog default (no mask yet).
        if (!value.isString()) {
            error = QStringLiteral("Parameter '%1' of '%2' is a roto spline: pass the JSON spline string.").arg(name, catalogId);
            return false;
        }
        const QString text = value.toString().trimmed();
        if (!text.isEmpty()) {
            QJsonParseError parseError;
            const QJsonDocument doc = QJsonDocument::fromJson(text.toUtf8(), &parseError);
            auto validSpline = [](const QJsonValue &v) {
                if (!v.isArray() || v.toArray().size() > 10000) {
                    return false;
                }
                for (const QJsonValue &point : v.toArray()) {
                    if (!point.isArray() || point.toArray().size() != 3) {
                        return false;
                    }
                    for (const QJsonValue &tuple : point.toArray()) {
                        if (!tuple.isArray() || tuple.toArray().size() != 2) {
                            return false;
                        }
                        for (const QJsonValue &coord : tuple.toArray()) {
                            // 10 = 10x frame size: generous off-screen room,
                            // still far below MLT's hang/crash magnitudes.
                            if (!coord.isDouble() || !std::isfinite(coord.toDouble()) || std::abs(coord.toDouble()) > 10.0) {
                                return false;
                            }
                        }
                    }
                }
                return true;
            };
            bool valid = parseError.error == QJsonParseError::NoError && (doc.isArray() ? validSpline(QJsonValue(doc.array())) : doc.isObject());
            if (valid && doc.isObject()) {
                for (auto it = doc.object().constBegin(); it != doc.object().constEnd(); ++it) {
                    bool frameOk = false;
                    it.key().toInt(&frameOk);
                    if (!frameOk || !validSpline(it.value())) {
                        valid = false;
                        break;
                    }
                }
            }
            if (!valid) {
                error = QStringLiteral("Parameter '%1' of '%2' must be a roto spline JSON object like "
                                       "{\"0\": [[[x,y],[x,y],[x,y]]]} (3 handles of [x,y] per point, finite coordinates within -10..10), or empty.")
                            .arg(name, catalogId);
                return false;
            }
        }
        mltValue = text;
        return true;
    }
    // Known string-ish types only. An unrecognized catalog type must
    // fail closed: paramTypeFromStr() defaults unknown types to
    // Double in the core, so forwarding a raw string for one is the
    // range bypass this validation exists to prevent.
    static const QStringList stringTypes = {QStringLiteral("url"),       QStringLiteral("urllist"),  QStringLiteral("keywords"),
                                            QStringLiteral("fontfamily"), QStringLiteral("curve"),   QStringLiteral("av_curve"),
                                            QStringLiteral("bezier_spline"), QStringLiteral("roto-spline"), QStringLiteral("gradient_editor"),
                                            QStringLiteral("wipe"),      QStringLiteral("text"),     QStringLiteral("string")};
    if (!stringTypes.contains(type)) {
        error = QStringLiteral("Parameter '%1' of '%2' has unsupported type %3 and cannot be set through effect_edit. Valid parameters: %4.")
                    .arg(name, catalogId, type, validParamsText(catalog));
        return false;
    }
    if (!value.isString()) {
        error = QStringLiteral("Parameter '%1' of '%2' has type %3 and takes a string value (default %4). Retry with a JSON string.")
                    .arg(name, catalogId, type, def->defaultValue);
        return false;
    }
    const QString text = value.toString();
    // Curve/spline payloads are numeric token soup parsed downstream
    // with toDouble(), which accepts nan/inf; refuse those tokens and
    // unbounded payloads instead of poisoning the filter.
    static const QRegularExpression nonFiniteToken(QStringLiteral("(^|[^a-zA-Z])(nan|inf|infinity)([^a-zA-Z]|$)"), QRegularExpression::CaseInsensitiveOption);
    if (text.size() > 200000 || nonFiniteToken.match(text).hasMatch()) {
        error = QStringLiteral("Parameter '%1' of '%2' (%3) must be at most 200000 characters and contain only finite numbers; nan/inf tokens are refused.")
                    .arg(name, catalogId, type);
        return false;
    }
    mltValue = text;
    return true;
}

/** Validate a params object; returns name -> MLT string pairs. */
bool validateParams(const QString &catalogId, const QJsonObject &params, std::vector<std::pair<QString, QString>> &out, QString &error)
{
    if (params.isEmpty()) {
        return true; // nothing to validate: skip the catalog entirely
    }
    const std::shared_ptr<const CatalogParams> catalog = catalogParams(catalogId);
    out.reserve(out.size() + static_cast<size_t>(params.size()));
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        QString mltValue;
        if (!validateParamValue(catalogId, *catalog, it.key(), it.value(), mltValue, error)) {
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
    before.reserve(params.size());
    for (const auto &pair : params) {
        // Capture the pre-call value once per name: with a duplicated
        // name (possible from a preset file) capturing before every
        // set made undo restore an intermediate value, not the original.
        bool seen = false;
        for (const auto &captured : before) {
            seen = seen || captured.first == pair.first;
        }
        if (!seen) {
            before.emplace_back(pair.first, item->getParam(pair.first));
        }
        item->setParameter(pair.first, pair.second);
    }
    Fun undo = [item, before]() {
        for (auto it = before.rbegin(); it != before.rend(); ++it) {
            item->setParameter(it->first, it->second);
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

/** Validate preset-file values before applyParams. Presets are plain
 *  JSON on disk (GUI store): names/values were forwarded to
 *  setParameter unchecked, so a hand-edited preset could write
 *  unknown parameters or nan/out-of-range values that params
 *  validation would refuse. Keyframe strings ("0=1;25=2") are checked
 *  segment by segment against the same catalog rules. */
bool validatePresetParams(const QString &catalogId, const QVector<QPair<QString, QVariant>> &loaded,
                          std::vector<std::pair<QString, QString>> &out, QString &error)
{
    const std::shared_ptr<const CatalogParams> catalog = catalogParams(catalogId);
    static const QRegularExpression nonFiniteToken(QStringLiteral("(^|[^a-zA-Z])(nan|inf|infinity)([^a-zA-Z]|$)"),
                                                   QRegularExpression::CaseInsensitiveOption);
    for (const auto &pair : loaded) {
        const QString name = pair.first.trimmed();
        const QString text = pair.second.toString();
        const ParamDef *def = findParam(*catalog, name);
        if (name.isEmpty() || def == nullptr) {
            error = QStringLiteral("Preset for '%1' contains unknown parameter '%2'; refusing to apply it. Valid parameters: %3. "
                                   "Fix or re-save the preset, then retry. Nothing was mutated.")
                        .arg(catalogId, pair.first, validParamsText(*catalog));
            return false;
        }
        if (text.size() > 200000 || nonFiniteToken.match(text).hasMatch()) {
            error = QStringLiteral("Preset value for '%1' of '%2' is oversized or contains nan/inf; refusing to apply it. Nothing was mutated.")
                        .arg(name, catalogId);
            return false;
        }
        // Fixed/hidden values ride along in GUI presets; they are the
        // effect's own state, already screened for nan/inf above.
        if (def->type == QLatin1String("fixed") || def->type == QLatin1String("hidden") || def->type == QLatin1String("readonly")) {
            out.emplace_back(name, text);
            continue;
        }
        QString mltValue;
        QString valueError;
        if (validateParamValue(catalogId, *catalog, name, QJsonValue::fromVariant(pair.second), mltValue, valueError)) {
            out.emplace_back(name, mltValue);
            continue;
        }
        // Keyframed form: frame=value segments (value may itself be a
        // rect/color). Validate each segment value, keep the string.
        bool keyframed = text.contains(QLatin1Char('='));
        if (keyframed) {
            for (const QString &segment : text.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                const int eq = segment.lastIndexOf(QLatin1Char('='));
                const QString segmentValue = eq >= 0 ? segment.mid(eq + 1).trimmed() : QString();
                bool segmentOk = false;
                const double numericValue = segmentValue.toDouble(&segmentOk);
                QString segmentMlt;
                QString segmentError;
                if (segmentOk && std::isfinite(numericValue)) {
                    segmentOk = validateParamValue(catalogId, *catalog, name, QJsonValue(numericValue), segmentMlt, segmentError);
                } else {
                    segmentOk = validateParamValue(catalogId, *catalog, name, QJsonValue(segmentValue), segmentMlt, segmentError) ||
                                QRegularExpression(QStringLiteral("^0x[0-9a-fA-F]{6,8}$")).match(segmentValue).hasMatch();
                }
                if (!segmentOk) {
                    keyframed = false;
                    break;
                }
            }
        }
        if (!keyframed) {
            error = QStringLiteral("Preset value for '%1' of '%2' is invalid (%3); refusing to apply the preset. Nothing was mutated.")
                        .arg(name, catalogId, valueError);
            return false;
        }
        out.emplace_back(name, text);
    }
    return true;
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
    QString action;
    QString actionError;
    if (!stringArg(args, QStringLiteral("action"), action, actionError)) {
        return ToolResult::error(actionError);
    }

    static const QStringList knownActions = {QStringLiteral("list"),       QStringLiteral("add"),        QStringLiteral("update"),
                                             QStringLiteral("remove"),     QStringLiteral("reorder"),    QStringLiteral("copy"),
                                             QStringLiteral("preset_list"), QStringLiteral("preset_apply"), QStringLiteral("preset_save"),
                                             QStringLiteral("set_transform"), QStringLiteral("set_color")};
    if (!knownActions.contains(action)) {
        return ToolResult::error(QStringLiteral("Unknown action '%1'. Use one of: %2. Nothing was mutated.").arg(action, knownActions.join(QStringLiteral(", "))));
    }

    // Read actions bypass runMutation so read-only clients can inspect.
    if (action == QLatin1String("list") || action == QLatin1String("preset_list")) {
        const ResolvedTimeline timeline = resolveTimeline(args);
        if (!timeline.error.isEmpty()) {
            return ToolResult::error(timeline.error);
        }
        TimelineItemModel &model = *timeline.model;
        if (action == QLatin1String("preset_list")) {
            QString catalogId;
            QString catalogError;
            if (!stringArg(args, QStringLiteral("catalog_id"), catalogId, catalogError)) {
                return ToolResult::error(catalogError);
            }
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
                // savePreset writes an array of {name: [...]} objects;
                // the object form is the legacy layout loadPreset also
                // accepts. Reading only the object form listed nothing
                // for every GUI-saved preset.
                const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
                if (doc.isArray()) {
                    for (const QJsonValue &entry : doc.array()) {
                        for (const QString &key : entry.toObject().keys()) {
                            presets.append(key);
                        }
                    }
                } else {
                    for (const QString &key : doc.object().keys()) {
                        presets.append(key);
                    }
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
            QString error;
            QString catalogId;
            if (!stringArg(args, QStringLiteral("catalog_id"), catalogId, error)) {
                return ToolResult::error(error);
            }
            if (catalogId.isEmpty()) {
                return ToolResult::error(QStringLiteral("catalog_id is required for action add (e.g. \"brightness\"). Use effects_catalog action list/query to discover ids."));
            }
            if (!repo->exists(catalogId)) {
                return ToolResult::error(QStringLiteral("No effect with catalog_id '%1' in the catalog. Use effects_catalog action list (optionally with query) to find valid ids, then retry.").arg(catalogId));
            }
            std::vector<std::pair<QString, QString>> params;
            if (args.contains(QStringLiteral("params")) && !args.value(QStringLiteral("params")).isObject()) {
                return ToolResult::error(QStringLiteral("params must be an object of parameter values by name; nothing was added."));
            }
            if (!validateParams(catalogId, args.value(QStringLiteral("params")).toObject(), params, error)) {
                return ToolResult::error(error);
            }
            out.insert(QStringLiteral("catalog_id"), catalogId);
            out.insert(QStringLiteral("name"), repo->getName(catalogId));
            if (dryRun) {
                out.insert(QStringLiteral("would_add"), true);
                out.insert(QStringLiteral("valid_parameters"), validParamsText(*catalogParams(catalogId)));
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
            if (!item || item->getAssetId() != catalogId) {
                // Params would silently land nowhere (group entry) or
                // on a different effect; error so the macro rolls the
                // add back instead of reporting a false success.
                return ToolResult::error(QStringLiteral("Adding '%1' did not produce that effect at the top of the stack; the add was rolled back. "
                                                        "Re-read effect_edit list and retry.")
                                             .arg(catalogId));
            }
            applyParams(item, params, QStringLiteral("Set effect parameters"));
            QJsonArray effects = stackJson(target.stack, true);
            out.insert(QStringLiteral("effect"), effects.at(row));
            out.insert(QStringLiteral("effects"), effects);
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
                for (const QString &field :
                     {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("width"), QStringLiteral("height"), QStringLiteral("opacity"),
                      QStringLiteral("rotation")}) {
                    if (args.contains(field) && (!args.value(field).isDouble() || !std::isfinite(args.value(field).toDouble()) ||
                                                  std::abs(args.value(field).toDouble()) > 1000000.0)) {
                        return ToolResult::error(
                            QStringLiteral("%1 must be a finite JSON number within +/-1000000 (pixels, or degrees for rotation). Nothing was mutated.").arg(field));
                    }
                }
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
                        const double parsed[4] = {parts.at(0).toDouble(), parts.at(1).toDouble(), parts.at(2).toDouble(), parts.at(3).toDouble()};
                        double *slots[4] = {&x, &y, &w, &h};
                        for (int i = 0; i < 4; ++i) {
                            if (std::isfinite(parsed[i]) && std::abs(parsed[i]) <= 1000000.0) {
                                *slots[i] = parsed[i];
                            }
                        }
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
                                         QStringList{QString::number(x, 'g', 10), QString::number(y, 'g', 10), QString::number(w, 'g', 10),
                                                     QString::number(h, 'g', 10), QString::number(opacity, 'g', 10)}
                                             .join(QLatin1Char(' ')));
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
            if (args.contains(QStringLiteral("params")) && !args.value(QStringLiteral("params")).isObject()) {
                return ToolResult::error(QStringLiteral("params must be an object of parameter values by name; nothing was mutated."));
            }
            if (args.contains(QStringLiteral("enabled")) && !args.value(QStringLiteral("enabled")).isBool()) {
                return ToolResult::error(QStringLiteral("enabled must be a boolean (true/false); nothing was mutated."));
            }
            if (!validateParams(item->getAssetId(), args.value(QStringLiteral("params")).toObject(), params, error)) {
                return ToolResult::error(error);
            }
            const bool hasEnabled = args.contains(QStringLiteral("enabled"));
            if (params.empty() && !hasEnabled) {
                return ToolResult::error(QStringLiteral("update needs params and/or enabled. Valid parameters for '%1': %2.")
                                             .arg(item->getAssetId(), validParamsText(*catalogParams(item->getAssetId()))));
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
            const int rowsBeforeRemove = target.stack->rowCount();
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
            if (target.stack->rowCount() >= rowsBeforeRemove) {
                return ToolResult::error(QStringLiteral("The editor did not remove that effect; the call was rolled back. Re-read effect_edit list and retry."));
            }
            out.insert(QStringLiteral("removed"), true);
            out.insert(QStringLiteral("effects"), stackJson(target.stack, true));
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("reorder")) {
            if (!args.contains(QStringLiteral("to_index"))) {
                return ToolResult::error(QStringLiteral("to_index is required for reorder (0..%1). Effects apply top to bottom; index 0 runs first.").arg(target.stack->rowCount() - 1));
            }
            int to = -1;
            if (!intArg(args, QStringLiteral("to_index"), to, error)) {
                return ToolResult::error(error);
            }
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
            const QString movingUuid = effectUuid(item);
            const QString movingCatalog = item ? item->getAssetId() : QString();
            if (to != row) {
                // moveEffectByRow takes an insertion index in the pre-move
                // list (final row is destRow-1 when moving down), not the
                // final row: translate, or moving down lands one row short
                // and the last row is unreachable.
                target.stack->moveEffectByRow(to > row ? to + 1 : to, row);
            }
            const auto landed = effectAt(target.stack, to);
            const bool landedOk = item ? (landed && (movingUuid.isEmpty() ? landed->getAssetId() == movingCatalog : effectUuid(landed) == movingUuid))
                                       : landed == nullptr;
            if (!landedOk) {
                return ToolResult::error(QStringLiteral("The editor did not move that effect to index %1; the call was rolled back. Re-read effect_edit list and retry.").arg(to));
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
            const bool copyOk = source && dest.stack->copyEffect(source, dest.state);
            // Copying a built-in effect onto a stack that already has it
            // merges the parameters into the existing effect instead of
            // adding a row, so an unchanged row count is not a refusal.
            const bool mergedBuiltin = copyOk && dest.stack->rowCount() <= before && item && item->isBuiltIn();
            if (!copyOk || (dest.stack->rowCount() <= before && !mergedBuiltin)) {
                return ToolResult::error(QStringLiteral("The editor refused to copy this effect to the destination %1. Audio/video kind mismatch is the usual cause; "
                                                        "check effects_catalog isAudio against the destination kind and retry.")
                                             .arg(dest.kind));
            }
            QJsonArray effects = stackJson(dest.stack, true);
            if (!mergedBuiltin) {
                const int newRow = dest.stack->rowCount() - 1;
                const auto copied = effectAt(dest.stack, newRow);
                if (item && (!copied || copied->getAssetId() != item->getAssetId())) {
                    return ToolResult::error(QStringLiteral("Copying did not produce '%1' on the destination; the call was rolled back. Re-read effect_edit list and retry.")
                                                 .arg(item->getAssetId()));
                }
                if (copied) {
                    mintEffectId(copied, true); // never share the source identity
                }
                out.insert(QStringLiteral("effect"), effects.at(newRow));
            }
            out.insert(QStringLiteral("merged_into_existing_builtin"), mergedBuiltin);
            out.insert(QStringLiteral("effects"), effects);
            return ToolResult::ok(out);
        }

        if (action == QLatin1String("preset_apply") || action == QLatin1String("preset_save")) {
            if (!item) {
                return ToolResult::error(QStringLiteral("That stack entry is an effect group; presets apply to single effects. Pick an effect index from effect_edit list."));
            }
            QString presetName;
            if (!stringArg(args, QStringLiteral("preset_name"), presetName, error)) {
                return ToolResult::error(error);
            }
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
            if (!validatePresetParams(item->getAssetId(), loaded, params, error)) {
                return ToolResult::error(error);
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
