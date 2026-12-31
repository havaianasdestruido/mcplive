/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mediadownload.hpp"

#include <QDir>
#include <QFileInfo>
#include <QHostInfo>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSslConfiguration>
#include <QSslSocket>

namespace MediaDownload {

namespace {

QString failWith(QString *error, const QString &message)
{
    if (error) {
        *error = message;
    }
    return message;
}

QStringList extensionsFor(const QString &kind)
{
    if (kind == QStringLiteral("image")) {
        return {QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"), QStringLiteral("webp"),
                QStringLiteral("gif"), QStringLiteral("avif")};
    }
    if (kind == QStringLiteral("video")) {
        return {QStringLiteral("mp4"), QStringLiteral("webm"), QStringLiteral("mov"), QStringLiteral("mkv"), QStringLiteral("m4v")};
    }
    if (kind == QStringLiteral("audio")) {
        return {QStringLiteral("mp3"), QStringLiteral("wav"), QStringLiteral("ogg"), QStringLiteral("flac"),
                QStringLiteral("m4a"), QStringLiteral("aac")};
    }
    return {};
}

bool looksLikeEncodedIp(const QString &host)
{
    // "2130706433", "0x7f000001", "0177.0.0.1", "127.1": numeric or
    // hex labels are IP spellings, never a legitimate source host.
    const QStringList labels = host.split(QLatin1Char('.'));
    for (const QString &label : labels) {
        bool ok = false;
        label.toULongLong(&ok, 0);
        if (!ok) {
            return false;
        }
    }
    return !labels.isEmpty();
}

QString canonicalDir(const QString &path)
{
    const QFileInfo info(path);
    if (!info.isAbsolute() || !info.isDir()) {
        return QString();
    }
    return info.canonicalFilePath();
}

} // namespace

qint64 defaultMaxBytes(const QString &kind)
{
    if (kind == QStringLiteral("image")) {
        return 50LL * 1024 * 1024;
    }
    if (kind == QStringLiteral("audio")) {
        return 200LL * 1024 * 1024;
    }
    if (kind == QStringLiteral("video")) {
        return 2LL * 1024 * 1024 * 1024;
    }
    return 0;
}

qint64 hardMaxBytes(const QString &kind)
{
    if (kind == QStringLiteral("image")) {
        return 100LL * 1024 * 1024;
    }
    if (kind == QStringLiteral("audio")) {
        return 500LL * 1024 * 1024;
    }
    if (kind == QStringLiteral("video")) {
        return 4LL * 1024 * 1024 * 1024;
    }
    return 0;
}

namespace {
// Explicit non-public IPv4 ranges. Do NOT delegate this to
// QHostAddress::isGlobal(): that reports address *scope*, and it
// returns true for RFC1918 (10/8, 172.16/12, 192.168/16) and CGNAT
// (100.64/10). The DNS check relies on this to keep a source host
// that resolves into the LAN from being fetched.
bool isPublicV4(quint32 v4)
{
    const quint32 a = v4 >> 24;
    const quint32 b = (v4 >> 16) & 0xff;
    const quint32 c = (v4 >> 8) & 0xff;
    if (a == 0 || a == 10 || a == 127 || a >= 224) {
        return false; // "this host", RFC1918, loopback, multicast/reserved
    }
    if (a == 100 && b >= 64 && b <= 127) {
        return false; // CGNAT shared address space 100.64/10
    }
    if (a == 169 && b == 254) {
        return false; // link-local (cloud metadata 169.254.169.254)
    }
    if (a == 172 && b >= 16 && b <= 31) {
        return false; // RFC1918 172.16/12
    }
    if (a == 192 && (b == 168 || (b == 0 && (c == 0 || c == 2)) || (b == 88 && c == 99))) {
        return false; // RFC1918, 192.0.0/24, TEST-NET-1, 6to4 relay anycast
    }
    if (a == 198 && (b == 18 || b == 19 || (b == 51 && c == 100))) {
        return false; // benchmarking 198.18/15, TEST-NET-2
    }
    if (a == 203 && b == 0 && c == 113) {
        return false; // TEST-NET-3
    }
    return true;
}
} // namespace

bool isPublicAddress(const QHostAddress &address)
{
    if (address.isNull() || address.isLoopback() || address.isLinkLocal() || address.isMulticast() || address.isBroadcast()) {
        return false;
    }
    bool ok = false;
    const quint32 v4 = address.toIPv4Address(&ok);
    if (ok) {
        return isPublicV4(v4);
    }
    // IPv6: only global unicast 2000::/3 minus the special ranges
    // inside it, and never a transition form embedding a non-public
    // IPv4 (mapped ::ffff:a.b.c.d, NAT64 64:ff9b::/96, 6to4
    // 2002::/16, Teredo 2001::/32).
    const Q_IPV6ADDR v6 = address.toIPv6Address();
    const quint32 embedded = (quint32(v6[12]) << 24) | (quint32(v6[13]) << 16) | (quint32(v6[14]) << 8) | quint32(v6[15]);
    const bool mappedPrefix = v6[0] == 0 && v6[1] == 0 && v6[2] == 0 && v6[3] == 0 && v6[4] == 0 && v6[5] == 0 && v6[6] == 0 && v6[7] == 0 && v6[8] == 0 && v6[9] == 0;
    if (mappedPrefix && v6[10] == 0xff && v6[11] == 0xff) {
        return isPublicV4(embedded);
    }
    if (v6[0] == 0x00 && v6[1] == 0x64 && v6[2] == 0xff && v6[3] == 0x9b) {
        return isPublicV4(embedded); // NAT64
    }
    if ((v6[0] & 0xe0) != 0x20) {
        return false; // not global unicast (ULA, link-local, ::, ...)
    }
    if (v6[0] == 0x20 && v6[1] == 0x01 && v6[2] == 0x0d && v6[3] == 0xb8) {
        return false; // documentation 2001:db8::/32
    }
    if (v6[0] == 0x20 && v6[1] == 0x01 && v6[2] == 0x00 && v6[3] == 0x00) {
        return false; // Teredo 2001::/32 embeds an IPv4 server
    }
    if (v6[0] == 0x20 && v6[1] == 0x02) {
        const quint32 relay = (quint32(v6[2]) << 24) | (quint32(v6[3]) << 16) | (quint32(v6[4]) << 8) | quint32(v6[5]);
        return isPublicV4(relay); // 6to4 embeds the relay IPv4
    }
    return true;
}

bool isAllowedUrl(const QUrl &url, const QStringList &allowedHosts, HostPolicy policy, QString *error)
{
    if (url.scheme() != QStringLiteral("https")) {
        failWith(error, QStringLiteral("Only https download URLs are allowed."));
        return false;
    }
    if (!url.userInfo().isEmpty()) {
        failWith(error, QStringLiteral("Download URLs with embedded credentials are refused."));
        return false;
    }
    if (url.port() != -1 && url.port() != 443) {
        failWith(error, QStringLiteral("Download URLs on non-standard ports are refused."));
        return false;
    }
    QString host = url.host().toLower();
    if (host.endsWith(QLatin1Char('.'))) {
        host.chop(1);
    }
    if (host.isEmpty()) {
        failWith(error, QStringLiteral("Download URL has no host."));
        return false;
    }
    if (policy == HostPolicy::AllowlistOnly) {
        for (const QString &allowed : allowedHosts) {
            QString candidate = allowed.trimmed().toLower();
            if (candidate.endsWith(QLatin1Char('.'))) {
                candidate.chop(1);
            }
            if (host == candidate) {
                return true;
            }
        }
        failWith(error, QStringLiteral("Download host %1 is not on this provider's allowlist.").arg(host));
        return false;
    }
    // AnyPublicHttps: source-host providers (Openverse). Names only,
    // no local suffixes, no IP spellings in any encoding.
    if (host == QStringLiteral("localhost") || host.endsWith(QStringLiteral(".local")) || host.endsWith(QStringLiteral(".internal")) ||
        host.endsWith(QStringLiteral(".home.arpa")) || !host.contains(QLatin1Char('.')) || host.contains(QLatin1Char('_'))) {
        failWith(error, QStringLiteral("Download host %1 looks local and is refused.").arg(host));
        return false;
    }
    const QHostAddress literal(host);
    if (!literal.isNull() || looksLikeEncodedIp(host)) {
        failWith(error, QStringLiteral("Literal-IP download hosts are refused; use the provider's host name."));
        return false;
    }
    return true;
}

bool isPathInsideRoots(const QString &path, const QStringList &roots)
{
    const QString canonical = canonicalDir(path);
    if (canonical.isEmpty()) {
        return false;
    }
    for (const QString &root : roots) {
        const QString canonicalRoot = canonicalDir(root);
        if (canonicalRoot.isEmpty()) {
            continue;
        }
        if (canonical == canonicalRoot || canonical.startsWith(canonicalRoot + QLatin1Char('/'))) {
            return true;
        }
    }
    return false;
}

QString sanitizedFileName(const QString &suggested, const QString &kind)
{
    QString name = QFileInfo(suggested).fileName().trimmed();
    const int dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot <= 0) {
        return QString();
    }
    const QString ext = name.mid(dot + 1).toLower();
    if (!extensionsFor(kind).contains(ext)) {
        return QString();
    }
    QString stem = name.left(dot);
    for (QChar &c : stem) {
        // Other_Format covers bidi overrides (U+202E spoofs the
        // extension in file managers) and zero-width joiners.
        if (c.category() == QChar::Other_Control || c.category() == QChar::Other_Format || QStringLiteral("/\\:*?\"<>|").contains(c)) {
            c = QLatin1Char('_');
        }
    }
    while (stem.startsWith(QLatin1Char('.')) || stem.startsWith(QLatin1Char(' '))) {
        stem.remove(0, 1);
    }
    stem = stem.trimmed();
    while (stem.endsWith(QLatin1Char('.')) || stem.endsWith(QLatin1Char(' '))) {
        stem.chop(1); // Windows silently strips these: "photo...jpg"
    }
    // Windows device names are reserved with ANY extension and with
    // extra dotted suffixes ("con.foo.jpg" still opens CON), and
    // com1-9/lpt1-9 count too (a14).
    static const QStringList reserved = {QStringLiteral("con"), QStringLiteral("prn"), QStringLiteral("aux"), QStringLiteral("nul"),
                                         QStringLiteral("com1"), QStringLiteral("com2"), QStringLiteral("com3"), QStringLiteral("com4"),
                                         QStringLiteral("com5"), QStringLiteral("com6"), QStringLiteral("com7"), QStringLiteral("com8"),
                                         QStringLiteral("com9"), QStringLiteral("lpt1"), QStringLiteral("lpt2"), QStringLiteral("lpt3"),
                                         QStringLiteral("lpt4"), QStringLiteral("lpt5"), QStringLiteral("lpt6"), QStringLiteral("lpt7"),
                                         QStringLiteral("lpt8"), QStringLiteral("lpt9")};
    if (stem.isEmpty() || reserved.contains(stem.section(QLatin1Char('.'), 0, 0).toLower())) {
        stem = QStringLiteral("download");
    }
    stem = stem.left(120);
    if (!stem.isEmpty() && stem.back().isHighSurrogate()) {
        stem.chop(1); // never split a surrogate pair at the cap
    }
    return stem + QLatin1Char('.') + ext;
}

