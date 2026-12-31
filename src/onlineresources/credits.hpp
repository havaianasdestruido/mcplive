/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <optional>

/** Automatic credits / attribution for downloaded stock & web media
 *  (mcplive Fase 17, slice a16).
 *
 *  Storage contract (shared with the download slice a08 and the
 *  license slice a09): when a clip is downloaded into the bin, the
 *  downloader stamps ONE producer property on the bin clip,
 *
 *      kdenlive:credit = <compact JSON, Entry::toJson() shape>
 *
 *  Producer properties are what already survive a .kdenlive
 *  save/load round-trip (cf. "xmldata", "kdenlive:proxy",
 *  "kdenlive:markers") and upstream Kdenlive ignores unknown ones,
 *  so projects stay upstream-compatible. Nothing else is stored:
 *  every output below is regenerated from those properties, so
 *  deleting a bin clip deletes its credit and re-downloading the
 *  same asset never duplicates a line (see normalize()).
 *
 *  This unit is pure formatting: no GUI, no network, no project
 *  model. Callers collect Entry values (from bin clips, from an
 *  MCP argument, from a test) and ask for one of three outputs:
 *
 *    1. endTitlePages()  -- text for the final credits title clip(s)
 *    2. descriptionText()-- paste-ready video description block
 *    3. creditsFileText()/writeCreditsFile() -- CREDITS.txt sidecar
 *
 *  Attribution strength comes from the license slice; this unit
 *  never guesses a license. Unknown is treated as "must show, and
 *  warn": silently dropping a credit whose terms nobody verified
 *  is exactly the failure this feature exists to prevent.
 */
namespace Credits {

/** How strongly the license demands a visible credit.
 *  Serialized as "required" | "appreciated" | "not_required" |
 *  "unknown" in the kdenlive:credit JSON. */
enum class Attribution {
    Required,    ///< e.g. CC BY / CC BY-SA: omitting it breaks the license
    Appreciated, ///< e.g. Pexels / Pixabay license: not required, asked for
    NotRequired, ///< e.g. CC0 / public domain
    Unknown,     ///< search-engine result, unverified terms: show + warn
};

struct Entry
{
    QString provider;     ///< "pexels" | "pixabay" | "openverse" | "shutterstock" | "google" | "bing" | "yahoo" | ...
    QString providerId;   ///< provider-side asset id, empty if none
    QString title;        ///< asset title, may be empty
    QString author;       ///< creator name, may be empty
    QString authorUrl;    ///< creator page (http/https only, sanitized)
    QString sourceUrl;    ///< asset page (http/https only, sanitized)
    QString licenseName;  ///< "CC BY 4.0", "Pexels License", ... may be empty
    QString licenseUrl;   ///< license deed (http/https only, sanitized)
    QString mediaKind;    ///< "video" | "image" | "audio" | "" (informational)
    Attribution attribution = Attribution::Unknown;

    /** Dedupe identity: provider+id, else source URL, else
     *  title+author. Two downloads of the same asset collapse. */
    QString key() const;
    /** One TASL line (Title / Author / Source / License, the
     *  Creative Commons recommended shape), URLs inline. */
    QString taslLine() const;
    /** Short on-screen line: no URLs (unreadable in a title). */
    QString shortLine() const;
    QJsonObject toJson() const;
    /** Parse one kdenlive:credit property value. nullopt on
     *  malformed JSON or a value with no identifying field. */
    static std::optional<Entry> fromJson(const QJsonObject &obj);
    static std::optional<Entry> fromProperty(const QString &json);
    /** Value to stamp with setProducerProperty("kdenlive:credit", …). */
    QString toProperty() const;
};

/** Producer property name carrying the credit JSON. */
inline const QString &propertyName()
{
    static const QString name = QStringLiteral("kdenlive:credit");
    return name;
}

struct Options
{
    bool includeAppreciated = true;  ///< appreciated credits in description/title
    bool includeNotRequired = false; ///< CC0 etc. (CREDITS file always lists all)
    QString heading = QStringLiteral("Credits"); ///< caller passes i18n text
    QString unknownWarning = QStringLiteral(
        "License not verified for the item(s) above — check the source before publishing.");
    int maxEndTitleChars = 1800; ///< title_edit caps text at 2000; stay under
};

/** Sanitize fields (strip control chars/newlines, cap lengths,
 *  drop non-http(s) URLs), drop unidentifiable entries, dedupe by
 *  key() keeping the strongest attribution, sort by
 *  provider/author/title for stable output across regenerations. */
QVector<Entry> normalize(const QVector<Entry> &entries);

/** Entries that must appear in description / end title under opts.
 *  Required and Unknown always appear. */
QVector<Entry> visibleEntries(const QVector<Entry> &entries, const Options &opts = {});

/** Human-readable problems: unknown license, missing author or
 *  source on a Required entry. Empty when everything is clean.
 *  GUI/MCP surfaces these; they are never silently swallowed. */
QStringList warnings(const QVector<Entry> &entries);

/** Paste-ready description block: heading, one TASL line per
 *  visible entry with bare URLs (clickable on YouTube etc.),
 *  plus the unknown-license warning when it applies.
 *  Empty string when there is nothing to credit. */
QString descriptionText(const QVector<Entry> &entries, const Options &opts = {});

/** Full CREDITS.txt content: every entry (including not-required,
 *  for provenance), grouped by provider, with license URLs and a
 *  generated-at line supplied by the caller (keeps this unit
 *  deterministic and testable). */
QString creditsFileText(const QVector<Entry> &entries, const QString &projectName = QString(),
                        const QString &generatedIso = QString(), const Options &opts = {});

/** Atomically write creditsFileText() to path (QSaveFile).
 *  Returns false and sets *error on failure; never leaves a
 *  truncated CREDITS file behind. */
bool writeCreditsFile(const QString &path, const QVector<Entry> &entries, const QString &projectName = QString(),
                      const QString &generatedIso = QString(), QString *error = nullptr);

struct EndTitlePage
{
    QString text;          ///< heading + short lines, <= Options::maxEndTitleChars
    int suggestedSeconds = 4; ///< 2s + 0.4s/line, clamped to [3, 12]
};

/** End-credits title page(s). Each page fits one title_edit
 *  create call; the caller inserts them back-to-back at the end
 *  of the timeline (clip_insert), each for suggestedSeconds.
 *  Empty when there is nothing to credit — no empty title clip. */
QVector<EndTitlePage> endTitlePages(const QVector<Entry> &entries, const Options &opts = {});

} // namespace Credits
