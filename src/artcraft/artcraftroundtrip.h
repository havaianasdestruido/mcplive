// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#pragma once
#include "artcraftcatalog.h"
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
// Phase 28: media round-trip. A frame/clip file goes to the matching
// ArtCraft app (image->PhotoCraft, svg->VectorCraft, video->EffectCraft,
// animation->AniCraft); when the app saves, the result returns to the bin
// as a NEW version (<name>.vN.<ext>) with a JSON history sidecar, so the
// original clip is never silently overwritten.
//
// Stability rules (A04):
// - Version numbers are monotonic: max(existing files, history, the
//   original's own .vN) + 1, never reusing a gap or a deleted version.
// - The version file is created exclusively (NewOnly) and streamed with
//   checked writes; a failed copy (e.g. disk full) removes the partial
//   file instead of leaving a corrupt version in the bin.
// - History is written atomically (QSaveFile) under a QLockFile, so
//   concurrent imports cannot lose entries and a failed write leaves the
//   previous history byte-identical. If the history cannot be written,
//   the version is rolled back and the import reports failure instead of
//   a false success. A corrupted history is quarantined aside
//   (<history>.corrupt[.N]), never silently destroyed.
// - A missing original or edited file is an error: nothing is created.
inline QString artCraftAppForKind(const QString &kind, const QString &ext) {
    const QString k = kind.trimmed().toLower();
    const QString e = ext.trimmed().toLower();
    if (e == QStringLiteral("svg")) return QStringLiteral("vectorcraft");
    if (k == QStringLiteral("image")) return QStringLiteral("photocraft");
    if (k == QStringLiteral("video")) return QStringLiteral("effectcraft");
    if (k == QStringLiteral("animation")) return QStringLiteral("anicraft");
    if (k == QStringLiteral("audio")) return QStringLiteral("soundcraft");
    // Unknown/other kind: fall back to the interchange extension, if known.
    const ArtCraftApp *a = artCraftAppForExtension(e);
    return a ? a->id : QString();
}
namespace artCraftRoundTripDetail {
// "clip.v2" -> {"clip", 2}; "clip" -> {"clip", 1}; "a.v2.final" -> as-is.
inline QPair<QString, int> splitVersionSuffix(const QString &completeBaseName) {
    static const QRegularExpression re(QStringLiteral("^(.*)\\.v([0-9]+)$"));
    const QRegularExpressionMatch m = re.match(completeBaseName);
    if (m.hasMatch() && !m.captured(1).isEmpty())
        return {m.captured(1), m.captured(2).toInt()};
    return {completeBaseName, 1};
}
inline QString versionFileName(const QString &base, int v, const QString &suffix) {
    QString name = base + QStringLiteral(".v") + QString::number(v);
    if (!suffix.isEmpty()) name += QLatin1Char('.') + suffix;
    return name;
}
} // namespace artCraftRoundTripDetail
inline QString nextVersionPath(const QString &path) {
    const QFileInfo fi(path);
    QString base = fi.completeBaseName();
    if (base.isEmpty()) base = fi.fileName(); // e.g. hidden ".png"
    const auto [stem, ownVersion] = artCraftRoundTripDetail::splitVersionSuffix(base);
    int highest = qMax(1, ownVersion);
    // Existing version files on disk (gaps are not reused).
    // No glob pattern: stems may contain glob metacharacters ([, *, ?).
    for (const QString &name : fi.dir().entryList(QDir::Files)) {
        if (QFileInfo(name).suffix() != fi.suffix()) continue;
        const auto [s, v] = artCraftRoundTripDetail::splitVersionSuffix(QFileInfo(name).completeBaseName());
        if (s == stem) highest = qMax(highest, v);
    }
    // Versions recorded in history (deleted files are not reused either).
    QFile histFile(path + QStringLiteral(".artcraft-history.json"));
    if (histFile.open(QIODevice::ReadOnly)) {
        const QJsonArray hist = QJsonDocument::fromJson(histFile.readAll()).array();
        for (const QJsonValue &entry : hist) {
            const QString version = entry.toObject().value(QStringLiteral("version")).toString();
            const auto [s, v] =
                artCraftRoundTripDetail::splitVersionSuffix(QFileInfo(version).completeBaseName());
            if (s == stem) highest = qMax(highest, v);
        }
    }
    return fi.dir().filePath(artCraftRoundTripDetail::versionFileName(stem, highest + 1, fi.suffix()));
}
// Copy edited file back as next version + append history. Returns new path
// or empty on failure (nothing partial is left behind on failure).
// History: <original>.artcraft-history.json
inline QString importArtCraftReturn(const QString &originalPath, const QString &editedPath, const QString &appId, QString *error = nullptr) {
    auto fail = [error](const QString &m) { if (error) *error = m; return QString(); };
    if (!QFileInfo(editedPath).isFile())
        return fail(QStringLiteral("Cannot import the edited file %1: it does not exist. Save it in the ArtCraft app first, then retry.").arg(editedPath));
    if (!QFileInfo(originalPath).isFile())
        return fail(QStringLiteral("Cannot import: the original file %1 does not exist. Check the project folder, then retry.").arg(originalPath));
    const QString histPath = originalPath + QStringLiteral(".artcraft-history.json");
    if (QFileInfo(histPath).isDir()) return fail(QStringLiteral("Cannot import: history path %1 is a directory. Move it aside, then retry.").arg(histPath));
    // Serialize concurrent imports of the same original (version choice,
    // copy and history append are one critical section).
    QLockFile lock(histPath + QStringLiteral(".lock"));
    lock.setStaleLockTime(30000);
    if (!lock.tryLock(10000)) return fail(QStringLiteral("Cannot import: another import of %1 is in progress. Wait, then retry.").arg(originalPath));

    // Load history first: a corrupted sidecar is quarantined, not erased.
    QJsonArray hist;
    if (QFileInfo::exists(histPath)) {
        QFile in(histPath);
        if (!in.open(QIODevice::ReadOnly)) return fail(QStringLiteral("Cannot import %1 as a new version of %2. Check the project folder is writable and has free space, then retry.").arg(editedPath, originalPath));
        const QJsonDocument doc = QJsonDocument::fromJson(in.readAll());
        in.close();
        if (doc.isArray()) {
            hist = doc.array();
        } else {
            QString quarantine = histPath + QStringLiteral(".corrupt");
            for (int i = 2; QFileInfo::exists(quarantine); ++i)
                quarantine = histPath + QStringLiteral(".corrupt.") + QString::number(i);
            if (!QFile::rename(histPath, quarantine)) return fail(QStringLiteral("Cannot import %1 as a new version of %2. Check the project folder is writable and has free space, then retry.").arg(editedPath, originalPath));
        }
    }

    // Create the version exclusively; if another process won the race for
    // this number, move on to the next one instead of failing/overwriting.
    QString dest;
    for (int attempt = 0; attempt < 100 && dest.isEmpty(); ++attempt) {
        const QString candidate = nextVersionPath(originalPath);
        QFile in(editedPath);
        QFile out(candidate);
        if (!in.open(QIODevice::ReadOnly)) return fail(QStringLiteral("Cannot import %1 as a new version of %2. Check the project folder is writable and has free space, then retry.").arg(editedPath, originalPath));
        if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            if (QFileInfo::exists(candidate)) continue; // lost the race; retry
            return fail(QStringLiteral("Cannot import %1 as a new version of %2. Check the project folder is writable and has free space, then retry.").arg(editedPath, originalPath));
        }
        bool ok = true;
        while (!in.atEnd()) {
            const QByteArray chunk = in.read(1 << 20);
            if (chunk.isEmpty() || out.write(chunk) != chunk.size()) { ok = false; break; }
        }
        ok = ok && in.error() == QFileDevice::NoError && out.flush() &&
             out.error() == QFileDevice::NoError;
        out.close();
        if (!ok) { // e.g. disk full: never leave a partial version behind
            QFile::remove(candidate);
            return fail(QStringLiteral("Cannot import %1 as a new version of %2. Check the project folder is writable and has free space, then retry.").arg(editedPath, originalPath));
        }
        dest = candidate;
    }
    if (dest.isEmpty()) return fail(QStringLiteral("Cannot import %1 as a new version of %2. Check the project folder is writable and has free space, then retry.").arg(editedPath, originalPath));

    hist.append(QJsonObject{{QStringLiteral("version"), dest}, {QStringLiteral("app"), appId},
                            {QStringLiteral("at"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}});
    QSaveFile out(histPath); // atomic: failure keeps the old history intact
    const QByteArray payload = QJsonDocument(hist).toJson();
    if (!out.open(QIODevice::WriteOnly) || out.write(payload) != payload.size() || !out.commit()) {
        out.cancelWriting();
        QFile::remove(dest); // roll back: no version without its history entry
        return fail(QStringLiteral("Cannot import %1 as a new version of %2. Check the project folder is writable and has free space, then retry.").arg(editedPath, originalPath));
    }
    return dest;
}
