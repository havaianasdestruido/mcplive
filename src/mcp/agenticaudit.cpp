/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "agenticaudit.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <utility>

namespace Mcp
{
namespace AgenticAudit
{
namespace
{

constexpr int kSchemaVersion = 1;

bool isCredentialKey(const QString &key)
{
    const QString lower = key.toLower();
    // Keep in sync with summarizeValue() in permissions.cpp. "auth" is
    // matched as a word part only, so "author" stays visible.
    return lower.contains(QStringLiteral("token")) || lower.contains(QStringLiteral("password"))
        || lower.contains(QStringLiteral("passwd")) || lower.contains(QStringLiteral("secret"))
        || lower.contains(QStringLiteral("authorization")) || lower.contains(QStringLiteral("bearer"))
        || lower.contains(QStringLiteral("cookie")) || lower.contains(QStringLiteral("signature"))
        || lower.contains(QStringLiteral("api_key")) || lower.contains(QStringLiteral("api-key"))
        || lower.contains(QStringLiteral("apikey")) || lower.contains(QStringLiteral("credential"))
        || lower.contains(QStringLiteral("subscription")) || lower.contains(QStringLiteral("private_key"))
        || lower.contains(QStringLiteral("access_key")) || lower == QStringLiteral("auth")
        || lower.startsWith(QStringLiteral("auth_")) || lower.endsWith(QStringLiteral("_auth"))
        || lower.contains(QStringLiteral("_auth_"));
}

// Secrets also arrive embedded in innocent-looking strings (a URL with
// ?token=..., a header dump, "Bearer ..."). Scrub those shapes from
// every string that reaches the history, not only credential keys.
QString scrubSecretShapes(QString text)
{
    static const QRegularExpression bearer(QStringLiteral("(?i)\\bbearer\\s+\\S+"));
    static const QRegularExpression assignment(
        QStringLiteral("(?i)\\b(token|password|passwd|secret|api[_-]?key|authorization|cookie|signature)\\s*[:=]\\s*\\S+"));
    text.replace(bearer, QStringLiteral("Bearer <redacted>"));
    text.replace(assignment, QStringLiteral("\\1=<redacted>"));
    return text;
}

// Mirrors summarizeValue in permissions.cpp so the history, the audit
// log and the confirmation summary all show the same redaction.
QJsonValue summarizeValue(const QString &key, const QJsonValue &value, int depth)
{
    if (isCredentialKey(key)) {
        return QStringLiteral("<redacted>");
    }
    if (value.isString()) {
        QString text = scrubSecretShapes(value.toString());
        if (text.size() > 200) {
            text = text.left(200) + QStringLiteral("...");
        }
        return text;
    }
    if (value.isObject() && depth < 3) {
        QJsonObject summarized;
        const QJsonObject object = value.toObject();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            summarized.insert(it.key(), summarizeValue(it.key(), it.value(), depth + 1));
        }
        return summarized;
    }
    if (value.isArray() && depth < 3) {
        QJsonArray summarized;
        const QJsonArray array = value.toArray();
        const int limit = qMin(array.size(), 20);
        for (int i = 0; i < limit; ++i) {
            summarized.append(summarizeValue(key, array.at(i), depth + 1));
        }
        if (array.size() > limit) {
            summarized.append(QStringLiteral("... (%1 more)").arg(array.size() - limit));
        }
        return summarized;
    }
    if (value.isObject() || value.isArray()) {
        return QStringLiteral("<nested>");
    }
    return value;
}

std::optional<qint64> optionalInt64(const QJsonObject &object, const QString &key)
{
    const QJsonValue value = object.value(key);
    if (!value.isDouble()) {
        return std::nullopt;
    }
    const double number = value.toDouble();
    if (!(number >= -9007199254740991.0 && number <= 9007199254740991.0)) {
        return std::nullopt; // inf/NaN/huge: cast would be UB
    }
    return static_cast<qint64>(number);
}

QString csvField(const QString &field)
{
    // Spreadsheet formula injection: a summary starting with =, +, -
    // or @ must not execute when the export is opened in a sheet.
    const QString trimmed = field.trimmed();
    if (!trimmed.isEmpty() && QStringLiteral("=+-@").contains(trimmed.at(0))) {
        return csvField(QLatin1Char('\'') + field);
    }
    if (!field.contains(QLatin1Char(',')) && !field.contains(QLatin1Char('"'))
        && !field.contains(QLatin1Char('\n')) && !field.contains(QLatin1Char('\r'))) {
        return field;
    }
    QString escaped = field;
    escaped.replace(QLatin1Char('"'), QStringLiteral("\"\""));
    return QLatin1Char('"') + escaped + QLatin1Char('"');
}

QString markdownCell(QString text)
{
    text.replace(QLatin1Char('|'), QStringLiteral("\\|"));
    text.replace(QLatin1Char('<'), QStringLiteral("&lt;"));
    text.replace(QLatin1Char('>'), QStringLiteral("&gt;"));
    text.replace(QLatin1Char('\r'), QLatin1Char(' '));
    text.replace(QLatin1Char('\n'), QStringLiteral("<br>"));
    return text;
}

} // namespace

QString eventKindName(EventKind kind)
{
    switch (kind) {
    case EventKind::SessionStarted:
        return QStringLiteral("session_started");
    case EventKind::SessionEnded:
        return QStringLiteral("session_ended");
    case EventKind::StepStarted:
        return QStringLiteral("step_started");
    case EventKind::StepCompleted:
        return QStringLiteral("step_completed");
    case EventKind::StepFailed:
        return QStringLiteral("step_failed");
    case EventKind::StepRefused:
        return QStringLiteral("step_refused");
    case EventKind::StepUndone:
        return QStringLiteral("step_undone");
    case EventKind::StepRedone:
        return QStringLiteral("step_redone");
    case EventKind::Paused:
        return QStringLiteral("paused");
    case EventKind::Resumed:
        return QStringLiteral("resumed");
    case EventKind::Note:
        return QStringLiteral("note");
    case EventKind::Unknown:
        return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

EventKind eventKindFromName(const QString &name)
{
    static const QVector<EventKind> kinds = {
        EventKind::SessionStarted, EventKind::SessionEnded, EventKind::StepStarted,
        EventKind::StepCompleted,  EventKind::StepFailed,   EventKind::StepRefused,
        EventKind::StepUndone,     EventKind::StepRedone,   EventKind::Paused,
        EventKind::Resumed,        EventKind::Note,
    };
    for (EventKind kind : kinds) {
        if (eventKindName(kind) == name) {
            return kind;
        }
    }
    return EventKind::Unknown;
}

QJsonObject summarizeForHistory(const QJsonObject &object)
{
    QJsonObject summarized;
    int kept = 0;
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        if (++kept > 64) {
            summarized.insert(QStringLiteral("..."), QStringLiteral("(%1 more keys)").arg(object.size() - 64));
            break;
        }
        summarized.insert(it.key().left(128), summarizeValue(it.key(), it.value(), 0));
    }
    return summarized;
}

QJsonObject Event::toJson() const
{
    QJsonObject object;
    object.insert(QStringLiteral("v"), kSchemaVersion);
    object.insert(QStringLiteral("seq"), static_cast<double>(seq));
    object.insert(QStringLiteral("session_id"), sessionId);
    object.insert(QStringLiteral("ts"), timestampUtc.toString(Qt::ISODateWithMs));
    object.insert(QStringLiteral("kind"),
                  kind == EventKind::Unknown && !kindRaw.isEmpty() ? kindRaw : eventKindName(kind));
    if (!tool.isEmpty()) {
        object.insert(QStringLiteral("tool"), tool);
    }
    if (!stepId.isEmpty()) {
        object.insert(QStringLiteral("step_id"), stepId);
    }
    if (!summary.isEmpty()) {
        object.insert(QStringLiteral("summary"), summary);
    }
    if (ok.has_value()) {
        object.insert(QStringLiteral("ok"), *ok);
    }
    if (revisionBefore.has_value()) {
        object.insert(QStringLiteral("revision_before"), static_cast<double>(*revisionBefore));
    }
    if (revisionAfter.has_value()) {
        object.insert(QStringLiteral("revision_after"), static_cast<double>(*revisionAfter));
    }
    if (durationMs.has_value()) {
        object.insert(QStringLiteral("duration_ms"), static_cast<double>(*durationMs));
    }
    if (!args.isEmpty()) {
        object.insert(QStringLiteral("args"), args);
    }
    if (!details.isEmpty()) {
        object.insert(QStringLiteral("details"), details);
    }
    return object;
}

std::optional<Event> Event::fromJson(const QJsonObject &object, QString *error)
{
    const QString kindName = object.value(QStringLiteral("kind")).toString();
    const QString ts = object.value(QStringLiteral("ts")).toString();
    if (kindName.isEmpty() || ts.isEmpty()) {
        if (error) {
            *error = QStringLiteral("missing kind or ts");
        }
        return std::nullopt;
    }
    Event event;
    const double seqValue = object.value(QStringLiteral("seq")).toDouble();
    event.seq = seqValue > 0.0 && seqValue <= 9007199254740991.0 ? static_cast<quint64>(seqValue) : 0;
    event.sessionId = object.value(QStringLiteral("session_id")).toString();
    event.timestampUtc = QDateTime::fromString(ts, Qt::ISODateWithMs);
    if (!event.timestampUtc.isValid()) {
        event.timestampUtc = QDateTime::fromString(ts, Qt::ISODate);
    }
    if (!event.timestampUtc.isValid()) {
        if (error) {
            *error = QStringLiteral("unparseable ts '%1'").arg(ts);
        }
        return std::nullopt;
    }
    event.timestampUtc = event.timestampUtc.toUTC();
    event.kind = eventKindFromName(kindName);
    if (event.kind == EventKind::Unknown) {
        event.kindRaw = kindName;
    }
    event.tool = object.value(QStringLiteral("tool")).toString();
    event.stepId = object.value(QStringLiteral("step_id")).toString();
    event.summary = object.value(QStringLiteral("summary")).toString();
    if (object.value(QStringLiteral("ok")).isBool()) {
        event.ok = object.value(QStringLiteral("ok")).toBool();
    }
    event.revisionBefore = optionalInt64(object, QStringLiteral("revision_before"));
    event.revisionAfter = optionalInt64(object, QStringLiteral("revision_after"));
    event.durationMs = optionalInt64(object, QStringLiteral("duration_ms"));
    event.args = object.value(QStringLiteral("args")).toObject();
    event.details = object.value(QStringLiteral("details")).toObject();
    return event;
}

LoadResult parseJsonLines(const QByteArray &content)
{
    LoadResult result;
    const QList<QByteArray> lines = content.split('\n');
    quint64 highestSeq = 0;
    for (int i = 0; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        if (line.isEmpty()) {
            continue;
        }
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(line, &parseError);
        if (!document.isObject()) {
            result.errors.append(QStringLiteral("line %1: not a JSON object (%2)")
                                     .arg(i + 1)
                                     .arg(parseError.errorString()));
            ++result.skippedLines;
            continue;
        }
        const QJsonObject object = document.object();
        const int version = object.value(QStringLiteral("v")).toInt(kSchemaVersion);
        if (version > kSchemaVersion) {
            result.warnings.append(QStringLiteral("line %1: schema v%2 is newer than supported v%3; "
                                                  "known fields imported, the rest ignored")
                                       .arg(i + 1)
                                       .arg(version)
                                       .arg(kSchemaVersion));
        }
        std::optional<Event> event;
        if (!object.contains(QStringLiteral("kind")) && object.contains(QStringLiteral("tool"))) {
            // Legacy auditLog line: {ts, tool, ok, permission_mode, args}.
            Event legacy;
            legacy.timestampUtc = QDateTime::fromString(object.value(QStringLiteral("ts")).toString(),
                                                        Qt::ISODateWithMs)
                                      .toUTC();
            legacy.tool = object.value(QStringLiteral("tool")).toString();
            legacy.ok = object.value(QStringLiteral("ok")).toBool(false);
            legacy.kind = *legacy.ok ? EventKind::StepCompleted : EventKind::StepFailed;
            legacy.args = object.value(QStringLiteral("args")).toObject();
            QJsonObject details;
            details.insert(QStringLiteral("legacy_audit_log"), true);
            if (object.contains(QStringLiteral("permission_mode"))) {
                details.insert(QStringLiteral("permission_mode"),
                               object.value(QStringLiteral("permission_mode")));
            }
            legacy.details = details;
            if (legacy.timestampUtc.isValid() && !legacy.tool.isEmpty()) {
                event = legacy;
            }
        } else {
            QString error;
            event = Event::fromJson(object, &error);
            if (!event.has_value()) {
                result.errors.append(QStringLiteral("line %1: %2").arg(i + 1).arg(error));
                ++result.skippedLines;
                continue;
            }
        }
        if (!event.has_value()) {
            result.errors.append(QStringLiteral("line %1: unrecognized record").arg(i + 1));
            ++result.skippedLines;
            continue;
        }
        if (event->seq != 0 && event->seq < highestSeq) {
            result.warnings.append(QStringLiteral("line %1: seq %2 goes backwards (already saw %3); "
                                                  "file order kept")
                                       .arg(i + 1)
                                       .arg(event->seq)
                                       .arg(highestSeq));
        }
        highestSeq = qMax(highestSeq, event->seq);
        result.events.append(*event);
    }
    return result;
}

LoadResult loadFile(const QString &path, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) {
            *error = QStringLiteral("cannot read history file '%1': %2").arg(path, file.errorString());
        }
        return {};
    }
    // A history file is local input, but an unbounded readAll() turns
    // a stray multi-GB path into an OOM. 64 MiB is far past any real
    // session history at ~200-char summaries.
    constexpr qint64 kMaxHistoryBytes = 64 * 1024 * 1024;
    if (file.size() > kMaxHistoryBytes) {
        if (error) {
            *error = QStringLiteral("history file '%1' is too large (%2 bytes, max %3)")
                         .arg(path)
                         .arg(file.size())
                         .arg(kMaxHistoryBytes);
        }
        return {};
    }
    return parseJsonLines(file.readAll());
}

