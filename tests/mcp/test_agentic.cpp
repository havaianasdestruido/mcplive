/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

// Phase 19 (agentic live mode) contract tests -- a12-tests.
//
// Scope, honestly: the Phase 19 GUI surface (ghost cursor, step panel,
// pause/resume, animation speed, audit trail widget) does not exist in
// this tree yet -- there is no src/mcp/agentic.h and no agentic tool.
// Inventing that API here would either not compile or, worse, compile
// against a fiction. So this file pins, with real assertions against
// real headers, the substrate the agentic window must be built on and
// must never break:
//
//   1. Activity visibility: mutationInProgress() is true exactly while
//      a mutation runs (the "agent is working" indicator / ghost
//      cursor has a truthful source), false before and after, also on
//      the error path.
//   2. app_status fields the panel reads: mode (gui/headless),
//      clients, revision, mutation_in_progress -- present, correctly
//      typed, and tracking setAppMode/noteClientConnected.
//   3. Human x agent race: a stale expected_revision (human edited
//      while the agent planned) blocks the mutation, fn never runs,
//      error is machine-readable revision_conflict + retryable.
//   4. Serialization: a reentrant mutation (second client, or the
//      human triggering an agent step mid-flight) fails fast with
//      code "busy" + retryable and mutates nothing; the outer call
//      still succeeds. runMutationNested is the only sanctioned join.
//   5. Pause/read-only safety: with PermissionMode::ReadOnly every
//      mutation -- dry_run included -- is refused before fn runs.
//      (Phase 19 "pause the agent" must be at least this strong.)
//   6. dry_run preview: fn sees dryRun=true, result is stamped
//      dry_run:true + revision, so the panel can show "next step"
//      without applying it.
//   7. Live updates: a subscribed client receives exactly one
//      coalesced notifications/resources/updated per burst of
//      revision changes (debounce), none after unsubscribe, and
//      flushPending() delivers deterministically. This is the
//      channel that keeps the agentic window / other clients live.
//   8. Undo step gating: runUndoStep without a project fails cleanly
//      (isError, no crash) and honours the same revision gate --
//      "undo any agent step" must go through these gates, not around.
//
// The GUI-only acceptance (animation, cursor, pause button, speed
// control, manual editing during agent work) cannot be asserted
// headless; it is specified step-by-step in
// dev-docs/mcp/agentic-acceptance.md. When the Phase 19 API lands,
// enable the guarded block at the bottom of this file and adapt the
// names there -- do not delete the substrate tests above.
//
// Registration (integrator, tests/CMakeLists.txt -- not owned by a12):
//   ecm_add_test(mcp/test_agentic.cpp TEST_NAME test_agentic
//                LINK_LIBRARIES kdenliveTestSupport kdenliveLib)
//   set_property(TARGET test_agentic PROPERTY CXX_STANDARD 17)
// with the same include path mcptest uses for "mcp/..." headers.
// Until registered, this file is inert: nothing includes it.
//
// No Core/document is required: every case runs in the no-project
// state (pCore may exist under TestMain, but no document is opened),
// matching how tests/mcptest.cpp exercises Phase 2/3 surface.

#include "../catch.hpp"

#include "mcp/agenticgate.h"
#include "mcp/notifications.h"
#include "mcp/permissions.h"
#include "mcp/transaction.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QVector>

namespace {

// Restores process-wide MCP state a test perturbed, even on REQUIRE
// failure (Catch2 unwinds through destructors). Tests share one
// process, so leaking mode/permission/client-count would poison
// whichever case runs next.
struct StateGuard {
    QString mode = Mcp::appMode();
    int clients = Mcp::connectedClients();
    ~StateGuard()
    {
        Mcp::setAppMode(mode);
        while (Mcp::connectedClients() > clients) {
            Mcp::noteClientDisconnected();
        }
        while (Mcp::connectedClients() < clients) {
            Mcp::noteClientConnected();
        }
        Mcp::setPermissionModeOverride(std::nullopt);
        Mcp::AgenticGate::instance().resume();
        Mcp::Notifications::reset();
        Mcp::Notifications::setDebounceMs(150); // documented default
    }
};

QJsonObject argsWith(const QString &key, const QJsonValue &value)
{
    QJsonObject args;
    args.insert(key, value);
    return args;
}

} // namespace