bool isAllowedContentType(const QString &kind, const QString &contentType)
{
    const QString type = contentType.section(QLatin1Char(';'), 0, 0).trimmed().toLower();
    if (type.isEmpty() || type == QStringLiteral("application/octet-stream")) {
        return true; // the byte sniff decides
    }
    if (kind == QStringLiteral("image")) {
        return type.startsWith(QStringLiteral("image/")) && type != QStringLiteral("image/svg+xml");
    }
    if (kind == QStringLiteral("video")) {
        return type.startsWith(QStringLiteral("video/"));
    }
    if (kind == QStringLiteral("audio")) {
        return type.startsWith(QStringLiteral("audio/")) || type == QStringLiteral("application/ogg");
    }
    return false;
}

QString sniffFormat(const QByteArray &head)
{
    auto startsWith = [&head](const char *bytes, int length) {
        return head.size() >= length && head.left(length) == QByteArray(bytes, length);
    };
    if (startsWith("\xff\xd8\xff", 3)) {
        return QStringLiteral("jpeg");
    }
    if (startsWith("\x89PNG\r\n\x1a\n", 8)) {
        return QStringLiteral("png");
    }
    if (startsWith("GIF8", 4)) {
        return QStringLiteral("gif");
    }
    if (head.size() >= 12 && head.left(4) == QByteArrayLiteral("RIFF") && head.mid(8, 4) == QByteArrayLiteral("WEBP")) {
        return QStringLiteral("webp");
    }
    if (head.size() >= 12 && head.left(4) == QByteArrayLiteral("RIFF") && head.mid(8, 4) == QByteArrayLiteral("WAVE")) {
        return QStringLiteral("wav");
    }
    if (startsWith("OggS", 4)) {
        return QStringLiteral("ogg");
    }
    if (startsWith("fLaC", 4)) {
        return QStringLiteral("flac");
    }
    if (startsWith("ID3", 3) || (head.size() >= 2 && static_cast<unsigned char>(head.at(0)) == 0xff &&
                                  (static_cast<unsigned char>(head.at(1)) & 0xe0) == 0xe0)) {
        return QStringLiteral("mp3");
    }
    if (startsWith("\x1a\x45\xdf\xa3", 4)) {
        return QStringLiteral("ebml"); // webm / mkv
    }
    if (head.size() >= 12 && head.mid(4, 4) == QByteArrayLiteral("ftyp")) {
        const QString brand = QString::fromLatin1(head.mid(8, 4)).trimmed().toLower();
        if (brand.startsWith(QStringLiteral("avif")) || brand.startsWith(QStringLiteral("avis"))) {
            return QStringLiteral("avif");
        }
        return QStringLiteral("ftyp"); // mp4 / mov / m4v / m4a
    }
    return QString();
}

