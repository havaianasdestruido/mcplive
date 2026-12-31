// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#pragma once
#include "artcraftdiscovery.h"
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSet>
// Phase 27: MCP client for ArtCraft apps. Each app ships `<app>-cli mcp`
// (stdio JSON-RPC); the unified gateway is `craft-ai-mcp --stdio`.
// Synchronous request/response with timeout on the calling thread: tool
// calls are already serialized on MCPLive's main thread, and a hung app
// must fail with an actionable error instead of freezing the editor.
//
// The server is treated as hostile/buggy (stability area A03, tests in
// tests/artcraft/test_hostile_client.py): the timeout is a total deadline
// (a byte-trickling server cannot extend it), responses are matched by
// id, notifications and server->client requests are skipped, invalid
// JSON / non-object results are errors rather than empty successes,
// messages are size-capped, stderr is drained into a bounded tail (a
// chatty app can neither deadlock on a full pipe nor grow our memory),
// process death is reported as death with the stderr tail, and any
// desync (timeout, garbage, oversize, death) kills the process so the
// next call re-handshakes on a fresh stream instead of reading a late
// reply as the answer to a different request. A well-formed JSON-RPC
// error keeps the process: the stream is still in sync.
struct ArtCraftMcpResult { bool ok = false; QJsonObject value; QString error; };
class ArtCraftMcpClient {
public:
    explicit ArtCraftMcpClient(QString program, QStringList args = {QStringLiteral("mcp")},
                               QString launchError = {}, QString missingError = {})
        : m_program(std::move(program)), m_args(std::move(args)),
          m_launchError(std::move(launchError)), m_missingError(std::move(missingError)) {}
    ~ArtCraftMcpClient() {
        if (m_proc.state() != QProcess::NotRunning) {
            m_proc.closeWriteChannel();
            if (!m_proc.waitForFinished(500)) {
                m_proc.kill();
                m_proc.waitForFinished(1000);
            }
        }
    }
    static ArtCraftMcpClient forApp(const ArtCraftApp &app) {
        // The `mcp` argv is NOT uniform across the suite (real shipped CLIs,
        // stability areas A08/A09/A10, 2026-12-30; tests in
        // tests/artcraft/test_argv_roots.py):
        // - photo/fig/design/word REFUSE plain `mcp`: both
        //   --automation-read-root and --automation-write-root are required,
        //   pointing at existing directories.
        // - vector/effect/ani/sound/texture/material/deck/pdf/cad ACCEPT
        //   the roots (initialize OK with them). They get roots too, so the
        //   proxy is confined wherever the app supports it instead of
        //   exposing the whole filesystem. Confinement itself is claimed
        //   by the apps, not yet proven by an escape test on the real
        //   binaries.
        // - light (unknown option) and film (no answer with roots) REJECT
        //   the flags, and grid/craft-anything are untested with them:
        //   plain `mcp`, i.e. unconfined. Never guess roots for an app --
        //   extend the set only with a real-app test.
        static const QSet<QString> automationRootApps = {
            QStringLiteral("photocraft"), QStringLiteral("figcraft"),
            QStringLiteral("designcraft"), QStringLiteral("wordcraft"),
            QStringLiteral("vectorcraft"), QStringLiteral("effectcraft"),
            QStringLiteral("anicraft"), QStringLiteral("soundcraft"),
            QStringLiteral("texturecraft"), QStringLiteral("materialcraft"),
            QStringLiteral("deckcraft"), QStringLiteral("pdfcraft"),
            QStringLiteral("cadcraft")};
        if (!automationRootApps.contains(app.id))
            return ArtCraftMcpClient(findArtCraftCli(app), {QStringLiteral("mcp")}, {},
                                 app.name + QStringLiteral(" is not installed (install via ArtCraft Launcher, then retry)"));
        const QString base = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        const QString root = base + QStringLiteral("/artcraft-automation/") + app.id;
        // A missing root is a hard startup error in the apps that require
        // it, and a pre-planted symlink/file at the root path would
        // silently redirect the agent's confined folder elsewhere. Refuse
        // to spawn at all instead of launching unconfined or misdirected.
        const QFileInfo info(root);
        QString error;
        if (base.isEmpty())
            error = QStringLiteral("no writable app-data location for the ArtCraft automation root");
        else if (info.isSymLink() || (info.exists() && !info.isDir()))
            error = QStringLiteral("ArtCraft automation root %1 exists and is not a plain directory").arg(root);
        else if (!QDir().mkpath(root) || !QFileInfo(root).isDir())
            error = QStringLiteral("could not create ArtCraft automation root %1").arg(root);
        return ArtCraftMcpClient(findArtCraftCli(app),
                                 {QStringLiteral("mcp"),
                                  QStringLiteral("--automation-read-root"), root,
                                  QStringLiteral("--automation-write-root"), root},
                                 error,
                                 app.name + QStringLiteral(" is not installed (install via ArtCraft Launcher, then retry)"));
    }
    static ArtCraftMcpClient gateway() {
        return ArtCraftMcpClient(findArtCraftGateway(), {QStringLiteral("--stdio")}, {},
                                 QStringLiteral("the Craft gateway (craft-ai-mcp) is not installed "
                                                "(install via ArtCraft Launcher, Settings > AI agents, then retry)"));
    }
    QString program() const { return m_program; }
    QStringList args() const { return m_args; }
    QString launchError() const { return m_launchError; }
    QString missingError() const { return m_missingError; }
    bool available() const { return !m_program.isEmpty() && m_launchError.isEmpty(); }
    // timeoutMs is the total budget, handshake and pagination included.
    ArtCraftMcpResult listTools(int timeoutMs = 10000) {
        QElapsedTimer deadline;
        deadline.start();
        auto init = handshake(timeoutMs, deadline);
        if (!init.ok) return init;
        QJsonArray tools;
        QSet<QString> seenCursors;
        QString cursor;
        for (int page = 0;; ++page) {
            QJsonObject params;
            if (!cursor.isEmpty()) params.insert(QStringLiteral("cursor"), cursor);
            auto r = request(QStringLiteral("tools/list"), params, timeoutMs, deadline);
            if (!r.ok) return r;
            const QJsonValue pageTools = r.value.value(QStringLiteral("tools"));
            if (!pageTools.isArray())
                return protocolError(QStringLiteral("tools/list result has no tools array"));
            for (const auto &t : pageTools.toArray()) tools.append(t);
            if (tools.size() > kMaxTools)
                return protocolError(QStringLiteral("tools/list returned more than %1 tools").arg(kMaxTools));
            cursor = r.value.value(QStringLiteral("nextCursor")).toString();
            if (cursor.isEmpty()) break;
            if (page >= kMaxPages || seenCursors.contains(cursor))
                return protocolError(QStringLiteral("tools/list pagination does not terminate"));
            seenCursors.insert(cursor);
        }
        return {true, {{QStringLiteral("tools"), tools}}, {}};
    }
    ArtCraftMcpResult callTool(const QString &name, const QJsonObject &args, int timeoutMs = 120000) {
        if (name.isEmpty()) return {false, {}, QStringLiteral("ArtCraft tool name is empty")};
        QElapsedTimer deadline;
        deadline.start();
        auto init = handshake(timeoutMs, deadline);
        if (!init.ok) return init;
        return request(QStringLiteral("tools/call"),
                       {{QStringLiteral("name"), name}, {QStringLiteral("arguments"), args}},
                       timeoutMs, deadline);
    }
    // Proxy naming inside MCPLive's own MCP: artcraft.<app>.<tool>
    static QString proxyName(const QString &appId, const QString &tool) {
        return QStringLiteral("artcraft.") + appId + QLatin1Char('.') + tool;
    }

private:
    static constexpr int kMaxMessageBytes = 32 * 1024 * 1024;
    static constexpr int kMaxTools = 100000;
    static constexpr int kMaxPages = 100;
    static constexpr int kStderrTailBytes = 4096;