TEST_CASE("Agentic substrate: mutation activity is observable", "[MCP][Phase19][Agentic]")
{
    StateGuard guard;
    Mcp::setPermissionModeOverride(Mcp::PermissionMode::Edit);

    CHECK_FALSE(Mcp::mutationInProgress());

    SECTION("true inside fn, false after success")
    {
        bool inside = false;
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("agentic_test_step"), QJsonObject(), [&inside](bool dryRun) {
                CHECK_FALSE(dryRun);
                inside = Mcp::mutationInProgress();
                // The panel reads app_status mid-step: it must agree.
                CHECK(Mcp::appStatusFields().value(QStringLiteral("mutation_in_progress")).toBool());
                return Mcp::ToolResult::ok(QJsonObject{{QStringLiteral("applied"), true}});
            });
        CHECK(inside);
        CHECK_FALSE(result.isError);
        CHECK_FALSE(Mcp::mutationInProgress());
        CHECK(result.structured.value(QStringLiteral("dry_run")).toBool(true) == false);
        CHECK(result.structured.contains(QStringLiteral("revision")));
    }

    SECTION("false after fn returns an error (indicator never sticks)")
    {
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("agentic_test_step"), QJsonObject(),
            [](bool) { return Mcp::ToolResult::error(QStringLiteral("step failed")); });
        CHECK(result.isError);
        CHECK_FALSE(Mcp::mutationInProgress());
    }

    SECTION("dry_run preview does not claim to have applied anything")
    {
        bool sawDry = false;
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("agentic_test_step"), argsWith(QStringLiteral("dry_run"), true),
            [&sawDry](bool dryRun) {
                sawDry = dryRun;
                return Mcp::ToolResult::ok(QJsonObject{{QStringLiteral("plan"), QStringLiteral("split clip at 120")}});
            });
        CHECK(sawDry);
        CHECK_FALSE(result.isError);
        CHECK(result.structured.value(QStringLiteral("dry_run")).toBool());
        CHECK(result.structured.contains(QStringLiteral("revision")));
        CHECK_FALSE(Mcp::mutationInProgress());
    }
}

TEST_CASE("Agentic substrate: app_status fields for the live panel", "[MCP][Phase19][Agentic]")
{
    StateGuard guard;

    SECTION("mode/clients/revision/mutation_in_progress are always present")
    {
        const QJsonObject fields = Mcp::appStatusFields();
        CHECK(fields.contains(QStringLiteral("mode")));
        CHECK(fields.contains(QStringLiteral("clients")));
        CHECK(fields.contains(QStringLiteral("revision")));
        CHECK(fields.contains(QStringLiteral("mutation_in_progress")));
        CHECK(fields.value(QStringLiteral("clients")).isDouble());
        CHECK(fields.value(QStringLiteral("revision")).isDouble());
        CHECK(fields.value(QStringLiteral("mutation_in_progress")).isBool());
    }

    SECTION("gui mode and client count track the host")
    {
        const int before = Mcp::connectedClients();
        Mcp::setAppMode(QStringLiteral("gui"));
        Mcp::noteClientConnected();
        Mcp::noteClientConnected();
        const QJsonObject fields = Mcp::appStatusFields();
        CHECK(fields.value(QStringLiteral("mode")).toString() == QStringLiteral("gui"));
        CHECK(Mcp::appMode() == QStringLiteral("gui"));
        CHECK(fields.value(QStringLiteral("clients")).toInt() == before + 2);
        Mcp::noteClientDisconnected();
        CHECK(Mcp::connectedClients() == before + 1);
        // StateGuard restores mode + remaining count.
    }
}