bool sniffMatches(const QByteArray &head, const QString &kind, const QString &fileName)
{
    const QString format = sniffFormat(head);
    const QString ext = QFileInfo(fileName).suffix().toLower();
    if (format.isEmpty()) {
        return false;
    }
    if (kind == QStringLiteral("image")) {
        return (ext == QStringLiteral("jpg") || ext == QStringLiteral("jpeg")) ? format == QStringLiteral("jpeg") : format == ext;
    }
    if (kind == QStringLiteral("video")) {
        if (ext == QStringLiteral("webm") || ext == QStringLiteral("mkv")) {
            return format == QStringLiteral("ebml");
        }
        return format == QStringLiteral("ftyp");
    }
    if (kind == QStringLiteral("audio")) {
        if (ext == QStringLiteral("m4a")) {
            return format == QStringLiteral("ftyp");
        }
        if (ext == QStringLiteral("aac")) {
            return format == QStringLiteral("mp3"); // ADTS frame sync shares the sniff
        }
        return format == ext;
    }
    return false;
}

bool shouldStripAuthHeaders(const QUrl &from, const QUrl &to)
{
    return from.host().toLower() != to.host().toLower();
}

QString redirectError(const Plan &plan, const QUrl &from, const QUrl &to, int redirectCount)
{
    if (redirectCount >= plan.maxRedirects) {
        return QStringLiteral("Too many redirects while downloading.");
    }
    if (from.scheme() == QStringLiteral("https") && to.scheme() != QStringLiteral("https")) {
        return QStringLiteral("Download redirect tried to downgrade from https; refused.");
    }
    QString error;
    if (!isAllowedUrl(to, plan.allowedHosts, plan.hostPolicy, &error)) {
        return error;
    }
    return QString();
}