QVector<Event> filterEvents(const QVector<Event> &events, const QString &sessionId,
                            const QVector<EventKind> &kinds)
{
    QVector<Event> filtered;
    for (const Event &event : events) {
        if (!sessionId.isEmpty() && event.sessionId != sessionId) {
            continue;
        }
        if (!kinds.isEmpty() && !kinds.contains(event.kind)) {
            continue;
        }
        filtered.append(event);
    }
    return filtered;
}

Stats computeStats(const QVector<Event> &events)
{
    Stats stats;
    stats.total = events.size();
    QSet<QString> sessions;
    QSet<QString> tools;
    QDateTime first;
    QDateTime last;
    for (const Event &event : events) {
        if (!event.sessionId.isEmpty()) {
            sessions.insert(event.sessionId);
        }
        if (!event.tool.isEmpty()) {
            tools.insert(event.tool);
        }
        switch (event.kind) {
        case EventKind::StepCompleted:
            ++stats.stepsCompleted;
            break;
        case EventKind::StepFailed:
            ++stats.stepsFailed;
            break;
        case EventKind::StepRefused:
            ++stats.stepsRefused;
            break;
        case EventKind::StepUndone:
            ++stats.stepsUndone;
            break;
        default:
            break;
        }
        if (event.timestampUtc.isValid()) {
            if (!first.isValid() || event.timestampUtc < first) {
                first = event.timestampUtc;
            }
            if (!last.isValid() || event.timestampUtc > last) {
                last = event.timestampUtc;
            }
        }
    }
    stats.sessions = sessions.size();
    stats.toolsUsed = QStringList(tools.constBegin(), tools.constEnd());
    stats.toolsUsed.sort();
    if (first.isValid() && last.isValid()) {
        stats.spanMs = first.msecsTo(last);
    }
    return stats;
}

