/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/writetools_titles.h"

#include "bin/abstractprojectitem.h"
#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "kdenlivesettings.h"
#include "mcp/ids.h"
#include "mcp/transaction.h"
#include "undohelper.hpp"

#include <QColor>
#include <QCoreApplication>
#include <QDomDocument>
#include <QElapsedTimer>
#include <QDomElement>
#include <QFont>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QUuid>

#include <memory>
#include <utility>

namespace Mcp {
namespace {

// ---------------------------------------------------------------------------
// Small helpers (mirrors writetools_bin.cpp conventions)
// ---------------------------------------------------------------------------

QString normalizeUuidString(QString value)
{
    value = value.trimmed();
    if (value.startsWith(QLatin1Char('{')) && value.endsWith(QLatin1Char('}'))) {
        value = value.mid(1, value.size() - 2);
    }
    return value.toLower();
}

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject enumProp(const QString &description, const QStringList &values)
{
    QJsonObject prop = stringProp(description);
    QJsonArray allowed;
    for (const QString &value : values) {
        allowed.append(value);
    }
    prop.insert(QStringLiteral("enum"), allowed);
    return prop;
}

QJsonObject numberProp(const QString &description, double minimum, double maximum)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("number"));
    prop.insert(QStringLiteral("description"), description);
    prop.insert(QStringLiteral("minimum"), minimum);
    prop.insert(QStringLiteral("maximum"), maximum);
    return prop;
}

QJsonObject intProp(const QString &description, int minimum, int maximum)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("integer"));
    prop.insert(QStringLiteral("description"), description);
    prop.insert(QStringLiteral("minimum"), minimum);
    prop.insert(QStringLiteral("maximum"), maximum);
    return prop;
}

QJsonObject boolProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

KdenliveDoc *currentDoc()
{
    return pCore ? pCore->currentDoc() : nullptr;
}

ToolResult codedError(const QString &code, const QString &message)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, structured);
}

ToolResult noProjectError()
{
    QJsonObject structured;
    structured.insert(QStringLiteral("open"), false);
    structured.insert(QStringLiteral("code"), QStringLiteral("no_project"));
    return ToolResult::error(
        QStringLiteral("No project is open, so title_edit cannot run. Open a project first (pass a .kdenlive file to `kdenlive --mcp <project>`, or use the project tool) and retry."),
        structured);
}

// Invalid parameter errors teach the valid range/type/default, per the
// Phase 4 protocol: the agent must be able to fix the call from the
// message alone.
ToolResult invalidArg(const QString &message)
{
    return codedError(QStringLiteral("invalid_argument"), message);
}

