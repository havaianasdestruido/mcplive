/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "xml.hpp"
#include <QDebug>
#include <QFile>
#include <QSaveFile>


namespace {
// a17-fuzz: nesting-depth scanner (see xml.hpp). Templated on the code unit
// so UTF-8 bytes (ASCII delimiters can never appear inside a multi-byte
// sequence) and UTF-16 text share one implementation.
template <typename Char> bool nestingExceeds(const Char *data, qsizetype size, int maxDepth)
{
    auto startsWith = [&](qsizetype pos, const char *prefix) {
        for (qsizetype i = 0; prefix[i] != '\0'; ++i) {
            if (pos + i >= size || data[pos + i] != Char(prefix[i])) {
                return false;
            }
        }
        return true;
    };
    auto findFrom = [&](qsizetype pos, const char *needle) {
        for (qsizetype i = pos; i < size; ++i) {
            if (startsWith(i, needle)) {
                return i;
            }
        }
        return size;
    };
    int depth = 0;
    qsizetype i = 0;
    while (i < size) {
        if (data[i] != Char('<')) {
            ++i;
            continue;
        }
        if (startsWith(i, "<!--")) {
            i = findFrom(i + 4, "-->");
            i = qMin(size, i + 3);
            continue;
        }
        if (startsWith(i, "<![CDATA[")) {
            i = findFrom(i + 9, "]]>");
            i = qMin(size, i + 3);
            continue;
        }
        if (startsWith(i, "<?")) {
            i = findFrom(i + 2, "?>");
            i = qMin(size, i + 2);
            continue;
        }
        if (startsWith(i, "<!")) {
            // DOCTYPE or other declaration: skip to '>', honoring quotes and
            // an internal subset [...] which may itself contain '>'.
            i += 2;
            int brackets = 0;
            Char quote = Char(0);
            while (i < size) {
                const Char c = data[i];
                if (quote != Char(0)) {
                    if (c == quote) {
                        quote = Char(0);
                    }
                } else if (c == Char('"') || c == Char('\'')) {
                    quote = c;
                } else if (c == Char('[')) {
                    ++brackets;
                } else if (c == Char(']')) {
                    brackets = qMax(0, brackets - 1);
                } else if (c == Char('>') && brackets == 0) {
                    ++i;
                    break;
                }
                ++i;
            }
            continue;
        }
        const bool closing = startsWith(i, "</");
        // Scan the tag to '>', honoring quoted attribute values.
        qsizetype j = i + (closing ? 2 : 1);
        Char quote = Char(0);
        Char lastNonSpace = Char(0);
        bool terminated = false;
        while (j < size) {
            const Char c = data[j];
            if (quote != Char(0)) {
                if (c == quote) {
                    quote = Char(0);
                }
            } else if (c == Char('"') || c == Char('\'')) {
                quote = c;
            } else if (c == Char('>')) {
                terminated = true;
                break;
            } else if (c != Char(' ') && c != Char('\t') && c != Char('\n') && c != Char('\r')) {
                lastNonSpace = c;
            }
            ++j;
        }
        if (!terminated) {
            return false; // malformed; let the real parser report it
        }
        if (closing) {
            depth = qMax(0, depth - 1);
        } else if (lastNonSpace != Char('/')) {
            ++depth;
            if (depth > maxDepth) {
                return true;
            }
        }
        i = j + 1;
    }
    return false;
}
} // namespace

bool Xml::xmlExceedsNestingDepth(const QByteArray &data, int maxDepth)
{
    // QDomDocument also accepts UTF-16 with a BOM; scan that decoded, or a
    // forged UTF-16 project would bypass the guard entirely.
    if (data.size() >= 2 && ((uchar(data.at(0)) == 0xFF && uchar(data.at(1)) == 0xFE) || (uchar(data.at(0)) == 0xFE && uchar(data.at(1)) == 0xFF))) {
        return xmlExceedsNestingDepth(QString::fromUtf16(reinterpret_cast<const char16_t *>(data.constData()), data.size() / 2), maxDepth);
    }
    return nestingExceeds(data.constData(), data.size(), maxDepth);
}

bool Xml::xmlExceedsNestingDepth(const QString &data, int maxDepth)
{
    return nestingExceeds(reinterpret_cast<const char16_t *>(data.constData()), data.size(), maxDepth);
}

// static
bool Xml::docContentFromFile(QDomDocument &doc, const QString &fileName, bool namespaceProcessing)
{
    QFile file(fileName);
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Failed to open file" << file.fileName() << "for reading";
        return false;
    }
    QDomDocument::ParseOption options = QDomDocument::ParseOption::Default;
    if (namespaceProcessing) {
        options = QDomDocument::ParseOption::UseNamespaceProcessing;
    }
    if (!doc.setContent(&file, options)) {
        qWarning() << "Failed to parse file" << file.fileName() << "to QDomDocument";
        file.close();
        return false;
    }
    file.close();
    return true;
}

