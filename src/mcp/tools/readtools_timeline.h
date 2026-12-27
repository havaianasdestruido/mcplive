/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the read-only timeline tools: timeline_get, clip_get,
 *  timeline_find. Handlers only read the timeline model; they never mutate
 *  the project or mark it modified. Must be called on the GUI thread, and
 *  handlers must be invoked there too (the model is not thread-safe for
 *  concurrent reads against edits).
 *
 *  Ids are kind-prefixed session ids ("clip:123", "track:4",
 *  "composition:7", "sequence:<uuid>", "bin:<id>"): Kdenlive session ids
 *  are not a single namespace and are not persistent across sessions.
 *  Persistent UUIDs (kdenlive:mcp_id) are Phase 2, see
 *  dev-docs/mcp/spike-stable-ids.md. */
void registerTimelineReadTools(ToolRegistry &registry);

} // namespace Mcp