TEST_CASE("Agentic substrate: human edit wins over stale agent plan", "[MCP][Phase19][Agentic]")
{
    StateGuard guard;
    Mcp::setPermissionModeOverride(Mcp::PermissionMode::Edit);

    SECTION("stale expected_revision blocks fn with revision_conflict")
    {
        bool called = false;
        // Far-future revision can never be current: the human (or
        // another agent) has moved the document since the plan.
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("agentic_test_step"),
            argsWith(QStringLiteral("expected_revision"), qint64(999999999)),
            [&called](bool) {
                called = true;
                return Mcp::ToolResult::ok(QJsonObject());
            });
        CHECK_FALSE(called);
        REQUIRE(result.isError);
        CHECK(result.structured.value(QStringLiteral("code")).toString() ==
              QStringLiteral("revision_conflict"));
        CHECK(result.structured.value(QStringLiteral("retryable")).toBool());
        CHECK(result.structured.contains(QStringLiteral("current_revision")));
        CHECK_FALSE(Mcp::mutationInProgress());
    }

    SECTION("matching expected_revision lets the step through")
    {
        const qint64 current =
            static_cast<qint64>(Mcp::appStatusFields().value(QStringLiteral("revision")).toDouble());
        bool called = false;
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("agentic_test_step"),
            argsWith(QStringLiteral("expected_revision"), current),
            [&called](bool) {
                called = true;
                return Mcp::ToolResult::ok(QJsonObject());
            });
        CHECK(called);
        CHECK_FALSE(result.isError);
    }
}

TEST_CASE("Agentic substrate: mutations are serialized, never interleaved", "[MCP][Phase19][Agentic]")
{
    StateGuard guard;
    Mcp::setPermissionModeOverride(Mcp::PermissionMode::Edit);

    SECTION("reentrant runMutation fails fast with busy, outer succeeds")
    {
        bool innerCalled = false;
        Mcp::ToolResult inner;
        const Mcp::ToolResult outer = Mcp::runMutation(
            QStringLiteral("agentic_outer_step"), QJsonObject(), [&](bool) {
                inner = Mcp::runMutation(QStringLiteral("agentic_inner_step"), QJsonObject(),
                                         [&innerCalled](bool) {
                                             innerCalled = true;
                                             return Mcp::ToolResult::ok(QJsonObject());
                                         });
                return Mcp::ToolResult::ok(QJsonObject());
            });
        CHECK_FALSE(outer.isError);
        CHECK_FALSE(innerCalled);
        REQUIRE(inner.isError);
        CHECK(inner.structured.value(QStringLiteral("code")).toString() == QStringLiteral("busy"));
        CHECK(inner.structured.value(QStringLiteral("retryable")).toBool());
        CHECK(inner.structured.contains(QStringLiteral("current_revision")));
        CHECK_FALSE(Mcp::mutationInProgress());
    }

    SECTION("runMutationNested is the sanctioned join (batch steps)")
    {
        bool innerCalled = false;
        const Mcp::ToolResult outer = Mcp::runMutation(
            QStringLiteral("agentic_batch"), QJsonObject(), [&](bool dryRun) {
                const Mcp::ToolResult inner = Mcp::runMutationNested(
                    QStringLiteral("agentic_batch_part"), QJsonObject(),
                    [&innerCalled, dryRun](bool innerDry) {
                        innerCalled = true;
                        CHECK(innerDry == dryRun);
                        return Mcp::ToolResult::ok(QJsonObject());
                    });
                return inner;
            });
        CHECK(innerCalled);
        CHECK_FALSE(outer.isError);
    }
}

TEST_CASE("Agentic substrate: read-only (paused) agent cannot mutate", "[MCP][Phase19][Agentic]")
{
    StateGuard guard;
    Mcp::setPermissionModeOverride(Mcp::PermissionMode::ReadOnly);
    REQUIRE(Mcp::permissionMode() == Mcp::PermissionMode::ReadOnly);

    for (const bool dryRun : {false, true}) {
        bool called = false;
        QJsonObject args;
        if (dryRun) {
            args.insert(QStringLiteral("dry_run"), true);
        }
        const Mcp::ToolResult result = Mcp::runMutation(
            QStringLiteral("agentic_test_step"), args, [&called](bool) {
                called = true;
                return Mcp::ToolResult::ok(QJsonObject());
            });
        // Even a dry_run plan is refused: a paused agent must learn
        // immediately, not plan edits it may never apply.
        CHECK_FALSE(called);
        CHECK(result.isError);
        CHECK_FALSE(Mcp::mutationInProgress());
    }
}