// --- Log ------------------------------------------------------------------

Log::Log(QString sessionId, int maxInMemory)
    : m_sessionId(sessionId.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : sessionId)
    , m_maxInMemory(maxInMemory)
{
}

QString Log::sessionId() const
{
    QMutexLocker locker(&m_mutex);
    return m_sessionId;
}

QString Log::filePath() const
{
    QMutexLocker locker(&m_mutex);
    return m_filePath;
}

QString Log::lastError() const
{
    QMutexLocker locker(&m_mutex);
    return m_lastError;
}

bool Log::setFilePath(const QString &path, QString *error)
{
    QMutexLocker locker(&m_mutex);
    if (path.isEmpty()) {
        m_filePath.clear();
        return true;
    }
    const QFileInfo info(path);
    if (!info.absoluteDir().exists()) {
        const QString message = QStringLiteral("history directory '%1' does not exist; create it or "
                                               "choose another path")
                                    .arg(info.absolutePath());
        m_lastError = message;
        if (error) {
            *error = message;
        }
        return false;
    }
    if (info.exists() && !info.isFile()) {
        const QString message = QStringLiteral("history path '%1' exists and is not a file").arg(path);
        m_lastError = message;
        if (error) {
            *error = message;
        }
        return false;
    }
    // Resume seq after whatever a previous session already wrote, so
    // seq stays monotonic across restarts appending to the same file.
    if (info.exists()) {
        QString loadError;
        const LoadResult existing = loadFile(path, &loadError);
        if (!loadError.isEmpty()) {
            m_lastError = loadError;
            if (error) {
                *error = loadError;
            }
            return false;
        }
        for (const Event &event : existing.events) {
            m_nextSeq = qMax(m_nextSeq, event.seq + 1);
        }
    }
    // Probe writability now so the failure surfaces at setup, not on
    // the first recorded step mid-session.
    QFile probe(path);
    if (probe.open(QIODevice::Append)) {
        // The history carries tool arguments and paths: owner-only,
        // like the discovery file, never umask-default world-readable.
        probe.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        probe.close();
    }
    if (!probe.open(QIODevice::Append)) {
        const QString message =
            QStringLiteral("cannot append to history file '%1': %2").arg(path, probe.errorString());
        m_lastError = message;
        if (error) {
            *error = message;
        }
        return false;
    }
    m_filePath = path;
    m_lastError.clear();
    return true;
}

