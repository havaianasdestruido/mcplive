/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "toolregistry.h"

#include <QHash>
#include <QJsonDocument>
#include <QSet>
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
// multipleOf and uniqueItems are validated. Combinators, $ref,
// patternProperties, contains, propertyNames, if and dependentRequired
// FAIL CLOSED (sec-b4): silently ignoring a validation keyword is a
// schema-validation bypass. format stays an annotation. Unknown
// non-validation keywords are ignored so schemas may carry annotations.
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

// Error text is read by a model and may be logged: a hostile field name
// or string value must not inject newlines/control characters into it,
// nor split a surrogate pair when truncated.
QString sanitizeForError(QStringView text, int maxLength)
{
    QString out;
    out.reserve(qMin<qsizetype>(text.size(), maxLength));
    for (qsizetype i = 0; i < text.size() && out.size() < maxLength; ++i) {
        const QChar c = text.at(i);
        if (c.isHighSurrogate() && i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
            if (out.size() + 2 > maxLength) {
                break;
            }
            out.append(c);
            out.append(text.at(i + 1));
            ++i;
        } else if (c.isSurrogate() || c.category() == QChar::Other_Control || c.category() == QChar::Other_Format) {
            out.append(QStringLiteral("\\u%1").arg(int(c.unicode()), 4, 16, QLatin1Char('0')));
        } else {
            out.append(c);
        }
    }
    if (text.size() > maxLength) {
        out += QStringLiteral("...");
    }
    return out;
}

// JSON Schema counts string length in Unicode code points, not UTF-16
// code units: two emoji are length 2, not 4. Also reports lone
// surrogates (from JSON "\\ud800" escapes), which are not valid Unicode
// and silently become U+FFFD in every downstream UTF-8 conversion.
qsizetype codePointCount(const QString &text, bool *hasLoneSurrogate = nullptr)
{
    qsizetype count = 0;
    bool lone = false;
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        if (c.isHighSurrogate() && i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
            ++i;
        } else if (c.isSurrogate()) {
            lone = true;
        }
        ++count;
    }
    if (hasLoneSurrogate != nullptr) {
        *hasLoneSurrogate = lone;
    }
    return count;
}

// Field path for error messages: the key is caller-controlled, so it
// goes through the same sanitization as any other echoed text (a05).
QString fieldPathFor(const QString &path, const QString &key)
{
    const QString displayKey = sanitizeForError(key, 128);
    return path.isEmpty() ? displayKey : path + QLatin1Char('.') + displayKey;
}

