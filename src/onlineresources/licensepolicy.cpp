/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "licensepolicy.hpp"

#include <QRegularExpression>
#include <QUrl>

namespace LicensePolicy {

namespace {

bool isSearchEngine(const QString &providerId)
{
    return providerId == QStringLiteral("google") || providerId == QStringLiteral("bing") || providerId == QStringLiteral("yahoo");
}

Assessment confirmation(Assessment assessment, const QString &text)
{
    assessment.decision = Decision::AllowWithConfirmation;
    assessment.confirmationText = text;
    return assessment;
}

Assessment assessCc(const QString &slug, const QString &licenseUrl)
{
    Assessment a;
    a.licenseName = ccLicenseName(slug);
    a.licenseUrl = licenseUrl;
    if (slug == QStringLiteral("cc0") || slug == QStringLiteral("pdm")) {
        a.decision = Decision::Allow;
        a.attribution = QStringLiteral("not_required");
        a.commercialUse = true;
        a.modification = true;
        return a;
    }
    a.attribution = QStringLiteral("required");
    a.modification = !slug.contains(QStringLiteral("nd"));
    a.noDerivatives = slug.contains(QStringLiteral("nd"));
    a.nonCommercial = slug.contains(QStringLiteral("nc"));
    a.shareAlike = slug.contains(QStringLiteral("sa"));
    a.commercialUse = !a.nonCommercial;
    if (a.noDerivatives) {
        a.decision = Decision::Deny;
        a.warnings.append(QStringLiteral("NoDerivatives license: editing this into a video creates a derivative, "
                                         "which the license does not allow. Automated download is refused."));
        return a;
    }
    if (a.nonCommercial) {
        a.warnings.append(QStringLiteral("NonCommercial license: monetized or commercial publication is not allowed."));
        return confirmation(a, QStringLiteral("This asset is under %1. Confirm your use is non-commercial "
                                              "(no monetization, ads or commercial purpose) and that you will credit the author.")
                                   .arg(a.licenseName));
    }
    a.decision = Decision::Allow;
    if (a.shareAlike) {
        a.warnings.append(QStringLiteral("ShareAlike: derivatives must be shared under the same license."));
    }
    return a;
}

} // namespace

QString ccSlugFrom(const QString &slugOrNameOrUrl)
{
    const QString text = slugOrNameOrUrl.trimmed().toLower();
    if (text.isEmpty()) {
        return QString();
    }
    // URL evidence only counts when the host really is
    // creativecommons.org. The substring checks below would
    // otherwise accept "https://evil.example/?x=creativecommons.org/
    // licenses/by/" or "https://creativecommons.org.evil.example/
    // licenses/by/" as a CC BY deed and Allow the download.
    if (text.contains(QStringLiteral("://"))) {
        const QString host = QUrl(text).host();
        if (host != QStringLiteral("creativecommons.org") && host != QStringLiteral("www.creativecommons.org")) {
            return QString();
        }
    } else if (text.contains(QStringLiteral("creativecommons.org"))) {
        // Scheme-less deed lookalike ("creativecommons.org.evil/..."
        // or a path on some other host): not evidence.
        if (!text.startsWith(QStringLiteral("creativecommons.org/")) &&
            !text.startsWith(QStringLiteral("www.creativecommons.org/"))) {
            return QString();
        }
    }
    if (text.contains(QStringLiteral("creativecommons.org/publicdomain/zero")) || text == QStringLiteral("cc0")) {
        return QStringLiteral("cc0");
    }
    if (text.contains(QStringLiteral("creativecommons.org/publicdomain/mark")) || text == QStringLiteral("pdm") ||
        text.contains(QStringLiteral("public domain mark"))) {
        return QStringLiteral("pdm");
    }
    static const QRegularExpression deed(QStringLiteral("creativecommons\\.org/licenses/(by(?:-(?:nc|nd|sa))*)/"));
    const QRegularExpressionMatch deedMatch = deed.match(text);
    if (deedMatch.hasMatch()) {
        return deedMatch.captured(1);
    }
    static const QRegularExpression name(QStringLiteral("\\bcc\\s+(by(?:-(?:nc|nd|sa))*)\\b"));
    const QRegularExpressionMatch nameMatch = name.match(text);
    if (nameMatch.hasMatch()) {
        return nameMatch.captured(1);
    }
    static const QRegularExpression bare(QStringLiteral("^by(?:-(?:nc|nd|sa))*$"));
    if (bare.match(text).hasMatch()) {
        return text;
    }
    return QString();
}

QString ccLicenseName(const QString &slug, const QString &version)
{
    const QString s = slug.trimmed().toLower();
    QString name;
    if (s == QStringLiteral("cc0")) {
        name = QStringLiteral("CC0");
    } else if (s == QStringLiteral("pdm")) {
        name = QStringLiteral("Public Domain Mark");
    } else if (s.startsWith(QStringLiteral("by"))) {
        name = QStringLiteral("CC ") + s.toUpper();
    } else {
        name = s.toUpper();
    }
    if (!version.trimmed().isEmpty()) {
        name += QLatin1Char(' ') + version.trimmed();
    }
    return name;
}

Assessment assess(const Evidence &evidence)
{
    const QString provider = evidence.providerId.trimmed().toLower();
    Assessment a;
    a.licenseUrl = evidence.licenseUrl;

    // Search engines grant nothing; only a license the user
    // verified at the source page counts (a05-a07).
    if (isSearchEngine(provider)) {
        const QString strength = evidence.userVerifiedAttribution.trimmed().toLower();
        if (evidence.userVerifiedLicense.trimmed().isEmpty() ||
            (strength != QStringLiteral("required") && strength != QStringLiteral("appreciated") && strength != QStringLiteral("not_required"))) {
            a.decision = Decision::Deny;
            a.warnings.append(QStringLiteral("Found via search: no license is granted by the result. Open the source page, "
                                             "verify the license there, and only then import."));
            return a;
        }
        a.licenseName = evidence.userVerifiedLicense.trimmed();
        a.attribution = strength;
        a.commercialUse = false; // unknown until the verified terms say so
        a.modification = false;
        return confirmation(a, QStringLiteral("You verified this asset's license at the source as \"%1\". "
                                              "Confirm it allows editing and publishing in your video.")
                                   .arg(a.licenseName));
    }

    if (provider == QStringLiteral("pexels") || provider == QStringLiteral("pixabay")) {
        a.decision = Decision::Allow;
        a.attribution = QStringLiteral("appreciated");
        a.licenseName = provider == QStringLiteral("pexels") ? QStringLiteral("Pexels License") : QStringLiteral("Pixabay Content License");
        if (a.licenseUrl.isEmpty()) {
            a.licenseUrl = provider == QStringLiteral("pexels") ? QStringLiteral("https://www.pexels.com/license/")
                                                                : QStringLiteral("https://pixabay.com/service/license/");
        }
        a.commercialUse = true;
        a.modification = true;
        a.warnings.append(QStringLiteral("Free to use, but do not resell the asset unaltered or imply endorsement by people/brands shown."));
        return a;
    }

    if (provider == QStringLiteral("shutterstock")) {
        a.licenseName = QStringLiteral("Shutterstock license");
        if (a.licenseUrl.isEmpty()) {
            a.licenseUrl = QStringLiteral("https://www.shutterstock.com/license");
        }
        if (!evidence.licensedPaid) {
            a.decision = Decision::Deny;
            a.warnings.append(QStringLiteral("Not licensed yet: the preview carries a watermark and must not be downloaded or inserted."));
            return a;
        }
        a.commercialUse = true;
        a.modification = true;
        const QString type = evidence.licenseType.trimmed().toLower();
        if (type == QStringLiteral("editorial")) {
            a.attribution = QStringLiteral("required");
            a.commercialUse = false;
            a.warnings.append(QStringLiteral("Editorial license: editorial use only, with the required credit line and country restrictions."));
            return confirmation(a, QStringLiteral("This is an editorial-use Shutterstock asset. Confirm your use is editorial "
                                                  "(not advertising/commercial) and that you will show the required credit."));
        }
        if (type == QStringLiteral("standard")) {
            a.attribution = QStringLiteral("not_required");
            a.decision = Decision::Allow;
            a.warnings.append(QStringLiteral("Licensed on your Shutterstock account; keep the license id with the project credit."));
            return a;
        }
        a.attribution = QStringLiteral("unknown");
        return confirmation(a, QStringLiteral("Licensed on your Shutterstock account, but the license type (standard/editorial) "
                                              "was not recorded. Confirm the terms of the license you bought before publishing."));
    }

    // Per-item licenses: Openverse, Freesound, Archive.org and any
    // provider that reports a CC slug/name/deed per asset.
    const QString slug = ccSlugFrom(evidence.licenseSlug.isEmpty() ? evidence.licenseUrl : evidence.licenseSlug);
    if (!slug.isEmpty()) {
        return assessCc(slug, evidence.licenseUrl);
    }

    // Unknown provider or unrecognized license evidence: never
    // silently allow, never invent a license name.
    a.licenseName = evidence.licenseSlug.trimmed();
    a.warnings.append(QStringLiteral("License could not be verified automatically. Check the source page before publishing; "
                                     "this is not legal advice."));
    return confirmation(a, QStringLiteral("The license of this asset could not be verified automatically. "
                                          "Confirm you checked the source page and have the right to edit and publish it."));
}

MediaDownload::LicenseState toDownloadLicenseState(const Assessment &assessment, bool userConfirmed)
{
    switch (assessment.decision) {
    case Decision::Deny:
        return MediaDownload::LicenseState::Denied;
    case Decision::Allow:
        return assessment.attribution == QStringLiteral("unknown") ? MediaDownload::LicenseState::LicensedPaid
                                                                    : MediaDownload::LicenseState::VerifiedFree;
    case Decision::AllowWithConfirmation:
        return userConfirmed ? MediaDownload::LicenseState::UnknownUserConfirmed : MediaDownload::LicenseState::Unconfirmed;
    }
    return MediaDownload::LicenseState::Denied;
}

std::optional<QJsonObject> creditJson(const Assessment &assessment, const QString &providerId, const QString &providerAssetId, const QString &title,
                                      const QString &author, const QString &authorUrl, const QString &sourceUrl, const QString &kind)
{
    if (assessment.decision == Decision::Deny || sourceUrl.trimmed().isEmpty()) {
        return std::nullopt;
    }
    QJsonObject obj;
    obj.insert(QStringLiteral("v"), 1);
    obj.insert(QStringLiteral("provider"), providerId);
    obj.insert(QStringLiteral("provider_id"), providerAssetId);
    obj.insert(QStringLiteral("title"), title);
    obj.insert(QStringLiteral("author"), author);
    obj.insert(QStringLiteral("author_url"), authorUrl);
    obj.insert(QStringLiteral("source_url"), sourceUrl);
    obj.insert(QStringLiteral("license"), assessment.licenseName);
    obj.insert(QStringLiteral("license_url"), assessment.licenseUrl);
    obj.insert(QStringLiteral("kind"), kind);
    obj.insert(QStringLiteral("attribution"), assessment.attribution);
    return obj;
}

} // namespace LicensePolicy