// The advertised inputSchema is not enforced by the server, and
// QJsonValue coercions are silent: bold:"true" reads as false,
// template:42 reads as "simple", folder_id:42 reads as the bin root.
// Check types explicitly so a mistyped call fails instead of doing a
// different edit than the caller asked for.
bool checkArgType(const QJsonObject &args, const QString &field, QJsonValue::Type type, const QString &typeName, ToolResult &error)
{
    if (args.contains(field) && args.value(field).type() != type) {
        error = invalidArg(QStringLiteral("\"%1\" must be a %2.").arg(field, typeName));
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Style parameters
// ---------------------------------------------------------------------------

struct TitleStyle {
    QString text;
    QString subtitleText;
    QString fontFamily = QStringLiteral("Sans Serif");
    int fontSize = 0; // 0 = auto from frame height
    bool bold = true;
    bool italic = false;
    QColor color = QColor(255, 255, 255, 255);
    QColor outlineColor = QColor(0, 0, 0, 255);
    double outlineWidth = 2.0;
    QColor backgroundColor = QColor(0, 0, 0, 160); // lower-third bar
    bool backgroundGiven = false;
    QString position = QStringLiteral("center"); // center|top|bottom|lower-left
    bool positionGiven = false;
    double x = -1.0; // normalized 0..1, -1 = from position preset
    double y = -1.0;
    // Which fields the caller actually passed. Update must only rewrite
    // those: rewriting everything from parsed defaults destroys titler
    // state the tool does not model (font weight 300/900, fractional
    // outline width, missing font-pixel-size, rich-text runs).
    bool textGiven = false;
    bool subtitleGiven = false;
    bool fontFamilyGiven = false;
    bool fontSizeGiven = false;
    bool boldGiven = false;
    bool italicGiven = false;
    bool colorGiven = false;
    bool outlineColorGiven = false;
    bool outlineWidthGiven = false;
};

bool styleFieldGiven(const TitleStyle &style)
{
    return style.fontFamilyGiven || style.fontSizeGiven || style.boldGiven || style.italicGiven || style.colorGiven || style.outlineColorGiven
           || style.outlineWidthGiven;
}

// The editable plain text of a <content> element. Titler-saved items
// carry the plain text as direct text node(s) PLUS rich-text child
// elements (<richtext> HTML, spacing/gradient/outline/shadow data).
// QDomElement::text() concatenates all of it, so reading with text()
// and writing the result back corrupts the title with its own HTML.
QString plainTextOf(const QDomElement &content)
{
    QString text;
    for (QDomNode node = content.firstChild(); !node.isNull(); node = node.nextSibling()) {
        if (node.isText() || node.isCDATASection()) {
            text += node.nodeValue();
        }
    }
    return text;
}

bool hasRichChildren(const QDomElement &content)
{
    return !content.firstChildElement().isNull();
}

// Characters XML 1.0 cannot represent. QDomDocument happily serializes
// them, producing xmldata that setContent() then refuses to parse: the
// title (and the project file embedding it) becomes unreadable. Lone
// UTF-16 surrogates (JSON "\ud800") similarly die on UTF-8 save.
bool hasXmlInvalidChars(const QString &value)
{
    for (qsizetype i = 0; i < value.size(); ++i) {
        const QChar c = value.at(i);
        if (c.isHighSurrogate()) {
            if (i + 1 >= value.size() || !value.at(i + 1).isLowSurrogate()) {
                return true;
            }
            ++i;
        } else if (c.isLowSurrogate() || c.unicode() == 0xFFFE || c.unicode() == 0xFFFF
                   || (c.unicode() < 0x20 && c != QLatin1Char('\t') && c != QLatin1Char('\n') && c != QLatin1Char('\r'))) {
            return true;
        }
    }
    return false;
}

bool validateXmlText(const QString &value, const QString &field, ToolResult &error)
{
    if (hasXmlInvalidChars(value)) {
        error = invalidArg(QStringLiteral("\"%1\" contains control characters or unpaired surrogates that cannot be stored in the title XML. "
                                          "Remove characters below U+0020 (tab/newline are fine) and retry.")
                               .arg(field));
        return false;
    }
    return true;
}

// Optional "name": bounded, XML-safe. Returns false + teaching error.
bool readName(const QJsonObject &args, QString &name, ToolResult &error)
{
    name.clear();
    if (!args.contains(QStringLiteral("name"))) {
        return true;
    }
    if (!checkArgType(args, QStringLiteral("name"), QJsonValue::String, QStringLiteral("string"), error)) {
        return false;
    }
    name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.size() > 200) {
        error = invalidArg(QStringLiteral("\"name\" is %1 characters; the limit is 200.").arg(name.size()));
        return false;
    }
    return validateXmlText(name, QStringLiteral("name"), error);
}

// Parse "#RGB", "#RRGGBB" or "#RRGGBBAA". Returns false + teaching error.
bool parseColor(const QString &raw, const QString &field, QColor &color, ToolResult &error)
{
    const QString value = raw.trimmed();
    auto hexDigit = [](QChar c) { return c.isDigit() || (c >= QLatin1Char('a') && c <= QLatin1Char('f')) || (c >= QLatin1Char('A') && c <= QLatin1Char('F')); };
    bool ok = value.startsWith(QLatin1Char('#')) && (value.size() == 4 || value.size() == 7 || value.size() == 9);
    if (ok) {
        for (int i = 1; i < value.size(); ++i) {
            ok = ok && hexDigit(value.at(i));
        }
    }
    if (!ok) {
        error = invalidArg(QStringLiteral("\"%1\" must be a hex color \"#RRGGBB\" or \"#RRGGBBAA\" (alpha last), e.g. \"#FFFFFF\" or \"#000000A0\"; got '%2'.")
                               .arg(field, raw));
        return false;
    }
    color = QColor::fromString(value.size() == 9 ? QStringLiteral("#") + value.mid(7, 2) + value.mid(1, 6) : value);
    return color.isValid();
}

// Read + validate style fields present in args over `style` defaults.
// `requireText` for create. Returns false + teaching error on bad input.
bool readStyle(const QJsonObject &args, bool requireText, TitleStyle &style, ToolResult &error)
{
    for (const QString &field : {QStringLiteral("text"), QStringLiteral("subtitle_text"), QStringLiteral("font_family"), QStringLiteral("color"),
                                 QStringLiteral("outline_color"), QStringLiteral("background_color"), QStringLiteral("position")}) {
        if (!checkArgType(args, field, QJsonValue::String, QStringLiteral("string"), error)) {
            return false;
        }
    }
    for (const QString &field :
         {QStringLiteral("font_size"), QStringLiteral("outline_width"), QStringLiteral("position_x"), QStringLiteral("position_y")}) {
        if (!checkArgType(args, field, QJsonValue::Double, QStringLiteral("number"), error)) {
            return false;
        }
    }
    for (const QString &field : {QStringLiteral("bold"), QStringLiteral("italic")}) {
        if (!checkArgType(args, field, QJsonValue::Bool, QStringLiteral("boolean"), error)) {
            return false;
        }
    }
    if (args.contains(QStringLiteral("text"))) {
        style.textGiven = true;
        style.text = args.value(QStringLiteral("text")).toString();
    }
    if (requireText && style.text.trimmed().isEmpty()) {
        error = invalidArg(QStringLiteral("title_edit create needs a non-empty \"text\" (the title string, up to 2000 characters)."));
        return false;
    }
    if (style.textGiven && style.text.size() > 2000) { // an existing longer titler text must not block unrelated updates
        error = invalidArg(QStringLiteral("\"text\" is %1 characters; the limit is 2000. Shorten it or split it into several title clips.").arg(style.text.size()));
        return false;
    }
    if (style.textGiven && !validateXmlText(style.text, QStringLiteral("text"), error)) {
        return false;
    }
    if (args.contains(QStringLiteral("subtitle_text"))) {
        style.subtitleGiven = true;
        style.subtitleText = args.value(QStringLiteral("subtitle_text")).toString();
        if (style.subtitleText.size() > 2000) {
            error = invalidArg(QStringLiteral("\"subtitle_text\" is %1 characters; the limit is 2000.").arg(style.subtitleText.size()));
            return false;
        }
        if (!validateXmlText(style.subtitleText, QStringLiteral("subtitle_text"), error)) {
            return false;
        }
    }
    if (args.contains(QStringLiteral("font_family"))) {
        style.fontFamilyGiven = true;
        style.fontFamily = args.value(QStringLiteral("font_family")).toString().trimmed();
        if (style.fontFamily.isEmpty() || style.fontFamily.size() > 100) {
            error = invalidArg(QStringLiteral("\"font_family\" must be a font family name of 1-100 characters, e.g. \"Sans Serif\" (default) or \"Arial\"."));
            return false;
        }
        if (!validateXmlText(style.fontFamily, QStringLiteral("font_family"), error)) {
            return false;
        }
    }
    if (args.contains(QStringLiteral("font_size"))) {
        const double size = args.value(QStringLiteral("font_size")).toDouble(-1);
        if (size < 8 || size > 400) {
            error = invalidArg(
                QStringLiteral("\"font_size\" is in pixels and must be between 8 and 400 (default: about 7% of the frame height, e.g. ~75 at 1080p); got %1.").arg(size));
            return false;
        }
        style.fontSizeGiven = true;
        style.fontSize = int(size + 0.5);
    }
    if (args.contains(QStringLiteral("bold"))) {
        style.boldGiven = true;
        style.bold = args.value(QStringLiteral("bold")).toBool();
    }
    if (args.contains(QStringLiteral("italic"))) {
        style.italicGiven = true;
        style.italic = args.value(QStringLiteral("italic")).toBool();
    }
    if (args.contains(QStringLiteral("color"))) {
        style.colorGiven = true;
        if (!parseColor(args.value(QStringLiteral("color")).toString(), QStringLiteral("color"), style.color, error)) {
            return false;
        }
    }
    if (args.contains(QStringLiteral("outline_color"))) {
        style.outlineColorGiven = true;
        if (!parseColor(args.value(QStringLiteral("outline_color")).toString(), QStringLiteral("outline_color"), style.outlineColor, error)) {
            return false;
        }
    }
    if (args.contains(QStringLiteral("outline_width"))) {
        style.outlineWidthGiven = true;
        style.outlineWidth = args.value(QStringLiteral("outline_width")).toDouble(-1);
        if (style.outlineWidth < 0 || style.outlineWidth > 20) {
            error = invalidArg(QStringLiteral("\"outline_width\" must be between 0 (no outline) and 20 pixels (default 2); got %1.").arg(style.outlineWidth));
            return false;
        }
    }
    if (args.contains(QStringLiteral("background_color"))) {
        style.backgroundGiven = true;
        if (!parseColor(args.value(QStringLiteral("background_color")).toString(), QStringLiteral("background_color"), style.backgroundColor, error)) {
            return false;
        }
    }
    if (args.contains(QStringLiteral("position"))) {
        style.position = args.value(QStringLiteral("position")).toString();
        style.positionGiven = true;
        static const QStringList positions = {QStringLiteral("center"), QStringLiteral("top"), QStringLiteral("bottom"), QStringLiteral("lower-left")};
        if (!positions.contains(style.position)) {
            error = invalidArg(QStringLiteral("\"position\" must be one of center (default), top, bottom or lower-left; got '%1'. "
                                              "For exact placement use position_x/position_y instead.")
                                   .arg(style.position));
            return false;
        }
    }
    for (const QString &field : {QStringLiteral("position_x"), QStringLiteral("position_y")}) {
        if (args.contains(field)) {
            const double value = args.value(field).toDouble(-1);
            if (value < 0.0 || value > 1.0) {
                error = invalidArg(QStringLiteral("\"%1\" is normalized and must be between 0.0 and 1.0 (fraction of frame width/height, "
                                                  "top-left corner of the text); got %2.")
                                       .arg(field)
                                       .arg(value));
                return false;
            }
            (field == QLatin1String("position_x") ? style.x : style.y) = value;
        }
    }
    return true;
}

int effectiveFontSize(const TitleStyle &style, int frameHeight)
{
    // Clamp: an existing title can carry font-pixel-size="2147483647",
    // and int(fontSize * 0.55) for a new subtitle would overflow.
    return style.fontSize > 0 ? qBound(1, style.fontSize, 4000) : qBound(8, int(frameHeight * 0.07 + 0.5), 4000);
}

QString colorAttr(const QColor &color)
{
    return QStringLiteral("%1,%2,%3,%4").arg(color.red()).arg(color.green()).arg(color.blue()).arg(color.alpha());
}

QString colorHex(const QColor &color)
{
    return color.alpha() == 255 ? color.name(QColor::HexRgb).toUpper()
                                 : QStringLiteral("#%1%2").arg(color.name(QColor::HexRgb).mid(1).toUpper(), QString::number(color.alpha(), 16).rightJustified(2, QLatin1Char('0')).toUpper());
}

QColor colorFromAttr(const QString &attr, const QColor &fallback)
{
    // "r,g,b,a" parsed in place: split() allocated a QStringList + 4
    // QStrings per color, several times per title read/update.
    int values[4] = {0, 0, 0, 0};
    qsizetype start = 0;
    for (int i = 0; i < 4; ++i) {
        const qsizetype comma = i < 3 ? attr.indexOf(QLatin1Char(','), start) : attr.size();
        if (comma < 0) {
            return fallback;
        }
        bool ok = false;
        values[i] = QStringView(attr).mid(start, comma - start).toInt(&ok);
        if (!ok || values[i] < 0 || values[i] > 255) {
            // Out-of-range makes an invalid QColor whose components read
            // back as 0: writing it out would silently turn the text
            // transparent black. Keep the fallback instead.
            return fallback;
        }
        start = comma + 1;
    }
    return QColor(values[0], values[1], values[2], values[3]);
}

// Estimated text box so center/top/bottom presets actually center.
// Multi-line text: widest line, height = lines * line spacing.
QSizeF textBox(const TitleStyle &style, int fontSize, const QString &text)
{
    // Estimate only (centering presets): QFontMetrics can block on
    // fontconfig in headless/offscreen runs, so never touch it here.
    double width = 0;
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        width = qMax(width, line.size() * fontSize * (style.bold ? 0.62 : 0.55));
    }
    return {width, fontSize * 1.25 * lines.size()};
}

