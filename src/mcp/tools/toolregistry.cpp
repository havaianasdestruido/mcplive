/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "toolregistry.h"

#include <QJsonArray>
#include <QJsonValue>
#include <QRegularExpression>
#include <QStringList>

#include <cmath>
#include <utility>

namespace Mcp
{

ToolResult ToolResult::ok(QJsonObject s)
{
    ToolResult result;
    result.structured = std::move(s);
    result.isError = false;
    return result;
}

ToolResult ToolResult::error(QString message, QJsonObject s)
{
    ToolResult result;
    result.structured = std::move(s);
    result.isError = true;
    result.errorText = std::move(message);
    return result;
}

namespace
{

// ---------------------------------------------------------------------------
// Argument validation against the tool's inputSchema.
//
// Deliberately a pragmatic subset of JSON Schema, covering what mcplive
// tool schemas actually declare: type (incl. union arrays), required,
// properties, additionalProperties (false or a schema), enum, const,
// minimum/maximum/exclusiveMinimum/exclusiveMaximum, minLength/maxLength,
// pattern, items (single schema or tuple), minItems/maxItems and
// minProperties/maxProperties. Combinators (allOf/anyOf/oneOf/not),
// $ref, format, multipleOf and uniqueItems are NOT validated; schemas
// must not rely on them for correctness, handlers re-check anything
// safety-critical. Unknown keywords are ignored, never an error, so
// schemas may carry annotations this validator does not know.
//
// Every problem found is collected (not just the first) and reported
// with the field path, what was expected, what was received and how to
// fix it, because the reader is usually a model that can self-correct
// in one round trip if told everything at once.
// ---------------------------------------------------------------------------

QString jsonTypeName(const QJsonValue &value)
{
    switch (value.type()) {
    case QJsonValue::Null:
        return QStringLiteral("null");
    case QJsonValue::Bool:
        return QStringLiteral("boolean");
    case QJsonValue::Double: {
        const double d = value.toDouble();
        if (std::isfinite(d) && std::floor(d) == d) {
            return QStringLiteral("integer");
        }
        return QStringLiteral("number");
    }
    case QJsonValue::String:
        return QStringLiteral("string");
    case QJsonValue::Array:
        return QStringLiteral("array");
    case QJsonValue::Object:
        return QStringLiteral("object");
    case QJsonValue::Undefined:
    default:
        return QStringLiteral("undefined");
    }
}

// Compact JSON rendering of a received value, truncated so a huge
// argument cannot flood the error message.
QString describeValue(const QJsonValue &value)
{
    QString rendered;
    if (value.isString()) {
        rendered = QStringLiteral("\"%1\"").arg(value.toString());
    } else if (value.isArray()) {
        // Never serialize a whole (possibly huge) container just to
        // truncate it for an error message.
        rendered = QStringLiteral("[%1 items]").arg(value.toArray().size());
    } else if (value.isObject()) {
        rendered = QStringLiteral("{%1 properties}").arg(value.toObject().size());
    } else if (value.isBool()) {
        rendered = value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    } else if (value.isNull() || value.isUndefined()) {
        rendered = QStringLiteral("null");
    } else {
        rendered = QString::number(value.toDouble(), 'g', 15);
    }
    constexpr int maxLength = 80;
    if (rendered.size() > maxLength) {
        rendered = rendered.left(maxLength - 3) + QStringLiteral("...");
    }
    return QStringLiteral("%1 %2").arg(jsonTypeName(value), rendered);
}

// Human summary of what a schema expects, e.g. "integer between 1 and
// 500" or "string, one of: \"info\", \"settings\"".
QString describeSchema(const QJsonObject &schema)
{
    QStringList parts;

    const QJsonValue typeValue = schema.value(QLatin1String("type"));
    if (typeValue.isString()) {
        parts << typeValue.toString();
    } else if (typeValue.isArray()) {
        QStringList types;
        for (const QJsonValue &entry : typeValue.toArray()) {
            if (entry.isString()) {
                types << entry.toString();
            }
        }
        if (!types.isEmpty()) {
            parts << types.join(QStringLiteral(" or "));
        }
    }

    const QJsonValue enumValue = schema.value(QLatin1String("enum"));
    if (enumValue.isArray() && !enumValue.toArray().isEmpty()) {
        QStringList allowed;
        for (const QJsonValue &entry : enumValue.toArray()) {
            allowed << describeValue(entry).section(QLatin1Char(' '), 1);
        }
        parts << QStringLiteral("one of: %1").arg(allowed.join(QStringLiteral(", ")));
    }

    const bool hasMin = schema.contains(QLatin1String("minimum"));
    const bool hasMax = schema.contains(QLatin1String("maximum"));
    if (hasMin && hasMax) {
        parts << QStringLiteral("between %1 and %2")
                     .arg(QString::number(schema.value(QLatin1String("minimum")).toDouble(), 'g', 15),
                          QString::number(schema.value(QLatin1String("maximum")).toDouble(), 'g', 15));
    } else if (hasMin) {
        parts << QStringLiteral(">= %1").arg(QString::number(schema.value(QLatin1String("minimum")).toDouble(), 'g', 15));
    } else if (hasMax) {
        parts << QStringLiteral("<= %1").arg(QString::number(schema.value(QLatin1String("maximum")).toDouble(), 'g', 15));
    }
    if (schema.value(QLatin1String("exclusiveMinimum")).isDouble()) {
        parts << QStringLiteral("> %1").arg(QString::number(schema.value(QLatin1String("exclusiveMinimum")).toDouble(), 'g', 15));
    }
    if (schema.value(QLatin1String("exclusiveMaximum")).isDouble()) {
        parts << QStringLiteral("< %1").arg(QString::number(schema.value(QLatin1String("exclusiveMaximum")).toDouble(), 'g', 15));
    }
    if (schema.contains(QLatin1String("minLength"))) {
        parts << QStringLiteral("at least %1 characters").arg(schema.value(QLatin1String("minLength")).toInt());
    }
    if (schema.contains(QLatin1String("maxLength"))) {
        parts << QStringLiteral("at most %1 characters").arg(schema.value(QLatin1String("maxLength")).toInt());
    }

    if (parts.isEmpty()) {
        return QStringLiteral("any value");
    }
    return parts.join(QStringLiteral(", "));
}

bool matchesType(const QString &type, const QJsonValue &value)
{
    if (type == QLatin1String("string")) {
        return value.isString();
    }
    if (type == QLatin1String("boolean")) {
        return value.isBool();
    }
    if (type == QLatin1String("object")) {
        return value.isObject();
    }
    if (type == QLatin1String("array")) {
        return value.isArray();
    }
    if (type == QLatin1String("null")) {
        return value.isNull();
    }
    if (type == QLatin1String("number")) {
        return value.isDouble();
    }
    if (type == QLatin1String("integer")) {
        if (!value.isDouble()) {
            return false;
        }
        const double d = value.toDouble();
        return std::isfinite(d) && std::floor(d) == d;
    }
    // Unknown type name in the schema: do not reject values because of a
    // schema bug; the handler still sees the raw argument.
    return true;
}

// Hostile-argument caps (Phase 7 fuzz_args): schemas rarely declare
// maxLength/maxItems, so the validator itself bounds what a handler can
// be handed. A schema may raise a cap by declaring a larger limit.
constexpr int kMaxErrors = 50;
constexpr int kMaxDepth = 32;
constexpr int kMaxStringLength = 262144;
constexpr int kMaxArrayItems = 10000;
constexpr int kMaxObjectProperties = 10000;

void validateValue(const QString &path, const QJsonObject &schema, const QJsonValue &value, QStringList &errors, int depth = 0);

void validateObject(const QString &path, const QJsonObject &schema, const QJsonObject &object, QStringList &errors, int depth)
{
    const QJsonObject properties = schema.value(QLatin1String("properties")).toObject();

    const QJsonValue requiredValue = schema.value(QLatin1String("required"));
    if (requiredValue.isArray()) {
        for (const QJsonValue &entry : requiredValue.toArray()) {
            if (!entry.isString()) {
                continue;
            }
            const QString field = entry.toString();
            if (!object.contains(field)) {
                const QJsonObject fieldSchema = properties.value(field).toObject();
                errors << QStringLiteral("missing required field '%1%2' (expected %3). Fix: add \"%2\" to the arguments.")
                              .arg(path.isEmpty() ? QString() : path + QLatin1Char('.'), field, describeSchema(fieldSchema));
            }
        }
    }

    if (schema.contains(QLatin1String("minProperties")) && object.size() < schema.value(QLatin1String("minProperties")).toInt()) {
        errors << QStringLiteral("field '%1' must have at least %2 properties, got %3. Fix: add more properties.")
                      .arg(path.isEmpty() ? QStringLiteral("(root)") : path)
                      .arg(schema.value(QLatin1String("minProperties")).toInt())
                      .arg(object.size());
    }
    if (schema.contains(QLatin1String("maxProperties")) && object.size() > schema.value(QLatin1String("maxProperties")).toInt()) {
        errors << QStringLiteral("field '%1' must have at most %2 properties, got %3. Fix: remove properties.")
                      .arg(path.isEmpty() ? QStringLiteral("(root)") : path)
                      .arg(schema.value(QLatin1String("maxProperties")).toInt())
                      .arg(object.size());
    }

    if (object.size() > kMaxObjectProperties) {
        errors << QStringLiteral("field '%1' has too many properties: %2 (limit %3). Fix: remove properties.")
                      .arg(path.isEmpty() ? QStringLiteral("(root)") : path)
                      .arg(object.size())
                      .arg(kMaxObjectProperties);
        return;
    }
    const QJsonValue additional = schema.value(QLatin1String("additionalProperties"));
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        const QString fieldPath = path.isEmpty() ? it.key() : path + QLatin1Char('.') + it.key();
        if (properties.contains(it.key())) {
            validateValue(fieldPath, properties.value(it.key()).toObject(), it.value(), errors, depth + 1);
        } else if (additional.isBool() && !additional.toBool()) {
            QStringList allowed = properties.keys();
            allowed.sort();
            errors << QStringLiteral("unknown field '%1'. Fix: remove it; allowed fields are: %2.")
                          .arg(fieldPath, allowed.isEmpty() ? QStringLiteral("(none)") : allowed.join(QStringLiteral(", ")));
        } else if (additional.isObject()) {
            validateValue(fieldPath, additional.toObject(), it.value(), errors, depth + 1);
        }
        // additionalProperties absent or true: anything goes.
    }
}

void validateArray(const QString &path, const QJsonObject &schema, const QJsonArray &array, QStringList &errors, int depth)
{
    if (schema.contains(QLatin1String("minItems")) && array.size() < schema.value(QLatin1String("minItems")).toInt()) {
        errors << QStringLiteral("field '%1' must contain at least %2 items, got %3. Fix: add more items.")
                      .arg(path)
                      .arg(schema.value(QLatin1String("minItems")).toInt())
                      .arg(array.size());
    }
    if (schema.contains(QLatin1String("maxItems")) && array.size() > schema.value(QLatin1String("maxItems")).toInt()) {
        errors << QStringLiteral("field '%1' must contain at most %2 items, got %3. Fix: pass fewer items.")
                      .arg(path)
                      .arg(schema.value(QLatin1String("maxItems")).toInt())
                      .arg(array.size());
    }

    const int declaredMaxItems = schema.value(QLatin1String("maxItems")).toInt();
    if (array.size() > qMax(kMaxArrayItems, declaredMaxItems)) {
        errors << QStringLiteral("field '%1' has too many items: %2 (limit %3). Fix: pass fewer items.")
                      .arg(path)
                      .arg(array.size())
                      .arg(qMax(kMaxArrayItems, declaredMaxItems));
        return;
    }
    const QJsonValue items = schema.value(QLatin1String("items"));
    if (items.isObject()) {
        const QJsonObject itemSchema = items.toObject();
        for (qsizetype i = 0; i < array.size() && errors.size() < kMaxErrors; ++i) {
            validateValue(QStringLiteral("%1[%2]").arg(path).arg(i), itemSchema, array.at(i), errors, depth + 1);
        }
    } else if (items.isArray()) {
        // Tuple form: per-index schemas; extra items rejected only when
        // additionalItems is explicitly false.
        const QJsonArray tuple = items.toArray();
        for (qsizetype i = 0; i < array.size() && i < tuple.size(); ++i) {
            validateValue(QStringLiteral("%1[%2]").arg(path).arg(i), tuple.at(i).toObject(), array.at(i), errors, depth + 1);
        }
        const QJsonValue additionalItems = schema.value(QLatin1String("additionalItems"));
        if (array.size() > tuple.size() && additionalItems.isBool() && !additionalItems.toBool()) {
            errors << QStringLiteral("field '%1' must contain at most %2 items, got %3. Fix: pass fewer items.").arg(path).arg(tuple.size()).arg(array.size());
        }
    }
}

void validateValue(const QString &path, const QJsonObject &schema, const QJsonValue &value, QStringList &errors, int depth)
{
    if (errors.size() >= kMaxErrors) {
        return; // error budget: one hostile call must not flood the reply
    }
    if (depth > kMaxDepth) {
        errors << QStringLiteral("field '%1' is nested more than %2 levels deep. Fix: flatten the value.")
                      .arg(path.isEmpty() ? QStringLiteral("(root)") : path)
                      .arg(kMaxDepth);
        return;
    }
    if (schema.isEmpty()) {
        return;
    }
    const QString shownPath = path.isEmpty() ? QStringLiteral("(root)") : path;

    // const / enum apply regardless of type.
    if (schema.contains(QLatin1String("const")) && value != schema.value(QLatin1String("const"))) {
        errors << QStringLiteral("field '%1' must be exactly %2, got %3. Fix: pass %2.")
                      .arg(shownPath, describeValue(schema.value(QLatin1String("const"))), describeValue(value));
        return;
    }
    const QJsonValue enumValue = schema.value(QLatin1String("enum"));
    if (enumValue.isArray() && !enumValue.toArray().isEmpty()) {
        bool found = false;
        for (const QJsonValue &entry : enumValue.toArray()) {
            if (value == entry) {
                found = true;
                break;
            }
        }
        if (!found) {
            errors << QStringLiteral("field '%1' must be %2, got %3. Fix: pass one of the allowed values.")
                          .arg(shownPath, describeSchema(schema), describeValue(value));
            return;
        }
    }

    // Type gate: on mismatch, report once and do not descend, so the
    // caller is not buried in follow-on errors about a value of the
    // wrong shape entirely.
    const QJsonValue typeValue = schema.value(QLatin1String("type"));
    if (typeValue.isString() || typeValue.isArray()) {
        QStringList types;
        if (typeValue.isString()) {
            types << typeValue.toString();
        } else {
            for (const QJsonValue &entry : typeValue.toArray()) {
                if (entry.isString()) {
                    types << entry.toString();
                }
            }
        }
        bool matches = types.isEmpty();
        for (const QString &type : types) {
            if (matchesType(type, value)) {
                matches = true;
                break;
            }
        }
        if (!matches) {
            errors << QStringLiteral("field '%1' must be %2, got %3. Fix: pass a value of the expected type.")
                          .arg(shownPath, describeSchema(schema), describeValue(value));
            return;
        }
    }

    if (value.isDouble()) {
        const double d = value.toDouble();
        if (!std::isfinite(d)) {
            errors << QStringLiteral("field '%1' must be a finite number, got %2. Fix: pass a finite value.")
                          .arg(shownPath, describeValue(value));
            return;
        }
        const bool integerSchema = typeValue.isString() && typeValue.toString() == QLatin1String("integer");
        if (integerSchema && (d < -2147483648.0 || d > 2147483647.0)) {
            errors << QStringLiteral("field '%1' must fit in a 32-bit integer, got %2. Fix: pass a value between -2147483648 and 2147483647.")
                          .arg(shownPath, describeValue(value));
            return;
        }
        if (schema.contains(QLatin1String("minimum")) && d < schema.value(QLatin1String("minimum")).toDouble()) {
            errors << QStringLiteral("field '%1' must be %2, got %3. Fix: increase the value.")
                          .arg(shownPath, describeSchema(schema), describeValue(value));
        }
        if (schema.contains(QLatin1String("maximum")) && d > schema.value(QLatin1String("maximum")).toDouble()) {
            errors << QStringLiteral("field '%1' must be %2, got %3. Fix: decrease the value.")
                          .arg(shownPath, describeSchema(schema), describeValue(value));
        }
        if (schema.value(QLatin1String("exclusiveMinimum")).isDouble() && d <= schema.value(QLatin1String("exclusiveMinimum")).toDouble()) {
            errors << QStringLiteral("field '%1' must be %2, got %3. Fix: increase the value.")
                          .arg(shownPath, describeSchema(schema), describeValue(value));
        }
        if (schema.value(QLatin1String("exclusiveMaximum")).isDouble() && d >= schema.value(QLatin1String("exclusiveMaximum")).toDouble()) {
            errors << QStringLiteral("field '%1' must be %2, got %3. Fix: decrease the value.")
                          .arg(shownPath, describeSchema(schema), describeValue(value));
        }
    }

    if (value.isString()) {
        const QString text = value.toString();
        if (schema.contains(QLatin1String("minLength")) && text.size() < schema.value(QLatin1String("minLength")).toInt()) {
            errors << QStringLiteral("field '%1' must be %2, got string of %3 characters. Fix: pass a longer string.")
                          .arg(shownPath, describeSchema(schema))
                          .arg(text.size());
        }
        if (schema.contains(QLatin1String("maxLength")) && text.size() > schema.value(QLatin1String("maxLength")).toInt()) {
            errors << QStringLiteral("field '%1' must be %2, got string of %3 characters. Fix: pass a shorter string.")
                          .arg(shownPath, describeSchema(schema))
                          .arg(text.size());
        }
        const int declaredMaxLength = schema.value(QLatin1String("maxLength")).toInt();
        if (text.size() > qMax(kMaxStringLength, declaredMaxLength)) {
            errors << QStringLiteral("field '%1' is too long: %2 characters (limit %3). Fix: pass a shorter string.")
                          .arg(shownPath)
                          .arg(text.size())
                          .arg(qMax(kMaxStringLength, declaredMaxLength));
        }
        const QJsonValue pattern = schema.value(QLatin1String("pattern"));
        if (pattern.isString()) {
            const QRegularExpression regex(pattern.toString());
            // An invalid pattern is a schema bug, not a caller error.
            if (regex.isValid() && !regex.match(text).hasMatch()) {
                errors << QStringLiteral("field '%1' must match pattern %2, got %3. Fix: pass a string matching the pattern.")
                              .arg(shownPath, pattern.toString(), describeValue(value));
            }
        }
    }

    if (value.isObject()) {
        validateObject(path, schema, value.toObject(), errors, depth);
    }
    if (value.isArray()) {
        validateArray(shownPath, schema, value.toArray(), errors, depth);
    }
}

} // namespace