    static qint64 remainingMs(int timeoutMs, const QElapsedTimer &deadline) {
        return timeoutMs - deadline.elapsed();
    }
    // Server-originated text (error message, stderr) is untrusted
    // Unicode (A24 i18n): lone surrogates become U+FFFD so our JSON
    // output stays valid, and bidi embedding/override/isolate controls
    // are stripped so a diagnostic cannot spoof its own rendering.
    // Legitimate RTL text, ZWJ/ZWNJ and LRM/RLM are kept. Our own
    // messages and filesystem paths are never sanitized.
    static QString sanitizeServerText(QString text)
    {
        QString out;
        out.reserve(text.size());
        for (qsizetype i = 0; i < text.size(); ++i) {
            const QChar c = text.at(i);
            const ushort u = c.unicode();
            if ((u >= 0x202A && u <= 0x202E) || (u >= 0x2066 && u <= 0x2069))
                continue;
            if (c.isHighSurrogate()) {
                if (i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
                    out += c;
                    out += text.at(++i);
                } else {
                    out += QChar(0xFFFD);
                }
            } else if (c.isLowSurrogate()) {
                out += QChar(0xFFFD);
            } else {
                out += c;
            }
        }
        return out;
    }
    QString withStderrTail(const QString &error) const {
        QString tail = sanitizeServerText(QString::fromUtf8(m_stderrTail)).trimmed();
        if (tail.isEmpty()) return error;
        if (tail.size() > 500) {
            // Cut on a code-point boundary: right(500) alone can split
            // a surrogate pair (emoji) or orphan a combining mark.
            qsizetype start = tail.size() - 500;
            while (start < tail.size()
                   && (tail.at(start).isLowSurrogate()
                       || tail.at(start).category() == QChar::Mark_NonSpacing
                       || tail.at(start).category() == QChar::Mark_SpacingCombining
                       || tail.at(start).category() == QChar::Mark_Enclosing))
                ++start;
            tail = tail.mid(start);
        }
        return error + QStringLiteral(" (server stderr: ") + tail + QLatin1Char(')');
    }
    // Stream can no longer be trusted: kill the process so the next call
    // starts and handshakes afresh. Returns the error result to propagate.
    ArtCraftMcpResult protocolError(const QString &error) {
        ArtCraftMcpResult r{false, {}, withStderrTail(error)};
        reset();
        return r;
    }
    void reset() {
        if (m_proc.state() != QProcess::NotRunning) {
            m_proc.kill();
            m_proc.waitForFinished(1000);
        }
        m_buf.clear();
        m_stderrTail.clear();
        m_initialized = false;
    }
    void drainStderr() {
        const QByteArray err = m_proc.readAllStandardError();
        if (!err.isEmpty()) {
            m_stderrTail += err;
            m_stderrTail = m_stderrTail.right(kStderrTailBytes);
            // The byte cap can land inside a UTF-8 sequence (CJK/emoji
            // stderr); drop leading continuation bytes so decoding does
            // not invent a U+FFFD the server never sent. Genuinely
            // invalid bytes still decode to U+FFFD, as they should.
            int drop = 0;
            while (drop < m_stderrTail.size()
                   && (static_cast<unsigned char>(m_stderrTail.at(drop)) & 0xC0) == 0x80)
                ++drop;
            if (drop > 0)
                m_stderrTail.remove(0, drop);
        }
    }
    bool writeLine(const QJsonObject &msg, int timeoutMs, const QElapsedTimer &deadline) {
        const QByteArray line = QJsonDocument(msg).toJson(QJsonDocument::Compact) + '\n';
        if (m_proc.write(line) != line.size()) return false;
        const qint64 left = remainingMs(timeoutMs, deadline);
        return left > 0 && m_proc.waitForBytesWritten(int(left));
    }