Event Log::record(Event event, bool *fileOk)
{
    QMutexLocker locker(&m_mutex);
    if (event.sessionId.isEmpty()) {
        event.sessionId = m_sessionId;
    }
    if (!event.timestampUtc.isValid()) {
        event.timestampUtc = QDateTime::currentDateTimeUtc();
    }
    event.seq = m_nextSeq++;
    event.args = summarizeForHistory(event.args);
    event.details = summarizeForHistory(event.details);
    // Free-text fields were persisted/exported verbatim; scrub and cap
    // them like argument strings.
    event.summary = scrubSecretShapes(event.summary).left(500);
    event.tool = scrubSecretShapes(event.tool).left(200);
    event.stepId = scrubSecretShapes(event.stepId).left(200);
    event.sessionId = scrubSecretShapes(event.sessionId).left(200);

    bool written = true;
    if (!m_filePath.isEmpty()) {
        QFile file(m_filePath);
        if (file.open(QIODevice::Append)) {
            const QByteArray line = QJsonDocument(event.toJson()).toJson(QJsonDocument::Compact);
            written = file.write(line) == line.size() && file.write("\n") == 1 && file.flush();
            if (!written) {
                m_lastError = QStringLiteral("cannot append to history file '%1': %2")
                                  .arg(m_filePath, file.errorString());
            }
        } else {
            written = false;
            m_lastError = QStringLiteral("cannot append to history file '%1': %2")
                              .arg(m_filePath, file.errorString());
        }
    }
    if (fileOk) {
        *fileOk = written;
    }

    m_events.append(event);
    if (m_maxInMemory > 0) {
        while (m_events.size() > m_maxInMemory) {
            m_events.removeFirst();
            ++m_dropped;
        }
    }
    return event;
}