void ToolRegistry::addTool(ToolDef def)
{
    for (ToolDef &existing : m_tools) {
        if (existing.name == def.name) {
            existing = std::move(def);
            return;
        }
    }
    m_tools.push_back(std::move(def));
}

void ToolRegistry::addResource(ResourceDef def)
{
    for (ResourceDef &existing : m_resources) {
        if (existing.uri == def.uri) {
            existing = std::move(def);
            return;
        }
    }
    m_resources.push_back(std::move(def));
}

void ToolRegistry::addResourceTemplate(ResourceTemplateDef def)
{
    for (ResourceTemplateDef &existing : m_resourceTemplates) {
        if (existing.uriTemplate == def.uriTemplate) {
            existing = std::move(def);
            return;
        }
    }
    m_resourceTemplates.push_back(std::move(def));
}

const std::vector<ResourceTemplateDef> &ToolRegistry::resourceTemplates() const
{
    return m_resourceTemplates;
}

const ResourceTemplateDef *ToolRegistry::findResourceTemplate(const QString &uri) const
{
    for (const ResourceTemplateDef &tmpl : m_resourceTemplates) {
        if (tmpl.matches && tmpl.matches(uri)) {
            return &tmpl;
        }
    }
    return nullptr;
}

const std::vector<ToolDef> &ToolRegistry::tools() const
{
    return m_tools;
}

