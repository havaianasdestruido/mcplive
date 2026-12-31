/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "onlineresources/credits.hpp"

#include <QJsonDocument>
#include <QSaveFile>
#include <QSet>

#include <algorithm>

namespace Credits {
namespace {

constexpr int kMaxFieldChars = 500;
constexpr int kMaxUrlChars = 2000;

// Fields come from remote APIs / search results: never let them
// inject extra lines into a title or description, and never emit
// a non-web URL (javascript:, file:, data:) into published text.
QString cleanField(const QString &in)
{
    QString out;
    out.reserve(in.size());
    for (const QChar c : in) {
        out.append(c.isPrint() ? c : QLatin1Char(' '));
    }
    return out.simplified().left(kMaxFieldChars);
}

QString cleanUrl(const QString &in)
{
    const QString url = in.trimmed().left(kMaxUrlChars);
    if (url.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive) ||
        url.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive)) {
        // No whitespace/control inside a URL we print bare.
        for (const QChar c : url) {
            if (!c.isPrint() || c.isSpace()) {
                return QString();
            }
        }
        return url;
    }
    return QString();
}

Entry sanitized(const Entry &e)
{
    Entry out;
    out.provider = cleanField(e.provider).toLower();
    out.providerId = cleanField(e.providerId);
    out.title = cleanField(e.title);
    out.author = cleanField(e.author);
    out.authorUrl = cleanUrl(e.authorUrl);
    out.sourceUrl = cleanUrl(e.sourceUrl);
    out.licenseName = cleanField(e.licenseName);
    out.licenseUrl = cleanUrl(e.licenseUrl);
    out.mediaKind = cleanField(e.mediaKind).toLower();
    out.attribution = e.attribution;
    return out;
}

bool identifiable(const Entry &e)
{
    return !e.providerId.isEmpty() || !e.sourceUrl.isEmpty() || !e.title.isEmpty() || !e.author.isEmpty();
}

// Lower = stronger claim on being shown; dedupe keeps the strongest.
int strength(Attribution a)
{
    switch (a) {
    case Attribution::Required:
        return 0;
    case Attribution::Unknown:
        return 1;
    case Attribution::Appreciated:
        return 2;
    case Attribution::NotRequired:
        return 3;
    }
    return 1;
}

QString attributionToString(Attribution a)
{
    switch (a) {
    case Attribution::Required:
        return QStringLiteral("required");
    case Attribution::Appreciated:
        return QStringLiteral("appreciated");
    case Attribution::NotRequired:
        return QStringLiteral("not_required");
    case Attribution::Unknown:
        break;
    }
    return QStringLiteral("unknown");
}

Attribution attributionFromString(const QString &s)
{
    if (s == QStringLiteral("required")) {
        return Attribution::Required;
    }
    if (s == QStringLiteral("appreciated")) {
        return Attribution::Appreciated;
    }
    if (s == QStringLiteral("not_required")) {
        return Attribution::NotRequired;
    }
    return Attribution::Unknown; // anything unrecognized stays unverified
}

QString displayTitle(const Entry &e)
{
    if (!e.title.isEmpty()) {
        return e.title;
    }
    if (!e.provider.isEmpty()) {
        return e.providerId.isEmpty() ? QStringLiteral("Untitled (%1)").arg(e.provider)
                                       : QStringLiteral("Untitled (%1 #%2)").arg(e.provider, e.providerId);
    }
    return QStringLiteral("Untitled");
}

} // namespace

QString Entry::key() const
{
    if (!provider.isEmpty() && !providerId.isEmpty()) {
        return provider + QLatin1Char(':') + providerId;
    }
    if (!sourceUrl.isEmpty()) {
        return QStringLiteral("url:") + sourceUrl;
    }
    return QStringLiteral("ta:") + title.toLower() + QLatin1Char('|') + author.toLower();
}

QString Entry::taslLine() const
{
    QString line = QStringLiteral("\"%1\"").arg(displayTitle(*this));
    if (!author.isEmpty()) {
        line += QStringLiteral(" by %1").arg(author);
        if (!authorUrl.isEmpty()) {
            line += QStringLiteral(" (%1)").arg(authorUrl);
        }
    }
    if (!sourceUrl.isEmpty()) {
        line += QStringLiteral(" — %1").arg(sourceUrl);
    } else if (!provider.isEmpty()) {
        line += QStringLiteral(" — via %1").arg(provider);
    }
    if (!licenseName.isEmpty()) {
        line += QStringLiteral(" — %1").arg(licenseName);
        if (!licenseUrl.isEmpty()) {
            line += QStringLiteral(" (%1)").arg(licenseUrl);
        }
    }
    return line;
}