QDomElement makeTextItem(QDomDocument &doc, int zIndex, const TitleStyle &style, int fontSize, const QString &text, double x, double y)
{
    QDomElement item = doc.createElement(QStringLiteral("item"));
    item.setAttribute(QStringLiteral("z-index"), zIndex);
    item.setAttribute(QStringLiteral("type"), QStringLiteral("QGraphicsTextItem"));
    QDomElement position = doc.createElement(QStringLiteral("position"));
    position.setAttribute(QStringLiteral("x"), QString::number(x, 'f', 1));
    position.setAttribute(QStringLiteral("y"), QString::number(y, 'f', 1));
    QDomElement transform = doc.createElement(QStringLiteral("transform"));
    transform.appendChild(doc.createTextNode(QStringLiteral("1,0,0,0,1,0,0,0,1")));
    position.appendChild(transform);
    item.appendChild(position);
    QDomElement content = doc.createElement(QStringLiteral("content"));
    content.setAttribute(QStringLiteral("font-color"), colorAttr(style.color));
    content.setAttribute(QStringLiteral("font-outline-color"), colorAttr(style.outlineColor));
    content.setAttribute(QStringLiteral("font-pixel-size"), fontSize);
    content.setAttribute(QStringLiteral("font-italic"), style.italic ? 1 : 0);
    content.setAttribute(QStringLiteral("font-underline"), 0);
    content.setAttribute(QStringLiteral("font-weight"), style.bold ? 75 : 50);
    content.setAttribute(QStringLiteral("font"), style.fontFamily);
    content.setAttribute(QStringLiteral("font-outline"), QString::number(style.outlineWidth, 'f', 1));
    content.appendChild(doc.createTextNode(text));
    item.appendChild(content);
    return item;
}

// Build a complete kdenlivetitle document (same shape TitleWidget
// writes and data/titles/*.kdenlivetitle ship). Never a raster image:
// the text stays editable in the titler and via title_edit update.
QDomDocument buildTitleXml(const QString &templ, const TitleStyle &style, int width, int height, int durationFrames)
{
    QDomDocument doc;
    QDomElement root = doc.createElement(QStringLiteral("kdenlivetitle"));
    root.setAttribute(QStringLiteral("width"), width);
    root.setAttribute(QStringLiteral("height"), height);
    // Match TitleWidget::xml(): readers prefer "duration" and fall back
    // to "out", so both must always agree.
    root.setAttribute(QStringLiteral("duration"), durationFrames);
    root.setAttribute(QStringLiteral("out"), qMax(0, durationFrames - 1));
    root.setAttribute(QStringLiteral("LC_NUMERIC"), QStringLiteral("C"));
    doc.appendChild(root);

    const int fontSize = effectiveFontSize(style, height);
    if (templ == QLatin1String("lower-third")) {
        // Bar + main text + optional smaller subtitle line.
        const double barY = height * 0.78;
        const double barH = height * 0.16;
        QDomElement bar = doc.createElement(QStringLiteral("item"));
        bar.setAttribute(QStringLiteral("z-index"), 0);
        bar.setAttribute(QStringLiteral("type"), QStringLiteral("QGraphicsRectItem"));
        QDomElement barPos = doc.createElement(QStringLiteral("position"));
        barPos.setAttribute(QStringLiteral("x"), 0);
        barPos.setAttribute(QStringLiteral("y"), QString::number(barY, 'f', 1));
        QDomElement barTransform = doc.createElement(QStringLiteral("transform"));
        barTransform.appendChild(doc.createTextNode(QStringLiteral("1,0,0,0,1,0,0,0,1")));
        barPos.appendChild(barTransform);
        bar.appendChild(barPos);
        QDomElement barContent = doc.createElement(QStringLiteral("content"));
        barContent.setAttribute(QStringLiteral("pencolor"), QStringLiteral("0,0,0,0"));
        barContent.setAttribute(QStringLiteral("rect"), QStringLiteral("0,0,%1,%2").arg(width).arg(QString::number(barH, 'f', 1)));
        barContent.setAttribute(QStringLiteral("penwidth"), 0);
        barContent.setAttribute(QStringLiteral("brushcolor"), colorAttr(style.backgroundColor));
        bar.appendChild(barContent);
        root.appendChild(bar);

        const double textX = style.x >= 0 ? style.x * width : width * 0.05;
        const double textY = style.y >= 0 ? style.y * height : barY + barH * 0.12;
        root.appendChild(makeTextItem(doc, 2, style, fontSize, style.text, textX, textY));
        if (!style.subtitleText.isEmpty()) {
            const int subSize = qMax(8, int(fontSize * 0.55 + 0.5));
            root.appendChild(makeTextItem(doc, 1, style, subSize, style.subtitleText, textX, textY + fontSize * 1.25));
        }
    } else {
        const QSizeF box = textBox(style, fontSize, style.text);
        double x = (width - box.width()) / 2.0;
        double y = (height - box.height()) / 2.0;
        if (style.position == QLatin1String("top")) {
            y = height * 0.06;
        } else if (style.position == QLatin1String("bottom")) {
            y = height * 0.94 - box.height();
        } else if (style.position == QLatin1String("lower-left")) {
            x = width * 0.05;
            y = height * 0.94 - box.height();
        }
        if (style.x >= 0) {
            x = style.x * width;
        }
        if (style.y >= 0) {
            y = style.y * height;
        }
        root.appendChild(makeTextItem(doc, 0, style, fontSize, style.text, x, y));
        if (!style.subtitleText.isEmpty()) {
            const int subSize = qMax(8, int(fontSize * 0.55 + 0.5));
            const QSizeF subBox = textBox(style, subSize, style.subtitleText);
            const double subX = style.x >= 0 ? x : (width - subBox.width()) / 2.0;
            root.appendChild(makeTextItem(doc, 1, style, subSize, style.subtitleText, subX, y + box.height() + fontSize * 0.15));
        }
    }

    const QString viewport = QStringLiteral("0,0,%1,%2").arg(width).arg(height);
    for (const QString &tag : {QStringLiteral("startviewport"), QStringLiteral("endviewport")}) {
        QDomElement vp = doc.createElement(tag);
        vp.setAttribute(QStringLiteral("rect"), viewport);
        root.appendChild(vp);
    }
    QDomElement background = doc.createElement(QStringLiteral("background"));
    background.setAttribute(QStringLiteral("color"), QStringLiteral("0,0,0,0"));
    root.appendChild(background);
    return doc;
}

