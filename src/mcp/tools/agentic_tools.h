/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `agentic` tool (Phase 19 glue): enable/disable/pause/
 *  resume/status/events for the live agentic mode. This is the session
 *  object the Phase 19 modules were missing (see
 *  dev-docs/mcp/agentic-integration-plan.md, "o buraco central"): it
 *  owns enabled/speed, drives AgenticGate for pause, records the audit
 *  trail from AgenticEventBus publications (transaction.cpp publishes
 *  one event per successful mutation/undo), and queues one
 *  notifications/agentic/event {tool, action, revision} per mutation
 *  while enabled, flushed AFTER the tool response by the transports.
 *  Headless-safe: no window required, speed "instant" = no pacing. */
void registerAgenticTools(ToolRegistry &registry);

} // namespace Mcp