TEST_CASE("Agentic substrate: live update notifications coalesce", "[MCP][Phase19][Agentic]")
{
    StateGuard guard;
    Mcp::Notifications::reset();
    // Long debounce: delivery only via flushPending(), deterministic.
    Mcp::Notifications::setDebounceMs(60000);

    QVector<QJsonObject> received;
    const quint64 clientId = Mcp::Notifications::registerClient(
        [&received](const QJsonObject &message) { received.append(message); });
    REQUIRE(clientId != 0);

    QJsonObject subscribe;
    subscribe.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    subscribe.insert(QStringLiteral("id"), 1);
    subscribe.insert(QStringLiteral("method"), QStringLiteral("resources/subscribe"));
    subscribe.insert(QStringLiteral("params"),
                     QJsonObject{{QStringLiteral("uri"), QStringLiteral("mcplive://project/info")}});
    const auto subResponse = Mcp::Notifications::handleSubscribe(clientId, subscribe);
    REQUIRE(subResponse.has_value());
    CHECK(subResponse->contains(QStringLiteral("result")));

    SECTION("a burst of agent steps yields one updated notification")
    {
        // Ten rapid steps (agent working fast / animation accelerated)
        // must not flood the window or other clients.
        for (quint64 revision = 1; revision <= 10; ++revision) {
            Mcp::Notifications::notifyRevisionChanged(revision);
        }
        CHECK(received.isEmpty()); // still debouncing, nothing leaked early
        Mcp::Notifications::flushPending();
        REQUIRE(received.size() == 1);
        CHECK(received.first().value(QStringLiteral("method")).toString() ==
              QStringLiteral("notifications/resources/updated"));
        CHECK(received.first()
                  .value(QStringLiteral("params"))
                  .toObject()
                  .value(QStringLiteral("uri"))
                  .toString() == QStringLiteral("mcplive://project/info"));
    }

    SECTION("no notifications after unsubscribe")
    {
        QJsonObject unsubscribe = subscribe;
        unsubscribe.insert(QStringLiteral("id"), 2);
        unsubscribe.insert(QStringLiteral("method"), QStringLiteral("resources/unsubscribe"));
        const auto unsubResponse = Mcp::Notifications::handleUnsubscribe(clientId, unsubscribe);
        REQUIRE(unsubResponse.has_value());
        Mcp::Notifications::notifyRevisionChanged(42);
        Mcp::Notifications::flushPending();
        CHECK(received.isEmpty());
    }

    SECTION("disconnect drops subscriptions silently")
    {
        Mcp::Notifications::unregisterClient(clientId);
        Mcp::Notifications::notifyRevisionChanged(43);
        Mcp::Notifications::flushPending();
        CHECK(received.isEmpty());
        CHECK(Mcp::Notifications::clientCount() == 0);
    }
    // StateGuard resets the registry + debounce.
}

TEST_CASE("Agentic substrate: undo step goes through the same gates", "[MCP][Phase19][Agentic]")
{
    StateGuard guard;
    Mcp::setPermissionModeOverride(Mcp::PermissionMode::Edit);

    SECTION("no project open: clean error, no crash, no stuck activity")
    {
        // TestMain opens no document, so there is no undo stack.
        // "Undo this agent step" in that state must be an actionable
        // error, never a crash or a half-applied undo.
        const Mcp::ToolResult result =
            Mcp::runUndoStep(QStringLiteral("undo"), QJsonObject());
        CHECK(result.isError);
        CHECK_FALSE(result.errorText.isEmpty());
        CHECK_FALSE(Mcp::mutationInProgress());
    }

    SECTION("stale expected_revision blocks undo before touching the stack")
    {
        const Mcp::ToolResult result = Mcp::runUndoStep(
            QStringLiteral("undo"),
            argsWith(QStringLiteral("expected_revision"), qint64(999999999)));
        REQUIRE(result.isError);
        CHECK(result.structured.value(QStringLiteral("code")).toString() ==
              QStringLiteral("revision_conflict"));
    }

    SECTION("read-only client cannot undo either")
    {
        Mcp::setPermissionModeOverride(Mcp::PermissionMode::ReadOnly);
        const Mcp::ToolResult result =
            Mcp::runUndoStep(QStringLiteral("undo"), QJsonObject());
        CHECK(result.isError);
    }
}