// ---------------------------------------------------------------------------
// Bin clip resolution (same id forms as writetools_bin)
// ---------------------------------------------------------------------------

QString binClipWireId(const std::shared_ptr<ProjectClip> &clip)
{
    const QString controlUuid = normalizeUuidString(clip->getControlUuid());
    return QString(QLatin1String("bin:") + (controlUuid.isEmpty() ? clip->clipId() : controlUuid));
}

std::shared_ptr<ProjectClip> resolveTitleClip(const QString &rawId, ToolResult &error)
{
    auto model = pCore->projectItemModel();
    std::shared_ptr<ProjectClip> clip;
    if (model && !rawId.isEmpty()) {
        const QString bare = rawId.startsWith(QLatin1String("bin:")) ? rawId.mid(4) : rawId;
        clip = model->getClipByBinID(bare);
        const QUuid wanted(bare);
        if (!clip && !wanted.isNull()) {
            // Wire ids are bin:<control-uuid>, which getClipByBinID (keyed
            // by numeric bin id) never matches, so this scan runs on every
            // title get/update: O(bin clips). Compare QUuids directly
            // instead of normalizing (allocating + lower-casing) every
            // candidate's uuid string. A real fix is a uuid->bin-id index
            // in ProjectItemModel; see REPORT.md.
            for (const QString &binId : model->getAllClipIds()) {
                auto candidate = model->getClipByBinID(binId);
                if (candidate && QUuid(candidate->getControlUuid()) == wanted) {
                    clip = candidate;
                    break;
                }
            }
        }
    }
    if (!clip) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No bin clip with id '%1' exists in the open project. Call bin_list to get current ids "
                                          "(title clips are kind \"clip\"), or create one with title_edit action \"create\".")
                               .arg(rawId));
        return nullptr;
    }
    if (clip->clipType() != ClipType::Text && clip->clipType() != ClipType::TextTemplate) {
        error = invalidArg(QStringLiteral("'%1' (%2) is not a title clip, so title_edit cannot edit it. Only clips created as titles "
                                          "(title_edit create, or the titler) carry editable title text; use clip_edit/bin_edit for other clips.")
                               .arg(rawId, clip->name()));
        return nullptr;
    }
    return clip;
}

bool resolveFolderId(const QJsonObject &args, QString &folderId, ToolResult &error)
{
    if (!checkArgType(args, QStringLiteral("folder_id"), QJsonValue::String, QStringLiteral("string"), error)) {
        return false;
    }
    const QString raw = args.value(QStringLiteral("folder_id")).toString();
    if (raw.isEmpty() || raw == QLatin1String("folder:root") || raw == QLatin1String("-1")) {
        folderId = QStringLiteral("-1");
        return true;
    }
    const QString bare = raw.startsWith(QLatin1String("folder:")) ? raw.mid(7) : raw;
    auto folder = pCore->projectItemModel()->getFolderByBinId(bare);
    if (!folder) {
        error = codedError(QStringLiteral("stale_id"),
                           QStringLiteral("No bin folder with id '%1' exists. Call bin_list with type \"folder\" to discover folder ids, or omit folder_id for the bin root.").arg(raw));
        return false;
    }
    folderId = folder->clipId();
    return true;
}

// The MLT producer loads asynchronously after createTitleClip, so
// getProducerProperty("xmldata") can read empty for a moment even
// though the document is embedded. Pump events (same settle pattern
// as bin_import) until it lands, bounded so a genuinely external
// .kdenlivetitle clip still errors instead of hanging.
QString waitForXmlData(const std::shared_ptr<ProjectClip> &clip, int waitMs = 10000)
{
    QString xmldata = clip->getProducerProperty(QStringLiteral("xmldata"));
    QElapsedTimer timer;
    timer.start();
    while (xmldata.isEmpty() && timer.elapsed() < waitMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QThread::msleep(10);
        xmldata = clip->getProducerProperty(QStringLiteral("xmldata"));
    }
    return xmldata;
}

// Describe a title clip from its xmldata (first text item = main text).
// @p parsed, when given, is the already-parsed title document (built by
// create, or parsed+mutated by update): reusing it avoids re-reading the
// xmldata property and re-parsing the whole document just to describe
// what this call itself wrote.
QJsonObject titleObject(const std::shared_ptr<ProjectClip> &clip, const QDomDocument *parsed = nullptr)
{
    QJsonObject result;
    result.insert(QStringLiteral("id"), binClipWireId(clip));
    result.insert(QStringLiteral("bin_session_id"), clip->clipId());
    result.insert(QStringLiteral("name"), clip->name());
    result.insert(QStringLiteral("kind"), QStringLiteral("title"));
    result.insert(QStringLiteral("duration_frames"), 0); // filled from xmldata below
    result.insert(QStringLiteral("used_in_timeline"), clip->isIncludedInTimeline());
    QDomDocument doc;
    const QDomDocument *docPtr = parsed;
    if (docPtr == nullptr && doc.setContent(clip->getProducerProperty(QStringLiteral("xmldata")))) {
        docPtr = &doc;
    }
    if (docPtr != nullptr && docPtr->documentElement().tagName() == QLatin1String("kdenlivetitle")) {
        const QDomElement rootEl = docPtr->documentElement();
        const int durationAttr = rootEl.attribute(QStringLiteral("duration")).toInt();
        result.insert(QStringLiteral("duration_frames"),
                      durationAttr > 0 ? durationAttr
                                       : (rootEl.hasAttribute(QStringLiteral("out")) ? qMax(0, rootEl.attribute(QStringLiteral("out")).toInt() + 1) : 0));
        // Direct children only, like TitleDocument::loadFromXml:
        // elementsByTagName also finds <item> nested inside other
        // elements, which the titler ignores but update would edit.
        QJsonArray texts;
        int textItemCount = 0;
        for (QDomElement item = rootEl.firstChildElement(QStringLiteral("item")); !item.isNull();
             item = item.nextSiblingElement(QStringLiteral("item"))) {
            if (item.attribute(QStringLiteral("type")) != QLatin1String("QGraphicsTextItem")) {
                continue;
            }
            ++textItemCount;
            if (texts.size() >= 100) {
                continue; // bound the response for pathological titles
            }
            const QDomElement content = item.firstChildElement(QStringLiteral("content"));
            const QDomElement position = item.firstChildElement(QStringLiteral("position"));
            QJsonObject entry;
            entry.insert(QStringLiteral("text"), plainTextOf(content));
            entry.insert(QStringLiteral("font_family"), content.attribute(QStringLiteral("font")));
            entry.insert(QStringLiteral("font_size"), content.attribute(QStringLiteral("font-pixel-size")).toInt());
            entry.insert(QStringLiteral("bold"), content.attribute(QStringLiteral("font-weight")).toInt() >= 63);
            entry.insert(QStringLiteral("italic"), content.attribute(QStringLiteral("font-italic")).toInt() != 0);
            entry.insert(QStringLiteral("color"), colorHex(colorFromAttr(content.attribute(QStringLiteral("font-color")), Qt::white)));
            entry.insert(QStringLiteral("outline_color"), colorHex(colorFromAttr(content.attribute(QStringLiteral("font-outline-color")), Qt::black)));
            entry.insert(QStringLiteral("outline_width"), content.attribute(QStringLiteral("font-outline")).toDouble());
            entry.insert(QStringLiteral("x"), position.attribute(QStringLiteral("x")).toDouble());
            entry.insert(QStringLiteral("y"), position.attribute(QStringLiteral("y")).toDouble());
            texts.append(entry);
        }
        result.insert(QStringLiteral("texts"), texts);
        result.insert(QStringLiteral("text_item_count"), textItemCount);
        if (textItemCount > texts.size()) {
            result.insert(QStringLiteral("texts_truncated"), true);
        }
        if (!texts.isEmpty()) {
            result.insert(QStringLiteral("text"), texts.first().toObject().value(QStringLiteral("text")));
        }
    }
    return result;
}