const ToolDef *ToolRegistry::findTool(const QString &name) const
{
    for (const ToolDef &tool : m_tools) {
        if (tool.name == name) {
            return &tool;
        }
    }
    return nullptr;
}

const std::vector<ResourceDef> &ToolRegistry::resources() const
{
    return m_resources;
}

const ResourceDef *ToolRegistry::findResource(const QString &uri) const
{
    for (const ResourceDef &resource : m_resources) {
        if (resource.uri == uri) {
            return &resource;
        }
    }
    return nullptr;
}

std::optional<ToolResult> ToolRegistry::callTool(const QString &name, const QJsonObject &args) const
{
    const ToolDef *tool = findTool(name);
    if (!tool) {
        return std::nullopt;
    }
    if (!tool->handler) {
        return ToolResult::error(QStringLiteral("Tool '%1' is registered without a handler and cannot be called. This is a server bug; report it.").arg(name));
    }

    QStringList errors;
    validateValue(QString(), tool->inputSchema, QJsonValue(args), errors);
    if (!errors.isEmpty()) {
        QString message = QStringLiteral("Invalid arguments for tool '%1':").arg(name);
        for (const QString &error : errors) {
            message += QStringLiteral("\n- ") + error;
        }
        message += QStringLiteral("\nCall tools/list to see the full input schema for '%1'.").arg(name);
        QJsonObject detail;
        detail.insert(QLatin1String("tool"), name);
        QJsonArray problems;
        for (const QString &error : errors) {
            problems.append(error);
        }
        detail.insert(QLatin1String("validationErrors"), problems);
        return ToolResult::error(message, detail);
    }

    return tool->handler(args);
}

} // namespace Mcp