Validation validate(const Request &request)
{
    Validation result;
    auto refuse = [&result](const QString &message) {
        result.error = message;
        return result;
    };
    // 1. License first, before URL or disk checks.
    if (request.license == LicenseState::Unconfirmed) {
        return refuse(QStringLiteral("License not verified: confirm the license at the source before downloading."));
    }
    if (request.license == LicenseState::Denied) {
        return refuse(QStringLiteral("This asset's license does not allow downloading it into the project."));
    }
    if (extensionsFor(request.kind).isEmpty()) {
        return refuse(QStringLiteral("Unknown media kind \"%1\".").arg(request.kind));
    }
    const QJsonObject &credit = request.credit;
    const QString attribution = credit.value(QStringLiteral("attribution")).toString();
    if (credit.value(QStringLiteral("v")).toInt() != 1 || credit.value(QStringLiteral("provider")).toString() != request.providerId ||
        credit.value(QStringLiteral("source_url")).toString().isEmpty()) {
        return refuse(QStringLiteral("A kdenlive:credit record with provider and source_url is required before downloading."));
    }
    static const QStringList strengths = {QStringLiteral("required"), QStringLiteral("appreciated"), QStringLiteral("not_required"),
                                          QStringLiteral("unknown")};
    if (!strengths.contains(attribution)) {
        return refuse(QStringLiteral("Credit record has no valid attribution strength."));
    }
    const QUrl sourceUrl(credit.value(QStringLiteral("source_url")).toString());
    if (!sourceUrl.isValid() || (sourceUrl.scheme() != QStringLiteral("https") && sourceUrl.scheme() != QStringLiteral("http")) ||
        sourceUrl.host().isEmpty() || !sourceUrl.userInfo().isEmpty()) {
        return refuse(QStringLiteral("Credit record source_url must be an http(s) page URL without credentials."));
    }
    if (attribution == QStringLiteral("unknown") && request.license == LicenseState::VerifiedFree) {
        return refuse(QStringLiteral("Credit says attribution is unknown but the license was claimed verified; resolve this first."));
    }
    // 2. SSRF guard.
    QString urlError;
    if (!isAllowedUrl(request.url, request.allowedHosts, request.hostPolicy, &urlError)) {
        return refuse(urlError);
    }
    // 3. Destination inside an allowed root.
    if (request.allowedRoots.isEmpty() || !isPathInsideRoots(request.destDir, request.allowedRoots)) {
        return refuse(QStringLiteral("Destination folder is outside the allowed roots."));
    }
    QString fileName = sanitizedFileName(request.suggestedFileName, request.kind);
    if (fileName.isEmpty()) {
        fileName = sanitizedFileName(request.url.fileName(), request.kind);
    }
    if (fileName.isEmpty()) {
        return refuse(QStringLiteral("Cannot derive a safe %1 file name for this download.").arg(request.kind));
    }
    const QString destDir = canonicalDir(request.destDir);
    QString destPath = destDir + QLatin1Char('/') + fileName;
    if (QFileInfo::exists(destPath)) {
        const int dot = fileName.lastIndexOf(QLatin1Char('.'));
        const QString stem = fileName.left(dot);
        const QString ext = fileName.mid(dot);
        bool placed = false;
        for (int i = 1; i <= 100 && !placed; ++i) {
            const QString candidate = destDir + QLatin1Char('/') + stem + QStringLiteral("-%1").arg(i) + ext;
            if (!QFileInfo::exists(candidate)) {
                destPath = candidate;
                placed = true;
            }
        }
        if (!placed) {
            return refuse(QStringLiteral("Too many files with this name already exist in the destination folder."));
        }
    }
    const QString partPath = destPath + QStringLiteral(".part");
    if (QFileInfo(partPath).isSymLink()) {
        return refuse(QStringLiteral("Refusing to write through a symlinked partial file."));
    }
    // 4. Caps.
    const qint64 maxBytes = request.maxBytes > 0 ? request.maxBytes : defaultMaxBytes(request.kind);
    if (maxBytes > hardMaxBytes(request.kind)) {
        return refuse(QStringLiteral("Requested size cap exceeds the %1 hard cap.").arg(request.kind));
    }
    Plan plan;
    plan.url = request.url;
    plan.url.setFragment(QString());
    plan.providerId = request.providerId;
    plan.kind = request.kind;
    plan.destPath = destPath;
    plan.partPath = partPath;
    plan.allowedHosts = request.allowedHosts;
    plan.hostPolicy = request.hostPolicy;
    plan.credit = credit;
    plan.maxBytes = maxBytes;
    plan.maxRedirects = qBound(0, request.maxRedirects, 10);
    result.plan = plan;
    return result;
}