int defaultDurationFrames()
{
    const int duration = pCore->getDurationFromString(KdenliveSettings::title_duration());
    return duration > 0 ? duration : 125;
}

bool readDuration(const QJsonObject &args, int &duration, ToolResult &error)
{
    duration = defaultDurationFrames();
    if (args.contains(QStringLiteral("duration_frames"))) {
        if (!checkArgType(args, QStringLiteral("duration_frames"), QJsonValue::Double, QStringLiteral("number"), error)) {
            return false;
        }
        const double value = args.value(QStringLiteral("duration_frames")).toDouble(0);
        if (value < 1 || value > 360000 || value != double(int(value))) {
            error = invalidArg(QStringLiteral("\"duration_frames\" must be between 1 and 360000 frames (default: the title duration setting, "
                                              "currently %1 frames). Frames are integers at the project fps.")
                                   .arg(duration));
            return false;
        }
        duration = int(value);
    }
    return true;
}

// ---------------------------------------------------------------------------
// create / update / get
// ---------------------------------------------------------------------------

ToolResult titleCreate(const QJsonObject &args, bool dryRun)
{
    KdenliveDoc *doc = currentDoc();
    TitleStyle style;
    ToolResult error;
    if (!readStyle(args, true, style, error)) {
        return error;
    }
    if (args.contains(QStringLiteral("id"))) {
        return invalidArg(QStringLiteral("\"id\" is only for update/get; create makes a new clip. Omit it."));
    }
    if (!checkArgType(args, QStringLiteral("template"), QJsonValue::String, QStringLiteral("string"), error)) {
        return error;
    }
    const QString templ = args.value(QStringLiteral("template")).toString(QStringLiteral("simple"));
    if (style.backgroundGiven && templ != QLatin1String("lower-third")) {
        return invalidArg(QStringLiteral("\"background_color\" only applies to template \"lower-third\" (the bar). Use that template, or omit background_color."));
    }
    if (templ != QLatin1String("simple") && templ != QLatin1String("lower-third")) {
        return invalidArg(QStringLiteral("\"template\" must be \"simple\" (default, centered text) or \"lower-third\" (bar + text + optional "
                                         "\"subtitle_text\" at the bottom); got '%1'.")
                              .arg(templ));
    }
    int duration = 0;
    if (!readDuration(args, duration, error)) {
        return error;
    }
    QString folderId;
    if (!resolveFolderId(args, folderId, error)) {
        return error;
    }
    QString name;
    if (!readName(args, name, error)) {
        return error;
    }
    if (name.isEmpty()) {
        name = style.text.simplified().left(40);
        if (!name.isEmpty() && name.back().isHighSurrogate()) {
            name.chop(1); // left(40) can split an emoji's surrogate pair
        }
    }
    const int width = doc->width();
    const int height = doc->height();
    if (dryRun) { // preview needs no DOM: build it only when creating
        QJsonObject plan;
        plan.insert(QStringLiteral("action"), QStringLiteral("create"));
        plan.insert(QStringLiteral("name"), name);
        plan.insert(QStringLiteral("template"), templ);
        plan.insert(QStringLiteral("text"), style.text);
        plan.insert(QStringLiteral("duration_frames"), duration);
        plan.insert(QStringLiteral("width"), width);
        plan.insert(QStringLiteral("height"), height);
        plan.insert(QStringLiteral("font_family"), style.fontFamily);
        plan.insert(QStringLiteral("font_size"), effectiveFontSize(style, height));
        plan.insert(QStringLiteral("color"), colorHex(style.color));
        return ToolResult::ok(plan);
    }
    const QDomDocument xml = buildTitleXml(templ, style, width, height, duration);
    // Upstream creation path (same as the titler dialog, minus the
    // dialog): ClipType::Text bin clip, xmldata property, undo pushed
    // inside the runMutation macro. No file is written.
    std::unordered_map<QString, QString> properties;
    properties[QStringLiteral("xmldata")] = xml.toString();
    const QString binId = ClipCreator::createTitleClip(properties, duration, name, folderId, pCore->projectItemModel());
    if (binId.isEmpty() || binId == QLatin1String("-1")) {
        return codedError(QStringLiteral("create_failed"),
                          QStringLiteral("Creating the title clip failed in the bin model. Check that the project finished loading and retry."));
    }
    doc->setModified(true);
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("create"));
    result.insert(QStringLiteral("template"), templ);
    if (auto clip = pCore->projectItemModel()->getClipByBinID(binId)) {
        waitForXmlData(clip);
        result.insert(QStringLiteral("title"), titleObject(clip, &xml));
        result.insert(QStringLiteral("id"), binClipWireId(clip));
    } else {
        result.insert(QStringLiteral("bin_session_id"), binId);
    }
    result.insert(QStringLiteral("hint"),
                  QStringLiteral("Editable title clip in the bin (not an image). Insert it with clip_insert (bin_id above) on a video track, "
                                 "and re-edit the text any time with title_edit action \"update\"."));
    return ToolResult::ok(result);
}