bool Xml::docContentToFile(const QDomDocument &doc, const QString &fileName)
{
    QSaveFile file(fileName);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        qWarning() << "Cannot write to file" << file.fileName();
        return false;
    }
    file.write(doc.toString().toUtf8());
    if (!file.commit()) {
        qWarning() << "Error while writing to file" << file.fileName();
        return false;
    }
    return true;
}

QString Xml::getSubTagContent(const QDomElement &element, const QString &tagName)
{
    QVector<QDomNode> nodeList = getDirectChildrenByTagName(element, tagName);
    if (!nodeList.isEmpty()) {
        if (nodeList.size() > 1) {
            QString str;
            QTextStream stream(&str);
            element.save(stream, 4);
            qWarning() << str << "provides several " << tagName << ". We keep only first one.";
        }
        const QString content = nodeList.first().toElement().text();
        return content;
    }
    return QString();
}

std::pair<QString, QString> Xml::getSubTagContentAndContext(const QDomElement &element, const QString &tagName)
{
    QVector<QDomNode> nodeList = getDirectChildrenByTagName(element, tagName);
    if (!nodeList.isEmpty()) {
        if (nodeList.size() > 1) {
            QString str;
            QTextStream stream(&str);
            element.save(stream, 4);
            qWarning() << str << "provides several " << tagName << ". We keep only first one.";
        }
        return {nodeList.first().toElement().text(), nodeList.first().toElement().attribute(QStringLiteral("context"))};
    }
    return {};
}

QVector<QDomNode> Xml::getDirectChildrenByTagName(const QDomElement &element, const QString &tagName)
{
    auto children = element.childNodes();
    QVector<QDomNode> result;
    for (int i = 0; i < children.count(); ++i) {
        if (children.item(i).isNull() || !children.item(i).isElement()) {
            continue;
        }
        QDomElement child = children.item(i).toElement();
        if (child.tagName() == tagName) {
            result.push_back(child);
        }
    }
    return result;
}

namespace {
// Pre-order DFS in document order (the same order elementsByTagName
// returns), stopping at the first match. elementsByTagName always walks
// the whole subtree and materializes a QDomNodeList, even when the match
// is the first descendant -- the common case on project open, where
// getXmlProperty() is called on playlist/producer elements of a large
// document (docproperties, resource, kdenlive:id, ...).
bool findTagContentByAttribute(const QDomElement &element, const QString &tagName, const QString &attribute, const QString &value, QString &result)
{
    for (QDomNode node = element.firstChild(); !node.isNull(); node = node.nextSibling()) {
        if (!node.isElement()) {
            continue;
        }
        const QDomElement elem = node.toElement();
        if (elem.tagName() == tagName && elem.hasAttribute(attribute) && elem.attribute(attribute) == value) {
            result = elem.text();
            return true;
        }
        if (findTagContentByAttribute(elem, tagName, attribute, value, result)) {
            return true;
        }
    }
    return false;
}
} // namespace

QString Xml::getTagContentByAttribute(const QDomElement &element, const QString &tagName, const QString &attribute, const QString &value,
                                      const QString &defaultReturn, bool directChildren)
{
    if (!directChildren) {
        QString result;
        return findTagContentByAttribute(element, tagName, attribute, value, result) ? result : defaultReturn;
    }
    const QDomNodeList nodes = element.childNodes();
    for (int i = 0; i < nodes.count(); ++i) {
        auto current = nodes.item(i);
        if (current.isNull() || !current.isElement()) {
            continue;
        }
        auto elem = current.toElement();
        if (elem.tagName() == tagName && elem.hasAttribute(attribute)) {
            if (elem.attribute(attribute) == value) {
                return elem.text();
            }
        }
    }
    return defaultReturn;
}

void Xml::addXmlProperties(QDomElement &element, const std::unordered_map<QString, QString> &properties)
{
    for (const auto &p : properties) {
        QDomElement prop = element.ownerDocument().createElement(QStringLiteral("property"));
        prop.setAttribute(QStringLiteral("name"), p.first);
        QDomText value = element.ownerDocument().createTextNode(p.second);
        prop.appendChild(value);
        element.appendChild(prop);
    }
}

void Xml::addXmlProperties(QDomElement &element, const QMap<QString, QString> &properties)
{
    QMapIterator<QString, QString> i(properties);
    while (i.hasNext()) {
        i.next();
        QDomElement prop = element.ownerDocument().createElement(QStringLiteral("property"));
        prop.setAttribute(QStringLiteral("name"), i.key());
        QDomText value = element.ownerDocument().createTextNode(i.value());
        prop.appendChild(value);
        element.appendChild(prop);
    }
}