QString Entry::shortLine() const
{
    QString line = displayTitle(*this);
    if (!author.isEmpty()) {
        line += QStringLiteral(" — %1").arg(author);
    }
    if (!provider.isEmpty()) {
        line += QStringLiteral(" (%1").arg(provider);
        if (!licenseName.isEmpty()) {
            line += QStringLiteral(", %1").arg(licenseName);
        }
        line += QLatin1Char(')');
    } else if (!licenseName.isEmpty()) {
        line += QStringLiteral(" (%1)").arg(licenseName);
    }
    return line;
}

QJsonObject Entry::toJson() const
{
    QJsonObject obj;
    obj.insert(QStringLiteral("v"), 1);
    obj.insert(QStringLiteral("provider"), provider);
    obj.insert(QStringLiteral("provider_id"), providerId);
    obj.insert(QStringLiteral("title"), title);
    obj.insert(QStringLiteral("author"), author);
    obj.insert(QStringLiteral("author_url"), authorUrl);
    obj.insert(QStringLiteral("source_url"), sourceUrl);
    obj.insert(QStringLiteral("license"), licenseName);
    obj.insert(QStringLiteral("license_url"), licenseUrl);
    obj.insert(QStringLiteral("kind"), mediaKind);
    obj.insert(QStringLiteral("attribution"), attributionToString(attribution));
    return obj;
}

std::optional<Entry> Entry::fromJson(const QJsonObject &obj)
{
    if (obj.isEmpty()) {
        return std::nullopt;
    }
    Entry e;
    e.provider = obj.value(QStringLiteral("provider")).toString();
    e.providerId = obj.value(QStringLiteral("provider_id")).toString();
    e.title = obj.value(QStringLiteral("title")).toString();
    e.author = obj.value(QStringLiteral("author")).toString();
    e.authorUrl = obj.value(QStringLiteral("author_url")).toString();
    e.sourceUrl = obj.value(QStringLiteral("source_url")).toString();
    e.licenseName = obj.value(QStringLiteral("license")).toString();
    e.licenseUrl = obj.value(QStringLiteral("license_url")).toString();
    e.mediaKind = obj.value(QStringLiteral("kind")).toString();
    e.attribution = attributionFromString(obj.value(QStringLiteral("attribution")).toString());
    e = sanitized(e);
    if (!identifiable(e)) {
        return std::nullopt;
    }
    return e;
}

std::optional<Entry> Entry::fromProperty(const QString &json)
{
    if (json.trimmed().isEmpty()) {
        return std::nullopt;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    if (!doc.isObject()) {
        return std::nullopt;
    }
    return fromJson(doc.object());
}

QString Entry::toProperty() const
{
    return QString::fromUtf8(QJsonDocument(sanitized(*this).toJson()).toJson(QJsonDocument::Compact));
}

QVector<Entry> normalize(const QVector<Entry> &entries)
{
    QVector<Entry> out;
    QSet<QString> seen;
    for (const Entry &raw : entries) {
        const Entry e = sanitized(raw);
        if (!identifiable(e)) {
            continue;
        }
        const QString k = e.key();
        if (seen.contains(k)) {
            // Same asset again: keep the stronger attribution claim
            // (a later verified "required" beats an earlier guess).
            for (Entry &kept : out) {
                if (kept.key() == k && strength(e.attribution) < strength(kept.attribution)) {
                    kept = e;
                }
            }
            continue;
        }
        seen.insert(k);
        out.append(e);
    }
    std::sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) {
        if (a.provider != b.provider) {
            return a.provider < b.provider;
        }
        if (a.author.toLower() != b.author.toLower()) {
            return a.author.toLower() < b.author.toLower();
        }
        return a.title.toLower() < b.title.toLower();
    });
    return out;
}

QVector<Entry> visibleEntries(const QVector<Entry> &entries, const Options &opts)
{
    QVector<Entry> out;
    for (const Entry &e : normalize(entries)) {
        switch (e.attribution) {
        case Attribution::Required:
        case Attribution::Unknown:
            out.append(e);
            break;
        case Attribution::Appreciated:
            if (opts.includeAppreciated) {
                out.append(e);
            }
            break;
        case Attribution::NotRequired:
            if (opts.includeNotRequired) {
                out.append(e);
            }
            break;
        }
    }
    return out;
}

