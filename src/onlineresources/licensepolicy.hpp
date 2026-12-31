/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "mediadownload.hpp"

#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <optional>

/** License policy for online media (mcplive Fase 17, slice a09).
 *
 *  One pure decision point between "search result" and the a08
 *  download gate. Given the provider and whatever license evidence
 *  exists, assess() answers:
 *
 *    Allow                  -- download may proceed, credit stamped
 *    AllowWithConfirmation  -- only after the user explicitly
 *                              confirms confirmationText() (unknown
 *                              terms, non-commercial licenses, paid
 *                              licensing that consumes an account)
 *    Deny                   -- media_download must refuse (no
 *                              license at all, NoDerivatives in an
 *                              editor, unlicensed stock preview,
 *                              search-engine result)
 *
 *  Rules that shape the table:
 *   - Editing media into a timeline and publishing it is a
 *     derivative, usually commercial-adjacent use. ND licenses are
 *     therefore Deny here (the user can still import their own
 *     files manually; this policy only gates automated download),
 *     and NC licenses need explicit confirmation that the use is
 *     non-commercial.
 *   - A search result (Google/Bing/Yahoo) grants no license, and a
 *     license filter in a search UI is not a grant. Those providers
 *     are Deny unless the user verified a license at the source
 *     page and supplies its name (a06/a07 verifiedCreditJson path).
 *   - Paid stock is Deny until licensed on the user's own account
 *     (a03); licensing itself needs confirmation because it
 *     consumes their subscription.
 *   - Attribution strength uses the a16 vocabulary
 *     (required|appreciated|not_required|unknown) and is never
 *     upgraded by guessing: unrecognized evidence stays unknown.
 *
 *  This is product policy, not legal advice; warnings say so where
 *  the user is asked to decide.
 */
namespace LicensePolicy {

enum class Decision { Allow, AllowWithConfirmation, Deny };

struct Evidence
{
    QString providerId;   ///< pexels|pixabay|openverse|shutterstock|google|bing|yahoo|freesound|archiveorg|...
    QString licenseSlug;  ///< "by", "by-nc-sa", "cc0", "pdm", provider license name, or empty
    QString licenseUrl;   ///< deed URL when known (CC URLs are parsed)
    QString licenseType;  ///< shutterstock: "standard"|"editorial"|"" ; else empty
    bool licensedPaid = false;      ///< asset licensed on the user's account (a03)
    QString userVerifiedLicense;    ///< license name the user verified at the source (search engines)
    QString userVerifiedAttribution; ///< required|appreciated|not_required, with the above
};

struct Assessment
{
    Decision decision = Decision::Deny;
    QString attribution = QStringLiteral("unknown"); ///< a16 strength
    QString licenseName;
    QString licenseUrl;
    bool commercialUse = false;
    bool modification = false;
    bool shareAlike = false;
    bool nonCommercial = false;
    bool noDerivatives = false;
    QStringList warnings;
    /** Text the GUI/MCP must show verbatim before an
     *  AllowWithConfirmation download; empty otherwise. The
     *  confirmation (click / confirm_token) binds to this text. */
    QString confirmationText;
};

Assessment assess(const Evidence &evidence);

/** CC slug ("by-nc-sa") from a slug, a name ("CC BY-NC-SA 4.0") or
 *  a creativecommons.org deed URL; "cc0"/"pdm" likewise. Empty
 *  when nothing recognizable is present -- never guessed. */
QString ccSlugFrom(const QString &slugOrNameOrUrl);

/** Human license name for a CC slug + version, mirroring a04. */
QString ccLicenseName(const QString &slug, const QString &version = QString());

/** Map an assessment + the user's explicit confirmation onto the
 *  a08 gate. Deny and unconfirmed AllowWithConfirmation map to
 *  states validate() refuses. */
MediaDownload::LicenseState toDownloadLicenseState(const Assessment &assessment, bool userConfirmed);

/** a16 kdenlive:credit record from an assessment. nullopt on Deny
 *  or missing source URL, so a denied asset cannot acquire credit. */
std::optional<QJsonObject> creditJson(const Assessment &assessment, const QString &providerId, const QString &providerAssetId, const QString &title,
                                      const QString &author, const QString &authorUrl, const QString &sourceUrl, const QString &kind);

} // namespace LicensePolicy