    ArtCraftMcpResult handshake(int timeoutMs, const QElapsedTimer &deadline) {
        if (!m_launchError.isEmpty()) return {false, {}, m_launchError};
        if (m_program.isEmpty()) return {false, {}, m_missingError.isEmpty() ? QStringLiteral("ArtCraft CLI not installed (install via ArtCraft Launcher)") : m_missingError};
        if (m_initialized && m_proc.state() != QProcess::NotRunning) return {true, {}, {}};
        reset(); // dead or half-initialized process: start clean
        // A11: never exec a relative program path (cwd/project hijack)
        // and never resolve a bare name through relative PATH entries.
        // Absolute path must be an executable regular file.
        QString program = m_program;
        if (!QDir::isAbsolutePath(program)) {
            program = artCraftFindExecutable(program);
            if (program.isEmpty())
                return {false, {}, QStringLiteral("Refusing to start ArtCraft CLI from a relative or non-executable path: ") + m_program};
        } else if (!artCraftIsExecutableFile(program)) {
            return {false, {}, QStringLiteral("ArtCraft CLI is not an executable file: ") + m_program};
        }
        m_proc.setProcessEnvironment(artCraftChildEnvironment());
        m_proc.start(program, m_args);
        const qint64 left = remainingMs(timeoutMs, deadline);
        if (left <= 0 || !m_proc.waitForStarted(int(left))) {
            drainStderr();
            return protocolError(QStringLiteral("Failed to start ") + m_program
                                 + QStringLiteral(": ") + m_proc.errorString());
        }
        const QJsonObject initParams{
            {QStringLiteral("protocolVersion"), QStringLiteral("2025-06-18")},
            {QStringLiteral("capabilities"), QJsonObject{}},
            {QStringLiteral("clientInfo"),
             QJsonObject{{QStringLiteral("name"), QStringLiteral("mcplive")},
                         {QStringLiteral("version"), QStringLiteral("1.0")}}}};
        auto r = request(QStringLiteral("initialize"), initParams, timeoutMs, deadline);
        if (!r.ok) { reset(); return r; } // even a JSON-RPC error leaves us uninitialized
        if (r.value.value(QStringLiteral("protocolVersion")).toString().isEmpty())
            return protocolError(QStringLiteral("ArtCraft MCP initialize result has no protocolVersion"));
        if (!writeLine({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("method"), QStringLiteral("notifications/initialized")}},
                       timeoutMs, deadline))
            return protocolError(QStringLiteral("ArtCraft MCP write failed on notifications/initialized"));
        m_initialized = true;
        return {true, {}, {}};
    }

    ArtCraftMcpResult request(const QString &method, const QJsonObject &params,
                              int timeoutMs, const QElapsedTimer &deadline) {
        const int id = ++m_id;
        if (!writeLine({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), id},
                        {QStringLiteral("method"), method},
                        {QStringLiteral("params"), params}},
                       timeoutMs, deadline)) {
            drainStderr();
            if (m_proc.state() == QProcess::NotRunning)
                return protocolError(exitedMessage(method));
            return protocolError(QStringLiteral("ArtCraft MCP timeout: %1 did not answer %2 within %3 ms. The app may be hung; kill any hung instance, then retry.").arg(m_program, method).arg(timeoutMs));
        }
        for (;;) {
            const int nl = m_buf.indexOf('\n');
            if (nl >= 0) {
                const QByteArray line = m_buf.left(nl).trimmed();
                m_buf.remove(0, nl + 1);
                if (line.isEmpty()) continue;
                if (line.size() > kMaxMessageBytes)
                    return protocolError(QStringLiteral("ArtCraft MCP message too large on ") + method);
                QJsonParseError parseError;
                const QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
                if (parseError.error != QJsonParseError::NoError || !doc.isObject())
                    return protocolError(QStringLiteral("ArtCraft MCP invalid JSON on ") + method
                                         + QStringLiteral(": ") + parseError.errorString());
                const QJsonObject msg = doc.object();
                if (msg.contains(QStringLiteral("method"))) {
                    // Notification or server->client request, not our
                    // response. Answer requests with method-not-found so
                    // the server does not wait on us, then keep waiting.
                    if (msg.contains(QStringLiteral("id"))) {
                        QElapsedTimer replyDeadline;
                        replyDeadline.start();
                        writeLine({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                   {QStringLiteral("id"), msg.value(QStringLiteral("id"))},
                                   {QStringLiteral("error"),
                                    QJsonObject{{QStringLiteral("code"), -32601},
                                                {QStringLiteral("message"),
                                                 QStringLiteral("mcplive does not handle server requests")}}}},
                                  1000, replyDeadline);
                    }
                    continue;
                }
                if (msg.value(QStringLiteral("id")).toInt(-1) != id)
                    continue; // stale/mismatched response: not ours, keep waiting
                if (msg.contains(QStringLiteral("error"))) {
                    const QJsonObject err = msg.value(QStringLiteral("error")).toObject();
                    QString text = sanitizeServerText(err.value(QStringLiteral("message")).toString());
                    if (text.isEmpty()) text = QStringLiteral("ArtCraft MCP error on ") + method;
                    if (err.contains(QStringLiteral("code")))
                        text += QStringLiteral(" (code %1)").arg(err.value(QStringLiteral("code")).toInt());
                    drainStderr();
                    return {false, {}, withStderrTail(text)}; // stream still in sync
                }
                if (!msg.value(QStringLiteral("result")).isObject())
                    return protocolError(QStringLiteral("ArtCraft MCP response on ") + method
                                         + QStringLiteral(" has no result object"));
                return {true, msg.value(QStringLiteral("result")).toObject(), {}};
            }
            if (m_buf.size() > kMaxMessageBytes)
                return protocolError(QStringLiteral("ArtCraft MCP message too large on ") + method);
            const qint64 left = remainingMs(timeoutMs, deadline);
            if (left <= 0) {
                drainStderr();
                return protocolError(QStringLiteral("ArtCraft MCP timeout: %1 did not answer %2 within %3 ms. The app may be hung; kill any hung instance, then retry.").arg(m_program, method).arg(timeoutMs));
            }
            // Short slices so stderr is drained even while stdout is quiet.
            m_proc.waitForReadyRead(int(qMin<qint64>(left, 50)));
            drainStderr();
            m_buf += m_proc.readAllStandardOutput();
            if (m_proc.state() == QProcess::NotRunning && !m_buf.contains('\n')) {
                m_buf += m_proc.readAllStandardOutput();
                drainStderr();
                if (!m_buf.contains('\n'))
                    return protocolError(exitedMessage(method));
            }
        }
    }
    QString exitedMessage(const QString &method) const {
        return QStringLiteral("ArtCraft MCP server exited (code %1) during %2")
            .arg(m_proc.exitCode()).arg(method);
    }

    QString m_program;
    QStringList m_args;
    QString m_launchError; // set by forApp when spawning must be refused
    QString m_missingError; // actionable error when m_program is empty
    QProcess m_proc;
    QByteArray m_buf;        // partial line + lines not yet consumed
    QByteArray m_stderrTail; // bounded, for error messages
    int m_id = 0;
    bool m_initialized = false;
};