TEST_CASE("Agentic pause gate blocks mutations, spares dry_run, resumes", "[MCP][Phase19][Agentic]")
{
    StateGuard guard;
    Mcp::setPermissionModeOverride(Mcp::PermissionMode::Edit);
    Mcp::AgenticGate::instance().pause(QStringLiteral("test"));

    bool called = false;
    const Mcp::ToolResult blocked = Mcp::runMutation(
        QStringLiteral("agentic_test_step"), QJsonObject(),
        [&called](bool) { called = true; return Mcp::ToolResult::ok(QJsonObject()); });
    CHECK_FALSE(called);
    REQUIRE(blocked.isError);
    CHECK(blocked.structured.value(QStringLiteral("code")).toString() == QStringLiteral("agentic_paused"));
    CHECK(blocked.structured.value(QStringLiteral("retryable")).toBool());

    // dry_run validates while paused; undo is gated like a mutation.
    const Mcp::ToolResult dry = Mcp::runMutation(
        QStringLiteral("agentic_test_step"), argsWith(QStringLiteral("dry_run"), true),
        [](bool dryRun) { return Mcp::ToolResult::ok(QJsonObject{{QStringLiteral("dry"), dryRun}}); });
    CHECK_FALSE(dry.isError);
    const Mcp::ToolResult undo = Mcp::runUndoStep(QStringLiteral("undo"), QJsonObject());
    REQUIRE(undo.isError);
    CHECK(undo.structured.value(QStringLiteral("code")).toString() == QStringLiteral("agentic_paused"));

    Mcp::AgenticGate::instance().resume();
    const Mcp::ToolResult after = Mcp::runMutation(
        QStringLiteral("agentic_test_step"), QJsonObject(),
        [&called](bool) { called = true; return Mcp::ToolResult::ok(QJsonObject()); });
    CHECK(called);
    CHECK_FALSE(after.isError);
    CHECK(Mcp::appStatusFields().value(QStringLiteral("agentic")).toObject()
              .value(QStringLiteral("paused")).toBool() == false);
}

// ---------------------------------------------------------------------------
// Phase 19 API block -- ENABLE WHEN src/mcp/agentic.h LANDS.
//
// The names below are the contract proposed in
// dev-docs/mcp/agentic-acceptance.md (section "Contrato proposto"),
// not an existing API. They are kept commented so this file compiles
// and passes today; the integrator who lands the real header should
// uncomment, adapt names to the landed API, and keep every assertion
// semantic (pause blocks, resume releases, speed is clamped, step
// history is bounded and ordered, current/next step are readable).
//
// #if __has_include("mcp/agentic.h")
// #include "mcp/agentic.h"
// TEST_CASE("Agentic session pause/resume/speed", "[MCP][Phase19][Agentic]")
// {
//     Mcp::AgenticSession session;
//     CHECK(session.state() == Mcp::AgenticState::Idle);
//     session.pause();
//     CHECK(session.state() == Mcp::AgenticState::Paused);
//     // A mutation attempted while paused must not run fn:
//     bool called = false;
//     const auto blocked = session.runStep("split", [&called] {
//         called = true;
//         return Mcp::ToolResult::ok(QJsonObject());
//     });
//     CHECK_FALSE(called);
//     CHECK(blocked.isError);
//     session.resume();
//     CHECK(session.state() != Mcp::AgenticState::Paused);
//     // Animation speed: instant is a value, not a divide-by-zero;
//     // out-of-range input is clamped, never stored raw.
//     session.setAnimationSpeed(0.0);   // instant
//     CHECK(session.animationSpeed() >= 0.0);
//     session.setAnimationSpeed(1e9);
//     CHECK(session.animationSpeed() <= Mcp::AgenticSession::kMaxAnimationSpeed);
//     session.setAnimationSpeed(-1.0);
//     CHECK(session.animationSpeed() >= 0.0);
// }
// TEST_CASE("Agentic step history is ordered and bounded", "[MCP][Phase19][Agentic]")
// {
//     Mcp::AgenticSession session;
//     for (int i = 0; i < 10000; ++i) {
//         session.recordStep(QStringLiteral("step %1").arg(i));
//     }
//     const auto history = session.history();
//     CHECK(history.size() <= Mcp::AgenticSession::kMaxHistoryEntries);
//     CHECK(history.last().label == QStringLiteral("step 9999"));
//     // Current/next step readable for the panel; empty when idle.
//     CHECK(session.currentStep().isEmpty());
// }
// #endif
// ---------------------------------------------------------------------------