Event Log::beginSession(const QString &summary, const QJsonObject &details)
{
    Event event;
    event.kind = EventKind::SessionStarted;
    event.summary = summary;
    event.details = details;
    return record(event);
}

Event Log::endSession(const QString &summary, const QJsonObject &details)
{
    Event event;
    event.kind = EventKind::SessionEnded;
    event.summary = summary;
    event.details = details;
    return record(event);
}

Event Log::stepStarted(const QString &tool, const QString &stepId, const QString &summary,
                       const QJsonObject &args, std::optional<qint64> revisionBefore)
{
    Event event;
    event.kind = EventKind::StepStarted;
    event.tool = tool;
    event.stepId = stepId;
    event.summary = summary;
    event.args = args;
    event.revisionBefore = revisionBefore;
    return record(event);
}

Event Log::stepFinished(const QString &tool, const QString &stepId, bool ok, const QString &summary,
                        std::optional<qint64> revisionAfter, std::optional<qint64> durationMs,
                        const QJsonObject &details)
{
    Event event;
    event.kind = ok ? EventKind::StepCompleted : EventKind::StepFailed;
    event.tool = tool;
    event.stepId = stepId;
    event.summary = summary;
    event.ok = ok;
    event.revisionAfter = revisionAfter;
    event.durationMs = durationMs;
    event.details = details;
    return record(event);
}

Event Log::stepRefused(const QString &tool, const QString &stepId, const QString &summary,
                       const QJsonObject &details)
{
    Event event;
    event.kind = EventKind::StepRefused;
    event.tool = tool;
    event.stepId = stepId;
    event.summary = summary;
    event.ok = false;
    event.details = details;
    return record(event);
}

Event Log::paused(const QString &summary)
{
    Event event;
    event.kind = EventKind::Paused;
    event.summary = summary;
    return record(event);
}

Event Log::resumed(const QString &summary)
{
    Event event;
    event.kind = EventKind::Resumed;
    event.summary = summary;
    return record(event);
}

Event Log::note(const QString &summary, const QJsonObject &details)
{
    Event event;
    event.kind = EventKind::Note;
    event.summary = summary;
    event.details = details;
    return record(event);
}