QStringList warnings(const QVector<Entry> &entries)
{
    QStringList out;
    for (const Entry &e : normalize(entries)) {
        const QString label = displayTitle(e);
        if (e.attribution == Attribution::Unknown) {
            out.append(QStringLiteral("License not verified: \"%1\"%2. Check the source before publishing.")
                           .arg(label, e.sourceUrl.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(e.sourceUrl)));
        }
        if (e.attribution == Attribution::Required && e.author.isEmpty()) {
            out.append(QStringLiteral("Attribution required but author unknown: \"%1\".").arg(label));
        }
        if (e.attribution == Attribution::Required && e.sourceUrl.isEmpty() && e.licenseUrl.isEmpty()) {
            out.append(QStringLiteral("Attribution required but no source/license URL recorded: \"%1\".").arg(label));
        }
    }
    return out;
}

QString descriptionText(const QVector<Entry> &entries, const Options &opts)
{
    const QVector<Entry> visible = visibleEntries(entries, opts);
    if (visible.isEmpty()) {
        return QString();
    }
    QStringList lines;
    lines.append(opts.heading + QLatin1Char(':'));
    bool hasUnknown = false;
    for (const Entry &e : visible) {
        lines.append(e.taslLine());
        hasUnknown = hasUnknown || e.attribution == Attribution::Unknown;
    }
    if (hasUnknown && !opts.unknownWarning.isEmpty()) {
        lines.append(opts.unknownWarning);
    }
    return lines.join(QLatin1Char('\n'));
}

QString creditsFileText(const QVector<Entry> &entries, const QString &projectName, const QString &generatedIso, const Options &opts)
{
    const QVector<Entry> all = normalize(entries);
    QStringList lines;
    lines.append(opts.heading);
    lines.append(QString(opts.heading.size(), QLatin1Char('=')));
    if (!projectName.isEmpty()) {
        lines.append(QStringLiteral("Project: %1").arg(cleanField(projectName)));
    }
    if (!generatedIso.isEmpty()) {
        lines.append(QStringLiteral("Generated: %1").arg(cleanField(generatedIso)));
    }
    lines.append(QString());
    if (all.isEmpty()) {
        lines.append(QStringLiteral("No downloaded stock or web media is recorded in this project."));
        return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
    }
    QString currentProvider;
    for (const Entry &e : all) {
        if (e.provider != currentProvider) {
            currentProvider = e.provider;
            lines.append(currentProvider.isEmpty() ? QStringLiteral("Other sources") : currentProvider);
            lines.append(QString());
        }
        lines.append(QStringLiteral("- ") + e.taslLine());
        lines.append(QStringLiteral("  Attribution: %1").arg(attributionToString(e.attribution)));
        if (!e.mediaKind.isEmpty()) {
            lines.append(QStringLiteral("  Kind: %1").arg(e.mediaKind));
        }
    }
    const QStringList warn = warnings(all);
    if (!warn.isEmpty()) {
        lines.append(QString());
        lines.append(QStringLiteral("Warnings:"));
        for (const QString &w : warn) {
            lines.append(QStringLiteral("- ") + w);
        }
    }
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

bool writeCreditsFile(const QString &path, const QVector<Entry> &entries, const QString &projectName, const QString &generatedIso, QString *error)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (error) {
            *error = file.errorString();
        }
        return false;
    }
    const QByteArray data = creditsFileText(entries, projectName, generatedIso).toUtf8();
    if (file.write(data) != data.size() || !file.commit()) {
        if (error) {
            *error = file.errorString();
        }
        return false;
    }
    return true;
}

QVector<EndTitlePage> endTitlePages(const QVector<Entry> &entries, const Options &opts)
{
    const QVector<Entry> visible = visibleEntries(entries, opts);
    QVector<EndTitlePage> pages;
    if (visible.isEmpty()) {
        return pages;
    }
    const int budget = std::max(200, opts.maxEndTitleChars);
    QStringList current;
    current.append(opts.heading);
    int currentChars = opts.heading.size();
    auto flush = [&]() {
        if (current.size() <= 1) {
            return;
        }
        EndTitlePage page;
        page.text = current.join(QLatin1Char('\n'));
        const int creditLines = current.size() - 1;
        page.suggestedSeconds = std::clamp(2 + (creditLines * 2 + 4) / 5, 3, 12); // 2s + 0.4s/line
        pages.append(page);
        current.clear();
        current.append(opts.heading);
        currentChars = opts.heading.size();
    };
    for (const Entry &e : visible) {
        QString line = e.shortLine().left(budget - opts.heading.size() - 2);
        if (currentChars + 1 + line.size() > budget) {
            flush();
        }
        current.append(line);
        currentChars += 1 + line.size();
    }
    flush();
    return pages;
}

} // namespace Credits