ToolResult titleUpdate(const QJsonObject &args, bool dryRun)
{
    KdenliveDoc *doc = currentDoc();
    ToolResult typeError;
    if (!checkArgType(args, QStringLiteral("id"), QJsonValue::String, QStringLiteral("string"), typeError)) {
        return typeError;
    }
    if (args.contains(QStringLiteral("template")) || args.contains(QStringLiteral("folder_id"))) {
        return invalidArg(QStringLiteral("\"template\" and \"folder_id\" are create-only; update edits the existing clip in place. Omit them."));
    }
    const QString rawId = args.value(QStringLiteral("id")).toString();
    if (rawId.isEmpty()) {
        return invalidArg(QStringLiteral("title_edit update needs an \"id\" (\"bin:<uuid>\" from title_edit create or bin_list)."));
    }
    ToolResult error;
    auto clip = resolveTitleClip(rawId, error);
    if (!clip) {
        return error;
    }
    // Start from the current style so partial updates keep the rest.
    TitleStyle style;
    QDomDocument xml;
    const QString xmldata = waitForXmlData(clip);
    if (xmldata.isEmpty() || !xml.setContent(xmldata)) {
        return codedError(QStringLiteral("unsupported"),
                          QStringLiteral("Title clip '%1' has no embedded title document (it may reference an external .kdenlivetitle file). "
                                         "Recreate it with title_edit create so its text lives in the project, then update that clip.")
                              .arg(rawId));
    }
    QDomElement root = xml.documentElement();
    if (root.tagName() != QLatin1String("kdenlivetitle")) {
        return codedError(QStringLiteral("unsupported"),
                          QStringLiteral("Title clip '%1' has a malformed title document (root element is not <kdenlivetitle>). "
                                         "Recreate it with title_edit create.")
                              .arg(rawId));
    }
    QDomElement firstTextItem;
    QDomElement secondTextItem;
    QDomElement barItem;
    for (QDomElement item = root.firstChildElement(QStringLiteral("item")); !item.isNull();
         item = item.nextSiblingElement(QStringLiteral("item"))) {
        const QString type = item.attribute(QStringLiteral("type"));
        if (type == QLatin1String("QGraphicsTextItem")) {
            if (firstTextItem.isNull()) {
                firstTextItem = item;
            } else if (secondTextItem.isNull()) {
                secondTextItem = item;
            }
        } else if (type == QLatin1String("QGraphicsRectItem") && barItem.isNull()) {
            barItem = item;
        }
        if (!firstTextItem.isNull() && !secondTextItem.isNull() && !barItem.isNull()) {
            break; // everything update needs is found
        }
    }
    if (firstTextItem.isNull()) {
        return codedError(QStringLiteral("unsupported"),
                          QStringLiteral("Title clip '%1' contains no text item to edit. Recreate it with title_edit create.").arg(rawId));
    }
    const QDomElement content = firstTextItem.firstChildElement(QStringLiteral("content"));
    style.text = plainTextOf(content);
    style.fontFamily = content.attribute(QStringLiteral("font"), style.fontFamily);
    style.fontSize = content.attribute(QStringLiteral("font-pixel-size")).toInt();
    style.bold = content.attribute(QStringLiteral("font-weight")).toInt() >= 63;
    style.italic = content.attribute(QStringLiteral("font-italic")).toInt() != 0;
    style.color = colorFromAttr(content.attribute(QStringLiteral("font-color")), style.color);
    style.outlineColor = colorFromAttr(content.attribute(QStringLiteral("font-outline-color")), style.outlineColor);
    style.outlineWidth = content.attribute(QStringLiteral("font-outline")).toDouble();
    if (!secondTextItem.isNull()) {
        style.subtitleText = plainTextOf(secondTextItem.firstChildElement(QStringLiteral("content")));
    }
    // Clamp inherited values to the same ranges readStyle enforces for
    // explicit args: a clip authored elsewhere may carry e.g.
    // font-pixel-size=100000 or font-outline=10000, which otherwise
    // survives a text-only update and can hang/OOM the title producer.
    // Marking them Given makes applyToItem rewrite the sanitized value.
    if (style.fontSize > 400) {
        style.fontSize = 400;
        style.fontSizeGiven = true;
    }
    if (style.outlineWidth < 0 || style.outlineWidth > 20) {
        style.outlineWidth = qBound(0.0, style.outlineWidth, 20.0);
        style.outlineWidthGiven = true;
    }
    if (style.fontFamily.size() > 100) {
        style.fontFamily = QStringLiteral("Sans Serif");
        style.fontFamilyGiven = true;
    }
    if (!readStyle(args, false, style, error)) {
        return error;
    }
    if (style.textGiven && style.text.trimmed().isEmpty()) {
        return invalidArg(QStringLiteral("\"text\" cannot be empty. Pass the new title string (up to 2000 characters), or delete the clip with bin_edit."));
    }
    const int durationAttr = root.attribute(QStringLiteral("duration")).toInt();
    int duration = durationAttr > 0 ? durationAttr : root.attribute(QStringLiteral("out")).toInt() + 1; // never frameDuration(): waits on load task headless
    const bool durationGiven = args.contains(QStringLiteral("duration_frames"));
    const int previousDuration = duration;
    if (durationGiven && !readDuration(args, duration, error)) {
        return error;
    }
    QString newName;
    if (!readName(args, newName, error)) {
        return error;
    }
    const int rootWidth = root.attribute(QStringLiteral("width")).toInt();
    const int rootHeight = root.attribute(QStringLiteral("height")).toInt();
    const int width = rootWidth > 0 ? qMin(rootWidth, 32768) : doc->width();
    const int height = rootHeight > 0 ? qMin(rootHeight, 32768) : doc->height();
    const int fontSize = effectiveFontSize(style, height);

    const int existingSubSize = secondTextItem.isNull()
                                    ? 0
                                    : secondTextItem.firstChildElement(QStringLiteral("content")).attribute(QStringLiteral("font-pixel-size")).toInt();
    const bool clearSubtitle = style.subtitleGiven && style.subtitleText.isEmpty() && !secondTextItem.isNull();
    if (style.backgroundGiven && barItem.isNull()) {
        return invalidArg(QStringLiteral("This title has no background bar item, so \"background_color\" has nothing to recolor. "
                                         "It applies to lower-third titles; recreate with title_edit create template \"lower-third\" if you need a bar."));
    }
    // Rich-text runs (<richtext> etc.) override the plain attributes in
    // the titler/MLT, so a real text/style change must drop them or the
    // edit would silently not show. Anything else leaves them intact.
    auto richWouldBeRemoved = [&style](const QDomElement &item, const QString &text, bool textGiven) {
        const QDomElement c = item.firstChildElement(QStringLiteral("content"));
        return hasRichChildren(c) && (styleFieldGiven(style) || (textGiven && plainTextOf(c) != text));
    };
    const bool richRemoved = (!firstTextItem.isNull() && richWouldBeRemoved(firstTextItem, style.text, style.textGiven))
                             || (!secondTextItem.isNull() && !clearSubtitle
                                 && richWouldBeRemoved(secondTextItem, style.subtitleText, style.subtitleGiven));

    if (dryRun) {
        QJsonObject plan;
        plan.insert(QStringLiteral("action"), QStringLiteral("update"));
        plan.insert(QStringLiteral("title"), titleObject(clip, &xml));
        plan.insert(QStringLiteral("new_text"), style.text);
        plan.insert(QStringLiteral("duration_frames"), duration);
        plan.insert(QStringLiteral("rich_text_formatting_would_be_removed"), richRemoved);
        plan.insert(QStringLiteral("subtitle_would_be_cleared"), clearSubtitle);
        return ToolResult::ok(plan);
    }

    const QString xmlBefore = xml.toString();

    // Rewrite only what the caller passed, in place: other items
    // (images, rects, viewports, animation) and unmodeled attributes
    // (shadow, typewriter, gradient, letter-spacing, underline) are
    // preserved exactly as authored.
    auto applyToItem = [&style](QDomElement &item, const QString &text, bool textGiven, int size, bool sizeGiven) {
        QDomElement c = item.firstChildElement(QStringLiteral("content"));
        if (c.isNull()) { // malformed item: mutating a null element is a silent no-op
            c = item.ownerDocument().createElement(QStringLiteral("content"));
            item.appendChild(c);
        }
        if (style.colorGiven) {
            c.setAttribute(QStringLiteral("font-color"), colorAttr(style.color));
        }
        if (style.outlineColorGiven) {
            c.setAttribute(QStringLiteral("font-outline-color"), colorAttr(style.outlineColor));
        }
        if (sizeGiven) {
            c.setAttribute(QStringLiteral("font-pixel-size"), size);
        }
        if (style.italicGiven) {
            c.setAttribute(QStringLiteral("font-italic"), style.italic ? 1 : 0);
        }
        if (style.boldGiven) {
            c.setAttribute(QStringLiteral("font-weight"), style.bold ? 75 : 50);
        }
        if (style.fontFamilyGiven) {
            c.setAttribute(QStringLiteral("font"), style.fontFamily);
        }
        if (style.outlineWidthGiven) {
            c.setAttribute(QStringLiteral("font-outline"), QString::number(style.outlineWidth, 'f', 1));
        }
        const bool textChanged = textGiven && plainTextOf(c) != text;
        if (textChanged || styleFieldGiven(style)) {
            // Drop rich-text child elements; keep the plain text node.
            QDomNode node = c.firstChild();
            while (!node.isNull()) {
                const QDomNode next = node.nextSibling();
                if (node.isElement()) {
                    c.removeChild(node);
                }
                node = next;
            }
        }
        if (textGiven) {
            QDomNode node = c.firstChild();
            while (!node.isNull()) {
                const QDomNode next = node.nextSibling();
                if (node.isText() || node.isCDATASection()) {
                    c.removeChild(node);
                }
                node = next;
            }
            c.insertBefore(item.ownerDocument().createTextNode(text), c.firstChild());
        }
    };
    if (style.textGiven || styleFieldGiven(style)) {
        applyToItem(firstTextItem, style.text, style.textGiven, fontSize, style.fontSizeGiven);
    }
    if (clearSubtitle) {
        root.removeChild(secondTextItem);
    } else if (!secondTextItem.isNull() && (style.subtitleGiven || styleFieldGiven(style))) {
        // Keep the subtitle's own size unless font_size was passed
        // (then it tracks the main text at 55%, as on create).
        const int subSize = style.fontSizeGiven ? qMax(8, int(fontSize * 0.55 + 0.5)) : existingSubSize;
        applyToItem(secondTextItem, style.subtitleText, style.subtitleGiven, subSize, style.fontSizeGiven);
    } else if (secondTextItem.isNull() && style.subtitleGiven && !style.subtitleText.isEmpty()) {
        const int subSize = qMax(8, int(fontSize * 0.55 + 0.5));
        const QDomElement pos = firstTextItem.firstChildElement(QStringLiteral("position"));
        const double x = pos.attribute(QStringLiteral("x")).toDouble();
        const double y = pos.attribute(QStringLiteral("y")).toDouble() + fontSize * 1.25;
        int maxZ = 0;
        for (QDomElement child = root.firstChildElement(); !child.isNull(); child = child.nextSiblingElement()) {
            maxZ = qMax(maxZ, child.attribute(QStringLiteral("z-index")).toInt());
        }
        root.appendChild(makeTextItem(xml, maxZ + 1, style, subSize, style.subtitleText, x, y));
    }
    if (style.backgroundGiven && !barItem.isNull()) {
        QDomElement barContent = barItem.firstChildElement(QStringLiteral("content"));
        if (barContent.isNull()) {
            barContent = xml.createElement(QStringLiteral("content"));
            barItem.appendChild(barContent);
        }
        barContent.setAttribute(QStringLiteral("brushcolor"), colorAttr(style.backgroundColor));
    }
    if (style.positionGiven || style.x >= 0 || style.y >= 0) {
        const QSizeF box = textBox(style, fontSize, style.text);
        double x = (width - box.width()) / 2.0;
        double y = (height - box.height()) / 2.0;
        if (style.position == QLatin1String("top")) {
            y = height * 0.06;
        } else if (style.position == QLatin1String("bottom") || style.position == QLatin1String("lower-left")) {
            y = height * 0.94 - box.height();
            if (style.position == QLatin1String("lower-left")) {
                x = width * 0.05;
            }
        }
        if (style.x >= 0) {
            x = style.x * width;
        }
        if (style.y >= 0) {
            y = style.y * height;
        }
        QDomElement pos = firstTextItem.firstChildElement(QStringLiteral("position"));
        if (pos.isNull()) {
            pos = xml.createElement(QStringLiteral("position"));
            firstTextItem.insertBefore(pos, firstTextItem.firstChild());
        }
        pos.setAttribute(QStringLiteral("x"), QString::number(x, 'f', 1));
        pos.setAttribute(QStringLiteral("y"), QString::number(y, 'f', 1));
    }
    root.setAttribute(QStringLiteral("out"), qMax(0, duration - 1));
    if (duration != previousDuration || (root.hasAttribute(QStringLiteral("duration")) && durationAttr != duration)) {
        // Keep "duration" in sync: the titler and template loader prefer
        // it over "out", so a stale value resurrects the old duration.
        root.setAttribute(QStringLiteral("duration"), duration);
    }

    // A no-op update (no fields, or values already current) must not
    // push an undo step, mark the project modified or detach the clip
    // from an external title file.
    const bool xmlChanged = xml.toString() != xmlBefore;
    const bool nameChanged = !newName.isEmpty() && newName != clip->name();
    if (!xmlChanged && !nameChanged && duration == previousDuration) {
        QJsonObject result;
        result.insert(QStringLiteral("action"), QStringLiteral("update"));
        result.insert(QStringLiteral("changed"), false);
        result.insert(QStringLiteral("title"), titleObject(clip, &xml));
        result.insert(QStringLiteral("id"), binClipWireId(clip));
        return ToolResult::ok(result);
    }

    // Same property dance as Bin's title edit (minus the dialog):
    // xmldata + force_reload, detach from any external title file so
    // the edit lives in the project only, undoable via setProperties.
    QMap<QString, QString> newProps;
    newProps.insert(QStringLiteral("xmldata"), xml.toString());
    if (!clip->getProducerProperty(QStringLiteral("resource")).isEmpty()) {
        newProps.insert(QStringLiteral("resource"), QString());
    }
    if (duration != previousDuration) {
        newProps.insert(QStringLiteral("out"), QString::fromUtf8(clip->framesToTime(duration - 1)));
        newProps.insert(QStringLiteral("kdenlive:duration"), QString::fromUtf8(clip->framesToTime(duration)));
    }
    if (!newName.isEmpty()) {
        newProps.insert(QStringLiteral("kdenlive:clipname"), newName);
    }
    QMap<QString, QString> oldProps = clip->currentProperties(newProps);
    newProps.insert(QStringLiteral("force_reload"), QStringLiteral("1"));
    oldProps.insert(QStringLiteral("force_reload"), QStringLiteral("1"));
    auto apply = [clip](const QMap<QString, QString> &props) {
        clip->setProperties(props);
        return true;
    };
    apply(newProps);
    Fun undo = [apply, oldProps]() { return apply(oldProps); };
    Fun redo = [apply, newProps]() { return apply(newProps); };
    pCore->pushUndo(undo, redo, QStringLiteral("Edit title"));
    doc->setModified(true);
    QJsonObject result;
    result.insert(QStringLiteral("action"), QStringLiteral("update"));
    result.insert(QStringLiteral("changed"), true);
    result.insert(QStringLiteral("rich_text_formatting_removed"), richRemoved);
    result.insert(QStringLiteral("title"), titleObject(clip, &xml));
    result.insert(QStringLiteral("id"), binClipWireId(clip));
    return ToolResult::ok(result);
}