QVector<Event> Log::events() const
{
    QMutexLocker locker(&m_mutex);
    return m_events;
}

int Log::droppedInMemory() const
{
    QMutexLocker locker(&m_mutex);
    return m_dropped;
}

// --- Replay ---------------------------------------------------------------

QVector<ReplayStep> buildReplayPlan(const QVector<Event> &events, const ReplayOptions &options)
{
    const double speed = std::isfinite(options.speed) ? qBound(0.1, options.speed, 100.0) : 1.0;
    QVector<ReplayStep> plan;
    QDateTime previousTs;
    qint64 offset = 0;
    for (const Event &event : events) {
        const bool isMarker = event.kind == EventKind::SessionStarted
            || event.kind == EventKind::SessionEnded;
        if (isMarker && !options.includeSessionMarkers) {
            continue;
        }
        if (!options.includeFailed
            && (event.kind == EventKind::StepFailed || event.kind == EventKind::StepRefused)) {
            continue;
        }
        if (!options.includeNotes && event.kind == EventKind::Note) {
            continue;
        }
        qint64 delay = 0;
        if (!plan.isEmpty() && !options.instant) {
            qint64 recordedGap = options.defaultGapMs;
            if (previousTs.isValid() && event.timestampUtc.isValid()) {
                const qint64 gap = previousTs.msecsTo(event.timestampUtc);
                if (gap > 0) {
                    recordedGap = gap;
                }
            }
            delay = qBound(options.minGapMs, static_cast<qint64>(recordedGap / speed), options.maxGapMs);
        }
        offset += delay;
        ReplayStep step;
        step.event = event;
        step.delayBeforeMs = delay;
        step.offsetMs = offset;
        plan.append(step);
        if (event.timestampUtc.isValid()) {
            previousTs = event.timestampUtc;
        }
    }
    return plan;
}

Replayer::Replayer()
{
    m_timer.setSingleShot(true);
    QObject::connect(&m_timer, &QTimer::timeout, &m_timer, [this]() { emitCurrent(); });
}

Replayer::~Replayer()
{
    m_timer.stop();
}

void Replayer::start(QVector<ReplayStep> plan, StepCallback onStep, FinishedCallback onFinished)
{
    m_timer.stop();
    m_plan = std::move(plan);
    m_onStep = std::move(onStep);
    m_onFinished = std::move(onFinished);
    m_index = 0;
    m_paused = false;
    m_playing = !m_plan.isEmpty();
    if (m_plan.isEmpty()) {
        if (m_onFinished) {
            m_onFinished(true);
        }
        return;
    }
    scheduleNext();
}

void Replayer::scheduleNext()
{
    if (!m_playing || m_paused || m_index >= m_plan.size()) {
        return;
    }
    const qint64 delay = m_plan.at(m_index).delayBeforeMs;
    m_timer.start(static_cast<int>(qBound<qint64>(qint64(0), delay, qint64(24) * 60 * 60 * 1000)));
}

void Replayer::emitCurrent()
{
    if (m_index >= m_plan.size()) {
        m_playing = false;
        if (m_onFinished) {
            m_onFinished(true);
        }
        return;
    }
    const ReplayStep step = m_plan.at(m_index);
    const int index = m_index;
    ++m_index;
    if (m_onStep) {
        m_onStep(step, index, m_plan.size());
    }
    // The callback may have paused/stopped us reentrantly.
    if (!m_playing || m_paused) {
        return;
    }
    if (m_index >= m_plan.size()) {
        m_playing = false;
        if (m_onFinished) {
            m_onFinished(true);
        }
        return;
    }
    scheduleNext();
}

void Replayer::pause()
{
    if (!m_playing || m_paused) {
        return;
    }
    m_timer.stop();
    m_paused = true;
    // Remaining delay of the pending step is not preserved: resume
    // re-waits the step's full delayBeforeMs. At replay pacing
    // (<= maxGapMs) that is imperceptible and keeps pause trivially
    // correct.
}

void Replayer::resume()
{
    if (!m_playing || !m_paused) {
        return;
    }
    m_paused = false;
    if (m_index >= m_plan.size()) {
        m_playing = false;
        if (m_onFinished) {
            m_onFinished(true);
        }
        return;
    }
    scheduleNext();
}

void Replayer::stop()
{
    const bool wasActive = m_playing;
    m_timer.stop();
    m_playing = false;
    m_paused = false;
    if (wasActive && m_onFinished) {
        m_onFinished(false);
    }
}