// Compact JSON rendering of a received value, truncated so a huge
// argument cannot flood the error message.
QString describeValue(const QJsonValue &value)
{
    QString rendered;
    if (value.isString()) {
        rendered = QStringLiteral("\"%1\"").arg(sanitizeForError(value.toString(), 64));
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
        rendered = sanitizeForError(rendered, maxLength - 3) + QStringLiteral("...");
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

    const bool hasMin = schema.value(QLatin1String("minimum")).isDouble();
    const bool hasMax = schema.value(QLatin1String("maximum")).isDouble();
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
    if (schema.value(QLatin1String("minLength")).isDouble()) {
        parts << QStringLiteral("at least %1 characters").arg(qint64(schema.value(QLatin1String("minLength")).toDouble()));
    }
    if (schema.value(QLatin1String("maxLength")).isDouble()) {
        parts << QStringLiteral("at most %1 characters").arg(qint64(schema.value(QLatin1String("maxLength")).toDouble()));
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
    // Unknown type name in the schema: fail closed. Tool schemas are
    // built by this server, so an unknown type is a server bug; passing
    // the raw argument to the handler would silently drop the only
    // validation that field had (sec-b4).
    return false;
}

// Hostile-argument caps (Phase 7 fuzz_args): schemas rarely declare
// maxLength/maxItems, so the validator itself bounds what a handler can
// be handed. A schema may raise a cap by declaring a larger limit.
constexpr int kMaxErrors = 50;
constexpr int kMaxDepth = 32;
constexpr int kMaxStringLength = 262144;
constexpr int kMaxArrayItems = 10000;
constexpr int kMaxObjectProperties = 10000;
constexpr int kMaxKeyLength = 1024;
constexpr int kMaxTotalNodes = 200000;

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
                errors << QStringLiteral("missing required field '%1' (expected %2). Fix: add \"%3\" to the arguments.")
                              .arg(fieldPathFor(path, field), describeSchema(fieldSchema), sanitizeForError(field, 128));
            }
        }
    }

    // isDouble() guards (a05): contains() + toInt() turned a
    // non-numeric bound into 0 and truncated a huge bound, silently
    // changing the constraint. Compare in double; display clamped.
    const QJsonValue minProperties = schema.value(QLatin1String("minProperties"));
    if (minProperties.isDouble() && double(object.size()) < minProperties.toDouble()) {
        errors << QStringLiteral("field '%1' must have at least %2 properties, got %3. Fix: add more properties.")
                      .arg(path.isEmpty() ? QStringLiteral("(root)") : path)
                      .arg(qint64(qBound(-4.0e18, minProperties.toDouble(), 4.0e18)))
                      .arg(object.size());
    }
    const QJsonValue maxProperties = schema.value(QLatin1String("maxProperties"));
    if (maxProperties.isDouble() && double(object.size()) > maxProperties.toDouble()) {
        errors << QStringLiteral("field '%1' must have at most %2 properties, got %3. Fix: remove properties.")
                      .arg(path.isEmpty() ? QStringLiteral("(root)") : path)
                      .arg(qint64(qBound(-4.0e18, maxProperties.toDouble(), 4.0e18)))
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
    // Built lazily on the first unknown field, then reused: rebuilding
    // and sorting properties.keys() per unknown field cost up to
    // kMaxErrors sorts for one object (crash c04).
    QString allowedText;
    bool allowedTextBuilt = false;
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        // Error budget applies here too: without it, 10000 unknown
        // fields produced 10000 errors, each repeating the allowed-field
        // list and the (unbounded) key -- a small request amplified
        // into a multi-megabyte reply (sec-b4).
        if (errors.size() >= kMaxErrors) {
            return;
        }
        const QString fieldPath = fieldPathFor(path, it.key());
        bool keyHasLoneSurrogate = false;
        codePointCount(it.key(), &keyHasLoneSurrogate);
        if (keyHasLoneSurrogate) {
            errors << QStringLiteral("field '%1' has a name containing an unpaired surrogate, which is not valid Unicode. Fix: rename the field.")
                          .arg(fieldPath);
            continue;
        }
        const auto propertyIt = properties.constFind(it.key());
        if (propertyIt != properties.constEnd()) {
            validateValue(fieldPath, propertyIt.value().toObject(), it.value(), errors, depth + 1);
        } else if (additional.isBool() && !additional.toBool()) {
            if (!allowedTextBuilt) {
                allowedTextBuilt = true;
                QStringList allowed = properties.keys();
                allowed.sort();
                const int shown = qMin<qsizetype>(allowed.size(), 32);
                QStringList shownAllowed;
                for (const QString &name : allowed.mid(0, shown)) {
                    shownAllowed << sanitizeForError(name, 128);
                }
                allowedText = allowed.isEmpty() ? QStringLiteral("(none)") : shownAllowed.join(QStringLiteral(", "));
                if (allowed.size() > shown) {
                    allowedText += QStringLiteral(", ... (%1 more)").arg(allowed.size() - shown);
                }
            }
            errors << QStringLiteral("unknown field '%1'. Fix: remove it; allowed fields are: %2.")
                          .arg(fieldPath, allowedText);
        } else if (additional.isObject()) {
            validateValue(fieldPath, additional.toObject(), it.value(), errors, depth + 1);
        }
        // additionalProperties absent or true: anything goes at this
        // layer; the hostile-argument pre-scan in validateArguments()
        // still bounds depth/size/nodes inside such subtrees.
    }
}