ToolResult titleEditTool(const QJsonObject &args)
{
    ToolResult typeError;
    if (!checkArgType(args, QStringLiteral("action"), QJsonValue::String, QStringLiteral("string"), typeError)) {
        return typeError;
    }
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("get")) {
        if (!currentDoc()) {
            return noProjectError();
        }
        ToolResult typeError;
        if (!checkArgType(args, QStringLiteral("id"), QJsonValue::String, QStringLiteral("string"), typeError)) {
            return typeError;
        }
        for (const QString &field : args.keys()) {
            if (field != QLatin1String("action") && field != QLatin1String("id") && field != QLatin1String("dry_run")
                && field != QLatin1String("expected_revision")) {
                return invalidArg(QStringLiteral("title_edit get only takes \"id\"; got \"%1\". Use update to change a title.").arg(field));
            }
        }
        const QString rawId = args.value(QStringLiteral("id")).toString();
        if (rawId.isEmpty()) {
            return invalidArg(QStringLiteral("title_edit get needs an \"id\" (\"bin:<uuid>\" from title_edit create or bin_list)."));
        }
        ToolResult error;
        auto clip = resolveTitleClip(rawId, error);
        if (!clip) {
            return error;
        }
        QDomDocument xml;
        const QString xmldata = waitForXmlData(clip, 2000);
        if (xmldata.isEmpty() || !xml.setContent(xmldata) || xml.documentElement().tagName() != QLatin1String("kdenlivetitle")) {
            return codedError(QStringLiteral("unsupported"),
                              QStringLiteral("Title clip '%1' has no embedded title document (it may reference an external .kdenlivetitle file). "
                                             "Recreate it with title_edit create so its text lives in the project.")
                                  .arg(rawId));
        }
        QJsonObject result;
        result.insert(QStringLiteral("action"), QStringLiteral("get"));
        result.insert(QStringLiteral("title"), titleObject(clip));
        return ToolResult::ok(result);
    }
    if (action != QLatin1String("create") && action != QLatin1String("update")) {
        return invalidArg(QStringLiteral("Unknown title_edit action '%1'. Use create, update or get.").arg(action));
    }
    return runMutation(QStringLiteral("title_edit ") + action, args, [args, action](bool dryRun) -> ToolResult {
        if (!currentDoc()) {
            return noProjectError();
        }
        return action == QLatin1String("create") ? titleCreate(args, dryRun) : titleUpdate(args, dryRun);
    });
}

} // namespace