bool Replayer::stepOnce()
{
    if (m_index >= m_plan.size() || (m_playing && !m_paused)) {
        return false;
    }
    const ReplayStep step = m_plan.at(m_index);
    const int index = m_index;
    ++m_index;
    m_playing = true;
    m_paused = true; // stepping does not start the timer
    if (m_onStep) {
        m_onStep(step, index, m_plan.size());
    }
    // Callback may have stopped (m_playing false, already reported)
    // or resumed (timer now owns the remaining steps).
    if (m_index >= m_plan.size() && m_playing) {
        m_timer.stop();
        m_playing = false;
        m_paused = false;
        if (m_onFinished) {
            m_onFinished(true);
        }
    }
    return true;
}

// --- Export ---------------------------------------------------------------

QString exportFormatName(ExportFormat format)
{
    switch (format) {
    case ExportFormat::Json:
        return QStringLiteral("json");
    case ExportFormat::JsonLines:
        return QStringLiteral("jsonl");
    case ExportFormat::Markdown:
        return QStringLiteral("markdown");
    case ExportFormat::Csv:
        return QStringLiteral("csv");
    }
    return QStringLiteral("json");
}

std::optional<ExportFormat> exportFormatFromName(const QString &name)
{
    const QString lower = name.trimmed().toLower();
    if (lower == QStringLiteral("json")) {
        return ExportFormat::Json;
    }
    if (lower == QStringLiteral("jsonl") || lower == QStringLiteral("ndjson")) {
        return ExportFormat::JsonLines;
    }
    if (lower == QStringLiteral("markdown") || lower == QStringLiteral("md")) {
        return ExportFormat::Markdown;
    }
    if (lower == QStringLiteral("csv")) {
        return ExportFormat::Csv;
    }
    return std::nullopt;
}

QString exportFileExtension(ExportFormat format)
{
    switch (format) {
    case ExportFormat::Json:
        return QStringLiteral("json");
    case ExportFormat::JsonLines:
        return QStringLiteral("jsonl");
    case ExportFormat::Markdown:
        return QStringLiteral("md");
    case ExportFormat::Csv:
        return QStringLiteral("csv");
    }
    return QStringLiteral("json");
}