// --- Downloader -----------------------------------------------------------

Downloader::Downloader(QObject *parent)
    : QObject(parent)
{
    m_inactivity.setSingleShot(true);
    m_inactivity.setInterval(60 * 1000);
    connect(&m_inactivity, &QTimer::timeout, this, &Downloader::onInactivityTimeout);
}

Downloader::~Downloader()
{
    if (m_reply) {
        m_reply->abort();
        m_reply->deleteLater();
    }
    cleanupPartFile();
}

bool Downloader::start(const Plan &plan, const QMap<QString, QString> &headers)
{
    // a14 defense in depth: a Plan is a plain struct, so a caller
    // that skipped validate() (or mutated the plan afterwards) must
    // not turn this into an http/loopback fetcher. Re-check the URL
    // under the plan's own host policy and require a positive cap.
    QString urlError;
    if (isRunning() || QFileInfo(plan.partPath).isSymLink() || plan.maxBytes <= 0 ||
        !isAllowedUrl(plan.url, plan.allowedHosts, plan.hostPolicy, &urlError)) {
        return false;
    }
    m_plan = plan;
    m_headers.clear();
    for (auto it = headers.constBegin(); it != headers.constEnd(); ++it) {
        const QString name = it.key().toLower();
        if (name == QStringLiteral("authorization") || name == QStringLiteral("x-apikey")) {
            m_headers.insert(it.key(), it.value());
        }
    }
    m_file.setFileName(plan.partPath);
    if (!m_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    m_received = 0;
    m_wireReceived = 0;
    m_total = -1;
    m_redirects = 0;
    m_cancelled = false;
    m_failed = false;
    m_head.clear();
    beginRequest(plan.url);
    return true;
}

void Downloader::beginRequest(const QUrl &url)
{
    // a13 DNS-rebinding narrowing for source-host downloads
    // (Openverse): every resolved address must be public before
    // the request goes out, on the first hop and every redirect.
    // QNetworkAccessManager re-resolves for the actual connection,
    // so a TOCTOU window remains; TLS peer verification, caps and
    // content sniffing are the other layers, and provider
    // allowlists (the default) do not need this check.
    if (m_plan.hostPolicy == HostPolicy::AnyPublicHttps) {
        m_inactivity.start();
        m_dnsLookupId = QHostInfo::lookupHost(url.host(), this, [this, url](const QHostInfo &info) {
            m_dnsLookupId = -1;
            if (m_cancelled) {
                cleanupPartFile();
                Q_EMIT failed(QStringLiteral("Download cancelled; partial file removed."));
                return;
            }
            if (info.error() != QHostInfo::NoError || info.addresses().isEmpty()) {
                fail(QStringLiteral("Could not resolve the download host; nothing was saved."));
                return;
            }
            for (const QHostAddress &address : info.addresses()) {
                if (!isPublicAddress(address)) {
                    fail(QStringLiteral("Download host resolves to a non-public address; refusing (SSRF guard)."));
                    return;
                }
            }
            sendRequest(url);
        });
        return;
    }
    sendRequest(url);
}

void Downloader::sendRequest(const QUrl &url)
{
    QNetworkRequest request(url);
    QSslConfiguration ssl = QSslConfiguration::defaultConfiguration();
    ssl.setPeerVerifyMode(QSslSocket::VerifyPeer); // explicit: never ignoreSslErrors (a13)
    request.setSslConfiguration(ssl);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Kdenlive mcplive online-resources"));
    for (auto it = m_headers.constBegin(); it != m_headers.constEnd(); ++it) {
        request.setRawHeader(it.key().toLatin1(), it.value().toUtf8());
    }
    m_reply = m_manager.get(request);
    connect(m_reply, &QNetworkReply::readyRead, this, &Downloader::onReadyRead);
    connect(m_reply, &QNetworkReply::metaDataChanged, this, &Downloader::onMetaDataChanged);
    connect(m_reply, &QNetworkReply::finished, this, &Downloader::onReplyFinished);
    m_inactivity.start();
}

void Downloader::cancel()
{
    m_cancelled = true;
    if (m_dnsLookupId >= 0) {
        QHostInfo::abortHostLookup(m_dnsLookupId);
        m_dnsLookupId = -1;
        cleanupPartFile();
        Q_EMIT failed(QStringLiteral("Download cancelled; partial file removed."));
    }
    if (m_reply) {
        m_reply->abort();
    }
}

void Downloader::onInactivityTimeout()
{
    if (m_dnsLookupId >= 0) {
        QHostInfo::abortHostLookup(m_dnsLookupId);
        m_dnsLookupId = -1;
        fail(QStringLiteral("Download stalled resolving the host; partial file removed."));
        return;
    }
    if (m_reply) {
        m_reply->abort();
        fail(QStringLiteral("Download stalled (no data for 60 seconds); partial file removed."));
    }
}

void Downloader::onMetaDataChanged()
{
    if (!m_reply || m_failed) {
        return;
    }
    const int status = m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status >= 300 && status < 400) {
        // Redirect responses commonly carry text/html and a small
        // Content-Length; judging them as media failed legitimate
        // downloads before onReplyFinished could follow the hop
        // (which re-validates the target). The final response is
        // still checked below on its own metadata.
        return;
    }
    const QVariant length = m_reply->header(QNetworkRequest::ContentLengthHeader);
    if (length.isValid()) {
        m_total = length.toLongLong();
        if (m_total > m_plan.maxBytes) {
            m_reply->abort();
            fail(QStringLiteral("File is larger than the %1 MB cap for %2 downloads; nothing was saved.")
                     .arg(m_plan.maxBytes / (1024 * 1024))
                     .arg(m_plan.kind));
            return;
        }
    }
    const QString contentType = m_reply->header(QNetworkRequest::ContentTypeHeader).toString();
    if (!contentType.isEmpty() && !isAllowedContentType(m_plan.kind, contentType)) {
        m_reply->abort();
        fail(QStringLiteral("Server returned %1, which is not %2 media; nothing was saved.").arg(contentType, m_plan.kind));
    }
}

