/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QByteArray>
#include <QFile>
#include <QHostAddress>
#include <QJsonObject>
#include <QMap>
#include <QNetworkAccessManager>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>

#include <optional>

class QNetworkReply;

/** Safe download of online-resource media (mcplive Fase 17, a08).
 *
 *  This is the only path by which a searched asset becomes a local
 *  file. The order of checks is the point:
 *
 *    1. LICENSE FIRST. validate() refuses before any network or
 *       disk activity unless the caller states a verified-free,
 *       paid-licensed, or explicitly user-confirmed-unknown license
 *       AND supplies the a16 kdenlive:credit record to stamp on
 *       import. Search-engine results (a05-a07) and unlicensed
 *       Shutterstock previews (a03) can never satisfy this.
 *    2. SSRF GUARD. https only, no userinfo, port 443 only. Either
 *       an exact provider host allowlist (Pexels/Pixabay/
 *       Shutterstock) or, for source-host providers (Openverse),
 *       any public https host with localhost/.local/single-label/
 *       literal-IP/encoded-IP hosts refused. Every redirect is
 *       re-validated under the same policy, https downgrade is
 *       refused, and auth headers are stripped cross-host. DNS
 *       rebinding cannot be fully pinned through
 *       QNetworkAccessManager; isPublicAddress() is exported so a
 *       caller with resolver control can check resolved addresses,
 *       and the allowlist policy (the default) is the strong form.
 *    3. DESTINATION. The destination directory must already exist
 *       and canonicalize inside a caller-supplied allowed root
 *       (GUI: the folder the user picked; MCP: MCPLIVE_MCP_ROOTS
 *       via Mcp::pathAllowed). File names are sanitized, the
 *       extension must fit the media kind (SVG is refused: it is a
 *       script-bearing document, not a raster), existing files are
 *       never overwritten, and bytes land in "<dest>.part" first.
 *    4. CAPS + SNIFF. Per-kind size caps are enforced on
 *       Content-Length and again while streaming; Content-Type
 *       must fit the kind (octet-stream tolerated); the first
 *       bytes must sniff as the claimed format before the .part
 *       file is renamed into place. A cancelled/failed job removes
 *       its .part file and imports nothing.
 *
 *  On success Downloader emits finished(filePath, credit); the
 *  integrator imports the file into the bin and stamps
 *  setProducerProperty("kdenlive:credit", compactJson(credit)).
 *  URLs, headers and keys are never logged by this unit.
 */