namespace
{

Event exportSafe(Event event)
{
    event.args = summarizeForHistory(event.args);
    event.details = summarizeForHistory(event.details);
    event.summary = scrubSecretShapes(event.summary).left(500);
    event.tool = scrubSecretShapes(event.tool).left(200);
    event.stepId = scrubSecretShapes(event.stepId).left(200);
    event.sessionId = scrubSecretShapes(event.sessionId).left(200);
    return event;
}

QByteArray exportJson(const QVector<Event> &events)
{
    const Stats stats = computeStats(events);
    QJsonObject statsObject;
    statsObject.insert(QStringLiteral("total"), stats.total);
    statsObject.insert(QStringLiteral("sessions"), stats.sessions);
    statsObject.insert(QStringLiteral("steps_completed"), stats.stepsCompleted);
    statsObject.insert(QStringLiteral("steps_failed"), stats.stepsFailed);
    statsObject.insert(QStringLiteral("steps_refused"), stats.stepsRefused);
    statsObject.insert(QStringLiteral("steps_undone"), stats.stepsUndone);
    statsObject.insert(QStringLiteral("span_ms"), static_cast<double>(stats.spanMs));
    statsObject.insert(QStringLiteral("tools_used"), QJsonArray::fromStringList(stats.toolsUsed));

    QJsonArray array;
    for (const Event &event : events) {
        array.append(exportSafe(event).toJson());
    }
    QJsonObject root;
    root.insert(QStringLiteral("schema"), QStringLiteral("mcplive-agentic-audit"));
    root.insert(QStringLiteral("v"), kSchemaVersion);
    root.insert(QStringLiteral("exported_at"),
                QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    root.insert(QStringLiteral("stats"), statsObject);
    root.insert(QStringLiteral("events"), array);
    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

QByteArray exportJsonLines(const QVector<Event> &events)
{
    QByteArray out;
    for (const Event &event : events) {
        out += QJsonDocument(exportSafe(event).toJson()).toJson(QJsonDocument::Compact);
        out += '\n';
    }
    return out;
}

QByteArray exportMarkdown(const QVector<Event> &events)
{
    const Stats stats = computeStats(events);
    QString out;
    out += QStringLiteral("# Agentic session history\n\n");
    out += QStringLiteral("- Exported: %1\n")
               .arg(QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    out += QStringLiteral("- Events: %1 in %2 session(s), spanning %3 ms\n")
               .arg(stats.total)
               .arg(stats.sessions)
               .arg(stats.spanMs);
    out += QStringLiteral("- Steps: %1 completed, %2 failed, %3 refused, %4 undone\n")
               .arg(stats.stepsCompleted)
               .arg(stats.stepsFailed)
               .arg(stats.stepsRefused)
               .arg(stats.stepsUndone);
    if (!stats.toolsUsed.isEmpty()) {
        out += QStringLiteral("- Tools: %1\n").arg(stats.toolsUsed.join(QStringLiteral(", ")));
    }
    out += QStringLiteral("\nArguments are summarized and credential-looking values redacted, "
                          "exactly as recorded. Replay of this history is visual only; "
                          "it never re-executes tools.\n\n");
    out += QStringLiteral("| seq | time (UTC) | kind | tool | ok | revision | summary |\n");
    out += QStringLiteral("| --- | --- | --- | --- | --- | --- | --- |\n");
    for (const Event &event : events) {
        QString revision;
        if (event.revisionBefore.has_value() || event.revisionAfter.has_value()) {
            revision = QStringLiteral("%1 -> %2")
                           .arg(event.revisionBefore.has_value() ? QString::number(*event.revisionBefore)
                                                                  : QStringLiteral("?"))
                           .arg(event.revisionAfter.has_value() ? QString::number(*event.revisionAfter)
                                                                 : QStringLiteral("?"));
        }
        out += QStringLiteral("| %1 | %2 | %3 | %4 | %5 | %6 | %7 |\n")
                   .arg(event.seq)
                   .arg(event.timestampUtc.toString(Qt::ISODateWithMs))
                   .arg(markdownCell(event.kind == EventKind::Unknown && !event.kindRaw.isEmpty()
                                         ? event.kindRaw
                                         : eventKindName(event.kind)))
                   .arg(markdownCell(event.tool))
                   .arg(event.ok.has_value() ? (*event.ok ? QStringLiteral("yes") : QStringLiteral("no"))
                                              : QString())
                   .arg(revision)
                   .arg(markdownCell(event.summary));
    }
    return out.toUtf8();
}

QByteArray exportCsv(const QVector<Event> &events)
{
    QString out = QStringLiteral(
        "seq,session_id,ts,kind,tool,step_id,ok,revision_before,revision_after,duration_ms,summary\n");
    for (const Event &event : events) {
        const QStringList fields = {
            QString::number(event.seq),
            event.sessionId,
            event.timestampUtc.toString(Qt::ISODateWithMs),
            event.kind == EventKind::Unknown && !event.kindRaw.isEmpty() ? event.kindRaw
                                                                          : eventKindName(event.kind),
            event.tool,
            event.stepId,
            event.ok.has_value() ? (*event.ok ? QStringLiteral("true") : QStringLiteral("false"))
                                 : QString(),
            event.revisionBefore.has_value() ? QString::number(*event.revisionBefore) : QString(),
            event.revisionAfter.has_value() ? QString::number(*event.revisionAfter) : QString(),
            event.durationMs.has_value() ? QString::number(*event.durationMs) : QString(),
            event.summary,
        };
        QStringList escaped;
        for (const QString &field : fields) {
            escaped.append(csvField(field));
        }
        out += escaped.join(QLatin1Char(',')) + QLatin1Char('\n');
    }
    return out.toUtf8();
}

} // namespace

QByteArray exportEvents(const QVector<Event> &events, ExportFormat format)
{
    switch (format) {
    case ExportFormat::Json:
        return exportJson(events);
    case ExportFormat::JsonLines:
        return exportJsonLines(events);
    case ExportFormat::Markdown:
        return exportMarkdown(events);
    case ExportFormat::Csv:
        return exportCsv(events);
    }
    return exportJson(events);
}

bool writeExport(const QVector<Event> &events, ExportFormat format, const QString &path, QString *error)
{
    const QFileInfo info(path);
    if (!info.absoluteDir().exists()) {
        if (error) {
            *error = QStringLiteral("export directory '%1' does not exist").arg(info.absolutePath());
        }
        return false;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error) {
            *error = QStringLiteral("cannot write export '%1': %2").arg(path, file.errorString());
        }
        return false;
    }
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    const QByteArray content = exportEvents(events, format);
    if (file.write(content) != content.size() || !file.commit()) {
        if (error) {
            *error = QStringLiteral("cannot write export '%1': %2").arg(path, file.errorString());
        }
        return false;
    }
    return true;
}

} // namespace AgenticAudit
} // namespace Mcp
