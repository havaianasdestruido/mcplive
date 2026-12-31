/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/agenticconflict.h"

#include "mcp/ids.h"

#include <QDateTime>
#include <QDebug>
#include <QHash>
#include <QJsonArray>
#include <QJsonValue>
#include <QPair>
#include <QSet>

#include <cmath>
#include <utility>

namespace Mcp
{
namespace AgenticConflict
{

namespace {

constexpr int kMaxJournalEvents = 512;
constexpr int kMaxWarnings = 32;
constexpr int kMaxActors = 64;
constexpr int kMaxInterveningInJson = 10;
// JSON numbers are doubles; revisions above 2^53 cannot round-trip.
constexpr double kMaxExactRevision = 9007199254740991.0;

struct State {
    QVector<RevisionEvent> journal; // oldest first, one entry per revision
    QHash<QString, quint64> actorSeen;
    QVector<QJsonObject> warnings;
    QVector<QPair<Author, QString>> authorStack;
    Author defaultAuthor = Author::Unknown;
    Policy policy = Policy::RequireWhenHumanActive;
    bool humanPresent = false;
    qint64 humanRecentWindowMs = 30000;
    WarningHandler warningHandler;
};

State &state()
{
    static State s;
    return s;
}

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString verdictName(Verdict verdict)
{
    switch (verdict) {
    case Verdict::Clear:
        return QStringLiteral("clear");
    case Verdict::ClearWithWarning:
        return QStringLiteral("clear_with_warning");
    case Verdict::Conflict:
        return QStringLiteral("conflict");
    case Verdict::MissingExpectedRevision:
        return QStringLiteral("missing_expected_revision");
    case Verdict::InvalidExpectedRevision:
        return QStringLiteral("invalid_expected_revision");
    }
    return QStringLiteral("clear");
}

QString conflictKind(const Assessment &a)
{
    if (a.verdict == Verdict::MissingExpectedRevision) {
        return QStringLiteral("missing");
    }
    if (a.verdict == Verdict::InvalidExpectedRevision) {
        return QStringLiteral("invalid");
    }
    if (a.humanIntervened) {
        return QStringLiteral("human");
    }
    if (a.otherAgentIntervened) {
        return QStringLiteral("agent");
    }
    return QStringLiteral("unknown");
}

QString interveningSummary(const Assessment &a)
{
    QStringList parts;
    for (const RevisionEvent &event : a.intervening) {
        QString part = QStringLiteral("r%1 by %2").arg(event.revision).arg(authorName(event.author));
        if (!event.actorId.isEmpty()) {
            part += QStringLiteral(" (%1)").arg(event.actorId);
        }
        if (!event.label.isEmpty()) {
            part += QStringLiteral(": %1").arg(event.label);
        }
        parts.append(part);
    }
    if (a.interveningTotal > a.intervening.size()) {
        parts.append(QStringLiteral("... and %1 more").arg(a.interveningTotal - a.intervening.size()));
    }
    if (a.unknownIntervened) {
        parts.append(QStringLiteral("plus unattributed change(s)"));
    }
    return parts.join(QStringLiteral("; "));
}

const QString &retryAdvice()
{
    static const QString advice = QStringLiteral("Nothing was mutated and nothing was overwritten. Re-read the timeline/project, show the human what changed, "
                                                 "re-plan against the current state, and only then retry with expected_revision set to the current revision. "
                                                 "Do not omit expected_revision or retry blindly to get past this gate: that would overwrite the intervening edit.");
    return advice;
}

} // namespace

QString authorName(Author author)
{
    switch (author) {
    case Author::Human:
        return QStringLiteral("human");
    case Author::Agent:
        return QStringLiteral("agent");
    case Author::System:
        return QStringLiteral("system");
    case Author::Unknown:
        return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

Author authorFromName(const QString &name)
{
    if (name == QLatin1String("human")) {
        return Author::Human;
    }
    if (name == QLatin1String("agent")) {
        return Author::Agent;
    }
    if (name == QLatin1String("system")) {
        return Author::System;
    }
    return Author::Unknown;
}

QString policyName(Policy policy)
{
    switch (policy) {
    case Policy::LegacyOptional:
        return QStringLiteral("legacy-optional");
    case Policy::RequireWhenHumanActive:
        return QStringLiteral("require-when-human-active");
    case Policy::AlwaysRequire:
        return QStringLiteral("always-require");
    }
    return QStringLiteral("require-when-human-active");
}

std::optional<Policy> policyFromName(const QString &name)
{
    if (name == QLatin1String("legacy-optional")) {
        return Policy::LegacyOptional;
    }
    if (name == QLatin1String("require-when-human-active")) {
        return Policy::RequireWhenHumanActive;
    }
    if (name == QLatin1String("always-require")) {
        return Policy::AlwaysRequire;
    }
    return std::nullopt;
}

void setPolicy(Policy policy)
{
    state().policy = policy;
}

Policy policy()
{
    return state().policy;
}

QJsonObject RevisionEvent::toJson() const
{
    QJsonObject out;
    out.insert(QStringLiteral("revision"), static_cast<double>(revision));
    out.insert(QStringLiteral("author"), authorName(author));
    if (!actorId.isEmpty()) {
        out.insert(QStringLiteral("actor_id"), actorId);
    }
    if (!label.isEmpty()) {
        out.insert(QStringLiteral("label"), label);
    }
    if (!scopes.isEmpty()) {
        QJsonArray array;
        for (const QString &scope : scopes) {
            array.append(scope);
        }
        out.insert(QStringLiteral("scopes"), array);
    }
    out.insert(QStringLiteral("at_ms"), static_cast<double>(atMs));
    return out;
}

void recordRevisionAt(quint64 revision, Author author, const QString &actorId, const QString &label, const QStringList &scopes, qint64 atMs)
{
    State &s = state();
    for (RevisionEvent &event : s.journal) {
        if (event.revision != revision) {
            continue;
        }
        // Same bump reported twice (one macro, several indexChanged):
        // merge, upgrade Unknown, never downgrade a human edit.
        if (event.author == Author::Unknown || author == Author::Human) {
            event.author = author;
        }
        if (event.actorId.isEmpty()) {
            event.actorId = actorId;
        }
        if (event.label.isEmpty()) {
            event.label = label;
        }
        for (const QString &scope : scopes) {
            if (!event.scopes.contains(scope)) {
                event.scopes.append(scope);
            }
        }
        event.atMs = qMax(event.atMs, atMs);
        return;
    }
    RevisionEvent event;
    event.revision = revision;
    event.author = author;
    event.actorId = actorId;
    event.label = label;
    event.scopes = scopes;
    event.atMs = atMs;
    s.journal.append(event);
    while (s.journal.size() > kMaxJournalEvents) {
        s.journal.removeFirst(); // fallen-out revisions read as unknown
    }
}

void recordRevision(Author author, const QString &actorId, const QString &label, const QStringList &scopes)
{
    recordRevisionAt(currentRevision(), author, actorId, label, scopes, nowMs());
}

void noteHumanEdit(const QString &label, const QStringList &scopes)
{
    recordRevision(Author::Human, QString(), label, scopes);
}

void noteAgentEdit(const QString &actorId, const QString &label, const QStringList &scopes)
{
    recordRevision(Author::Agent, actorId, label, scopes);
    if (!actorId.isEmpty()) {
        noteActorSeen(actorId, currentRevision());
    }
}

void noteDocumentSwitch()
{
    State &s = state();
    s.journal.clear();
    s.actorSeen.clear();
    recordRevision(Author::System, QString(), QStringLiteral("document_switch"));
}

ScopedAuthor::ScopedAuthor(Author author, QString actorId)
{
    state().authorStack.append({author, actorId});
}

ScopedAuthor::~ScopedAuthor()
{
    State &s = state();
    if (!s.authorStack.isEmpty()) {
        s.authorStack.removeLast();
    }
}

void setDefaultAuthor(Author author)
{
    state().defaultAuthor = author;
}

Author currentAuthor()
{
    const State &s = state();
    return s.authorStack.isEmpty() ? s.defaultAuthor : s.authorStack.last().first;
}

QString currentActorId()
{
    const State &s = state();
    return s.authorStack.isEmpty() ? QString() : s.authorStack.last().second;
}

void setHumanPresent(bool present)
{
    state().humanPresent = present;
}

bool humanPresent()
{
    return state().humanPresent;
}

void setHumanRecentWindowMs(qint64 ms)
{
    state().humanRecentWindowMs = qMax<qint64>(0, ms);
}

qint64 humanRecentWindowMs()
{
    return state().humanRecentWindowMs;
}

bool humanRecentlyActive(qint64 atMs)
{
    const qint64 now = atMs >= 0 ? atMs : nowMs();
    const State &s = state();
    for (auto it = s.journal.crbegin(); it != s.journal.crend(); ++it) {
        if (it->author == Author::Human) {
            return now >= it->atMs && now - it->atMs <= s.humanRecentWindowMs;
        }
    }
    return false;
}

void noteActorSeen(const QString &actorId, quint64 revision)
{
    if (actorId.isEmpty()) {
        return;
    }
    State &s = state();
    if (!s.actorSeen.contains(actorId) && s.actorSeen.size() >= kMaxActors) {
        s.actorSeen.erase(s.actorSeen.begin());
    }
    // Baselines only move forward; a late note for an old read must
    // not resurrect a stale baseline as if it were fresh.
    s.actorSeen[actorId] = qMax(s.actorSeen.value(actorId, 0), revision);
}

std::optional<quint64> actorLastSeen(const QString &actorId)
{
    const State &s = state();
    const auto it = s.actorSeen.constFind(actorId);
    if (actorId.isEmpty() || it == s.actorSeen.constEnd()) {
        return std::nullopt;
    }
    return it.value();
}

ExpectedRevision parseExpectedRevision(const QJsonObject &args)
{
    ExpectedRevision out;
    if (!args.contains(QStringLiteral("expected_revision"))) {
        return out;
    }
    out.present = true;
    const QJsonValue value = args.value(QStringLiteral("expected_revision"));
    if (!value.isDouble()) {
        out.valid = false;
        return out;
    }
    const double number = value.toDouble();
    if (!std::isfinite(number) || number < 0 || number > kMaxExactRevision || std::floor(number) != number) {
        out.valid = false;
        return out;
    }
    out.value = static_cast<quint64>(number);
    return out;
}

bool scopesOverlap(const QStringList &a, const QStringList &b)
{
    if (a.isEmpty() || b.isEmpty()) {
        return true; // unknown scope overlaps everything: fail closed
    }
    for (const QString &left : a) {
        for (const QString &right : b) {
            if (left == QLatin1String("*") || right == QLatin1String("*") || left == right || left.startsWith(right + QLatin1Char('/'))
                || right.startsWith(left + QLatin1Char('/'))) {
                return true;
            }
        }
    }
    return false;
}

Assessment assess(const CheckRequest &request)
{
    Assessment out;
    out.currentRevision = currentRevision();
    out.actorLastSeenRevision = actorLastSeen(request.actorId);
    if (request.expected.present && request.expected.valid) {
        out.expectedRevision = request.expected.value;
    }

    if (request.expected.present && !request.expected.valid) {
        out.verdict = Verdict::InvalidExpectedRevision;
        out.mayProceed = false;
        out.code = QStringLiteral("invalid_expected_revision");
        out.message = QStringLiteral("invalid_expected_revision: expected_revision must be a non-negative integer revision previously returned by a tool "
                                     "(current revision is %1). Nothing was mutated. Fix the value or re-read state and echo the revision you actually saw.")
                          .arg(out.currentRevision);
        return out;
    }
    if (out.expectedRevision && *out.expectedRevision > out.currentRevision) {
        out.verdict = Verdict::InvalidExpectedRevision;
        out.mayProceed = false;
        out.code = QStringLiteral("expected_revision_in_future");
        out.message = QStringLiteral("expected_revision_in_future: expected revision %1 is ahead of the current revision %2, so it cannot describe this "
                                     "document (document switch or stale session?). %3")
                          .arg(*out.expectedRevision)
                          .arg(out.currentRevision)
                          .arg(retryAdvice());
        return out;
    }

    const bool absent = !request.expected.present;
    if (absent && policy() == Policy::AlwaysRequire) {
        out.verdict = Verdict::MissingExpectedRevision;
        out.mayProceed = false;
        out.code = QStringLiteral("missing_expected_revision");
        out.message = QStringLiteral("missing_expected_revision: this session requires expected_revision on every write (current revision is %1). "
                                     "Re-read state, then retry echoing the revision you read. Nothing was mutated.")
                          .arg(out.currentRevision);
        return out;
    }

    const std::optional<quint64> baseline = out.expectedRevision ? out.expectedRevision : out.actorLastSeenRevision;
    if (baseline && *baseline > out.currentRevision) {
        // Actor baseline from another document/session (revision
        // counter moved backwards): invalid, and the stale-baseline
        // arithmetic below must never underflow on it.
        out.verdict = Verdict::InvalidExpectedRevision;
        out.mayProceed = false;
        out.code = QStringLiteral("baseline_in_future");
        out.message = QStringLiteral("baseline_in_future: this actor's last-seen revision %1 is ahead of the current revision %2, "
                                     "so it cannot describe this document (document switch or stale session?). %3")
                          .arg(*baseline)
                          .arg(out.currentRevision)
                          .arg(retryAdvice());
        return out;
    }
    if (!baseline) {
        const bool humanActive = humanPresent() || humanRecentlyActive(request.nowMs);
        if (policy() == Policy::RequireWhenHumanActive && humanActive) {
            out.verdict = Verdict::MissingExpectedRevision;
            out.mayProceed = false;
            out.code = QStringLiteral("missing_expected_revision");
            out.humanIntervened = humanRecentlyActive(request.nowMs);
            out.message = QStringLiteral("missing_expected_revision: a human is editing in this window and this write carries no expected_revision, so "
                                         "there is no proof it is based on the current state (revision %1). Writing anyway could overwrite the human's "
                                         "edit. Re-read state and retry with expected_revision %1. Nothing was mutated.")
                              .arg(out.currentRevision);
            return out;
        }
        out.verdict = Verdict::ClearWithWarning;
        out.code = QStringLiteral("unprotected_write");
        out.message = QStringLiteral("unprotected_write: no expected_revision and no known baseline for this actor, so this write cannot be checked "
                                     "against intervening edits. It was allowed only because no human is active; echo expected_revision (current %1) "
                                     "on the next write.")
                          .arg(out.currentRevision);
        return out;
    }

    if (*baseline == out.currentRevision) {
        if (absent) {
            out.verdict = Verdict::ClearWithWarning;
            out.code = QStringLiteral("unprotected_write");
            out.message = QStringLiteral("unprotected_write: expected_revision was omitted; allowed because this actor last saw the current revision %1. "
                                         "Echo expected_revision explicitly so the check does not depend on server-side baselines.")
                              .arg(out.currentRevision);
        }
        return out;
    }

    // Baseline is stale: classify everything that intervened. A
    // revision with no journal entry is unknown, never assumed safe.
    QSet<quint64> recorded;
    bool blockingSystem = false;
    bool onlySelfOrSystem = true;
    for (const RevisionEvent &event : state().journal) {
        if (event.revision <= *baseline || event.revision > out.currentRevision) {
            continue;
        }
        recorded.insert(event.revision);
        ++out.interveningTotal;
        if (out.intervening.size() < kMaxInterveningInJson) {
            out.intervening.append(event);
        }
        switch (event.author) {
        case Author::Human:
            out.humanIntervened = true;
            onlySelfOrSystem = false;
            break;
        case Author::Agent:
            if (request.actorId.isEmpty() || event.actorId != request.actorId) {
                out.otherAgentIntervened = true;
                onlySelfOrSystem = false;
            }
            break;
        case Author::System:
            if (event.label == QLatin1String("document_switch")) {
                blockingSystem = true;
                onlySelfOrSystem = false;
            }
            break;
        case Author::Unknown:
            out.unknownIntervened = true;
            onlySelfOrSystem = false;
            break;
        }
        if (scopesOverlap(event.scopes, request.scopes)) {
            out.scopeOverlap = true;
        }
    }
    if (static_cast<quint64>(recorded.size()) < out.currentRevision - *baseline) {
        out.unknownIntervened = true;
        onlySelfOrSystem = false;
    }

    if (onlySelfOrSystem) {
        out.verdict = Verdict::ClearWithWarning;
        out.code = QStringLiteral("revision_advanced_by_self");
        out.message = QStringLiteral("revision_advanced_by_self: the document moved from revision %1 to %2, but every intervening change is provably "
                                     "this actor's own or a system bookkeeping bump (%3), so no human edit can be overwritten. Proceeding; echo "
                                     "expected_revision %2 next time.")
                          .arg(*baseline)
                          .arg(out.currentRevision)
                          .arg(interveningSummary(out));
        return out;
    }

    if (request.allowDisjointScopes && !out.unknownIntervened && !blockingSystem && !request.scopes.isEmpty() && !out.scopeOverlap) {
        bool allScopesKnown = true;
        for (const RevisionEvent &event : state().journal) {
            if (event.revision > *baseline && event.revision <= out.currentRevision && event.scopes.isEmpty()) {
                allScopesKnown = false;
            }
        }
        if (allScopesKnown) {
            out.verdict = Verdict::ClearWithWarning;
            out.code = QStringLiteral("disjoint_scopes");
            out.message = QStringLiteral("disjoint_scopes: the document moved from revision %1 to %2 (%3), but every intervening change has a known "
                                         "scope disjoint from this write. Proceeding with this warning; re-read before the next write.")
                              .arg(*baseline)
                              .arg(out.currentRevision)
                              .arg(interveningSummary(out));
            return out;
        }
    }

    out.verdict = Verdict::Conflict;
    out.mayProceed = false;
    out.code = QStringLiteral("revision_conflict");
    const QString who = out.humanIntervened ? QStringLiteral("the human edited the project")
        : out.otherAgentIntervened           ? QStringLiteral("another agent edited the project")
                                             : QStringLiteral("the project changed in a way that cannot be attributed");
    out.message = QStringLiteral("revision_conflict: %1 since this write's baseline (expected revision %2, current revision is %3; intervening: %4). %5")
                      .arg(who)
                      .arg(*baseline)
                      .arg(out.currentRevision)
                      .arg(interveningSummary(out))
                      .arg(retryAdvice());
    return out;
}

Assessment assessArgs(const QString &toolName, const QJsonObject &args, const QString &actorId, const QStringList &scopes)
{
    CheckRequest request;
    request.toolName = toolName;
    request.actorId = actorId;
    request.scopes = scopes;
    request.expected = parseExpectedRevision(args);
    return assess(request);
}

Step beginStep(const QString &toolName, const QString &actorId, const QStringList &scopes)
{
    Step step;
    step.toolName = toolName;
    step.actorId = actorId;
    step.scopes = scopes;
    step.baseRevision = currentRevision();
    noteActorSeen(actorId, step.baseRevision);
    return step;
}

Assessment recheckStep(const Step &step)
{
    CheckRequest request;
    request.toolName = step.toolName;
    request.actorId = step.actorId;
    request.scopes = step.scopes;
    request.expected.present = true;
    request.expected.valid = true;
    request.expected.value = step.baseRevision;
    return assess(request);
}

QJsonObject Assessment::toJson() const
{
    QJsonObject out;
    out.insert(QStringLiteral("code"), code.isEmpty() ? QStringLiteral("clear") : code);
    out.insert(QStringLiteral("verdict"), verdictName(verdict));
    out.insert(QStringLiteral("may_proceed"), mayProceed);
    out.insert(QStringLiteral("current_revision"), static_cast<double>(currentRevision));
    if (expectedRevision) {
        out.insert(QStringLiteral("expected_revision"), static_cast<double>(*expectedRevision));
    }
    if (actorLastSeenRevision) {
        out.insert(QStringLiteral("actor_last_seen_revision"), static_cast<double>(*actorLastSeenRevision));
    }
    out.insert(QStringLiteral("human_intervened"), humanIntervened);
    out.insert(QStringLiteral("other_agent_intervened"), otherAgentIntervened);
    out.insert(QStringLiteral("unknown_intervened"), unknownIntervened);
    out.insert(QStringLiteral("scope_overlap"), scopeOverlap);
    if (interveningTotal > 0 || unknownIntervened) {
        QJsonArray array;
        for (const RevisionEvent &event : intervening) {
            array.append(event.toJson());
        }
        out.insert(QStringLiteral("intervening"), array);
        out.insert(QStringLiteral("intervening_total"), interveningTotal);
    }
    if (verdict != Verdict::Clear) {
        out.insert(QStringLiteral("warning"), message);
    }
    if (!mayProceed) {
        out.insert(QStringLiteral("conflict_kind"), conflictKind(*this));
        out.insert(QStringLiteral("retryable"), true);
        out.insert(QStringLiteral("mutated"), false);
        out.insert(QStringLiteral("overwrite_prevented"), humanIntervened);
        out.insert(QStringLiteral("next_action"),
                   QStringLiteral("re-read state, re-plan, retry with expected_revision=current_revision; never omit expected_revision to bypass"));
    }
    return out;
}

ToolResult Assessment::toError() const
{
    return ToolResult::error(message, toJson());
}

void setWarningHandler(WarningHandler handler)
{
    state().warningHandler = std::move(handler);
}

void emitWarning(const Assessment &assessment, const QString &toolName)
{
    if (assessment.verdict == Verdict::Clear) {
        return;
    }
    QJsonObject payload = assessment.toJson();
    payload.insert(QStringLiteral("tool"), toolName);
    payload.insert(QStringLiteral("severity"), assessment.mayProceed ? QStringLiteral("warning") : QStringLiteral("blocked"));
    payload.insert(QStringLiteral("at_ms"), static_cast<double>(nowMs()));
    State &s = state();
    s.warnings.append(payload);
    while (s.warnings.size() > kMaxWarnings) {
        s.warnings.removeFirst();
    }
    qWarning().noquote() << QStringLiteral("MCP agentic conflict [%1] %2: %3").arg(payload.value(QStringLiteral("severity")).toString(), toolName, assessment.message);
    const WarningHandler handler = s.warningHandler;
    if (handler) {
        handler(payload);
    }
}

QJsonObject recentWarningsJson()
{
    QJsonArray array;
    for (const QJsonObject &warning : state().warnings) {
        array.append(warning);
    }
    return QJsonObject{{QStringLiteral("warnings"), array}};
}

void clearWarnings()
{
    state().warnings.clear();
}

QJsonObject statusJson()
{
    const State &s = state();
    QJsonObject out;
    out.insert(QStringLiteral("policy"), policyName(s.policy));
    out.insert(QStringLiteral("human_present"), s.humanPresent);
    out.insert(QStringLiteral("human_recently_active"), humanRecentlyActive());
    out.insert(QStringLiteral("current_revision"), static_cast<double>(currentRevision()));
    std::optional<quint64> lastHuman;
    std::optional<quint64> lastAgent;
    for (const RevisionEvent &event : s.journal) {
        if (event.author == Author::Human) {
            lastHuman = event.revision;
        } else if (event.author == Author::Agent) {
            lastAgent = event.revision;
        }
    }
    if (lastHuman) {
        out.insert(QStringLiteral("last_human_revision"), static_cast<double>(*lastHuman));
    }
    if (lastAgent) {
        out.insert(QStringLiteral("last_agent_revision"), static_cast<double>(*lastAgent));
    }
    out.insert(QStringLiteral("journal_size"), s.journal.size());
    if (!s.journal.isEmpty()) {
        out.insert(QStringLiteral("journal_coverage_from"), static_cast<double>(s.journal.first().revision));
    }
    out.insert(QStringLiteral("recent_warnings"), recentWarningsJson().value(QStringLiteral("warnings")));
    return out;
}

void reset()
{
    state() = State();
}

} // namespace AgenticConflict
} // namespace Mcp