void Downloader::onReadyRead()
{
    if (!m_reply || m_failed) {
        return;
    }
    m_inactivity.start();
    while (m_reply->bytesAvailable() > 0) {
        const QByteArray chunk = m_reply->read(256 * 1024);
        if (chunk.isEmpty()) {
            break;
        }
        if (m_head.size() < 16) {
            m_head += chunk.left(16 - m_head.size());
        }
        m_received += chunk.size();
        m_wireReceived += chunk.size();
        // Redirect bodies reset m_received per hop; the wire total does
        // not, so a redirect chain cannot multiply the byte budget.
        if (m_received > m_plan.maxBytes || m_wireReceived > m_plan.maxBytes + 1024 * 1024) {
            m_reply->abort();
            fail(QStringLiteral("Download exceeded the size cap; partial file removed."));
            return;
        }
        if (m_file.write(chunk) != chunk.size()) {
            m_reply->abort();
            fail(QStringLiteral("Could not write the downloaded file (disk full or not writable)."));
            return;
        }
    }
    Q_EMIT progress(m_received, m_total);
}

void Downloader::onReplyFinished()
{
    QNetworkReply *reply = m_reply;
    m_reply = nullptr;
    m_inactivity.stop();
    if (!reply) {
        return;
    }
    const QUrl currentUrl = reply->request().url();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QUrl redirectTarget = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
    const QNetworkReply::NetworkError error = reply->error();
    reply->deleteLater();
    if (m_failed) {
        return; // fail() already cleaned up and reported
    }
    if (m_cancelled) {
        cleanupPartFile();
        Q_EMIT failed(QStringLiteral("Download cancelled; partial file removed."));
        return;
    }
    if (status >= 300 && status < 400 && !redirectTarget.isEmpty()) {
        const QUrl target = currentUrl.resolved(redirectTarget);
        const QString problem = redirectError(m_plan, currentUrl, target, m_redirects);
        if (!problem.isEmpty()) {
            fail(problem);
            return;
        }
        ++m_redirects;
        if (shouldStripAuthHeaders(currentUrl, target)) {
            m_headers.clear();
        }
        // Restart the partial file: redirect bodies are not media.
        m_file.resize(0);
        m_file.seek(0);
        m_received = 0;
        m_total = -1;
        m_head.clear();
        beginRequest(target);
        return;
    }
    if (error != QNetworkReply::NoError || status < 200 || status >= 300) {
        fail(status > 0 ? QStringLiteral("Download failed (HTTP %1); nothing was saved.").arg(status)
                        : QStringLiteral("Download failed (network error); nothing was saved."));
        return;
    }
    m_file.flush();
    m_file.close();
    if (m_received == 0 || !sniffMatches(m_head, m_plan.kind, m_plan.destPath)) {
        fail(QStringLiteral("Downloaded bytes do not look like %1 media; file discarded.").arg(m_plan.kind));
        return;
    }
    QString destPath = m_plan.destPath;
    if (QFileInfo::exists(destPath)) { // appeared while downloading
        const QFileInfo info(destPath);
        for (int i = 1; i <= 100; ++i) {
            const QString candidate = info.absolutePath() + QLatin1Char('/') + info.completeBaseName() + QStringLiteral("-%1.").arg(i) + info.suffix();
            if (!QFileInfo::exists(candidate)) {
                destPath = candidate;
                break;
            }
        }
    }
    if (QFileInfo::exists(destPath) || !QFile::rename(m_plan.partPath, destPath)) {
        fail(QStringLiteral("Could not move the downloaded file into place."));
        return;
    }
    QFile::setPermissions(destPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther);
    Q_EMIT finished(destPath, m_plan.credit);
}

void Downloader::fail(const QString &error)
{
    if (m_failed) {
        return;
    }
    m_failed = true;
    m_inactivity.stop();
    cleanupPartFile();
    Q_EMIT failed(error);
}

void Downloader::cleanupPartFile()
{
    if (m_file.isOpen()) {
        m_file.close();
    }
    if (!m_plan.partPath.isEmpty() && !QFileInfo(m_plan.partPath).isSymLink()) {
        QFile::remove(m_plan.partPath);
    }
}

} // namespace MediaDownload