void validateArray(const QString &path, const QJsonObject &schema, const QJsonArray &array, QStringList &errors, int depth)
{
    // isDouble() guards + double comparison (a05): toInt() truncated
    // a huge declared bound back under the hostile cap.
    const QJsonValue minItems = schema.value(QLatin1String("minItems"));
    if (minItems.isDouble() && double(array.size()) < minItems.toDouble()) {
        errors << QStringLiteral("field '%1' must contain at least %2 items, got %3. Fix: add more items.")
                      .arg(path)
                      .arg(qint64(qBound(-4.0e18, minItems.toDouble(), 4.0e18)))
                      .arg(array.size());
    }
    const QJsonValue maxItems = schema.value(QLatin1String("maxItems"));
    if (maxItems.isDouble() && double(array.size()) > maxItems.toDouble()) {
        errors << QStringLiteral("field '%1' must contain at most %2 items, got %3. Fix: pass fewer items.")
                      .arg(path)
                      .arg(qint64(qBound(-4.0e18, maxItems.toDouble(), 4.0e18)))
                      .arg(array.size());
    }

    const qint64 declaredMaxItems = maxItems.isDouble() ? qint64(qBound(-4.0e18, maxItems.toDouble(), 4.0e18)) : 0;
    if (qint64(array.size()) > qMax<qint64>(kMaxArrayItems, declaredMaxItems)) {
        errors << QStringLiteral("field '%1' has too many items: %2 (limit %3). Fix: pass fewer items.")
                      .arg(path)
                      .arg(array.size())
                      .arg(qMax<qint64>(kMaxArrayItems, declaredMaxItems));
        return;
    }
    if (schema.value(QLatin1String("uniqueItems")).toBool(false)) {
        QSet<QByteArray> seen;
        for (const QJsonValue &entry : array) {
            const QByteArray key = QJsonDocument(QJsonArray{entry}).toJson(QJsonDocument::Compact);
            if (seen.contains(key)) {
                errors << QStringLiteral("field '%1' must contain unique items. Fix: remove duplicates.").arg(path);
                break;
            }
            seen.insert(key);
        }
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
        for (qsizetype i = 0; i < array.size() && i < tuple.size() && errors.size() < kMaxErrors; ++i) {
            validateValue(QStringLiteral("%1[%2]").arg(path).arg(i), tuple.at(i).toObject(), array.at(i), errors, depth + 1);
        }
        const QJsonValue additionalItems = schema.value(QLatin1String("additionalItems"));
        if (array.size() > tuple.size() && additionalItems.isBool() && !additionalItems.toBool()) {
            errors << QStringLiteral("field '%1' must contain at most %2 items, got %3. Fix: pass fewer items.").arg(path).arg(tuple.size()).arg(array.size());
        } else if (additionalItems.isObject()) {
            // additionalItems as a schema was previously ignored, so
            // every item past the tuple went unvalidated (sec-b4).
            for (qsizetype i = tuple.size(); i < array.size() && errors.size() < kMaxErrors; ++i) {
                validateValue(QStringLiteral("%1[%2]").arg(path).arg(i), additionalItems.toObject(), array.at(i), errors, depth + 1);
            }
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
        // An empty schema accepts anything. The schema-independent
        // hostile-argument pre-scan (sec-b4) already bounded depth,
        // string/key size, item/property counts and total nodes for
        // the whole subtree, so there is nothing left to walk here.
        return;
    }
    const QString shownPath = path.isEmpty() ? QStringLiteral("(root)") : path;

    // Validation keywords this subset does not implement must fail
    // closed, not be silently ignored: a schema author adding anyOf /
    // $ref / patternProperties believes the field is constrained
    // (sec-b4). No current tool schema uses them.
    static const QStringList unsupported = {QStringLiteral("allOf"), QStringLiteral("anyOf"),
                                            QStringLiteral("oneOf"), QStringLiteral("not"),
                                            QStringLiteral("$ref"), QStringLiteral("patternProperties"),
                                            QStringLiteral("contains"), QStringLiteral("propertyNames"),
                                            QStringLiteral("if"), QStringLiteral("dependentRequired")};
    for (const QString &keyword : unsupported) {
        if (schema.contains(keyword)) {
            errors << QStringLiteral("field '%1' uses schema keyword '%2', which this server does not validate; refusing rather than guessing. This is a server bug; report it.")
                          .arg(shownPath, keyword);
            return;
        }
    }
    if (schema.contains(QLatin1String("enum")) && schema.value(QLatin1String("enum")).isArray()
        && schema.value(QLatin1String("enum")).toArray().isEmpty()) {
        errors << QStringLiteral("field '%1' has an empty enum in its schema; refusing. This is a server bug; report it.").arg(shownPath);
        return;
    }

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
        // No QStringList materialization per field per call.
        bool matches = false;
        bool sawType = false;
        if (typeValue.isString()) {
            sawType = true;
            matches = matchesType(typeValue.toString(), value);
        } else {
            for (const QJsonValue &entry : typeValue.toArray()) {
                if (entry.isString()) {
                    sawType = true;
                    if (matchesType(entry.toString(), value)) {
                        matches = true;
                        break;
                    }
                }
            }
        }
        matches = matches || !sawType;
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
        bool integerSchema = typeValue.isString() && typeValue.toString() == QLatin1String("integer");
        if (typeValue.isArray()) {
            // Union form (["integer","null"]) previously skipped the
            // 32-bit cap, so a huge integral double reached handlers
            // that toInt() it (truncation) (sec-b4).
            for (const QJsonValue &entry : typeValue.toArray()) {
                integerSchema = integerSchema || entry.toString() == QLatin1String("integer");
            }
        }
        if (integerSchema && (d < -2147483648.0 || d > 2147483647.0)) {
            errors << QStringLiteral("field '%1' must fit in a 32-bit integer, got %2. Fix: pass a value between -2147483648 and 2147483647.")
                          .arg(shownPath, describeValue(value));
            return;
        }
        // isDouble() guards (a05): contains() + toDouble() turned a
        // non-numeric bound into 0, inventing a constraint.
        if (schema.value(QLatin1String("minimum")).isDouble() && d < schema.value(QLatin1String("minimum")).toDouble()) {
            errors << QStringLiteral("field '%1' must be %2, got %3. Fix: increase the value.")
                          .arg(shownPath, describeSchema(schema), describeValue(value));
        }
        if (schema.value(QLatin1String("maximum")).isDouble() && d > schema.value(QLatin1String("maximum")).toDouble()) {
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
        // Draft-4 boolean form: exclusiveMinimum:true modifies minimum.
        if (schema.value(QLatin1String("exclusiveMinimum")).toBool(false) && schema.value(QLatin1String("minimum")).isDouble()
            && d <= schema.value(QLatin1String("minimum")).toDouble()) {
            errors << QStringLiteral("field '%1' must be > %2, got %3. Fix: increase the value.")
                          .arg(shownPath)
                          .arg(schema.value(QLatin1String("minimum")).toDouble(), 0, 'g', 15)
                          .arg(describeValue(value));
        }
        if (schema.value(QLatin1String("exclusiveMaximum")).toBool(false) && schema.value(QLatin1String("maximum")).isDouble()
            && d >= schema.value(QLatin1String("maximum")).toDouble()) {
            errors << QStringLiteral("field '%1' must be < %2, got %3. Fix: decrease the value.")
                          .arg(shownPath)
                          .arg(schema.value(QLatin1String("maximum")).toDouble(), 0, 'g', 15)
                          .arg(describeValue(value));
        }
        const QJsonValue multipleOf = schema.value(QLatin1String("multipleOf"));
        if (multipleOf.isDouble() && std::isfinite(multipleOf.toDouble()) && multipleOf.toDouble() > 0) {
            const double quotient = d / multipleOf.toDouble();
            // Scaled tolerance (a05): a fixed 1e-9 rejects exact
            // multiples once the quotient is large enough that double
            // rounding alone exceeds it. A non-finite quotient (tiny
            // divisor) can never be shown to be a multiple.
            if (!std::isfinite(quotient) || std::abs(quotient - std::round(quotient)) > 1e-9 * qMax(1.0, std::abs(quotient))) {
                errors << QStringLiteral("field '%1' must be a multiple of %2, got %3. Fix: pass a multiple.")
                              .arg(shownPath)
                              .arg(multipleOf.toDouble(), 0, 'g', 15)
                              .arg(describeValue(value));
            }
        }
    }

    if (value.isString()) {
        const QString text = value.toString();
        // Length in Unicode code points, not UTF-16 units (a05), and
        // lone surrogates rejected: they are not valid Unicode and
        // silently become U+FFFD in downstream UTF-8 conversions.
        bool hasLoneSurrogate = false;
        const qsizetype length = codePointCount(text, &hasLoneSurrogate);
        if (hasLoneSurrogate) {
            errors << QStringLiteral("field '%1' contains an unpaired surrogate, which is not valid Unicode. Fix: pass valid Unicode text.")
                          .arg(shownPath);
        }
        bool rejectedBySize = hasLoneSurrogate;
        const QJsonValue minLength = schema.value(QLatin1String("minLength"));
        if (minLength.isDouble() && double(length) < minLength.toDouble()) {
            errors << QStringLiteral("field '%1' must be %2, got string of %3 characters. Fix: pass a longer string.")
                          .arg(shownPath, describeSchema(schema))
                          .arg(length);
        }
        const QJsonValue maxLength = schema.value(QLatin1String("maxLength"));
        if (maxLength.isDouble() && double(length) > maxLength.toDouble()) {
            errors << QStringLiteral("field '%1' must be %2, got string of %3 characters. Fix: pass a shorter string.")
                          .arg(shownPath, describeSchema(schema))
                          .arg(length);
            rejectedBySize = true;
        }
        const qint64 declaredMaxLength = maxLength.isDouble() ? qint64(qBound(-4.0e18, maxLength.toDouble(), 4.0e18)) : 0;
        if (qint64(length) > qMax<qint64>(kMaxStringLength, declaredMaxLength)) {
            errors << QStringLiteral("field '%1' is too long: %2 characters (limit %3). Fix: pass a shorter string.")
                          .arg(shownPath)
                          .arg(length)
                          .arg(qMax<qint64>(kMaxStringLength, declaredMaxLength));
            rejectedBySize = true;
        }
        const QJsonValue pattern = schema.value(QLatin1String("pattern"));
        // Never run the regex over a string already rejected for size
        // (or invalid Unicode): it is the most expensive check here
        // and the call is refused either way (a05).
        if (pattern.isString() && !rejectedBySize) {
            // Compiling a regex per string field per call is the single
            // most expensive validation step when a schema declares a
            // pattern; cache by pattern text (registry is main-thread).
            static QHash<QString, QRegularExpression> regexCache;
            if (regexCache.size() > 256) {
                regexCache.clear();
            }
            auto regexIt = regexCache.find(pattern.toString());
            if (regexIt == regexCache.end()) {
                regexIt = regexCache.insert(pattern.toString(), QRegularExpression(pattern.toString()));
            }
            const QRegularExpression &regex = regexIt.value();
            // An invalid pattern is a schema bug, not a caller error.
            if (regex.isValid() && !regex.match(text).hasMatch()) {
                errors << QStringLiteral("field '%1' must match pattern %2, got %3. Fix: pass a string matching the pattern.")
                              .arg(shownPath, sanitizeForError(pattern.toString(), 128), describeValue(value));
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
    const auto it = m_toolIndex.find(def.name);
    if (it != m_toolIndex.end()) {
        m_tools[it->second] = std::move(def);
        return;
    }
    m_toolIndex.emplace(def.name, m_tools.size());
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
    const auto it = m_toolIndex.find(name);
    return it == m_toolIndex.end() ? nullptr : &m_tools[it->second];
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

namespace
{
// Schema-independent hostile-argument scan (sec-b4). The schema
// validator only descends where the schema describes structure:
// additionalProperties absent/true, an items-less array, a nested
// object schema without properties (timeline_batch operations,
// workflow segments, script/render params) all left their subtrees
// unbounded -- depth ~500 (Qt parser limit), megabyte strings,
// 10000x10000 nesting -- for handlers, confirmation summaries and
// binding hashes to chew on. This iterative scan bounds every node
// regardless of schema. It runs before validation, so it must stay
// iterative: recursion depth is exactly what it is bounding.
QString hostileArgumentProblem(const QJsonObject &args)
{
    std::vector<std::pair<QJsonValue, int>> stack;
    stack.emplace_back(QJsonValue(args), 0);
    qsizetype nodes = 0;
    while (!stack.empty()) {
        auto [value, depth] = stack.back();
        stack.pop_back();
        if (++nodes > kMaxTotalNodes) {
            return QStringLiteral("arguments contain more than %1 values in total. Fix: pass a smaller call.").arg(kMaxTotalNodes);
        }
        if (depth > kMaxDepth) {
            return QStringLiteral("arguments are nested more than %1 levels deep. Fix: flatten the value.").arg(kMaxDepth);
        }
        if (value.isString()) {
            if (value.toString().size() > kMaxStringLength) {
                return QStringLiteral("an argument string is %1 characters (limit %2). Fix: pass a shorter string.")
                    .arg(value.toString().size())
                    .arg(kMaxStringLength);
            }
            // Lone surrogates anywhere, including free-form subtrees
            // the schema validator never descends into (a05).
            bool hasLoneSurrogate = false;
            codePointCount(value.toString(), &hasLoneSurrogate);
            if (hasLoneSurrogate) {
                return QStringLiteral("an argument string contains an unpaired surrogate, which is not valid Unicode. Fix: pass valid Unicode text.");
            }
        }
        if (value.isArray()) {
            const QJsonArray array = value.toArray();
            if (array.size() > kMaxArrayItems) {
                return QStringLiteral("an argument array has %1 items (limit %2). Fix: pass fewer items.")
                    .arg(array.size())
                    .arg(kMaxArrayItems);
            }
            for (const QJsonValue &entry : array) {
                stack.emplace_back(entry, depth + 1);
            }
        } else if (value.isObject()) {
            const QJsonObject object = value.toObject();
            if (object.size() > kMaxObjectProperties) {
                return QStringLiteral("an argument object has %1 properties (limit %2). Fix: remove properties.")
                    .arg(object.size())
                    .arg(kMaxObjectProperties);
            }
            for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
                if (it.key().size() > kMaxKeyLength) {
                    return QStringLiteral("an argument key is %1 characters (limit %2). Fix: shorten the key.")
                        .arg(it.key().size())
                        .arg(kMaxKeyLength);
                }
                bool keyHasLoneSurrogate = false;
                codePointCount(it.key(), &keyHasLoneSurrogate);
                if (keyHasLoneSurrogate) {
                    return QStringLiteral("an argument key contains an unpaired surrogate, which is not valid Unicode. Fix: rename the field.");
                }
                stack.emplace_back(it.value(), depth + 1);
            }
        }
    }
    return QString();
}
} // namespace

std::optional<ToolResult> ToolRegistry::validateArguments(const QString &name, const QJsonObject &args) const
{
    const ToolDef *tool = findTool(name);
    if (!tool) {
        return ToolResult::error(QStringLiteral("Unknown tool: %1").arg(name));
    }
    QStringList errors;
    if (const QString problem = hostileArgumentProblem(args); !problem.isEmpty()) {
        errors << problem;
    } else {
        validateValue(QString(), tool->inputSchema, QJsonValue(args), errors);
    }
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
    return std::nullopt;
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
    if (const auto invalid = validateArguments(name, args)) {
        return invalid;
    }
    return tool->handler(args);
}

} // namespace Mcp