QString Xml::getXmlProperty(const QDomElement &element, const QString &propertyName, const QString &defaultReturn)
{
    return Xml::getTagContentByAttribute(element, QStringLiteral("property"), QStringLiteral("name"), propertyName, defaultReturn, false);
}

QString Xml::getXmlParameter(const QDomElement &element, const QString &propertyName, const QString &defaultReturn)
{
    return Xml::getTagContentByAttribute(element, QStringLiteral("parameter"), QStringLiteral("name"), propertyName, defaultReturn, false);
}

void Xml::setXmlProperty(QDomElement element, const QString &propertyName, const QString &value)
{
    QDomNodeList params = element.elementsByTagName(QStringLiteral("property"));
    // Update property if it already exists
    bool found = false;
    for (int i = 0; i < params.count(); ++i) {
        QDomElement e = params.item(i).toElement();
        if (e.attribute(QStringLiteral("name")) == propertyName) {
            if (e.hasChildNodes()) {
                e.firstChild().setNodeValue(value);
            } else {
                QDomText resourceValue = element.ownerDocument().createTextNode(value);
                e.appendChild(resourceValue);
            }
            found = true;
            break;
        }
    }
    if (!found) {
        // create property
        QMap<QString, QString> map;
        map.insert(propertyName, value);
        addXmlProperties(element, map);
    }
}

void Xml::setXmlParameter(const QDomElement &element, const QString &propertyName, const QString &value)
{
    QDomNodeList params = element.elementsByTagName(QStringLiteral("parameter"));
    // Update property if it already exists
    for (int i = 0; i < params.count(); ++i) {
        QDomElement e = params.item(i).toElement();
        if (e.attribute(QStringLiteral("name")) == propertyName) {
            e.setAttribute(QStringLiteral("value"), value);
            break;
        }
    }
}

bool Xml::hasXmlParameter(const QDomElement &element, const QString &propertyName)
{
    QDomNodeList params = element.elementsByTagName(QStringLiteral("parameter"));
    for (int i = 0; i < params.count(); ++i) {
        QDomElement e = params.item(i).toElement();
        if (e.attribute(QStringLiteral("name")) == propertyName) {
            return true;
        }
    }
    return false;
}

bool Xml::hasXmlProperty(const QDomElement &element, const QString &propertyName)
{
    QDomNodeList params = element.elementsByTagName(QStringLiteral("property"));
    for (int i = 0; i < params.count(); ++i) {
        QDomElement e = params.item(i).toElement();
        if (e.attribute(QStringLiteral("name")) == propertyName) {
            return true;
        }
    }
    return false;
}

QMap<QString, QString> Xml::getXmlPropertyByWildcard(const QDomElement &element, const QString &propertyName)
{
    QMap<QString, QString> props;
    QDomNodeList params = element.elementsByTagName(QStringLiteral("property"));
    for (int i = 0; i < params.count(); ++i) {
        QDomElement e = params.item(i).toElement();
        if (propertyName.isEmpty() || e.attribute(QStringLiteral("name")).startsWith(propertyName)) {
            props.insert(e.attribute(QStringLiteral("name")), e.text());
        }
    }
    return props;
}

void Xml::removeXmlProperty(QDomElement effect, const QString &name)
{
    QDomNodeList params = effect.elementsByTagName(QStringLiteral("property"));
    for (int i = 0; i < params.count(); ++i) {
        QDomElement e = params.item(i).toElement();
        if (e.attribute(QStringLiteral("name")) == name) {
            // elementsByTagName also finds properties nested below effect
            // (e.g. inside a filter); removeChild on effect would silently
            // fail for those, so remove through the actual parent.
            QDomNode parent = params.item(i).parentNode();
            if (!parent.isNull()) {
                parent.removeChild(params.item(i));
            }
            break;
        }
    }
}

void Xml::renameXmlProperty(const QDomElement &effect, const QString &oldName, const QString &newName)
{
    QDomNodeList params = effect.elementsByTagName(QStringLiteral("property"));
    // Update property if it already exists
    for (int i = 0; i < params.count(); ++i) {
        QDomElement e = params.item(i).toElement();
        if (e.attribute(QStringLiteral("name")) == oldName) {
            e.setAttribute(QStringLiteral("name"), newName);
            break;
        }
    }
}

void Xml::removeMetaProperties(QDomElement producer)
{
    QDomNodeList params = producer.elementsByTagName(QStringLiteral("property"));
    for (int i = 0; i < params.count(); ++i) {
        QDomElement e = params.item(i).toElement();
        if (e.attribute(QStringLiteral("name")).startsWith(QLatin1String("meta"))) {
            // Same nested-property case as removeXmlProperty: removing via
            // producer fails for nested meta properties, and the --i/++i
            // retry then loops forever on a crafted project file.
            QDomNode parent = params.item(i).parentNode();
            if (!parent.isNull() && !parent.removeChild(params.item(i)).isNull()) {
                --i;
            }
        }
    }
}