namespace MediaDownload {

enum class LicenseState {
    VerifiedFree,         ///< provider license checked (Pexels/CC BY/...)
    LicensedPaid,         ///< licensed on the user's account (a03)
    UnknownUserConfirmed, ///< unknown terms, user confirmed explicitly (a09 text)
    Unconfirmed,          ///< default: refuse
    Denied,               ///< policy says no (ND, unlicensed preview, ...)
};

enum class HostPolicy {
    AllowlistOnly,  ///< exact hosts in Request::allowedHosts (default)
    AnyPublicHttps, ///< Openverse-style source hosts, SSRF-guarded
};

struct Request
{
    QUrl url;
    QString providerId;        ///< "pexels" | "pixabay" | "openverse" | ...
    QString kind;              ///< "image" | "video" | "audio"
    QString destDir;           ///< existing dir inside an allowed root
    QString suggestedFileName; ///< empty: derive from the URL path
    QStringList allowedRoots;  ///< canonicalized inside validate()
    QStringList allowedHosts;  ///< exact hosts for AllowlistOnly
    HostPolicy hostPolicy = HostPolicy::AllowlistOnly;
    LicenseState license = LicenseState::Unconfirmed;
    QJsonObject credit;        ///< a16 kdenlive:credit record, required
    qint64 maxBytes = 0;       ///< 0 = per-kind default; hard-capped
    int maxRedirects = 5;
};

struct Plan
{
    QUrl url;
    QString providerId;
    QString kind;
    QString destPath; ///< final path, guaranteed non-existing at validate()
    QString partPath; ///< destPath + ".part"
    QStringList allowedHosts;
    HostPolicy hostPolicy = HostPolicy::AllowlistOnly;
    QJsonObject credit;
    qint64 maxBytes = 0;
    int maxRedirects = 5;
};

struct Validation
{
    std::optional<Plan> plan;
    QString error; ///< actionable, secret-free; empty on success
};

/** Full pre-flight: license, credit, URL/SSRF, destination, caps.
 *  No network, no writes. */
Validation validate(const Request &request);

/** URL half of the SSRF guard, reused for every redirect hop. */
bool isAllowedUrl(const QUrl &url, const QStringList &allowedHosts, HostPolicy policy, QString *error = nullptr);

/** True for a globally routable address (not private, loopback,
 *  link-local, multicast, reserved or unspecified). */
bool isPublicAddress(const QHostAddress &address);

/** Canonical destDir inside one of the roots (symlinks resolved).
 *  Empty roots refuse everything: the caller must state its roots. */
bool isPathInsideRoots(const QString &path, const QStringList &roots);

/** Sanitized base name with an extension allowed for kind, or
 *  empty when the extension does not fit. Never contains a path
 *  separator or a leading dot. */
QString sanitizedFileName(const QString &suggested, const QString &kind);

qint64 defaultMaxBytes(const QString &kind);
qint64 hardMaxBytes(const QString &kind);
bool isAllowedContentType(const QString &kind, const QString &contentType);

/** Format sniffed from the first bytes ("jpeg", "png", "mp4", ...),
 *  empty when unrecognized. */
QString sniffFormat(const QByteArray &head);

/** Sniffed format is compatible with kind + file extension. */
bool sniffMatches(const QByteArray &head, const QString &kind, const QString &fileName);

/** Auth headers (Authorization, x-apikey) must not follow a
 *  redirect to a different host. */
bool shouldStripAuthHeaders(const QUrl &from, const QUrl &to);

/** Empty string when the redirect hop is acceptable. */
QString redirectError(const Plan &plan, const QUrl &from, const QUrl &to, int redirectCount);

/** Streaming download job with progress and cancellation. One job
 *  at a time per instance; create one per download for parallel
 *  jobs. Headers are restricted to Authorization / x-apikey (the
 *  user's own provider credential) and are never logged. */
class Downloader : public QObject
{
    Q_OBJECT
public:
    explicit Downloader(QObject *parent = nullptr);
    ~Downloader() override;

    /** Starts the job. False (and no signals) when already running
     *  or the .part file cannot be opened safely. */
    bool start(const Plan &plan, const QMap<QString, QString> &headers = {});
    void cancel();
    bool isRunning() const
    {
        return m_reply != nullptr || m_dnsLookupId >= 0;
    }

Q_SIGNALS:
    void progress(qint64 receivedBytes, qint64 totalBytes); ///< total -1 = unknown
    void finished(const QString &filePath, const QJsonObject &credit);
    void failed(const QString &error);

private Q_SLOTS:
    void onReadyRead();
    void onMetaDataChanged();
    void onReplyFinished();
    void onInactivityTimeout();

private:
    void beginRequest(const QUrl &url);
    void sendRequest(const QUrl &url);
    void fail(const QString &error);
    void cleanupPartFile();

    QNetworkAccessManager m_manager;
    QNetworkReply *m_reply = nullptr;
    QFile m_file;
    Plan m_plan;
    QMap<QString, QString> m_headers;
    QByteArray m_head;
    qint64 m_received = 0;
    qint64 m_wireReceived = 0; // all hops, incl. redirect bodies
    qint64 m_total = -1;
    int m_redirects = 0;
    int m_dnsLookupId = -1; // a13: pending public-DNS check (AnyPublicHttps)
    bool m_cancelled = false;
    bool m_failed = false;
    QTimer m_inactivity;
};

} // namespace MediaDownload