void registerTitlesWriteTools(ToolRegistry &registry)
{
    ToolDef def;
    def.name = QStringLiteral("title_edit");
    def.title = QStringLiteral("Create and edit title clips");
    def.description = QStringLiteral(
        "Editable title clips (never rasterized images). action create (text, template simple|lower-third, subtitle_text?, name?, "
        "duration_frames?, folder_id?, font_family?, font_size?, bold?, italic?, color?, outline_color?, outline_width?, "
        "background_color? lower-third only, position center|top|bottom|lower-left, position_x/position_y 0..1) makes a bin title clip "
        "to insert with clip_insert; update (id + only the fields to change) rewrites those fields in place, preserving other title "
        "items and unmodeled attributes (subtitle_text \"\" clears the second line; a no-op update reports changed:false and pushes no "
        "undo; changing text/style of a titler-authored title drops its rich-text formatting, reported as rich_text_formatting_removed); "
        "get (id) reads the current text/style (texts capped at 100, see text_item_count/texts_truncated). Fields that do not apply to "
        "the action (id on create, template/folder_id on update, edit fields on get) are errors, not ignored. Colors are \"#RGB\", "
        "\"#RRGGBB\" or \"#RRGGBBAA\" (alpha last). Mutations accept dry_run and expected_revision and are one undo step.");
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp(QStringLiteral("What to do."), {QStringLiteral("create"), QStringLiteral("update"), QStringLiteral("get")}));
    properties.insert(QStringLiteral("id"), stringProp(QStringLiteral("Title bin clip id \"bin:<uuid>\": required for update/get, an error on create.")));
    QJsonObject textProp = stringProp(QStringLiteral(
        "Main title text: non-empty, up to 2000 characters, no XML-invalid control characters (required for create; cannot be emptied on update)."));
    textProp.insert(QStringLiteral("maxLength"), 2000);
    properties.insert(QStringLiteral("text"), textProp);
    QJsonObject subtitleTextProp = stringProp(QStringLiteral(
        "Smaller second line, up to 2000 characters (lower-third template, or under the main text); \"\" on update clears it."));
    subtitleTextProp.insert(QStringLiteral("maxLength"), 2000);
    properties.insert(QStringLiteral("subtitle_text"), subtitleTextProp);
    properties.insert(QStringLiteral("template"),
                      enumProp(QStringLiteral("Create template (default simple; create only, an error on update)."), {QStringLiteral("simple"), QStringLiteral("lower-third")}));
    QJsonObject nameProp = stringProp(QStringLiteral("Bin clip name, up to 200 characters (create default: start of the text; update renames)."));
    nameProp.insert(QStringLiteral("maxLength"), 200);
    properties.insert(QStringLiteral("name"), nameProp);
    properties.insert(QStringLiteral("duration_frames"),
                      intProp(QStringLiteral("Clip duration in frames, 1-360000 (default: title duration setting)."), 1, 360000));
    properties.insert(QStringLiteral("folder_id"),
                      stringProp(QStringLiteral("Target bin folder \"folder:<id>\" from bin_list; omit for bin root (create only, an error on update).")));
    QJsonObject fontFamilyProp = stringProp(QStringLiteral(
        "Font family name, non-empty, up to 100 characters (default \"Sans Serif\"; a missing font is accepted and falls back at render)."));
    fontFamilyProp.insert(QStringLiteral("minLength"), 1);
    fontFamilyProp.insert(QStringLiteral("maxLength"), 100);
    properties.insert(QStringLiteral("font_family"), fontFamilyProp);
    properties.insert(QStringLiteral("font_size"), numberProp(QStringLiteral("Font size in pixels, 8-400 (default ~7% of frame height)."), 8, 400));
    properties.insert(QStringLiteral("bold"), boolProp(QStringLiteral("Bold text (default true).")));
    properties.insert(QStringLiteral("italic"), boolProp(QStringLiteral("Italic text (default false).")));
    const auto colorProp = [](const QString &description) {
        QJsonObject color = stringProp(description);
        color.insert(QStringLiteral("pattern"), QStringLiteral("^#([0-9A-Fa-f]{3}|[0-9A-Fa-f]{6}|[0-9A-Fa-f]{8})$"));
        return color;
    };
    properties.insert(QStringLiteral("color"),
                      colorProp(QStringLiteral("Text color \"#RGB\", \"#RRGGBB\" or \"#RRGGBBAA\" (alpha last; default \"#FFFFFF\").")));
    properties.insert(QStringLiteral("outline_color"),
                      colorProp(QStringLiteral("Outline color \"#RGB\", \"#RRGGBB\" or \"#RRGGBBAA\" (alpha last; default \"#000000\").")));
    properties.insert(QStringLiteral("outline_width"), numberProp(QStringLiteral("Outline width in pixels, 0-20 (default 2, 0 disables)."), 0, 20));
    properties.insert(QStringLiteral("background_color"),
                      colorProp(QStringLiteral("Lower-third bar color \"#RGB\", \"#RRGGBB\" or \"#RRGGBBAA\" (alpha last; default \"#000000A0\"). "
                                               "Only for template lower-third / a title with a bar item; otherwise an error, not a no-op.")));
    properties.insert(QStringLiteral("position"),
                      enumProp(QStringLiteral("Placement preset (default center; lower-third ignores the preset, position_x/position_y still apply)."),
                               {QStringLiteral("center"), QStringLiteral("top"), QStringLiteral("bottom"), QStringLiteral("lower-left")}));
    properties.insert(QStringLiteral("position_x"), numberProp(QStringLiteral("Exact text left edge, 0.0-1.0 of frame width (overrides preset)."), 0, 1));
    properties.insert(QStringLiteral("position_y"), numberProp(QStringLiteral("Exact text top edge, 0.0-1.0 of frame height (overrides preset)."), 0, 1));
    def.inputSchema = mutationArgsSchema(properties, {QStringLiteral("action")});
    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false);
    annotations.insert(QStringLiteral("destructiveHint"), false);
    annotations.insert(QStringLiteral("idempotentHint"), false);
    annotations.insert(QStringLiteral("openWorldHint"), false);
    def.annotations = annotations;
    def.handler = [](const QJsonObject &args) { return titleEditTool(args); };
    registry.addTool(std::move(def));
}

} // namespace Mcp
